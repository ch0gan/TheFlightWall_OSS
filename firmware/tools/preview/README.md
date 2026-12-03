# LED panel preview

Draws what the LED panel shows into PNG files on Windows, with no board. It
compiles the firmware's real `adapters/Hub75Display.cpp` with MinGW g++, so the
pictures cannot drift from the firmware. Only the hardware is faked (see
`shim/`).

## Run it

You need MinGW g++ (`winget install BrechtSanders.WinLibs.POSIX.UCRT`) and one
PlatformIO build, so Adafruit GFX is in `.pio/libdeps/esp32s3`. From `firmware/`:

```
powershell -ExecutionPolicy Bypass -File tools/preview/preview.ps1
```

Then open `tools/preview/out/index.html`. The PNGs are in the same folder
(`out/` and `build/` are git-ignored). Each LED is an 8x8 block with a thin
dark gap. The clock is fixed at 10:42 AM, Thu 15 Jan 2026 (`EST5EDT`), so the
output is the same every run.

## What it draws

Splash, loading and status screens; the Mini, side-by-side, stacked and
text-only flight cards (the panel size picks the card, as on the board); a card
with no logo tile (code badge); the no-flights clock, fun facts and four radar
styles; and a toast. Logo tiles are read from `data/logos/`. Settings are the
defaults from `core/Settings.h` unless a scene changes them.

## Add a scene

In `preview.cpp`, add a line to `buildScenes()`:

```cpp
s.push_back({"my-scene", "Caption for the gallery", P128x64, [](Hub75Display &d)
             { showCard(d, unitedFlight()); }});
```

- The panel size is one of the `P...` constants (add another if you need one).
- Every scene starts from default settings. Change `g_settings` inside the
  function, for example `g_settings.layout.showRadar = true;`.
- Make a flight by copying `unitedFlight()`. For a no-flights screen, call
  `showNoFlights(d, "radar", nearbySky())`.
- `g_ms` is the fake `millis()`; the fun-fact screen picks its fact from it.

## How it works

- `shim/` holds the smallest stand-ins that let the firmware compile: Arduino
  `String`, `millis()`, `time()`, `Serial`, the HUB75 panel (keeps the pixels
  instead of driving hardware), and `LittleFS` (reads `firmware/data`).
- `g_settings` is defined in `preview.cpp`, not compiled from
  `core/Settings.cpp`, which needs the network stack and `Secrets.h`.
- `core/GenericTiles.cpp` is compiled as-is for the built-in Cessna, helicopter
  and similar tiles.
