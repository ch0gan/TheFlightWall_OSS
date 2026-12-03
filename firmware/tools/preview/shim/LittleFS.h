#pragma once
// LittleFS stand-in that reads from a folder on disk: preview.cpp points it at
// firmware/data, so "/logos/UAL.rgb565" loads the real tile (tools/preview only).
#include <stdio.h>
#include <stdint.h>

#include <string>

#include "WString.h"

class File
{
public:
    File() {}
    explicit File(FILE *f) : f_(f) {}
    File(const File &) = delete;
    File &operator=(const File &) = delete;
    File(File &&o) : f_(o.f_) { o.f_ = nullptr; }
    ~File() { close(); }

    explicit operator bool() const { return f_ != nullptr; }
    size_t read(uint8_t *buf, size_t n) { return f_ ? fread(buf, 1, n, f_) : 0; }
    void close()
    {
        if (f_)
            fclose(f_);
        f_ = nullptr;
    }

private:
    FILE *f_ = nullptr;
};

class PreviewLittleFS
{
public:
    void setRoot(const std::string &root) { root_ = root; }
    File open(const String &path, const char *mode)
    {
        return File(fopen((root_ + path.c_str()).c_str(), mode[0] == 'w' ? "wb" : "rb"));
    }

private:
    std::string root_;
};

// One shared instance: preview.cpp sets the root, Hub75Display.cpp reads through it.
inline PreviewLittleFS LittleFS;
