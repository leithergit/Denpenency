// Path.cpp - see Path.h
#include "util/Path.h"
#include "util/Str.h"
#include "util/Wow64.h"
#include "util/Log.h"
#include <cwchar>

namespace util {

namespace {
inline bool IsSep(wchar_t c) { return c == L'\\' || c == L'/'; }
inline bool IsAlpha(wchar_t c) { return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z'); }

size_t LastSep(std::wstring_view s)
{
    for (size_t i = s.size(); i > 0; --i)
        if (IsSep(s[i - 1])) return i - 1;
    return std::wstring_view::npos;
}
} // namespace

std::wstring BaseName(std::wstring_view path)
{
    size_t p = LastSep(path);
    if (p == std::wstring_view::npos) {
        if (path.size() >= 2 && path[1] == L':' && IsAlpha(path[0])) path.remove_prefix(2);   // "C:foo"
        return std::wstring(path);
    }
    return std::wstring(path.substr(p + 1));
}

std::wstring DirName(std::wstring_view path)
{
    size_t p = LastSep(path);
    if (p == std::wstring_view::npos) {
        if (path.size() >= 2 && path[1] == L':' && IsAlpha(path[0])) return std::wstring(path.substr(0, 2));
        return std::wstring();
    }
    if (p == 0) return std::wstring(path.substr(0, 1));                       // "\foo"
    if (path[p - 1] == L':') return std::wstring(path.substr(0, p + 1));      // "C:\foo" -> "C:\"
    // collapse a run of separators before the cut ("C:\a\\b" -> "C:\a")
    size_t e = p;
    while (e > 0 && IsSep(path[e - 1])) --e;
    if (e == 0) return std::wstring(path.substr(0, 1));                       // "\\\foo" degenerate
    return std::wstring(path.substr(0, e));
}

std::wstring Extension(std::wstring_view path)
{
    std::wstring b = BaseName(path);
    size_t d = b.rfind(L'.');
    if (d == std::wstring::npos) return std::wstring();
    return b.substr(d);
}

std::wstring StripExtension(std::wstring_view path)
{
    size_t sep = LastSep(path);
    size_t d = path.rfind(L'.');
    if (d == std::wstring_view::npos || (sep != std::wstring_view::npos && d < sep)) return std::wstring(path);
    return std::wstring(path.substr(0, d));
}

bool IsAbsolute(std::wstring_view p)
{
    if (p.size() >= 3 && IsAlpha(p[0]) && p[1] == L':' && IsSep(p[2])) return true;
    if (p.size() >= 2 && IsSep(p[0]) && IsSep(p[1])) return true;   // UNC, long-path and device prefixes
    return false;
}

std::wstring Combine(std::wstring_view dir, std::wstring_view name)
{
    if (name.empty()) return std::wstring(dir);
    if (dir.empty() || IsAbsolute(name)) return std::wstring(name);
    std::wstring r(dir);
    if (!IsSep(r.back())) r.push_back(L'\\');                           // also "C:" + "x" -> "C:\x"
    size_t skip = 0;
    while (skip < name.size() && IsSep(name[skip])) ++skip;
    r.append(name.substr(skip));
    return r;
}

std::wstring StripLongPrefix(std::wstring_view p)
{
    auto starts = [&](const wchar_t* pre) { size_t n = wcslen(pre); return p.size() >= n && EqualNoCase(p.substr(0, n), std::wstring_view(pre, n)); };
    if (starts(L"\\\\?\\UNC\\")) return L"\\\\" + std::wstring(p.substr(8));
    if (starts(L"\\\\?\\") && p.size() >= 6 && IsAlpha(p[4]) && p[5] == L':') return std::wstring(p.substr(4));
    if (starts(L"\\??\\") && p.size() >= 6 && IsAlpha(p[4]) && p[5] == L':') return std::wstring(p.substr(4));
    if (starts(L"\\??\\UNC\\")) return L"\\\\" + std::wstring(p.substr(8));
    return std::wstring(p);
}

std::wstring AddLongPrefix(std::wstring_view p)
{
    if (p.size() >= 4 && IsSep(p[0]) && IsSep(p[1]) && (p[2] == L'?' || p[2] == L'.') && IsSep(p[3])) return std::wstring(p);
    if (p.size() >= 2 && IsSep(p[0]) && IsSep(p[1])) return L"\\\\?\\UNC\\" + std::wstring(p.substr(2));
    if (p.size() >= 3 && IsAlpha(p[0]) && p[1] == L':' && IsSep(p[2])) return L"\\\\?\\" + std::wstring(p);
    return std::wstring(p);
}

std::wstring FullPath(const std::wstring& path)
{
    if (path.empty()) return std::wstring();
    std::wstring buf(1024, L'\0');
    for (int attempt = 0; attempt < 3; ++attempt) {
        DWORD n = GetFullPathNameW(path.c_str(), static_cast<DWORD>(buf.size()), &buf[0], nullptr);
        if (n == 0) return std::wstring();
        if (n < buf.size()) { buf.resize(n); return buf; }
        buf.assign(static_cast<size_t>(n) + 1, L'\0');
    }
    return std::wstring();
}

std::wstring ToFileApiPath(const std::wstring& path)
{
    std::wstring full = FullPath(path);
    if (full.empty()) return path;
    if (full.size() >= 240) return AddLongPrefix(full);
    return full;
}

std::wstring NormalizeKey(const std::wstring& path)
{
    std::wstring full = FullPath(path);
    if (full.empty()) full = path;
    return ToLowerAscii(StripLongPrefix(full));
}

bool FileExists(const std::wstring& path)
{
    DWORD a = GetFileAttributesW(ToFileApiPath(path).c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

bool DirExists(const std::wstring& path)
{
    DWORD a = GetFileAttributesW(ToFileApiPath(path).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring GetEnvVar(const wchar_t* name)
{
    std::wstring buf(256, L'\0');
    for (int i = 0; i < 3; ++i) {
        DWORD n = GetEnvironmentVariableW(name, &buf[0], static_cast<DWORD>(buf.size()));
        if (n == 0) return std::wstring();
        if (n < buf.size()) { buf.resize(n); return buf; }
        buf.assign(static_cast<size_t>(n) + 1, L'\0');
    }
    return std::wstring();
}

std::wstring ExpandEnv(const std::wstring& s)
{
    if (s.empty()) return s;
    std::wstring buf(1024, L'\0');
    for (int i = 0; i < 3; ++i) {
        DWORD n = ExpandEnvironmentStringsW(s.c_str(), &buf[0], static_cast<DWORD>(buf.size()));
        if (n == 0) return s;
        if (n <= buf.size()) { buf.resize(n - 1); return buf; }   // n includes the terminating NUL
        buf.assign(static_cast<size_t>(n), L'\0');
    }
    return s;
}

std::vector<std::wstring> SplitPathList(std::wstring_view list)
{
    std::vector<std::wstring> out;
    std::wstring cur;
    bool inQuote = false;
    auto flush = [&]() {
        std::wstring t = Trim(cur);
        if (!t.empty()) out.push_back(t);
        cur.clear();
    };
    for (wchar_t c : list) {
        if (c == L'"') { inQuote = !inQuote; continue; }
        if (c == L';' && !inQuote) { flush(); continue; }
        cur.push_back(c);
    }
    flush();
    return out;
}

std::vector<std::wstring> GetPathDirs() { return SplitPathList(GetEnvVar(L"PATH")); }

namespace {
// Shared by WindowsDir/System32Dir: call 'fn' (GetSystemWindowsDirectoryW / GetSystemDirectoryW) with a
// growing buffer, trim trailing separators; "" on failure.
std::wstring QuerySysDir(UINT (WINAPI *fn)(LPWSTR, UINT))
{
    std::wstring b(1024, L'\0');
    UINT n = fn(&b[0], static_cast<UINT>(b.size()));
    if (n >= b.size()) { b.assign(static_cast<size_t>(n) + 1, L'\0'); n = fn(&b[0], static_cast<UINT>(b.size())); }
    if (n == 0 || n >= b.size()) return std::wstring();
    b.resize(n);
    while (b.size() > 3 && IsSep(b.back())) b.pop_back();
    return b;
}
}

const std::wstring& WindowsDir()
{
    static const std::wstring dir = []() {
        std::wstring b = QuerySysDir(GetSystemWindowsDirectoryW);
        if (b.empty()) {
            b = GetEnvVar(L"SystemRoot");
            while (b.size() > 3 && IsSep(b.back())) b.pop_back();
        }
        if (b.empty()) {
            b = L"C:\\Windows";
            DW_LOGE(L"WindowsDir: GetSystemWindowsDirectoryW and %%SystemRoot%% failed (error %lu), assuming %s", GetLastError(), b.c_str());
        }
        return b;
    }();
    return dir;
}

const std::wstring& System32Dir()
{
    static const std::wstring dir = []() {
        std::wstring b = QuerySysDir(GetSystemDirectoryW);
        if (b.empty()) {
            b = Combine(WindowsDir(), L"System32");
            DW_LOGE(L"System32Dir: GetSystemDirectoryW failed (error %lu), assuming %s", GetLastError(), b.c_str());
        }
        return b;
    }();
    return dir;
}

bool IsUnderWindowsDir(const std::wstring& path)
{
    static const std::wstring wd = NormalizeKey(WindowsDir());
    std::wstring k = NormalizeKey(path);
    return k.size() > wd.size() && k.compare(0, wd.size(), wd) == 0 && k[wd.size()] == L'\\';
}

std::wstring SystemDirFor(WORD machine, bool toolIs64Bit, bool osIs64Bit, const std::wstring& windir)
{
    std::wstring base = windir;
    while (base.size() > 3 && IsSep(base.back())) base.pop_back();
    const bool x86 = (machine == IMAGE_FILE_MACHINE_I386);
    const wchar_t* sub = L"System32";
    if (osIs64Bit) {
        // x86 targets always use the real SysWOW64 directory (never subject to redirection, so the answer
        // does not depend on the thread's WOW64 redirection state). Non-x86 targets need Sysnative only
        // when this process is itself 32-bit (otherwise System32 is already the 64-bit directory).
        if (x86)                sub = L"SysWOW64";
        else if (!toolIs64Bit)  sub = L"Sysnative";
    }
    return Combine(base, sub);
}

std::wstring SystemDirForMachine(WORD machine)
{
    return SystemDirFor(machine, SelfIs64Bit(), OsIs64Bit(), WindowsDir());
}

} // namespace util
