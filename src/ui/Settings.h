// Settings.h - persistent settings stored in an INI file (UTF-16LE with BOM), PLAN Q10:
//   1. <exe dir>\settings.ini when that location is writable,
//   2. otherwise %APPDATA%\Dependencies\settings.ini.
// No registry is used. Missing / unparsable values fall back to the defaults below; numeric values that are
// out of range are clamped to the nearest limit.
// Not an ATL/WTL header.
//
// Later tasks (T9-T15): read/modify Settings::Get() fields and call Settings::Save(), or use the generic
// Settings::GetString/SetString/GetInt/SetInt helpers (e.g. section "Extras") for new options.
#pragma once
#include <windows.h>
#include <string>
#include <vector>

namespace Settings {

enum TreeBuild {
    kChildOnly = 0,
    kRecursiveOnlyOnDirectImports = 1,   // default
    kRecursive = 2,
};

struct Data {
    // [Window]
    bool hasPlacement = false;
    WINDOWPLACEMENT placement = {};      // rcNormalPosition + showCmd (SW_SHOWNORMAL or SW_SHOWMAXIMIZED)
    // [Splitters] permille (50..950) of the first pane
    int splitMain = 650;                 // top (tree + symbols) vs bottom (module list)
    int splitTree = 300;                 // module tree (left) vs symbol panes (right)
    int splitSym = 500;                  // imports (top) vs exports (bottom)
    // [View] / [Options]
    bool fullPaths = false;
    bool undecorate = false;
    bool statusBar = true;
    int treeBuild = kRecursiveOnlyOnDirectImports;
    // Tree / list font (PLAN: Segoe UI 9pt default, Consolas / Courier New optional). Empty face = the
    // system UI (message) font at its own size; otherwise listFontFace at listFontSize points (6..36).
    std::wstring listFontFace;
    int listFontSize = 9;
    // [Options] external PE viewer (e.g. "C:\Tools\PE-bear.exe"; empty = none) and working directory used when
    // resolving dependencies (empty = the analysed file's own directory)
    std::wstring peViewerPath;
    std::wstring workingDir;
    // [SearchFolders] user search folders (in order, at most kMaxSearchFolders, no empty / duplicate entries)
    std::vector<std::wstring> searchFolders;
    // [MRU] newest first, at most kMaxMru entries
    std::vector<std::wstring> mru;
};

constexpr int kMaxMru = 10;
constexpr int kMaxSearchFolders = 64;
constexpr size_t kMaxPathText = 1024;   // longer stored paths are ignored when loading

Data& Get();                       // process-wide settings object (defaults until Load() is called)
bool Load();                       // false if no INI could be read (defaults are kept)
bool Save();                       // false if the INI could not be written
const std::wstring& IniPath();     // resolved location (resolved on first use; empty if nothing is writable)

// Generic access for later tasks; values are read/written straight from/to the INI file.
std::wstring GetString(const wchar_t* section, const wchar_t* key, const wchar_t* def);
bool SetString(const wchar_t* section, const wchar_t* key, const wchar_t* value);
int GetInt(const wchar_t* section, const wchar_t* key, int def, int minV, int maxV);
bool SetInt(const wchar_t* section, const wchar_t* key, int value);

// Clamps a placement into the work area of the nearest monitor (never off-screen).
void ClampPlacement(WINDOWPLACEMENT& wp);

}  // namespace Settings
