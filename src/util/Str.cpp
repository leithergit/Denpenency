// Str.cpp - see Str.h
#include "util/Str.h"
#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <climits>
#include <vector>

namespace util {

namespace {
std::wstring ToWide(UINT cp, const char* s, size_t len)
{
    if (!s || len == 0 || len > static_cast<size_t>(INT_MAX)) return std::wstring();
    int n = MultiByteToWideChar(cp, 0, s, static_cast<int>(len), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring out(static_cast<size_t>(n), L'\0');
    n = MultiByteToWideChar(cp, 0, s, static_cast<int>(len), &out[0], n);
    if (n <= 0) return std::wstring();
    out.resize(static_cast<size_t>(n));
    return out;
}
std::string ToNarrow(UINT cp, const wchar_t* s, size_t len)
{
    if (!s || len == 0 || len > static_cast<size_t>(INT_MAX)) return std::string();
    // lpDefaultChar/lpUsedDefaultChar must be NULL for CP_UTF8.
    int n = WideCharToMultiByte(cp, 0, s, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string out(static_cast<size_t>(n), '\0');
    n = WideCharToMultiByte(cp, 0, s, static_cast<int>(len), &out[0], n, nullptr, nullptr);
    if (n <= 0) return std::string();
    out.resize(static_cast<size_t>(n));
    return out;
}

template <class C>
int CmpNoCase(std::basic_string_view<C> a, std::basic_string_view<C> b)
{
    size_t n = a.size() < b.size() ? a.size() : b.size();
    for (size_t i = 0; i < n; ++i) {
        C x = AsciiLower(a[i]), y = AsciiLower(b[i]);
        if (x != y) return static_cast<unsigned>(static_cast<std::make_unsigned_t<C>>(x)) <
                           static_cast<unsigned>(static_cast<std::make_unsigned_t<C>>(y)) ? -1 : 1;
    }
    if (a.size() == b.size()) return 0;
    return a.size() < b.size() ? -1 : 1;
}

template <class C>
size_t HashFold(std::basic_string_view<C> s)
{
#ifdef _WIN64
    size_t h = 14695981039346656037ull;
    const size_t prime = 1099511628211ull;
#else
    size_t h = 2166136261u;
    const size_t prime = 16777619u;
#endif
    for (C c : s) {
        h ^= static_cast<size_t>(static_cast<std::make_unsigned_t<C>>(AsciiLower(c)));
        h *= prime;
    }
    return h;
}
} // namespace

std::wstring Utf8ToWide(const char* s, size_t len) { return ToWide(CP_UTF8, s, len); }
std::string  WideToUtf8(const wchar_t* s, size_t len) { return ToNarrow(CP_UTF8, s, len); }
std::wstring AcpToWide(const char* s, size_t len) { return ToWide(CP_ACP, s, len); }
std::string  WideToAcp(const wchar_t* s, size_t len) { return ToNarrow(CP_ACP, s, len); }

std::wstring ToLowerAscii(std::wstring_view s) { std::wstring r(s); for (auto& c : r) c = AsciiLower(c); return r; }
std::wstring ToUpperAscii(std::wstring_view s) { std::wstring r(s); for (auto& c : r) c = AsciiUpper(c); return r; }
std::string  ToLowerAscii(std::string_view s)  { std::string r(s);  for (auto& c : r) c = AsciiLower(c); return r; }
std::string  ToUpperAscii(std::string_view s)  { std::string r(s);  for (auto& c : r) c = AsciiUpper(c); return r; }

int CompareNoCase(std::wstring_view a, std::wstring_view b) { return CmpNoCase<wchar_t>(a, b); }
int CompareNoCase(std::string_view a, std::string_view b)   { return CmpNoCase<char>(a, b); }

bool StartsWithNoCase(std::wstring_view s, std::wstring_view prefix)
{
    return s.size() >= prefix.size() && EqualNoCase(s.substr(0, prefix.size()), prefix);
}
bool EndsWithNoCase(std::wstring_view s, std::wstring_view suffix)
{
    return s.size() >= suffix.size() && EqualNoCase(s.substr(s.size() - suffix.size()), suffix);
}

size_t HashNoCase(std::wstring_view s) { return HashFold<wchar_t>(s); }
size_t HashNoCase(std::string_view s)  { return HashFold<char>(s); }

std::wstring FormatV(const wchar_t* fmt, va_list ap)
{
    if (!fmt) return std::wstring();
    va_list copy;
    va_copy(copy, ap);
    int n = _vscwprintf(fmt, copy);
    va_end(copy);
    if (n < 0) return std::wstring(fmt);          // encoding / format error: do not grow buffers blindly
    std::vector<wchar_t> buf(static_cast<size_t>(n) + 1);
    va_copy(copy, ap);
    int w = _vsnwprintf_s(buf.data(), buf.size(), _TRUNCATE, fmt, copy);
    va_end(copy);
    if (w < 0) w = static_cast<int>(wcsnlen(buf.data(), buf.size()));   // truncated: keep what fits
    return std::wstring(buf.data(), static_cast<size_t>(w));
}

std::wstring Format(const wchar_t* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    std::wstring r = FormatV(fmt, ap);
    va_end(ap);
    return r;
}

std::wstring Trim(std::wstring_view s)
{
    size_t b = 0, e = s.size();
    auto ws = [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'; };
    while (b < e && ws(s[b])) ++b;
    while (e > b && ws(s[e - 1])) --e;
    return std::wstring(s.substr(b, e - b));
}

} // namespace util
