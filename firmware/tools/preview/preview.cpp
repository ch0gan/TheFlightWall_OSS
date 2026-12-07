// FlightWall LED panel preview.
//
// Compiles the firmware's real drawing code (adapters/Hub75Display.cpp) on a PC,
// draws sample screens with made-up flights, and saves each one as a PNG that
// looks like the LED panel (8x8 screen pixels per LED, with a dark gap).
//
// Build and run with tools/preview/preview.ps1. Usage: preview OUT_DIR DATA_DIR
//
// To add a scene, add a line to buildScenes(): a file name, a caption, a panel
// size, and a function that draws on the Hub75Display it is given.
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <functional>
#include <string>
#include <vector>

#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>
#include <LittleFS.h>

#include "adapters/Hub75Display.h"
#include "core/Settings.h"

// -------------------------------------------------------- firmware stand-ins

// The firmware's settings global (core/Settings.cpp pulls in Secrets.h and the
// network stack, so it is not compiled here). Every scene starts from the
// defaults in core/Settings.h.
Settings g_settings;

// The fake clock: scenes set it, so animation timing is the same on every run.
static uint32_t g_ms = 0;
uint32_t millis() { return g_ms; }

// 10:42 AM Thursday 15 Jan 2026 in New York (15:42 UTC). The firmware's zone
// string is set in main() below. January is outside daylight saving, so the
// result is the same whichever way the C runtime reads the rules.
static const time_t kFixedNow = 1768491720;
time_t preview_time(time_t *out)
{
    if (out)
        *out = kFixedNow;
    return kFixedNow;
}

// ---------------------------------------------------------------- PNG output

static uint32_t crc32(const uint8_t *p, size_t n, uint32_t crc = 0)
{
    static uint32_t table[256];
    if (!table[1])
    {
        for (uint32_t i = 0; i < 256; i++)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    }
    crc = ~crc;
    while (n--)
        crc = table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

static void put32(std::vector<uint8_t> &v, uint32_t x)
{
    for (int s = 24; s >= 0; s -= 8)
        v.push_back((x >> s) & 0xFF);
}

static void chunk(FILE *f, const char *type, const std::vector<uint8_t> &data)
{
    std::vector<uint8_t> buf;
    put32(buf, (uint32_t)data.size());
    buf.insert(buf.end(), type, type + 4);
    buf.insert(buf.end(), data.begin(), data.end());
    uint32_t crc = crc32(buf.data() + 4, buf.size() - 4);
    put32(buf, crc);
    fwrite(buf.data(), 1, buf.size(), f);
}

// Uncompressed ("stored") deflate keeps this tool free of a zlib dependency.
static bool writePng(const std::string &path, const std::vector<uint8_t> &rgb, int w, int h)
{
    FILE *f = fopen(path.c_str(), "wb");
    if (!f)
        return false;
    static const uint8_t sig[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    fwrite(sig, 1, sizeof(sig), f);

    std::vector<uint8_t> ihdr;
    put32(ihdr, w);
    put32(ihdr, h);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0}); // 8-bit RGB
    chunk(f, "IHDR", ihdr);

    std::vector<uint8_t> raw;
    raw.reserve((size_t)h * (w * 3 + 1));
    for (int y = 0; y < h; y++)
    {
        raw.push_back(0); // filter: none
        raw.insert(raw.end(), rgb.begin() + (size_t)y * w * 3, rgb.begin() + (size_t)(y + 1) * w * 3);
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw)
    {
        a = (a + c) % 65521;
        b = (b + a) % 65521;
    }
    for (size_t off = 0; off < raw.size() || off == 0; off += 65535)
    {
        size_t n = std::min<size_t>(65535, raw.size() - off);
        z.push_back(off + n >= raw.size() ? 1 : 0);
        z.push_back(n & 0xFF);
        z.push_back(n >> 8);
        z.push_back(~n & 0xFF);
        z.push_back((~n >> 8) & 0xFF);
        z.insert(z.end(), raw.begin() + off, raw.begin() + off + n);
        if (off + n >= raw.size())
            break;
    }
    put32(z, (b << 16) | a);
    chunk(f, "IDAT", z);
    chunk(f, "IEND", {});
    fclose(f);
    return true;
}

