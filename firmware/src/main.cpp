/*
Purpose: Firmware entry point for ESP32 (FlightWall Mini parity build).

Boot flow:
- Mount LittleFS + load runtime Settings (or seed from compile-time defaults).
- Initialize the LED matrix display.
- Connect to WiFi (STA) using saved credentials; if none/failed, fall back to a
  setup Access Point ("FlightWall-Setup") so the user can configure over the web.
- Start the configuration & control web server (replaces the mobile app).
- Start NTP for the brightness scheduler.

Run loop:
- Service the web server (settings edits, status, WiFi scan, restart).
- Periodically fetch + enrich flights (Area or Flights mode) and render them.
- Apply scheduled brightness based on local time.
- React to settings changes / restart requests from the web UI.
*/
#include <vector>
#include <atomic>
#include <utility>
#include <algorithm>
#include <time.h>
#include <WiFi.h>
#include "esp_netif.h"
#include "esp_wifi.h"
// Direct includes so PlatformIO's LDF adds these bundled framework libraries to
// the build (it does not always follow them through project headers).
#include <WebServer.h>
#include <DNSServer.h>
#include <LittleFS.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <ArduinoJson.h>
#include "core/Settings.h"
#include "core/ApiCallStats.h"
#include "core/ClockLog.h"
#include "utils/ClockValid.h"
#include "utils/ClockFormat.h"
#include "config/WiFiConfiguration.h"
#include "core/FirmwareUpdater.h"
#include "core/HttpJson.h"
#include "esp_heap_caps.h"
#include "esp_task_wdt.h"
#include "esp_system.h"
#include "adapters/OpenSkyFetcher.h"
#include "adapters/FlightRadar24Fetcher.h"
#include "adapters/AdsbLolFetcher.h"
#include "adapters/AeroAPIFetcher.h"
#include "adapters/AdsbdbFetcher.h"
#include "core/FlightDataFetcher.h"
#include "core/WebConfigServer.h"
#include "core/RadioDiag.h"
#include "core/SerialConsole.h"
#include "adapters/Hub75Display.h"
#include "adapters/LightSensor.h"
#include "adapters/Buttons.h"
#include "utils/FetchCadence.h"
#include "utils/IdleWhenDark.h"
#include "utils/BrightnessLadder.h"
#include "adapters/GeoLocator.h"

static HttpJson g_http;
static OpenSkyFetcher g_openSky;
static FlightRadar24Fetcher g_fr24;
// Keyless position source (the default).
static AdsbLolFetcher g_adsbLol;
static AeroAPIFetcher g_aeroApi;
static AdsbdbFetcher g_adsbdb;
static FlightDataFetcher *g_fetcher = nullptr;
static Hub75Display g_display;
static WebConfigServer g_web;
static SerialConsole g_console;
static LightSensor g_light;
static Buttons g_buttons;
// Button state. g_manualBrightness == -1 means "no override".
static int g_manualBrightness = -1;
static bool g_panelOff = false;
static uint32_t g_lastAutoStateKey = 0;
static unsigned long g_settingsDirtyMs = 0;
static unsigned long g_lastLightMs = 0;

static const char *kMdnsHostname = "flightwall"; // reachable at http://flightwall.local
static bool g_apMode = false;
static bool g_arduinoOtaEnabled = false;
static unsigned long g_wifiDownSinceMs = 0; // for the runtime reconnect/AP-fallback watchdog
// When the setup AP started, for the bounded-retry watchdog below. Zero means
// "not counting" -- either we are not in AP mode, or there are no credentials to
// retry with and the AP must stay up indefinitely.
static unsigned long g_apSinceMs = 0;
// When the setup AP came up, and whether its panel DMA has been stopped yet.
// Separate from g_apSinceMs above, which is the bounded-retry watchdog and gets
// zeroed the moment there are no credentials -- exactly the case this runs in.
static unsigned long g_apStartedMs = 0;
static bool g_apDmaStopped = false;
// How long the CURRENT lit period lasts. Starts at the 30s opener and becomes a
// full minute for every later one; see the duty-cycle block in loop().
static unsigned long g_apPanelLitMs = 0;
// Last countdown redraw, so the lit panel ticks once a second.
static unsigned long g_apCountdownMs = 0;
// How long the panel keeps showing the setup instructions before its DMA is
// halted.
//
// The panel is the only place the AP name is written down, so it has to be
// readable first -- but the HUB75 DMA is also the prime suspect for why clients
// cannot associate. This project has already caught that DMA starving the radio
// once (commit 4218dc0, where it was corrupting TLS in station mode), and the
// setup AP is worse off than station mode: it has to beacon and answer auth
// frames on a schedule it does not control. Measured from a laptop beside the
// wall, the AP appeared in roughly one scan in three -- a healthy AP is in all
// of them.
//
// 30s: long enough to read a short SSID and an IP off the wall, short enough
// that nobody is standing there waiting.
static const unsigned long kApDmaOffAfterMs = 30UL * 1000UL;
// ...then the panel comes BACK for a minute out of every six, so the wall is
// never permanently blank while someone is trying to set it up. A dark panel
// with no explanation is indistinguishable from a dead one, which is why the
// screen says what it is doing rather than just going out.
//
// Five minutes dark is the part that matters: that is when the radio has the
// bus to itself and a client can actually associate. The minute of light is
// for a person who walked up late and needs the network name again -- it will
// make joining hard for that minute, and the on-screen note says so.
static const unsigned long kApPanelDarkMs = 5UL * 60UL * 1000UL;
static const unsigned long kApPanelLitMs = 60UL * 1000UL;

// How long the setup AP may hold a device that HAS credentials before rebooting
// to retry STA. Long enough to finish provisioning by hand, short enough that a
// router that came up late does not strand the panel for the evening.
static const unsigned long kApRetryAfterMs = 10UL * 60UL * 1000UL;
static unsigned long g_lastFetchMs = 0;
// Check now is ignored this soon after a check, matching the web button.
static const unsigned long kCheckNowGapMs = 5000;
static unsigned long g_lastRenderMs = 0;
static bool g_firstFetchDone = false;

// ---- Boot checklist (Hub75Display::displayBoot) ----
// The panel shows the checklist from power-on until the first SUCCESSFUL flight
// fetch, even one that finds no aircraft. Before this, the no-flights screen came
// up while the first fetch was still in flight, which read as "empty sky".
static bool g_booting = true;
static uint8_t g_bootWifi = 0;         // BootLine::State for the WiFi row
static unsigned long g_bootWifiOkMs = 0; // when WiFi connected; starts the clock wait
// How long the first fetch waits for the clock. The radar screens don't need
// the time, so a slow NTP server doesn't hold the wall up for longer than this.
static const unsigned long kBootClockWaitMs = 10000;
// Set when the first fetch succeeds. The checklist stays up this long after,
// with Flights checked, so the last check mark can actually be seen.
static unsigned long g_bootReadyMs = 0;
static const unsigned long kBootReadyHoldMs = 1000;
static int g_appliedBrightness = -1;
static std::vector<FlightInfo> g_lastFlights;
static uint8_t g_consecutiveFailures = 0;      // drives the fetch backoff
static unsigned long g_lastGoodFetchMs = 0;    // for the stale-data cutoff
// Whether the previous loop pass suppressed fetching because the panel was dark.
// Only used to detect the WAKE edge; see utils/IdleWhenDark.h.
static bool g_fetchSuppressed = false;
static uint8_t g_consecutiveEmpty = 0;         // successful fetches that returned nothing

// How many consecutive empty-but-successful fetches to see before believing the sky
// really is empty. A rate-limited Flightradar24 reply is HTTP 200 carrying valid JSON
// with the scalar keys and no flight rows, so it is indistinguishable from an empty
// bounding box by content — full_count is FR24's GLOBAL tracked count, not ours. At 2
// the cost is one extra cycle of stale data over a genuinely quiet sky; at 1 (i.e.
// disabled) a throttled source flips the wall between flights and noFlightsMode every
// cycle. Deliberately NOT routed through g_consecutiveFailures: that would back the
// poll interval out to 5 minutes over a quiet sky and delay the first real arrival.

static const char *kSetupApSsid = "FlightWall-Setup";

