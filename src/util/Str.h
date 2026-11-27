// Str.h - string helpers (T2). Pure Win32 + STL, no UI. Namespace: util.
// Case-insensitive operations are ASCII-only on purpose (matches how DLL names are compared by this
// tool and keeps results locale independent). Known limit: the Windows loader / NTFS fold the full
// Unicode range, so names differing only in non-ASCII case (e.g. "E-acute.dll" vs "e-acute.dll") are distinct here.
#pragma once
#include <windows.h>
#include <cstdarg>
#include <cstddef>
#include <string>
#include <string_view>

namespace util {

// ---- narrow <-> wide conversion. Empty input -> empty output; failure -> empty output. ----
std::wstring Utf8ToWide(const char* s, size_t len);
std::string  WideToUtf8(const wchar_t* s, size_t len);
std::wstring AcpToWide(const char* s, size_t len);
std::string  WideToAcp(const wchar_t* s, size_t len);

inline std::wstring Utf8ToWide(const std::string& s)  { return Utf8ToWide(s.data(), s.size()); }
inline std::string  WideToUtf8(const std::wstring& s) { return WideToUtf8(s.data(), s.size()); }
inline std::wstring AcpToWide(const std::string& s)   { return AcpToWide(s.data(), s.size()); }
inline std::string  WideToAcp(const std::wstring& s)  { return WideToAcp(s.data(), s.size()); }

// ---- ASCII-only case folding / comparison / hashing ----
inline wchar_t AsciiLower(wchar_t c) { return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c; }
inline wchar_t AsciiUpper(wchar_t c) { return (c >= L'a' && c <= L'z') ? static_cast<wchar_t>(c - 32) : c; }
inline char    AsciiLower(char c)    { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; }
inline char    AsciiUpper(char c)    { return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 32) : c; }

std::wstring ToLowerAscii(std::wstring_view s);
std::wstring ToUpperAscii(std::wstring_view s);
std::string  ToLowerAscii(std::string_view s);
std::string  ToUpperAscii(std::string_view s);

// <0, 0, >0 (lexicographic by ASCII-folded code unit, then by length)
int  CompareNoCase(std::wstring_view a, std::wstring_view b);
int  CompareNoCase(std::string_view a, std::string_view b);
inline bool EqualNoCase(std::wstring_view a, std::wstring_view b) { return a.size() == b.size() && CompareNoCase(a, b) == 0; }
inline bool EqualNoCase(std::string_view a, std::string_view b)   { return a.size() == b.size() && CompareNoCase(a, b) == 0; }
bool StartsWithNoCase(std::wstring_view s, std::wstring_view prefix);
bool EndsWithNoCase(std::wstring_view s, std::wstring_view suffix);

size_t HashNoCase(std::wstring_view s);   // FNV-1a over ASCII-folded units
size_t HashNoCase(std::string_view s);

// Functors for map/unordered_map keyed by case-insensitive names:
//   std::unordered_map<std::wstring, X, util::IHash, util::IEqual>
struct IHash  { size_t operator()(const std::wstring& s) const { return HashNoCase(std::wstring_view(s)); } };
struct IEqual { bool operator()(const std::wstring& a, const std::wstring& b) const { return EqualNoCase(std::wstring_view(a), std::wstring_view(b)); } };
struct ILess  { bool operator()(const std::wstring& a, const std::wstring& b) const { return CompareNoCase(std::wstring_view(a), std::wstring_view(b)) < 0; } };

// ---- misc ----
std::wstring Format(const wchar_t* fmt, ...);               // printf-style, any length
// 'fmt' must be a trusted literal (never user / file content): a malformed format string triggers the CRT
// invalid-parameter handler. If formatting fails (e.g. encoding error in a %S argument) 'fmt' is returned.
std::wstring FormatV(const wchar_t* fmt, va_list ap);
std::wstring Trim(std::wstring_view s);                      // trims ASCII whitespace

} // namespace util
