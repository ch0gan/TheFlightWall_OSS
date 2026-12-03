# Renders the LED panel screens to PNG images, without a board.
#
# Compiles the firmware's real drawing code (adapters/Hub75Display.cpp) for
# Windows with MinGW g++, then writes tools/preview/out/*.png and
# out/index.html.
#
# Prerequisites:
#   - MinGW g++:  winget install BrechtSanders.WinLibs.POSIX.UCRT
#   - Build the firmware once in PlatformIO, so the libraries are in .pio/libdeps.
#
# Usage (from the firmware folder):  powershell -ExecutionPolicy Bypass -File tools/preview/preview.ps1
$ErrorActionPreference = 'Stop'

$here = $PSScriptRoot
$root = (Resolve-Path "$here/../..").Path
$libs = "$root/.pio/libdeps/esp32s3"
$gfx = "$libs/Adafruit GFX Library"
$json = "$libs/ArduinoJson/src"
if (-not (Test-Path $gfx) -or -not (Test-Path $json)) {
  throw "Libraries not found in $libs. Build the firmware once in PlatformIO first."
}

$gpp = (Get-Command g++ -ErrorAction SilentlyContinue).Source
if (-not $gpp) {
  $gpp = Get-ChildItem "$env:LOCALAPPDATA/Microsoft/WinGet/Packages/BrechtSanders.WinLibs*/mingw64/bin/g++.exe" -ErrorAction SilentlyContinue |
    Select-Object -First 1 -ExpandProperty FullName
}
if (-not $gpp) { throw "g++ not found. Install it with: winget install BrechtSanders.WinLibs.POSIX.UCRT" }

$build = "$here/build"
$out = "$here/out"
New-Item -ItemType Directory -Force $build, $out | Out-Null
Remove-Item "$out/*.png", "$out/index.html" -ErrorAction SilentlyContinue

# CONFIG_IDF_TARGET_ESP32S3 selects the S3 pin map and logo pool the real board uses.
$exe = "$build/preview.exe"
& $gpp -std=gnu++17 -O1 `
  -DARDUINO=100 -DCONFIG_IDF_TARGET_ESP32S3 `
  -DARDUINOJSON_ENABLE_ARDUINO_STRING=0 -DARDUINOJSON_ENABLE_ARDUINO_STREAM=0 `
  -DARDUINOJSON_ENABLE_ARDUINO_PRINT=0 -DARDUINOJSON_ENABLE_PROGMEM=0 `
  -I "$here/shim" -I "$root" -I "$gfx" -I "$json" `
  "$here/preview.cpp" "$root/adapters/Hub75Display.cpp" "$root/core/GenericTiles.cpp" "$gfx/Adafruit_GFX.cpp" `
  -static -o $exe
if ($LASTEXITCODE -ne 0) { throw "Compile failed." }

& $exe $out "$root/data"
if ($LASTEXITCODE -ne 0) { throw "Rendering failed." }

Write-Host "Open $out\index.html to see every screen."
