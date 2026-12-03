#pragma once
// Just enough of the Arduino core for adapters/Hub75Display.cpp and Adafruit GFX
// to compile on a PC. Only used by tools/preview, never by the firmware.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <functional>
#include <list>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

using std::max;
using std::min;

#ifndef PROGMEM
#define PROGMEM
#endif
typedef uint8_t byte;
typedef bool boolean;

inline float radians(float deg) { return deg * 0.017453292519943295f; }

uint32_t millis(); // the preview's fake clock (preview.cpp)

// time(nullptr) must be the same on every run, so the clock screens are
// repeatable. preview.cpp defines this and fixes the value. Defined AFTER every
// standard header above, so nothing in the library headers is rewritten.
time_t preview_time(time_t *out);
#define time(x) preview_time(x)

// Windows has localtime_s instead of localtime_r.
#ifdef _WIN32
inline struct tm *localtime_r(const time_t *t, struct tm *out)
{
    return localtime_s(out, t) == 0 ? out : nullptr;
}
#endif

// The firmware logs to Serial; the preview has nowhere to send it.
struct PreviewSerial
{
    template <class... A>
    void printf(const char *, A...) {}
    template <class T>
    void println(const T &) {}
};
static PreviewSerial Serial;

class __FlashStringHelper;

#include "WString.h"
#include "Print.h"
