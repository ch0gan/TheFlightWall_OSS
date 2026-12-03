#include "core/ClockLog.h"
#include <Preferences.h>
#include <sys/time.h>
#include <stdlib.h>
#include "esp_sntp.h"
#include "freertos/FreeRTOS.h"
#include "utils/ClockValid.h"

namespace
{
    struct Event
    {
        bool sync = false;   // false: a restart; true: a time sync
        int64_t at = 0;      // epoch seconds; 0 = unknown (restart before any sync)
        bool offKnown = false;
        int32_t off = 0;     // sync: seconds the clock was behind (+) or ahead (-)
        bool gapKnown = false;
        int32_t gap = 0;     // sync: seconds since the previous sync this boot
        char reason[28] = {}; // restart: reset reason text
    };

    constexpr size_t kMaxEvents = 12;
    constexpr int32_t kNotableOffsetSec = 2;
    constexpr int32_t kNotableGapSec = 2 * 3600;
    constexpr const char *kNs = "clocklog";
    constexpr const char *kKey = "events";

    Event s_events[kMaxEvents];
    size_t s_count = 0;

    // Written on the lwIP task by sntp_sync_time(), read by poll() on loopTask.
    portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
    bool s_pending = false;
    int64_t s_pendNewUs = 0;
    int64_t s_pendOldUs = 0;

    int64_t s_lastSyncAt = 0;
    bool s_lastOffsetKnown = false;
    int32_t s_lastOffset = 0;
    uint32_t s_syncsThisBoot = 0;

    void push(const Event &e)
    {
        if (s_count == kMaxEvents)
        {
            for (size_t i = 1; i < kMaxEvents; ++i)
                s_events[i - 1] = s_events[i];
            s_count--;
        }
        s_events[s_count++] = e;
    }

    void save()
    {
        JsonDocument doc;
        JsonArray arr = doc.to<JsonArray>();
        for (size_t i = 0; i < s_count; ++i)
        {
            const Event &e = s_events[i];
            JsonObject o = arr.add<JsonObject>();
            o["k"] = e.sync ? "sync" : "boot";
            o["at"] = (long long)e.at;
            if (e.sync)
            {
                if (e.offKnown)
                    o["off"] = e.off;
                if (e.gapKnown)
                    o["gap"] = e.gap;
            }
            else
            {
                o["r"] = e.reason;
            }
        }
        String out;
        serializeJson(doc, out);
        Preferences prefs;
        if (!prefs.begin(kNs, false))
            return;
        prefs.putString(kKey, out);
        prefs.end();
    }

    void load()
    {
        Preferences prefs;
        if (!prefs.begin(kNs, true)) // read-only fails cleanly if the namespace is new
            return;
        const String raw = prefs.getString(kKey, "");
        prefs.end();
        if (raw.isEmpty())
            return;
        JsonDocument doc;
        if (deserializeJson(doc, raw))
            return;
        for (JsonObject o : doc.as<JsonArray>())
        {
            Event e;
            e.sync = strcmp(o["k"] | "", "sync") == 0;
            e.at = o["at"] | (long long)0;
            if (!o["off"].isNull())
            {
                e.offKnown = true;
                e.off = o["off"] | 0;
            }
            if (!o["gap"].isNull())
            {
                e.gapKnown = true;
                e.gap = o["gap"] | 0;
            }
            strlcpy(e.reason, o["r"] | "", sizeof(e.reason));
            push(e);
        }
    }

    int64_t nowUs()
    {
        struct timeval tv;
        gettimeofday(&tv, nullptr);
        return (int64_t)tv.tv_sec * 1000000LL + tv.tv_usec;
    }
}