// What the wall says while it is waiting to be set up. Kept to <=21 columns a
// line (128px / 6px per char) so nothing is truncated.
static String setupScreenText(unsigned long secsToDark)
{
    String out = String("Join wifi:\n") + kSetupApSsid + "\nhttp://192.168.4.1\n";
    // A countdown rather than a static "sleeps in a bit": the panel going black
    // is the single most alarming thing this device does, and someone standing
    // in front of it needs to know it is about to happen, not be told
    // afterwards that it was deliberate.
    out += (secsToDark > 0) ? ("dark in " + String(secsToDark) + "s") : String("going dark now");
    out += "\n(dark = wifi works)";
    return out;
}


// ---- Helpers --------------------------------------------------------------

// 2.4GHz regulatory domain. The channel COUNT differs by role, and that
// difference is the whole reason this takes a parameter.
//
// As a STATION, 13: the device must be able to see and join a router whose
// auto-channel landed on 12 or 13. Nothing is transmitted there unprompted --
// the router is the one beaconing -- and US routers do occasionally land there.
//
// As an ACCESS POINT, 11. Under POLICY_MANUAL this country info goes into our
// OWN beacons, and "US" advertising 13 channels is not a valid US regulatory
// domain: the US permits 1-11. A client that enforces country IEs (Apple's do,
// strictly) can refuse or badly delay association to an AP whose beacon
// contradicts itself -- and the device cannot see that happening. From here the
// AP is up, healthy, serving, and simply nobody arrives; both an iPhone and a
// laptop took minutes or timed out against the 13-channel beacon.
//
// The AP channel itself was never the problem, which is what the previous
// comment here reasoned about ("AP defaults to a 1-11 channel anyway") -- true,
// and beside the point, because what the beacon ADVERTISES is the country IE.
static const uint8_t kStaChannels = 13; // join a router on 12/13
static const uint8_t kApChannels = 11;  // beacon a domain the US actually has

static void applyWifiRegion(uint8_t nchan)
{
    wifi_country_t ctry = {};
    ctry.cc[0] = 'U';
    ctry.cc[1] = 'S';
    ctry.cc[2] = '\0';
    ctry.schan = 1;
    ctry.nchan = nchan;
    ctry.policy = WIFI_COUNTRY_POLICY_MANUAL;
    esp_wifi_set_country(&ctry);
}

/** Defined below; called once the STA lease is up. */
static void useReliableDns();
/** Defined below; starts the radio BEFORE the panel, for clean RF calibration. */
static bool beginWifiSta();
/** Defined below; waits for the association beginWifiSta() started. */
static bool awaitWifiSta();

/**
 * Bring the radio up and START associating. Returns false only when there is
 * nothing configured to associate with.
 *
 * SPLIT FROM THE WAIT, AND CALLED BEFORE THE PANEL IS INITIALISED, because the
 * ESP32 performs its RF CALIBRATION when the WiFi radio starts. Do that while
 * the panel's I2S DMA is already switching and the calibration is measured
 * against the panel's own noise -- and the resulting values are kept for the
 * whole session, so a bad calibration is a bad radio until the next reboot.
 *
 * That fits what this project has been unable to explain: transmit degraded
 * while RSSI stays healthy (receive does not depend on the calibration the way
 * transmit does), a fault that persists until reboot, differs between boots,
 * and differs between two boards that each calibrate independently. It also
 * explains why the July build failed identically -- it has the same ordering,
 * so no amount of bisecting firmware was ever going to find it.
 *
 * Upstream guidance for this exact library:
 * github.com/mrcodetastic/ESP32-HUB75-MatrixPanel-DMA/discussions/656 --
 * "Initialize WiFi before starting the DMA library to allow proper RF
 * calibration."
 */
static bool beginWifiSta()
{
    if (!g_settings.hasWifi())
        return false;

    // BEFORE WiFi.begin(), or the first association's events are missed --
    // which are exactly the ones that matter on a board that fails at boot.
    RadioDiag::begin();

    WiFi.mode(WIFI_STA);
    applyWifiRegion(kStaChannels); // unlock ch 12-13 before associating
    WiFi.setAutoReconnect(true); // recover transient drops without a reboot
    WiFi.persistent(false);
    // Modem sleep OFF. arduino-esp32 defaults _sleepEnabled to WIFI_PS_MIN_MODEM on
    // every target except the S2 (WiFiGeneric.cpp: the #if CONFIG_IDF_TARGET_ESP32S2
    // branch is the ONLY one that gets WIFI_PS_NONE), so the S3 sleeps between DTIM
    // beacons unless told otherwise. That parks the radio mid-TLS-handshake and is a
    // prime suspect for the outbound connect timeouts and mid-handshake resets we
    // see while inbound LAN requests are unaffected. This is mains-powered on a wall;
    // the ~20-30mA it costs buys nothing here.
    WiFi.setSleep(false);
    // No displayMessage() here any more: the panel does not exist yet at this
    // point in setup(), which is the entire purpose of the split.
    WiFi.begin(g_settings.wifiSsid.c_str(), g_settings.wifiPassword.c_str());
    return true;
}

/**
 * Wait for the association begun by beginWifiSta(). Safe to call with the panel
 * already running -- association is not calibration.
 */
static bool awaitWifiSta()
{
    if (!g_settings.hasWifi())
        return false;
    Serial.print("Connecting to WiFi");
    int attempts = 0;
    while (WiFi.status() != WL_CONNECTED && attempts < 150) // 150 * 200ms = 30s
    {
        delay(200);
        Serial.print(".");
        attempts++;
    }
    Serial.println();
    if (WiFi.status() == WL_CONNECTED)
        useReliableDns();
    return WiFi.status() == WL_CONNECTED;
}

/**
 * Point the resolver at public DNS instead of whatever DHCP handed out.
 *
 * MEASURED, not precautionary. With CORE_DEBUG_LEVEL raised to INFO, the
 * failing fetch cycles turned out to be neither TLS nor TCP:
 *
 *   [E][WiFiGeneric.cpp:1583] hostByName(): DNS Failed for api.adsb.lol
 *   [E][WiFiGeneric.cpp:1583] hostByName(): DNS Failed for flightwall.tinkerex.com
 *
 * Both fetchers failing together, on a link with -60dBm signal, 159KB of
 * contiguous internal heap and a LAN that answered pings in 12ms, because
 * neither could resolve a name. Nothing downstream of that -- handshake
 * timeouts, buffer sizes, fallback ordering -- was ever the problem.
 *
 * lwIP's resolver is a poor fit for a flaky upstream: a small cache, a short
 * timeout and few retries, so a merely SLOW answer from the router is
 * indistinguishable from no answer. Querying a public resolver directly takes
 * the router's forwarder out of the path entirely.
 *
 * DHCP is left doing everything else. Only the two DNS entries are replaced,
 * by writing them into the STA netif after the lease is up -- WiFi.config()
 * would pin the address, gateway and netmask too, which is a much bigger
 * behavioural change than this needs and would break on any network that
 * hands out something other than what was hardcoded.
 *
 * Failure here is deliberately non-fatal: if the netif is not ready or the
 * call is rejected, the DHCP-supplied servers stay in place and the device
 * behaves exactly as it did before.
 */
static void useReliableDns()
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif)
    {
        Serial.println("DNS: no STA netif; keeping DHCP resolvers");
        return;
    }

    // Cloudflare primary, Google secondary -- two independent operators, so a
    // single provider's outage does not take name resolution with it.
    const uint32_t servers[2] = {
        0x01010101u, // 1.1.1.1
        0x08080808u, // 8.8.8.8
    };
    const esp_netif_dns_type_t types[2] = {ESP_NETIF_DNS_MAIN, ESP_NETIF_DNS_BACKUP};

    for (int i = 0; i < 2; i++)
    {
        esp_netif_dns_info_t dns = {};
        dns.ip.type = ESP_IPADDR_TYPE_V4;
        // esp_ip4_addr_t stores the address in network byte order; the literals
        // above are written big-endian-as-read, so convert rather than assign.
        dns.ip.u_addr.ip4.addr = htonl(servers[i]);
        esp_err_t err = esp_netif_set_dns_info(netif, types[i], &dns);
        if (err != ESP_OK)
            Serial.printf("DNS: could not set resolver %d (%s); keeping DHCP\n", i, esp_err_to_name(err));
    }
    Serial.println("DNS: using 1.1.1.1 / 8.8.8.8");
}

