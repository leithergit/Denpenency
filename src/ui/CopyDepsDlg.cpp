// CopyDepsDlg.cpp - "Copy All Dependencies to Folder" (T21). See CopyDepsDlg.h for the rules and
// internal design notes for the design choices. Same structure as LoadTestDlg (mdi_design 5.3 option A): one modal
// dialog, the work on a worker thread that only talks to the dialog through PostMessage + shared counters, the worker
// joined before Run returns.
//
// CLOSE CONTRACT (FrameHost.h): the frame's close logic posts WM_CLOSE to this dialog (= IDCANCEL). In the options state
// it closes the dialog. While copying it becomes "cancel": the Cancel button is disabled until the worker has stopped,
// then its caption changes from "Cancel" to "Close" (CLOSE CONTRACT 3), which earns the dialog a second WM_CLOSE.
// CopyFileExW: a cancelled copy (PROGRESS_CANCEL / pbCancel) deletes the partly written target file. Files that were
// copied completely before the cancel stay. Overwrite copies to a temporary file of the folder first and then replaces
// the old file (MoveFileExW), so a cancel / failure keeps the old file (review_T21 O2).
#include "CopyDepsDlg.h"
#include "Wtl.h"
#include "resource.h"
#include "copydeps_ids.h"
#include "Clipboard.h"
#include "Settings.h"
#include "VcRuntimeSets.h"
#include "core/DepGraph.h"
#include "core/LoadTest.h"   // loadtest::ErrorText (FormatMessageW)
#include "core/PeFile.h"
#include "core/Sxs.h"   // T34d: SxsContext for the forwarder target lookup
#include "util/Path.h"
#include "util/Reg.h"
#include "util/Str.h"
#include <algorithm>
#include <commctrl.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <new>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace CopyDepsDlg {

// ------------------------------------------------------------------------------------------ list / selection

namespace {

std::wstring LowerName(const std::wstring& path)
{
    std::wstring n = util::BaseName(path);
    if (!n.empty())
        ::CharLowerBuffW(&n[0], static_cast<DWORD>(n.size()));
    return n;
}

bool IsUnderWinSxS(const std::wstring& path)
{
    std::wstring k = path;
    if (!k.empty())
        ::CharLowerBuffW(&k[0], static_cast<DWORD>(k.size()));
    return k.find(L"\\winsxs\\") != std::wstring::npos;
}

// ucrtbase.dll first, then every api-ms-win-*.dll of 'dir' (sorted by name, case-insensitive). Read-only. Empty when the
// folder has no ucrtbase.dll or the listing stopped with an error (never a partial suite, review_T32 suggestion 5).
std::vector<std::wstring> UcrtRedistFiles(const std::wstring& dir)
{
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW fd = {};
    const HANDLE h = ::FindFirstFileExW(util::ToFileApiPath(util::Combine(dir, L"*.dll")).c_str(), FindExInfoBasic, &fd,
                                        FindExSearchNameMatch, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE)
        return {};
    bool base = false;
    bool complete = false;
    for (;;) {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            const std::wstring lower = LowerName(fd.cFileName);
            if (lower == L"ucrtbase.dll")
                base = true;
            else if (lower.size() > 11 && lower.compare(0, 11, L"api-ms-win-") == 0 &&
                     lower.compare(lower.size() - 4, 4, L".dll") == 0)
                names.push_back(fd.cFileName);
        }
        if (!::FindNextFileW(h, &fd)) {
            complete = ::GetLastError() == ERROR_NO_MORE_FILES;
            break;
        }
    }
    ::FindClose(h);
    if (!base || !complete)
        return {};
    std::sort(names.begin(), names.end(),
              [](const std::wstring& a, const std::wstring& b) { return ::lstrcmpiW(a.c_str(), b.c_str()) < 0; });
    std::vector<std::wstring> out;
    out.reserve(names.size() + 1);
    out.push_back(util::Combine(dir, L"ucrtbase.dll"));
    for (const std::wstring& nm : names)
        out.push_back(util::Combine(dir, nm));
    return out;
}

void AddReleaseUcrt(SourceList& s, WORD rootMachine);   // below BuildSourceList
void AddDebugUcrtForwarders(SourceList& s, WORD rootMachine, const std::vector<std::wstring>& imports);

std::wstring AsciiLower(const std::string& s)
{
    std::wstring w;
    w.reserve(s.size());
    for (char c : s)
        w.push_back(static_cast<wchar_t>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : static_cast<unsigned char>(c)));
    return w;
}

}  // namespace

// "14.51.36231.0" from the file's VS_FIXEDFILEINFO ("" = none). Read-only; the WOW64 form of the path (FileApi below).
std::wstring FileVersionText(const std::wstring& path)
{
    const std::wstring p = ui::FileAccessPath(path);
    DWORD dummy = 0;
    const DWORD size = ::GetFileVersionInfoSizeW(p.c_str(), &dummy);
    if (size == 0)
        return std::wstring();
    std::vector<BYTE> buf(size);
    if (!::GetFileVersionInfoW(p.c_str(), 0, size, buf.data()))
        return std::wstring();
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT len = 0;
    if (!::VerQueryValueW(buf.data(), L"\\", reinterpret_cast<LPVOID*>(&ffi), &len) || !ffi ||
        len < sizeof(VS_FIXEDFILEINFO))
        return std::wstring();
    return util::Format(L"%u.%u.%u.%u", HIWORD(ffi->dwFileVersionMS), LOWORD(ffi->dwFileVersionMS),
                        HIWORD(ffi->dwFileVersionLS), LOWORD(ffi->dwFileVersionLS));
}

// T33b: the Windows 7 check of one runtime file (CopyDepsDlg.h "Windows 7 check")
void CheckWin7(const PeFile& pe, SourceFile& f)
{
    for (const PeImportModule& im : pe.Imports()) {
        const std::wstring dll = AsciiLower(im.dllName);
        if (IsApiSetNewerThanWin7(dll)) {
            const auto it = std::find(f.newerApiSets.begin(), f.newerApiSets.end(), dll);
            if (it == f.newerApiSets.end()) {
                f.newerApiSets.push_back(dll);
                f.newerApiSetStatic.push_back(im.delayLoad ? 0 : 1);
            } else if (!im.delayLoad) {
                f.newerApiSetStatic[static_cast<size_t>(it - f.newerApiSets.begin())] = 1;
            }
        }
        const bool kernel = dll == L"kernel32.dll" || dll == L"kernelbase.dll" ||
                            (dll.size() > 16 && dll.compare(0, 16, L"api-ms-win-core-") == 0);
        if (!kernel)
            continue;
        for (const PeImportFunc& fn : im.funcs) {
            if (fn.byOrdinal || fn.name.empty())
                continue;
            const wchar_t* since = Win8PlusFunction(fn.name.c_str());
            if (!since)
                continue;
            std::wstring hit = util::Utf8ToWide(fn.name) + L" (" + since + L"+" + (im.delayLoad ? L", delay-load)" : L")");
            if (std::find(f.win8Funcs.begin(), f.win8Funcs.end(), hit) == f.win8Funcs.end())
                f.win8Funcs.push_back(std::move(hit));
            f.win8FuncStatic = f.win8FuncStatic || !im.delayLoad;
        }
    }
}

// A Debug runtime file name: ucrtbased, or a 'd' right after the version digits (msvcp140d, msvcp140d_atomic_wait) or at
// the end (msvcp140_1d, mfc140ud) - an MFC language DLL (mfc140deu: three letters after the digits) is not.
bool IsDebugRuntimeName(const std::wstring& path)
{
    std::wstring s = LowerName(path);
    if (s.size() > 4)
        s.resize(s.size() - 4);   // ".dll"
    if (s == L"ucrtbased")
        return true;
    const size_t d = s.find_first_of(L"0123456789");
    if (d == std::wstring::npos)
        return false;
    size_t e = d;
    while (e < s.size() && s[e] >= L'0' && s[e] <= L'9')
        ++e;
    const std::wstring rest = s.substr(e);
    if (s.compare(0, 3, L"mfc") == 0 && s.compare(0, 4, L"mfcm") != 0 && rest.size() == 3)
        return false;   // mfc<N><language>
    return !rest.empty() && (rest[0] == L'd' || rest.back() == L'd');
}

// T33g (review_T33 G2): the Visual Studio installation folders of this computer, read-only, no external program:
//   * every "<Program Files>\Microsoft Visual Studio\<any>\<any>" (2022\BuildTools, 18\Community, ...; both Program
//     Files folders and ProgramW6432 for a 32-bit process on 64-bit Windows);
//   * the "installationPath" of every Visual Studio Installer instance (%ProgramData%\Microsoft\VisualStudio\Packages\
//     _Instances\<id>\state.json - the store vswhere.exe reads; covers installs in a custom folder such as D:\VS).
// Duplicates (util::NormalizeKey) are dropped. Folders without VC\Redist\MSVC are filtered later.
std::vector<std::wstring> ListDirs(const std::wstring& dir)
{
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd = {};
    const HANDLE h = ::FindFirstFileExW(util::ToFileApiPath(util::Combine(dir, L"*")).c_str(), FindExInfoBasic, &fd,
                                        FindExSearchLimitToDirectories, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE)
        return out;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.')
            out.push_back(fd.cFileName);
    } while (::FindNextFileW(h, &fd));
    ::FindClose(h);
    return out;
}

