#pragma once
/*
Purpose: The two decisions ClockLog makes on each NTP time sync, as pure
functions so they can be tested on a PC with no ESP32 APIs.

The offset is how far the clock was from the true time, in whole seconds,
rounded to nearest (half away from zero). Positive means the wall was behind.
A sync is notable, and so is logged, when it is the first this boot, when the
clock was off by 2 seconds or more either way, or when more than 2 hours have
passed since the previous sync this boot.
*/
#include <stdint.h>

static constexpr int32_t kNotableOffsetSec = 2;
static constexpr int32_t kNotableGapSec = 2 * 3600;

inline int32_t clockOffsetSeconds(int64_t newUs, int64_t oldUs)
{
    const int64_t d = newUs - oldUs;
    return (int32_t)((d >= 0 ? d + 500000LL : d - 500000LL) / 1000000LL);
}

inline bool clockSyncIsNotable(bool firstSyncThisBoot, bool offsetKnown, int32_t offsetSec,
                               bool gapKnown, int32_t gapSec)
{
    const int32_t absOffset = offsetSec < 0 ? -offsetSec : offsetSec;
    return firstSyncThisBoot ||
           (offsetKnown && absOffset >= kNotableOffsetSec) ||
           (gapKnown && gapSec > kNotableGapSec);
}
