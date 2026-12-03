# Task: remove FlightWall server mentions from the docs

## Background

The firmware no longer talks to the FlightWall server
(`flightwall.tinkerex.com`, the Cloudflare Worker in the repo's `server/`
folder). These were removed from the firmware and web UI:

- the "FlightWall server" position source (a saved `"server"` value now
  loads as adsb.lol, which is the default and needs no key);
- the server URL and control token settings, and remote control;
- the Flightwall Server card in the web UI, including watched flights and
  the airline-name finder;
- the ETA field, the TRACKED card border and label, and server-supplied
  flight progress (the route-based progress bar remains);
- downloading missing airline logos from the server (only the built-in tiles
  are used);
- the host tests `test_serverbackoff.cpp` and `test_pinsort.cpp`.

To confirm any of this, read the firmware source; it is the truth.

## What to do

Edit these existing files so they describe the firmware as it is. Remove or
rewrite every statement that says the firmware uses the server or any of the
removed features:

- `../README.md`
- `../HANDOFF.md`
- every Markdown file under `../docs/`
- `README.md` (the firmware README; its Tests section still lists
  `serverbackoff`, and check every other test name it lists against the
  files in `test/`)

Paths are relative to `firmware/`.

## Limits

- Do not delete or edit anything in `../server/` or `../tools/`. If a doc
  explains how to deploy or use the server itself, leave a one-line note at
  the top of that section saying the firmware no longer uses it, instead of
  deleting the section. List every such place in your summary.
- Do not change any source code.
- Keep each file's existing line endings and writing voice. Make the
  smallest edit that makes each statement true.

## Done when

- Searching those files for `tinkerex`, `FlightWall server`,
  `Flightwall Server`, `serverUrl`, `controlToken`, `ETA`, `TRACKED`, and
  `serverbackoff` finds only the one-line notes you added, or nothing.
- Your summary lists each file changed, with one line on what changed.