// Each LED becomes a 7x7 square with a 1-pixel dark gap, like the real panel.
static const int SCALE = 8;
static bool saveLed(const MatrixPanel_I2S_DMA &panel, const std::string &path, int &outW, int &outH)
{
    const int pw = panel.previewWidth(), ph = panel.previewHeight();
    outW = pw * SCALE;
    outH = ph * SCALE;
    std::vector<uint8_t> rgb((size_t)outW * outH * 3, 6);
    for (int y = 0; y < ph; y++)
    {
        for (int x = 0; x < pw; x++)
        {
            uint16_t c = panel.previewPixels()[(size_t)y * pw + x];
            uint8_t r = ((c >> 11) & 0x1F) * 255 / 31, g = ((c >> 5) & 0x3F) * 255 / 63, bl = (c & 0x1F) * 255 / 31;
            if (!c)
                r = g = bl = 22; // unlit LED
            for (int dy = 0; dy < SCALE - 1; dy++)
                for (int dx = 0; dx < SCALE - 1; dx++)
                {
                    size_t i = ((size_t)(y * SCALE + dy) * outW + (x * SCALE + dx)) * 3;
                    rgb[i] = r;
                    rgb[i + 1] = g;
                    rgb[i + 2] = bl;
                }
        }
    }
    return writePng(path, rgb, outW, outH);
}

// --------------------------------------------------------------- sample data

static AirportInfo airport(const char *icao, const char *iata, double lat, double lon)
{
    AirportInfo a;
    a.code_icao = icao;
    a.code_iata = iata;
    a.lat = lat;
    a.lon = lon;
    return a;
}

static const AirportInfo JFK = airport("KJFK", "JFK", 40.6413, -73.7781);
static const AirportInfo LAX = airport("KLAX", "LAX", 33.9416, -118.4085);
static const AirportInfo ORD = airport("KORD", "ORD", 41.9742, -87.9073);

// United JFK->LAX, cruising over Missouri, about halfway.
static FlightInfo unitedFlight()
{
    FlightInfo f;
    f.ident = "UA1523";
    f.ident_icao = "UAL1523";
    f.operator_iata = "UA";
    f.operator_icao = "UAL";
    f.airline_display_name_full = "United Airlines";
    f.origin = JFK;
    f.destination = LAX;
    f.aircraft_code = "B739";
    f.altitude_ft = 36000;
    f.groundspeed_kt = 451;
    f.heading_deg = 272;
    f.vertical_rate_fpm = 0;
    f.distance_km = 6.8;
    f.lat = 39.3;
    f.lon = -95.0;
    return f;
}

// Delta LAX->JFK, a few km from the configured center, on approach.
static FlightInfo deltaFlight()
{
    FlightInfo f;
    f.ident = "DL402";
    f.ident_icao = "DAL402";
    f.operator_iata = "DL";
    f.operator_icao = "DAL";
    f.airline_display_name_full = "Delta Air Lines";
    f.origin = LAX;
    f.destination = JFK;
    f.aircraft_code = "A321";
    f.altitude_ft = 2800;
    f.groundspeed_kt = 168;
    f.heading_deg = 250;
    f.vertical_rate_fpm = -700;
    f.distance_km = 2.9;
    f.lat = 40.6613;
    f.lon = -73.7450;
    return f;
}

// Omni Air has no tile in data/logos, so this shows the two-letter code badge.
static FlightInfo noLogoFlight()
{
    FlightInfo f;
    f.ident = "OY8815";
    f.ident_icao = "OAE8815";
    f.operator_iata = "OY";
    f.operator_icao = "OAE";
    f.airline_display_name_full = "Omni Air International";
    f.origin = ORD;
    f.destination = JFK;
    f.aircraft_code = "B763";
    f.altitude_ft = 24000;
    f.groundspeed_kt = 402;
    f.heading_deg = 95;
    f.vertical_rate_fpm = -1500;
    f.distance_km = 8.1;
    f.lat = 41.1;
    f.lon = -76.4;
    return f;
}

// A private Cessna: no operator, so the built-in _CESSNA tile is used.
static FlightInfo privateFlight()
{
    FlightInfo f;
    f.ident = "N172SP";
    f.ident_icao = "N172SP";
    f.is_private = true;
    f.aircraft_code = "C172";
    f.aircraft_icon_class = "cessna";
    f.altitude_ft = 2400;
    f.groundspeed_kt = 98;
    f.heading_deg = 45;
    f.vertical_rate_fpm = 0;
    f.distance_km = 4.2;
    return f;
}

