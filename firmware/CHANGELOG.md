# Changelog

What changed in each FlightWall firmware release. Walls install a release by themselves overnight; see [docs/releases.md](docs/releases.md). Releases before 1.1.0 aren't listed here.

## 1.1.0 - December 6, 2026

### Radar screen

- The radar with the nearest aircraft says how far it looks: "6 found" / "in 10km" instead of "6 in range". The distance is the radar's outer ring, in your distance unit, and the count uses the same words as the startup checklist.
- The count is green, like the aircraft on the scope, so it stands apart from **Nearest**.
- A new **Sweep hand** setting, under **When no flights** on the **Wall** tab, turns off the moving sweep on that screen. It's on unless you turn it off.

### Firmware updates

- If the wall can't check for a release, it tries again in 10 minutes instead of 6 hours.
- The **Firmware Update** card tells you when an install fails or rolls back, and why, for example "it never connected to WiFi".
- After a nightly install rolls back, the wall waits until the next night before trying that version again. You can still install it by hand.