namespace {

// The "installationPath" string of a Visual Studio Installer state.json ("" = none / unreadable). Reads at most 16 MB;
// the text is UTF-8; the JSON escapes \\ \" \/ \n \t and \uXXXX (one UTF-16 unit) are decoded.
std::wstring InstancePathFromStateJson(const std::wstring& file)
{
    const HANDLE h = ::CreateFileW(util::ToFileApiPath(file).c_str(), GENERIC_READ,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return std::wstring();
    std::string text;
    LARGE_INTEGER size = {};
    if (::GetFileSizeEx(h, &size) && size.QuadPart > 0 && size.QuadPart <= 16 * 1024 * 1024) {
        text.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        if (!::ReadFile(h, &text[0], static_cast<DWORD>(text.size()), &got, nullptr))
            got = 0;
        text.resize(got);
    }
    ::CloseHandle(h);
    static const char kKey[] = "\"installationPath\"";
    size_t p = text.find(kKey);
    if (p == std::string::npos)
        return std::wstring();
    p += sizeof(kKey) - 1;
    auto skipWs = [&]() {
        while (p < text.size() && (text[p] == ' ' || text[p] == '\t' || text[p] == '\r' || text[p] == '\n'))
            ++p;
    };
    skipWs();
    if (p >= text.size() || text[p] != ':')
        return std::wstring();
    ++p;
    skipWs();
    if (p >= text.size() || text[p] != '"')
        return std::wstring();
    ++p;
    std::string raw;
    std::wstring out;
    auto flush = [&]() {
        out += util::Utf8ToWide(raw);
        raw.clear();
    };
    for (; p < text.size() && text[p] != '"'; ++p) {
        if (text[p] != '\\') {
            raw.push_back(text[p]);
            continue;
        }
        if (++p >= text.size())
            return std::wstring();
        const char e = text[p];
        if (e == 'u') {
            if (p + 4 >= text.size())
                return std::wstring();
            unsigned v = 0;
            for (size_t k = 1; k <= 4; ++k) {
                const char c = text[p + k];
                const unsigned d = c >= '0' && c <= '9'   ? static_cast<unsigned>(c - '0')
                                 : c >= 'a' && c <= 'f' ? static_cast<unsigned>(c - 'a' + 10)
                                 : c >= 'A' && c <= 'F' ? static_cast<unsigned>(c - 'A' + 10)
                                                        : 0u;
                v = v * 16 + d;
            }
            flush();
            out.push_back(static_cast<wchar_t>(v));
            p += 4;
        } else {
            raw.push_back(e == 'n' ? '\n' : e == 't' ? '\t' : e);   // \\ \" \/ (any other: the letter itself)
        }
    }
    if (p >= text.size())
        return std::wstring();   // no closing quote
    flush();
    return out;
}

}  // namespace

std::vector<std::wstring> VisualStudioRoots()
{
    std::vector<std::wstring> roots;
    std::unordered_set<std::wstring> keys;
    auto add = [&](const std::wstring& dir) {
        if (!dir.empty() && util::IsAbsolute(dir) && keys.insert(util::NormalizeKey(dir)).second)
            roots.push_back(dir);
    };
#ifdef _DEBUG
    // Debug-only test switch: DW32_TEST_VS_ROOTS=<folder>[;<folder>...] REPLACES the search below (an empty value, or
    // "none", = no Visual Studio installation). Set but empty is told apart from "not set" by the required size (1).
    if (::GetEnvironmentVariableW(L"DW32_TEST_VS_ROOTS", nullptr, 0) > 0) {
        const std::wstring v = util::GetEnvVar(L"DW32_TEST_VS_ROOTS");
        if (::lstrcmpiW(v.c_str(), L"none") != 0)
            for (const std::wstring& d : util::SplitPathList(v))
                add(d);
        return roots;
    }
#endif
    for (const wchar_t* env : { L"ProgramW6432", L"ProgramFiles", L"ProgramFiles(x86)" }) {
        const std::wstring pf = util::GetEnvVar(env);
        if (pf.empty())
            continue;
        const std::wstring vs = util::Combine(pf, L"Microsoft Visual Studio");
        for (const std::wstring& year : ListDirs(vs)) {
            const std::wstring y = util::Combine(vs, year);
            for (const std::wstring& edition : ListDirs(y))
                add(util::Combine(y, edition));
        }
    }
    const std::wstring pd = util::GetEnvVar(L"ProgramData");
    if (!pd.empty()) {
        const std::wstring inst = util::Combine(pd, L"Microsoft\\VisualStudio\\Packages\\_Instances");
        for (const std::wstring& id : ListDirs(inst))
            add(InstancePathFromStateJson(util::Combine(util::Combine(inst, id), L"state.json")));
    }
    return roots;
}

namespace {

struct Vc143Dirs {
    std::wstring crt, mfc;   // "" = not found
    std::wstring ver;        // T33j: the chosen <ver> folder name (14.3x / 14.4x), "" = not found
};

// T33b / T33g: the v143 toolset (MSVC 14.30 - 14.49) runtime folders of this computer for 'machine' (I386 / AMD64 /
// ARM64; others: none) over every Visual Studio installation (VisualStudioRoots: VS 2022, VS 2026 "18" with the v143
// component, custom folders): <VS>\VC\Redist\MSVC\<ver = 14.3x|14.4x>\<arch>\Microsoft.VC143.CRT (+ the sibling
// Microsoft.VC143.MFC), or with 'debug' <ver>\debug_nonredist\<arch>\Microsoft.VC143.DebugCRT (+ .DebugMFC). A candidate
// needs the CRT folder. Best = (with 'preferMfc': has the MFC folder first), then the highest version, then has the MFC
// folder; ties keep the search order. mfc = "" when the chosen candidate has no MFC folder. Shown only.
Vc143Dirs FindVc143(WORD machine, bool debug, bool preferMfc)
{
    const wchar_t* arch = machine == IMAGE_FILE_MACHINE_I386    ? L"x86"
                        : machine == IMAGE_FILE_MACHINE_AMD64   ? L"x64"
                        : machine == IMAGE_FILE_MACHINE_ARM64   ? L"arm64"
                                                                : nullptr;
    if (!arch)
        return Vc143Dirs();
    auto isDir = [](const std::wstring& d) {
        const DWORD a = ::GetFileAttributesW(util::ToFileApiPath(d).c_str());
        return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
    };
    struct Cand {
        std::vector<unsigned long> ver;
        Vc143Dirs dirs;
    };
    std::vector<Cand> cands;
    for (const std::wstring& root : VisualStudioRoots()) {
        const std::wstring msvc = util::Combine(root, L"VC\\Redist\\MSVC");
        for (const std::wstring& ver : ListDirs(msvc)) {
            std::vector<unsigned long> parts;
            const wchar_t* p = ver.c_str();
            while (*p >= L'0' && *p <= L'9') {
                wchar_t* end = nullptr;
                parts.push_back(std::wcstoul(p, &end, 10));
                p = end;
                if (*p == L'.')
                    ++p;
            }
            if (*p || parts.size() < 2 || parts[0] != 14 || parts[1] < 30 || parts[1] > 49)
                continue;
            std::wstring base = util::Combine(msvc, ver);
            base = debug ? util::Combine(util::Combine(base, L"debug_nonredist"), arch) : util::Combine(base, arch);
            Cand c;
            c.dirs.crt = util::Combine(base, debug ? L"Microsoft.VC143.DebugCRT" : L"Microsoft.VC143.CRT");
            if (!isDir(c.dirs.crt))
                continue;
            const std::wstring mfc = util::Combine(base, debug ? L"Microsoft.VC143.DebugMFC" : L"Microsoft.VC143.MFC");
            if (isDir(mfc))
                c.dirs.mfc = mfc;
            c.dirs.ver = ver;
            c.ver = std::move(parts);
            cands.push_back(std::move(c));
        }
    }
    if (cands.empty())
        return Vc143Dirs();
    std::stable_sort(cands.begin(), cands.end(), [preferMfc](const Cand& a, const Cand& b) {
        const bool am = !a.dirs.mfc.empty(), bm = !b.dirs.mfc.empty();
        if (preferMfc && am != bm)
            return am;
        if (a.ver != b.ver)
            return a.ver > b.ver;
        return am && !bm;
    });
    return cands.front().dirs;
}

}  // namespace

// Sources (Microsoft Learn, "Minimum supported client" of each function; Windows 7 SP1 + all updates does not export
// them from kernel32 / kernelbase). Deliberately NOT listed: SetDefaultDllDirectories / AddDllDirectory /
// RemoveDllDirectory (Windows 7 with KB2533623), QueryUnbiasedInterruptTime, GetLogicalProcessorInformationEx,
// GetCurrentProcessorNumberEx (Windows 7), and names whose minimum version is unclear.
const wchar_t* Win8PlusFunction(const char* name)
{
    static const struct { const char* name; const wchar_t* since; } kList[] = {
        { "GetSystemTimePreciseAsFileTime", L"Windows 8" },    // sysinfoapi.h, Windows 8
        { "GetCurrentThreadStackLimits", L"Windows 8" },       // processthreadsapi.h, Windows 8
        { "CreateFile2", L"Windows 8" },                       // fileapi.h, Windows 8
        { "CopyFile2", L"Windows 8" },                         // winbase.h, Windows 8
        { "GetOverlappedResultEx", L"Windows 8" },             // ioapiset.h, Windows 8
        { "WaitOnAddress", L"Windows 8" },                     // synchapi.h, Windows 8 (api-ms-win-core-synch-l1-2-0)
        { "WakeByAddressSingle", L"Windows 8" },               // synchapi.h, Windows 8
        { "WakeByAddressAll", L"Windows 8" },                  // synchapi.h, Windows 8
        { "InitializeSynchronizationBarrier", L"Windows 8" },  // synchapi.h, Windows 8
        { "EnterSynchronizationBarrier", L"Windows 8" },       // synchapi.h, Windows 8
        { "DeleteSynchronizationBarrier", L"Windows 8" },      // synchapi.h, Windows 8
        { "PrefetchVirtualMemory", L"Windows 8" },             // memoryapi.h, Windows 8
        { "GetProcessMitigationPolicy", L"Windows 8" },        // processthreadsapi.h, Windows 8
        { "SetProcessMitigationPolicy", L"Windows 8" },        // processthreadsapi.h, Windows 8
        { "GetThreadInformation", L"Windows 8" },              // processthreadsapi.h, Windows 8
        { "SetThreadInformation", L"Windows 8" },              // processthreadsapi.h, Windows 8
        { "GetFirmwareType", L"Windows 8" },                   // winbase.h, Windows 8
        { "GetProcessInformation", L"Windows 8" },             // processthreadsapi.h, Windows 8 (T33g)
        { "SetProcessInformation", L"Windows 8" },             // processthreadsapi.h, Windows 8 (T33g)
        { "DiscardVirtualMemory", L"Windows 8.1" },            // memoryapi.h, Windows 8.1 Update
        { "OfferVirtualMemory", L"Windows 8.1" },              // memoryapi.h, Windows 8.1 Update
        { "ReclaimVirtualMemory", L"Windows 8.1" },            // memoryapi.h, Windows 8.1 Update
        { "SetThreadDescription", L"Windows 10" },             // processthreadsapi.h, Windows 10 1607
        { "GetThreadDescription", L"Windows 10" },             // processthreadsapi.h, Windows 10 1607
        { "VirtualAlloc2", L"Windows 10" },                    // memoryapi.h, Windows 10 1803
        { "MapViewOfFile3", L"Windows 10" },                   // memoryapi.h, Windows 10 1803
        { "GetTempPath2W", L"Windows 10" },                    // fileapi.h, Windows 10 build 20348 / Windows 11
    };
    if (!name)
        return nullptr;
    for (const auto& e : kList)
        if (std::strcmp(e.name, name) == 0)
            return e.since;
    return nullptr;
}

bool IsApiSetNewerThanWin7(std::wstring_view dllName)
{
    std::wstring s(dllName);
    for (wchar_t& c : s)
        if (c >= L'A' && c <= L'Z')
            c = static_cast<wchar_t>(c - L'A' + L'a');
    if (s.size() <= 4 || s.compare(s.size() - 4, 4, L".dll") != 0)
        return false;
    s.resize(s.size() - 4);
    if (s.size() <= 16 || s.compare(0, 16, L"api-ms-win-core-") != 0)
        return false;
    // the last three '-' separated parts: "l<a>", "<b>", "<c>"
    size_t p3 = s.rfind(L'-');
    if (p3 == std::wstring::npos || p3 < 16)
        return false;
    size_t p2 = s.rfind(L'-', p3 - 1);
    if (p2 == std::wstring::npos || p2 < 16)
        return false;
    size_t p1 = s.rfind(L'-', p2 - 1);
    if (p1 == std::wstring::npos || p1 < 15 || s[p1 + 1] != L'l')
        return false;
    auto num = [&](size_t from, size_t to, unsigned* v) {
        if (from >= to)
            return false;
        *v = 0;
        for (size_t i = from; i < to; ++i) {
            if (s[i] < L'0' || s[i] > L'9')
                return false;
            *v = *v * 10 + static_cast<unsigned>(s[i] - L'0');
        }
        return true;
    };
    unsigned a = 0, b = 0, c = 0;
    if (!num(p1 + 2, p2, &a) || !num(p2 + 1, p3, &b) || !num(p3 + 1, s.size(), &c))
        return false;
    return a > 1 || (a == 1 && (b > 1 || (b == 1 && c > 0)));
}

bool IsApiSetFromKb2999226(std::wstring_view dllName)
{
    // Source: Windows 7 field test (Windows 7 SP1 with the UCRT update): these names were loaded from
    // C:\Windows\system32, api-ms-win-core-sysinfo-l1-2-0.dll was missing there. Only names that IsApiSetNewerThanWin7
    // flags are listed (timezone-l1-1-0 is an l1-1-0 name).
    static const wchar_t* const kNames[] = {
        L"api-ms-win-core-file-l1-2-0.dll",         L"api-ms-win-core-file-l2-1-0.dll",
        L"api-ms-win-core-localization-l1-2-0.dll", L"api-ms-win-core-processthreads-l1-1-1.dll",
        L"api-ms-win-core-synch-l1-2-0.dll",
    };
    for (const wchar_t* n : kNames)
        if (util::EqualNoCase(dllName, n))
            return true;
    return false;
}

namespace {

// T34d (defect D1): the ucrtbase.dll that real api-ms-win-crt-*.dll forwarders of the list forward to (CopyDepsDlg.h
// "UCRT forwarder target"). Appends one vcRuntime entry, or nothing. May throw std::bad_alloc.
// The activation context for the imports of 'path' as DepGraph::SxsFor picks it: the file's own RT_MANIFEST id 2 (a DLL),
// else the root's. 'pe' may be null (not parsed: the root's).
std::shared_ptr<const SxsContext> SxsForFile(const DepGraph& g, const std::wstring& path, const PeFile* pe)
{
    std::shared_ptr<const SxsContext> sxs;
    if (pe && pe->Info().isDll && pe->Info().manifestId == 2)
        sxs = SxsContext::ForPe(path, pe->Manifest(), true, pe->Info().machine);
    if (!sxs) {
        const DepModule& root = g.Root();
        if (root.pe) {
            const PeInfo& info = root.pe->Info();
            const std::string manifest = info.manifestId == (info.isDll ? 2u : 1u) ? root.pe->Manifest() : std::string();
            sxs = SxsContext::ForPe(root.path, manifest, info.isDll, g.Machine());
        }
    }
    return sxs;
}

bool IsSystemResult(const ResolveResult& rr)
{
    return rr.how == ResolveHow::KnownDll || rr.how == ResolveHow::ApiSet || util::IsUnderWindowsDir(rr.path);
}

#ifdef _DEBUG
bool DebugEnvIs1(const wchar_t* name)
{
    wchar_t v[4] = {};
    return ::GetEnvironmentVariableW(name, v, 4) == 1 && v[0] == L'1';
}
#endif

void AddUcrtForwarderTarget(const DepGraph& g, SourceList& s, WORD rootMachine, bool* win7Hit)
{
    const ::Resolver* resolver = g.GetResolver();
    if (!resolver)
        return;
    const size_t n = g.ModuleCount();
    for (size_t id = 0; id < n; ++id) {   // any ucrtbase.dll of the graph (found or a placeholder): the existing rules
        const DepModule& m = g.Module(static_cast<int>(id));
        if (LowerName(m.path) == L"ucrtbase.dll")
            return;
        std::wstring norm;   // review_T34 S1: a placeholder's name may be "ucrtbase" (forwarder string "ucrtbase._Exit")
        if (m.path.empty() && Resolver::NormalizeName(m.name, &norm) && util::EqualNoCase(norm, L"ucrtbase.dll"))
            return;
    }
    const SourceFile* importer = nullptr;
    bool delayOnly = true;
    for (const SourceFile& f : s.files) {
        if (f.root || !f.vcRuntime || f.wrongBitness || f.redist || f.ucrtdFwd)
            continue;
        const std::wstring lower = LowerName(f.path);
        if (lower.size() <= 15 || lower.compare(0, 15, L"api-ms-win-crt-") != 0)
            continue;
        if (!importer || (delayOnly && !f.delayOnly))
            importer = &f;
        delayOnly = delayOnly && f.delayOnly;
    }
    if (!importer)
        return;
    // the importer's activation context as DepGraph::SxsFor picks it: its own RT_MANIFEST id 2, else the root's
    const int impId = g.FindByPath(importer->path);
    const std::shared_ptr<const SxsContext> sxs =
        SxsForFile(g, importer->path, impId > 0 ? g.Module(impId).pe.get() : nullptr);
    ResolveResult rr = resolver->Resolve(L"ucrtbase.dll", importer->path, sxs.get());
#ifdef _DEBUG
    if (DebugEnvIs1(L"DW32_TEST_NO_UCRT_TARGET")) {   // T34f: Debug-only test switch, the lookup finds nothing
        rr.path.clear();
        rr.rejectedPath.clear();
        rr.rejectedMachine = 0;
    }
#endif
    if (!rr.Found()) {   // review_T34 G1: only a note (not counted as "not found": that count is the graph's)
        s.ucrtFwdTargetMissing = true;
        if (!rr.rejectedPath.empty() && rr.rejectedMachine != 0)
            s.ucrtFwdTargetRejected = rr.rejectedPath;
        s.ucrtFwdSdkDir = FindUcrtRedistDir(rootMachine);
        return;
    }
    for (const SourceFile& f : s.files)
        if (util::NormalizeKey(f.path) == util::NormalizeKey(rr.path))
            return;   // cannot happen (no ucrtbase.dll in the graph); never two entries for one file
    SourceFile f;
    f.path = rr.path;
    f.system = IsSystemResult(rr);
    f.delayOnly = delayOnly;
    f.vcRuntime = true;
    f.fwdTarget = true;
    f.sxs = IsUnderWinSxS(rr.path);
    WORD machine = rr.machine;
    PeFile pe;
    std::wstring err;
    const bool parsed = pe.Load(rr.path, &err);
    if (parsed && machine == 0)
        machine = pe.Info().machine;   // KnownDll results are not probed by the Resolver
    f.wrongBitness = rootMachine != 0 && machine != rootMachine;
    if (parsed) {
        CheckWin7(pe, f);
        *win7Hit = *win7Hit || !f.win8Funcs.empty() || !f.newerApiSets.empty();
    }
    f.version = FileVersionText(rr.path);
    s.files.push_back(std::move(f));
}

// T34f (defect D2): the files that the added fwdTarget ucrtbase.dll needs, resolved like a graph module's imports
// (CopyDepsDlg.h "UCRT forwarder target"). Appends fwdDep entries. May throw std::bad_alloc.
constexpr size_t kMaxFwdDeps = 64;

void AddFwdTargetImports(const DepGraph& g, SourceList& s, WORD rootMachine, bool* win7Hit)
{
    const ::Resolver* resolver = g.GetResolver();
    size_t t = s.files.size();
    for (size_t i = 0; i < s.files.size(); ++i)
        if (s.files[i].fwdTarget)
            t = i;
    if (!resolver || t == s.files.size() || t == s.ucrtIndex || s.files[t].wrongBitness)
        return;   // none, or the Windows SDK suite replaces it (it has its own forwarders), or never chosen
    std::unordered_set<std::wstring> keys, names;   // the list's paths and file names: never added twice
    for (const SourceFile& f : s.files) {
        keys.insert(util::NormalizeKey(f.path));
        names.insert(LowerName(f.path));
    }
    std::vector<size_t> queue{ t };   // indices into s.files (an entry again when its delayOnly was cleared)
    size_t added = 0;
    for (size_t q = 0; q < queue.size(); ++q) {
        const size_t from = queue[q];
        const std::wstring fromPath = s.files[from].path;
        const bool fromDelay = s.files[from].delayOnly;
        PeFile pe;
        std::wstring err;
        if (!pe.Load(fromPath, &err))
            continue;
        const std::shared_ptr<const SxsContext> sxs = SxsForFile(g, fromPath, &pe);
        for (const PeImportModule& im : pe.Imports()) {
            if (im.dllName.empty())
                continue;
            const bool delayOnly = fromDelay || im.delayLoad;
            const ResolveResult rr = resolver->Resolve(util::Utf8ToWide(im.dllName), fromPath, sxs.get());
            if (!rr.Found() || IsSystemResult(rr))
                continue;   // not found / system / API set: not added, not followed, not counted
            const std::wstring key = util::NormalizeKey(rr.path);
            if (keys.count(key)) {
                for (size_t k = 0; k < s.files.size(); ++k) {   // one of ours reached statically now: not delay-only
                    SourceFile& e = s.files[k];
                    if (e.fwdDep && e.delayOnly && !delayOnly && util::NormalizeKey(e.path) == key) {
                        e.delayOnly = false;
                        queue.push_back(k);
                    }
                }
                continue;
            }
            const std::wstring lower = LowerName(rr.path);
            if (names.count(lower) || added >= kMaxFwdDeps)
                continue;   // a file of that name is in the list already (never two of one name); the limit
            keys.insert(key);
            names.insert(lower);
            ++added;
            SourceFile f;
            f.path = rr.path;
            f.delayOnly = delayOnly;
            f.fwdDep = true;
            if (IsVcRuntimeName(rr.path)) {
                f.vcRuntime = true;
                f.sxs = IsUnderWinSxS(rr.path);
                PeFile dp;
                const bool parsed = dp.Load(rr.path, &err);
                const WORD machine = rr.machine ? rr.machine : parsed ? dp.Info().machine : 0;
                f.wrongBitness = rootMachine != 0 && machine != rootMachine;
                if (parsed) {
                    CheckWin7(dp, f);
                    *win7Hit = *win7Hit || !f.win8Funcs.empty() || !f.newerApiSets.empty();
                }
                f.version = FileVersionText(rr.path);
            }
            const bool follow = !f.wrongBitness;
            s.files.push_back(std::move(f));
            if (follow)
                queue.push_back(s.files.size() - 1);
        }
    }
}

}  // namespace

SourceList BuildSourceList(const DepGraph& g, bool incomplete)
{
    SourceList s;
    s.incomplete = incomplete;
    const size_t n = g.ModuleCount();
    if (n == 0)
        return s;
    s.rootPath = g.Root().path;
    const WORD rootMachine = g.Root().machine;

    // Reachable from the root without a Delay edge (Static and Forwarded edges count as load-time dependencies).
    std::vector<unsigned char> direct(n, 0);
    std::vector<int> queue;
    queue.reserve(n);
    direct[0] = 1;
    queue.push_back(0);
    const std::vector<DepEdge>& edges = g.Edges();
    for (size_t q = 0; q < queue.size(); ++q) {
        for (int ei : g.Module(queue[q]).outEdges) {
            if (ei < 0 || static_cast<size_t>(ei) >= edges.size())
                continue;
            const DepEdge& e = edges[static_cast<size_t>(ei)];
            if (e.kind == EdgeKind::Delay || e.to < 0 || static_cast<size_t>(e.to) >= n || direct[static_cast<size_t>(e.to)])
                continue;
            direct[static_cast<size_t>(e.to)] = 1;
            queue.push_back(e.to);
        }
    }

    // T32a: reachable from the root through ANY edge without passing THROUGH a Windows system module that is not itself a
    // runtime file (a runtime file is a VC runtime of the application only when the application - not just Windows, e.g.
    // gdi32full -> ucrtbase - needs it). Runtime files reached only through system modules keep the system rule.
    auto isSystem = [&](const DepModule& m) {
        return (m.flags & (ModuleFlag::System | ModuleFlag::KnownDll | ModuleFlag::ApiSet)) != 0 ||
               util::IsUnderWindowsDir(m.path);
    };
    // appDirect (T32d, review_T32 G1): the same walk without Delay edges - the delayOnly of a runtime file
    auto walkApp = [&](bool skipDelay, std::vector<unsigned char>& seen) {
        seen.assign(n, 0);
        queue.clear();
        seen[0] = 1;
        queue.push_back(0);
        for (size_t q = 0; q < queue.size(); ++q) {
            const DepModule& from = g.Module(queue[q]);
            if (queue[q] != 0 && isSystem(from) && !IsVcRuntimeName(from.path))
                continue;   // reached, but not walked through
            for (int ei : from.outEdges) {
                if (ei < 0 || static_cast<size_t>(ei) >= edges.size())
                    continue;
                const DepEdge& e = edges[static_cast<size_t>(ei)];
                if ((skipDelay && e.kind == EdgeKind::Delay) || e.to < 0 || static_cast<size_t>(e.to) >= n ||
                    seen[static_cast<size_t>(e.to)])
                    continue;
                seen[static_cast<size_t>(e.to)] = 1;
                queue.push_back(e.to);
            }
        }
    };
    std::vector<unsigned char> app, appDirect;
    walkApp(false, app);
    walkApp(true, appDirect);

    // VC++ runtime choice (VcRuntimeSets.h): what the application's own modules import from the VC++ 14.x runtime family,
    // and the highest MSVC linker version among those modules
    s.rootMachine = rootMachine;
    std::map<std::wstring, std::pair<std::set<std::string>, std::set<WORD>>> vcNeeds;
    auto collectVcImports = [&](const PeFile& pe) {
        bool any = false;
        for (const PeImportModule& im : pe.Imports()) {
            const std::wstring dll = AsciiLower(im.dllName);
            if (!IsVc14RuntimeName(dll))
                continue;
            any = true;
            auto& need = vcNeeds[dll];
            for (const PeImportFunc& fn : im.funcs) {
                if (fn.byOrdinal)
                    need.second.insert(fn.ordinal);
                else if (!fn.name.empty())
                    need.first.insert(fn.name);
            }
        }
        const PeInfo& info = pe.Info();
        if (any && info.majorLinkerVersion == 14) {
            const unsigned v = 1400u + info.minorLinkerVersion;
            if (v > s.appLinker)
                s.appLinker = v;
        }
    };

    std::unordered_set<std::wstring> seen;
    seen.reserve(n);
    s.files.reserve(n);
    std::vector<std::wstring> ucrtdImports;   // T33b: the api-ms-win-*.dll names the first Debug UCRT imports (lower case)
    bool ucrtdSeen = false;
    bool win7Hit = false, win7HitDebug = false;
    for (size_t id = 0; id < n; ++id) {
        const DepModule& m = g.Module(static_cast<int>(id));
        if (m.flags & ModuleFlag::ApiSetVirtual)
            continue;   // API-set placeholder without a host: no file, not "missing" (review_T20 re-review 1, point 3)
        if (m.IsMissing()) {
            ++s.missing;
            continue;
        }
        if (m.path.empty())
            continue;
        if (!seen.insert(util::NormalizeKey(m.path)).second)
            continue;
        if (m.pe && app[id] && (id == 0 || (!isSystem(m) && !IsVcRuntimeName(m.path))))
            collectVcImports(*m.pe);
        SourceFile f;
        f.path = m.path;
        f.root = (id == 0);
        f.system = !f.root && isSystem(m);
        f.delayOnly = !f.root && !direct[id];
        if (!f.root && app[id] && IsVcRuntimeName(m.path)) {
            f.vcRuntime = true;
            f.wrongBitness = rootMachine != 0 && m.machine != rootMachine;
            f.sxs = IsUnderWinSxS(m.path);
            f.delayOnly = !appDirect[id];   // T32d: on the application's own paths (CopyDepsDlg.h "delayOnly")
            // T33b: the Windows 7 check
            if (m.pe) {
                CheckWin7(*m.pe, f);
                if (!f.win8Funcs.empty() || !f.newerApiSets.empty()) {
                    win7Hit = true;
                    win7HitDebug = win7HitDebug || IsDebugRuntimeName(m.path);
                }
                if (!ucrtdSeen && !f.wrongBitness && LowerName(m.path) == L"ucrtbased.dll") {
                    ucrtdSeen = true;
                    for (const PeImportModule& im : m.pe->Imports()) {
                        const std::wstring dll = AsciiLower(im.dllName);
                        if (dll.size() > 11 && dll.compare(0, 11, L"api-ms-win-") == 0 &&
                            std::find(ucrtdImports.begin(), ucrtdImports.end(), dll) == ucrtdImports.end())
                            ucrtdImports.push_back(dll);
                    }
                    s.ucrtdIndex = s.files.size();
                }
            }
            f.version = FileVersionText(m.path);
        }
        s.files.push_back(std::move(f));
    }
    for (auto& kv : vcNeeds) {
        VcImport vi;
        vi.dll = kv.first;
        vi.names.assign(kv.second.first.begin(), kv.second.first.end());
        vi.ordinals.assign(kv.second.second.begin(), kv.second.second.end());
        s.vcImports.push_back(std::move(vi));
    }
    AddUcrtForwarderTarget(g, s, rootMachine, &win7Hit);   // T34d (D1): Windows 7 / 8.1 only, see CopyDepsDlg.h
    // T34f: the SDK replacement before the win7Hit block (independent of it), so that the fwdTarget's imports are known
    AddReleaseUcrt(s, rootMachine);
    AddFwdTargetImports(g, s, rootMachine, &win7Hit);   // T34f (D2): only with a fwdTarget entry
    if (win7Hit) {   // T33b: shown in the summary only
        // T33g (review_T33 S6): an MFC runtime in the list -> prefer an installation that has Microsoft.VC143.MFC too
        bool mfc = false;
        for (const SourceFile& f : s.files)
            mfc = mfc || (f.vcRuntime && LowerName(f.path).compare(0, 3, L"mfc") == 0);
        const Vc143Dirs rel = FindVc143(rootMachine, false, mfc);
        s.vc143Dir = rel.crt;
        s.vc143MfcDir = rel.mfc;
        s.vc143Ver = rel.ver;
        if (win7HitDebug) {
            const Vc143Dirs dbg = FindVc143(rootMachine, true, mfc);
            s.vc143DebugDir = dbg.crt;
            s.vc143DebugMfcDir = dbg.mfc;
            s.vc143DebugVer = dbg.ver;
        }
    }

    AddDebugUcrtForwarders(s, rootMachine, ucrtdImports);
    return s;
}

namespace {

// T32a: the system's Release UCRT is replaced by the Windows SDK app-local UCRT folder (see CopyDepsDlg.h)
void AddReleaseUcrt(SourceList& s, WORD rootMachine)
{
    size_t ucrt = s.files.size();
    for (size_t i = 0; i < s.files.size(); ++i) {
        const SourceFile& f = s.files[i];
        if (f.vcRuntime && !f.wrongBitness && f.system && LowerName(f.path) == L"ucrtbase.dll") {
            ucrt = i;   // T32d: an application-local (non-system) ucrtbase.dll is copied as it is
            break;
        }
    }
    if (ucrt == s.files.size() || !UcrtRedistArch(rootMachine))
        return;   // no system UCRT, or no SDK architecture for this Machine: nothing to replace, no note
    const std::wstring dir = FindUcrtRedistDir(rootMachine);
    std::vector<std::wstring> suite;
    if (!dir.empty())
        suite = UcrtRedistFiles(dir);
    if (suite.empty()) {
        s.ucrtRedistMissing = true;
        s.ucrtRedistUnreadable = !dir.empty();   // FindUcrtRedistDir saw its ucrtbase.dll: the listing failed
        return;
    }
    s.ucrtRedistDir = dir;
    std::unordered_set<std::wstring> suiteNames;
    for (const std::wstring& p : suite)
        suiteNames.insert(LowerName(p));
    std::vector<SourceFile> out;
    out.reserve(s.files.size() + suite.size());
    for (size_t i = 0; i < s.files.size(); ++i) {
        SourceFile& f = s.files[i];
        if (!f.root && suiteNames.count(LowerName(f.path)))
            f.sdkReplaced = true;   // one file per name of the SDK folder when it is used (never two ucrtbase.dll)
        const bool isUcrt = i == ucrt;
        const bool delayOnly = f.delayOnly;
        if (i == s.ucrtdIndex)
            s.ucrtdIndex = out.size();   // T33b: the Debug UCRT entry moves with the inserted files
        out.push_back(std::move(f));
        if (isUcrt) {
            s.ucrtIndex = out.size() - 1;
            for (const std::wstring& p : suite) {
                SourceFile r;
                r.path = p;
                r.delayOnly = delayOnly;
                r.vcRuntime = true;
                r.redist = true;
                out.push_back(std::move(r));
            }
        }
    }
    s.files = std::move(out);
}

// T33b: the api-ms-win-*.dll forwarders of the SDK UCRT folder that the Debug UCRT imports (CopyDepsDlg.h "Debug UCRT")
void AddDebugUcrtForwarders(SourceList& s, WORD rootMachine, const std::vector<std::wstring>& imports)
{
    if (s.ucrtdIndex >= s.files.size() || !UcrtRedistArch(rootMachine))
        return;
    const std::wstring dir = s.ucrtRedistDir.empty() ? FindUcrtRedistDir(rootMachine) : s.ucrtRedistDir;
    if (dir.empty()) {
        s.ucrtdFwdMissing = true;
        return;
    }
    s.ucrtdFwdDir = dir;
    std::vector<SourceFile> fwd;
    for (const std::wstring& name : imports) {
        const std::wstring p = util::Combine(dir, name);
        WIN32_FIND_DATAW fd = {};   // the file's own spelling of the name (e.g. "API-MS-Win-core-xstate-l2-1-0.dll")
        const HANDLE h = ::FindFirstFileExW(util::ToFileApiPath(p).c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch,
                                            nullptr, 0);
        if (h == INVALID_HANDLE_VALUE)
            continue;
        ::FindClose(h);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        SourceFile r;
        r.path = util::Combine(dir, fd.cFileName);
        r.delayOnly = s.files[s.ucrtdIndex].delayOnly;
        r.vcRuntime = true;
        r.ucrtdFwd = true;
        fwd.push_back(std::move(r));
    }
    std::sort(fwd.begin(), fwd.end(), [](const SourceFile& a, const SourceFile& b) {
        return ::lstrcmpiW(util::BaseName(a.path).c_str(), util::BaseName(b.path).c_str()) < 0;
    });
    const size_t at = s.ucrtdIndex + 1;
    if (s.ucrtIndex < s.files.size() && s.ucrtIndex >= at)
        s.ucrtIndex += fwd.size();
    s.files.insert(s.files.begin() + static_cast<std::ptrdiff_t>(at), std::make_move_iterator(fwd.begin()),
                   std::make_move_iterator(fwd.end()));
}

}  // namespace

const wchar_t* UcrtRedistArch(WORD machine)
{
    return machine == IMAGE_FILE_MACHINE_I386    ? L"x86"
         : machine == IMAGE_FILE_MACHINE_AMD64   ? L"x64"
         : machine == IMAGE_FILE_MACHINE_ARM64   ? L"arm64"
         : machine == IMAGE_FILE_MACHINE_ARMNT   ? L"arm"   // old SDK layout only (Redist\ucrt\DLLs\arm)
                                                 : nullptr;
}

std::wstring FindUcrtRedistDir(WORD machine)
{
    const wchar_t* arch = UcrtRedistArch(machine);
    if (!arch)
        return std::wstring();
#ifdef _DEBUG
    // T34d: Debug-only test switch (CopyDepsDlg.h "UCRT forwarder target"): behave as if no SDK were installed
    wchar_t noSdk[4] = {};
    if (::GetEnvironmentVariableW(L"DW32_TEST_NO_UCRT_REDIST", noSdk, 4) == 1 && noSdk[0] == L'1')
        return std::wstring();
#endif
    // Kits roots: the registry (both views), then the default install folders
    std::vector<std::wstring> roots;
    auto addRoot = [&](std::wstring r) {
        while (r.size() > 3 && (r.back() == L'\\' || r.back() == L'/'))
            r.pop_back();
        if (r.empty())
            return;
        for (const std::wstring& x : roots)
            if (util::NormalizeKey(x) == util::NormalizeKey(r))
                return;
        roots.push_back(std::move(r));
    };
    static const REGSAM kViews[] = { KEY_WOW64_64KEY, KEY_WOW64_32KEY };
    for (REGSAM v : kViews) {
        std::wstring r;
        if (util::RegReadString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots", L"KitsRoot10",
                                &r, v))
            addRoot(r);
    }
    for (const wchar_t* env : { L"ProgramFiles(x86)", L"ProgramFiles" }) {
        const std::wstring pf = util::GetEnvVar(env);
        if (!pf.empty())
            addRoot(util::Combine(pf, L"Windows Kits\\10"));
    }
    auto usable = [&](const std::wstring& d) {
        WORD m = 0;
        return util::FileExists(util::Combine(d, L"ucrtbase.dll")) &&
               loadtest::ReadTargetInfo(util::Combine(d, L"ucrtbase.dll"), &m, nullptr, nullptr) && m == machine;
    };
    // Redist\<version>\ucrt\DLLs\<arch> of EVERY root, highest version first ("10.0.26100.0": numeric compare per part;
    // equal versions keep the root order); then the old layout of each root (T32d, review_T32 suggestion 5)
    std::vector<std::pair<std::vector<unsigned long>, std::wstring>> versions;   // (version, the <arch> folder)
    for (const std::wstring& root : roots) {
        const std::wstring redist = util::Combine(root, L"Redist");
        WIN32_FIND_DATAW fd = {};
        const HANDLE h = ::FindFirstFileExW(util::ToFileApiPath(util::Combine(redist, L"*")).c_str(), FindExInfoBasic, &fd,
                                            FindExSearchLimitToDirectories, nullptr, 0);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                    continue;
                std::vector<unsigned long> parts;
                const wchar_t* p = fd.cFileName;
                bool ok = *p >= L'0' && *p <= L'9';
                while (ok && *p) {
                    wchar_t* end = nullptr;
                    parts.push_back(std::wcstoul(p, &end, 10));
                    if (end == p) {
                        ok = false;
                        break;
                    }
                    p = end;
                    if (*p == L'.')
                        ++p;
                    else if (*p)
                        ok = false;
                }
                if (ok && !parts.empty())
                    versions.emplace_back(std::move(parts),
                                          util::Combine(util::Combine(util::Combine(redist, fd.cFileName), L"ucrt\\DLLs"),
                                                        arch));
            } while (::FindNextFileW(h, &fd));
            ::FindClose(h);
        }
    }
    std::stable_sort(versions.begin(), versions.end(),
                     [](const auto& a, const auto& b) { return a.first > b.first; });
    for (const auto& v : versions)
        if (usable(v.second))
            return v.second;
    for (const std::wstring& root : roots) {
        const std::wstring old = util::Combine(util::Combine(util::Combine(root, L"Redist"), L"ucrt\\DLLs"), arch);
        if (usable(old))   // older SDK layout
            return old;
    }
    return std::wstring();
}

