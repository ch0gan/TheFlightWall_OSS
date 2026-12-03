# Project rules for Copilot tasks: TheFlightWall firmware

These add to the standing rules every task already gets.

## About the project

ESP32-S3 firmware for an LED flight display on a HUB75 panel, written in
C++ with PlatformIO and the Arduino framework. The working folder is
`firmware/` inside the repo.

## Build and test

- To check logic, run the host tests with Git Bash:
  `& 'C:\Program Files\Git\bin\bash.exe' ./run_host_tests.sh`
- To check screen changes, run
  `powershell -ExecutionPolicy Bypass -File tools/preview/preview.ps1` and
  look at the PNGs in `tools/preview/out/`.
- Do not run PlatformIO (`pio`, `platformio`) at all. Claude builds the
  firmware, and the owner flashes the board.

## Files

- Line endings: CRLF in almost every file. Check before writing, and write
  new files with CRLF.
- Never read: `config/Secrets.h`.
- New files go under `firmware/`.