// An aircraft `km` from the configured center on compass bearing `bearingDeg`.
static StateVector aircraftAt(const char *callsign, double km, double bearingDeg, double headingDeg)
{
    StateVector s;
    s.callsign = callsign;
    s.icao24 = "a1b2c3";
    s.heading = headingDeg;
    const double rad = bearingDeg * 3.14159265358979 / 180.0;
    s.lat = g_settings.centerLat + (km / 111.19) * cos(rad);
    s.lon = g_settings.centerLon + (km / (111.19 * cos(g_settings.centerLat * 3.14159265358979 / 180.0))) * sin(rad);
    return s;
}

// A busy sky inside the 10 km display radius.
static std::vector<StateVector> nearbySky()
{
    return {
        aircraftAt("DAL402", 2.3, 40, 250),
        aircraftAt("JBU615", 4.8, 125, 300),
        aircraftAt("N172SP", 6.5, 215, 20),
        aircraftAt("UAL1523", 8.1, 305, 95),
        aircraftAt("AAL88", 9.0, 10, 180),
        aircraftAt("SWA2210", 3.6, 260, 135),
    };
}

// ---------------------------------------------------------------- scenes

struct Geometry
{
    uint16_t resX, resY; // one panel module
    uint8_t chain;       // modules in a row
};
static const Geometry P128x64 = {64, 64, 2}; // the firmware default: Mini card
static const Geometry P128x32 = {64, 32, 2}; // side-by-side card
static const Geometry P64x64 = {64, 64, 1};  // stacked card
static const Geometry P64x32 = {64, 32, 1};
static const Geometry P128x8 = {64, 8, 2}; // under 16 rows: text-only card

struct Scene
{
    std::string file;
    std::string caption;
    Geometry geo;
    std::function<void(Hub75Display &)> draw;
};

// Backs setRadarStates(): it keeps a pointer, so the vector must outlive the draw.
static std::vector<StateVector> g_sky;

static void showCard(Hub75Display &d, const FlightInfo &f)
{
    d.displayFlights({f});
}

static void showNoFlights(Hub75Display &d, const char *mode, const std::vector<StateVector> &sky,
                          uint32_t ms = 0)
{
    g_settings.layout.noFlightsMode = mode;
    g_sky = sky;
    d.setRadarStates(&g_sky);
    g_ms = ms;
    d.displayFlights({});
}