namespace {

std::wstring UpperName(const std::wstring& path)
{
    std::wstring n = util::BaseName(path);
    if (!n.empty())
        ::CharUpperBuffW(&n[0], static_cast<DWORD>(n.size()));
    return n;
}

}  // namespace

Selection Select(const SourceList& list, const Options& opt)
{
    Selection s;
    s.chosen.reserve(list.files.size());
    // T32d: the SDK UCRT files take the place of the graph's ucrtbase (and the files of the same names) only when that
    // ucrtbase entry would be chosen (vcRuntime on, right bitness by construction, not left out as delay-only)
    bool useSdk = false;
    if (list.ucrtIndex < list.files.size()) {
        const SourceFile& u = list.files[list.ucrtIndex];
        useSdk = opt.vcRuntime && !u.wrongBitness && !(u.delayOnly && !opt.delay);
    }
    // T33b: the Debug UCRT forwarders go with their ucrtbased.dll; a name the chosen Release SDK files have is left out
    bool useUcrtd = false;
    if (list.ucrtdIndex < list.files.size()) {
        const SourceFile& u = list.files[list.ucrtdIndex];
        useUcrtd = opt.vcRuntime && !u.wrongBitness && !(u.delayOnly && !opt.delay);
    }
    // T34f: the fwdTarget's own imports (fwdDep) go with it (CopyDepsDlg.h "UCRT forwarder target")
    bool useFwd = false;
    for (const SourceFile& u : list.files)
        if (u.fwdTarget)
            useFwd = opt.vcRuntime && !u.wrongBitness && !(u.delayOnly && !opt.delay) && !(useSdk && u.sdkReplaced);
    std::unordered_set<std::wstring> sdkNames;
    if (useSdk && useUcrtd)
        for (const SourceFile& f : list.files)
            if (f.redist)
                sdkNames.insert(LowerName(f.path));
    for (size_t i = 0; i < list.files.size(); ++i) {
        const SourceFile& f = list.files[i];
        if (useSdk ? f.sdkReplaced : f.redist)
            continue;   // the other side of the replacement: not part of this selection, not counted
        if (f.ucrtdFwd && (!useUcrtd || sdkNames.count(LowerName(f.path))))
            continue;   // T33b: not counted either
        if (f.fwdDep && !useFwd)
            continue;   // T34f: not counted either
        if (f.root) {
            if (opt.root)
                s.chosen.push_back(i);
            continue;
        }
        if (f.vcRuntime) {   // T32a: decided by the VCRuntime option only (never by the system rule)
            if (!opt.vcRuntime) {
                ++s.vcExcluded;
                continue;
            }
            if (f.wrongBitness) {
                ++s.vcWrongBitness;
                continue;
            }
            if (f.delayOnly && !opt.delay) {
                ++s.delayExcluded;
                continue;
            }
            s.chosen.push_back(i);
            ++s.vcChosen;
            continue;
        }
        if (f.system && !opt.system) {
            ++s.systemExcluded;
            continue;
        }
        if (f.delayOnly && !opt.delay) {
            ++s.delayExcluded;
            continue;
        }
        s.chosen.push_back(i);
    }
    std::unordered_map<std::wstring, size_t> names;
    names.reserve(s.chosen.size());
    for (size_t i : s.chosen)
        ++names[UpperName(list.files[i].path)];
    for (const auto& kv : names)
        if (kv.second > 1)
            s.sameName += kv.second;
    return s;
}

