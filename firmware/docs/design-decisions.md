# Design decisions

This page records the design choices made for the LED panel and the web UI. Each entry lists the options that were considered, the one that was chosen, and the files that implement it. The newest entry comes first.

The mockups of the options that weren't chosen aren't kept in git. The images here show the chosen design.

## December 6, 2026: radar sweep setting

**Question:** Where should the setting that turns off the radar's sweep hand go, for people who find the motion distracting?

| Option | Summary |
|---|---|
| **A (chosen)** | A **Sweep hand** checkbox under **When no flights**, shown only while **Radar — with nearest aircraft** is selected |
| B | A checkbox in the **LED Radar** section, always shown |
| C | A second list entry, **Radar — with nearest aircraft, no sweep** |

**How it works:**

- The sweep hand appears only on the **Radar — with nearest aircraft** screen, so the checkbox appears only while that screen is chosen.
- It's on by default, so walls that already show the sweep keep it.
- With it off, the scope stays still, and the panel no longer redraws for each sweep step.
- Stored as `layout.radarSweep` in the settings.

**Files:** `data/index.html` (`radarSweep`, `toggleRadarSweep()`), `core/Settings.h` and `core/Settings.cpp` (`layout.radarSweep`), `adapters/Hub75Display.cpp` (the sweep and the redraw key), and `tools/preview/preview.cpp` (the `noflights-radarinfo-nosweep` scene).

![The Sweep hand checkbox under When no flights, and hidden for another screen](design-decisions/2026-12-06-radar-sweep/web-setting.png)

| Sweep on | Sweep off |
|---|---|
| ![Radar with the sweep hand](design-decisions/2026-12-06-radar-sweep/led-on.png) | ![Radar without the sweep hand](design-decisions/2026-12-06-radar-sweep/led-off.png) |

## December 6, 2026: radar count with its radius

**Question:** On the radar-with-info screen, how should the aircraft count say how big the area is, and stand apart from **Nearest**?

| Option | Summary |
|---|---|
| **A (chosen, then reworded)** | "12 in 10nm", wrapped at the space when it doesn't fit |
| B | "12 planes" / "in 10nm", always two lines |
| C | "12 within" / "10nm", with the radius in bright white |

**How it works:**

- After testing A, the owner changed the wording to "12 found" / "in 10nm", to match the startup checklist's "12 found".
- It's always two lines, split before "in", so the break doesn't move as the number changes. Each line fits the 10 characters beside a 128x64 scope, and the pair sits 2 pixels higher than a single line so it doesn't touch **Nearest**.
- The radius is the radar's outer ring: the watch radius with Flightradar24, otherwise the display radius. It uses the **Distance unit** setting.
- The count is in the aircraft color (green by default), so it reads as a different field from the gray **Nearest** label.

**Files:** `adapters/Hub75Display.cpp` (the `RadarInfo` text) and `tools/preview/preview.cpp` (the `noflights-radarinfo-nm` scene).

| Before | 6 found in 10km | 12 found in 7.5nm | No aircraft |
|---|---|---|---|
| ![Count without a radius](design-decisions/2026-12-06-radar-count/before.png) | ![6 found in 10km](design-decisions/2026-12-06-radar-count/found.png) | ![12 found in 7.5nm](design-decisions/2026-12-06-radar-count/wrapped.png) | ![0 found in 10km](design-decisions/2026-12-06-radar-count/empty.png) |

## December 4, 2026: Check now button on the radar card

**Question:** Where should a button that starts a flight check right away go on the **Area radar** card?

| Option | Summary |
|---|---|
| A | A small **Check now** button at the right end of the **Next check** label |
| **B (chosen)** | A round ↻ button beside the countdown, with a **Check now** tooltip |
| C | A full-width **Check now** button under the countdown |

**How it works:**

- Selecting ↻ skips the rest of the wait once. After that check, the normal interval and backoff continue.
- The button is unavailable while a check runs, while the panel is dark, when a check is already due, and for 5 seconds after any check. The wall enforces the same 5-second gap, and ignores a request made while the panel is dark.
- The page sends `POST /api/check-now`. The wall answers 409 with a reason if a check is running or the panel is dark.