static void startSetupAp()
{
    g_apMode = true;
    WiFi.mode(WIFI_AP);
    applyWifiRegion(kApChannels); // a valid US domain in our own beacon -- see above
    WiFi.softAP(kSetupApSsid);
    // HT20, not HT40. MEASURED: with the default the AP beacons "Channel 1
    // (2GHz, 40MHz)" -- a 40MHz channel on 2.4GHz spans roughly channels 1-5,
    // and this band is not empty (neighbours on 1, 6, 7 and 11). Clients saw
    // the network and then timed out associating: an iPhone took minutes, a
    // laptop gave up entirely, while the device reported a perfectly healthy AP
    // the whole time, because from its side nothing had failed -- nobody had
    // arrived. 40MHz on 2.4GHz buys throughput this AP has no use for; it
    // serves a 1KB form.
    //
    // Set AFTER softAP(): the interface has to exist before its bandwidth can
    // be configured.
    esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);
    IPAddress ip = WiFi.softAPIP();
    Serial.print("Setup AP started. Connect to '");
    Serial.print(kSetupApSsid);
    Serial.print("' then browse to http://");
    Serial.println(ip);
    g_display.displayMessage(setupScreenText(kApDmaOffAfterMs / 1000));
    g_apStartedMs = millis();
    g_apDmaStopped = false;
    g_apPanelLitMs = kApDmaOffAfterMs; // the 30s opener; later lit periods are a minute
}

// Compute the local hour [0-23] using NTP UTC + the configured offset.
// Returns -1 if time is not yet synced.
static int localHourNow()
{
    time_t now = time(nullptr);
    if (!clockIsSet(now)) // not synced yet
        return -1;
    struct tm tmv;
    localtime_r(&now, &tmv); // TZ-aware, DST included — see ClockLog::startSync
    return tmv.tm_hour;
}

static bool isNightHour(int hour)
{
    const auto &s = g_settings.schedule;
    if (s.nightStartHour == s.nightEndHour)
        return false;
    if (s.nightStartHour < s.nightEndHour)
        return hour >= s.nightStartHour && hour < s.nightEndHour;
    // Wrapping window, e.g. 22 -> 7
    return hour >= s.nightStartHour || hour < s.nightEndHour;
}

// A key describing the AUTOMATIC sources' current state. A manual (button) override
// lasts until this changes — i.e. until the wall would have changed brightness on its
// own: a schedule day/night boundary, or the light sensor flipping dark<->lit.
//
// Why not "manual wins until reboot": the panel would silently stop auto-dimming at
// night and you would never connect that to a button you pressed last week. Why not
// "auto always wins": then the button visibly does nothing whenever the schedule or
// sensor is active, which reads as broken hardware. Expiring at the next transition
// makes the override real but self-healing — the same bargain a thermostat's
// temporary hold makes.
static uint32_t autoStateKey()
{
    uint32_t k = 1;
    if (g_settings.schedule.enabled)
    {
        const int hour = localHourNow();
        k = k * 3 + (hour < 0 ? 0u : (isNightHour(hour) ? 1u : 2u));
    }
    if (g_settings.lightSensorEnabled)
        // Guarded by the enable flag, exactly as applyBrightness() guards its use of
    // the same reading. Unguarded, a switched-off sensor could still flip this
    // key and retire the user's manual brightness override -- a button ramp
    // undone by a sensor nobody is listening to, with nothing on screen or in
    // the API to account for it.
    k = k * 3 + ((g_settings.lightSensorEnabled && g_light.isDark()) ? 1u : 2u);
    return k;
}

static void applyBrightness()
{
    const uint32_t key = autoStateKey();
    if (key != g_lastAutoStateKey)
    {
        g_lastAutoStateKey = key;
        g_manualBrightness = -1; // an automatic transition retires the override
    }

    uint8_t target = g_settings.brightness;
    if (g_settings.schedule.enabled)
    {
        int hour = localHourNow();
        if (hour >= 0)
            target = isNightHour(hour) ? g_settings.schedule.nightBrightness
                                       : g_settings.schedule.dayBrightness;
    }
    // Ambient light sensor overrides: blank or dim when the room is dark.
    if (g_settings.lightSensorEnabled && g_light.isDark())
        target = g_settings.lightSensorDimInstead ? g_settings.lightDimBrightness : 0;

    // A button ramp outranks both automatic sources, until the next transition above.
    if (g_manualBrightness >= 0)
        target = (uint8_t)g_manualBrightness;
    // The off toggle outranks everything, including a manual brightness.
    if (g_panelOff)
        target = 0;

    if ((int)target != g_appliedBrightness)
    {
        g_display.setBrightness(target);
        g_appliedBrightness = target;
    }
}

// Mark settings for a deferred save. A brightness ramp changes g_settings.brightness
// on every rung, and Settings::save() atomically rewrites the WHOLE file (tmp+rename)
// — so saving per step would mean ~15 full flash rewrites per hold. Coalesce instead.
static void markSettingsDirty()
{
    g_settingsDirtyMs = millis();
    g_settings.markDirty();
}

// Settle any pending button-driven write NOW. Called on the debounce and before
// every reboot: both restart paths used to drop it, so pressing the mode button
// and hitting Restart within ten seconds reverted the change. (A watchdog panic
// still drops it -- that is inherent to deferring, and out of scope.)
static void flushSettingsIfDirty()
{
    if (!g_settings.dirty())
        return;
    g_settingsDirtyMs = 0;
    g_settings.save();
}

// 6x the configured interval: the single definition of "too old to show".
static unsigned long staleWindowMs()
{
    return (unsigned long)g_settings.fetchIntervalSeconds * 1000UL * 6UL;
}

// Drop what's on screen. NOTE this lands on the NO-FLIGHTS card (displayFlights
// with an empty vector takes Hub75Display's SIZE_MAX branch to displayNoFlights:
// dots, clock, fun fact), not the loading card -- so for as long as it is up it
// asserts "the sky is empty" rather than "we don't know yet". Tolerable on both
// callers because neither leaves it up long: the failure path only reaches here
// after a >3-minute streak, and the wake path forces a fetch on the same pass.
static void clearStaleFlights(const char *why)
{
    Serial.println(why);
    g_lastFlights.clear();
    g_display.markFlightsUpdated();
    g_display.displayFlights(g_lastFlights);
}

static void setManualBrightness(uint8_t v)
{
    g_manualBrightness = v;
    g_settings.brightness = v; // persist the base so a ramp survives a reboot
    g_panelOff = false;        // reaching for brightness means you want it visible
    markSettingsDirty();
    g_appliedBrightness = -1;
    applyBrightness();
}

static void handleButtons()
{
    if (!g_settings.buttonsEnabled)
        return;

    const ButtonEvents e = g_buttons.poll(millis());
    if (!(e.clickA || e.rampA || e.clickB || e.rampB))
        return;

    // Ramp from what is actually ON the panel, not from the stored base: if the
    // schedule or the sensor has dimmed it, "up" should step from what you can see.
    const uint8_t cur = g_appliedBrightness >= 0 ? (uint8_t)g_appliedBrightness
                                                 : g_settings.brightness;
    if (e.rampA)
        setManualBrightness(brightnessUp(cur));
    if (e.rampB)
        setManualBrightness(brightnessDown(cur));

    if (e.clickA)
    {
        // Deliberately NOT persisted: a panel that boots dark because of a button
        // pressed last week is indistinguishable from a dead board.
        g_panelOff = !g_panelOff;
        g_appliedBrightness = -1;
        applyBrightness();
    }

    if (e.clickB)
    {
        static const char *kModes[] = {"dots", "blank", "clock", "funfact", "clockfact",
                                       "radar", "radarinfo", "radarwide", "radarzoom"};
        constexpr size_t kModeCount = sizeof(kModes) / sizeof(kModes[0]);
        size_t i = 0;
        while (i < kModeCount && g_settings.layout.noFlightsMode != kModes[i])
            ++i;
        if (i >= kModeCount)
            i = 0; // unknown value -> land on a known one rather than guessing
        g_settings.layout.noFlightsMode = kModes[(i + 1) % kModeCount];
        markSettingsDirty();
        g_display.markFlightsUpdated();
        g_display.showToast(g_settings.layout.noFlightsMode);
    }
}