std::wstring RenamedName(const std::wstring& fileName, unsigned k)
{
    const size_t dot = fileName.find_last_of(L'.');
    const bool hasExt = dot != std::wstring::npos && dot > 0;
    const std::wstring stem = hasExt ? fileName.substr(0, dot) : fileName;
    const std::wstring ext = hasExt ? fileName.substr(dot) : std::wstring();
    return stem + L" (" + std::to_wstring(k) + L")" + ext;
}

namespace {

const wchar_t kCaption[] = L"Copy All Dependencies to Folder";
const wchar_t kIniSection[] = L"CopyDependencies";
const wchar_t kIniLastFolder[] = L"LastFolder";
constexpr UINT WM_CD_DONE = WM_APP + 0x321;   // worker -> dialog: the copy loop ended
constexpr UINT_PTR kTimerId = 1;
constexpr DWORD kGraceMs = 3000;              // after a cancel: wait this long for the worker, then let the dialog close
constexpr DWORD kGraceClosingMs = 1000;       // the same while the frame is closing (the exit join budget follows)
const wchar_t kUcrtMissingNote[] =
    L"UCRT redistributable (Windows SDK) not found: copied this system's ucrtbase.dll only; Windows 7/8.1 may need "
    L"KB2999226 or the VC++ Redistributable";
const wchar_t kUcrtUnreadableNote[] =
    L"UCRT redistributable (Windows SDK) folder could not be read: copied this system's ucrtbase.dll only; Windows 7/8.1 "
    L"may need KB2999226 or the VC++ Redistributable";
// the preview's one-line forms (review_T32 G2: the preview must not be clipped; the summary has the full text)
const wchar_t kUcrtMissingShort[] = L"Windows SDK UCRT not found: this system's ucrtbase.dll is used (see the summary).";
const wchar_t kUcrtUnreadableShort[] =
    L"Windows SDK UCRT folder unreadable: this system's ucrtbase.dll is used (see the summary).";
// T34d (D1): the ucrtbase.dll that real api-ms-win-crt-*.dll forwarders forward to (SourceFile::fwdTarget)
const wchar_t kFwdTargetShort[] =
    L"ucrtbase.dll added: the api-ms-win-crt-*.dll files forward to it (see the summary).";
const wchar_t kFwdTargetLabel[] = L" (forwarder target of api-ms-win-crt-*)";
// T34f: a file the added ucrtbase.dll needs (SourceFile::fwdDep); the ucrtbase.dll that was not found (review_T34 G1)
const wchar_t kFwdDepLabel[] = L" (needed by the added ucrtbase.dll)";
const wchar_t kFwdMissingShort[] =
    L"ucrtbase.dll not found: the api-ms-win-crt-*.dll files forward to it (see the summary).";
const wchar_t kFwdMissingNote[] =
    L"Note: ucrtbase.dll was not found on this computer: the copied api-ms-win-crt-*.dll files forward to it; the "
    L"target needs it (the Windows SDK app-local UCRT, or KB2999226 / the VC++ Redistributable)";
// T33b
const wchar_t kUcrtdMissingShort[] =
    L"Windows SDK UCRT not found: the Debug UCRT's api-ms-win-core-* files are not copied (see the summary).";
const wchar_t kUcrtdMissingNote[] =
    L"Note: Windows SDK UCRT redistributable not found: the api-ms-win-core-*.dll files that the Debug UCRT "
    L"(ucrtbased.dll) imports were not copied; Windows 7/8.1 lack some of them (e.g. api-ms-win-core-sysinfo-l1-2-0.dll).\r\n";
const wchar_t kSystemShort[] =
    L"System DLLs belong to this Windows version: do not deploy them to another one (see the summary).";
const wchar_t kSystemNote[] =
    L"Note: Windows system DLLs were copied. They belong to this Windows version and usually do not work on another "
    L"one, or even break the program there (KnownDLLs in the program folder are ignored, other system DLLs there are "
    L"loaded instead of the target system's own). Copy them only for the same Windows version.\r\n";
const wchar_t kSxsNote[] =
    L"Note: VC++ 2005/2008 runtime files from WinSxS were copied: they are side-by-side assemblies, copying the DLLs "
    L"alone may not be enough - install the matching VC++ 2005/2008 Redistributable on the target system.\r\n";

// ------------------------------------------------------------------------------------------ the shared job

enum class Res : unsigned char {
    NotRun, Copied, Overwritten, Renamed, SkipExists, SkipSameName, SkipIsSource, Failed, Cancelled
};

struct FileResult {
    Res res = Res::NotRun;
    bool replaced = false;   // copied, then overwritten by a later file of the same name (Overwrite)
    DWORD error = 0;
    std::wstring target;
};

// Shared by the dialog and the worker (std::shared_ptr): a worker that misses the grace time after a cancel keeps it alive
// after the dialog is gone. Everything except the counters and 'results' is immutable once the worker runs; result i is
// written by the worker only and read by the UI thread only after the worker ended.
struct Job {
    std::vector<std::wstring> sources;              // chosen files (full paths as in the graph: shown in the report), list order
    std::vector<std::wstring> access;               // the same files as this process opens them (FileApi(), see there)
    std::vector<std::wstring> allAccess;            // EVERY file of the list in that form (file identity check, O4)
    std::unordered_set<std::wstring> sourceKeys;    // util::NormalizeKey of EVERY file of the list (never overwritten)
    std::wstring folder;                            // full path of the destination folder
    Conflict conflict = Conflict::Skip;
    LONG runId = 0;                                 // number of this run in the process (temporary file names, O-R1)
    std::vector<FileResult> results;                // sized before the worker starts
    volatile LONG cancel = FALSE;                   // CopyFileExW's pbCancel (a BOOL)
    HANDLE cancelEvent = nullptr;                   // set together with 'cancel' (wakes the Debug test delays)
    volatile LONG current = -1;                     // index of the file being copied
    volatile LONG64 fileDone = 0;                   // bytes of the current file
    volatile LONG64 fileTotal = 0;
    HWND notify = nullptr;                          // dialog; Interlocked; nullptr once the dialog is destroyed
    const wchar_t* failure = nullptr;               // static text: the worker caught an exception
    DWORD testFileDelayMs = 0;                      // Debug: DW32_TEST_COPY_DELAY_MS (before each file)
    DWORD testChunkDelayMs = 0;                     // Debug: DW32_TEST_COPY_CHUNK_DELAY_MS (in every progress callback)
    DWORD testStallMs = 0;                          // Debug: DW32_TEST_COPY_STALL_MS (once, NOT ended by a cancel)
    volatile LONG testStalled = 0;

