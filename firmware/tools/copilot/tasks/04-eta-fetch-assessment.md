# Task 04: assess an ETA-based next fetch (read-only)

## Goal

Assess, without changing any file, whether this feature is possible and
worth doing:

> When no aircraft are inside the display radius and the next API check is
> 30 seconds away, but an aircraft outside the display radius is heading
> toward it and, from its bearing and speed, should enter it in less than
> 30 seconds, move the next API check to just after that ETA.

## Read

- `src/main.cpp` (the fetch loop near `fetchIntervalMs` and `startFetch`)
- `utils/FetchCadence.h` (`fetchIntervalMs`, `fr24ApproachIntervalMs`)
- `core/FlightDataFetcher.cpp` (`fetchAreaMode`, `fetchAreaModeWith`, how
  `_radarStates` and `_nearestWatchDistanceKm` are filled)
- `models/StateVector.h` (fields: `velocity`, `heading`, `distance_km`,
  `bearing_deg`)
- The state fetchers in `adapters/` (`OpenSkyFetcher.cpp`,
  `FlightRadar24Fetcher.cpp`, `AdsbLolFetcher.cpp`): which radius each one
  queries, and units of speed and heading.
- `core/Settings.h` for the radius and interval settings.

## Do not touch

Any file. This is an assessment only. Don't create or edit files.

## Answer, in your final summary

1. Is it possible with the data the firmware already has? For which
   position sources and modes? Cite file and line.
2. How you'd compute the ETA (geometry, units), and the edge cases
   (aircraft that won't cross the circle, stale data, data latency of each
   source, missing speed or heading, turning aircraft, altitude filters).
3. How it would fit with the existing cadence: the FR24 band intervals,
   the failure and empty backoff ladders, rate limits and credit budgets.
4. Risks and a recommendation (do it, do a simpler version, or don't),
   with a rough size of the change.

Keep it under about 500 words.

## Done when

Your summary answers the four questions, and no files changed.
