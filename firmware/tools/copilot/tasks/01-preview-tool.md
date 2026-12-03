# Task: build a PC preview tool for the LED screens

## Goal

Render what the LED panel shows to PNG files on Windows, with no board, by
compiling the firmware's REAL drawing code with MinGW g++. The owner looks at
the PNGs before flashing. A copy of the drawing code would drift from the
firmware, so do not write one: compile `adapters/Hub75Display.cpp` itself.

## Reference

The owner's other project already has a working tool like this. Read it
first, and copy its approach. Do not modify anything in it.

- `../../ScoreBoard/ScoreBoard/tools/preview/preview.ps1` (build + run script)
- `../../ScoreBoard/ScoreBoard/tools/preview/preview.cpp` (scenes, PNG writer,
  index.html gallery)
- `../../ScoreBoard/ScoreBoard/tools/preview/shim/` (stand-in Arduino headers)

These paths are relative to `firmware/`.

## What to build

Everything goes in `firmware/tools/preview/`:

- `preview.ps1`: compiles and runs the tool. Find g++ the same way the
  ScoreBoard script does (on PATH, or under
  `%LOCALAPPDATA%\Microsoft\WinGet\Packages\BrechtSanders.WinLibs*`). Use the
  libraries already downloaded in `firmware/.pio/libdeps/esp32s3/` (Adafruit
  GFX, ArduinoJson). Do not install anything and do not run PlatformIO.
- `preview.cpp`: sample scenes, a PNG writer, and an `out/index.html` gallery.
- `shim/`: the smallest set of stand-in headers that lets
  `adapters/Hub75Display.cpp` compile and run on Windows: Arduino `String`,
  `millis()`, the HUB75 `MatrixPanel_I2S_DMA` class (capture pixels, no
  hardware), and `LittleFS` (read files from `firmware/data/` on disk, so the
  real airline logo tiles in `data/logos/` load).
- `README.md`: how to run it, and how to add a scene.
- `.gitignore` for `build/` and `out/`.

Scale each LED to a visible block (for example 8x8 screen pixels with a thin
dark gap) so the PNG looks like the panel.

## Scenes to render

Use the settings defaults from `core/Settings.h` unless a scene says
otherwise, and the panel size from those defaults. Render at least:

1. Splash screen (`displaySplash`).
2. Loading screen and a status message (`displayMessage`, for example
   `WiFi OK` plus an IP address).
3. Each flight card layout the settings allow (mini, side-by-side, stacked,
   text-only; check `Hub75Display.cpp` for the real list), with a realistic
   flight: airline with a logo tile in `data/logos/`, route, aircraft type,
   altitude, speed, heading, and the route progress bar.
4. A flight whose airline has no logo tile (the code badge).
5. No-flights screens: the clock, a fun fact, and each radar style, with a
   few sample aircraft around the center for the radar.
6. A toast message (`showToast`).

For the clock, use a fixed time (for example 10:42 AM on a fixed date in the
`EST5EDT,M3.2.0,M11.1.0` zone), so the output is the same every run.

## Limits

- Do not change any file in `adapters/`, `core/`, `src/`, `models/`, or
  `utils/`. If `Hub75Display.cpp` truly cannot compile without a change
  there, stop, and describe the smallest change needed in your summary. Do
  not make it.
- If `Hub75Display.cpp` depends on firmware globals (for example
  `g_settings`), compile the real `.cpp` that defines them when it compiles
  on Windows with the shims; otherwise define a stand-in in `preview.cpp`.

## Done when

- `powershell -ExecutionPolicy Bypass -File tools/preview/preview.ps1` (run
  from `firmware/`) exits with code 0 and writes the PNGs plus
  `tools/preview/out/index.html`.
- You opened at least three of the PNGs and checked that they look like a
  real panel (text readable, logo visible, nothing blank or garbled).
