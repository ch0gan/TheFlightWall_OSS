// Host unit tests for ClockSyncRules.h — compile with g++, no hardware.
//
// Guarded so a `pio test` build doesn't collide with the other loose host
// tests under test/ -- see the test_filter comment in platformio.ini. This
// file is a standalone host test; it only runs via bare g++, which never
// defines PIO_UNIT_TESTING, so the guard is a no-op for that workflow.
#ifndef PIO_UNIT_TESTING
#include "../utils/ClockSyncRules.h"
#include <cstdio>

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

int main() {
    const int64_t base = 1750000000LL * 1000000LL;

    // exact offsets
    CHECK(clockOffsetSeconds(base, base) == 0);
    CHECK(clockOffsetSeconds(base + 5000000LL, base) == 5);
    CHECK(clockOffsetSeconds(base + 3600LL * 1000000LL, base) == 3600);

    // rounding half away from zero
    CHECK(clockOffsetSeconds(base + 499999LL, base) == 0);
    CHECK(clockOffsetSeconds(base + 500000LL, base) == 1);
    CHECK(clockOffsetSeconds(base + 1499999LL, base) == 1);
    CHECK(clockOffsetSeconds(base + 1500000LL, base) == 2);
    CHECK(clockOffsetSeconds(base - 499999LL, base) == 0);
    CHECK(clockOffsetSeconds(base - 500000LL, base) == -1);
    CHECK(clockOffsetSeconds(base - 1500000LL, base) == -2);

    // clock was ahead
    CHECK(clockOffsetSeconds(base, base + 7000000LL) == -7);

    // first sync is always notable
    CHECK(clockSyncIsNotable(true, false, 0, false, 0));
    CHECK(clockSyncIsNotable(true, true, 0, true, 0));

    // offset threshold: 1 s no, 2 s yes, -2 s yes
    CHECK(!clockSyncIsNotable(false, true, 1, false, 0));
    CHECK(!clockSyncIsNotable(false, true, -1, false, 0));
    CHECK(clockSyncIsNotable(false, true, 2, false, 0));
    CHECK(clockSyncIsNotable(false, true, -2, false, 0));

    // unknown offset is ignored however large
    CHECK(!clockSyncIsNotable(false, false, 1000000, false, 0));
    CHECK(!clockSyncIsNotable(false, false, -1000000, false, 0));

    // gap: exactly 2 h no, 2 h + 1 s yes
    CHECK(!clockSyncIsNotable(false, true, 0, true, 7200));
    CHECK(clockSyncIsNotable(false, true, 0, true, 7201));

    // unknown gap is ignored however large
    CHECK(!clockSyncIsNotable(false, true, 0, false, 100000));

    if (failures == 0) printf("ALL PASS\n");
    return failures == 0 ? 0 : 1;
}
#endif // PIO_UNIT_TESTING