**Files:** `data/index.html` (`radarCheckNow`, `checkNow()`, and `renderRadarNext()`), `core/WebConfigServer.cpp` (`handleCheckNow`), and `src/main.cpp` (`kCheckNowGapMs`).

| Before | Chosen: B |
|---|---|
| ![Radar card without the button](design-decisions/2026-12-04-check-now/before.png) | ![Radar card with the round check-now button](design-decisions/2026-12-04-check-now/option-b.png) |

## December 4, 2026: boot screen

**Question:** What should the LED panel show from power-on until the wall is ready, instead of the "WiFi OK" message, the "..." screen, and a no-flights screen that appeared before the first flight check had answered?

| Option | Summary |
|---|---|
| **A (chosen)** | A checklist: a FlightWall header with the version, a row each for WiFi, Clock, and Flights marked waiting, working, done, or failed, with a detail on the right, and the IP address or the failure reason at the bottom |
| B | The splash with the version, three progress segments, and one status line |
| C | A plane moving between WIFI, CLOCK, and FLIGHTS waypoints, with a status line |

**How it works:**

- The FlightWall splash shows first, for 2 seconds, with a dim bottom line "ch0gan fork v1.0.1" (the owner asked to keep the splash, and to mark the fork and version). Panels under 48 rows leave the bottom line out.
- The checklist then replaces the WiFi messages and the "..." screen, and stays up until the first successful flight check, even one that finds no aircraft.
- The first flight check waits for the clock for up to 10 seconds. After that the Clock row shows "syncing", and the check runs anyway, because the radar screens don't need the time.
- When the first check succeeds, the Flights row turns green with the number of aircraft found, and the checklist stays up 1 more second so the check mark can be seen (the owner asked for this pause).
- The count is every aircraft the radar shows, matching its **in range** number. It first counted only aircraft inside the display radius, so it often read "0 found" just before the radar showed 12.
- If a check fails, the Flights row shows "retry N" in red and the footer names the source that didn't answer. Retries follow the normal backoff.
- The version shows the release number only; a local build's commit is left off to fit.
- On 32-row panels the separator and footer are dropped, and on narrow panels a detail that doesn't fit whole is left out.

**Files:** `adapters/Hub75Display.cpp` (`displayBoot`, and the bottom line in `displaySplash`), `src/main.cpp` (`drawBoot`, and holding the first check for the clock), and `tools/preview/preview.cpp` (the `boot-*` scenes).

| Splash, 2 s | Joining WiFi | First flight check |
|---|---|---|
| ![Splash with the fork and version](design-decisions/2026-12-04-boot-screen/splash.png) | ![Boot checklist joining WiFi](design-decisions/2026-12-04-boot-screen/joining-wifi.png) | ![Boot checklist during the first flight check](design-decisions/2026-12-04-boot-screen/first-flight-check.png) |

| Ready, held 1 s | Check failed |
|---|---|
| ![Boot checklist with all three steps done](design-decisions/2026-12-04-boot-screen/ready.png) | ![Boot checklist with the flight check failed](design-decisions/2026-12-04-boot-screen/check-failed.png) |

## December 3, 2026: Firmware Update card with GitHub releases

**Question:** How should the web UI's **Firmware Update** card show updates from GitHub releases, next to the existing upload from a file?

| Option | Summary |
|---|---|
| **A (chosen), with the file upload collapsed** | One card. The GitHub section comes first: "Installed 1.0.0 · Latest 1.0.1", **Install** and **Check now**, and the nightly-install checkbox. **Install from a file** is a collapsed section under it. |
| B | A separate **Updates** card with a small table, and the file upload in its own collapsed card |
| C | One large status line with a single button that changes with the state, and the file upload folded inside |

The mockup of A showed the file inputs open; the owner asked for them collapsed.

**How it works:**

- The pill shows **Update available**, **Up to date**, **Checking…**, **Check failed**, or the install percentage.
- While an update installs, the buttons are replaced by a progress bar, and the page checks status every second.
- The nightly-install checkbox is a setting, so it takes effect when you select **Save**.
- For how updates work and how to publish one, see [releases.md](releases.md).

