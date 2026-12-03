#pragma once
// Minimal Arduino Print (tools/preview only). Adafruit GFX draws text through it.
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "WString.h"

class Print
{
public:
    virtual ~Print() {}
    virtual size_t write(uint8_t c) = 0;
    virtual size_t write(const uint8_t *buf, size_t n)
    {
        size_t r = 0;
        while (n--)
            r += write(*buf++);
        return r;
    }
    size_t write(const char *s) { return write((const uint8_t *)s, strlen(s)); }
    size_t print(const String &s) { return write((const uint8_t *)s.c_str(), s.length()); }
    size_t print(const char *s) { return write(s); }
    size_t print(char c) { return write((uint8_t)c); }
};
