// Settings.cpp - see Settings.h.
#include "Settings.h"
#include <shlobj.h>
#include <cstdlib>
#include <cwchar>

namespace Settings {
namespace {

Data g_data;
std::wstring g_ini;
bool g_resolved = false;

bool FileExistsW(const std::wstring& p)
{
    DWORD a = ::GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// Creates an empty UTF-16LE file (BOM only) so that the profile APIs keep writing Unicode. Fails with
// ERROR_FILE_EXISTS (left in GetLastError) when another instance created the file first.
bool CreateUnicodeFile(const std::wstring& p)
{
    HANDLE h = ::CreateFileW(p.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const BYTE bom[2] = { 0xFF, 0xFE };
    DWORD n = 0;
    BOOL ok = ::WriteFile(h, bom, 2, &n, nullptr);
    ::CloseHandle(h);
    if (ok && n == 2) return true;
    // T17b1 (review_T13 rework-1 suggestion 2): we created it a moment ago (CREATE_NEW), so a failed BOM write
    // (disk full) must not leave a 0-byte file behind - the next run would take it as usable and use another INI
    // location than this run (which falls back to %APPDATA%).
    const DWORD err = ::GetLastError();
    ::DeleteFileW(p.c_str());
    ::SetLastError(err ? err : ERROR_WRITE_FAULT);
    return false;
}

// True when 'p' exists and can be opened for writing, or can be created. A 0-byte file (e.g. created by hand)
// gets the UTF-16LE BOM, otherwise the profile APIs would keep it ANSI and lose non-ACP characters.
bool UsableIni(const std::wstring& p)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!FileExistsW(p)) {
            if (CreateUnicodeFile(p)) return true;
            if (::GetLastError() != ERROR_FILE_EXISTS) return false;
            // Lost the race against another instance that created it first: use the existing file.
        }
        HANDLE h = ::CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD err = ::GetLastError();
            if (err == ERROR_FILE_NOT_FOUND) continue;   // deleted in between: try creating again
            // T17b1 (review_T13 rework-1 suggestion 1): an antivirus scanner / indexer may hold the file for a
            // moment. Retry briefly (3 x 50 ms); "treat as usable" is not an option - we could not open it for
            // writing, so later WritePrivateProfileString calls would fail silently. Still locked: %APPDATA%.
            if (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION) {
                bool opened = false;
                for (int retry = 0; retry < 3 && !opened; ++retry) {
                    ::Sleep(50);
                    h = ::CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                    opened = (h != INVALID_HANDLE_VALUE);
                }
                if (!opened) return false;
            } else {
                return false;
            }
        }
        LARGE_INTEGER size = {};
        if (::GetFileSizeEx(h, &size) && size.QuadPart == 0) {
            const BYTE bom[2] = { 0xFF, 0xFE };
            DWORD n = 0;
            ::WriteFile(h, bom, 2, &n, nullptr);   // best effort; a concurrent writer writes the same bytes
        }
        ::CloseHandle(h);
        return true;
    }
    return false;
}

std::wstring ExeDir()
{
    wchar_t buf[1024] = L"";
    DWORD n = ::GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (n == 0 || n >= sizeof(buf) / sizeof(buf[0])) return L"";
    std::wstring s(buf, n);
    size_t pos = s.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"" : s.substr(0, pos);
}

std::wstring AppDataIni()
{
    wchar_t buf[1024] = L"";
    if (FAILED(::SHGetFolderPathW(nullptr, CSIDL_APPDATA | CSIDL_FLAG_CREATE, nullptr, SHGFP_TYPE_CURRENT, buf)) || !buf[0])
        return L"";
    std::wstring dir = std::wstring(buf) + L"\\Dependencies";
    ::CreateDirectoryW(dir.c_str(), nullptr);   // fine if it already exists
    return dir + L"\\settings.ini";
}

void ResolveIni()
{
    if (g_resolved) return;
    g_resolved = true;
    std::wstring dir = ExeDir();
    if (!dir.empty()) {
        std::wstring p = dir + L"\\settings.ini";
        if (UsableIni(p)) { g_ini = p; return; }
    }
    std::wstring p = AppDataIni();
    if (!p.empty() && UsableIni(p)) g_ini = p;
}

std::wstring ReadStr(const wchar_t* section, const wchar_t* key, const wchar_t* def)
{
    if (g_ini.empty()) return def ? def : L"";
    std::wstring buf(512, L'\0');
    for (;;) {
        DWORD n = ::GetPrivateProfileStringW(section, key, def ? def : L"", &buf[0], static_cast<DWORD>(buf.size()), g_ini.c_str());
        if (n + 1 < buf.size()) { buf.resize(n); return buf; }
        if (buf.size() >= 65536) { buf.resize(n < buf.size() ? n : buf.size() - 1); return buf; }
        buf.assign(buf.size() * 4, L'\0');
    }
}