**Files:** `data/index.html` (card), `core/FirmwareUpdater.cpp` (check and install), `core/WebConfigServer.cpp` (`/api/update/check`, `/api/update/install`, and `update` in `/api/status`), and `src/main.cpp` (update screen, and pausing flight checks).

| Update available | Installing | Up to date |
|---|---|---|
| ![Firmware Update card with an update available](design-decisions/2026-12-03-firmware-update/update-available.png) | ![Firmware Update card installing at 42 percent](design-decisions/2026-12-03-firmware-update/installing.png) | ![Firmware Update card up to date](design-decisions/2026-12-03-firmware-update/up-to-date.png) |

## December 3, 2026: radar aircraft counts and next-check countdown

**Question:** How should the web UI show the number of aircraft inside each radar ring, and how should the web UI and the LED radar-with-info screen count down to the next flight check?

**Web UI, Area radar card:**

| Option | Summary |
|---|---|
| A | A count at the end of each legend row, plus a "Next check in 24 s" line |
| **B (chosen), with C's countdown** | A table of radius, distance, and aircraft count. The countdown is option C's: "Next check", a large "0:24", and "every 30 seconds". |
| C | Four count tiles and a large "0:24" countdown |

B's original countdown bar was dropped after testing: it moved in visible jumps rather than smoothly.

**LED radar-with-info screen:**

| Option | Summary |
|---|---|
| A | An amber "Next 24s" text line under the aircraft count |
| **B (chosen)** | A radar sweep hand that turns once per check interval and reaches north when the next check is due |
| C | A green bar under the clock that empties |

**How it works:**

- Each count is the number of aircraft inside that radius, so the last row (Watch, or Display outside Flightradar24 Area mode) is the total.
- The web countdown shows **Checking** while a check runs, **Due** when it's late, and **Paused** (with "panel is dark") while the panel is dark.
- For every message the countdown can show and why, see [Aircraft counts and the next check](../../docs/radar-and-aircraft-icons.md#aircraft-counts-and-the-next-check).
- The sweep hand stays at north while a check runs and doesn't appear while the panel is dark.

**Files:** `src/main.cpp` (reports the timing), `core/WebConfigServer.cpp` (`nextCheck` in `/api/radar`), `adapters/Hub75Display.cpp` (sweep hand), and `data/index.html` (table and countdown).

| LED: 24 of 30 s left | LED: check running |
|---|---|
| ![Sweep hand with 24 of 30 seconds left](design-decisions/2026-12-03-radar-countdown/led-24s-left.png) | ![Sweep hand at north while the check runs](design-decisions/2026-12-03-radar-countdown/led-checking.png) |

Web card, rendered from `data/index.html` with sample data:

![Radar card with the count table and the next-check countdown](design-decisions/2026-12-03-radar-countdown/web-card.png)

## December 2, 2026: firmware update screen

**Question:** What should the LED panel show while firmware updates?

| Option | Summary |
|---|---|
| **A (chosen)** | A runway: a side-view plane rolls along a runway bar whose edge lights turn green behind it |
| B, C | Other layouts shown in the mockups; not recorded in detail |

**How it works:** An amber **UPDATING** title, "to vX" when the new version is known, the runway progress bar, and a "42% · Don't unplug" footer that changes to **Restarting** at the end. Panels with 32 rows use a smaller layout, and panels under 24 rows show a single line.

**Files:** `adapters/Hub75Display.cpp` (`displayUpdating`), `src/main.cpp` (ArduinoOTA hooks), and `core/WebConfigServer.cpp` (web upload progress).

| 42% | Restarting |
|---|---|
| ![Update screen at 42 percent](design-decisions/2026-12-02-update-screen/updating-42.png) | ![Update screen restarting](design-decisions/2026-12-02-update-screen/restarting.png) |

## December 2, 2026: web UI layout

**Question:** How should the web UI be arranged?

**Choice:** Option A, two tabs.

- **Wall** holds Area radar at the top, then Aircraft (the flight cards, in their own group), Tracking, and Display.
- **Device** holds Status, API, Advanced, WiFi, Firmware Update, and Logos.
- The tabs sit in the header on the same row as **Save** and **Restart**. On phones, the title and buttons are on top and the tabs are on a row under them.
- The last tab used is remembered.

**Files:** `data/index.html`.