static std::vector<Scene> buildScenes()
{
    std::vector<Scene> s;
    s.push_back({"splash", "Splash screen at boot, with the fork and version", P128x64, [](Hub75Display &d)
                 { d.displaySplash("ch0gan fork v1.0.1"); }});
    s.push_back({"splash-128x32", "Splash screen on a 128x32 panel (no room for the bottom line)", P128x32, [](Hub75Display &d)
                 { d.displaySplash("ch0gan fork v1.0.1"); }});
    s.push_back({"splash-small", "Splash screen on a 64x32 panel", P64x32, [](Hub75Display &d)
                 { d.displaySplash("ch0gan fork v1.0.1"); }});
    s.push_back({"loading", "Loading screen (showLoading)", P128x64, [](Hub75Display &d)
                 { d.showLoading(); }});
    s.push_back({"message-wifi", "Status message: WiFi OK and the IP address", P128x64, [](Hub75Display &d)
                 { d.displayMessage("WiFi OK\n192.168.1.42"); }});
    s.push_back({"message-setup", "Status message: setup access point", P128x64, [](Hub75Display &d)
                 { d.displayMessage("Setup: FlightWall-Setup\n192.168.4.1"); }});

    // Boot checklist (displayBoot): the states main.cpp's drawBoot() produces.
    using BL = Hub75Display::BootLine;
    s.push_back({"boot-wifi", "Boot: joining WiFi", P128x64, [](Hub75Display &d)
                 {
                     BL l[3];
                     l[0] = {BL::Working, "Robot Jail"};
                     d.displayBoot("1.0.1", l, "", false);
                 }});
    s.push_back({"boot-clock", "Boot: WiFi connected, setting the clock", P128x64, [](Hub75Display &d)
                 {
                     BL l[3];
                     l[0] = {BL::Done, "-56 dBm"};
                     l[1] = {BL::Working, ""};
                     d.displayBoot("1.0.1", l, "192.168.40.197", false);
                 }});
    s.push_back({"boot-flights", "Boot: first flight check", P128x64, [](Hub75Display &d)
                 {
                     BL l[3];
                     l[0] = {BL::Done, "-56 dBm"};
                     l[1] = {BL::Done, "10:42 AM"};
                     l[2] = {BL::Working, "FR24"};
                     d.displayBoot("1.0.1", l, "192.168.40.197", false);
                 }});
    s.push_back({"boot-ready", "Boot: first flight check succeeded; held for 1 s", P128x64, [](Hub75Display &d)
                 {
                     BL l[3];
                     l[0] = {BL::Done, "-56 dBm"};
                     l[1] = {BL::Done, "10:42 AM"};
                     l[2] = {BL::Done, "3 found"};
                     d.displayBoot("1.0.1", l, "192.168.40.197", false);
                 }});
    s.push_back({"boot-failed", "Boot: flight check failed, retrying", P128x64, [](Hub75Display &d)
                 {
                     BL l[3];
                     l[0] = {BL::Done, "-56 dBm"};
                     l[1] = {BL::Done, "10:42 AM"};
                     l[2] = {BL::Failed, "retry 2"};
                     d.displayBoot("1.0.1", l, "FR24 didn't answer", true);
                 }});
    s.push_back({"boot-noclock", "Boot: clock not set after 10 s; the flight check runs anyway", P128x64, [](Hub75Display &d)
                 {
                     BL l[3];
                     l[0] = {BL::Done, "-56 dBm"};
                     l[1] = {BL::Waiting, "syncing"};
                     l[2] = {BL::Working, "FR24"};
                     d.displayBoot("1.0.1", l, "192.168.40.197", false);
                 }});
    s.push_back({"boot-128x32", "Boot: first flight check on a 128x32 panel", P128x32, [](Hub75Display &d)
                 {
                     BL l[3];
                     l[0] = {BL::Done, "-56 dBm"};
                     l[1] = {BL::Done, "10:42 AM"};
                     l[2] = {BL::Working, "FR24"};
                     d.displayBoot("1.0.1", l, "192.168.40.197", false);
                 }});
    s.push_back({"boot-64x32", "Boot: first flight check on a 64x32 panel", P64x32, [](Hub75Display &d)
                 {
                     BL l[3];
                     l[0] = {BL::Done, "-56 dBm"};
                     l[1] = {BL::Done, "10:42 AM"};
                     l[2] = {BL::Working, "FR24"};
                     d.displayBoot("1.0.1", l, "192.168.40.197", false);
                 }});

    s.push_back({"card-mini", "Mini card, 128x64 (default settings)", P128x64, [](Hub75Display &d)
                 { showCard(d, unitedFlight()); }});
    s.push_back({"card-mini-radar", "Mini card with the radar turned on", P128x64, [](Hub75Display &d)
                 {
                     g_settings.layout.showRadar = true;
                     g_sky = nearbySky();
                     g_sky[0].lat = deltaFlight().lat; // the card's own aircraft, drawn in the active colour
                     g_sky[0].lon = deltaFlight().lon;
                     d.setRadarStates(&g_sky);
                     showCard(d, deltaFlight());
                 }});
    s.push_back({"card-mini-nologo", "Mini card, airline with no logo tile (code badge)", P128x64, [](Hub75Display &d)
                 { showCard(d, noLogoFlight()); }});
    s.push_back({"card-mini-private", "Mini card, private aircraft (built-in Cessna tile)", P128x64, [](Hub75Display &d)
                 { showCard(d, privateFlight()); }});
    s.push_back({"card-sidebyside", "Side-by-side card, 128x32", P128x32, [](Hub75Display &d)
                 { showCard(d, unitedFlight()); }});
    s.push_back({"card-sidebyside-nologo", "Side-by-side card, no logo tile (code badge)", P128x32, [](Hub75Display &d)
                 { showCard(d, noLogoFlight()); }});
    s.push_back({"card-stacked", "Stacked card, 64x64", P64x64, [](Hub75Display &d)
                 { showCard(d, unitedFlight()); }});
    s.push_back({"card-stacked-nologo", "Stacked card, no logo tile (code badge)", P64x64, [](Hub75Display &d)
                 { showCard(d, noLogoFlight()); }});
    s.push_back({"card-textonly", "Text-only card, 128x8 (panel under 16 rows)", P128x8, [](Hub75Display &d)
                 { showCard(d, unitedFlight()); }});

    s.push_back({"updating", "Firmware update, 42%, new version known", P128x64, [](Hub75Display &d)
                 { d.displayUpdating(42, "1.2.0"); }});
    s.push_back({"updating-noversion", "Firmware update from a PC upload (version unknown), 8%", P128x64, [](Hub75Display &d)
                 { d.displayUpdating(8); }});
    s.push_back({"updating-done", "Firmware update finished: restarting", P128x64, [](Hub75Display &d)
                 { d.displayUpdating(100, "1.2.0"); }});
    s.push_back({"updating-128x32", "Firmware update on a 128x32 panel, 63%", P128x32, [](Hub75Display &d)
                 { d.displayUpdating(63, "1.2.0"); }});
    s.push_back({"updating-64x32", "Firmware update on a 64x32 panel, 63%", P64x32, [](Hub75Display &d)
                 { d.displayUpdating(63); }});
    s.push_back({"updating-64x64", "Firmware update on a 64x64 panel, 63%", P64x64, [](Hub75Display &d)
                 { d.displayUpdating(63, "1.2.0"); }});
    s.push_back({"noflights-clock", "No flights: clock (10:42 AM, EST5EDT)", P128x64, [](Hub75Display &d)
                 { showNoFlights(d, "clock", {}); }});
    s.push_back({"noflights-funfact", "No flights: fun fact", P128x64, [](Hub75Display &d)
                 { showNoFlights(d, "funfact", {}, 7000 * 0); }});
    s.push_back({"noflights-funfact-2", "No flights: another fun fact", P128x64, [](Hub75Display &d)
                 { showNoFlights(d, "funfact", {}, 7000 * 6); }});
    s.push_back({"noflights-radar", "No flights: radar (centered)", P128x64, [](Hub75Display &d)
                 { showNoFlights(d, "radar", nearbySky()); }});
    // Sweep hand: checks every 30 s, started at 100000 ms.
    s.push_back({"noflights-radarinfo", "No flights: radar with info panel, next check in 24 of 30 s", P128x64, [](Hub75Display &d)
                 { d.setFetchTiming(0, 100000, 30000); showNoFlights(d, "radarinfo", nearbySky(), 106000); }});
    s.push_back({"noflights-radarinfo-late", "No flights: radar with info panel, next check in 6 of 30 s", P128x64, [](Hub75Display &d)
                 { d.setFetchTiming(0, 100000, 30000); showNoFlights(d, "radarinfo", nearbySky(), 124000); }});
    s.push_back({"noflights-radarinfo-checking", "No flights: radar with info panel, check running (sweep at north)", P128x64, [](Hub75Display &d)
                 { d.setFetchTiming(1, 100000, 30000); showNoFlights(d, "radarinfo", nearbySky(), 131000); }});
    s.push_back({"noflights-radarinfo-busy", "No flights: radar with info panel, 12 aircraft (count wraps)", P128x64, [](Hub75Display &d)
                 {
                     std::vector<StateVector> sky = nearbySky();
                     for (int i = 0; i < 6; i++)
                         sky.push_back(aircraftAt(("N" + std::to_string(100 + i)).c_str(), 5.0 + i * 0.7, 30 + i * 55, 90));
                     d.setFetchTiming(0, 100000, 30000);
                     showNoFlights(d, "radarinfo", sky, 106000);
                 }});
    s.push_back({"noflights-radarinfo-nosweep", "No flights: radar with info panel, sweep hand turned off", P128x64, [](Hub75Display &d)
                 {
                     g_settings.layout.radarSweep = false;
                     d.setFetchTiming(0, 100000, 30000);
                     showNoFlights(d, "radarinfo", nearbySky(), 106000);
                 }});
    s.push_back({"noflights-radarinfo-empty", "No flights: radar with info panel, empty sky", P128x64, [](Hub75Display &d)
                 { d.setFetchTiming(0, 100000, 30000); showNoFlights(d, "radarinfo", {}, 115000); }});
    s.push_back({"noflights-radarwide", "No flights: radar scaled to the panel width", P128x64, [](Hub75Display &d)
                 { showNoFlights(d, "radarwide", nearbySky()); }});
    s.push_back({"noflights-radarzoom", "No flights: radar zoomed, Flightradar24 range (amber ticks = farther out)", P128x64, [](Hub75Display &d)
                 {
                     g_settings.positionSource = PositionSource::FlightRadar24;
                     std::vector<StateVector> sky = nearbySky();
                     sky.push_back(aircraftAt("BAW178", 13.0, 70, 220));
                     sky.push_back(aircraftAt("AFR22", 16.0, 160, 330));
                     sky.push_back(aircraftAt("DLH401", 18.5, 300, 45));
                     showNoFlights(d, "radarzoom", sky);
                 }});

    s.push_back({"noflights-radarinfo-nm", "No flights: radar with info panel, nm, 12 aircraft in a 7.5nm watch radius (count wraps)", P128x64, [](Hub75Display &d)
                 {
                     g_settings.distanceUnit = "nm";
                     g_settings.positionSource = PositionSource::FlightRadar24;
                     g_settings.radiusKm = 5.556;
                     g_settings.fr24WatchRadiusKm = 13.89;
                     std::vector<StateVector> sky = nearbySky();
                     for (int i = 0; i < 6; i++)
                         sky.push_back(aircraftAt(("N" + std::to_string(100 + i)).c_str(), 5.0 + i * 0.7, 30 + i * 55, 90));
                     d.setFetchTiming(0, 100000, 30000);
                     showNoFlights(d, "radarinfo", sky, 106000);
                 }});

    s.push_back({"toast", "Toast over a Mini card (showToast)", P128x64, [](Hub75Display &d)
                 {
                     d.showToast("Mode: Clock");
                     showCard(d, unitedFlight());
                 }});
    return s;
}

