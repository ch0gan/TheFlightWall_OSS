# Working on this project with Claude Code

## Delegating to GitHub Copilot

Use the `delegate-to-copilot` skill (in `%USERPROFILE%\.claude\skills\`) for
self-contained tasks. Project specifics:

- Project rules: `tools/copilot/rules.md`. Briefs: `tools/copilot/tasks/`.
- Always add `-Deny pio,platformio` when running the skill's
  `run-task.ps1`, so Copilot cannot build or flash. Claude builds; the owner
  flashes.
- Add `-AddDir ..` for tasks that edit files at the repo root, and
  `-AddDir ../../ScoreBoard` to let Copilot read the ScoreBoard project.
- Keep with Claude: firmware changes to display timing, WiFi, OTA, or fetch
  logic.
- After review, the owner tests Copilot's work and commits it if it works,
  as for any other change.

Transcripts from before the shared skill existed are in
`tools/copilot/logs/`, which git ignores.

## Preview screens before flashing

For any change to what the LED panel shows, run
`powershell -ExecutionPolicy Bypass -File tools/preview/preview.ps1` and
show the owner the affected PNGs from `tools/preview/out/` before they
flash. Add a scene to `tools/preview/preview.cpp` for each new screen or
state.

## Design decisions

Record each UI choice the owner makes in `docs/design-decisions.md`, with
the chosen design's images in `docs/design-decisions/<date>-<topic>/`.
Serve mockup galleries with `python -m http.server 8765 --bind 127.0.0.1
--directory .` from this folder, and link
`http://localhost:8765/tools/preview/out/mockups/<topic>/index.html`.
