/*
Purpose: Render flight info on a HUB75 RGB LED matrix.
Responsibilities:
- Initialize the panel from runtime Settings (geometry/brightness) and the
  compile-time HUB75 pin map (HardwareConfiguration).
- Compose each frame into an in-RAM GFXcanvas16, then blit it to the panel.
- Render a Mini-style flight card (airline logo tile + flight #, route, aircraft,
  and the configured metrics), cycling through multiple flights.
Inputs: FlightInfo list; g_settings (colors/brightness/layout/cycle/geometry).
*/
#include "adapters/Hub75Display.h"
#include "utils/MetricRow.h"

#include <Adafruit_GFX.h>
#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>
#include <LittleFS.h>
#include <time.h>
#include "esp_heap_caps.h"
#include "config/HardwareConfiguration.h"
#include "config/FunFacts.h"
#include "utils/ServerJson.h" // renderable()
#include "utils/ProgressBar.h" // progressFillPixels()
#include "utils/RouteDistance.h"
#include "utils/GeoUtils.h"
#include "utils/GeoUtils.h"
#include "core/Settings.h"
#include "utils/ClockFormat.h"
#include "utils/ClockValid.h"
#include "utils/FlightClassify.h" // logoCandidates()
#include "core/GenericTiles.h"

// How long each fun fact stays up / how long the clock<->fact alternation holds,
// in milliseconds. Reused as the clock recompose granularity is per-minute.
static const unsigned long kNoFlightsRotateMs = 7000UL;

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return ((uint16_t)(r & 0xF8) << 8) | ((uint16_t)(g & 0xFC) << 3) | (b >> 3);
}

// Exposes the DMA restart the base class does not.
//
// dma_bus is protected, and the library says outright that its protected members
// "might be useful for child classes" -- so this is the sanctioned seam rather
// than a reach into private state. Nothing else is added or overridden.
class RestartablePanel : public MatrixPanel_I2S_DMA
{
public:
    explicit RestartablePanel(const HUB75_I2S_CFG &cfg) : MatrixPanel_I2S_DMA(cfg) {}
    void resumeDMAoutput() { dma_bus.dma_transfer_start(); }
};

Hub75Display::Hub75Display() {}

Hub75Display::~Hub75Display()
{
    if (_canvas)
    {
        delete _canvas;
        _canvas = nullptr;
    }
    if (_panel)
    {
        delete _panel;
        _panel = nullptr;
    }
}