// ------------------------------------------------------------------- main

int main(int argc, char **argv)
{
    if (argc < 3)
    {
        fprintf(stderr, "usage: preview OUT_DIR DATA_DIR\n");
        return 2;
    }
    const std::string outDir = argv[1];
    LittleFS.setRoot(argv[2]);

    _putenv("TZ=EST5EDT,M3.2.0,M11.1.0");
    _tzset();

    std::string html =
        "<!doctype html><meta charset='utf-8'><title>FlightWall panel preview</title>"
        "<body style='background:#222;color:#ddd;font-family:sans-serif;margin:20px'>"
        "<h1>FlightWall panel preview</h1>"
        "<p>Drawn by the firmware's real adapters/Hub75Display.cpp. Each LED is an 8x8 block.</p>";

    int index = 0;
    for (const Scene &sc : buildScenes())
    {
        g_settings = Settings();
        g_settings.panelResX = sc.geo.resX;
        g_settings.panelResY = sc.geo.resY;
        g_settings.panelChain = sc.geo.chain;
        g_ms = 700700;

        Hub75Display display;
        display.initialize();
        sc.draw(display);

        const MatrixPanel_I2S_DMA *panel = MatrixPanel_I2S_DMA::previewCurrent();
        if (!panel)
        {
            fprintf(stderr, "no panel for %s\n", sc.file.c_str());
            return 1;
        }
        char name[128];
        snprintf(name, sizeof(name), "%02d-%s.png", ++index, sc.file.c_str());
        int w = 0, h = 0;
        if (!saveLed(*panel, outDir + "/" + name, w, h))
        {
            fprintf(stderr, "cannot write %s\n", name);
            return 1;
        }
        printf("%s  (%dx%d LEDs)\n", name, panel->previewWidth(), panel->previewHeight());
        html += "<h2>" + sc.caption + " <small style='color:#888'>(" + name + ", " +
                std::to_string(panel->previewWidth()) + "x" + std::to_string(panel->previewHeight()) +
                ")</small></h2><img src='" + name + "'>";
    }

    FILE *f = fopen((outDir + "/index.html").c_str(), "w");
    if (!f)
    {
        fprintf(stderr, "cannot write index.html\n");
        return 1;
    }
    fputs(html.c_str(), f);
    fclose(f);
    return 0;
}
