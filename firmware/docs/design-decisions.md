# Design decisions

This page records the design choices made for the LED panel and the web UI. Each entry lists the options that were considered, the one that was chosen, and the files that implement it. The newest entry comes first.

The mockups of the options that weren't chosen aren't kept in git. The images here show the chosen design.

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
