#pragma once
/*
Purpose: One answer to "has the wall clock been set?", shared by every caller.

The old test was time(nullptr) >= 100000, which a board that lost power and
never reached an NTP server passes after 27.8 hours of counting up from
January 1, 1970 -- at which point it would show a confidently wrong time. Any
real time is after November 14, 2023 (1700000000), so nothing earlier counts.
FirmwareUpdater already used this threshold for the install date.
*/
#include <time.h>

static constexpr time_t kClockSetAfterEpoch = 1700000000;

inline bool clockIsSet(time_t t) { return t >= kClockSetAfterEpoch; }
inline bool clockIsSet() { return clockIsSet(time(nullptr)); }
