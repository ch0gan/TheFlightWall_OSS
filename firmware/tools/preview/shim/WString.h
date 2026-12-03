#pragma once
// Minimal Arduino String on top of std::string (tools/preview only).
#include <ctype.h>
#include <string.h>

#include <string>

// utils/LruCache.h supplies a std::hash<String> when this is defined.
#define String_class_h

class String
{
public:
    String() {}
    String(const char *c) : s_(c ? c : "") {}
    String(const std::string &s) : s_(s) {}
    explicit String(char c) : s_(1, c) {}
    explicit String(int v) : s_(std::to_string(v)) {}
    explicit String(unsigned v) : s_(std::to_string(v)) {}
    explicit String(long v) : s_(std::to_string(v)) {}
    explicit String(unsigned long v) : s_(std::to_string(v)) {}
    explicit String(long long v) : s_(std::to_string(v)) {}
    explicit String(unsigned long long v) : s_(std::to_string(v)) {}

    unsigned int length() const { return s_.size(); }
    const char *c_str() const { return s_.c_str(); }
    char operator[](unsigned i) const { return i < s_.size() ? s_[i] : 0; }

    String substring(unsigned from) const { return from < s_.size() ? String(s_.substr(from)) : String(); }
    String substring(unsigned from, unsigned to) const
    {
        if (from > to)
            std::swap(from, to);
        if (from >= s_.size())
            return String();
        return String(s_.substr(from, to - from));
    }
    int indexOf(char c, unsigned from = 0) const
    {
        auto p = s_.find(c, from);
        return p == std::string::npos ? -1 : (int)p;
    }
    bool startsWith(const String &x) const { return s_.compare(0, x.s_.size(), x.s_) == 0; }
    bool equalsIgnoreCase(const String &x) const
    {
        if (s_.size() != x.s_.size())
            return false;
        for (size_t i = 0; i < s_.size(); i++)
            if (tolower((unsigned char)s_[i]) != tolower((unsigned char)x.s_[i]))
                return false;
        return true;
    }
    void toUpperCase()
    {
        for (auto &c : s_)
            c = toupper((unsigned char)c);
    }
    void toLowerCase()
    {
        for (auto &c : s_)
            c = tolower((unsigned char)c);
    }
    void trim()
    {
        size_t a = s_.find_first_not_of(" \t\r\n"), b = s_.find_last_not_of(" \t\r\n");
        s_ = a == std::string::npos ? "" : s_.substr(a, b - a + 1);
    }

    String &operator+=(const String &x)
    {
        s_ += x.s_;
        return *this;
    }
    String &operator+=(const char *x)
    {
        s_ += x ? x : "";
        return *this;
    }

    bool operator==(const String &x) const { return s_ == x.s_; }
    bool operator==(const char *x) const { return s_ == (x ? x : ""); }
    bool operator!=(const String &x) const { return s_ != x.s_; }
    bool operator!=(const char *x) const { return !(*this == x); }

    friend String operator+(const String &a, const String &b) { return String(a.s_ + b.s_); }
    friend String operator+(const String &a, const char *b) { return String(a.s_ + (b ? b : "")); }
    friend String operator+(const char *a, const String &b) { return String(std::string(a ? a : "") + b.s_); }

private:
    std::string s_;
};