    Job() = default;
    Job(const Job&) = delete;
    Job& operator=(const Job&) = delete;
    ~Job()
    {
        if (cancelEvent)
            ::CloseHandle(cancelEvent);
    }
};

// review_T21 M1 - WOW64: NO Wow64FsRedirectGuard anywhere in this file. A source path is opened in the form
// ui::FileAccessPath gives (Clipboard.h: a 32-bit build turns the real "%windir%\System32\x" of the graph into
// "%windir%\Sysnative\x"; the graph's own "Sysnative" paths of a 64-bit target stay as they are), which works with
// redirection ON for CopyFileExW and every other API. The destination (folder, targets, temporary files) is used as
// typed: with redirection on, like any other 32-bit program. Then the file API form (long paths).
std::wstring FileApi(const std::wstring& path)
{
    return util::ToFileApiPath(ui::FileAccessPath(path));
}

bool PathExists(const std::wstring& apiPath)
{
    return ::GetFileAttributesW(apiPath.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// Removes one of the worker's own temporary files (Overwrite), also when it is read-only: CopyFileExW copies the source's
// attributes, and DeleteFileW fails with ERROR_ACCESS_DENIED on a read-only file (review_T21 S-R1). Both calls simply
// fail when the file is gone already.
void DeleteTemp(const std::wstring& apiTmp)
{
    ::SetFileAttributesW(apiTmp.c_str(), FILE_ATTRIBUTE_NORMAL);
    ::DeleteFileW(apiTmp.c_str());
}

// File identity (review_T21 O4): volume serial number + file index. false = unknown (cannot be opened, or the file
// system reports no index - e.g. some network redirectors give 0).
struct FileId {
    DWORD volume = 0, high = 0, low = 0;
    bool operator==(const FileId& o) const { return volume == o.volume && high == o.high && low == o.low; }
};

bool GetFileId(const std::wstring& apiPath, FileId* id)
{
    const HANDLE h = ::CreateFileW(apiPath.c_str(), FILE_READ_ATTRIBUTES,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    BY_HANDLE_FILE_INFORMATION fi = {};
    const BOOL ok = ::GetFileInformationByHandle(h, &fi);
    ::CloseHandle(h);
    if (!ok || (fi.nFileIndexHigh == 0 && fi.nFileIndexLow == 0))
        return false;
    id->volume = fi.dwVolumeSerialNumber;
    id->high = fi.nFileIndexHigh;
    id->low = fi.nFileIndexLow;
    return true;
}

DWORD CALLBACK CopyProgress(LARGE_INTEGER total, LARGE_INTEGER done, LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD, HANDLE,
                            HANDLE, LPVOID ctx)
{
    Job* j = static_cast<Job*>(ctx);
    ::InterlockedExchange64(&j->fileTotal, total.QuadPart);
    ::InterlockedExchange64(&j->fileDone, done.QuadPart);
#ifdef _DEBUG
    // a copy blocked in the file system (stalled share): once, in the first callback of the THIRD file, not ended by a
    // cancel - the path Abandon -> straggler -> WorkerReaper -> exit budget / ExitProcess (t21 item 9)
    if (j->testStallMs && j->current >= 2 && ::InterlockedExchange(&j->testStalled, 1) == 0)
        ::Sleep(j->testStallMs);
    if (j->testChunkDelayMs && ::WaitForSingleObject(j->cancelEvent, j->testChunkDelayMs) == WAIT_OBJECT_0)
        return PROGRESS_CANCEL;
#endif
    return j->cancel ? PROGRESS_CANCEL : PROGRESS_CONTINUE;   // PROGRESS_CANCEL: the system deletes the partial target
}

void CopyAll(Job& j)
{
    std::unordered_map<std::wstring, size_t> written;   // target key -> index of the file copied there (this list)
    written.reserve(j.sources.size());
    std::vector<FileId> sourceIds;   // identities of the list's files, read once when a target first exists on disk
    bool idsRead = false;
    // the existing file 'apiTarget' IS one of the list's files under another name (8.3, subst / mapped drive vs UNC,
    // junction, hard link, System32 vs Sysnative): never overwrite it, never put a "(2)" copy next to it
    auto isSourceFile = [&](const std::wstring& apiTarget) -> bool {
        FileId t;
        if (!GetFileId(apiTarget, &t))
            return false;
        if (!idsRead) {
            idsRead = true;
            sourceIds.reserve(j.allAccess.size());
            for (const std::wstring& s : j.allAccess) {
                if (j.cancel)
                    break;   // the caller checks 'cancel' next
                FileId f;
                if (GetFileId(s, &f))
                    sourceIds.push_back(f);
            }
        }
        for (const FileId& f : sourceIds)
            if (f == t)
                return true;
        return false;
    };
    for (size_t i = 0; i < j.sources.size(); ++i) {
        FileResult& r = j.results[i];
        if (j.cancel) {
            r.res = Res::Cancelled;
            continue;
        }
        ::InterlockedExchange(&j.current, static_cast<LONG>(i));
        ::InterlockedExchange64(&j.fileDone, 0);
        ::InterlockedExchange64(&j.fileTotal, 0);
#ifdef _DEBUG
        if (j.testFileDelayMs && ::WaitForSingleObject(j.cancelEvent, j.testFileDelayMs) == WAIT_OBJECT_0) {
            r.res = Res::Cancelled;
            continue;
        }
#endif
        const std::wstring& src = j.sources[i];
        const std::wstring name = util::BaseName(src);
        std::wstring target = util::Combine(j.folder, name);
        std::wstring key = util::NormalizeKey(target);
        std::wstring toApi = util::ToFileApiPath(target);
        r.target = target;
        if (j.sourceKeys.count(key)) {   // the folder holds this (or another listed) file itself: never overwrite it
            r.res = Res::SkipIsSource;
            continue;
        }
        const auto earlier = written.find(key);
        const bool inList = earlier != written.end();
        const bool onDisk = !inList && PathExists(toApi);
        if (onDisk && isSourceFile(toApi)) {   // the same check by file identity (review_T21 O4)
            r.res = Res::SkipIsSource;
            continue;
        }
        if (j.cancel) {
            r.res = Res::Cancelled;
            continue;
        }
        bool overwrite = false, renamed = false;
        if (inList || onDisk) {
            if (j.conflict == Conflict::Skip) {
                r.res = inList ? Res::SkipSameName : Res::SkipExists;
                continue;
            }
            if (j.conflict == Conflict::Overwrite) {
                overwrite = true;
            } else {
                bool found = false;
                for (unsigned k = 2; k < 10000 && !found && !j.cancel; ++k) {
                    std::wstring cand = util::Combine(j.folder, RenamedName(name, k));
                    std::wstring ck = util::NormalizeKey(cand);
                    std::wstring ca = util::ToFileApiPath(cand);
                    if (written.count(ck) || j.sourceKeys.count(ck) || PathExists(ca))
                        continue;
                    target = std::move(cand);
                    key = std::move(ck);
                    toApi = std::move(ca);
                    found = true;
                }
                if (!found) {
                    r.res = j.cancel ? Res::Cancelled : Res::Failed;
                    r.error = j.cancel ? 0 : ERROR_FILE_EXISTS;
                    continue;
                }
                renamed = true;
                r.target = target;
            }
        }
        BOOL ok = FALSE;
        DWORD err = 0;
        const std::wstring& from = j.access[i];
        LPBOOL cancelFlag = reinterpret_cast<LPBOOL>(const_cast<LONG*>(&j.cancel));
        if (overwrite) {
            // review_T21 O2: copy to a temporary file of the folder, then replace the old file in one step. A cancel or a
            // failure leaves the old file (and an earlier copy of this list with that name) untouched, and the temporary
            // file is removed on every path that does not move it (DeleteTemp: CopyFileExW gives it the SOURCE's
            // attributes, a read-only source makes it read-only - review_T21 S-R1). The name carries a per-run number
            // (review_T21 O-R1): a straggler of an earlier run of this process never shares a temporary file with this run.
            const std::wstring tmp = util::ToFileApiPath(util::Combine(
                j.folder, util::Format(L"~dw32-%lx-%lx-%zu.tmp", static_cast<unsigned long>(::GetCurrentProcessId()),
                                       static_cast<unsigned long>(j.runId), i)));
            // review_T21 re-review 2 O-F1: CopyFileExW opens the SOURCE before the destination, so a failure to open the
            // source says nothing about whether the temporary name was free. Check that first: a file already there
            // (a stale leftover) is never ours and is never deleted; the file is then reported as Failed (error 80).
            // COPY_FILE_FAIL_IF_EXISTS still covers a file that appears between this check and the copy.
            const bool tmpTaken = PathExists(tmp);
            ok = tmpTaken ? FALSE : ::CopyFileExW(from.c_str(), tmp.c_str(), &CopyProgress, &j, cancelFlag, COPY_FILE_FAIL_IF_EXISTS);
            if (!ok) {
                err = tmpTaken ? ERROR_FILE_EXISTS : ::GetLastError();
                // ERROR_FILE_EXISTS: a file of that name was there before (not ours) - left alone. Otherwise CopyFileExW
                // normally deletes its partial file itself; whatever is left (if anything) was created by this call: the
                // name was free just before it.
                if (!tmpTaken && err != ERROR_FILE_EXISTS && err != ERROR_ALREADY_EXISTS)
                    DeleteTemp(tmp);
            } else if (j.cancel) {
                // review_T21 O-R1: cancelled after the last progress callback - do not replace the target any more (the
                // dialog may already have reported this file as not copied)
                DeleteTemp(tmp);
                ok = FALSE;
                err = ERROR_REQUEST_ABORTED;
            } else if (!::MoveFileExW(tmp.c_str(), toApi.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                ok = FALSE;
                err = ::GetLastError();   // e.g. a read-only target: ERROR_ACCESS_DENIED
                DeleteTemp(tmp);
            }
        } else {
            ok = ::CopyFileExW(from.c_str(), toApi.c_str(), &CopyProgress, &j, cancelFlag, COPY_FILE_FAIL_IF_EXISTS);
            if (!ok)
                err = ::GetLastError();
        }
        if (ok) {
            r.res = renamed ? Res::Renamed : (overwrite ? Res::Overwritten : Res::Copied);
            if (inList && overwrite)
                j.results[earlier->second].replaced = true;   // Overwrite: the later file of the same name won
            written[key] = i;
        } else if (err == ERROR_REQUEST_ABORTED) {
            r.res = Res::Cancelled;   // the partial target was deleted by CopyFileExW
        } else if (!overwrite && !renamed && (err == ERROR_FILE_EXISTS || err == ERROR_ALREADY_EXISTS) &&
                   j.conflict == Conflict::Skip) {
            r.res = Res::SkipExists;   // appeared between the check and the copy
        } else {
            r.res = Res::Failed;
            r.error = err;
        }
    }
    ::InterlockedExchange(&j.current, static_cast<LONG>(j.sources.size()));
}

DWORD WINAPI CopyWorker(void* p)
{
    std::unique_ptr<std::shared_ptr<Job>> hold(static_cast<std::shared_ptr<Job>*>(p));
    Job& j = **hold;
    try {
        CopyAll(j);
    } catch (const std::bad_alloc&) {
        j.failure = L"internal error: out of memory while copying";
    } catch (...) {
        j.failure = L"internal error: unexpected exception while copying";
    }
    // T17b1 pattern (LoadTestDlg): a dialog that is gone has set 'notify' to nullptr (posts to nobody's queue then).
    const HWND h = static_cast<HWND>(::InterlockedCompareExchangePointer(reinterpret_cast<PVOID*>(&j.notify), nullptr,
                                                                         nullptr));
    if (h)
        ::PostMessageW(h, WM_CD_DONE, 0, 0);
    return 0;   // 'hold' releases this thread's reference (frees the job when the dialog is gone already)
}

// ------------------------------------------------------------------------------------------ folder helpers

std::wstring Unquote(std::wstring s)
{
    s = util::Trim(s);
    if (s.size() >= 2 && s.front() == L'"' && s.back() == L'"')
        s = util::Trim(std::wstring_view(s).substr(1, s.size() - 2));
    return s;
}

// "C:\a\b\" -> "C:\a\b" (a drive root "C:\" and a share root keep their backslash)
std::wstring TrimSlash(std::wstring s)
{
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/'))
        s.pop_back();
    return s;
}

bool DirectoryExists(const std::wstring& path, bool* isFile)
{
    const std::wstring api = util::ToFileApiPath(path);   // the destination: redirection stays on (see FileApi)
    const DWORD a = ::GetFileAttributesW(api.c_str());
    *isFile = a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

// Creates 'full' and its missing parents (no shell dialog, long paths through the "\\?\" form). 0 = it exists now;
// otherwise the error of the FIRST component that could not be created and does not exist (review_T21 O6: ACCESS_DENIED
// on a parent is reported as such, not as the "path not found" of the components below it).
DWORD CreateFolderTree(const std::wstring& full)
{
    const std::wstring p = util::StripLongPrefix(full);
    size_t start = 0;
    if (p.size() >= 3 && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/')) {
        start = 3;
    } else if (p.size() > 2 && p[0] == L'\\' && p[1] == L'\\') {   // \\server\share\ ...
        size_t k = p.find_first_of(L"\\/", 2);
        k = (k == std::wstring::npos) ? std::wstring::npos : p.find_first_of(L"\\/", k + 1);
        if (k == std::wstring::npos)
            return ERROR_BAD_PATHNAME;
        start = k + 1;
    } else {
        return ERROR_BAD_PATHNAME;
    }
    DWORD first = 0;
    for (size_t i = start; i <= p.size(); ++i) {
        if (i < p.size() && p[i] != L'\\' && p[i] != L'/')
            continue;
        if (i == start)
            continue;
        const std::wstring part = p.substr(0, i);
        const std::wstring api = util::ToFileApiPath(part);
        if (::CreateDirectoryW(api.c_str(), nullptr))
            continue;
        const DWORD e = ::GetLastError();
        // an existing parent may answer ACCESS_DENIED instead of ALREADY_EXISTS (protected roots, some shares)
        bool isFile = false;
        if (!first && !DirectoryExists(part, &isFile))
            first = (e == ERROR_ALREADY_EXISTS) ? ERROR_DIRECTORY : e;   // ALREADY_EXISTS + no folder: a file of that name
    }
    bool isFile = false;
    return DirectoryExists(p, &isFile) ? 0 : (first ? first : ERROR_PATH_NOT_FOUND);
}

// Picked; Cancelled by the user; Failed = the picker is not available (IFileDialog: the caller falls back to
// SHBrowseForFolder); Unusable = an item was chosen but gave no file system path (or no memory for it) - no fallback.
enum class Pick { Picked, Cancelled, Failed, Unusable };

// Vista+ folder picker.
Pick PickFolderModern(HWND owner, std::wstring& folder)
{
#ifdef _DEBUG
    wchar_t mode[16] = L"";
    if (::GetEnvironmentVariableW(L"DW32_TEST_FOLDER_PICKER", mode, 16) && ::lstrcmpiW(mode, L"legacy") == 0)
        return Pick::Failed;   // test hook: force the SHBrowseForFolder fallback
#endif
    IFileDialog* fd = nullptr;
    if (FAILED(::CoCreateInstance(__uuidof(FileOpenDialog), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IFileDialog),
                                  reinterpret_cast<void**>(&fd))) || !fd)
        return Pick::Failed;
    Pick r = Pick::Failed;
    DWORD o = 0;
    if (SUCCEEDED(fd->GetOptions(&o)) &&
        SUCCEEDED(fd->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR))) {
        fd->SetTitle(L"Select the destination folder");
        bool isFile = false;
        if (!folder.empty() && DirectoryExists(folder, &isFile)) {
            IShellItem* si = nullptr;
            if (SUCCEEDED(::SHCreateItemFromParsingName(folder.c_str(), nullptr, __uuidof(IShellItem),
                                                        reinterpret_cast<void**>(&si))) && si) {
                fd->SetFolder(si);
                si->Release();
            }
        }
        const HRESULT hr = fd->Show(owner);
        if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
            r = Pick::Cancelled;
        } else if (SUCCEEDED(hr)) {
            r = Pick::Unusable;   // the dialog was shown and closed with OK: no second picker from here on
            IShellItem* res = nullptr;
            if (SUCCEEDED(fd->GetResult(&res)) && res) {
                PWSTR p = nullptr;
                if (SUCCEEDED(res->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                    try {
                        folder = p;
                        r = Pick::Picked;
                    } catch (...) {
                    }
                    ::CoTaskMemFree(p);
                }
                res->Release();
            }
        }
    }
    fd->Release();
    return r;
}

int CALLBACK BrowseCallback(HWND hWnd, UINT msg, LPARAM, LPARAM data)
{
    if (msg == BFFM_INITIALIZED && data != 0)
        ::SendMessageW(hWnd, BFFM_SETSELECTIONW, TRUE, data);
    return 0;
}

// Fallback (any system): SHBrowseForFolder. The path is read with SHGetNameFromIDList (Vista+, shell32; no 1024
// limit, unlike SHGetPathFromIDListW). Never Failed.
Pick PickFolderLegacy(HWND owner, std::wstring& folder)
{
    wchar_t display[1024] = L"";
    BROWSEINFOW bi = {};
    bi.hwndOwner = owner;
    bi.pszDisplayName = display;
    bi.lpszTitle = L"Select the destination folder";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;
    bi.lpfn = BrowseCallback;
    bi.lParam = folder.empty() ? 0 : reinterpret_cast<LPARAM>(folder.c_str());
    PIDLIST_ABSOLUTE pidl = ::SHBrowseForFolderW(&bi);
    if (!pidl)
        return Pick::Cancelled;
    Pick r = Pick::Unusable;
    PWSTR p = nullptr;
    if (SUCCEEDED(::SHGetNameFromIDList(pidl, SIGDN_FILESYSPATH, &p)) && p) {
        try {
            if (p[0]) {
                folder = p;
                r = Pick::Picked;
            }
        } catch (...) {
        }
        ::CoTaskMemFree(p);
    }
    ::CoTaskMemFree(pidl);
    return r;
}

// CoInitializeEx(STA) for the pickers, balanced on every path (S_FALSE included; RPC_E_CHANGED_MODE is not balanced).
struct ComScope {
    const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ComScope() = default;
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
    ~ComScope()
    {
        if (SUCCEEDED(hr))
            ::CoUninitialize();
    }
};

// IFileDialog (FOS_PICKFOLDERS), falling back to SHBrowseForFolder when it cannot be created or shown.
Pick PickFolder(HWND owner, std::wstring& folder)
{
    ComScope com;
    const Pick r = PickFolderModern(owner, folder);
    return r == Pick::Failed ? PickFolderLegacy(owner, folder) : r;
}

const wchar_t* PolicyName(Conflict c)
{
    switch (c) {
    case Conflict::Overwrite: return L"Overwrite";
    case Conflict::Rename: return L"Rename";
    default: return L"Skip";
    }
}

#ifdef _DEBUG
DWORD EnvMs(const wchar_t* name)
{
    wchar_t buf[16] = L"";
    const DWORD n = ::GetEnvironmentVariableW(name, buf, 16);
    if (n == 0 || n >= 16)
        return 0;
    const long v = std::wcstol(buf, nullptr, 10);
    return v > 0 && v <= 60000 ? static_cast<DWORD>(v) : 0;
}
#endif

// ------------------------------------------------------------------------------------------ the dialog

class CCopyDepsDlg : public ATL::CDialogImpl<CCopyDepsDlg>
{
public:
    enum { IDD = IDD_COPYDEPS };

    CCopyDepsDlg(const SourceList& list, const bool* closePending) : m_list(list), m_closePending(closePending) {}
    ~CCopyDepsDlg() { Finish(nullptr); }
    CCopyDepsDlg(const CCopyDepsDlg&) = delete;
    CCopyDepsDlg& operator=(const CCopyDepsDlg&) = delete;

    // After DoModal: the worker is joined (or, when it does not end within the grace time after a cancel, handed to the
    // caller as out->straggler; out == nullptr: the handle is closed and the thread let go). Fills the outcome.
    void Finish(Outcome* out)
    {
        if (out)
            *out = m_out;
        if (!m_thread)
            return;
        if (m_job) {
            ::InterlockedExchange(&m_job->cancel, TRUE);
            if (m_job->cancelEvent)
                ::SetEvent(m_job->cancelEvent);
        }
        const DWORD grace = (m_closePending && *m_closePending) ? kGraceClosingMs : kGraceMs;
        if (::WaitForSingleObject(m_thread, m_abandoned ? 0 : grace) == WAIT_OBJECT_0) {
            ::CloseHandle(m_thread);
        } else if (out) {
            out->straggler = m_thread;
        } else {
            ::CloseHandle(m_thread);   // let it go: it holds its own reference to the job
        }
        m_thread = nullptr;
    }

    BEGIN_MSG_MAP(CCopyDepsDlg)
        MESSAGE_HANDLER(WM_INITDIALOG, OnInitDialog)
        MESSAGE_HANDLER(WM_DESTROY, OnDestroy)
        MESSAGE_HANDLER(WM_TIMER, OnTimer)
        MESSAGE_HANDLER(WM_CD_DONE, OnDone)
        COMMAND_ID_HANDLER(IDOK, OnStart)
        COMMAND_ID_HANDLER(IDCANCEL, OnCancel)
        COMMAND_ID_HANDLER(IDC_CD_BROWSE, OnBrowse)
        COMMAND_ID_HANDLER(IDC_CD_COPYREPORT, OnCopyReport)
        COMMAND_RANGE_CODE_HANDLER(IDC_CD_SYSTEM, IDC_CD_DELAY, BN_CLICKED, OnOption)
        COMMAND_RANGE_CODE_HANDLER(IDC_CD_VCRUNTIME, IDC_CD_VCRUNTIME, BN_CLICKED, OnOption)
        COMMAND_RANGE_CODE_HANDLER(IDC_CD_SKIP, IDC_CD_RENAME, BN_CLICKED, OnOption)
    END_MSG_MAP()

private:
    enum class Phase { Options, Running, Done };

    LRESULT OnInitDialog(UINT, WPARAM, LPARAM, BOOL&)
    {
        this->CenterWindow(this->GetParent());
        this->SetDlgItemText(IDC_CD_SOURCE, m_list.rootPath.c_str());
        this->SendDlgItemMessage(IDC_CD_FOLDER, EM_LIMITTEXT, 32767, 0);
        try {
            const std::wstring last = Settings::GetString(kIniSection, kIniLastFolder, L"");
            this->SetDlgItemText(IDC_CD_FOLDER, last.c_str());
        } catch (...) {
        }
        const Options def;
        this->CheckDlgButton(IDC_CD_VCRUNTIME, def.vcRuntime ? BST_CHECKED : BST_UNCHECKED);
        this->CheckDlgButton(IDC_CD_SYSTEM, def.system ? BST_CHECKED : BST_UNCHECKED);
        this->CheckDlgButton(IDC_CD_ROOT, def.root ? BST_CHECKED : BST_UNCHECKED);
        this->CheckDlgButton(IDC_CD_DELAY, def.delay ? BST_CHECKED : BST_UNCHECKED);
        this->CheckRadioButton(IDC_CD_SKIP, IDC_CD_RENAME, IDC_CD_SKIP + static_cast<int>(def.conflict));
        this->GetDlgItem(IDC_CD_COPYREPORT).EnableWindow(FALSE);
        this->SetDlgItemText(IDC_CD_REPORT, L"The summary of the copy appears here.");
        UpdatePreview();
        return TRUE;
    }

    LRESULT OnDestroy(UINT, WPARAM, LPARAM, BOOL& bHandled)
    {
        // a worker that ends after the window is gone must not post to an HWND value that may have been reused
        if (m_job)
            ::InterlockedExchangePointer(reinterpret_cast<PVOID*>(&m_job->notify), nullptr);
        bHandled = FALSE;
        return 0;
    }

    Options ReadOptions()
    {
        Options o;
        o.vcRuntime = this->IsDlgButtonChecked(IDC_CD_VCRUNTIME) == BST_CHECKED;
        o.system = this->IsDlgButtonChecked(IDC_CD_SYSTEM) == BST_CHECKED;
        o.root = this->IsDlgButtonChecked(IDC_CD_ROOT) == BST_CHECKED;
        o.delay = this->IsDlgButtonChecked(IDC_CD_DELAY) == BST_CHECKED;
        o.conflict = this->IsDlgButtonChecked(IDC_CD_OVERWRITE) == BST_CHECKED ? Conflict::Overwrite
                   : this->IsDlgButtonChecked(IDC_CD_RENAME) == BST_CHECKED  ? Conflict::Rename
                                                                              : Conflict::Skip;
        return o;
    }

    // T32a: the graph's own ucrtbase.dll is chosen because no SDK app-local UCRT folder was found
    bool UcrtFallbackChosen(const Selection& s) const
    {
        if (!m_list.ucrtRedistMissing)
            return false;
        for (size_t i : s.chosen)
            if (m_list.files[i].vcRuntime && m_list.files[i].system &&
                ::lstrcmpiW(util::BaseName(m_list.files[i].path).c_str(), L"ucrtbase.dll") == 0)
                return true;
        return false;
    }

    // T34d: the added forwarder-target ucrtbase.dll (SourceFile::fwdTarget) that is chosen, or that the chosen Windows SDK
    // files replace; files.size() = none
    size_t FwdTargetUsed(const Selection& s) const
    {
        bool sdk = false;
        for (size_t i : s.chosen) {
            if (m_list.files[i].fwdTarget)
                return i;
            sdk = sdk || m_list.files[i].redist;
        }
        if (sdk && m_list.ucrtIndex < m_list.files.size() && m_list.files[m_list.ucrtIndex].fwdTarget)
            return m_list.ucrtIndex;
        return m_list.files.size();
    }

    // T34f (review_T34 G1): ucrtbase.dll was not found, and an api-ms-win-crt-* forwarder file is among 'files'
    bool FwdTargetMissingFor(const std::vector<size_t>& files) const
    {
        if (!m_list.ucrtFwdTargetMissing)
            return false;
        for (size_t i : files) {
            const SourceFile& f = m_list.files[i];
            if (!f.root && f.vcRuntime && !f.redist && !f.ucrtdFwd && LowerName(f.path).compare(0, 15, L"api-ms-win-crt-") == 0)
                return true;
        }
        return false;
    }

    // T33b: the Debug UCRT entry is chosen
    bool UcrtdChosen(const Selection& s) const
    {
        return std::find(s.chosen.begin(), s.chosen.end(), m_list.ucrtdIndex) != s.chosen.end();
    }

    // T33b: a Windows system DLL (not a runtime file) is chosen / among 'files'
    bool SystemChosen(const std::vector<size_t>& files) const
    {
        for (size_t i : files)
            if (m_list.files[i].system && !m_list.files[i].vcRuntime && !m_list.files[i].root)
                return true;
        return false;
    }

    // T33b: the runtime files among 'files' that will not run on Windows 7 (CopyDepsDlg.h "Windows 7 check"); an API set
    // name counts only when no chosen file has that name. sets = those names.
    // T33g (review_T33 S3): staticHit = a remaining hit (a Windows 8+ function or a name in 'sets') is a load-time
    // (static) import; false = every remaining hit is delay-loaded.
    struct Win7Hit {
        size_t index = 0;
        std::vector<std::wstring> sets;
        bool staticFunc = false;
        bool staticSet = false;
    };
    std::vector<Win7Hit> Win7Hits(const Selection& s, const std::vector<size_t>& files) const
    {
        std::unordered_set<std::wstring> names;
        for (size_t i : s.chosen)
            names.insert(LowerName(m_list.files[i].path));
        std::vector<Win7Hit> out;
        for (size_t i : files) {
            const SourceFile& f = m_list.files[i];
            if (!f.vcRuntime)
                continue;
            Win7Hit h;
            h.index = i;
            h.staticFunc = !f.win8Funcs.empty() && f.win8FuncStatic;
            for (size_t k = 0; k < f.newerApiSets.size(); ++k) {
                if (names.count(f.newerApiSets[k]))
                    continue;   // suppressed: a chosen file has that name (e.g. the SDK forwarder)
                h.sets.push_back(f.newerApiSets[k]);
                h.staticSet = h.staticSet || (k < f.newerApiSetStatic.size() && f.newerApiSetStatic[k]);
            }
            if (!f.win8Funcs.empty() || !h.sets.empty())
                out.push_back(std::move(h));
        }
        return out;
    }

    // The VC++ runtime choice groups for the selection 's' (none with the VCRuntime option off). Start only (S3: the
    // search reads every candidate file; the preview only tells that a choice may come). Cached for the selection, so a
    // Start after a cancelled choice does not search again. May throw std::bad_alloc.
    const std::vector<VcChoice>& VcChoicesFor(const Selection& s, const Options& o)
    {
        static const std::vector<VcChoice> kNone;
        if (!o.vcRuntime)
            return kNone;
        if (!m_vcValid || m_vcKey != s.chosen) {
            m_vcValid = false;
            const HCURSOR old = ::SetCursor(::LoadCursorW(nullptr, IDC_WAIT));
            try {
                m_vcChoices = BuildVcChoices(m_list, s.chosen);
            } catch (...) {
                ::SetCursor(old);
                throw;
            }
            ::SetCursor(old);
            m_vcKey = s.chosen;
            m_vcValid = true;
        }
        return m_vcChoices;
    }

    // "N file(s) will be copied." + what is left out + the same-name hint.
    void UpdatePreview()
    {
        bool any = false;
        try {
            const Options opt = ReadOptions();
            const Selection s = Select(m_list, opt);
            any = !s.chosen.empty();
            std::wstring t = !any ? std::wstring(L"Nothing to copy with these options.")
                           : s.vcChosen ? util::Format(L"%zu file(s) will be copied (%zu VC/MFC runtime).", s.chosen.size(),
                                                       s.vcChosen)
                                        : util::Format(L"%zu file(s) will be copied.", s.chosen.size());
            std::wstring out;
            if (m_list.missing)
                out += util::Format(L"%zu not found", m_list.missing);
            if (s.systemExcluded)
                out += (out.empty() ? L"" : L", ") + util::Format(L"%zu Windows system librar%s", s.systemExcluded,
                                                                 s.systemExcluded == 1 ? L"y" : L"ies");
            if (s.vcExcluded)
                out += (out.empty() ? L"" : L", ") + util::Format(L"%zu VC/MFC runtime librar%s", s.vcExcluded,
                                                                 s.vcExcluded == 1 ? L"y" : L"ies");
            if (s.vcWrongBitness)
                out += (out.empty() ? L"" : L", ") + util::Format(L"%zu VC runtime, wrong bitness", s.vcWrongBitness);
            if (s.delayExcluded)
                out += (out.empty() ? L"" : L", ") + util::Format(L"%zu delay-load only", s.delayExcluded);
            if (!out.empty())
                t += L" Not copied: " + out + L".";
            // T33g (review_T33 S4): the preview is a read-only multi-line EDIT (wraps, scrolls): lines end with "\r\n"
            if (s.sameName)
                t += util::Format(L"\r\n%zu of them share a file name with another one (the choice above applies).",
                                  s.sameName);
            if (FwdTargetUsed(s) < m_list.files.size())
                t += std::wstring(L"\r\n") + kFwdTargetShort;
            if (FwdTargetMissingFor(s.chosen))
                t += std::wstring(L"\r\n") + kFwdMissingShort;
            if (UcrtFallbackChosen(s))
                t += std::wstring(L"\r\n") + (m_list.ucrtRedistUnreadable ? kUcrtUnreadableShort : kUcrtMissingShort);
            if (m_list.ucrtdFwdMissing && UcrtdChosen(s))
                t += std::wstring(L"\r\n") + kUcrtdMissingShort;
            // the VC++ runtime choice: searched and asked when the copy starts (S3: no file access here; the count above
            // and the Windows 7 line below are for the current files)
            if (opt.vcRuntime && HasVcChoiceGroup(m_list, s.chosen))
                t += L"\r\nVC++ 14.x runtime: when this computer has several versions of it, you choose one when the "
                     L"copy starts (the chosen set replaces these runtime files and may add files it needs).";
            const std::vector<Win7Hit> hits = Win7Hits(s, s.chosen);
            if (!hits.empty()) {
                std::wstring names;
                for (size_t k = 0; k < hits.size() && k < 3; ++k)
                    names += (k ? L", " : L"") + util::BaseName(m_list.files[hits[k].index].path);
                if (hits.size() > 3)
                    names += L", ...";
                t += L"\r\nNot for Windows 7 as is: " + names + L" (see the summary).";
            }
            if (SystemChosen(s.chosen))
                t += std::wstring(L"\r\n") + kSystemShort;
            if (m_list.incomplete)
                t += L"\r\nThe analysis was cancelled: the list may be incomplete.";
            this->SetDlgItemText(IDC_CD_PREVIEW, t.c_str());
        } catch (...) {
            this->SetDlgItemText(IDC_CD_PREVIEW, L"Not enough memory.");
        }
        this->GetDlgItem(IDOK).EnableWindow(any ? TRUE : FALSE);
    }

    LRESULT OnOption(WORD, WORD, HWND, BOOL&)
    {
        if (m_phase == Phase::Options)
            UpdatePreview();
        return 0;
    }

    void SetStatus(const wchar_t* text) { this->SetDlgItemText(IDC_CD_STATUS, text); }

    std::wstring FolderText()
    {
        const int len = this->GetDlgItem(IDC_CD_FOLDER).GetWindowTextLength();
        std::wstring s(static_cast<size_t>(len > 0 ? len : 0) + 1, L'\0');
        const int n = this->GetDlgItemText(IDC_CD_FOLDER, &s[0], len + 1);
        s.resize(static_cast<size_t>(n > 0 ? n : 0));
        return Unquote(s);
    }

    LRESULT OnBrowse(WORD, WORD, HWND, BOOL&)
    {
        if (m_phase != Phase::Options)
            return 0;
        try {
            std::wstring folder = FolderText();
            const Pick r = PickFolder(m_hWnd, folder);
            if (m_closePending && *m_closePending)
                return 0;
            if (r == Pick::Picked)
                this->SetDlgItemText(IDC_CD_FOLDER, folder.c_str());
            else if (r == Pick::Unusable)
                SetStatus(L"The chosen item is not a folder of the file system. Choose another one or type the path.");
        } catch (...) {
            SetStatus(L"Not enough memory.");
        }
        return 0;
    }

    LRESULT OnStart(WORD, WORD, HWND, BOOL&)
    {
        if (m_phase != Phase::Options)
            return 0;
        try {
            Start();
        } catch (...) {
            SetStatus(L"Not enough memory.");
        }
        return 0;
    }

    void Start()
    {
        const std::wstring text = FolderText();
        if (text.empty()) {
            SetStatus(L"Enter or choose a destination folder.");
            this->GetDlgItem(IDC_CD_FOLDER).SetFocus();
            return;
        }
        if (!util::IsAbsolute(text)) {
            SetStatus(L"Enter the full path of the destination folder (for example D:\\Deps).");
            this->GetDlgItem(IDC_CD_FOLDER).SetFocus();
            return;
        }
        std::wstring folder = util::FullPath(text);
        if (folder.empty()) {
            SetStatus(L"The destination folder is not a valid path.");
            return;
        }
        folder = TrimSlash(util::StripLongPrefix(folder));
        bool isFile = false;
        const bool exists = DirectoryExists(folder, &isFile);
        if (!exists && isFile) {
            SetStatus((L"Not a folder: " + folder).c_str());
            return;
        }
        const Options opt = ReadOptions();
        Selection sel = Select(m_list, opt);
        if (sel.chosen.empty()) {
            UpdatePreview();
            return;
        }
        // The VC++ runtime choice (VcRuntimeSets.h): asked before anything is created or copied; Cancel starts nothing
        // and keeps this dialog in its options state. Release first, then Debug.
        const std::vector<VcChoice> choices = VcChoicesFor(sel, opt);
        std::vector<std::pair<size_t, size_t>> picks;   // (index into 'choices', the chosen set)
        for (size_t k = 0; k < choices.size(); ++k) {
            if (!choices[k].NeedsDialog())
                continue;
            size_t idx = 0;
            const bool ok = ShowVcChoice(m_hWnd, m_list, choices[k], &idx);
            if (m_closePending && *m_closePending)
                return;
            if (!ok) {
                SetStatus(L"Cancelled: nothing was copied.");
                return;
            }
            picks.emplace_back(k, idx);
        }
        if (!exists) {
            // MB_OKCANCEL (not YES/NO): the frame's close logic can cancel it with WM_CLOSE
            const int a = ::MessageBoxW(m_hWnd, (L"The folder does not exist:\n" + folder + L"\n\nCreate it?").c_str(),
                                        kCaption, MB_OKCANCEL | MB_ICONQUESTION);
            if (a != IDOK || (m_closePending && *m_closePending))
                return;
            const DWORD err = CreateFolderTree(folder);
            if (err) {
                SetStatus((L"Cannot create the folder: " + loadtest::ErrorText(err)).c_str());
                return;
            }
        }
        if (m_closePending && *m_closePending)
            return;
        Settings::SetString(kIniSection, kIniLastFolder, folder.c_str());   // remembered for the next time
        this->SetDlgItemText(IDC_CD_FOLDER, folder.c_str());

        // the chosen VC++ runtime sets replace the graph's files of the family (in a copy of the list)
        SourceList eff;
        std::vector<VcUsed> vcUsed;
        if (!picks.empty()) {
            eff = m_list;
            for (const auto& p : picks) {
                ApplyVcSet(eff, choices[p.first], p.second);
                VcUsed u;
                u.debug = choices[p.first].debug;
                u.line = VcSetSummary(choices[p.first], p.second);
                vcUsed.push_back(std::move(u));
            }
            sel = Select(eff, opt);
        }
        const SourceList& list = picks.empty() ? m_list : eff;
        auto job = std::make_shared<Job>();
        job->folder = folder;
        job->conflict = opt.conflict;
        static volatile LONG s_runs = 0;   // UI thread only; Interlocked anyway (cheap)
        job->runId = ::InterlockedIncrement(&s_runs);
        job->allAccess.reserve(list.files.size() + (picks.empty() ? 0 : m_list.files.size()));
        job->sourceKeys.reserve(job->allAccess.capacity() * 2);
        auto addSource = [&](const SourceFile& f) {
            job->allAccess.push_back(FileApi(f.path));
            job->sourceKeys.insert(util::NormalizeKey(f.path));
            job->sourceKeys.insert(util::NormalizeKey(util::StripLongPrefix(job->allAccess.back())));   // Sysnative form
        };
        for (const SourceFile& f : list.files)
            addSource(f);
        if (!picks.empty())   // the replaced graph files stay protected (never overwritten), after the list's own entries
            for (const SourceFile& f : m_list.files)
                addSource(f);
        job->sources.reserve(sel.chosen.size());
        job->access.reserve(sel.chosen.size());
        for (size_t i : sel.chosen) {
            job->sources.push_back(list.files[i].path);
            job->access.push_back(job->allAccess[i]);
        }
        job->results.resize(job->sources.size());
        job->cancelEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!job->cancelEvent) {
            SetStatus(L"Cannot start the copy (CreateEvent failed).");
            return;
        }
#ifdef _DEBUG
        job->testFileDelayMs = EnvMs(L"DW32_TEST_COPY_DELAY_MS");
        job->testChunkDelayMs = EnvMs(L"DW32_TEST_COPY_CHUNK_DELAY_MS");
        job->testStallMs = EnvMs(L"DW32_TEST_COPY_STALL_MS");
#endif
        job->notify = m_hWnd;
        auto* hold = new std::shared_ptr<Job>(job);
        m_job = job;
        m_opt = opt;
        m_sel = sel;
        m_thread = ::CreateThread(nullptr, 0, &CopyWorker, hold, 0, nullptr);
        if (!m_thread) {
            const DWORD e = ::GetLastError();
            delete hold;
            m_job.reset();
            SetStatus((L"Cannot start the copy: " + loadtest::ErrorText(e)).c_str());
            return;
        }
        m_phase = Phase::Running;
        m_out.ran = true;
        m_vcUsed = std::move(vcUsed);
        if (!picks.empty()) {
            m_list = std::move(eff);   // m_sel's indices are into it ('list' is not used below)
            m_vcValid = false;
        }
        static const int kOptionCtrls[] = { IDC_CD_FOLDER, IDC_CD_BROWSE, IDC_CD_VCRUNTIME, IDC_CD_SYSTEM, IDC_CD_ROOT,
                                            IDC_CD_DELAY, IDC_CD_SKIP, IDC_CD_OVERWRITE, IDC_CD_RENAME, IDOK };
        for (int id : kOptionCtrls)
            this->GetDlgItem(id).EnableWindow(FALSE);
        this->SendDlgItemMessage(IDC_CD_PROGRESS, PBM_SETRANGE32, 0, static_cast<LPARAM>(job->sources.size() * 100));
        this->SendDlgItemMessage(IDC_CD_PROGRESS, PBM_SETPOS, 0, 0);
        this->SetDlgItemText(IDC_CD_REPORT, L"");
        this->SetTimer(kTimerId, 100);
        this->GetDlgItem(IDCANCEL).SetFocus();
        UpdateProgress();
    }

    void UpdateProgress()
    {
        if (!m_job)
            return;
        const size_t n = m_job->sources.size();
        const LONG cur = m_job->current;
        size_t i = cur < 0 ? 0 : static_cast<size_t>(cur);
        if (i > n)
            i = n;
        const LONG64 total = m_job->fileTotal, done = m_job->fileDone;
        const size_t pct = (total > 0 && done >= 0 && done <= total) ? static_cast<size_t>(done * 100 / total) : 0;
        this->SendDlgItemMessage(IDC_CD_PROGRESS, PBM_SETPOS, static_cast<WPARAM>(i * 100 + (i < n ? pct : 0)), 0);
        try {
            if (m_cancelling)
                SetStatus(L"Cancelling...");
            else if (i < n)
                SetStatus(util::Format(L"Copying %zu of %zu: %s", i + 1, n, util::BaseName(m_job->sources[i]).c_str())
                              .c_str());
        } catch (...) {
        }
    }

    LRESULT OnTimer(UINT, WPARAM wParam, LPARAM, BOOL& bHandled)
    {
        if (wParam != kTimerId) {
            bHandled = FALSE;
            return 0;
        }
        if (m_phase != Phase::Running)
            return 0;
        if (m_thread && ::WaitForSingleObject(m_thread, 0) == WAIT_OBJECT_0) {   // WM_CD_DONE lost (queue full)
            BOOL h = TRUE;
            OnDone(WM_CD_DONE, 0, 0, h);
            return 0;
        }
        if (m_cancelling) {
            const DWORD grace = (m_closePending && *m_closePending) ? kGraceClosingMs : kGraceMs;
            if (::GetTickCount() - m_cancelTick >= grace) {
                Abandon();
                return 0;
            }
        }
        UpdateProgress();
        return 0;
    }

    // The worker did not stop within the grace time (a copy blocked in the file system, e.g. a stalled network share): the
    // dialog may close now; the thread is handed to the caller (Finish) and ends on its own. review_T21 O3: the results
    // of the files BEFORE the one being copied are final (the worker wrote them before it advanced 'current', an
    // Interlocked barrier, and never writes their 'res' / 'error' / 'target' again), so they are counted and listed; the
    // 'replaced' flags and 'failure' may still change and are not read.
    void Abandon()
    {
        static const wchar_t kNote[] =
            L"The copy was cancelled, but the file being copied did not stop in time. The copy ends in the background; "
            L"if the program is closed before that, that file may be left incomplete in the destination folder.";
        m_abandoned = true;
        m_phase = Phase::Done;
        m_out.cancelled = true;
        this->KillTimer(kTimerId);
        SetStatus(L"The copy did not stop in time (a file operation is blocked); it ends in the background.");
        const LONG cur = ::InterlockedCompareExchange(&m_job->current, 0, 0);   // read with a full barrier
        const size_t n = m_job->results.size();
        const size_t upto = cur < 0 ? 0 : (static_cast<size_t>(cur) < n ? static_cast<size_t>(cur) : n);
        bool built = false;
        try {
            std::wstring status;
            std::wstring report = BuildReport(&status, upto, true);
            m_report = kNote + (L"\r\n\r\n" + report);
            m_statusText = L"The copy did not stop in time.";
            built = true;
        } catch (...) {
            m_report.clear();
        }
        this->SetDlgItemText(IDC_CD_REPORT, built ? m_report.c_str() : kNote);
        if (built)
            this->GetDlgItem(IDC_CD_COPYREPORT).EnableWindow(TRUE);
        EnableClose();
    }

    void EnableClose()
    {
        // CLOSE CONTRACT 3 (FrameHost.h): a new caption = a new state; the frame then sends one more WM_CLOSE.
        this->SetDlgItemText(IDCANCEL, L"Close");
        this->GetDlgItem(IDCANCEL).EnableWindow(TRUE);
        this->GetDlgItem(IDCANCEL).SetFocus();
    }

    LRESULT OnDone(UINT, WPARAM, LPARAM, BOOL&)
    {
        if (m_phase != Phase::Running || !m_job)
            return 0;   // the timer fallback and the posted message may both arrive; or already abandoned
        if (m_thread) {
            ::WaitForSingleObject(m_thread, INFINITE);   // past CopyAll: returns at once
            ::CloseHandle(m_thread);
            m_thread = nullptr;
        }
        m_phase = Phase::Done;
        this->KillTimer(kTimerId);
        // review_T21 S1: nothing below may throw - every allocation is inside the try, the catch only clears and the
        // fallback texts are literals, so EnableClose (CLOSE CONTRACT 3) is reached on every path.
        bool built = false;
        try {
            std::wstring status;
            m_report = BuildReport(&status, m_job->results.size(), false);
            m_statusText = std::move(status);
            built = true;
        } catch (...) {
            m_report.clear();
            m_statusText.clear();
        }
        this->SetDlgItemText(IDC_CD_REPORT, built ? m_report.c_str()
                                                  : L"The summary could not be built (not enough memory).");
        SetStatus(built ? m_statusText.c_str() : (m_cancelling ? L"Cancelled." : L"Done."));
        if (!m_out.cancelled)
            this->SendDlgItemMessage(IDC_CD_PROGRESS, PBM_SETPOS, static_cast<WPARAM>(m_job->sources.size() * 100), 0);
        this->GetDlgItem(IDC_CD_COPYREPORT).EnableWindow(built ? TRUE : FALSE);
        EnableClose();
        return 0;
    }

    // review_T36 M1: the "VC++ runtime" line(s) of the summary, each followed by a Warning block for the files of the
    // chosen set that were NOT written under their own name (Skip: the folder has a file of that name; the folder holds
    // the analysed program's own file - never overwritten, see Job::sourceKeys; Rename: "name (2).dll", which the
    // loader never uses; failed; cancelled; overwritten later by another file of that name). A file the folder already
    // has in the same version and size as the set's file counts as applied. Not 'abandoned': the folder's file of that
    // name is read for its version and its Windows 7 state. Every name counts once.
    // review_T36 N1: when a group has files of the set in the folder (written now, or there already) AND not-applied
    // names whose folder file has another version, the folder mixes two runtime versions: one more Warning says so.
    // N3: the own-file advice names the folder of each set file (a Redist set's files are in its Microsoft.VC14x.*
    // sub-folders, not in the set's <ver>\<arch> source).
    std::wstring VcRuntimeLines(size_t upto, bool abandoned)
    {
        const Job& j = *m_job;
        struct Bad {
            bool debug = false;
            Res res = Res::NotRun;
            std::wstring base;      // the file name
            std::wstring srcDir;    // the folder of the set's file
            std::wstring keptVer;   // the version of the folder's file of that name ("" = no such file / not read)
            std::wstring text;
        };
        struct Applied {
            bool debug = false;
            std::wstring version;   // the set file's version
        };
        std::vector<std::wstring> order;
        std::unordered_map<std::wstring, size_t> firstBad;   // lower name -> result index
        std::unordered_set<std::wstring> applied;
        std::vector<Applied> appliedFiles;   // in result order; written now, or the folder has them already (below)
        for (size_t i = 0; i < j.results.size(); ++i) {
            const SourceFile& f = m_list.files[m_sel.chosen[i]];
            if (!f.vcSetReplaced && !f.vcSetAdded)
                continue;
            const std::wstring name = LowerName(f.path);
            const FileResult& r = j.results[i];
            const Res res = i < upto ? r.res : Res::NotRun;
            if ((res == Res::Copied || res == Res::Overwritten) && (abandoned || !r.replaced)) {
                if (applied.insert(name).second)
                    appliedFiles.push_back(Applied{ IsDebugRuntimeName(f.path), f.version });
            } else if (firstBad.emplace(name, i).second) {
                order.push_back(name);
            }
        }
        std::vector<Bad> bad;
        for (const std::wstring& name : order) {
            if (applied.count(name))
                continue;
            const size_t i = firstBad[name];
            const FileResult& r = j.results[i];
            const SourceFile& f = m_list.files[m_sel.chosen[i]];
            const std::wstring base = util::BaseName(j.sources[i]);
            Bad b;
            b.debug = IsDebugRuntimeName(f.path);
            b.res = i < upto ? r.res : Res::NotRun;
            b.base = base;
            b.srcDir = util::DirName(j.sources[i]);
            // the file of that name in the folder now (what the program there loads)
            std::wstring kept;
            if (!abandoned) {
                const std::wstring there = util::Combine(j.folder, base);
                const std::wstring thereApi = util::ToFileApiPath(there);
                if (PathExists(thereApi)) {
                    const std::wstring ver = FileVersionText(there);
                    WIN32_FILE_ATTRIBUTE_DATA a = {}, sa = {};
                    if (!ver.empty() && ver == f.version &&
                        ::GetFileAttributesExW(thereApi.c_str(), GetFileExInfoStandard, &a) &&
                        ::GetFileAttributesExW(j.access[i].c_str(), GetFileExInfoStandard, &sa) &&
                        a.nFileSizeHigh == sa.nFileSizeHigh && a.nFileSizeLow == sa.nFileSizeLow) {
                        appliedFiles.push_back(Applied{ b.debug, f.version });
                        continue;   // the folder has the set's file under its name already (same version and size)
                    }
                    b.keptVer = ver.empty() ? std::wstring(L"an unknown version") : ver;   // e.g. held open (Failed)
                    const std::wstring blocker = FirstWin7Blocker(there);
                    kept = L"; the folder keeps its " + base + (ver.empty() ? std::wstring() : L" " + ver) +
                           (blocker.empty() ? std::wstring()
                                            : L", which imports " + blocker +
                                                  L" (newer than Windows 7): it will not run on Windows 7");
                } else {
                    kept = L"; the folder has no " + base;
                }
            }
            switch (b.res) {
            case Res::SkipExists:
                b.text = L"skipped - a file of that name was already in the folder (\"Skip\")";
                break;
            case Res::SkipSameName:
                b.text = L"skipped - an earlier file of this list with that name was copied (\"Skip\")";
                break;
            case Res::SkipIsSource:
                b.text = L"skipped - the folder holds that file of the analysed program itself, which is never "
                         L"overwritten (not even with \"Overwrite\")";
                break;
            case Res::Renamed:
                b.text = L"copied as " + util::BaseName(r.target) + L", a name the program never loads";
                break;
            case Res::Failed:
                b.text = L"the copy failed (see Failures)";
                break;
            case Res::Copied:
            case Res::Overwritten:
                b.text = L"overwritten later by another file of that name";
                break;
            case Res::Cancelled:
            case Res::NotRun:
                b.text = L"not copied (cancelled)";
                break;
            }
            b.text = L"    " + base + L": " + b.text + kept + L"\r\n";
            bad.push_back(std::move(b));
        }
        auto addUnique = [](std::vector<std::wstring>& v, const std::wstring& s) {
            if (!s.empty() && std::find(v.begin(), v.end(), s) == v.end())
                v.push_back(s);
        };
        std::wstring t;
        for (const VcUsed& u : m_vcUsed) {
            size_t n = 0;
            bool overwriteHelps = false, ownFile = false, mixOverwriteHelps = false;
            std::vector<std::wstring> setVers, keptVers;   // N1: the set's versions in the folder / the other versions
            for (const Applied& a : appliedFiles)
                if (a.debug == u.debug)
                    addUnique(setVers, a.version);
            for (const Bad& b : bad) {
                if (b.debug != u.debug)
                    continue;
                ++n;
                const bool ow = b.res == Res::SkipExists || b.res == Res::SkipSameName || b.res == Res::Renamed;
                overwriteHelps = overwriteHelps || ow;
                ownFile = ownFile || b.res == Res::SkipIsSource;
                if (!b.keptVer.empty() && std::find(setVers.begin(), setVers.end(), b.keptVer) == setVers.end()) {
                    addUnique(keptVers, b.keptVer);
                    mixOverwriteHelps = mixOverwriteHelps || ow;
                }
            }
            t += u.line;
            if (n)
                t += util::Format(L"; %zu file(s) not applied", n);
            t += L"\r\n";
            if (!n)
                continue;
            t += util::Format(L"Warning: %zu file(s) of the chosen VC++ %s runtime set were NOT written to the folder under "
                              L"their own name, so the program there does not use them:\r\n", n,
                              u.debug ? L"Debug" : L"Release");
            for (const Bad& b : bad)
                if (b.debug == u.debug)
                    t += b.text;
            if (!setVers.empty() && !keptVers.empty()) {
                std::wstring vers;
                for (const std::wstring& v : setVers)
                    vers += (vers.empty() ? L"" : L", ") + v;
                for (size_t k = 0; k < keptVers.size(); ++k)
                    vers += (k + 1 == keptVers.size() ? L" and " : L", ") + keptVers[k];
                const size_t count = setVers.size() + keptVers.size();
                t += L"Warning: the folder now mixes " + (count == 2 ? std::wstring(L"two") : util::Format(L"%zu", count)) +
                     L" VC++ " + (u.debug ? L"Debug" : L"Release") + L" runtime versions (" + vers +
                     L") - the program may fail to start (on any Windows). Copy to another folder" +
                     (mixOverwriteHelps ? L", or copy again with \"Overwrite\"" : L"") + L".\r\n";
            }
            if (overwriteHelps)
                t += L"Warning: copy again with \"Overwrite\" to replace the files that are in the folder.\r\n";
            if (ownFile) {
                t += L"Warning: the analysed program's own files are never replaced: copy to another folder, or replace "
                     L"them by hand with the chosen set's files:\r\n";
                for (const Bad& b : bad)
                    if (b.debug == u.debug && b.res == Res::SkipIsSource)
                        t += L"    " + b.base + L" from " + b.srcDir + L"\r\n";
            }
        }
        return t;
    }

    // The summary. Results with an index >= 'upto' are counted / listed as not copied (Abandon: not final yet);
    // 'abandoned': the worker still runs - its 'replaced' flags and 'failure' are not read.
    std::wstring BuildReport(std::wstring* status, size_t upto, bool abandoned)
    {
        const Job& j = *m_job;
        size_t copied = 0, overwritten = 0, renamed = 0, replaced = 0, exists = 0, sameName = 0, isSource = 0, failed = 0,
               cancelled = 0, vcCopied = 0;
        bool sxsCopied = false;
        std::vector<size_t> copiedIdx;   // T33b: indices into m_list.files of the copied files
        for (size_t i = 0; i < j.results.size(); ++i) {
            const FileResult& r = j.results[i];
            if (i >= upto) {
                ++cancelled;
                continue;
            }
            if (r.res == Res::Copied || r.res == Res::Overwritten || r.res == Res::Renamed) {
                copiedIdx.push_back(m_sel.chosen[i]);
                const SourceFile& f = m_list.files[m_sel.chosen[i]];   // results[i] <-> chosen[i] (Start)
                if (f.vcRuntime) {
                    ++vcCopied;
                    sxsCopied = sxsCopied || f.sxs;
                }
            }
            switch (r.res) {
            case Res::Copied: ++copied; break;
            case Res::Overwritten: ++copied; ++overwritten; break;
            case Res::Renamed: ++copied; ++renamed; break;
            case Res::SkipExists: ++exists; break;
            case Res::SkipSameName: ++sameName; break;
            case Res::SkipIsSource: ++isSource; break;
            case Res::Failed: ++failed; break;
            case Res::Cancelled:
            case Res::NotRun: ++cancelled; break;
            }
            if (!abandoned && r.replaced)
                ++replaced;
        }
        const size_t skipped = exists + sameName + isSource + m_list.missing + m_sel.systemExcluded + m_sel.delayExcluded +
                               m_sel.vcExcluded + m_sel.vcWrongBitness;
        m_out.copied = copied;
        m_out.skipped = skipped;
        m_out.failed = failed;
        m_out.cancelled = m_cancelling || cancelled > 0;

        std::wstring t;
        t += L"Destination: " + j.folder + L"\r\n";
        t += VcRuntimeLines(upto, abandoned);   // the VC++ runtime set(s) chosen in the runtime dialog
        t += util::Format(L"Copied: %zu\r\n", copied);
        t += util::Format(L"    overwritten: %zu\r\n    renamed: %zu\r\n", overwritten, renamed);
        t += util::Format(L"    VC/MFC runtime libraries: %zu\r\n", vcCopied);
        t += util::Format(L"Skipped: %zu\r\n", skipped);
        t += util::Format(L"    already in the folder: %zu\r\n", exists);
        t += util::Format(L"    same file name as an earlier file of this list: %zu\r\n", sameName);
        t += util::Format(L"    the folder holds the file itself: %zu\r\n", isSource);
        t += util::Format(L"    not found (missing modules): %zu\r\n", m_list.missing);
        t += util::Format(L"    Windows system libraries (not selected): %zu\r\n", m_sel.systemExcluded);
        t += util::Format(L"    VC/MFC runtime libraries (not selected): %zu\r\n", m_sel.vcExcluded);
        t += util::Format(L"    VC runtime, wrong bitness: %zu\r\n", m_sel.vcWrongBitness);
        t += util::Format(L"    delay-load only (not selected): %zu\r\n", m_sel.delayExcluded);
        t += util::Format(L"Failed: %zu\r\n", failed);
        t += util::Format(L"Not copied (cancelled): %zu\r\n", cancelled);
        if (m_sel.sameName)
            t += util::Format(L"Note: %zu file(s) of this list share a file name with another one; the choice \"%s\" was "
                              L"applied to the later ones.\r\n", m_sel.sameName, PolicyName(m_opt.conflict));
        if (replaced)
            t += util::Format(L"Note: %zu copied file(s) were replaced by a later file of the same name.\r\n", replaced);
        const size_t fwdTarget = FwdTargetUsed(m_sel);   // T34d (D1)
        if (fwdTarget < m_list.files.size()) {
            const SourceFile& f = m_list.files[fwdTarget];
            t += L"Note: ucrtbase.dll" + (f.version.empty() ? std::wstring() : L" " + f.version) +
                 L" was added: the api-ms-win-crt-*.dll files of this list are real forwarder DLLs here (no API set), "
                 L"their exports forward to it: " + f.path +
                 (f.sdkReplaced ? L" (the Windows SDK UCRT is copied instead)" : L"") + L"\r\n";
        }
        if (FwdTargetMissingFor(copiedIdx))   // T34f (review_T34 G1)
            t += kFwdMissingNote +
                 (m_list.ucrtFwdTargetRejected.empty()
                      ? std::wstring()
                      : L" (only a wrong-bitness candidate: " + m_list.ucrtFwdTargetRejected + L")") +
                 (m_list.ucrtFwdSdkDir.empty() ? std::wstring()
                                               : L"; Windows SDK UCRT on this computer: " + m_list.ucrtFwdSdkDir) +
                 L".\r\n";
        if (std::any_of(m_sel.chosen.begin(), m_sel.chosen.end(), [&](size_t i) { return m_list.files[i].redist; }))
            t += L"Note: UCRT = the app-local redistributable of the Windows SDK: " + m_list.ucrtRedistDir + L"\r\n";
        if (UcrtFallbackChosen(m_sel))
            t += std::wstring(L"Note: ") + (m_list.ucrtRedistUnreadable ? kUcrtUnreadableNote : kUcrtMissingNote) +
                 L".\r\n";
        // T33b: the Debug UCRT forwarders, the Windows 7 check, the system DLLs
        size_t fwdCopied = 0;
        for (size_t i : copiedIdx)
            fwdCopied += m_list.files[i].ucrtdFwd ? 1 : 0;
        if (fwdCopied)
            t += util::Format(L"Note: Debug UCRT (ucrtbased.dll): %zu api-ms-win-*.dll forwarder(s) it imports, from the "
                              L"Windows SDK: ", fwdCopied) + m_list.ucrtdFwdDir + L"\r\n";
        if (m_list.ucrtdFwdMissing && UcrtdChosen(m_sel))
            t += kUcrtdMissingNote;
        const std::vector<Win7Hit> hits = Win7Hits(m_sel, copiedIdx);
        bool vcAdvice = false, debugHit = false, releaseHit = false;
        auto joinNames = [](const std::vector<std::wstring>& v) {
            std::wstring list;
            for (size_t k = 0; k < v.size() && k < 4; ++k)
                list += (k ? L", " : L"") + v[k];
            if (v.size() > 4)
                list += util::Format(L" and %zu more", v.size() - 4);
            return list;
        };
        for (const Win7Hit& h : hits) {
            const SourceFile& f = m_list.files[h.index];
            const std::wstring name = util::BaseName(f.path);
            // T33g (review_T33 S2): an API set name above l1-1-0 may still be on a Windows 7 (KB2999226, a forwarder DLL)
            std::vector<std::wstring> kb, other;
            for (const std::wstring& a : h.sets)
                (IsApiSetFromKb2999226(a) ? kb : other).push_back(a);
            std::wstring what;
            if (!f.win8Funcs.empty())
                what = joinNames(f.win8Funcs);
            if (!other.empty())
                what += (what.empty() ? L"" : L"; ") + joinNames(other) +
                        L" (not copied), which Windows 7 does not have unless a matching forwarder DLL is present";
            if (!kb.empty())
                what += (what.empty() ? L"" : L"; ") + joinNames(kb) +
                        L" (not copied), which Windows 7 has only with the UCRT update (KB2999226) or a matching "
                        L"forwarder DLL";
            const wchar_t* verdict =
                h.staticFunc ? L"; this runtime file will not run on Windows 7.\r\n"
                : h.staticSet ? L"; without them this runtime file will not load on Windows 7.\r\n"
                              : L"; this runtime file may fail on Windows 7 (when these delay-loaded imports are used).\r\n";
            t += L"Warning: " + name + (f.version.empty() ? L"" : L" " + f.version) + L" imports " + what + verdict;
            const std::wstring lower = LowerName(f.path);
            if (lower != L"ucrtbase.dll" && lower != L"ucrtbased.dll") {
                vcAdvice = true;
                (IsDebugRuntimeName(f.path) ? debugHit : releaseHit) = true;
            }
        }
        if (vcAdvice) {
            // T33g (review_T33 G2 / S6): any Visual Studio with the v143 toolset (VS 2022, VS 2026 + v143 component)
            bool mfcCopied = false, mfcDebugCopied = false;
            for (size_t i : copiedIdx) {
                const SourceFile& f = m_list.files[i];
                if (f.vcRuntime && LowerName(f.path).compare(0, 3, L"mfc") == 0) {
                    mfcCopied = true;
                    mfcDebugCopied = mfcDebugCopied || IsDebugRuntimeName(f.path);
                }
            }
            t += L"Note: for Windows 7 targets build with the v143 toolset (MSVC 14.4x or older) and deploy its VC++ "
                 L"runtime (14.4x or older).\r\n";
            // the runtime dialog was shown: the sets of this computer were offered there - no manual replacement hints for
            // that group (review_T36 S1: Release and Debug apart)
            const bool releaseShown = VcShown(false), debugShown = VcShown(true);
            if ((releaseHit && releaseShown) || (debugHit && debugShown))
                t += L"Note: the VC++ runtime set was chosen in the runtime dialog; a Windows 7 compatible set (if this "
                     L"computer has one) is offered there as \"Recommended\".\r\n";
            if ((releaseHit && !releaseShown) || (debugHit && !debugShown)) {
                t += L"Note: replacing the copied runtime files by hand with the v143 (14.3x/14.4x) ones is safe only for a "
                     L"program built with v143 (14.4x or older); a program built with v145 (14.5x) must be rebuilt with "
                     L"v143.\r\n";
                // T33j (review_T33 N3): the label is the version folder actually found (14.30 - 14.49), not a fixed "14.4x"
                auto found = [](const std::wstring& ver, const wchar_t* what, const std::wstring& dir) {
                    return L"Note: v143 toolset (" + ver + L") " + what + L"runtime on this computer: " + dir + L"\r\n";
                };
                if (!releaseShown) {   // no dialog at all: exactly the lines of before
                    if (!m_list.vc143Dir.empty())
                        t += found(m_list.vc143Ver, L"", m_list.vc143Dir);
                    if (mfcCopied)
                        t += !m_list.vc143MfcDir.empty()
                                 ? found(m_list.vc143Ver, L"MFC ", m_list.vc143MfcDir)
                                 : std::wstring(L"Note: no v143 MFC runtime folder (Microsoft.VC143.MFC) was found on "
                                                L"this computer.\r\n");
                }
                if (!debugShown) {
                    if (debugHit && !m_list.vc143DebugDir.empty())
                        t += found(m_list.vc143DebugVer, L"Debug ", m_list.vc143DebugDir);
                    if (mfcDebugCopied && !m_list.vc143DebugMfcDir.empty())
                        t += found(m_list.vc143DebugVer, L"Debug MFC ", m_list.vc143DebugMfcDir);
                }
            }
        }
        if (SystemChosen(copiedIdx))
            t += kSystemNote;
        if (sxsCopied)
            t += kSxsNote;
        if (m_list.incomplete)
            t += L"Note: the analysis was cancelled - the list may be incomplete.\r\n";
        if (!abandoned && j.failure)
            t += std::wstring(L"Error: ") + j.failure + L"\r\n";
        if (failed) {
            t += L"\r\nFailures:\r\n";
            for (size_t i = 0; i < upto; ++i) {
                const FileResult& r = j.results[i];
                if (r.res != Res::Failed)
                    continue;
                std::wstring why = loadtest::ErrorText(r.error);
                t += L"    " + j.sources[i] + L" -> " + r.target + L": " + (why.empty() ? L"error" : why) +
                     util::Format(L" (error %lu)\r\n", static_cast<unsigned long>(r.error));
            }
        }
        t += L"\r\nFiles:\r\n";
        for (size_t i = 0; i < j.results.size(); ++i) {
            const FileResult& r = j.results[i];
            const wchar_t* what = L"not copied";
            bool showTarget = false;
            switch (i < upto ? r.res : Res::NotRun) {
            case Res::Copied: what = L"copied"; showTarget = true; break;
            case Res::Overwritten: what = L"overwritten"; showTarget = true; break;
            case Res::Renamed: what = L"renamed"; showTarget = true; break;
            case Res::SkipExists: what = L"skipped (already in the folder)"; break;
            case Res::SkipSameName: what = L"skipped (same name as an earlier file)"; break;
            case Res::SkipIsSource: what = L"skipped (the folder holds the file itself)"; break;
            case Res::Failed: what = L"failed"; break;
            case Res::Cancelled:
            case Res::NotRun: what = L"cancelled"; break;
            }
            if (abandoned && i == upto)
                what = L"blocked (did not stop in time)";
            t += L"    ";
            t += what;
            t += L": " + j.sources[i];
            if (m_list.files[m_sel.chosen[i]].fwdTarget)
                t += kFwdTargetLabel;   // T34d (D1)
            else if (m_list.files[m_sel.chosen[i]].fwdDep)
                t += kFwdDepLabel;   // T34f (D2)
            else if (m_list.files[m_sel.chosen[i]].vcSetAdded)
                t += L" (needed by the chosen VC++ runtime set)";
            if (showTarget)
                t += L" -> " + util::BaseName(r.target);
            if (!abandoned && r.replaced)
                t += L" (replaced later)";
            t += L"\r\n";
        }
        *status = util::Format(L"%s: copied %zu, skipped %zu, failed %zu.", m_out.cancelled ? L"Cancelled" : L"Done",
                               copied, skipped, failed);
        return t;
    }

    LRESULT OnCancel(WORD, WORD, HWND, BOOL&)
    {
        if (m_phase == Phase::Running) {   // first Cancel / Esc / [x] / the frame's WM_CLOSE: stop the copy, keep the summary
            if (!m_cancelling && m_job) {
                m_cancelling = true;
                m_cancelTick = ::GetTickCount();
                ::InterlockedExchange(&m_job->cancel, TRUE);
                ::SetEvent(m_job->cancelEvent);
                this->GetDlgItem(IDCANCEL).EnableWindow(FALSE);
                UpdateProgress();
            }
            return 0;
        }
        this->EndDialog(IDCANCEL);
        return 0;
    }

    LRESULT OnCopyReport(WORD, WORD, HWND, BOOL&)
    {
        if (m_report.empty())
            return 0;
        const wchar_t* note = nullptr;
        switch (ui::CopyTextToClipboardEx(m_hWnd, m_report)) {
        case ui::ClipResult::Ok: note = L"The report is on the clipboard."; break;
        case ui::ClipResult::NoMemory: note = L"Copy failed: not enough memory."; break;
        case ui::ClipResult::Busy: note = L"Copy failed: the clipboard is in use by another program."; break;
        default: note = L"Copy failed."; break;
        }
        try {
            SetStatus((m_statusText + L"  " + note).c_str());
        } catch (...) {
            SetStatus(note);
        }
        return 0;
    }

    // a copy: Start replaces the VC++ runtime files by the set chosen in the runtime dialog (ApplyVcSet) before the
    // worker starts; the summary then describes the files actually copied
    SourceList m_list;
    const bool* m_closePending;
    // the VC++ runtime choice (VcRuntimeSets.h): searched by Start only (VcChoicesFor) and cached for the
    // selection 'm_vcKey', so a Start after a cancelled choice does not search again
    std::vector<size_t> m_vcKey;
    std::vector<VcChoice> m_vcChoices;
    bool m_vcValid = false;
    // the sets chosen in the runtime dialog(s) (empty: none shown; one per shown dialog, Release / Debug)
    struct VcUsed {
        bool debug = false;
        std::wstring line;   // VcSetSummary
    };
    std::vector<VcUsed> m_vcUsed;
    bool VcShown(bool debug) const
    {
        return std::any_of(m_vcUsed.begin(), m_vcUsed.end(), [debug](const VcUsed& u) { return u.debug == debug; });
    }
    Phase m_phase = Phase::Options;
    Options m_opt;
    Selection m_sel;
    std::shared_ptr<Job> m_job;
    HANDLE m_thread = nullptr;
    bool m_cancelling = false;
    bool m_abandoned = false;
    DWORD m_cancelTick = 0;
    Outcome m_out;
    std::wstring m_report;
    std::wstring m_statusText;
};

}  // namespace

Outcome Run(HWND owner, const SourceList& list, const bool* closePending) noexcept
{
    Outcome out;
    if (closePending && *closePending)
        return out;   // the frame is closing: start nothing (T-EXIT)
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_PROGRESS_CLASS | ICC_LISTVIEW_CLASSES };
    ::InitCommonControlsEx(&icc);
    try {
        CCopyDepsDlg dlg(list, closePending);
        dlg.DoModal(owner);
        dlg.Finish(&out);
    } catch (...) {
    }
    return out;
}

}  // namespace CopyDepsDlg