bool Hub75Display::initialize()
{
    _matrixWidth = (uint16_t)(g_settings.panelResX * g_settings.panelChain);
    _matrixHeight = g_settings.panelResY;

    HUB75_I2S_CFG::i2s_pins pins = {
        HardwareConfiguration::HUB75_R1, HardwareConfiguration::HUB75_G1, HardwareConfiguration::HUB75_B1,
        HardwareConfiguration::HUB75_R2, HardwareConfiguration::HUB75_G2, HardwareConfiguration::HUB75_B2,
        HardwareConfiguration::HUB75_A, HardwareConfiguration::HUB75_B, HardwareConfiguration::HUB75_C,
        HardwareConfiguration::HUB75_D, HardwareConfiguration::HUB75_E,
        HardwareConfiguration::HUB75_LAT, HardwareConfiguration::HUB75_OE, HardwareConfiguration::HUB75_CLK};

    HUB75_I2S_CFG mxconfig(
        (uint16_t)g_settings.panelResX,
        (uint16_t)g_settings.panelResY,
        (uint8_t)g_settings.panelChain,
        pins);

    // Signal-integrity tuning (fixes flicker / off-by-one on many panels).
    mxconfig.clkphase = g_settings.panelClkPhase;
    mxconfig.latch_blanking = g_settings.panelLatchBlanking;
    switch (g_settings.panelI2sSpeedMhz)
    {
    case 20:
        mxconfig.i2sspeed = HUB75_I2S_CFG::HZ_20M;
        break;
    case 15:
    case 16:
        mxconfig.i2sspeed = HUB75_I2S_CFG::HZ_16M;
        break;
    default:
        mxconfig.i2sspeed = HUB75_I2S_CFG::HZ_8M;
        break;
    }
    String drv = g_settings.panelDriverChip;
    drv.toLowerCase();
    if (drv == "fm6126a")
        mxconfig.driver = HUB75_I2S_CFG::FM6126A;
    else if (drv == "fm6124")
        mxconfig.driver = HUB75_I2S_CFG::FM6124;
    else if (drv == "icn2038s")
        mxconfig.driver = HUB75_I2S_CFG::ICN2038S;
    else if (drv == "mbi5124")
        mxconfig.driver = HUB75_I2S_CFG::MBI5124;
    else
        mxconfig.driver = HUB75_I2S_CFG::SHIFTREG;

    // [heapdiag] Measure how much the HUB75 DMA framebuffer reserves — prime
    // suspect for the contiguous-internal-RAM shortage that breaks TLS handshakes.
    size_t intBeforePanel = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t dmaBeforePanel = heap_caps_get_free_size(MALLOC_CAP_DMA);
    // RestartablePanel, not MatrixPanel_I2S_DMA: stopOutput()/startOutput()
    // below need dma_bus, which the base class keeps protected -- deliberately
    // available to child classes, per its own comment. Every construction of
    // _panel must use this type; startOutput() downcasts on that promise.
    _panel = new RestartablePanel(mxconfig);
    _panel->begin();
    size_t intAfterPanel = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t dmaAfterPanel = heap_caps_get_free_size(MALLOC_CAP_DMA);
    Serial.printf("[heapdiag] HUB75 panel: internal used ~%u (free %u->%u), DMA used ~%u (free %u->%u), largestInternal=%u\n",
                  (unsigned)(intBeforePanel - intAfterPanel), (unsigned)intBeforePanel, (unsigned)intAfterPanel,
                  (unsigned)(dmaBeforePanel - dmaAfterPanel), (unsigned)dmaBeforePanel, (unsigned)dmaAfterPanel,
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    _panel->setBrightness8(g_settings.brightness);
    _panel->clearScreen();

    size_t intBeforeCanvas = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    _canvas = new GFXcanvas16(_matrixWidth, _matrixHeight);
    Serial.printf("[heapdiag] GFXcanvas16(%ux%u): internal used ~%u, largestInternal=%u\n",
                  _matrixWidth, _matrixHeight,
                  (unsigned)(intBeforeCanvas - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    _canvas->setTextWrap(false);
    _canvas->setTextSize(1);

    clear();
    _currentFlightIndex = 0;
    _lastCycleMs = millis();
    applySettings();
    return true;
}

void Hub75Display::applySettings()
{
    // Working set = distinct logo keys among the cycled cards: at most maxFlights
    // operator tiles, plus the six generic pseudo-keys (_CARGO/_HELI/_PRIVATE/
    // _CESSNA/_LIGHT/_BIZJET) that can coexist with them. Undersizing this is not a
    // partial win — round-robin cycling makes an undersized LRU miss every time.
    size_t want = (size_t)g_settings.maxFlights + 6;
    if (want < 4)
        want = 4; // keep the old floor for tiny maxFlights
    if (want > kMaxLogoTiles)
        want = kMaxLogoTiles; // bounded: tiles are internal RAM on both targets
    if (want != _logoCache.capacity())
    {
        // Shrinking frees the evicted tiles immediately (setCapacity trims).
        _logoCache.setCapacity(want);
        Serial.printf("[logo] tile cache capacity=%u (maxFlights=%u)\n",
                      (unsigned)want, (unsigned)g_settings.maxFlights);
    }
}

void Hub75Display::present()
{
    if (!_panel || !_canvas)
        return;
    // Overlay here rather than in each compose path: present() is the single blit
    // point every screen funnels through (flight cards, all four no-flights modes,
    // splash, messages), so the toast works over all of them for free.
    drawToastIfActive();
    _panel->drawRGBBitmap(0, 0, _canvas->getBuffer(), _matrixWidth, _matrixHeight);
}

void Hub75Display::showToast(const String &text, unsigned long durationMs)
{
    _toastText = text;
    _toastUntilMs = millis() + durationMs;
    // Force a recompose so it appears on the next ~200ms tick instead of waiting for
    // the cycle to advance or a fetch to land.
    markFlightsUpdated();
}

void Hub75Display::drawToastIfActive()
{
    if (_toastUntilMs == 0 || millis() >= _toastUntilMs || !_canvas)
        return;
    // Bottom strip, blacked out and rimmed: readable over any card without needing to
    // know that card's layout.
    const int16_t h = 9;
    const int16_t y = (int16_t)_matrixHeight - h;
    _canvas->fillRect(0, y, _matrixWidth, h, 0);
    _canvas->drawFastHLine(0, y, _matrixWidth, 0x39E7); // dim rule to lift it off the card
    drawTextLine(2, y + 2, _toastText, 0xFFFF);
}

void Hub75Display::setBrightness(uint8_t brightness)
{
    if (_panel)
        _panel->setBrightness8(brightness);
}

uint16_t Hub75Display::textColor()
{
    return rgb565(g_settings.textColorR, g_settings.textColorG, g_settings.textColorB);
}

void Hub75Display::clear()
{
    if (!_canvas)
        return;
    _canvas->fillScreen(0);
    if (_panel)
        _panel->clearScreen();
    present();
}

void Hub75Display::drawTextLine(int16_t x, int16_t y, const String &text, uint16_t color)
{
    _canvas->setCursor(x, y);
    _canvas->setTextColor(color);
    for (size_t i = 0; i < (size_t)text.length(); ++i)
        _canvas->write(text[i]);
}

String Hub75Display::truncateToColumns(const String &text, int maxColumns)
{
    if ((int)text.length() <= maxColumns)
        return text;
    if (maxColumns <= 3)
        return text.substring(0, maxColumns);
    return text.substring(0, maxColumns - 3) + String("...");
}

static String formatAltitude(double altFt)
{
    if (!renderable(altFt))
        return String("");
    long ft = (long)(altFt + 0.5);
    if (ft >= 18000)
        return String("FL") + String((long)((ft + 50) / 100));
    return String(ft) + "ft";
}

static String formatHeading(double deg)
{
    if (!renderable(deg))
        return String("");
    long d = ((long)(deg + 0.5)) % 360;
    if (d < 0)
        d += 360;
    char buf[8];
    snprintf(buf, sizeof(buf), "HDG%03ld", d);
    return String(buf);
}

// AeroAPI's Flights-mode feed reports a DIRECTION rather than a rate: a
// documented +/-1.0 sentinel meaning "climbing" / "descending", not one foot per
// minute. Both vertical-rate formatters have to know that, so the rule lives in
// one place rather than in whichever of them happens to remember it.
static bool isDirectionOnlyRate(double fpm) { return fabs(fpm) <= 2.0; }

static String directionOnlyRate(double fpm)
{
    if (fpm > 0)
        return String("CLB");
    if (fpm < 0)
        return String("DES");
    return String("LVL");
}

static String formatVerticalRate(double fpm)
{
    if (!renderable(fpm))
        return String("");
    if (isDirectionOnlyRate(fpm))
        return directionOnlyRate(fpm);
    long v = (long)(fpm + (fpm >= 0 ? 0.5 : -0.5));
    return String(v > 0 ? "+" : "") + String(v) + "fpm";
}

void Hub75Display::buildFlightLines(const FlightInfo &f, std::vector<String> &outLines, bool includeAirline)
{
    const DisplayLayout &L = g_settings.layout;

    if (L.showAirlineFlight)
    {
        String ident = f.ident.length() ? f.ident : f.ident_icao;
        String line;
        if (includeAirline)
        {
            line = f.airline_display_name_full.length() ? f.airline_display_name_full
                   : (f.operator_iata.length() ? f.operator_iata
                      : (f.operator_icao.length() ? f.operator_icao : f.operator_code));
        }
        if (ident.length())
            line += (line.length() ? " " : "") + ident;
        if (line.length())
            outLines.push_back(line);
    }

    if (L.showRoute)
    {
        String origin = f.origin.displayCode();
        String dest = f.destination.displayCode();
        if (origin.length() || dest.length())
            outLines.push_back(origin + ">" + dest);
    }

    if (L.showAircraft)
    {
        String type = f.aircraft_code;
        if (type.length())
            outLines.push_back(type);
    }

    if (L.showAltitude)
    {
        String a = formatAltitude(f.altitude_ft);
        if (a.length())
            outLines.push_back(a);
    }

    if (L.showSpeed && renderable(f.groundspeed_kt))
        outLines.push_back(String((long)(f.groundspeed_kt + 0.5)) + "kt");

    if (L.showHeading)
    {
        String h = formatHeading(f.heading_deg);
        if (h.length())
            outLines.push_back(h);
    }

    if (L.showVerticalRate)
    {
        String v = formatVerticalRate(f.vertical_rate_fpm);
        if (v.length())
            outLines.push_back(v);
    }
}

// Cache-or-load the decoded tile for `key`. A failed load is cached as an empty
// LogoTile (w==0) — that negative entry is what keeps a flight with no operator
// tile from re-opening LittleFS on every single recompose.
const Hub75Display::LogoTile *Hub75Display::tileFor(const String &key)
{
    if (key.length() == 0)
        return nullptr;
    if (LogoTile *hit = _logoCache.find(key))
        return hit; // hit — including a cached miss (w==0)
    return loadTile(key);
}

void Hub75Display::reloadTile(const String &key)
{
    // Bypasses the cache LOOKUP but not the cache: a tile downloaded after a
    // miss was already cached must replace that w==0 sentinel, or the operator
    // stays logo-less until the entry happens to be evicted. put() overwrites,
    // so this needs no erase() -- which the LRU deliberately does not have.
    //
    // Returns nothing: LogoTile is private to the class, and the one caller
    // wants the cache corrected rather than the tile itself.
    if (key.length() == 0)
        return;
    (void)loadTile(key);
}

const Hub75Display::LogoTile *Hub75Display::loadTile(const String &key)
{
    LogoTile tile; // stays w==0 on any failure below -> negative cache entry

    // Built-in generic tiles (_CESSNA, _PRIVATE, ...) win over LittleFS, so an
    // older copy left on the filesystem can never shadow the firmware's.
    size_t builtinLen = 0;
    const uint8_t *builtin = builtinTile(key.c_str(), builtinLen);
    if (builtin && builtinLen >= 4)
    {
        const int w = builtin[0] | (builtin[1] << 8);
        const int h = builtin[2] | (builtin[3] << 8);
        const size_t count = (size_t)w * (size_t)h;
        if (w > 0 && h > 0 && w <= 64 && h <= 64 && builtinLen == 4 + count * 2)
        {
            std::vector<uint16_t> px(count);
            memcpy(px.data(), builtin + 4, count * 2); // little-endian == ESP32 native
            tile.w = (uint16_t)w;
            tile.h = (uint16_t)h;
            tile.px = std::move(px);
        }
        return _logoCache.put(key, std::move(tile));
    }

    String path = String("/logos/") + key + ".rgb565";
    File f = LittleFS.open(path, "r");
    if (f)
    {
        uint8_t hdr[4];
        if (f.read(hdr, 4) == 4)
        {
            int w = hdr[0] | (hdr[1] << 8);
            int h = hdr[2] | (hdr[3] << 8);
            if (w > 0 && h > 0 && w <= 64 && h <= 64)
            {
                size_t count = (size_t)w * (size_t)h;
                std::vector<uint16_t> px(count);
                size_t want = count * sizeof(uint16_t);
                // stored little-endian == ESP32 native
                if (f.read((uint8_t *)px.data(), want) == want)
                {
                    tile.w = (uint16_t)w;
                    tile.h = (uint16_t)h;
                    tile.px = std::move(px);
                }
            }
        }
        f.close();
    }

    // Move the decoded tile straight in and use the slot put() hands back. The
    // old shape inserted an empty LogoTile first and then found it -- which
    // stored the w==0 "known missing" sentinel for the duration, and assumed
    // the find could not fail. It can: with capacity 0 the entry is evicted on
    // the way in, and _logoCache is sized from a runtime setting.
    return _logoCache.put(key, std::move(tile));
}

// The key the accent colour is hashed from.
//
// Two call sites used to derive this differently for the same flight: the badge
// fill hashed operator_icao else the uppercased FIRST TWO CHARS of
// iata/icao/operator_code, while the side-by-side separator hashed operator_icao
// else the FULL operator_code. accentColorFor is FNV-1a, so for any flight
// WITHOUT an operator_icao -- GA and private traffic, which is most of what has
// no ICAO operator -- the badge and the separator came out completely unrelated
// hues on the same card.
//
// Unified on the full string rather than the two-char prefix: more input means
// fewer carriers colliding onto one colour. operator_iata is the last resort
// rather than the second, so the key is never the empty string (which would
// hash every operator-less flight to one shared colour).
static String operatorAccentKey(const FlightInfo &f)
{
    if (f.operator_icao.length())
        return f.operator_icao;
    if (f.operator_code.length())
        return f.operator_code;
    return f.operator_iata;
}

uint16_t Hub75Display::accentColorFor(const String &code)
{
    uint32_t hash = 2166136261UL; // FNV-1a
    for (size_t i = 0; i < (size_t)code.length(); ++i)
    {
        hash ^= (uint8_t)code[i];
        hash *= 16777619UL;
    }
    uint8_t r = 70 + (hash & 0x7F);
    uint8_t g = 70 + ((hash >> 8) & 0x7F);
    uint8_t b = 70 + ((hash >> 16) & 0x7F);
    return rgb565(r, g, b);
}

void Hub75Display::drawLogoOrBadge(const FlightInfo &f, int16_t x, int16_t y, int16_t w, int16_t h)
{
    // First tile that loads wins; the order is logoCandidates() (FlightClassify.h),
    // the same list /api/logo uses for the web preview. Text/accent badge below
    // when none loads.
    const LogoTile *tile = nullptr;
    const char *keys[kMaxLogoCandidates];
    const size_t keyCount = logoCandidates(f.is_helicopter, f.is_private, f.operator_icao.c_str(),
                                           f.is_cargo, f.aircraft_icon_class.c_str(), keys);
    for (size_t i = 0; i < keyCount && (!tile || tile->w == 0); ++i)
        tile = tileFor(String(keys[i]));

    const bool haveLogo = (tile && tile->w != 0);
    _lastDrewLogo = haveLogo;
    if (haveLogo)
    {
        const uint16_t *pixels = tile->px.data();
        const int lw = tile->w, lh = tile->h;
        // Integer-scale the native tile to fill the box (1x for a 32px tile in a
        // 32px box, 2x for a 16px tile, etc.).
        int scale = min(w / lw, h / lh);
        if (scale < 1)
            scale = 1;
        const int16_t sw = lw * scale, sh = lh * scale;
        const int16_t lx = x + (w - sw) / 2;
        const int16_t ly = y + (h - sh) / 2;
        if (scale == 1)
        {
            // Cast away const deliberately: Adafruit_GFX overloads drawRGBBitmap on
            // uint16_t* (RAM) vs const uint16_t[] (PROGMEM). We want the RAM one,
            // same as before. drawRGBBitmap does not write through the pointer.
            _canvas->drawRGBBitmap(lx, ly, const_cast<uint16_t *>(pixels), lw, lh);
        }
        else
        {
            for (int j = 0; j < lh; ++j)
                for (int i = 0; i < lw; ++i)
                    _canvas->fillRect(lx + i * scale, ly + j * scale, scale, scale,
                                      pixels[j * lw + i]);
        }
        return;
    }

    // The two-character badge TEXT keeps its own iata-first chain -- that is what
    // reads best in a 2-glyph box -- but the COLOUR is keyed independently, and
    // on the full string. They were entangled before, which is how the badge and
    // the separator ended up hashing different things.
    String code = f.operator_iata.length() ? f.operator_iata
                  : (f.operator_icao.length() ? f.operator_icao : f.operator_code);
    code = code.substring(0, 2);
    code.toUpperCase();
    const String key = operatorAccentKey(f);

    const uint8_t ts = (h >= 24) ? 2 : 1; // larger code text in a tall box
    _canvas->fillRect(x, y, w, h, accentColorFor(key));
    if (code.length())
    {
        const int charWidth = 6 * ts, charHeight = 8 * ts;
        int16_t cx = x + (w - (int)code.length() * charWidth) / 2;
        int16_t cy = y + (h - charHeight) / 2;
        _canvas->setTextSize(ts);
        drawTextLine(cx, cy, code, rgb565(255, 255, 255));
        _canvas->setTextSize(1);
    }
}

// Trim/truncate `lines` to what fits in availHeight, returns the total text
// height (so callers can vertically center). 6x8 font + 1px line spacing.
int16_t Hub75Display::fitLines(std::vector<String> &lines, int maxCols, int availHeight)
{
    if (maxCols < 1)
        maxCols = 1;
    const int charHeight = 8, lineSpacing = 1, perLine = charHeight + lineSpacing;
    int maxLines = (availHeight + lineSpacing) / perLine;
    if (maxLines < 1)
        maxLines = 1;
    if ((int)lines.size() > maxLines)
        lines.resize(maxLines);
    for (auto &ln : lines)
        ln = truncateToColumns(ln, maxCols);
    const int n = (int)lines.size();
    return (int16_t)(n * charHeight + (n - 1) * lineSpacing);
}

/**
 * The filled part of the route progress bar (user-configurable color).
 */
static inline uint16_t progressGreen()
{
    return rgb565(g_settings.progressColorR, g_settings.progressColorG, g_settings.progressColorB);
}

/**
 * The UNFILLED part of the bar, which is drawn rather than left dark.
 *
 * A bar with no track is just a line whose length means nothing on its own:
 * at a glance "short green line" and "long green line" are only comparable if
 * you can see what they are a fraction OF.
 *
 * GREY, NOT A DIM GREEN, and that distinction was learned on the wall. It was
 * rgb565(0, 48, 18) -- the fill colour turned right down -- on the theory that
 * a bar should be one hue at two brightnesses. On an LED panel it is not read
 * that way at all: a faintly-lit GREEN pixel looks like a green pixel that is
 * failing, so the unflown part of the journey read as a fault rather than as
 * an empty track, and the first person to see it asked why the pixels to the
 * right of the line were dim green. Grey has no such reading -- an unlit
 * channel is just unlit -- so it recedes into the panel and the green is
 * unambiguously the value.
 */
static inline uint16_t progressTrack() { return rgb565(42, 42, 42); }

/**
 * Bar height in pixels.
 *
 * TWO, not one. A single row is the thinnest thing the panel can draw and it
 * reads as a hairline -- ambiguous with the border a few pixels below it, and
 * hard to judge the length of from across a room, which is the only distance
 * this display is ever read from. Two rows is still a bar rather than a block,
 * and it costs a row the layouts already had spare (see progressBarRow).
 */
static const int16_t kProgressBarH = 2;

// The TOP row of the progress bar, which then occupies kProgressBarH rows
// ending just above the bottom edge.
//
// -1 on a panel under 16px high: a two-pixel fraction is not readable there,
// and the text-only card already fills the full height.
int16_t Hub75Display::progressBarRow() const
{
    if (_matrixHeight < 16)
        return -1;
    return (int16_t)(_matrixHeight - 1 - kProgressBarH);
}

void Hub75Display::stopOutput()
{
    if (!_panel)
        return;
    _panel->stopDMAoutput();
}

void Hub75Display::startOutput()
{
    if (!_panel)
        return;
    // Safe because begin() only ever constructs a RestartablePanel.
    //
    // The base class documents stopDMAoutput() as permanent ("black until next
    // ESP reboot") and offers no resume, but on the S3 the two halves are
    // symmetric: dma_transfer_stop() is gdma_stop(), and dma_transfer_start()
    // is gdma_start() over the SAME descriptor chain, which stopping never
    // freed. What stopping does discard is the framebuffer contents
    // (resetbuffers()), so a caller must redraw after this -- it resumes an
    // empty screen, not the one that was there before.
    static_cast<RestartablePanel *>(_panel)->resumeDMAoutput();
}

void Hub75Display::displayFlightCard(const FlightInfo &f, const std::vector<FlightInfo> &flights)
{
    if (usesMiniCard())
        displayMiniCard(f, flights); // big panel: logo + info/metrics + optional area radar
    else if (_matrixHeight < 16)
        displayTextOnlyCard(f); // too short for a logo
    else if (_matrixWidth >= _matrixHeight * 2)
        displaySideBySideCard(f); // wide & short (128x32, 160x32, 64x32)
    else
        displayStackedCard(f); // square / tall (64x64)
}

// 5x5 radar sprites, centered on the aircraft's pixel. Each shape has a
// hand-drawn north and north-east version; the other six directions are those
// two turned in 90-degree steps, which stays pixel-exact. Rotating a bitmap by
// an arbitrary angle at this size just smears it, so headings snap to 45 deg.
// data/index.html carries a copy of these (RADAR_SPRITES) for the web preview.
static const char *const kChevronN[5] = {"..#..", ".###.", "##.##", "#...#", "....."};
static const char *const kChevronNE[5] = {".....", "####.", "..##.", "...#.", "...#."};
static const char *const kPlaneN[5] = {"..#..", ".###.", "#####", "..#..", ".###."};
static const char *const kPlaneNE[5] = {"....#", "##.#.", "..#..", "##.#.", ".#.#."};

static void drawRadarSprite(Adafruit_GFX *gfx, int16_t cx, int16_t cy, double headingDeg,
                            const char *const north[5], const char *const northEast[5],
                            uint16_t color)
{
    int dir = (int)lround(headingDeg / 45.0) % 8;
    if (dir < 0)
        dir += 8;
    const char *const *sprite = (dir & 1) ? northEast : north;
    const int turns = dir / 2; // quarter turns clockwise
    for (int sy = 0; sy < 5; sy++)
        for (int sx = 0; sx < 5; sx++)
        {
            if (sprite[sy][sx] != '#')
                continue;
            int rx = sx, ry = sy;
            for (int t = 0; t < turns; t++)
            {
                const int nx = 4 - ry;
                ry = rx;
                rx = nx;
            }
            gfx->drawPixel(cx + rx - 2, cy + ry - 2, color);
        }
}

static inline uint16_t scaledRgb565(uint8_t r, uint8_t g, uint8_t b, uint8_t pct)
{
    return rgb565((uint8_t)(r * pct / 100), (uint8_t)(g * pct / 100), (uint8_t)(b * pct / 100));
}

// One aircraft on a radar, in the configured shape, centered on (px, py).
// Shared by the mini radar on each card and the full-panel no-flights radar,
// so the two cannot draw the same aircraft differently. Takes the colour as
// its components because the comet fades it.
static void drawRadarMark(Adafruit_GFX *gfx, int16_t px, int16_t py, double heading,
                          RadarAircraftShape shape, uint8_t r, uint8_t g, uint8_t b)
{
    const uint16_t color = rgb565(r, g, b);
    const bool hasHeading = renderable(heading);
    // Pixel `d` steps along the heading (d < 0 is behind the aircraft).
    auto along = [&](double d, int16_t &ox, int16_t &oy)
    {
        const double a = degreesToRadians(heading);
        ox = px + (int16_t)lround(sin(a) * d);
        oy = py - (int16_t)lround(cos(a) * d);
    };
    switch (shape)
    {
    case RadarAircraftShape::Chevron:
    case RadarAircraftShape::Plane:
        if (hasHeading)
        {
            if (shape == RadarAircraftShape::Chevron)
                drawRadarSprite(gfx, px, py, heading, kChevronN, kChevronNE, color);
            else
                drawRadarSprite(gfx, px, py, heading, kPlaneN, kPlaneNE, color);
            return;
        }
        break; // no heading: plain dot below
    case RadarAircraftShape::Comet:
        if (hasHeading)
        {
            static const uint8_t kFade[4] = {60, 38, 22, 12}; // % brightness, nearest first
            for (int i = 3; i >= 0; i--) // far to near, so brighter pixels win overlaps
            {
                int16_t tx, ty;
                along(-(2.0 + i), tx, ty);
                gfx->drawPixel(tx, ty, scaledRgb565(r, g, b, kFade[i]));
            }
        }
        break;
    case RadarAircraftShape::NoseTick:
        if (hasHeading)
        {
            for (double d = 2.0; d <= 3.0; d += 1.0)
            {
                int16_t tx, ty;
                along(d, tx, ty);
                gfx->drawPixel(tx, ty, color);
            }
        }
        break;
    case RadarAircraftShape::DotTrail:
    default:
        if (hasHeading)
        {
            int16_t tx, ty;
            along(-4.0, tx, ty);
            gfx->drawLine(px, py, tx, ty, color);
        }
        break;
    }
    gfx->fillCircle(px, py, 1, color);
}

void Hub75Display::drawMiniRadar(int16_t x, int16_t y, const FlightInfo &current,
                                 const std::vector<FlightInfo> &flights)
{
    constexpr int16_t box = 36;
    constexpr int16_t center = 18;
    constexpr int16_t radius = 17;
    const uint16_t ring = rgb565(g_settings.radarColorR,
                                 g_settings.radarColorG,
                                 g_settings.radarColorB);
    const uint16_t centerColor = rgb565(g_settings.radarCenterColorR,
                                        g_settings.radarCenterColorG,
                                        g_settings.radarCenterColorB);
    const uint16_t innerColor = rgb565(g_settings.radarInnerColorR,
                                       g_settings.radarInnerColorG,
                                       g_settings.radarInnerColorB);
    const uint16_t bandColor = rgb565(g_settings.radarBandColorR,
                                      g_settings.radarBandColorG,
                                      g_settings.radarBandColorB);
    const double displayRadiusKm = g_settings.radiusKm;
    const double radarRadiusKm = displayRadiusKm;
    const double innerBandKm = min(displayRadiusKm, max(0.0, g_settings.fr24InnerBandKm));
    const RadarAircraftShape shape = (RadarAircraftShape)g_settings.radarAircraftShape;

    _canvas->fillRect(x, y, box, box, 0);
    if (radarRadiusKm > 0)
    {
        _canvas->fillCircle(x + center, y + center, radius, bandColor);
        _canvas->drawCircle(x + center, y + center, radius, ring);
        const int16_t innerRing = max((int16_t)1, (int16_t)lround(radius * innerBandKm / radarRadiusKm));
        _canvas->fillCircle(x + center, y + center,
                            max((int16_t)0, (int16_t)(innerRing - 1)), innerColor);
        _canvas->drawCircle(x + center, y + center, innerRing, ring);
    }
    auto plotAircraft = [&](double lat, double lon, double heading, double distanceKm, bool isCurrent)
    {
        if (radarRadiusKm <= 0 || !renderable(lat) || !renderable(lon) ||
            !std::isfinite(distanceKm) || distanceKm > displayRadiusKm)
            return;
        const double bearing = degreesToRadians(computeBearingDeg(
            g_settings.centerLat, g_settings.centerLon, lat, lon));
        const double distance = radius * distanceKm / radarRadiusKm;
        const int16_t px = x + center + (int16_t)lround(sin(bearing) * distance);
        const int16_t py = y + center - (int16_t)lround(cos(bearing) * distance);
        if (isCurrent)
            drawRadarMark(_canvas, px, py, heading, shape, g_settings.radarActiveColorR,
                          g_settings.radarActiveColorG, g_settings.radarActiveColorB);
        else
            drawRadarMark(_canvas, px, py, heading, shape, g_settings.radarAircraftColorR,
                          g_settings.radarAircraftColorG, g_settings.radarAircraftColorB);
    };

    _canvas->drawPixel(x + center, y + center, centerColor);

    auto plotAircraftPass = [&](bool currentPass)
    {
        if (_radarStates && g_settings.mode == TrackingMode::Area)
        {
            for (const StateVector &flight : *_radarStates)
            {
                const double distanceKm = renderable(flight.distance_km)
                    ? flight.distance_km
                    : haversineKm(g_settings.centerLat, g_settings.centerLon, flight.lat, flight.lon);
                const bool isCurrent = renderable(current.lat) && renderable(current.lon) &&
                                       fabs(current.lat - flight.lat) < 0.00001 &&
                                       fabs(current.lon - flight.lon) < 0.00001;
                if (isCurrent == currentPass)
                    plotAircraft(flight.lat, flight.lon, flight.heading, distanceKm, isCurrent);
            }
        }
        else
        {
            for (const FlightInfo &flight : flights)
            {
                const bool isCurrent = &flight == &current;
                if (isCurrent != currentPass)
                    continue;
                const double distanceKm = renderable(flight.distance_km)
                    ? flight.distance_km
                    : haversineKm(g_settings.centerLat, g_settings.centerLon, flight.lat, flight.lon);
                plotAircraft(flight.lat, flight.lon, flight.heading_deg, distanceKm, isCurrent);
            }
        }
    };

    plotAircraftPass(false);
    plotAircraftPass(true);
}

// "ORD-LAX" style route, preferring IATA codes.
static String iataRoute(const FlightInfo &f)
{
    String o = f.origin.displayCode();
    String d = f.destination.displayCode();
    if (!o.length() && !d.length())
        return String("");
    return o + "-" + d;
}

// Metric formatters. When `unit` is false the unit suffix is dropped (used to
// reclaim width instead of truncating with an ellipsis).
static String miniAlt(double ft, bool unit)
{
    if (!renderable(ft))
        return String("");
    if (ft >= 1000)
    {
        char b[12];
        snprintf(b, sizeof(b), unit ? "%.1fkft" : "%.1fk", ft / 1000.0);
        return String(b);
    }
    return String((long)(ft + 0.5)) + (unit ? "ft" : "");
}

static String miniSpdMph(double kt, bool unit)
{
    if (!renderable(kt))
        return String("");
    return String((long)(kt * 1.15078 + 0.5)) + (unit ? "mph" : "");
}

// Distance from the configured center in the user's selected unit.
static String miniDistance(double km, bool unit = true)
{
    if (!renderable(km))
        return String("");
    double distance = km;
    const char *suffix = unit ? "km" : "";
    if (g_settings.distanceUnit == "mi")
    {
        distance *= 0.6213711922;
        if (unit)
            suffix = "mi";
    }
    else if (g_settings.distanceUnit == "nm")
    {
        distance *= 0.5399568035;
        if (unit)
            suffix = "nm";
    }
    char b[16];
    snprintf(b, sizeof(b), distance < 10.0 ? "%.1f%s" : "%.0f%s", distance, suffix);
    return String(b);
}

static String miniTrk(double deg, bool unit)
{
    if (!renderable(deg))
        return String("");
    long d = ((long)(deg + 0.5)) % 360;
    if (d < 0)
        d += 360;
    return String(d) + (unit ? "deg" : "");
}

static String miniVr(double fpm, bool unit)
{
    if (!renderable(fpm))
        return String("");
    // Without this the sentinel divided by 60 and rounded to zero, so the mini
    // layout printed "0ft/s" -- LEVEL -- for an aircraft AeroAPI had reported as
    // climbing or descending, while formatVerticalRate on every other layout
    // showed CLB/DES for the same flight. Same defect as AirportInfo's display
    // code: one rule, two encodings, one of them wrong.
    if (isDirectionOnlyRate(fpm))
        return directionOnlyRate(fpm);
    long fps = (long)(fpm / 60.0 + (fpm >= 0 ? 0.5 : -0.5));
    return String(fps) + (unit ? "ft/s" : "");
}

// Small per-airline display-name fixups (spacing / branding). Extend as needed —
// keyed by operator ICAO; returns `fallback` unchanged when there's no override.
static String airlineNameOverride(const String &icao, const String &fallback)
{
    if (icao.equalsIgnoreCase("SWR"))
        return String("Swiss Air"); // CDN returns "Swissair"
    return fallback;
}

// Drop the redundant airline-suffix words (the logo conveys it):
//   "United Airlines"   -> "United"
//   "British Airways"   -> "British"
//   "Delta Air Lines"   -> "Delta"      (two-word "Air Line(s)")
// Keeps brand uses of "Air" like "Air France" / "Air China". Returns the original
// if stripping would leave nothing.
static String stripAirlineWords(const String &name)
{
    std::vector<String> toks;
    int start = 0;
    const int n = (int)name.length();
    while (start < n)
    {
        int sp = name.indexOf(' ', start);
        String tok = (sp < 0) ? name.substring(start) : name.substring(start, sp);
        if (tok.length())
            toks.push_back(tok);
        if (sp < 0)
            break;
        start = sp + 1;
    }

    auto lower = [](const String &s)
    { String t = s; t.toLowerCase(); return t; };

    String out;
    for (size_t i = 0; i < toks.size(); ++i)
    {
        String l = lower(toks[i]);
        // Two-word "Air Line"/"Air Lines" — drop both tokens.
        if (l == "air" && i + 1 < toks.size())
        {
            String l2 = lower(toks[i + 1]);
            if (l2 == "lines" || l2 == "line")
            {
                ++i;
                continue;
            }
        }
        // Single-word suffixes.
        if (l == "airline" || l == "airlines" || l == "airway" || l == "airways")
            continue;
        if (out.length())
            out += " ";
        out += toks[i];
    }
    out.trim();
    return out.length() ? out : name;
}

void Hub75Display::displayMiniCard(const FlightInfo &f, const std::vector<FlightInfo> &flights)
{
    const uint16_t color = textColor();

    const DisplayLayout &L0 = g_settings.layout;
    // Logo: 32x32 box at the requested 2px inset.
    const int16_t box = 32;
    const int16_t topY = 4;
    if (L0.showLogo)
        drawLogoOrBadge(f, 2, 2, box, box);
    else
        _lastDrewLogo = false;

    // Three info lines to the right of the logo (airline / route / aircraft); they use
    // the full width when the logo is hidden.
    const int16_t tx = L0.showLogo ? (int16_t)(2 + box + 4) : (int16_t)2; // ~38
    const int16_t radarSize = 36;
    const int16_t radarX = (int16_t)(_matrixWidth - radarSize - 1);
    const int topRight = L0.showRadar ? radarX - 2 : _matrixWidth - 1;
    const int topCols = max(1, (topRight - tx) / 6);
    if (L0.showRadar)
        drawMiniRadar(radarX, 1, f, flights);

    String airline = f.airline_display_name_full.length() ? f.airline_display_name_full
                     : (f.operator_iata.length() ? f.operator_iata
                        : (f.operator_icao.length() ? f.operator_icao : f.operator_code));
    String route = L0.showRoute ? iataRoute(f) : String();
    String type = L0.showAircraft ? f.aircraft_code : String();
    airline = airlineNameOverride(f.operator_icao, airline);
    if (!airline.length())
        airline = f.ident.length() ? f.ident : String("?");
    // When a real logo tile is shown, the "Airlines/Airways" suffix is redundant.
    // drawLogoOrBadge() above set _lastDrewLogo for exactly this flight's tile.
    if (_lastDrewLogo)
        airline = stripAirlineWords(airline);

    // "Dst" labels the center distance on the row below it, right-aligned to it.
    const String dist = L0.showDistance ? miniDistance(f.distance_km) : String();
    const bool showDist = !L0.showRadar && dist.length() &&
                          (int)(route.length() + 1 + dist.length()) <= topCols;
    int topColsAirlineFit = topCols;
    if (showDist)
    {
        const int16_t labelXDist = (int16_t)(_matrixWidth - 3 * 6);
        topColsAirlineFit = (labelXDist - 2 - tx) / 6;
        drawTextLine(labelXDist, topY, String("Dst"), color);
    }

    if (topColsAirlineFit > 0 && L0.showAirlineFlight)
        drawTextLine(tx, topY, truncateToColumns(airline, topColsAirlineFit), color);
    if (route.length())
        drawTextLine(tx, topY + 11, truncateToColumns(route, topCols), color);
    // Right-aligned on the route row; IATA routes are 7 chars but ICAO fallbacks reach 9.
    if (showDist)
        drawTextLine((int16_t)(_matrixWidth - (int)dist.length() * 6), topY + 11, dist, color);
    if (type.length())
        drawTextLine(tx, topY + 22, truncateToColumns(type, topCols), color);

    // Two full-width metric rows at the bottom. If a row doesn't fit, we drop the
    // unit suffixes (mph/ft/deg/...) to reclaim width rather than truncating with
    // an ellipsis — the numbers stay readable.
    const int botCols = (_matrixWidth - 2) / 6;
    const DisplayLayout &L = g_settings.layout;

    auto buildRow1 = [&](bool unit)
    {
        String r;
        if (L.showAltitude)
        {
            String a = miniAlt(f.altitude_ft, unit);
            if (a.length())
                r = "Alt:" + a;
        }
        if (L.showSpeed)
        {
            String s = miniSpdMph(f.groundspeed_kt, unit);
            if (s.length())
                r += (r.length() ? " " : "") + String("Spd:") + s;
        }
        return r;
    };
    // Row 2 is filled from an ORDERED candidate list against the column
    // budget (joinWithinColumns). Order below IS priority: the flight number
    // leads; heading and vertical rate are ambient detail that can be dropped
    // when the row is tight. A candidate that does not fit is skipped rather
    // than truncated, and skipping it does not block a shorter later one.
    auto buildRow2 = [&](bool unit)
    {
        std::vector<String> cands;
        if (L.flightNumberOverVr)
        {
            const String flt = f.ident.length() ? f.ident : f.ident_icao;
            if (flt.length())
                cands.push_back(flt);
        }
        if (L.showHeading)
        {
            const String t = miniTrk(f.heading_deg, unit);
            if (t.length())
                cands.push_back("Trk:" + t);
        }
        if (L.showVerticalRate)
        {
            const String v = miniVr(f.vertical_rate_fpm, unit);
            if (v.length())
                cands.push_back("Vr:" + v);
        }
        if (L.showRadar && L.showDistance)
        {
            const String distance = miniDistance(f.distance_km, unit);
            if (distance.length())
                cands.push_back("Dst:" + distance);
        }
        return joinWithinColumns(cands, botCols);
    };

    String row1 = buildRow1(true);
    if ((int)row1.length() > botCols)
        row1 = buildRow1(false); // drop units instead of "..."
    String row2 = buildRow2(true);
    if ((int)row2.length() > botCols)
        row2 = buildRow2(false);

    // Last-resort clamp, not the normal path: a no-op when the row fits.
    row1 = truncateToColumns(row1, botCols);
    row2 = truncateToColumns(row2, botCols);

    int16_t by = (row1.length() && row2.length()) ? 40 : 44;
    if (row1.length())
    {
        drawTextLine(1, by, row1, color);
        by += 12;
    }
    if (row2.length())
        drawTextLine(1, by, row2, color);

    // Route bar: share of the great-circle origin->destination distance already flown.
    const double routePct = routeProgressPct(f.origin.lat, f.origin.lon,
                                             f.destination.lat, f.destination.lon,
                                             f.lat, f.lon);
    if (g_settings.layout.showProgressBar && std::isfinite(routePct) && progressBarRow() >= 0)
    {
        const int16_t y = progressBarRow();
        const int16_t w = (int16_t)(_matrixWidth - 2);
        _canvas->fillRect(1, y, w, kProgressBarH, progressTrack());
        const int filled = progressFillPixels(routePct, w);
        if (filled > 0)
            _canvas->fillRect(1, y, (int16_t)filled, kProgressBarH, progressGreen());
    }
}

void Hub75Display::displaySideBySideCard(const FlightInfo &f)
{
    const uint16_t color = textColor();

    const int16_t boxW = (_matrixWidth >= 48) ? 16 : (_matrixWidth / 3);
    const int16_t boxH = 16;
    const int16_t boxX = 1;
    const int16_t boxY = (_matrixHeight - boxH) / 2;
    drawLogoOrBadge(f, boxX, boxY, boxW, boxH);

    const int16_t sepX = boxX + boxW + 1;
    _canvas->drawLine(sepX, 1, sepX, _matrixHeight - 2, accentColorFor(operatorAccentKey(f)));

    const int16_t tx = sepX + 2;
    const int maxCols = (_matrixWidth - tx - 1) / 6;

    std::vector<String> lines;
    buildFlightLines(f, lines, /*includeAirline=*/false); // logo conveys the airline
    if (lines.empty())
        lines.push_back(f.ident.length() ? f.ident : String("?"));

    const int16_t totalH = fitLines(lines, maxCols, _matrixHeight);
    int16_t y = (_matrixHeight - totalH) / 2;
    for (const String &ln : lines)
    {
        drawTextLine(tx, y, ln, color);
        y += 9;
    }
}

void Hub75Display::displayStackedCard(const FlightInfo &f)
{
    const uint16_t color = textColor();

    // Bigger logo when there's vertical room (e.g. 64x64 -> 32px box).
    const int16_t boxW = (_matrixHeight >= 48) ? 32 : 16;
    const int16_t boxH = boxW;
    const int16_t boxX = (_matrixWidth - boxW) / 2;
    const int16_t boxY = 2;
    drawLogoOrBadge(f, boxX, boxY, boxW, boxH);

    const int16_t textTop = boxY + boxH + 2;
    const int maxCols = (_matrixWidth - 2) / 6;

    std::vector<String> lines;
    buildFlightLines(f, lines, /*includeAirline=*/false);
    if (lines.empty())
        lines.push_back(f.ident.length() ? f.ident : String("?"));

    const int availH = _matrixHeight - textTop;
    const int16_t totalH = fitLines(lines, maxCols, availH);
    int16_t y = textTop + (availH - totalH) / 2;
    for (const String &ln : lines)
    {
        // Center each line horizontally.
        const int16_t x = (_matrixWidth - (int)ln.length() * 6) / 2;
        drawTextLine(x < 0 ? 0 : x, y, ln, color);
        y += 9;
    }
}

void Hub75Display::displayTextOnlyCard(const FlightInfo &f)
{
    const uint16_t color = textColor();
    _canvas->drawRect(0, 0, _matrixWidth, _matrixHeight, color);

    const int charWidth = 6;
    const int charHeight = 8;
    const int padding = 2;
    const int innerWidth = _matrixWidth - 2 - (2 * padding);
    const int innerHeight = _matrixHeight - 2 - (2 * padding);
    const int maxCols = innerWidth / charWidth;
    const int lineSpacing = 1;

    std::vector<String> lines;
    buildFlightLines(f, lines, /*includeAirline=*/true);
    if (lines.empty())
        lines.push_back(f.ident.length() ? f.ident : String("?"));

    const int perLine = charHeight + lineSpacing;
    int maxLines = (innerHeight + lineSpacing) / perLine;
    if (maxLines < 1)
        maxLines = 1;
    if ((int)lines.size() > maxLines)
        lines.resize(maxLines);

    for (auto &ln : lines)
        ln = truncateToColumns(ln, maxCols);

    const int lineCount = (int)lines.size();
    const int totalTextHeight = lineCount * charHeight + (lineCount - 1) * lineSpacing;
    const int topOffset = 1 + padding + (innerHeight - totalTextHeight) / 2;
    const int16_t startX = 1 + padding;

    int16_t y = topOffset;
    for (const String &ln : lines)
    {
        drawTextLine(startX, y, ln, color);
        y += perLine;
    }
}

void Hub75Display::markFlightsUpdated()
{
    // Bump the data version so the next displayFlights() recomposes even if the
    // cycled index is unchanged (e.g. a fresh fetch at the same single flight).
    ++_dataVersion;
}

void Hub75Display::displayFlights(const std::vector<FlightInfo> &flights)
{
    if (!_canvas)
        return;

    // 1) Run the cycle-advance logic FIRST to decide which card we'd show now.
    //    SIZE_MAX is the "empty list / loading screen" sentinel.
    size_t indexToShow = SIZE_MAX;
    if (!flights.empty())
    {
        const unsigned long now = millis();
        const unsigned long intervalMs = g_settings.cycleSeconds * 1000UL;

        if (flights.size() > 1)
        {
            if (now - _lastCycleMs >= intervalMs)
            {
                _lastCycleMs = now;
                _currentFlightIndex = (_currentFlightIndex + 1) % flights.size();
            }
        }
        else
        {
            _currentFlightIndex = 0;
        }

        indexToShow = _currentFlightIndex % flights.size();
    }

    // 2) Dirty-check: skip the expensive recompose (string formatters + canvas
    //    redraw + blit) when neither the displayed card index nor the data
    //    version changed. A new fetch bumps _dataVersion via markFlightsUpdated();
    //    a cycle advance changes indexToShow; the empty<->non-empty transition is
    //    a change in indexToShow (SIZE_MAX vs a real index). The very first render
    //    composes because _lastComposedVersion(0) != _dataVersion(1).
    //    Exception: the empty-list (SIZE_MAX) animated modes (clock/funfact/
    //    clockfact) must redraw when their frame key changes (current minute for
    //    the clock, fact index for fun facts) even though indexToShow and
    //    _dataVersion are unchanged — otherwise the gate would freeze them.
    // A toast must ERASE itself, not merely appear. showToast() bumps _dataVersion so
    // it paints; without this, expiry changes neither the index nor the version, the
    // gate below returns early, and the toast stays burned on screen until the next
    // cycle advance. Same class of exception as the animated no-flights modes.
    if (_toastUntilMs != 0 && millis() >= _toastUntilMs)
    {
        _toastUntilMs = 0;
        ++_dataVersion; // one more recompose, now without the overlay
    }

    if (indexToShow == _lastComposedIndex && _dataVersion == _lastComposedVersion)
    {
        if (indexToShow != SIZE_MAX)
            return;
        const long key = noFlightsFrameKey();
        if (key < 0 || key == _lastNoFlightsKey)
            return; // static "dots" mode (key < 0) or same frame -> nothing to do
        _lastNoFlightsKey = key;
        // fall through to recompose the animated no-flights screen
    }

    _lastComposedIndex = indexToShow;
    _lastComposedVersion = _dataVersion;
    if (indexToShow == SIZE_MAX)
        _lastNoFlightsKey = noFlightsFrameKey();

    // 3) Compose the card (or no-flights screen for an empty list).
    _canvas->fillScreen(0);

    if (indexToShow != SIZE_MAX)
    {
        displayFlightCard(flights[indexToShow], flights);
    }
    else
    {
        displayNoFlights();
        return; // displayNoFlights presents already
    }

    present();
}

// Decide, once, what the no-flights screen should be showing and what value
// changes exactly when it needs redrawing.
//
// Everything that was duplicated lives here: which mode was configured, which
// half of clockfact's alternation is up, and whether a requested clock is
// actually usable (see utils/ClockValid.h).
Hub75Display::NoFlightsFrame Hub75Display::noFlightsFrame() const
{
    const String &mode = g_settings.layout.noFlightsMode;
    const bool wantClock = (mode == "clock" || mode == "clockfact");
    const bool wantFact = (mode == "funfact" || mode == "clockfact");

    NoFlightsFrame f;
    if (mode == "blank")
    {
        f.screen = NoFlightsFrame::Screen::Blank; // key stays -1: static
        return f;
    }

    // The radar screens. New positions arrive with each fetch, and a fetch
    // already bumps _dataVersion, so the key only has to move with the clock
    // that three of the four layouts show: minute of day, in its own range.
    if (mode.startsWith("radar"))
    {
        f.screen = NoFlightsFrame::Screen::Radar;
        f.radarStyle = mode == "radarinfo"   ? RadarInfo
                       : mode == "radarwide" ? RadarWide
                       : mode == "radarzoom" ? RadarZoom
                                             : RadarCentered;
        f.key = 2000000L;
        const time_t now = time(nullptr);
        if (clockIsSet(now))
        {
            struct tm tmv;
            localtime_r(&now, &tmv);
            f.key += (long)tmv.tm_hour * 60L + tmv.tm_min;
        }
        // The info layout's sweep hand moves between fetches, so each sweep
        // step is its own frame. 1440 keeps it clear of the minute of day.
        if (f.radarStyle == RadarInfo)
            f.key += 1440L * (sweepStep() + 1);
        return f;
    }
    if (!wantClock && !wantFact)
        return f; // "dots" or an unknown value -> static

    // Read millis() ONCE: both halves of clockfact derived their phase from
    // separate reads, which could straddle a rotate boundary.
    const unsigned long ticks = millis() / kNoFlightsRotateMs;
    const size_t factCount = kFunFactCount ? kFunFactCount : 1;
    const size_t factIdx = (size_t)(ticks % factCount);

    const bool clockPhase = (mode != "clockfact") || (ticks % 2 == 0);
    const bool synced = clockIsSet();

    if (wantClock && clockPhase && synced)
    {
        struct tm tmv;
        time_t now = time(nullptr);
        localtime_r(&now, &tmv); // TZ-aware (configTzTime); DST included
        f.screen = NoFlightsFrame::Screen::Clock;
        // Minute of day. The fact key below sits in a separate decade, so a
        // clockfact flip always moves the key even within the same minute.
        f.key = (long)tmv.tm_hour * 60L + tmv.tm_min;
        return f;
    }

    // Fact, either because it was asked for, or because clockfact is on its
    // fact phase, or because a clock was wanted and time is not synced yet.
    if (wantFact || (wantClock && !synced && mode == "clockfact"))
    {
        f.screen = NoFlightsFrame::Screen::Fact;
        f.factIdx = factIdx;
        f.key = 1000000L + (long)factIdx; // distinct decade from the clock key
        return f;
    }

    return f; // plain clock, not synced -> dots, and dots never animate
}

// Where the radar-with-info sweep hand points: one step per kSweepSteps of
// the wait for the next flight check. The last step is north, so the hand
// reaches 12 o'clock when the check is due and stays there while it runs.
static const int kSweepSteps = 90; // 4 degrees each

int Hub75Display::sweepStep() const
{
    if (_fetchState == 2 || _fetchIntervalMs == 0)
        return -1;
    if (_fetchState == 1)
        return kSweepSteps - 1;
    const uint32_t elapsed = (uint32_t)millis() - _fetchStartMs;
    if (elapsed >= _fetchIntervalMs)
        return kSweepSteps - 1;
    return (int)((uint64_t)elapsed * kSweepSteps / _fetchIntervalMs);
}

// Recompose key for the active no-flights mode. -1 means static.
long Hub75Display::noFlightsFrameKey()
{
    return noFlightsFrame().key;
}

// Dispatch the no-flights screen. Composes onto the canvas and presents.
void Hub75Display::displayNoFlights()
{
    const NoFlightsFrame f = noFlightsFrame();
    switch (f.screen)
    {
    case NoFlightsFrame::Screen::Clock:
        drawClockScreen();
        return;
    case NoFlightsFrame::Screen::Fact:
        drawFunFactScreen(f.factIdx);
        return;
    case NoFlightsFrame::Screen::Blank:
        present(); // canvas was cleared by the caller
        return;
    case NoFlightsFrame::Screen::Radar:
        drawRadarScreen(f.radarStyle);
        return;
    case NoFlightsFrame::Screen::Dots:
        break;
    }
    displayLoadingScreen();
}

// "10:42" (compact) or "10:42 AM", in local time. False before NTP has synced,
// in which case the caller leaves the clock off rather than showing 12:00.
static bool radarClock(char *out, size_t outLen, bool withSuffix)
{
    const time_t now = time(nullptr);
    if (!clockIsSet(now))
        return false;
    struct tm tmv;
    localtime_r(&now, &tmv);
    formatClock12(tmv.tm_hour, tmv.tm_min, out, outLen);
    if (!withSuffix)
    {
        char *sp = strchr(out, ' ');
        if (sp)
            *sp = '\0';
    }
    return true;
}

// Eight-point compass name for a bearing in degrees.
static const char *compass8(double bearingDeg)
{
    static const char *const kNames[8] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
    int i = (int)lround(bearingDeg / 45.0) % 8;
    if (i < 0)
        i += 8;
    return kNames[i];
}

/**
 * Full-panel radar for the no-flights screen.
 *
 * The point of it: "no flights" means none inside the DISPLAY radius, but under
 * Flightradar24 the device fetches out to the larger watch radius, so the sky
 * it knows about is often busy. This draws that sky.
 *
 * Range: the watch radius under Flightradar24 in Area mode, otherwise the
 * display radius -- the other sources fetch no further than that, so a larger
 * scope would only be empty space. Zoom shows 60% of that range, but never less
 * than the display radius.
 *
 * Colours come from the LED Radar settings, the same ones the card's mini radar
 * uses: rings, other aircraft, active aircraft (here: the NEAREST one), center
 * point, inside the inner ring, and between the rings. The display-radius ring
 * is drawn at full ring colour and the band and range rings at half, so the
 * boundary that decides what reaches a card stands out.
 */
void Hub75Display::drawRadarScreen(uint8_t style)
{
    if (!_canvas)
        return;
    const int16_t W = (int16_t)_matrixWidth;
    const int16_t H = (int16_t)_matrixHeight;

    const bool fr24 = g_settings.mode == TrackingMode::Area &&
                      g_settings.positionSource == PositionSource::FlightRadar24;
    const double displayKm = max(0.1, g_settings.radiusKm);
    // Same clamping main.cpp applies when it picks the FR24 polling band.
    const double fullKm = fr24 ? max(displayKm, g_settings.fr24WatchRadiusKm) : displayKm;
    const double outerKm = min(fullKm, max(displayKm, g_settings.fr24OuterBandKm));
    const double innerKm = min(displayKm, max(0.0, g_settings.fr24InnerBandKm));

    // The info panel needs ~10 text columns beside the scope; on a panel too
    // narrow for that, fall back to the centered layout rather than overlap.
    const int16_t rScope = (int16_t)max(4, H / 2 - 1); // 31 on a 64-row panel
    if (style == RadarInfo && W < 2 * rScope + 4 + 36)
        style = RadarCentered;

    int16_t cx = W / 2;
    const int16_t cy = H / 2;
    double rangeKm = fullKm;
    switch (style)
    {
    case RadarInfo:
        cx = rScope + 1;
        break;
    case RadarZoom:
        rangeKm = max(displayKm, fullKm * 0.6);
        break;
    default:
        break;
    }
    // Wide scales the range to the half-WIDTH, so north and south run off the
    // panel; every other layout fits the whole circle into the height.
    const double pxPerKm = (style == RadarWide ? (W / 2 - 1) : rScope) / rangeKm;
    const int16_t rRim = (int16_t)lround(rangeKm * pxPerKm);

    const uint16_t ring = rgb565(g_settings.radarColorR, g_settings.radarColorG, g_settings.radarColorB);
    const uint16_t ringDim = scaledRgb565(g_settings.radarColorR, g_settings.radarColorG,
                                          g_settings.radarColorB, 50);
    const uint16_t centerColor = rgb565(g_settings.radarCenterColorR, g_settings.radarCenterColorG,
                                        g_settings.radarCenterColorB);
    const uint16_t innerColor = rgb565(g_settings.radarInnerColorR, g_settings.radarInnerColorG,
                                       g_settings.radarInnerColorB);
    const uint16_t bandColor = rgb565(g_settings.radarBandColorR, g_settings.radarBandColorG,
                                      g_settings.radarBandColorB);
    const uint16_t rimTickColor = rgb565(255, 160, 0); // amber: "farther out, this way"
    const RadarAircraftShape shape = (RadarAircraftShape)g_settings.radarAircraftShape;

    // ---- Scope ----
    _canvas->fillScreen(0);
    _canvas->fillCircle(cx, cy, rRim, bandColor);
    const int16_t rInner = (int16_t)lround(innerKm * pxPerKm);
    if (rInner > 1)
        _canvas->fillCircle(cx, cy, rInner - 1, innerColor);
    auto drawRing = [&](double km, uint16_t color)
    {
        const int16_t r = (int16_t)lround(km * pxPerKm);
        if (r > 1 && r <= rRim)
            _canvas->drawCircle(cx, cy, r, color);
    };
    drawRing(rangeKm, ringDim);
    if (fr24)
        drawRing(outerKm, ringDim);
    drawRing(innerKm, ringDim);
    drawRing(displayKm, ring);
    _canvas->drawPixel(cx, cy, centerColor);
    _canvas->drawPixel(cx - 1, cy, centerColor);
    _canvas->drawPixel(cx + 1, cy, centerColor);
    _canvas->drawPixel(cx, cy - 1, centerColor);
    _canvas->drawPixel(cx, cy + 1, centerColor);

    // ---- Aircraft ----
    // Only Area mode has radar positions; in Flights mode the list is empty
    // and the scope stays clear.
    struct Blip
    {
        double km;
        double bearing;
        const StateVector *s;
    };
    std::vector<Blip> blips;
    if (_radarStates && g_settings.mode == TrackingMode::Area)
    {
        blips.reserve(_radarStates->size());
        for (const StateVector &s : *_radarStates)
        {
            if (!renderable(s.lat) || !renderable(s.lon))
                continue;
            const double km = renderable(s.distance_km)
                                  ? s.distance_km
                                  : haversineKm(g_settings.centerLat, g_settings.centerLon, s.lat, s.lon);
            const double brg = renderable(s.bearing_deg)
                                   ? s.bearing_deg
                                   : computeBearingDeg(g_settings.centerLat, g_settings.centerLon, s.lat, s.lon);
            blips.push_back({km, brg, &s});
        }
    }
    size_t nearest = SIZE_MAX;
    for (size_t i = 0; i < blips.size(); i++)
        if (nearest == SIZE_MAX || blips[i].km < blips[nearest].km)
            nearest = i;

    auto plot = [&](const Blip &b, bool isNearest)
    {
        const double a = degreesToRadians(b.bearing);
        if (b.km <= rangeKm)
        {
            const int16_t px = cx + (int16_t)lround(sin(a) * b.km * pxPerKm);
            const int16_t py = cy - (int16_t)lround(cos(a) * b.km * pxPerKm);
            if (isNearest)
                drawRadarMark(_canvas, px, py, b.s->heading, shape, g_settings.radarActiveColorR,
                              g_settings.radarActiveColorG, g_settings.radarActiveColorB);
            else
                drawRadarMark(_canvas, px, py, b.s->heading, shape, g_settings.radarAircraftColorR,
                              g_settings.radarAircraftColorG, g_settings.radarAircraftColorB);
        }
        else if (style == RadarZoom)
        {
            // A 3-pixel tick on the inside of the rim, pointing at the aircraft.
            for (int k = 0; k < 3; k++)
                _canvas->drawPixel(cx + (int16_t)lround(sin(a) * (rRim - k)),
                                   cy - (int16_t)lround(cos(a) * (rRim - k)), rimTickColor);
        }
    };
    // Radar-with-info only: a sweep hand that turns once per fetch interval
    // and reaches north when the next flight check is due. Drawn before the
    // aircraft so it never hides one. A short fading trail follows it.
    const int sweep = style == RadarInfo ? sweepStep() : -1;
    if (sweep >= 0)
    {
        const double deg = (sweep + 1) * (360.0 / kSweepSteps);
        for (int t = 3; t >= 0; t--)
        {
            const double a = degreesToRadians(deg - t * 7.0);
            const uint8_t lv = (uint8_t)(220 - t * 55);
            _canvas->drawLine(cx, cy, cx + (int16_t)lround(sin(a) * (rRim - 1)),
                              cy - (int16_t)lround(cos(a) * (rRim - 1)), rgb565(0, lv, lv / 2));
        }
    }
    for (size_t i = 0; i < blips.size(); i++)
        if (i != nearest)
            plot(blips[i], false);
    if (nearest != SIZE_MAX)
        plot(blips[nearest], true); // last, so it sits on top

    // ---- Text ----
    const uint16_t text = textColor();
    const uint16_t dim = scaledRgb565(g_settings.textColorR, g_settings.textColorG,
                                      g_settings.textColorB, 55);
    const int16_t bottomY = (int16_t)(H - 8);
    auto rightAligned = [&](int16_t y, const String &s, uint16_t color, bool backed)
    {
        const int16_t x = (int16_t)(W - 1 - (int16_t)s.length() * 6);
        if (backed)
            _canvas->fillRect(x - 1, y - 1, (int16_t)s.length() * 6 + 1, 9, 0);
        drawTextLine(x, y, s, color);
    };
    auto leftAligned = [&](int16_t y, const String &s, uint16_t color, bool backed)
    {
        if (backed)
            _canvas->fillRect(0, y - 1, (int16_t)s.length() * 6 + 2, 9, 0);
        drawTextLine(1, y, s, color);
    };

    char clockBuf[9]; // "12:00 AM" + NUL
    const String count = String((unsigned)blips.size()) + " AC";
    String nearestShort; // "4.6NE"
    if (nearest != SIZE_MAX)
        nearestShort = miniDistance(blips[nearest].km, false) + compass8(blips[nearest].bearing);

    switch (style)
    {
    case RadarInfo:
    {
        const int16_t tx = (int16_t)(2 * rScope + 4);
        const int cols = (W - tx) / 6;
        if (radarClock(clockBuf, sizeof(clockBuf), true))
            drawTextLine(tx, 1, truncateToColumns(String(clockBuf), cols), text);
        if (nearest == SIZE_MAX)
        {
            // "No aircraft" is 11 characters and the panel beside a 128x64
            // scope fits 10, so it showed as "No air...". Same wording as
            // the populated case instead.
            drawTextLine(tx, 14, truncateToColumns(String("0 in range"), cols), dim);
            break;
        }
        {
            // "12 in range" is 11 characters and the panel beside a 128x64
            // scope fits 10. Wrap at the last space that fits, into the empty
            // row above "Nearest", rather than cutting it to "12 in r...".
            const String inRange = String((unsigned)blips.size()) + " in range";
            int sp = -1;
            if ((int)inRange.length() > cols)
                for (int i = 0; i <= cols && i < (int)inRange.length(); i++)
                    if (inRange[i] == ' ')
                        sp = i;
            if (sp > 0)
            {
                // Two pixels higher than one line, so "range" doesn't touch
                // "Nearest" at y=30.
                drawTextLine(tx, 12, inRange.substring(0, sp), dim);
                drawTextLine(tx, 20, truncateToColumns(inRange.substring(sp + 1), cols), dim);
            }
            else
                drawTextLine(tx, 14, truncateToColumns(inRange, cols), dim);
        }
        drawTextLine(tx, 30, truncateToColumns(String("Nearest"), cols), dim);
        const StateVector &s = *blips[nearest].s;
        const String ident = s.callsign.length()       ? s.callsign
                             : s.registration.length() ? s.registration
                                                       : s.icao24;
        drawTextLine(tx, 40, truncateToColumns(ident, cols), text);
        drawTextLine(tx, 50,
                     truncateToColumns(miniDistance(blips[nearest].km) + " " +
                                           compass8(blips[nearest].bearing),
                                       cols),
                     text);
        break;
    }
    case RadarWide:
        // The scope fills the panel here, so the text gets a black backing.
        if (radarClock(clockBuf, sizeof(clockBuf), false))
            leftAligned(1, String(clockBuf), text, true);
        rightAligned(bottomY, count, dim, true);
        break;
    default: // RadarCentered and RadarZoom: one item per corner
        if (radarClock(clockBuf, sizeof(clockBuf), false))
            leftAligned(1, String(clockBuf), text, false);
        rightAligned(1, count, text, false);
        leftAligned(bottomY, miniDistance(rangeKm), dim, false);
        if (nearestShort.length())
            rightAligned(bottomY, nearestShort, text, false);
        break;
    }

    present();
}

// Large centered HH:MM with a "Mon Jun 17" date line below. Caller guarantees
// time is synced.
void Hub75Display::drawClockScreen()
{
    const uint16_t color = textColor();

    // One localtime_r replaces the hand-rolled offset + wrap + day-shift this used to
    // do (and which the date line below did differently, on a shifted time_t). libc
    // owns the zone via configTzTime, so DST is handled and the date can never
    // disagree with the time.
    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);

    char timeBuf[9]; // "12:00 AM" = 8 + NUL
    formatClock12(tmv.tm_hour, tmv.tm_min, timeBuf, sizeof(timeBuf));

    char dateBuf[16];
    strftime(dateBuf, sizeof(dateBuf), "%a %b %d", &tmv);

    // Pick a clock text size that fits the panel width (6x8 glyphs scale by size).
    uint8_t ts = 2;
    const int glyphs = (int)strlen(timeBuf);
    if (_matrixWidth >= glyphs * 6 * 3 && _matrixHeight >= 8 * 3 + 10)
        ts = 3;
    if (_matrixWidth < glyphs * 6 * 2)
        ts = 1;
    const int tW = (int)strlen(timeBuf) * 6 * ts; // "3:45 PM" / "12:00 AM" vary in width
    const int tH = 8 * ts;

    const bool haveDate = (_matrixHeight >= tH + 10);
    const int blockH = haveDate ? (tH + 2 + 8) : tH;
    int16_t ty = (_matrixHeight - blockH) / 2;
    if (ty < 0)
        ty = 0;
    int16_t tx = (_matrixWidth - tW) / 2;
    if (tx < 0)
        tx = 0;

    _canvas->setTextSize(ts);
    drawTextLine(tx, ty, String(timeBuf), color);
    _canvas->setTextSize(1);

    if (haveDate)
    {
        const int dW = (int)strlen(dateBuf) * 6;
        int16_t dx = (_matrixWidth - dW) / 2;
        if (dx < 0)
            dx = 0;
        drawTextLine(dx, ty + tH + 2, String(dateBuf), color);
    }
    present();
}

// Rotating, word-wrapped fun fact, vertically centered. Wraps on spaces into
// lines of at most maxCols columns; a single over-long word is truncated.
void Hub75Display::drawFunFactScreen(size_t factIdx)
{
    if (kFunFactCount == 0)
    {
        displayLoadingScreen();
        return;
    }
    const uint16_t color = textColor();
    // Which fact is decided by noFlightsFrame(), not re-derived here: this was a
    // third read of millis() that had to land on the same rotation as the
    // recompose key's.
    const size_t idx = factIdx % kFunFactCount;
    const String fact = String(kFunFacts[idx]);

    const int charWidth = 6, charHeight = 8, lineSpacing = 2;
    int maxCols = (_matrixWidth - 2) / charWidth;
    if (maxCols < 1)
        maxCols = 1;

    // Greedy word-wrap into lines of <= maxCols columns.
    std::vector<String> lines;
    String cur;
    int start = 0;
    const int n = (int)fact.length();
    while (start < n)
    {
        int sp = fact.indexOf(' ', start);
        String word = (sp < 0) ? fact.substring(start) : fact.substring(start, sp);
        if ((int)word.length() > maxCols) // single word too long: hard-truncate
            word = truncateToColumns(word, maxCols);
        if (cur.length() == 0)
            cur = word;
        else if ((int)(cur.length() + 1 + word.length()) <= maxCols)
            cur += " " + word;
        else
        {
            lines.push_back(cur);
            cur = word;
        }
        if (sp < 0)
            break;
        start = sp + 1;
    }
    if (cur.length())
        lines.push_back(cur);

    // Clamp to what fits vertically.
    const int perLine = charHeight + lineSpacing;
    int maxLines = (_matrixHeight + lineSpacing) / perLine;
    if (maxLines < 1)
        maxLines = 1;
    if ((int)lines.size() > maxLines)
        lines.resize(maxLines);

    const int count = (int)lines.size();
    const int totalH = count * charHeight + (count - 1) * lineSpacing;
    int16_t y = (_matrixHeight - totalH) / 2;
    if (y < 0)
        y = 0;
    for (const String &ln : lines)
    {
        int16_t x = (_matrixWidth - (int)ln.length() * charWidth) / 2;
        if (x < 0)
            x = 0;
        drawTextLine(x, y, ln, color);
        y += perLine;
    }
    present();
}

void Hub75Display::displayLoadingScreen()
{
    if (!_canvas)
        return;

    _canvas->fillScreen(0);

    const uint16_t color = textColor();
    _canvas->drawRect(0, 0, _matrixWidth, _matrixHeight, color);

    const int charWidth = 6;
    const int charHeight = 8;
    const String loadingText = "...";
    const int textWidth = loadingText.length() * charWidth;

    const int16_t x = (_matrixWidth - textWidth) / 2;
    const int16_t y = (_matrixHeight - charHeight) / 2 - 2;

    drawTextLine(x, y, loadingText, color);
    present();
}

// Branded boot splash: a small plane glyph above a centered "FlightWall"
// wordmark, with a "live flight tracker" tagline when there's vertical room.
// Everything is laid out from _matrixWidth/_matrixHeight and clamped, so it is
// safe on 64x32 / 128x32 / 64x64 / 128x64 (and degrades gracefully on anything
// smaller). When space is tight we drop the tagline first, then the glyph.
void Hub75Display::displaySplash(const String &bottomLine)
{
    if (!_canvas)
        return;

    _canvas->fillScreen(0);

    const uint16_t color = textColor();
    const uint16_t accent = rgb565(90, 130, 200); // dimmer steel-blue for the glyph

    const int charW = 6, charH = 8; // 6x8 GFX font, unscaled
    const String wordmark = "FlightWall";
    const String tagline = "live flight tracker";

    // Pick the largest wordmark text size that fits the panel width, capped at 2.
    // Fall back to size 1 on narrow panels (e.g. 64-wide can't fit 10 glyphs at 2x).
    uint8_t ts = 1;
    if (_matrixWidth >= (int)wordmark.length() * charW * 2)
        ts = 2;
    const int wmW = (int)wordmark.length() * charW * ts;
    const int wmH = charH * ts;

    // Glyph and tagline are optional; include them only if the combined block fits
    // vertically. Glyph ~13px tall incl. spacing; tagline 8px + 2px gap.
    const int glyphH = 8, glyphGap = 3;   // vertical room a glyph adds above wordmark
    const int tagW = (int)tagline.length() * charW;
    const bool tagFits = (tagW <= _matrixWidth);

    // Decide what to include, dropping tagline then glyph until the block fits.
    bool showTag = tagFits;
    bool showGlyph = true;
    auto blockHeight = [&]() {
        int h = wmH;
        if (showGlyph)
            h += glyphH + glyphGap;
        if (showTag)
            h += charH + 2;
        return h;
    };
    // The bottom line takes the last text row, so the block centers in the
    // space above it. Only on panels tall enough to keep the tagline too.
    const bool showBottom = bottomLine.length() && _matrixHeight >= 48 &&
                            (int)bottomLine.length() * charW <= _matrixWidth;
    const int areaH = showBottom ? _matrixHeight - (charH + 1) : _matrixHeight;
    if (blockHeight() > areaH)
        showTag = false;
    if (blockHeight() > areaH)
        showGlyph = false;

    int16_t y = (int16_t)((areaH - blockHeight()) / 2);
    if (y < 0)
        y = 0;

    // 1) Plane glyph (top-view silhouette) drawn from primitives, centered.
    if (showGlyph)
    {
        const int gw = 14, gh = glyphH;            // glyph bounding box
        int16_t gx = (int16_t)((_matrixWidth - gw) / 2);
        if (gx < 0)
            gx = 0;
        const int16_t cy = (int16_t)(y + gh / 2); // fuselage centerline
        // Fuselage (nose at right): a horizontal body with a pointed nose.
        _canvas->fillRect(gx + 2, cy - 1, 9, 2, accent);
        _canvas->fillTriangle(gx + 11, cy - 1, gx + 11, cy + 1, gx + 13, cy, accent);
        // Main wings (swept back) as two triangles meeting at the fuselage.
        _canvas->fillTriangle(gx + 6, cy, gx + 2, cy - 4, gx + 8, cy, accent);
        _canvas->fillTriangle(gx + 6, cy, gx + 2, cy + 4, gx + 8, cy, accent);
        // Tailplane (small fins near the tail at the left).
        _canvas->fillTriangle(gx + 3, cy, gx + 1, cy - 2, gx + 4, cy, accent);
        _canvas->fillTriangle(gx + 3, cy, gx + 1, cy + 2, gx + 4, cy, accent);
        y += gh + glyphGap;
    }

    // 2) Wordmark, horizontally centered.
    {
        int16_t wx = (int16_t)((_matrixWidth - wmW) / 2);
        if (wx < 0)
            wx = 0;
        _canvas->setTextSize(ts);
        drawTextLine(wx, y, wordmark, color);
        _canvas->setTextSize(1);
        y += wmH;
    }

    // 3) Tagline (dimmer), horizontally centered, if it still fits.
    if (showTag)
    {
        int16_t txx = (int16_t)((_matrixWidth - tagW) / 2);
        if (txx < 0)
            txx = 0;
        drawTextLine(txx, y + 2, tagline, accent);
    }

    // 4) Bottom line, dim gray, on the last text row.
    if (showBottom)
    {
        const int bw = (int)bottomLine.length() * charW;
        drawTextLine((int16_t)((_matrixWidth - bw) / 2), (int16_t)(_matrixHeight - charH),
                     bottomLine, rgb565(110, 118, 130));
    }

    present();
}

// Startup checklist. Chosen in the boot-screen mockups, December 4, 2026
// (docs/design-decisions.md). Laid out for 128x64; shorter panels drop the
// separator and the footer, and narrow ones drop the details that don't fit.
void Hub75Display::displayBoot(const String &version, const BootLine lines[3],
                               const String &footer, bool footerWarn)
{
    if (!_canvas)
        return;
    _canvas->fillScreen(0);

    const uint16_t white = rgb565(255, 255, 255), soft = rgb565(150, 160, 175),
                   dim = rgb565(60, 66, 76), amber = rgb565(255, 170, 0),
                   green = rgb565(30, 200, 90), red = rgb565(230, 50, 40),
                   steel = rgb565(90, 130, 200);
    const int W = _matrixWidth, H = _matrixHeight;
    const bool tall = H >= 64;
    auto textW = [](const String &s) { return (int)s.length() * 6; };

    // Header: plane glyph, wordmark, version on the right.
    int16_t hx = 0;
    if (W >= 96)
    {
        const int16_t gx = 1, cy = 4;
        _canvas->fillRect(gx + 2, cy - 1, 9, 2, steel);
        _canvas->fillTriangle(gx + 11, cy - 1, gx + 11, cy + 1, gx + 13, cy, steel);
        _canvas->fillTriangle(gx + 6, cy, gx + 2, cy - 4, gx + 8, cy, steel);
        _canvas->fillTriangle(gx + 6, cy, gx + 2, cy + 4, gx + 8, cy, steel);
        _canvas->fillTriangle(gx + 3, cy, gx + 1, cy - 2, gx + 4, cy, steel);
        _canvas->fillTriangle(gx + 3, cy, gx + 1, cy + 2, gx + 4, cy, steel);
        hx = 18;
    }
    const String word = "FlightWall";
    if (hx + textW(word) <= W)
        drawTextLine(hx, tall ? 1 : 0, word, white);
    const String ver = "v" + version;
    if (hx + textW(word) + 6 + textW(ver) <= W)
        drawTextLine(W - textW(ver), tall ? 1 : 0, ver, soft);
    if (tall)
        _canvas->drawFastHLine(0, 11, W, dim);

    // Rows.
    static const char *const kNames[3] = {"WiFi", "Clock", "Flights"};
    const int16_t top = tall ? 15 : 8, pitch = tall ? 11 : 8;
    for (int i = 0; i < 3; i++)
    {
        const int16_t y = top + i * pitch;
        const BootLine &ln = lines[i];
        // A 5x5 mark: check, cross, three dots, or an empty box.
        switch (ln.state)
        {
        case BootLine::Done:
            _canvas->drawLine(2, y + 3, 3, y + 5, green);
            _canvas->drawLine(3, y + 5, 6, y + 1, green);
            _canvas->drawLine(3, y + 4, 6, y, green);
            break;
        case BootLine::Failed:
            _canvas->drawLine(2, y + 1, 6, y + 5, red);
            _canvas->drawLine(6, y + 1, 2, y + 5, red);
            break;
        case BootLine::Working:
            for (int k = 0; k < 3; k++)
                _canvas->drawPixel(2 + k * 2, y + 5, amber);
            break;
        default:
            _canvas->drawRect(2, y + 1, 5, 5, dim);
            break;
        }
        const String name = kNames[i];
        drawTextLine(11, y, name, ln.state == BootLine::Waiting ? dim : white);
        // A detail cut short ("10" for "10:42 AM") misleads, so it's shown
        // whole or not at all.
        const int room = W - (11 + textW(name) + 6);
        if (ln.detail.length() && textW(ln.detail) <= room)
            drawTextLine(W - textW(ln.detail), y, ln.detail, ln.state == BootLine::Failed ? red : soft);
    }

    // Footer.
    if (tall && footer.length())
    {
        const String f = truncateToColumns(footer, W / 6);
        drawTextLine((W - textW(f)) / 2, 56, f, footerWarn ? amber : dim);
    }
    present();
}

// Side-view airliner, nose to the right: tail fin up, wing below the body. A
// top view read as an arrow at this size (tried in the mockups, 2026-12-02).
static const char *const kUpdatePlaneLarge[11] = {
    "...............",
    "##.............",
    "###............",
    "####...........",
    "##############.",
    "###############",
    ".#############.",
    "....#####......",
    ".....####......",
    "......##.......",
    "...............",
};
static const char *const kUpdatePlaneSmall[7] = {
    "#.........",
    "##........",
    "#########.",
    "##########",
    "..#####...",
    "...##.....",
    "..........",
};

// Firmware update progress, designed as option A on 2026-12-02 ("runway"):
// amber UPDATING, the version when known, a runway bar whose edge lights turn
// green behind a rolling plane, and "42% . Don't unplug". Scales down for
// 32-row panels, and to a single line under 24 rows.
void Hub75Display::displayUpdating(int pct, const String &toVersion)
{
    if (!_canvas)
        return;
    if (pct < 0)
        pct = 0;
    if (pct > 100)
        pct = 100;

    const uint16_t white = rgb565(255, 255, 255), soft = rgb565(150, 160, 175),
                   dim = rgb565(60, 66, 76), amber = rgb565(255, 170, 0),
                   green = rgb565(30, 200, 90), dkgreen = rgb565(6, 40, 16),
                   asphalt = rgb565(18, 20, 24);
    const int W = _matrixWidth, H = _matrixHeight;
    _canvas->fillScreen(0);

    auto textW = [](const String &s, int size) { return (int)s.length() * 6 * size - size; };
    auto centered = [&](int16_t y, const String &s, uint16_t c, uint8_t size)
    {
        const int w = textW(s, size);
        _canvas->setTextSize(size);
        drawTextLine((int16_t)(w < W ? (W - w) / 2 : 0), y, s, c);
        _canvas->setTextSize(1);
    };
    const String pctText = pct >= 100 ? String("Restarting") : String(pct) + "%";

    if (H < 24) // text-only strips
    {
        centered((int16_t)((H - 8) / 2), pct >= 100 ? pctText : String("UPDATING ") + pctText, amber, 1);
        present();
        return;
    }

    const bool tall = H >= 64;
    const String title = "UPDATING";
    const uint8_t ts = (tall && W >= textW(title, 2)) ? 2 : 1;
    const int yTitle = tall ? 2 : 0;
    const int yBar = tall ? 33 : 10;
    const int RH = tall ? 13 : 9;
    const int yFoot = tall ? 53 : 23;
    centered((int16_t)yTitle, title, amber, ts);
    if (tall && toVersion.length())
    {
        const String v = toVersion[0] == 'v' ? toVersion : String("v") + toVersion;
        centered(20, String("to ") + v, white, 1);
    }

    // Runway: asphalt, a dashed centerline, edge lights every 5 columns.
    const int X = W >= 128 ? 6 : 2, RW = W - 2 * X;
    const int lit = RW * pct / 100;
    _canvas->fillRect(X, yBar, RW, RH, asphalt);
    for (int x = X + 3; x < X + RW - 4; x += 8)
        _canvas->drawFastHLine(x, yBar + RH / 2, 4, dim);
    if (lit)
    {
        _canvas->fillRect(X, yBar, lit, RH, dkgreen);
        _canvas->drawFastHLine(X, yBar + RH / 2, lit, green);
    }
    for (int x = X + 1; x < X + RW; x += 5)
    {
        const uint16_t c = x < X + lit ? green : dim;
        _canvas->drawPixel(x, yBar, c);
        _canvas->drawPixel(x, yBar + RH - 1, c);
    }

    // The plane, nose at the leading edge of the lit part.
    const char *const *sprite = tall ? kUpdatePlaneLarge : kUpdatePlaneSmall;
    const int sw = (int)strlen(sprite[0]), sh = tall ? 11 : 7;
    int px = X + lit - sw + 1;
    if (px < X)
        px = X;
    if (px > X + RW - sw)
        px = X + RW - sw;
    const int py = yBar + (RH - sh) / 2;
    for (int r = 0; r < sh; r++)
        for (int k = 0; k < sw; k++)
            if (sprite[r][k] == '#')
                _canvas->drawPixel(px + k, py + r, white);

    // "42%  .  Don't unplug" when it fits, otherwise just the percentage.
    const String note = "Don't unplug";
    const int lw = textW(pctText, 1), nw = textW(note, 1);
    if (pct < 100 && lw + 11 + nw <= W)
    {
        const int x = (W - (lw + 11 + nw)) / 2;
        drawTextLine((int16_t)x, (int16_t)yFoot, pctText, white);
        _canvas->fillRect(x + lw + 5, yFoot + 3, 2, 2, dim); // the font has no middle dot
        drawTextLine((int16_t)(x + lw + 11), (int16_t)yFoot, note, soft);
    }
    else
    {
        centered((int16_t)yFoot, pctText, white, 1);
    }
    present();
}

void Hub75Display::displayMessage(const String &message)
{
    if (!_canvas)
        return;

    _canvas->fillScreen(0);

    const int charWidth = 6;
    const int charHeight = 6;
    const int lineSpacing = 3;
    const int maxCols = _matrixWidth / charWidth;

    // Split on '\n' so a caller can pass several lines. It used to render one
    // truncated line, which silently cut its only real caller: "Setup: " plus
    // the AP name is 23 characters against the 21 that fit, so the setup screen
    // read "Setup: FlightWall-Set" -- a network name that does not exist.
    std::vector<String> lines;
    int start = 0;
    while (start <= (int)message.length())
    {
        int nl = message.indexOf('\n', start);
        if (nl < 0)
        {
            lines.push_back(message.substring(start));
            break;
        }
        lines.push_back(message.substring(start, nl));
        start = nl + 1;
    }

    const int n = (int)lines.size();
    const int blockH = n * charHeight + (n - 1) * lineSpacing;
    int16_t y = (int16_t)((_matrixHeight - blockH) / 2);
    if (y < 0)
        y = 0;

    for (const String &ln : lines)
    {
        drawTextLine(0, y, truncateToColumns(ln, maxCols), textColor());
        y += (int16_t)(charHeight + lineSpacing);
    }
    present();
}

void Hub75Display::showLoading()
{
    displayLoadingScreen();
}