// Replaces the framework's weak default, which does only the first two lines.
// The reading taken just before settimeofday() is the whole point: it is the
// only moment the old (possibly wrong) clock and the true time are both known.
extern "C" void sntp_sync_time(struct timeval *tv)
{
    const int64_t oldUs = nowUs();
    settimeofday(tv, nullptr);
    sntp_set_sync_status(SNTP_SYNC_STATUS_COMPLETED);
    const int64_t newUs = (int64_t)tv->tv_sec * 1000000LL + tv->tv_usec;
    portENTER_CRITICAL(&s_mux);
    s_pendNewUs = newUs;
    s_pendOldUs = oldUs;
    s_pending = true;
    portEXIT_CRITICAL(&s_mux);
}

namespace ClockLog
{
    void begin(const char *resetReason)
    {
        load();
        Event e;
        const time_t now = time(nullptr);
        // A software or watchdog restart keeps the time (RTC timer); power loss
        // does not. Unknown stays 0 until the first sync fills it in.
        e.at = clockIsSet(now) ? (int64_t)now : 0;
        strlcpy(e.reason, resetReason ? resetReason : "", sizeof(e.reason));
        push(e);
        save();
        Serial.printf("[clock] boot; clock %s\n", e.at ? "kept its time" : "not set");
    }

    void startSync(const char *tz)
    {
        configTzTime(tz, "pool.ntp.org", "time.nist.gov");
    }

    void poll()
    {
        int64_t newUs, oldUs;
        portENTER_CRITICAL(&s_mux);
        const bool pending = s_pending;
        newUs = s_pendNewUs;
        oldUs = s_pendOldUs;
        s_pending = false;
        portEXIT_CRITICAL(&s_mux);
        if (!pending)
            return;

        const int64_t at = newUs / 1000000LL;
        Event e;
        e.sync = true;
        e.at = at;
        e.offKnown = clockIsSet((time_t)(oldUs / 1000000LL));
        if (e.offKnown)
        {
            const int64_t d = newUs - oldUs;
            e.off = (int32_t)((d >= 0 ? d + 500000LL : d - 500000LL) / 1000000LL);
        }
        e.gapKnown = s_lastSyncAt != 0;
        if (e.gapKnown)
            e.gap = (int32_t)(at - s_lastSyncAt);

        const bool first = (s_syncsThisBoot == 0);
        s_syncsThisBoot++;
        s_lastSyncAt = at;
        s_lastOffsetKnown = e.offKnown;
        s_lastOffset = e.off;

        bool changed = false;
        // Fill in this boot's restart time if the clock was not set at boot.
        if (first && s_count > 0 && !s_events[s_count - 1].sync && s_events[s_count - 1].at == 0)
        {
            s_events[s_count - 1].at = at - (int64_t)(millis() / 1000UL);
            changed = true;
        }
        const bool notable = first ||
                             (e.offKnown && abs(e.off) >= kNotableOffsetSec) ||
                             (e.gapKnown && e.gap > kNotableGapSec);
        if (notable)
        {
            push(e);
            changed = true;
        }
        if (changed)
            save();

        if (e.offKnown)
            Serial.printf("[clock] synced; clock was %ld s %s\n", (long)abs(e.off),
                          e.off >= 0 ? "behind" : "ahead");
        else
            Serial.println("[clock] synced; clock was not set before");
    }

    void toJson(JsonObject out)
    {
        const time_t now = time(nullptr);
        out["set"] = clockIsSet(now);
        out["now"] = (long long)now;
        out["lastSync"] = (long long)s_lastSyncAt;
        if (s_lastOffsetKnown)
            out["lastOffset"] = s_lastOffset;
        out["syncsThisBoot"] = s_syncsThisBoot;
        JsonArray arr = out["events"].to<JsonArray>();
        for (size_t i = s_count; i-- > 0;) // newest first
        {
            const Event &e = s_events[i];
            JsonObject o = arr.add<JsonObject>();
            o["k"] = e.sync ? "sync" : "boot";
            o["at"] = (long long)e.at;
            if (e.sync)
            {
                if (e.offKnown)
                    o["off"] = e.off;
                if (e.gapKnown)
                    o["gap"] = e.gap;
            }
            else
            {
                o["r"] = e.reason;
            }
        }
    }
}