int ReadInt(const wchar_t* section, const wchar_t* key, int def, int minV, int maxV)
{
    std::wstring s = ReadStr(section, key, L"");
    if (s.empty()) return def;
    wchar_t* end = nullptr;
    long v = std::wcstol(s.c_str(), &end, 10);
    if (end == s.c_str() || (end && *end != L'\0')) return def;   // corrupt value
    if (v < minV) v = minV;
    if (v > maxV) v = maxV;
    return static_cast<int>(v);
}

bool WriteStr(const wchar_t* section, const wchar_t* key, const wchar_t* value)
{
    if (g_ini.empty()) return false;
    return ::WritePrivateProfileStringW(section, key, value, g_ini.c_str()) != FALSE;
}

bool WriteInt(const wchar_t* section, const wchar_t* key, int v)
{
    wchar_t b[32];
    std::swprintf(b, 32, L"%d", v);
    return WriteStr(section, key, b);
}

}  // namespace

Data& Get() { return g_data; }

const std::wstring& IniPath()
{
    ResolveIni();
    return g_ini;
}

std::wstring GetString(const wchar_t* section, const wchar_t* key, const wchar_t* def)
{
    ResolveIni();
    return ReadStr(section, key, def);
}
bool SetString(const wchar_t* section, const wchar_t* key, const wchar_t* value)
{
    ResolveIni();
    return WriteStr(section, key, value);
}
int GetInt(const wchar_t* section, const wchar_t* key, int def, int minV, int maxV)
{
    ResolveIni();
    return ReadInt(section, key, def, minV, maxV);
}
bool SetInt(const wchar_t* section, const wchar_t* key, int value)
{
    ResolveIni();
    return WriteInt(section, key, value);
}

void ClampPlacement(WINDOWPLACEMENT& wp)
{
    RECT& r = wp.rcNormalPosition;
    HMONITOR mon = ::MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    RECT wa = {};
    if (mon && ::GetMonitorInfoW(mon, &mi)) wa = mi.rcWork;
    else ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int w = r.right - r.left, h = r.bottom - r.top;
    int maxW = wa.right - wa.left, maxH = wa.bottom - wa.top;
    if (w > maxW) w = maxW;
    if (h > maxH) h = maxH;
    if (w < 320) w = 320;
    if (h < 240) h = 240;
    int x = r.left, y = r.top;
    if (x + w > wa.right) x = wa.right - w;
    if (y + h > wa.bottom) y = wa.bottom - h;
    if (x < wa.left) x = wa.left;
    if (y < wa.top) y = wa.top;
    r.left = x; r.top = y; r.right = x + w; r.bottom = y + h;
}

bool Load()
{
    ResolveIni();
    g_data = Data();
    if (g_ini.empty() || !FileExistsW(g_ini)) return false;

    Data& d = g_data;
    int l = ReadInt(L"Window", L"Left", 0, -32000, 32000);
    int t = ReadInt(L"Window", L"Top", 0, -32000, 32000);
    int r = ReadInt(L"Window", L"Right", 0, -32000, 32000);
    int b = ReadInt(L"Window", L"Bottom", 0, -32000, 32000);
    int show = ReadInt(L"Window", L"ShowCmd", SW_SHOWNORMAL, 0, 20);
    if (r - l >= 200 && b - t >= 150) {
        d.hasPlacement = true;
        d.placement.length = sizeof(WINDOWPLACEMENT);
        d.placement.rcNormalPosition = { l, t, r, b };
        d.placement.showCmd = (show == SW_SHOWMAXIMIZED) ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
        d.placement.ptMinPosition = { -1, -1 };
        d.placement.ptMaxPosition = { -1, -1 };
        ClampPlacement(d.placement);
    }
    d.splitMain = ReadInt(L"Splitters", L"Main", d.splitMain, 50, 950);
    d.splitTree = ReadInt(L"Splitters", L"Tree", d.splitTree, 50, 950);
    d.splitSym = ReadInt(L"Splitters", L"Symbols", d.splitSym, 50, 950);
    d.fullPaths = ReadInt(L"View", L"FullPaths", 0, 0, 1) != 0;
    d.undecorate = ReadInt(L"View", L"Undecorate", 0, 0, 1) != 0;
    d.statusBar = ReadInt(L"View", L"StatusBar", 1, 0, 1) != 0;
    d.treeBuild = ReadInt(L"Options", L"TreeBuildBehaviour", kRecursiveOnlyOnDirectImports, kChildOnly, kRecursive);
    d.listFontFace = ReadStr(L"View", L"ListFontFace", L"");
    if (d.listFontFace.size() >= LF_FACESIZE) d.listFontFace.clear();
    d.listFontSize = ReadInt(L"View", L"ListFontSize", 9, 6, 36);

    d.peViewerPath = ReadStr(L"Options", L"PeViewerPath", L"");
    if (d.peViewerPath.size() >= kMaxPathText) d.peViewerPath.clear();
    d.workingDir = ReadStr(L"Options", L"WorkingDirectory", L"");
    if (d.workingDir.size() >= kMaxPathText) d.workingDir.clear();

    int sfCount = ReadInt(L"SearchFolders", L"Count", 0, 0, kMaxSearchFolders);
    for (int i = 0; i < sfCount; ++i) {
        wchar_t key[16];
        std::swprintf(key, 16, L"Item%d", i);
        std::wstring p = ReadStr(L"SearchFolders", key, L"");
        if (p.empty() || p.size() >= kMaxPathText) continue;
        bool dup = false;
        for (const std::wstring& q : d.searchFolders)
            if (::CompareStringOrdinal(q.c_str(), -1, p.c_str(), -1, TRUE) == CSTR_EQUAL) { dup = true; break; }
        if (!dup) d.searchFolders.push_back(p);
    }

    int count = ReadInt(L"MRU", L"Count", 0, 0, kMaxMru);
    for (int i = 0; i < count; ++i) {
        wchar_t key[16];
        std::swprintf(key, 16, L"Item%d", i);
        std::wstring p = ReadStr(L"MRU", key, L"");
        if (p.empty() || p.size() >= 1024) continue;
        bool dup = false;
        for (const std::wstring& q : d.mru)
            if (::CompareStringOrdinal(q.c_str(), -1, p.c_str(), -1, TRUE) == CSTR_EQUAL) { dup = true; break; }
        if (!dup) d.mru.push_back(p);
    }
    return true;
}