// [heapdiag] INTERNAL-RAM focused. On the S3, MALLOC_CAP_8BIT / getFreeHeap() include
// PSRAM and would hide internal starvation; INTERNAL is what TLS + DMA actually
// contend for. psramFree is 0 on the plain ESP32 (no PSRAM).
static void logHeap(const char *tag)
{
    Serial.printf("[heapdiag] %s: internalFree=%u largestInternal=%u largestDMA=%u psramFree=%u\n", tag,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

// The network fetch runs on its own task so loop() (web UI, buttons, card rotation)
// never waits on a slow or failing source. loop() applies the result when it is done.
static std::atomic<bool> g_fetchRunning{false};
static std::atomic<bool> g_fetchDone{false};
static std::vector<FlightInfo> g_fetchResult;
static std::vector<StateVector> g_fetchRadarStates;
static std::vector<StateVector> g_lastRadarStates;
static bool g_fetchOk = false;
static size_t g_fetchEnriched = 0;
static double g_fetchNearestDistanceKm = NAN;
static double g_lastFr24NearestDistanceKm = NAN;
static WatchBandCounts g_fetchFr24BandCounts;
static bool g_fetchFr24BandCountsValid = false;
static WatchBandCounts g_lastFr24BandCounts;
static bool g_lastFr24BandCountsValid = false;

static void runFetch()
{
    std::vector<FlightInfo> flights;
    bool ok = false;
    size_t enriched = g_fetcher->fetchFlights(flights, ok);
    g_fetchNearestDistanceKm = g_fetcher->nearestWatchDistanceKm();
    g_fetchRadarStates = g_fetcher->radarStates();
    g_fetchFr24BandCounts = g_fetcher->lastFr24WatchBandCounts();
    g_fetchFr24BandCountsValid = g_fetcher->fr24WatchBandCountsValid();
    g_fetchResult = std::move(flights);
    g_fetchOk = ok;
    g_fetchEnriched = enriched;
    g_fetchDone = true;
}

static void fetchTaskFn(void *)
{
    runFetch();
    vTaskDelete(nullptr);
}

static void applyFetchResult(std::vector<FlightInfo> flights, bool ok, size_t enriched,
                             double nearestDistanceKm, WatchBandCounts fr24BandCounts,
                             bool fr24BandCountsValid, std::vector<StateVector> radarStates);

static const char *bootSourceName()
{
    if (g_settings.mode == TrackingMode::Flights)
        return "AeroAPI";
    switch (g_settings.positionSource)
    {
    case PositionSource::FlightRadar24:
        return "FR24";
    case PositionSource::AdsbLol:
        return "adsb.lol";
    default:
        return "OpenSky";
    }
}

// Draws the boot checklist from the current state. Redraws only when the text
// on it changes, so calling it every loop pass is cheap.
static void drawBoot()
{
    using BL = Hub75Display::BootLine;
    BL lines[3];
    String footer;
    bool warn = false;

    lines[0].state = (BL::State)g_bootWifi;
    if (g_bootWifi == BL::Working)
        lines[0].detail = g_settings.wifiSsid;
    else if (g_bootWifi == BL::Done)
        lines[0].detail = String(WiFi.RSSI()) + " dBm";

    if (g_bootWifi == BL::Done)
    {
        footer = WiFi.localIP().toString();
        if (clockIsSet())
        {
            const time_t t = time(nullptr);
            struct tm lt;
            localtime_r(&t, &lt);
            char buf[12];
            formatClock12(lt.tm_hour, lt.tm_min, buf, sizeof(buf));
            lines[1].state = BL::Done;
            lines[1].detail = buf;
        }
        else if (millis() - g_bootWifiOkMs < kBootClockWaitMs)
            lines[1].state = BL::Working;
        else
            lines[1].detail = "syncing"; // gave up waiting; still syncing

        const bool clockGateOpen = lines[1].state != BL::Working;
        if (g_bootReadyMs != 0)
        {
            lines[2].state = BL::Done;
            // The same number the radar shows next ("12 in range"): every
            // aircraft with a position in Area mode, not only those inside
            // the display radius, which is often 0.
            unsigned n = (unsigned)g_lastFlights.size();
            if (g_settings.mode == TrackingMode::Area)
            {
                n = 0;
                for (const StateVector &s : g_lastRadarStates)
                    if (std::isfinite(s.lat) && std::isfinite(s.lon))
                        n++;
            }
            lines[2].detail = String(n) + " found";
        }
        else if (g_consecutiveFailures > 0)
        {
            const unsigned tries = g_consecutiveFailures;
            if (g_fetchRunning)
            {
                lines[2].state = BL::Working;
                lines[2].detail = String("try ") + (tries + 1);
            }
            else
            {
                lines[2].state = BL::Failed;
                lines[2].detail = String("retry ") + tries;
                footer = String(bootSourceName()) + " didn't answer";
                warn = true;
            }
        }
        else if (clockGateOpen)
        {
            lines[2].state = BL::Working;
            lines[2].detail = bootSourceName();
        }
    }

    String version = FirmwareUpdater::runningVersion();
    const int plus = version.indexOf('+');
    if (plus > 0)
        version = version.substring(0, plus);

    static String s_lastKey;
    String key = version + "|" + footer + "|" + (warn ? "1" : "0");
    for (const BL &l : lines)
        key += String("|") + (int)l.state + l.detail;
    if (key == s_lastKey)
        return;
    s_lastKey = key;
    g_display.displayBoot(version, lines, footer, warn);
}

static void startFetch()
{
    logHeap("cycle-start");
    g_fetchDone = false;
    g_fetchRunning = true;
    // Core 0 alongside the WiFi stack; loop() and the panel stay on core 1.
    if (xTaskCreatePinnedToCore(fetchTaskFn, "fetch", 16384, nullptr, 1, nullptr, 0) != pdPASS)
    {
        Serial.println("fetch task create failed; fetching inline");
        runFetch();
    }
}

static void applyFetchResult(std::vector<FlightInfo> flights, bool ok, size_t enriched,
                             double nearestDistanceKm, WatchBandCounts fr24BandCounts,
                             bool fr24BandCountsValid, std::vector<StateVector> radarStates)
{
    g_lastFr24NearestDistanceKm = nearestDistanceKm;
    g_lastFr24BandCountsValid = ok && fr24BandCountsValid;
    if (g_lastFr24BandCountsValid)
        g_lastFr24BandCounts = fr24BandCounts;
    g_web.setFr24WatchCounts(g_lastFr24BandCountsValid,
                             g_lastFr24BandCounts.inner,
                             g_lastFr24BandCounts.middle,
                             g_lastFr24BandCounts.outer);
    if (!ok)
    {
        if (g_consecutiveFailures < 255)
            g_consecutiveFailures++;
        Serial.printf("Fetch FAILED (%u consecutive) — keeping last flights\n", (unsigned)g_consecutiveFailures);
        g_web.setLastNote("fetch failed - showing last known");
        if (g_lastGoodFetchMs != 0 && (millis() - g_lastGoodFetchMs) > staleWindowMs() && !g_lastFlights.empty())
            clearStaleFlights("Last flights are stale; clearing");
        g_firstFetchDone = true; // so the loop keeps its cadence/backoff rather than hot-looping
        g_lastRenderMs = millis();
        return;
    }
    // Only a fetch that actually produced flights clears the failure backoff. An empty
    // result is not evidence the source is healthy — under Flightradar24 a rate-limited
    // reply IS this shape (HTTP 200, valid JSON, no rows). Measured over 16 minutes on
    // hardware: the backoff had correctly grown to 245s between attempts, then an empty
    // result reset it and the next gap was 71s; that happened twice in one window. The
    // one mechanism relieving pressure was being discarded by the very responses that
    // signal it. A genuinely quiet sky is unaffected: nothing increments the counter
    // unless fetches are actually failing.
    const bool foundInWatchRadius = nearestDistanceKm >= 0.0;
    if (!flights.empty() || foundInWatchRadius)
        g_consecutiveFailures = 0;
    g_lastGoodFetchMs = millis();

    Serial.print("Enriched flights: ");
    Serial.println((int)enriched);

    // Hold the previous list through the first empty result rather than blanking on it.
    // The !ok path above already protects a FAILED fetch this way; an empty SUCCESSFUL
    // fetch had no such grace, so a throttled source blanked the wall instantly.
    if (flights.empty())
    {
        if (foundInWatchRadius)
        {
            g_consecutiveEmpty = 0;
        }
        else if (g_consecutiveEmpty < 255)
        {
            g_consecutiveEmpty++;
        }
        if (!foundInWatchRadius && g_consecutiveEmpty < kEmptyConfirmCycles && !g_lastFlights.empty())
        {
            Serial.printf("Empty result (%u of %u) — holding last flights\n",
                          (unsigned)g_consecutiveEmpty, (unsigned)kEmptyConfirmCycles);
            g_web.setLastNote("empty result - holding last known");
            g_lastRenderMs = millis();
            g_firstFetchDone = true;
            return;
        }
    }
    else
    {
        g_consecutiveEmpty = 0;
    }

    // A FETCH OUTCOME, not an echo of `mode`. /api/status already emits `mode`
    // live from g_settings one line above this in the payload, so echoing it
    // here made the document contradict itself for a whole fetch interval after
    // a mode switch -- and cost the field its only real use, which is saying
    // what the last fetch actually did.
    g_web.setLastNote("fetch ok");
    g_web.setActiveSource(g_fetcher->lastActiveSource());

    g_lastFlights = std::move(flights);
    g_lastRadarStates = std::move(radarStates);

    // The device has now proved it can do its job: WiFi associated, a flight
    // source answered, flights are in hand. THAT is what cancels the bootloader's
    // pending rollback -- not merely having reached setup().
    //
    // The distinction is the whole value of rollback. An image that starts,
    // brings up the panel and then cannot reach the network is exactly the
    // failure a cable-free update most needs protecting against, and it would
    // sail through a "we booted" check. Left unmarked, the bootloader reverts
    // to the previous image on the next restart, with no cable involved.
    //
    // A no-op on a cable-flashed build, which is not pending anything.
    FirmwareUpdater::markRunningImageValid();

    if (g_booting)
    {
        // The wall is ready. Show Flights checked for kBootReadyHoldMs, then
        // loop() leaves the checklist in its 200 ms render path.
        if (g_bootReadyMs == 0)
            g_bootReadyMs = millis() ? millis() : 1;
        drawBoot();
        g_lastRenderMs = millis();
        g_firstFetchDone = true;
        return;
    }
    // A fetch always supplies fresh data: force a recompose even if the cycled
    // index is unchanged. The 200ms re-render path deliberately does NOT do this.
    g_display.markFlightsUpdated();
    g_display.displayFlights(g_lastFlights);
    g_lastRenderMs = millis();
    g_firstFetchDone = true;
}

// Returns true when loop() should return early because the panel is dark.
//
// g_appliedBrightness is applyBrightness()'s resolved output -- base setting,
// night schedule, ambient sensor, button ramp and the off toggle all folded in
// -- so this covers every reason the panel is off.
//
// It is NOT dormant on shipped defaults, and an earlier version of this comment
// claiming otherwise was wrong. The night schedule does default off (Settings.h:
// schedule.enabled = false, nightBrightness = 5), but two other paths reach 0
// without anyone touching it:
//   - the ambient sensor: lightSensorEnabled = true and lightSensorDimInstead =
//     false by default, so isDark() blanks the panel outright;
//   - the off toggle: g_panelOff, reachable from button A with buttonsEnabled
//     = true by default.
// The sensor is the one to watch. HANDOFF records a mis-sited TCS3472 reading
// ~24 in a lit room against a 500-count threshold, which means a sensor in the
// wrong PLACE now halts fetching as well as blanking the panel. That is why the
// web API keeps serving through suppression and reports lightLevel/lightDark
// alongside the "panel dark - fetch paused" note set below: the cause has to
// stay visible, or this is indistinguishable from a hung device.
//
// With the night schedule ON at nightBrightness 0, the 22:00-07:00 window is
// 9h * 3600s / 30s-interval =
// 1080 fetches a night rendering to nothing, each a TLS handshake on a link
// that is measurably fragile: the HUB75 I2S clock degrades WiFi, and 8 MHz
// with a reseated ribbon is the usable floor.
//
// MUST be called after applyBrightness() earlier in loop(), or it reads a
// stale brightness on the very pass where it changes -- the wake pass.
//
// Deliberately never touches g_consecutiveFailures/g_consecutiveEmpty:
// suppression is not failure, and polluting them would start the first fetch
// after a dark night at the 300s backoff cap.
static bool fetchSuppressedWhileDark()
{
    // Pass g_appliedBrightness straight through. It is an int whose -1 means
    // "not applied yet", and decideIdle treats any negative as LIT -- do NOT
    // clamp it to 0 here. Clamping to 0 would mark the pass suppressed, and
    // the NEXT pass would then force a fetch AND discard the held flights,
    // blanking the wall from a momentary sentinel. handleButtons() resolves
    // the same sentinel the same way, to a lit value.
    const IdleDecision idle = decideIdle(
        g_appliedBrightness, g_fetchSuppressed,
        (uint32_t)g_lastGoodFetchMs, (uint32_t)millis(), (uint32_t)staleWindowMs());

    const bool wasSuppressed = g_fetchSuppressed;
    // suppressFetch IS the next pass's wasSuppressed -- one bit, not two.
    g_fetchSuppressed = idle.suppressFetch;

    if (idle.discardFlights && !g_lastFlights.empty())
    {
        // Woke to a set older than the stale window. Clearing shows the
        // no-flights card for the length of one fetch (see clearStaleFlights --
        // it is not the loading card) rather than aircraft that have landed.
        clearStaleFlights("Woke with stale flights; clearing and refetching");
    }
    if (idle.forceFetch)
    {
        // Fetch on this pass rather than waiting out the interval. Load-bearing
        // only for a SHORT dark period: after a real night g_lastFetchMs is
        // already hours stale, because the gate below skips the very block that
        // updates it, so the interval has long since elapsed and this changes
        // nothing. What it actually covers is a brief blank -- a button toggle,
        // or the ambient reading crossing its hysteresis band -- where the held
        // flights are still inside the stale window and nothing was discarded.
        // It does bypass the failure/empty ladders for that one fetch. Bounded
        // on both sides: the toggle is a deliberate press where refreshing at
        // once is the point, and LightSensor's hysteresis band is precisely what
        // stops the sensor flapping across the threshold.
        g_lastFetchMs = 0;
    }

    if (idle.suppressFetch && !wasSuppressed)
    {
        // Edge-triggered: one line per dark period, not one per pass. A silent
        // skip would leave /api/status reporting "fetch ok" next to flights
        // hours stale for the whole dark stretch -- the same failure mode the
        // server-side quiet-hours skip logs against (flights.ts/server.ts).
        Serial.println("Panel dark; pausing fetches until it wakes");
        g_web.setLastNote("panel dark - fetch paused");
    }

    return idle.suppressFetch;
}

// ---- Arduino entry points -------------------------------------------------
// Guarded so the Unity test runner (test_build_src=true) provides its own
// setup()/loop() without colliding with the firmware's.
#ifndef PIO_UNIT_TESTING

/**
 * Why the chip restarted, as a short string.
 *
 * THE ONE FIELD THAT SEPARATES A BROWNOUT FROM A CRASH, and its absence cost a
 * whole evening on 2026-08-25. The board repeatedly went unreachable -- WiFi
 * AND its USB CDC port at once -- and nothing on the device could say whether
 * the supply had sagged or the firmware had panicked. Both fit every other
 * symptom, so two hardware diagnoses were argued from ping statistics and both
 * were wrong.
 *
 * ESP_RST_BROWNOUT means the rail sagged: fix the supply, not the code.
 * ESP_RST_PANIC / INT_WDT / TASK_WDT mean the firmware died: a supply is
 * blameless. ESP_RST_POWERON after an unattended drop means it lost power
 * outright. Reported in /api/status, so it can be read
 * without a cable -- which matters because a crash takes the cable away too.
 */
// ---- Firmware update screen ---------------------------------------------------
// Every update path reports here: ArduinoOTA (an upload from a PC), the web
// page's firmware upload, and GitHub releases. Redraws only when the
// percentage changes.
static int g_updatePct = -1;

// wake: light a dark panel so the update can be seen. A GitHub release passes
// false, because it may be the nightly install in a dark room; the web page
// shows its progress anyway.
static void showUpdateProgress(int pct, const String &toVersion = "", bool wake = true)
{
    if (pct == g_updatePct)
        return;
    if (g_updatePct < 0 && wake)
    {
        // First frame: make sure the panel is visible even if it was dark
        // (night, light sensor, or the off button) -- an update in progress
        // is worth seeing. Normal brightness comes back after a failure via
        // applyBrightness(); success restarts the board anyway.
        if (g_appliedBrightness <= 0)
        {
            g_display.setBrightness(g_settings.brightness ? g_settings.brightness : 40);
            g_appliedBrightness = -1; // force applyBrightness() to re-apply later
        }
        Serial.println("[update] started");
    }
    if (g_updatePct < 0 && !wake)
        Serial.println("[update] started");
    g_updatePct = pct;
    g_display.displayUpdating(pct, toVersion);
}

static void showUpdateFailed(const char *why)
{
    Serial.printf("[update] failed: %s\n", why ? why : "");
    g_updatePct = -1;
    g_display.displayMessage("Update failed");
    // The message stays until the next normal redraw.
    g_appliedBrightness = -1;
}

// Web upload callback: 0-100 is progress, a negative value means it failed.
static void onWebUpdateProgress(int pct)
{
    if (pct < 0)
        showUpdateFailed("web upload");
    else
        showUpdateProgress(pct);
}

static const char *resetReasonText()
{
    switch (esp_reset_reason())
    {
    case ESP_RST_POWERON:   return "power-on";
    case ESP_RST_EXT:       return "external reset";
    case ESP_RST_SW:        return "software restart";
    case ESP_RST_PANIC:     return "PANIC (firmware crash)";
    case ESP_RST_INT_WDT:   return "interrupt watchdog";
    case ESP_RST_TASK_WDT:  return "task watchdog";
    case ESP_RST_WDT:       return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep wake";
    case ESP_RST_BROWNOUT:  return "BROWNOUT (supply sagged)";
    case ESP_RST_SDIO:      return "sdio";
    default:                return "unknown";
    }
}

void setup()
{
    Serial.begin(115200);
    ApiCallStats::begin();
    delay(200);

    // First line out of the gate, before anything can fail and hide it.
    Serial.printf("[boot] reset reason: %s\n", resetReasonText());
    g_web.setResetReason(resetReasonText());

    // [boot] Confirm PSRAM initialized: 0/false on the plain ESP32; ~8MB on the S3
    // N16R8. A 0 here on the S3 means memory_type is wrong -> the TLS-in-PSRAM fix
    // won't apply (and the chip may boot-loop). This is the migration's go/no-go check.
    Serial.printf("[boot] PSRAM: size=%u found=%d\n", (unsigned)ESP.getPsramSize(), (int)psramFound());

    g_settings.begin();
    ClockLog::begin(resetReasonText());
    g_console.begin();
    g_console.setLightSensor(&g_light); // `light` command reads it live over serial

    // RADIO FIRST, PANEL SECOND. The ESP32 calibrates its RF front end when the
    // WiFi radio starts, and those values stand for the whole session -- so
    // calibrating with the panel's I2S DMA already switching bakes the panel's
    // own noise into the radio until the next reboot. Starting association here
    // costs nothing: the 30s wait still happens below, now overlapped with panel
    // bring-up instead of following it.
    const bool wifiStarting = beginWifiSta();

    g_display.initialize();
    g_appliedBrightness = g_settings.brightness;
    g_light.begin();
    g_buttons.begin();
    // The splash, with the fork and release number, while WiFi associates in
    // the background. Then the boot checklist, which replaces the old
    // "WiFi OK" and "..." screens and stays up until the first successful
    // flight fetch; see drawBoot().
    {
        String version = FirmwareUpdater::runningVersion();
        const int plus = version.indexOf('+');
        if (plus > 0)
            version = version.substring(0, plus);
        g_display.displaySplash("ch0gan fork v" + version);
        delay(2000);
    }
    g_bootWifi = wifiStarting ? Hub75Display::BootLine::Working : Hub75Display::BootLine::Waiting;
    drawBoot();
    bool connected = wifiStarting && awaitWifiSta();
    if (connected)
    {
        Serial.print("WiFi connected: ");
        Serial.println(WiFi.localIP());
        g_bootWifi = Hub75Display::BootLine::Done;
        g_bootWifiOkMs = millis();
        drawBoot();
        // Advertise http://flightwall.local so the UI is reachable without the IP.
        if (MDNS.begin(kMdnsHostname))
        {
            MDNS.addService("http", "tcp", 80);
            Serial.printf("mDNS: http://%s.local\n", kMdnsHostname);
        }
        // From NVS, seeded by Secrets.h: a GitHub release is built without
        // Secrets.h, and must keep the password the previous build saved.
        const String otaPassword = FirmwareUpdater::otaPassword(FW_OTA_PASSWORD);
        if (otaPassword.length() > 0)
        {
            ArduinoOTA.setHostname(kMdnsHostname);
            ArduinoOTA.setPassword(otaPassword.c_str());
            // These run inside ArduinoOTA.handle(), on loopTask, so drawing is safe.
            ArduinoOTA.onStart([]() { showUpdateProgress(0); });
            ArduinoOTA.onProgress([](unsigned int done, unsigned int total)
                                  {
                int pct = total ? (int)((uint64_t)done * 100 / total) : 0;
                showUpdateProgress(pct > 99 ? 99 : pct); });
            ArduinoOTA.onEnd([]() { showUpdateProgress(100); });
            ArduinoOTA.onError([](ota_error_t err)
                               {
                char why[24];
                snprintf(why, sizeof(why), "ArduinoOTA error %d", (int)err);
                showUpdateFailed(why); });
            ArduinoOTA.begin();
            g_arduinoOtaEnabled = true;
            Serial.println("ArduinoOTA: enabled");
        }
        else
        {
            Serial.println("ArduinoOTA: disabled; configure FW_OTA_PASSWORD in Secrets.h");
        }
        // NTP for brightness scheduling (UTC; offset applied locally).
        // configTzTime (not configTime) so libc owns the zone: it setenv()s TZ and
        // tzset()s, after which localtime_r handles DST transitions itself. The old
        // fixed offset had no DST information at all. loop() calls this again on
        // every WiFi reconnect, so a dropped link gets a fresh sync right away.
        ClockLog::startSync(g_settings.schedule.timezone.c_str());

        // Optionally seed the Area-mode center from IP geolocation.
        if (g_settings.autoLocateOnBoot)
        {
            GeoLocator geo;
            double lat = 0, lon = 0;
            String place;
            if (geo.locate(lat, lon, place))
            {
                g_settings.centerLat = lat;
                g_settings.centerLon = lon;
                g_settings.save();
                Serial.printf("Auto-located: %.4f, %.4f (%s)\n", lat, lon, place.c_str());
            }
        }

        drawBoot();
    }
    else
    {
        g_booting = false; // the setup screen takes over
        startSetupAp();
    }

    // Point the web server at the long-lived global flights vector. Its address
    // is fixed (global), so it stays valid across the std::move in doFetchAndRender.
    // /api/flights serializes from this on demand instead of every fetch cycle.
    g_web.setFlights(&g_lastFlights);
    g_web.setUpdateProgressHandler(onWebUpdateProgress);
    g_web.begin(g_apMode, g_apMode ? WiFi.softAPIP().toString() : WiFi.localIP().toString());

    g_adsbdb.setHttp(&g_http);
    g_aeroApi.setHttp(&g_http);
    g_fetcher = new FlightDataFetcher(&g_openSky, &g_fr24, &g_aeroApi, &g_adsbdb, &g_adsbLol);

    // Liveness backstop. loopTask runs on core 1, whose idle task arduino does NOT
    // watch, and loopTask isn't auto-subscribed — so today a hung loop() is silent.
    // The timeout is deliberately generous: a healthy fetch can legitimately block
    // for seconds, and CONFIG_ESP_TASK_WDT_PANIC=y means a trip REBOOTS. 120s only
    // fires on a genuine hang, never on a slow-but-progressing cycle.
    // Only subscribe if the timeout actually took. If the reconfigure fails we would
    // otherwise be subscribing loopTask to the 5s DEFAULT, and a healthy multi-second
    // fetch would reboot-loop the device — worse than the silent hang we're fixing.
    esp_err_t wdtErr = esp_task_wdt_init(120, true); // reconfigures; TWDT is auto-inited
    if (wdtErr == ESP_OK)
    {
        enableLoopWDT();
    }
    else
    {
        Serial.printf("[wdt] timeout reconfigure failed (%d); leaving loop WDT off\n", (int)wdtErr);
    }

    logHeap("boot-done");
}

void loop()
{
    g_console.poll();
    ClockLog::poll();
    handleButtons();

    // Flush button-driven settings ~10s after the last change. See markSettingsDirty:
    // a ramp touches g_settings.brightness on every rung and save() rewrites the whole
    // file, so this coalesces a hold into one write instead of ~15.
    if (g_settingsDirtyMs != 0 && millis() - g_settingsDirtyMs >= 10000)
        flushSettingsIfDirty();
    g_web.handle();
    if (g_arduinoOtaEnabled)
        ArduinoOTA.handle();

    // GitHub release checks and installs (core/FirmwareUpdater.h). They start
    // only between flight fetches, and the fetch below waits while one runs.
    {
        int localHour = -1;
        if (clockIsSet())
        {
            const time_t t = time(nullptr);
            struct tm lt;
            localtime_r(&t, &lt);
            localHour = lt.tm_hour;
        }
        FirmwareUpdater::releaseLoop(!g_apMode && WiFi.status() == WL_CONNECTED,
                                     !g_fetchRunning, g_settings.autoUpdate, localHour);
        const int outcome = FirmwareUpdater::consumeReleaseOutcome();
        if (outcome == 1)
        {
            Serial.println("[update] GitHub release installed; restarting");
            showUpdateProgress(100, FirmwareUpdater::releaseInstallingVersion(), false);
            flushSettingsIfDirty();
            delay(1000);
            ESP.restart();
        }
        else if (outcome == -1)
            showUpdateFailed("GitHub release");
        // While the download runs, show only the update screen. A fetch that
        // was already running when the install was queued still finishes
        // below, so its result is applied and the install can start.
        const int pct = FirmwareUpdater::releaseProgress();
        if (pct >= 0 && !g_fetchRunning)
        {
            showUpdateProgress(pct, FirmwareUpdater::releaseInstallingVersion(), false);
            delay(10);
            return;
        }
    }

    if (g_web.consumeRestartRequested())
    {
        Serial.println("Restart requested via web UI");
        flushSettingsIfDirty();
        delay(200);
        ESP.restart();
    }

    // Bitwise |, NOT ||. Both flags are one-shot and must BOTH be drained every
    // pass: short-circuiting would leave the console's set while the web's was
    // true, so a console change made in the same pass as a web change would be
    // silently swallowed until the next unrelated web save.
    if (g_web.consumeSettingsChanged() | g_console.consumeSettingsChanged())
    {
        // Someone is actively provisioning: restart the AP retry window below.
        // Deliberately keyed on a SETTINGS WRITE rather than on
        // softAPgetStationNum(), because a phone that auto-rejoins a remembered
        // open "FlightWall-Setup" holds the station count above zero forever --
        // a guard meant to protect a setup session would have re-created the
        // very stranding this is here to end.
        if (g_apMode)
            g_apSinceMs = millis();
        // Re-apply runtime-tunable settings immediately. Hardware/WiFi changes
        // take effect on next reboot.
        // Re-apply the zone: TZ lives in libc's environment, not in Settings, so a
        // change here is invisible to localtime_r until tzset() runs again.
        setenv("TZ", g_settings.schedule.timezone.c_str(), 1);
        tzset();
        g_light.begin();          // re-init for new sensor type/pin/enable
        g_buttons.begin();        // re-init for the new enable flag
        g_appliedBrightness = -1; // force re-apply
        applyBrightness();
        g_display.applySettings();      // resize the logo pool if maxFlights changed
        g_display.markFlightsUpdated(); // recompose now so color/layout tweaks show
                                        // within 200ms, not only after the next fetch
        g_lastFetchMs = 0; // refresh promptly with new tracking/filter settings
    }

    // Sample the ambient light sensor a few times a second (cheap; works in all
    // modes so the panel auto-dims even on the setup AP).
    const unsigned long nowMs = millis();
    if (g_settings.lightSensorEnabled)
    {
        if (nowMs - g_lastLightMs >= 500)
        {
            g_lastLightMs = nowMs;
            g_light.update();
            g_web.setLightStatus(g_light.level(), g_light.isDark());
        }
    }
    else
    {
        // Publish "not consulted" rather than leaving the last verdict standing.
        //
        // Sampling stops the moment the sensor is switched off, so whatever it
        // last decided used to sit in /api/status forever. Disabling a sensor
        // that had just called the room dark left the API reporting
        // lightDark:true and lightLevel:0 indefinitely -- a value nothing was
        // acting on any more, presented identically to a live one, on the only
        // diagnostic channel this device has. It sent a real investigation
        // after the sensor while the panel was actually off for another reason
        // entirely. -1 is the same "no reading" the sensor itself reports when
        // it cannot be read.
        g_web.setLightStatus(-1, false);
    }
    applyBrightness();
    // Publish the RESOLVED state right after it is computed, so the API can
    // explain a dark panel instead of merely showing settings that say it
    // should be lit.
    // Diagnostic panel-DMA toggle from the serial console. Halts the I2S
    // output rather than the brightness, so it is the only way to measure the
    // radio with the panel's DMA genuinely off -- see SerialConsole.h for why
    // that measurement was needed. Not persisted; a reboot restores output.
    const int panelReq = g_console.consumePanelOutputRequest();
    if (panelReq == 0)
    {
        Serial.println("[diag] panel DMA stopped; radio has the bus");
        g_display.stopOutput();
    }
    else if (panelReq == 1)
    {
        Serial.println("[diag] panel DMA restarted");
        g_display.startOutput();
    }

    g_web.setPanelState(g_appliedBrightness, g_panelOff, g_manualBrightness);

    // Self-heal: in STA mode, if WiFi stays down for >60s (auto-reconnect failed,
    // e.g. the password changed), reboot. On restart it re-tries the network and
    // falls back to the FlightWall-Setup AP if it still can't connect.
    if (!g_apMode)
    {
        if (WiFi.status() == WL_CONNECTED)
        {
            // Back from a drop: ask for the time again now instead of waiting
            // out the SNTP client's hourly poll.
            if (g_wifiDownSinceMs != 0)
            {
                Serial.println("[clock] WiFi back; requesting a time sync");
                ClockLog::startSync(g_settings.schedule.timezone.c_str());
            }
            g_wifiDownSinceMs = 0;
        }
        else
        {
            if (g_wifiDownSinceMs == 0)
                g_wifiDownSinceMs = nowMs;
            else if (nowMs - g_wifiDownSinceMs > 60000UL)
            {
                Serial.println("WiFi down >60s; restarting to re-provision");
                flushSettingsIfDirty();
                delay(100);
                ESP.restart();
            }
        }
    }
    else
    {
        // AP MODE IS NOT ABSORBING ANY MORE.
        //
        // g_apMode was set once and never cleared by anything, and it gates the
        // whole self-heal block above -- so once the device fell back to the
        // setup AP it stayed there until a human power-cycled it. Reaching that
        // state needs no attacker and no misconfiguration: a power cut that
        // restores mains to the ESP32 before the router finishes booting expires
        // the 30s STA window, and that is enough. The device then holds working
        // credentials while broadcasting an OPEN network with a wildcard captive
        // portal that pushes the config page at any phone which joins.
        //
        // Only retry when there is something to retry WITH. With no credentials
        // stored this is genuine first-time provisioning and the AP must stay up
        // indefinitely -- rebooting would just loop.
        if (!g_settings.hasWifi())
        {
            g_apSinceMs = 0;
        }
        else
        {
            if (g_apSinceMs == 0)
                g_apSinceMs = nowMs;
            else if (nowMs - g_apSinceMs > kApRetryAfterMs)
            {
                Serial.println("Setup AP up >10min with credentials stored; restarting to retry WiFi");
                flushSettingsIfDirty();
                delay(100);
                ESP.restart();
            }
        }
    }

    // In AP setup mode we only serve the web UI (no network for fetching).
    if (g_apMode || WiFi.status() != WL_CONNECTED)
    {
        // Duty-cycle the panel against the radio. The HUB75 DMA starves the
        // WiFi peripheral badly enough that clients cannot associate at all
        // (measured: the AP appeared in 1 scan in 3 with the panel running, 6
        // of 6 with it stopped), so the panel spends most of setup dark -- but
        // not all of it, or the wall just looks broken. See the constants.
        if (g_apMode && g_apStartedMs != 0)
        {
            const unsigned long lit = g_apDmaStopped ? kApPanelDarkMs : g_apPanelLitMs;
            // Tick the countdown once a second while the panel is lit. Cheap --
            // one canvas render against a loop that is otherwise doing nothing
            // but serving a 1KB form -- and it is the only feedback there is
            // that the blackout is a timer rather than a failure.
            if (!g_apDmaStopped && millis() - g_apCountdownMs >= 1000UL)
            {
                g_apCountdownMs = millis();
                const unsigned long elapsed = millis() - g_apStartedMs;
                const unsigned long left = (elapsed >= lit) ? 0UL : (lit - elapsed);
                g_display.displayMessage(setupScreenText((left + 999UL) / 1000UL));
            }
            if (millis() - g_apStartedMs >= lit)
            {
                g_apStartedMs = millis();
                if (!g_apDmaStopped)
                {
                    g_apDmaStopped = true;
                    Serial.println("[setup] panel dark; radio has the bus");
                    g_display.stopOutput();
                }
                else
                {
                    g_apDmaStopped = false;
                    // Every lit period after the first one is a full minute:
                    // the 30s opener exists only so the first look is quick.
                    g_apPanelLitMs = kApPanelLitMs;
                    Serial.println("[setup] panel lit for a minute; wifi will struggle until it is dark again");
                    g_display.startOutput();
                    g_apCountdownMs = 0; // force an immediate countdown redraw
                    g_display.displayMessage(setupScreenText(kApPanelLitMs / 1000)); // resumes blank
                }
            }
        }
        delay(5);
        return;
    }

    // Skip the fetch/render cadence entirely while the panel is dark. Must run
    // after applyBrightness() above -- see fetchSuppressedWhileDark() for why,
    // and why a suppressed pass must never touch g_consecutiveFailures or
    // g_consecutiveEmpty.
    // RADIO HEARTBEAT, deliberately ABOVE the dark gate.
    //
    // The per-fetch snapshot below only fires when a fetch runs, and a dark
    // panel suppresses fetches entirely -- so on the night this was written the
    // board sat for hours logging nothing at all about a radio we are actively
    // trying to characterise. The fault is intermittent and has twice appeared
    // and cleared unobserved; a disconnect at 03:00 with no line in the log is
    // a lost measurement. Thirty seconds is cheap and matches the fetch cadence,
    // so lit and dark periods produce comparable series.
    static unsigned long s_lastRadioLogMs = 0;
    if (millis() - s_lastRadioLogMs >= 30000UL)
    {
        s_lastRadioLogMs = millis();
        RadioDiag::logSnapshot("heartbeat");
    }

    // Taken every pass so a request made while the panel is dark is dropped,
    // not left to fire hours later when it lights.
    const bool checkNowRequested = g_web.consumeCheckNowRequested();

    if (fetchSuppressedWhileDark())
    {
        g_web.setFetchTiming(2, 0, 0);
        g_display.setFetchTiming(2, 0, 0);
        delay(5);
        return;
    }

    // Both pressure signals, combined by max() rather than precedence -- see
    // utils/FetchCadence.h for why that distinction is load-bearing and for the
    // measurements behind each ladder's cap.
    unsigned long baseIntervalMs = (unsigned long)g_settings.fetchIntervalSeconds * 1000UL;
    if (g_settings.mode == TrackingMode::Area &&
        g_settings.positionSource == PositionSource::FlightRadar24)
    {
        const double watchRadiusKm = std::max(g_settings.radiusKm,
                                              std::max(0.1, g_settings.fr24WatchRadiusKm));
        const double outerBandKm = std::min(watchRadiusKm,
                                            std::max(g_settings.radiusKm, g_settings.fr24OuterBandKm));
        const double innerBandKm = std::min(outerBandKm,
                                            std::max(0.0, g_settings.fr24InnerBandKm));
        baseIntervalMs = fr24ApproachIntervalMs(
            g_lastFr24NearestDistanceKm, watchRadiusKm, outerBandKm, innerBandKm,
            g_settings.fr24NoAircraftIntervalSeconds,
            g_settings.fr24OuterBandIntervalSeconds,
            g_settings.fr24MiddleBandIntervalSeconds,
            g_settings.fr24InnerBandIntervalSeconds);
    }

    const unsigned long intervalMs = fetchIntervalMs(
        baseIntervalMs,
        g_consecutiveFailures,
        g_consecutiveEmpty);

    unsigned long now = millis();
    if (g_fetchRunning && g_fetchDone)
    {
        g_fetchRunning = false;
        applyFetchResult(std::move(g_fetchResult), g_fetchOk, g_fetchEnriched,
                         g_fetchNearestDistanceKm, g_fetchFr24BandCounts,
                         g_fetchFr24BandCountsValid, std::move(g_fetchRadarStates));
        g_web.setRadarStates(&g_lastRadarStates);
        g_display.setRadarStates(&g_lastRadarStates);
        // Interval counts from completion so a slow fetch cannot run back to back,
        // but keep a pending "fetch now" request (0) from a settings change.
        if (g_lastFetchMs != 0)
            g_lastFetchMs = millis();
        now = millis();
    }
    // The radar card's Check now: run the next check at once by marking it due,
    // the same way a settings save does. Not within kCheckNowGapMs of the last
    // check, so repeated presses can't hammer the source.
    if (checkNowRequested && !g_fetchRunning && g_firstFetchDone && g_lastFetchMs != 0 &&
        now - g_lastFetchMs >= kCheckNowGapMs)
    {
        Serial.println("Check now requested from the web page");
        g_lastFetchMs = 0;
    }
    // While booting, the first fetch waits for the clock, up to kBootClockWaitMs.
    const bool bootClockWait = g_booting && !g_firstFetchDone && !clockIsSet() &&
                               millis() - g_bootWifiOkMs < kBootClockWaitMs;
    if (!g_fetchRunning && !FirmwareUpdater::releaseBusy() && !bootClockWait &&
        (!g_firstFetchDone || (now - g_lastFetchMs >= intervalMs)))
    {
        g_lastFetchMs = now;
        // Pairs every fetch outcome with the radio state that produced it, so a
        // failure can be read against RSSI/BSSID/channel instead of guessed at.
        RadioDiag::logSnapshot("pre-fetch");
        startFetch();
    }
    else if (now - g_lastRenderMs >= 200)
    {
        // Re-render the cached flights so multi-flight cycling advances at
        // cycleSeconds between network fetches.
        g_lastRenderMs = now;
        if (g_booting && g_bootReadyMs != 0 && now - g_bootReadyMs >= kBootReadyHoldMs)
        {
            // Hold over: leave the checklist for the normal screen.
            g_booting = false;
            g_display.markFlightsUpdated();
        }
        if (g_booting)
            drawBoot();
        else
            g_display.displayFlights(g_lastFlights);
    }

    // The radar countdowns: the web card and the radar-with-info sweep hand.
    {
        const unsigned long waited = millis() - g_lastFetchMs;
        const uint32_t remaining = g_lastFetchMs == 0 || waited >= intervalMs ? 0 : (uint32_t)(intervalMs - waited);
        const uint8_t state = g_fetchRunning ? 1 : 0;
        g_web.setFetchTiming(state, (uint32_t)intervalMs, remaining);
        g_display.setFetchTiming(state, (uint32_t)g_lastFetchMs, (uint32_t)intervalMs);
    }

    delay(10);
}

#endif // PIO_UNIT_TESTING
