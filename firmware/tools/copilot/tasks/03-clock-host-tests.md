# Task: host tests for the clock history rules, and fix test_lru

## Part 1: clock history rules

`core/ClockLog.cpp` decides, on each NTP time sync:

- the OFFSET: how far the clock was from the true time, in whole seconds,
  rounded to nearest (half away from zero), from two microsecond readings;
  positive means the wall was behind;
- whether the sync is NOTABLE, and so is logged: the first sync after a
  restart, an offset of 2 seconds or more either way (only when the clock
  was set before the sync), or a gap of more than 2 hours since the
  previous sync this boot.

"Clock was set" means epoch seconds >= 1700000000 (`utils/ClockValid.h`).

That logic is inline in `ClockLog::poll()` and cannot run on a PC, because
the file uses ESP32-only APIs.

1. Move ONLY those two calculations into a new header-only file,
   `utils/ClockSyncRules.h`, as pure functions with no Arduino or ESP32
   includes. Suggested:
   - `int32_t clockOffsetSeconds(int64_t newUs, int64_t oldUs)`
   - `bool clockSyncIsNotable(bool firstSyncThisBoot, bool offsetKnown,
     int32_t offsetSec, bool gapKnown, int32_t gapSec)`
   Keep the constants (2 seconds, 2 hours) in that header.
2. Change `core/ClockLog.cpp` to call them. Its behavior must stay exactly
   the same. Change nothing else in that file.
3. Add `test/test_clocksync.cpp`, a host test in the same style as the
   other `test/test_*.cpp` files: its own `main()`, guarded with
   `#ifndef PIO_UNIT_TESTING`. Cover at least: exact offsets, rounding at
   +0.5 s and -0.5 s, a clock that was ahead (negative), the first sync,
   1 s vs 2 s vs -2 s offsets, an unknown offset with a large value, a gap
   of exactly 2 hours vs 2 hours plus 1 second, and an unknown gap.

## Part 2: test_lru

`test/test_lru.cpp` fails to compile with `'vector' is not a member of
'std'`. Add the missing include. Change nothing else.

## Check your work

Run the host tests with Git Bash, from `firmware/`:

```
bash ./run_host_tests.sh
```

## Done when

- `run_host_tests.sh` passes every suite, including `lru` and the new
  `clocksync`.
- `git` is not needed and must not be used. Do not run PlatformIO either;
  Claude builds the firmware afterward.