bool Save()
{
    ResolveIni();
    if (g_ini.empty()) return false;
    const Data& d = g_data;
    bool ok = true;
    if (d.hasPlacement) {
        const RECT& r = d.placement.rcNormalPosition;
        ok &= WriteInt(L"Window", L"Left", r.left);
        ok &= WriteInt(L"Window", L"Top", r.top);
        ok &= WriteInt(L"Window", L"Right", r.right);
        ok &= WriteInt(L"Window", L"Bottom", r.bottom);
        ok &= WriteInt(L"Window", L"ShowCmd", d.placement.showCmd == SW_SHOWMAXIMIZED ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL);
    }
    ok &= WriteInt(L"Splitters", L"Main", d.splitMain);
    ok &= WriteInt(L"Splitters", L"Tree", d.splitTree);
    ok &= WriteInt(L"Splitters", L"Symbols", d.splitSym);
    ok &= WriteInt(L"View", L"FullPaths", d.fullPaths ? 1 : 0);
    ok &= WriteInt(L"View", L"Undecorate", d.undecorate ? 1 : 0);
    ok &= WriteInt(L"View", L"StatusBar", d.statusBar ? 1 : 0);
    ok &= WriteInt(L"Options", L"TreeBuildBehaviour", d.treeBuild);
    ok &= WriteStr(L"View", L"ListFontFace", d.listFontFace.c_str());
    ok &= WriteInt(L"View", L"ListFontSize", d.listFontSize);

    ok &= WriteStr(L"Options", L"PeViewerPath", d.peViewerPath.c_str());
    ok &= WriteStr(L"Options", L"WorkingDirectory", d.workingDir.c_str());

    ::WritePrivateProfileStringW(L"SearchFolders", nullptr, nullptr, g_ini.c_str());
    int sf = static_cast<int>(d.searchFolders.size());
    if (sf > kMaxSearchFolders) sf = kMaxSearchFolders;
    ok &= WriteInt(L"SearchFolders", L"Count", sf);
    for (int i = 0; i < sf; ++i) {
        wchar_t key[16];
        std::swprintf(key, 16, L"Item%d", i);
        ok &= WriteStr(L"SearchFolders", key, d.searchFolders[static_cast<size_t>(i)].c_str());
    }

    ::WritePrivateProfileStringW(L"MRU", nullptr, nullptr, g_ini.c_str());   // drop the whole section, then rewrite
    int n = static_cast<int>(d.mru.size());
    if (n > kMaxMru) n = kMaxMru;
    ok &= WriteInt(L"MRU", L"Count", n);
    for (int i = 0; i < n; ++i) {
        wchar_t key[16];
        std::swprintf(key, 16, L"Item%d", i);
        ok &= WriteStr(L"MRU", key, d.mru[static_cast<size_t>(i)].c_str());
    }
    ::WritePrivateProfileStringW(nullptr, nullptr, nullptr, g_ini.c_str());   // flush the profile cache
    return ok;
}

}  // namespace Settings
