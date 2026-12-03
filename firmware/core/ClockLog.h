#pragma once
/*
Purpose: Keep the wall clock set, and leave evidence when it was wrong.

Written after the wall was found about two hours behind following an overnight
internet outage, with nothing on the device to say why. This records:

- each restart, with its reason and the time it happened;
- the first time sync after each restart;
- any later sync that corrected the clock by 2 seconds or more, or that came
  more than 2 hours after the previous one (that is, after an outage).

Each sync records the OFFSET: how far the clock was from NTP at the moment it
was corrected. Positive means the wall was behind. It is measured inside
sntp_sync_time(), which this module replaces (the framework's version is weak
for exactly this), so the reading is taken immediately before the clock moves.

The history lives in NVS (Preferences), so it survives restarts and power loss.
It is written only when an event is recorded -- a restart or a notable sync --
never on routine hourly syncs.

Threading: sntp_sync_time() runs on the lwIP task. It only stores the reading;
poll(), called from loop(), does the logging and the flash write.
*/
#include <Arduino.h>
#include <ArduinoJson.h>

namespace ClockLog
{
    // Load the history and record this restart. Call once in setup().
    void begin(const char *resetReason);

    // (Re)start SNTP with the given POSIX TZ. Safe to call on every WiFi
    // (re)connect: it restarts the client, so a fresh sync is requested at once.
    void startSync(const char *tz);

    // Turn a pending sync reading into a log entry. Call from loop().
    void poll();

    // Fill the "clock" object for /api/status.
    void toJson(JsonObject out);
}
