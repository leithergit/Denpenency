// LoadTest.cpp - isolated-process load test (T15). See LoadTest.h for the protocol.
// Core layer: kernel32 only (no ATL/WTL, no new system DLL), ntdll reached through GetProcAddress.
#include "core/LoadTest.h"
#include "core/KnownDlls.h"
#include "util/FileMap.h"
#include "util/Path.h"
#include "util/Str.h"
#include "util/Wow64.h"
#include <tlhelp32.h>
#include <intrin.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <new>

namespace loadtest {

// =====================================================================================================
// shared helpers
// =====================================================================================================

namespace {

const wchar_t kChildExeName[] = L"Dependencies.exe";

const wchar_t* MachineTag(WORD m)
{
    switch (m) {
    case IMAGE_FILE_MACHINE_AMD64: return L"x64";
    case IMAGE_FILE_MACHINE_I386:  return L"x86";
    default:                       return L"unknown";
    }
}

std::wstring Hex64(uint64_t v)
{
    return util::Format(L"0x%llX", static_cast<unsigned long long>(v));
}

} // namespace

std::wstring Result::LastLoaded() const
{
    for (size_t i = events.size(); i-- > 0;)
        if (events[i].load) return events[i].path;
    return std::wstring();
}

size_t Result::LoadCount() const
{
    size_t n = 0;
    for (const Event& e : events) n += (e.load && !e.importOk) ? 1 : 0;
    return n;
}

bool ReadTargetInfo(const std::wstring& file, WORD* machine, bool* isDll, std::wstring* err)
{
    util::FileMap fm;
    if (!fm.Open(file)) {
        if (err) *err = util::Format(L"cannot open the file: %s", ErrorText(fm.LastError()).c_str());
        return false;
    }
    IMAGE_DOS_HEADER dos{};
    DWORD sig = 0;
    IMAGE_FILE_HEADER fh{};
    if (!fm.ReadAt(0, &dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0 ||
        !fm.ReadAt(static_cast<uint64_t>(dos.e_lfanew), &sig) || sig != IMAGE_NT_SIGNATURE ||
        !fm.ReadAt(static_cast<uint64_t>(dos.e_lfanew) + sizeof(DWORD), &fh)) {
        if (err) *err = L"not a PE image (no valid DOS/NT header)";
        return false;
    }
    if (machine) *machine = fh.Machine;
    if (isDll) *isDll = (fh.Characteristics & IMAGE_FILE_DLL) != 0;
    return true;
}

// The texts are the ones the child writes with the same BREAK_SKIP codes (PrepareBreak / TryArmBreak).
const wchar_t kSkipExeText[] = L"the tested file is an EXE: Load Test maps it and loads its imports, but never calls "
                               L"its entry point, so there is nothing to stop in";
const wchar_t kSkipNoEntryText[] = L"the tested DLL has no entry point (linked with /NOENTRY): there is no DllMain to "
                                   L"stop in";
const wchar_t kSkipIlOnlyText[] = L"a .NET (IL-only) image: the loader does not call a native entry point";

bool BreakPrecheck(const std::wstring& file, std::wstring* code, std::wstring* text)
{
    auto no = [&](const wchar_t* c, const wchar_t* t) {
        if (code) *code = c;
        if (text) *text = t;
        return false;
    };
    util::FileMap fm;
    if (!fm.Open(file)) return true;
    IMAGE_DOS_HEADER dos{};
    DWORD sig = 0;
    IMAGE_FILE_HEADER fh{};
    WORD magic = 0;
    if (!fm.ReadAt(0, &dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0) return true;
    const uint64_t nt = static_cast<uint64_t>(dos.e_lfanew);
    const uint64_t opt = nt + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER);
    if (!fm.ReadAt(nt, &sig) || sig != IMAGE_NT_SIGNATURE || !fm.ReadAt(nt + sizeof(DWORD), &fh) ||
        !fm.ReadAt(opt, &magic))
        return true;
    if (!(fh.Characteristics & IMAGE_FILE_DLL)) return no(L"exe", kSkipExeText);
    DWORD aoep = 0, nDirs = 0;
    IMAGE_DATA_DIRECTORY cor{};
    if (magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        IMAGE_OPTIONAL_HEADER64 oh{};
        if (fh.SizeOfOptionalHeader < offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory) || !fm.ReadAt(opt, &oh))
            return true;
        aoep = oh.AddressOfEntryPoint;
        nDirs = oh.NumberOfRvaAndSizes;
        cor = oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR];
    } else if (magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
        IMAGE_OPTIONAL_HEADER32 oh{};
        if (fh.SizeOfOptionalHeader < offsetof(IMAGE_OPTIONAL_HEADER32, DataDirectory) || !fm.ReadAt(opt, &oh))
            return true;
        aoep = oh.AddressOfEntryPoint;
        nDirs = oh.NumberOfRvaAndSizes;
        cor = oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR];
    } else {
        return true;
    }
    if (aoep == 0) return no(L"no-entry-point", kSkipNoEntryText);
    // IL-only: the COR header (RVA -> file offset through the section table) has COMIMAGE_FLAGS_ILONLY.
    if (nDirs <= IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR || cor.VirtualAddress == 0 ||
        cor.Size < sizeof(IMAGE_COR20_HEADER))
        return true;
    const uint64_t secs = opt + fh.SizeOfOptionalHeader;
    for (WORD i = 0; i < fh.NumberOfSections && i < 96; ++i) {
        IMAGE_SECTION_HEADER sh{};
        if (!fm.ReadAt(secs + static_cast<uint64_t>(i) * sizeof(sh), &sh)) return true;
        const DWORD span = sh.SizeOfRawData < sh.Misc.VirtualSize || sh.Misc.VirtualSize == 0 ? sh.SizeOfRawData
                                                                                               : sh.Misc.VirtualSize;
        if (cor.VirtualAddress < sh.VirtualAddress || cor.VirtualAddress - sh.VirtualAddress >= span) continue;
        IMAGE_COR20_HEADER ch{};
        if (!fm.ReadAt(static_cast<uint64_t>(sh.PointerToRawData) + (cor.VirtualAddress - sh.VirtualAddress), &ch))
            return true;
        if (ch.Flags & COMIMAGE_FLAGS_ILONLY) return no(L"il-only", kSkipIlOnlyText);
        return true;
    }
    return true;
}

std::wstring LocateChildExe(WORD targetMachine, const std::wstring& sameBitnessExe,
                            std::vector<std::wstring>* tried, std::wstring* err)
{
    if (targetMachine != IMAGE_FILE_MACHINE_AMD64 && targetMachine != IMAGE_FILE_MACHINE_I386) {
        if (err) *err = util::Format(L"unsupported machine type 0x%04X: only x86 and x64 images can be load-tested",
                                     static_cast<unsigned>(targetMachine));
        return std::wstring();
    }
    if (targetMachine == IMAGE_FILE_MACHINE_AMD64 && !util::OsIs64Bit()) {
        if (err) *err = L"a 64-bit (x64) image cannot be loaded on a 32-bit Windows";
        return std::wstring();
    }

    std::vector<std::wstring> cands;
    const std::wstring selfDir = util::DirName(sameBitnessExe);
    if (targetMachine == util::SelfMachine()) {
        cands.push_back(sameBitnessExe);
    } else {
        const wchar_t* otherPlat = targetMachine == IMAGE_FILE_MACHINE_AMD64 ? L"x64" : L"Win32";
        // dev layout: <bin>\<Platform>\<Config>\Dependencies.exe
        const std::wstring config = util::BaseName(selfDir);
        const std::wstring platDir = util::DirName(selfDir);
        const std::wstring plat = util::BaseName(platDir);
        if (!config.empty() && (util::EqualNoCase(plat, L"x64") || util::EqualNoCase(plat, L"Win32"))) {
            const std::wstring binDir = util::DirName(platDir);
            const std::wstring otherDir = util::Combine(binDir, otherPlat);
            cands.push_back(util::Combine(util::Combine(otherDir, config), kChildExeName));
            if (!util::EqualNoCase(config, L"Release"))
                cands.push_back(util::Combine(util::Combine(otherDir, L"Release"), kChildExeName));
        }
        // release layout: Dependencies_x86.exe / Dependencies_x64.exe next to this build
        cands.push_back(util::Combine(selfDir, util::Format(L"Dependencies_%s.exe", MachineTag(targetMachine))));
    }

    std::wstring why;
    for (const std::wstring& c : cands) {
        if (tried) tried->push_back(c);
        if (!util::FileExists(c)) continue;
        if (!CheckChildExe(c, targetMachine, &why)) continue;
        return c;
    }
    if (err) {
        std::wstring s = util::Format(L"no %s Dependencies test process found", MachineTag(targetMachine));
        if (!why.empty()) s += L" (" + why + L")";
        s += L". Looked for:";
        for (const std::wstring& c : cands) s += L"\n  " + c;
        *err = s;
    }
    return std::wstring();
}

bool CheckChildExe(const std::wstring& exe, WORD targetMachine, std::wstring* err)
{
    if (exe.empty() || !util::FileExists(exe)) {
        if (err) *err = L"test process executable not found: " + exe;
        return false;
    }
    WORD m = 0;
    bool dll = false;
    if (!ReadTargetInfo(exe, &m, &dll, nullptr) || m != targetMachine || dll) {
        if (err) *err = util::Format(L"%s is not an %s executable", exe.c_str(), MachineTag(targetMachine));
        return false;
    }
    return true;
}

std::wstring ErrorText(DWORD code)
{
    wchar_t buf[1024] = {};
    DWORD n = ::FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code,
                               MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), buf, _countof(buf), nullptr);
    std::wstring s(buf, n);
    while (!s.empty() && (s.back() == L'\r' || s.back() == L'\n' || s.back() == L' ' || s.back() == L'.'))
        s.pop_back();
    return s;
}

std::wstring ErrorHintShort(DWORD code, bool exeMode)
{
    // T28e (review_T28 G2): short - the status line is one line with SS_ENDELLIPSIS and the hint comes last.
    switch (code) {
    case ERROR_DLL_INIT_FAILED:   // 1114
        if (exeMode)
            return L"An imported DLL's init routine (DllMain / InitInstance) failed - see Failed import in the report.";
        return L"No static import is missing: an init routine (DllMain / InitInstance) returned FALSE. See the report.";
    case ERROR_MOD_NOT_FOUND:     // 126
        return L"A module was not found: the tested file or one of its dependencies is missing.";
    case ERROR_PROC_NOT_FOUND:    // 127
        return L"An imported function (entry point) was not found in a dependency.";
    case ERROR_BAD_EXE_FORMAT:    // 193
        return L"Bitness (x86/x64) or format mismatch of the tested file or a dependency.";
    case ERROR_NOACCESS:          // 998
        return L"Access violation while loading, most likely inside a DllMain.";
    case ERROR_SXS_CANT_GEN_ACTCTX:   // 14001
        return L"Side-by-side (SxS / manifest) configuration error.";
    default:
        return std::wstring();
    }
}

std::wstring ErrorHint(DWORD code, bool exeMode, bool depsListed, const std::wstring& childExeName)
{
    switch (code) {
    case ERROR_DLL_INIT_FAILED: {   // 1114
        // T28e (review_T28 M1/G1/S1/S2, t28c F1/N2): the load notifications come dependencies first, tested file last,
        // and all static dependencies are mapped before any initialization routine runs - so for a DLL they cannot
        // tell which module's routine failed. In EXE mode the EXE's own code never runs (imports are emulated).
        // T33a: one report line per paragraph (no hard wraps): the GUI's report box wraps them to its width.
        const std::wstring exe = childExeName.empty() ? std::wstring(L"<test process exe name>") : childExeName;
        const std::wstring causes =
            L"  Typical causes: a missing configuration file, licence, registry key, hardware or driver, or a "
            L"required working directory (the test process runs in the tested file's directory).\n";
        const std::wstring snaps =
            L"  To trace the failing DllMain: a debugger, or loader snaps (gflags /i " + exe + L" +sls; the output "
            L"is only visible with a debugger attached to the test process; this also affects the Dependencies GUI "
            L"of that name - undo with gflags /i " + exe + L" -sls).\n";
        const std::wstring routine =
            L" (DllMain, a static constructor, or MFC's CWinApp::InitInstance in a DLL / OCX - MFC turns an exception "
            L"in InitInstance into FALSE)";
        if (exeMode)
            return L"  What this means: the initialization routine of an imported DLL failed - the DLL named in the "
                   L"\"Failed import (DLL)\" line below (if shown), or one of that DLL's own dependencies" + routine +
                   L" returned FALSE.\n"
                   L"  The tested EXE's own code is not run by this test, so the EXE itself is not the failing module; "
                   L"the imports after the failed one were not tried.\n" + causes +
                   L"  Next steps: run Load Test on that DLL on its own; check the log of the program it belongs to.\n" +
                   snaps;
        if (!depsListed)
            return L"  What this means: no static import is missing (the tested file's imports were already loaded in "
                   L"the test process, so none is listed below); then the initialization routine of the tested file" +
                   routine + L" returned FALSE.\n" + causes +
                   L"  Next steps: check the tested program's own log.\n" + snaps;
        return L"  What this means: no static import is missing - the tested file and its static dependencies were "
               L"found and mapped; then the initialization routine of a module" + routine + L" returned FALSE.\n"
               L"  A routine that fails to load a DLL dynamically (LoadLibrary, a delay-loaded function) and then "
               L"returns FALSE also gives 1114. The failing module is the tested file itself or one of the modules "
               L"listed below: dependencies are initialized first, the tested file last, and the load notifications "
               L"alone cannot tell which one failed.\n" + causes +
               L"  Next steps: run Load Test on each non-system DLL listed below - one that fails on its own is the "
               L"failing module; if all of them load on their own, it is the tested file. Then check that "
               L"program's own log.\n" + snaps;
    }
    case ERROR_MOD_NOT_FOUND:     // 126
        return L"  What this means: a module was not found - the tested file or one of its dependencies is missing.\n"
               L"  See the \"Failed import (DLL)\" line below if shown, or the modules marked as missing in the "
               L"dependency tree (its search can differ from the real loader's, e.g. SxS or PATH at run time).\n";
    case ERROR_PROC_NOT_FOUND:    // 127
        return L"  What this means: an entry point / imported function was not found - a dependency exists but does "
               L"not export a function that is imported from it (often a different version of that DLL).\n";
    case ERROR_BAD_EXE_FORMAT:    // 193
        return L"  What this means: bitness or format mismatch - the tested file or one of its dependencies is not a "
               L"valid image for this process (e.g. an x86 DLL for an x64 process, or not a PE file).\n";
    case ERROR_NOACCESS:          // 998
        return L"  What this means: invalid memory access (access violation) during loading, most likely inside a "
               L"DllMain or a static constructor.\n";
    case ERROR_SXS_CANT_GEN_ACTCTX:   // 14001
        return L"  What this means: side-by-side (SxS / manifest) configuration error - an assembly named in a "
               L"manifest (e.g. a VC++ runtime) is missing or the manifest is invalid. See the Application event "
               L"log (source SideBySide) or run sxstrace.\n";
    default:
        return std::wstring();
    }
}

const wchar_t* OutcomeName(Outcome o)
{
    switch (o) {
    case Outcome::NotRun:       return L"notrun";
    case Outcome::Loaded:       return L"loaded";
    case Outcome::LoadFailed:   return L"failed";
    case Outcome::Timeout:      return L"timeout";
    case Outcome::Cancelled:    return L"cancelled";
    case Outcome::NoResult:     return L"noresult";
    case Outcome::LaunchFailed: return L"launchfailed";
    }
    return L"?";
}

// =====================================================================================================
// protocol decoding
// =====================================================================================================

namespace {

// "RESULT <0|1> <decimal win32 error> <hex module handle>", nothing else. Returns false for anything malformed.
bool ParseResultValue(const std::wstring& v, bool* ok, DWORD* err, uint64_t* hmod)
{
    if (v.size() < 5 || (v[0] != L'0' && v[0] != L'1') || v[1] != L' ') return false;
    size_t i = 2;
    unsigned long long e = 0;
    const size_t eStart = i;
    while (i < v.size() && v[i] >= L'0' && v[i] <= L'9') {
        e = e * 10 + static_cast<unsigned>(v[i] - L'0');
        if (e > 0xFFFFFFFFull) return false;
        ++i;
    }
    if (i == eStart || i >= v.size() || v[i] != L' ') return false;
    ++i;
    const size_t hStart = i;
    unsigned long long h = 0;
    while (i < v.size() && iswxdigit(v[i])) {
        if (i - hStart >= 16) return false;
        const wchar_t c = v[i];
        h = h * 16 + static_cast<unsigned>(c <= L'9' ? c - L'0' : (c | 0x20) - L'a' + 10);
        ++i;
    }
    if (i == hStart || i != v.size()) return false;
    *ok = v[0] == L'1';
    *err = static_cast<DWORD>(e);
    *hmod = h;
    return true;
}

// T29b: space-separated unsigned numbers (decimal or hex, at most 'max' of them, at least 'min'); false if malformed.
bool ParseNumbers(const std::wstring& v, bool hex, size_t min, size_t max, uint64_t* out)
{
    size_t n = 0, i = 0;
    while (i < v.size()) {
        if (n == max) return false;
        const size_t start = i;
        unsigned long long x = 0;
        while (i < v.size() && v[i] != L' ') {
            const wchar_t c = v[i];
            unsigned d = 0;
            if (c >= L'0' && c <= L'9') d = static_cast<unsigned>(c - L'0');
            else if (hex && iswxdigit(c)) d = static_cast<unsigned>((c | 0x20) - L'a' + 10);
            else return false;
            if (i - start >= (hex ? 16u : 19u)) return false;
            x = x * (hex ? 16 : 10) + d;
            ++i;
        }
        if (i == start) return false;
        out[n++] = x;
        if (i < v.size() && ++i == v.size()) return false;   // the space; a trailing space is malformed (T29f)
    }
    return n >= min;
}

DWORD Clamp32(uint64_t v)
{
    return v > 0xFFFFFFFFull ? 0xFFFFFFFFul : static_cast<DWORD>(v);
}

// T29f (review_T29 G1): the break-on-entry records, decoded and checked by ONE function for both the parent's live
// view (BreakScan in Run) and the final decoding (ParseOutput). Rules: LoadTest.h "Trust of the break records".
struct BreakRecs {
    bool begin = false;                 // BEGIN seen (from here on the target's code runs in the child)
    bool sawWaitDbg = false;
    DWORD waitDbgSeconds = 0;
    bool sawWaitEnd = false;
    bool attached = false;              // DBGWAIT_END 1
    DWORD waitedMs = 0;
    bool armed = false;
    uint64_t int3 = 0, entry = 0;
    std::wstring skipCode, skipText;
    bool sawHit = false;
    DWORD hits = 0, vehHits = 0;
};

bool IsBreakTag(const std::string& t)
{
    return t == "WAITDBG" || t == "DBGWAIT_END" || t == "BREAK_ARMED" || t == "BREAK_SKIP" || t == "BREAK_HIT";
}

// BREAK_SKIP codes the child writes before BEGIN (PrepareBreak); all other codes come during / after the load.
bool PreBeginSkipCode(const std::wstring& c)
{
    return c == L"exe" || c == L"no-notify" || c == L"already-loaded" || c == L"stub-alloc";
}

bool ValidSkipCode(const std::wstring& c)
{
    if (c.empty() || c.size() > 32) return false;
    for (wchar_t ch : c)
        if (!((ch >= L'a' && ch <= L'z') || ch == L'-')) return false;
    return true;
}

// Applies one record (tag must satisfy IsBreakTag; BEGIN is set by the caller). Returns "" when it was taken, else
// why it was ignored (for a protocol note).
std::wstring ApplyBreakRecord(BreakRecs& b, const std::string& tag, const std::wstring& val)
{
    uint64_t n[2] = {};
    if (tag == "WAITDBG") {   // <pid> <seconds>
        if (b.begin) return L"WAITDBG after BEGIN ignored";
        if (b.sawWaitDbg) return L"duplicate WAITDBG ignored";
        if (!ParseNumbers(val, false, 2, 2, n) || n[1] > kMaxWaitDebuggerSec) return L"malformed WAITDBG ignored";
        b.sawWaitDbg = true;
        b.waitDbgSeconds = Clamp32(n[1]);
        return std::wstring();
    }
    if (tag == "DBGWAIT_END") {   // <0|1> <ms>
        if (b.begin) return L"DBGWAIT_END after BEGIN ignored";
        if (b.sawWaitEnd) return L"duplicate DBGWAIT_END ignored";
        if (!b.sawWaitDbg) return L"DBGWAIT_END without WAITDBG ignored";
        if (!ParseNumbers(val, false, 2, 2, n) || n[0] > 1) return L"malformed DBGWAIT_END ignored";
        b.sawWaitEnd = true;
        b.attached = n[0] == 1;
        b.waitedMs = Clamp32(n[1]);
        return std::wstring();
    }
    if (tag == "BREAK_ARMED") {   // <int3 hex> <entry hex>
        if (!b.begin) return L"BREAK_ARMED before BEGIN ignored";
        if (b.armed) return L"duplicate BREAK_ARMED ignored";
        if (!b.skipCode.empty()) return L"BREAK_ARMED after BREAK_SKIP ignored";
        if (!ParseNumbers(val, true, 2, 2, n) || n[0] == 0) return L"malformed BREAK_ARMED ignored";
        b.armed = true;
        b.int3 = n[0];
        b.entry = n[1];
        return std::wstring();
    }
    if (tag == "BREAK_SKIP") {   // <code>\t<text>
        const size_t tab = val.find(L'\t');
        const std::wstring code = val.substr(0, tab);
        if (!ValidSkipCode(code)) return L"malformed BREAK_SKIP ignored";
        if (!b.skipCode.empty()) return L"duplicate BREAK_SKIP ignored";
        if (b.armed) return L"BREAK_SKIP after BREAK_ARMED ignored";
        const bool pre = PreBeginSkipCode(code);
        if (pre && b.begin) return L"BREAK_SKIP " + code + L" after BEGIN ignored";
        if (!pre && !b.begin) return L"BREAK_SKIP " + code + L" before BEGIN ignored";
        b.skipCode = code;
        b.skipText = tab == std::wstring::npos ? std::wstring() : val.substr(tab + 1, 1024);
        return std::wstring();
    }
    if (tag == "BREAK_HIT") {   // <stub hits> <veh hits>
        if (!b.armed) return L"BREAK_HIT without BREAK_ARMED ignored";
        if (b.sawHit) return L"duplicate BREAK_HIT ignored";
        if (!ParseNumbers(val, false, 2, 2, n)) return L"malformed BREAK_HIT ignored";
        b.sawHit = true;
        b.hits = Clamp32(n[0]);
        b.vehHits = Clamp32(n[1]);
        return std::wstring();
    }
    return L"unknown break record ignored";
}

void AddNote(Result* r, const std::wstring& note)
{
    for (const std::wstring& n : r->protocolNotes)
        if (n == note) return;
    if (r->protocolNotes.size() < 16) r->protocolNotes.push_back(note);
}

void AddEvent(Result* r, Event&& e)
{
    if (r->events.size() >= kMaxEvents) {
        ++r->droppedEvents;
        return;
    }
    r->events.push_back(std::move(e));
}

} // namespace

std::wstring ShadowWarning()
{
    // Chinese part: "same-name DLL shadowed by the host's preloaded module, the result may be inaccurate".
    // The literal is UTF-8 in this file (no BOM); it relies on /utf-8 (Common.props), like the other sources
    // with non-ASCII text (review T15 suggestion 5).
    return L"同名 DLL 被宿主预加载遮蔽，结果可能不"
           L"准确 (a DLL of the same name was already loaded by the test host; results may be inaccurate)";
}

// T33i (review_T33 N2): the module part of a forwarder string ("module.func" / "module.#ord") is a system module the
// loader cannot take from the application directory. Split at the LAST '.', an optional ".dll" is dropped and the rest
// must not hold another '.' (so a first-'.' split names the same module). Allowed: the fixed list (KnownDLLs on
// Windows 7 plus ntdll / kernelbase, which are always loaded first; ole32 / shlwapi are targets of the System32\downlevel
// forwarders) and api-ms-win-* / ext-ms-win-* except api-ms-win-crt-* (ucrtbase may be app-local). *apiSet receives
// the lower-case api-ms / ext-ms module name ("" for a listed module); the caller checks it is not app-local.
static bool ForwarderSystemModule(const std::string& fwd, std::string* apiSet)
{
    apiSet->clear();
    const size_t dot = fwd.rfind('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= fwd.size()) return false;
    std::string mod = fwd.substr(0, dot);
    for (char& c : mod)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if (mod.size() > 4 && mod.compare(mod.size() - 4, 4, ".dll") == 0) mod.resize(mod.size() - 4);
    if (mod.empty()) return false;
    for (char c : mod)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
    static const char* const kSystem[] = {"kernel32", "kernelbase", "ntdll", "advapi32", "user32", "normaliz",
                                          "ole32",    "shlwapi"};
    for (const char* k : kSystem)
        if (mod == k) return true;
    if (mod.compare(0, 15, "api-ms-win-crt-") == 0) return false;
    if (mod.compare(0, 11, "api-ms-win-") == 0 || mod.compare(0, 11, "ext-ms-win-") == 0) {
        *apiSet = mod;
        return true;
    }
    return false;
}

bool IsPureForwarderFile(const std::wstring& file)
{
    util::FileMap fm;
    if (file.empty() || !fm.Open(file)) return false;
    IMAGE_DOS_HEADER dos{};
    DWORD sig = 0;
    IMAGE_FILE_HEADER fh{};
    WORD magic = 0;
    if (!fm.ReadAt(0, &dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0) return false;
    const uint64_t nt = static_cast<uint64_t>(dos.e_lfanew);
    const uint64_t opt = nt + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER);
    if (!fm.ReadAt(nt, &sig) || sig != IMAGE_NT_SIGNATURE || !fm.ReadAt(nt + sizeof(DWORD), &fh) ||
        !fm.ReadAt(opt, &magic))
        return false;
    DWORD nDirs = 0;
    IMAGE_DATA_DIRECTORY ed{};
    if (magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        IMAGE_OPTIONAL_HEADER64 oh{};
        if (fh.SizeOfOptionalHeader < sizeof(oh) || !fm.ReadAt(opt, &oh)) return false;
        nDirs = oh.NumberOfRvaAndSizes;
        ed = oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    } else if (magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
        IMAGE_OPTIONAL_HEADER32 oh{};
        if (fh.SizeOfOptionalHeader < sizeof(oh) || !fm.ReadAt(opt, &oh)) return false;
        nDirs = oh.NumberOfRvaAndSizes;
        ed = oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    } else {
        return false;
    }
    if (nDirs <= IMAGE_DIRECTORY_ENTRY_EXPORT || ed.VirtualAddress == 0 || ed.Size < sizeof(IMAGE_EXPORT_DIRECTORY))
        return false;
    // RVA -> file offset through the section table (bounded)
    const uint64_t secs = opt + fh.SizeOfOptionalHeader;
    const WORD nSecs = fh.NumberOfSections < 96 ? fh.NumberOfSections : 96;
    // rva -> file offset; *avail (optional) = raw bytes left in that section from rva on
    auto toOffAvail = [&](DWORD rva, uint64_t* off, DWORD* avail) {
        for (WORD i = 0; i < nSecs; ++i) {
            IMAGE_SECTION_HEADER sh{};
            if (!fm.ReadAt(secs + static_cast<uint64_t>(i) * sizeof(sh), &sh)) return false;
            if (rva < sh.VirtualAddress || rva - sh.VirtualAddress >= sh.SizeOfRawData) continue;
            *off = static_cast<uint64_t>(sh.PointerToRawData) + (rva - sh.VirtualAddress);
            *avail = sh.SizeOfRawData - (rva - sh.VirtualAddress);
            return true;
        }
        return false;
    };
    auto toOff = [&](DWORD rva, DWORD len, uint64_t* off) {
        DWORD avail = 0;
        return toOffAvail(rva, off, &avail) && len <= avail;
    };
    uint64_t edOff = 0;
    IMAGE_EXPORT_DIRECTORY dir{};
    if (!toOff(ed.VirtualAddress, sizeof(dir), &edOff) || !fm.ReadAt(edOff, &dir)) return false;
    const DWORD n = dir.NumberOfFunctions;
    if (n == 0 || n > 65536 || dir.AddressOfFunctions == 0) return false;
    uint64_t fnOff = 0;
    if (!toOff(dir.AddressOfFunctions, n * static_cast<DWORD>(sizeof(DWORD)), &fnOff)) return false;
    const std::wstring fileDir = util::DirName(file);
    std::vector<std::string> apiSetTargets;   // distinct api-ms / ext-ms target modules already checked
    size_t forwarded = 0;
    for (DWORD i = 0; i < n; ++i) {
        DWORD rva = 0;
        if (!fm.ReadAt(fnOff + static_cast<uint64_t>(i) * sizeof(DWORD), &rva)) return false;
        if (rva == 0) continue;   // unused ordinal slot
        // a forwarder's RVA points at its "dll.name" string inside the export directory; anything else is code/data
        if (rva < ed.VirtualAddress || rva - ed.VirtualAddress >= ed.Size) return false;
        // T33i (review_T33 N2): the forwarder must go to a system module. The string must end inside the export
        // directory and inside the section's raw data; at most 256 chars (terminator included).
        const DWORD inDir = ed.Size - (rva - ed.VirtualAddress);
        uint64_t sOff = 0;
        DWORD inSec = 0;
        if (!toOffAvail(rva, &sOff, &inSec)) return false;
        DWORD maxLen = inDir < 256 ? inDir : 256;
        if (inSec < maxLen) maxLen = inSec;
        std::string fwd;
        if (maxLen == 0 || !fm.ReadCStrA(sOff, maxLen, &fwd) || fwd.size() >= maxLen) return false;
        std::string mod;
        if (!ForwarderSystemModule(fwd, &mod)) return false;
        if (!mod.empty()) {   // api-ms-win-* / ext-ms-win-*: no same-name file next to the forwarder (it would win)
            if (std::find(apiSetTargets.begin(), apiSetTargets.end(), mod) == apiSetTargets.end()) {
                if (apiSetTargets.size() >= 32) return false;
                const std::wstring local = fileDir + L"\\" + util::Utf8ToWide(mod) + L".dll";
                if (::GetFileAttributesW(local.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
                apiSetTargets.push_back(mod);
            }
        }
        ++forwarded;
    }
    return forwarded > 0;
}

// T33i (review_T33 N1): reads only the target-directory copies, at most kMaxShadowFileChecks files per run, and none
// once the run was cancelled (or hCancel is signalled); everything not checked keeps the warning.
static const size_t kMaxShadowFileChecks = 16;
static void ClassifyShadows(Result* r, const std::wstring& target, HANDLE hCancel)
{
    const std::wstring targetDir = util::DirName(target);
    size_t checked = 0;
    bool stop = r->outcome == Outcome::Cancelled;
    for (Shadow& s : r->shadowed) {
        s.expectedPureForwarder = false;
        if (stop) continue;
        if (!util::StartsWithNoCase(s.name, L"api-ms-win-") && !util::StartsWithNoCase(s.name, L"ext-ms-win-"))
            continue;   // nothing else is ever downgraded: skip the file read
        if (util::StartsWithNoCase(s.name, L"api-ms-win-crt-")) continue;
        if (!util::EqualNoCase(util::BaseName(s.expected), s.name)) continue;
        // both kinds (dir / import): the expected path comes from the child's protocol; only the copy in the target's
        // own directory is the "target-side file" of the decision, any other path is never opened
        if (targetDir.empty() || !util::EqualNoCase(util::DirName(s.expected), targetDir)) continue;
        if (hCancel && ::WaitForSingleObject(hCancel, 0) == WAIT_OBJECT_0) {
            ::SetEvent(hCancel);   // keep the state for the caller (an auto-reset event was consumed by the wait)
            stop = true;
            continue;
        }
        if (checked >= kMaxShadowFileChecks) {
            stop = true;
            continue;
        }
        ++checked;
        s.expectedPureForwarder = IsPureForwarderFile(s.expected);
    }
}

bool IsApiSetForwarderShadow(const Shadow& s)
{
    if (!util::StartsWithNoCase(s.name, L"api-ms-win-") && !util::StartsWithNoCase(s.name, L"ext-ms-win-"))
        return false;
    // T33f S1: api-ms-win-crt-* forward to ucrtbase.dll, which may be app-local: a System32 copy can mix two UCRTs
    if (util::StartsWithNoCase(s.name, L"api-ms-win-crt-")) return false;
    // T33f G1: the target-side copy must be a pure forwarder too (an app-local shim with real code keeps the warning)
    if (!s.expectedPureForwarder) return false;
    if (!util::EqualNoCase(util::BaseName(s.used), s.name)) return false;
    // only a copy from the system directory (the test process' own CRT loads it from there); a forwarder found
    // anywhere else keeps the warning
    const std::wstring dir = util::DirName(s.used);
    return util::EqualNoCase(dir, util::System32Dir()) || util::EqualNoCase(dir, util::WindowsDir() + L"\\SysWOW64");
}

bool HasInaccurateShadow(const Result& r)
{
    for (const Shadow& x : r.shadowed)
        if (!IsApiSetForwarderShadow(x)) return true;
    return false;
}

std::wstring ApiSetShadowNote()
{
    // Chinese part: "the test process had already loaded a same-name API-set forwarder from the system directory at
    // start-up; such DLLs only forward functions to system DLLs and usually do not affect the result" (UTF-8, /utf-8)
    return L"测试进程启动时已从系统目录加载了同名 API-set 转发库，此类 DLL 只把函数转发到系统 DLL，一般不影响结果 "
           L"(the test process had already loaded an API-set forwarder DLL of the same name from the system directory "
           L"at start-up; such DLLs only forward functions to system DLLs, so this usually does not affect the result)";
}

void ParseOutput(const std::string& bytes, Result* r)
{
    size_t pos = 0;
    bool first = true;
    size_t afterEnd = 0;
    BreakRecs br;   // T29f
    while (pos < bytes.size()) {
        const size_t nl = bytes.find('\n', pos);
        if (nl == std::string::npos) break;   // incomplete trailing record (child killed mid-write): ignored
        std::string line = bytes.substr(pos, nl - pos);
        pos = nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t sp = line.find(' ');
        const std::string tag = line.substr(0, sp);
        const std::wstring val = sp == std::string::npos ? std::wstring() : util::Utf8ToWide(line.substr(sp + 1));

        if (first) {
            first = false;
            if (tag != "DW32LOADTEST") {
                r->protocolError = L"the test process did not start with a DW32LOADTEST header";
                return;
            }
            r->sawHeader = true;
            r->version = _wtoi(val.c_str());
            if (r->version != kProtocolVersion) {
                r->protocolError = util::Format(L"protocol version %d, expected %d (mixed builds?)", r->version,
                                                kProtocolVersion);
                return;
            }
            continue;
        }
        if (r->sawEnd) {   // nothing after END counts
            ++afterEnd;
            continue;
        }
        if (tag == "PID") {
            // Informational only: the PID from CreateProcess (r->childPid) is the authoritative one.
            r->reportedPid = static_cast<DWORD>(wcstoul(val.c_str(), nullptr, 10));
            if (r->childPid && r->reportedPid != r->childPid)
                AddNote(r, util::Format(L"the test process reported PID %lu, but its real PID is %lu (ignored)",
                                        static_cast<unsigned long>(r->reportedPid),
                                        static_cast<unsigned long>(r->childPid)));
        }
        else if (tag == "ARCH")        r->childArch = val;
        else if (tag == "TARGET")      { if (r->target.empty()) r->target = val; }
        else if (tag == "MODE")        r->mode = val;
        else if (tag == "NOTIFY")      r->notifyAvailable = val == L"1";
        else if (tag == "BEGIN")       r->sawBegin = true;
        else if (tag == "LOAD")        AddEvent(r, Event{true, val});
        else if (tag == "UNLOAD")      AddEvent(r, Event{false, val});
        else if (tag == "IMPORT_OK") {   // "<path>" or "<path>\t<import name>"
            const size_t tab = val.find(L'\t');
            Event e{true, val.substr(0, tab), true};
            if (tab != std::wstring::npos) e.importName = val.substr(tab + 1);
            AddEvent(r, std::move(e));
        }
        else if (tag == "IMPORT_FAIL") { if (r->failedImport.empty()) r->failedImport = val; }
        else if (tag == "SYMBOL_FAIL") { if (r->failedSymbol.empty()) r->failedSymbol = val; }
        else if (tag == "SHADOWED") {   // name \t expected \t used \t dir|import
            std::vector<std::wstring> f;
            size_t s = 0;
            for (;;) {
                const size_t t = val.find(L'\t', s);
                f.push_back(val.substr(s, t == std::wstring::npos ? std::wstring::npos : t - s));
                if (t == std::wstring::npos || f.size() == 4) break;
                s = t + 1;
            }
            if (f.size() >= 3 && !f[0].empty() && r->shadowed.size() < kMaxShadowed) {
                bool dup = false;
                for (const Shadow& x : r->shadowed) dup = dup || util::EqualNoCase(x.name, f[0]);
                if (!dup) r->shadowed.push_back(Shadow{f[0], f[1], f[2], f.size() >= 4 && f[3] == L"import"});
            }
        }
        else if (tag == "RESULT") {
            bool ok = false;
            DWORD e = 0;
            uint64_t h = 0;
            if (r->sawResult) {
                AddNote(r, L"more than one RESULT record: the first one is used");
            } else if (!ParseResultValue(val, &ok, &e, &h)) {
                if (r->protocolError.empty())
                    r->protocolError = L"malformed RESULT record: \"" + val.substr(0, 80) + L"\"";
            } else if (r->protocolError.empty()) {
                r->sawResult = true;
                r->loadOk = ok;
                r->loadError = e;
                r->moduleHandle = h;
            }
        }
        else if (tag == "END")         r->sawEnd = true;
        // T29i (review_T29 B1): only with break on entry; without it these are unknown tags (silently ignored, as
        // before T29b), so a target that writes such lines into the pipe changes nothing in the report
        else if (r->breakRequested && IsBreakTag(tag)) {   // T29b/T29f break on entry: the checks shared with BreakScan
            const std::wstring why = ApplyBreakRecord(br, tag, val);
            if (!why.empty()) AddNote(r, why);
        }
        // unknown tags: ignored (forward compatible)
        if (tag == "BEGIN") br.begin = true;
    }
    r->sawWaitDbg = br.sawWaitDbg;
    r->waitDbgSeconds = br.waitDbgSeconds;
    r->sawWaitEnd = br.sawWaitEnd;
    r->debuggerAttached = br.attached;
    r->waitedMs = br.waitedMs;
    r->breakArmed = br.armed;
    r->breakInt3 = br.int3;
    r->breakEntry = br.entry;
    r->breakSkipCode = br.skipCode;
    r->breakSkipText = br.skipText;
    r->sawBreakHit = br.sawHit;
    r->breakHits = br.hits;
    r->breakVehHits = br.vehHits;
    if (first)
        r->protocolError = bytes.empty() ? L"the test process sent nothing"
                                         : L"the test process sent no complete record";
    if (afterEnd)
        AddNote(r, util::Format(L"%llu record(s) after END ignored", static_cast<unsigned long long>(afterEnd)));
    if (r->droppedEvents)
        AddNote(r, util::Format(L"%llu module events beyond the first %llu were dropped",
                                static_cast<unsigned long long>(r->droppedEvents),
                                static_cast<unsigned long long>(kMaxEvents)));
}

namespace {

// T29f: a debugger was attached to the test process - seen by the parent itself, or the child's (pre-BEGIN)
// DBGWAIT_END 1 that the parent did not contradict (it may have ended before the parent's next check).
bool DebuggerWasAttached(const Result& r)
{
    return r.debuggerSeenByParent || (r.debuggerAttached && !r.debuggerUnconfirmed);
}

// T29b: the "Break at entry point" block of the report (only when it was requested).
std::wstring BreakReport(const Result& r)
{
    std::wstring s;
    if (r.breakSkipCode == L"exe") {
        s += L"Break at entry point: NOT APPLICABLE - " +
             (r.breakSkipText.empty() ? std::wstring(L"the tested file is an EXE") : r.breakSkipText) + L"\n";
        return s;
    }
    if (!r.breakPrecheckCode.empty())   // T29f: known from the PE headers, so the test process did not wait
        s += L"Break at entry point: requested, but not possible for this file (see below) - no wait for a debugger\n";
    else
        s += r.waitDebuggerSec
                 ? util::Format(L"Break at entry point: requested (wait up to %lu s for a debugger)\n",
                                static_cast<unsigned long>(r.waitDebuggerSec))
                 : std::wstring(L"Break at entry point: requested (no wait for a debugger)\n");
    if (!r.sawHeader || r.outcome == Outcome::LaunchFailed) return s;
    // debugger (T29f: "attached" is the parent's own observation; the child's DBGWAIT_END 1 is its claim)
    if (r.sawWaitEnd && r.debuggerAttached && !r.debuggerUnconfirmed)
        s += util::Format(L"  Debugger: attached after %lu ms, before the load\n", static_cast<unsigned long>(r.waitedMs));
    else if (r.sawWaitEnd && r.debuggerAttached && !r.debuggerSeenByParent)   // T29i (review_T29 B2)
        s += util::Format(L"  Debugger: the test process reported one after %lu ms, but Dependencies did not see it "
                          L"attached (the timeout kept running)\n", static_cast<unsigned long>(r.waitedMs));
    else if (r.debuggerSeenByParent && r.sawWaitEnd)
        s += L"  Debugger: attached after the wait had ended (the timeout stopped from then on)\n";
    else if (r.debuggerSeenByParent && r.sawWaitDbg)   // S3: during the wait, DBGWAIT_END not (yet) written
        s += L"  Debugger: attached while the test process was waiting (the timeout stopped from then on)\n";
    else if (r.debuggerSeenByParent)
        s += L"  Debugger: attached (seen by Dependencies; the timeout stopped from then on)\n";
    else if (r.sawWaitEnd)
        s += util::Format(L"  Debugger: none attached within %lu s - loaded without stopping\n",
                          static_cast<unsigned long>(r.waitDbgSeconds));
    else if (r.sawWaitDbg)
        s += util::Format(L"  Debugger: the test process was waiting up to %lu s for a debugger\n",
                          static_cast<unsigned long>(r.waitDbgSeconds));
    else if (r.waitDebuggerSec && !r.breakSkipCode.empty())
        s += L"  Debugger: not waited for (the break could not be armed, see below)\n";
    else if (r.waitDebuggerSec && r.sawEnd)
        s += L"  Debugger: the test process did not wait (it does not support this option?)\n";
    // breakpoint
    if (r.breakArmed) {
        s += L"  Breakpoint: int3 at " + Hex64(r.breakInt3) + L", in a stub that then jumps to the original entry "
             L"point " + Hex64(r.breakEntry) + L"\n";
        // S6: the dependencies' DllMains have run by then as well
        s += L"    (after the dependencies were initialized (TLS + DllMain) and the tested file's TLS callbacks ran, "
             L"right before its entry point - DllMain / _DllMainCRTStartup; step into the jump to reach it. "
             L"The file's code is not changed.)\n";
        if (r.sawBreakHit) {
            if (r.breakHits == 0)
                s += L"  Hit: no - the loader did not call the entry point for DLL_PROCESS_ATTACH\n";
            else if (r.breakVehHits >= r.breakHits && DebuggerWasAttached(r))   // S5 (WinDbg gn, minidbg --passbp)
                s += util::Format(L"  Hit: yes (%lu x) - the debugger passed it on; the VEH skipped it\n",
                                  static_cast<unsigned long>(r.breakHits));
            else if (r.breakVehHits >= r.breakHits)
                s += util::Format(L"  Hit: yes (%lu x), no debugger handled it - continued without stopping\n",
                                  static_cast<unsigned long>(r.breakHits));
            else
                s += util::Format(L"  Hit: yes (%lu x) - stopped in the debugger\n", static_cast<unsigned long>(r.breakHits));
        } else if (r.sawResult) {
            s += L"  Hit: not reported\n";
        }
    }
    if (!r.breakSkipCode.empty())
        s += L"  Not armed (" + r.breakSkipCode + L"): " + r.breakSkipText + L"\n";
    else if (!r.breakArmed && r.sawResult)
        s += L"  Not armed: the test process reported nothing about it (it does not support this option?)\n";
    return s;
}

} // namespace

std::wstring FormatReport(const Result& r)
{
    std::wstring s;
    s += L"Load test: " + r.target + L"\n";
    if (!r.childExe.empty()) {
        s += L"Test process: " + r.childExe;
        if (!r.childArch.empty() || r.childPid)
            s += util::Format(L"  (%s, PID %lu)", r.childArch.empty() ? L"?" : r.childArch.c_str(),
                              static_cast<unsigned long>(r.childPid));
        s += L"\n";
    }
    if (r.mode == L"exe")
        s += L"Method: LoadLibraryExW(LOAD_WITH_ALTERED_SEARCH_PATH) + import emulation for an EXE (entry point not called)\n";
    else if (r.mode == L"dll")
        s += L"Method: LoadLibraryExW(LOAD_WITH_ALTERED_SEARCH_PATH)\n";
    if (r.breakRequested) s += BreakReport(r);   // T29b (nothing when off)
    s += L"\n";

    switch (r.outcome) {
    case Outcome::Loaded:
        s += L"RESULT: SUCCESS - the module loaded at " + Hex64(r.moduleHandle) + L"\n";
        break;
    case Outcome::LoadFailed:
        s += util::Format(L"RESULT: FAILED - error %lu (0x%lX): %s\n", static_cast<unsigned long>(r.loadError),
                          static_cast<unsigned long>(r.loadError), ErrorText(r.loadError).c_str());
    {
        // T28b: own lines after the RESULT line (the RESULT line itself is unchanged)
        bool depsListed = false;   // T28e (N2): the module list holds more than the tested file
        const std::wstring targetKey = util::NormalizeKey(r.target);
        for (const Event& e : r.events)
            if (e.load && !e.importOk && !util::EqualNoCase(util::NormalizeKey(e.path), targetKey)) {
                depsListed = true;
                break;
            }
        s += ErrorHint(r.loadError, r.mode == L"exe", depsListed,
                       r.childExe.empty() ? std::wstring() : util::BaseName(r.childExe));
        break;
    }
    case Outcome::Timeout:
        s += util::Format(L"RESULT: TIMEOUT - the test process did not finish within %lu s and was terminated.\n",
                          static_cast<unsigned long>((r.timeoutMs + 999) / 1000));
        if (r.sawBegin)
            s += L"  A DllMain (or a TLS callback) is probably blocked; the last module reported below is the most "
                 L"likely culprit.\n";
        else
            s += L"  The test process never reached LoadLibrary.\n";
        if (r.breakRequested)   // T29b
            s += L"  (Break at entry point: the timeout does not count while the test process waits for a debugger, "
                 L"and not at all once a debugger is attached.)\n";
        break;
    case Outcome::Cancelled:
        s += L"RESULT: CANCELLED - the test process was terminated on request.\n";
        if (r.breakRequested && DebuggerWasAttached(r))   // T29b
            s += L"  If a debugger still holds the test process stopped, it ends as soon as the debugger continues or "
                 L"detaches.\n";
        break;
    case Outcome::NoResult:
        if (r.outputOverflow)
            s += L"RESULT: NO RESULT - the test process sent too much output and was terminated.\n";
        else
            s += util::Format(L"RESULT: NO RESULT - the test process ended without reporting (exit code 0x%08lX).\n",
                              static_cast<unsigned long>(r.childExitCode));
        if (r.sawBegin && !r.outputOverflow && r.protocolError.empty())
            s += L"  It probably crashed inside a DllMain while loading.\n";
        if (r.breakRequested && DebuggerWasAttached(r) && !r.outputOverflow)   // T29f (review_T29 S4)
            s += L"  A debugger was attached: it may have ended the test process (e.g. \"Stop Debugging\").\n";
        if (!r.protocolError.empty()) s += L"  Protocol: " + r.protocolError + L"\n";
        break;
    case Outcome::LaunchFailed:
        s += util::Format(L"RESULT: COULD NOT START THE TEST PROCESS - %s failed, error %lu: %s\n",
                          r.launchStep.c_str(), static_cast<unsigned long>(r.launchError),
                          ErrorText(r.launchError).c_str());
        break;
    case Outcome::NotRun:
        s += L"RESULT: not run\n";
        break;
    }
    const auto shadowLine = [](const Shadow& x) {
        return L"  " + x.name + (x.fromImports ? L" (imported by the target)" : L" (in the target's directory)") +
               L": would be " + x.expected + L", the test used " + x.used + L"\n";
    };
    if (HasInaccurateShadow(r)) {   // T33a: API-set forwarders from the system directory get a note further down
        s += L"WARNING: " + ShadowWarning() + L"\n";
        for (const Shadow& x : r.shadowed)
            if (!IsApiSetForwarderShadow(x)) s += shadowLine(x);
    }
    if (!r.failedImport.empty()) s += L"Failed import (DLL): " + r.failedImport + L"\n";
    if (!r.failedSymbol.empty()) {
        s += L"Failed import (function): " + r.failedSymbol;
        if (r.outcome == Outcome::LoadFailed && r.loadError == ERROR_PROC_NOT_FOUND)
            s += L"  (not exported by that DLL)";
        else if (r.outcome == Outcome::LoadFailed && r.loadError == ERROR_MOD_NOT_FOUND)
            s += L"  (exported as a forwarder to a DLL that could not be loaded)";
        s += L"\n";
    }
    const std::wstring last = r.LastLoaded();
    if (r.outcome != Outcome::LaunchFailed)
        s += L"Last module loaded successfully: " + (last.empty() ? std::wstring(L"(none reported)") : last) + L"\n";
    // T28b: on a load failure the line above is only the last successful load notification before the failure (the
    // module that failed may never have been reported, or modules may be mapped by the failure path). Own line, so the
    // line above keeps its format.
    if (r.outcome == Outcome::LoadFailed && !last.empty()) {
        // T28e (review_T28 M1/G1, t28c F1/N2): EXE mode -> neutral (the failing import DLL may well be the last
        // module); DLL mode -> never claim more than the notifications show.
        const std::wstring targetKey = util::NormalizeKey(r.target);
        const bool lastIsTarget = util::EqualNoCase(util::NormalizeKey(last), targetKey);
        size_t newLoads = 0;          // LOAD notifications (module list entries)
        bool targetSeen = false;      // the tested file was reported before 'last'
        for (const Event& e : r.events)
            if (e.load && !e.importOk) {
                ++newLoads;
                if (util::EqualNoCase(util::NormalizeKey(e.path), targetKey)) targetSeen = true;
            }
        const bool dllInit = r.loadError == ERROR_DLL_INIT_FAILED && r.mode != L"exe";
        if (dllInit && lastIsTarget && newLoads == 1)
            s += L"  (the tested file is the only module mapped by the test: its own initialization routine "
                 L"failed; see \"What this means\" above)\n";
        else if (dllInit && lastIsTarget)
            s += L"  (the tested file is mapped last, after its dependencies - the failing initialization routine is "
                 L"the tested file's or that of one of the modules mapped before it; see \"What this means\" above)\n";
        else if (dllInit && targetSeen)
            s += L"  (mapped after the tested file, i.e. loaded by an initialization routine - usually NOT the "
                 L"failing module; see \"What this means\" above)\n";
        else if (dllInit)
            s += L"  (the last module mapped before the failure - not necessarily the module whose initialization "
                 L"failed: all static dependencies are mapped before any initialization routine runs)\n";
        else
            s += L"  (the last successful load notification before the failure - not necessarily the module that "
                 L"failed)\n";
    }
    if (r.childExited)
        s += util::Format(L"Elapsed: %lu ms, test process exit code 0x%08lX\n", static_cast<unsigned long>(r.elapsedMs),
                          static_cast<unsigned long>(r.childExitCode));
    else if (r.outcome != Outcome::LaunchFailed)
        s += util::Format(L"Elapsed: %lu ms\n", static_cast<unsigned long>(r.elapsedMs));

    if (r.outcome != Outcome::LaunchFailed) {
        s += util::Format(L"\nModules loaded during the test, in load order (%u):\n",
                          static_cast<unsigned>(r.LoadCount()));
        unsigned n = 0;
        for (const Event& e : r.events)
            if (e.load && !e.importOk) s += util::Format(L"  %3u. %s\n", ++n, e.path.c_str());
        bool anyImport = false;
        for (const Event& e : r.events)
            if (e.importOk) {
                if (!anyImport) s += L"EXE mapped, then its imports resolved (in import-table order):\n";
                anyImport = true;
                if (e.importName.empty() || util::EqualNoCase(e.importName, util::BaseName(e.path)))
                    s += L"       " + e.path + L"\n";
                else
                    s += L"       " + e.importName + L" -> " + e.path + L"\n";
            }
        bool anyUnload = false;
        for (const Event& e : r.events)
            if (!e.load) {
                if (!anyUnload) s += L"Modules unloaded again (the loader rolls back after a failure):\n";
                anyUnload = true;
                s += L"       " + e.path + L"\n";
            }
        if (r.sawHeader && !r.notifyAvailable)
            s += L"  (LdrRegisterDllNotification is not available: no module list)\n";
        s += L"\nNote: modules that the test process had already loaded before the test (ntdll, kernel32, user32, "
             L"comctl32, ...) are shared and therefore not listed.\n";
        bool apiSetNote = false;   // T33a: shadowed API-set forwarders (not the WARNING above)
        for (const Shadow& x : r.shadowed)
            if (IsApiSetForwarderShadow(x)) {
                if (!apiSetNote) s += L"Note: " + ApiSetShadowNote() + L"\n";
                apiSetNote = true;
                s += shadowLine(x);
            }
        if (r.childArch == L"x86" && util::OsIs64Bit())
            s += L"Note: in the x86 (WOW64) test process the paths under System32 are the files of SysWOW64.\n";
        if (r.sawResult)
            s += L"Note: the result and the module list are reported by the test process, which ran the target's "
                 L"code (DllMain / TLS callbacks); a misbehaving target can influence them.\n";
        if (r.mode == L"exe")
            s += L"Note: EXE imports are emulated DLL by DLL (each DLL is loaded, then its functions are resolved); "
                 L"the real loader maps the whole import graph first and runs DllMain afterwards, so the order of "
                 L"DllMain calls and the first error reported can differ.\n";
        if (!r.usedJob)
            s += L"Note: no job object could be used" +
                 (r.jobError.empty() ? std::wstring() : L" (" + r.jobError + L")") +
                 L": processes started by the target are not cleaned up; only the test process itself is killed.\n";
        else if (r.jobBreakaway)
            s += L"Note: the test process was started outside the caller's job (CREATE_BREAKAWAY_FROM_JOB).\n";
        for (const std::wstring& note : r.protocolNotes) s += L"Note: " + note + L"\n";
    }
    return s;
}

// =====================================================================================================
// parent side: launch + wait
// =====================================================================================================

namespace {

struct HandleGuard {
    HANDLE h = nullptr;
    ~HandleGuard() { Reset(); }
    void Reset() { if (h && h != INVALID_HANDLE_VALUE) ::CloseHandle(h); h = nullptr; }
};

struct AttrListGuard {
    LPPROC_THREAD_ATTRIBUTE_LIST a = nullptr;
    ~AttrListGuard() { if (a) ::DeleteProcThreadAttributeList(a); }
};

enum class DrainStatus {
    Empty,    // nothing (more) to read right now / pipe broken
    Budget,   // kDrainRoundBytes read in this round, there may be more
    Full,     // kMaxOutputBytes reached and the child still sends: overflow
};

// Reads what is available without blocking, at most kDrainRoundBytes per call (so the caller keeps checking the
// cancel event / timeout even if the child writes endlessly) and never more than kMaxOutputBytes in total.
DrainStatus Drain(HANDLE hRead, std::string* out)
{
    DWORD round = 0;
    while (round < kDrainRoundBytes) {
        DWORD avail = 0;
        if (!::PeekNamedPipe(hRead, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) return DrainStatus::Empty;
        const size_t room = kMaxOutputBytes - out->size();
        if (room == 0) return DrainStatus::Full;
        char buf[8192];
        DWORD want = avail < sizeof(buf) ? avail : static_cast<DWORD>(sizeof(buf));
        if (want > room) want = static_cast<DWORD>(room);
        if (want > kDrainRoundBytes - round) want = kDrainRoundBytes - round;
        DWORD n = 0;
        if (!::ReadFile(hRead, buf, want, &n, nullptr) || n == 0) return DrainStatus::Empty;
        out->append(buf, n);
        round += n;
    }
    return DrainStatus::Budget;
}

void KillChild(HANDLE job, HANDLE process, DWORD waitMs = 5000)
{
    // Always both: a job handle that is set does not mean the child is IN the job (it is not yet while the job is
    // being set up, nor after a failed Assign); TerminateProcess on an already ended process fails harmlessly
    // (review T15b suggestion 1).
    if (job) ::TerminateJobObject(job, 0xDEADu);
    ::TerminateProcess(process, 0xDEADu);
    ::WaitForSingleObject(process, waitMs);
}

// Unwinding guard (T15b): if Run leaves through a C++ exception (bad_alloc in append / ParseOutput / Format) while the
// child is still alive, the child is killed. With a job the job handle's KILL_ON_JOB_CLOSE would do that, but without
// a job (usedJob == false: Win7 nested-job fallback) HandleGuard only closes the handle and a suspended or running
// child would stay behind as an orphan. Must be declared after the handle guards it refers to (destroyed first).
struct KillOnUnwind {
    const HandleGuard& job;
    const HandleGuard& proc;
    bool armed = true;
    KillOnUnwind(const HandleGuard& j, const HandleGuard& p) : job(j), proc(p) {}
    ~KillOnUnwind()
    {
        if (armed && proc.h) KillChild(job.h, proc.h);
    }
};

} // namespace

namespace {

// T29b: parent-side view of the break-on-entry records while the child runs (the full decoding is ParseOutput at the
// end). Scans every complete line once; the line / tag split and the record checks (ApplyBreakRecord) are the same as
// in ParseOutput (T29f, review_T29 G1), so both views always agree.
struct BreakScan {
    size_t pos = 0;
    bool first = true;
    bool done = false;   // END seen (or no protocol header: nothing counts)
    BreakRecs b;

    // true if a record was taken
    bool Scan(const std::string& out)
    {
        bool changed = false;
        while (!done) {
            const size_t nl = out.find('\n', pos);
            if (nl == std::string::npos) break;
            const size_t p = pos;
            size_t len = nl - pos;
            pos = nl + 1;
            if (len && out[p + len - 1] == '\r') --len;
            // the tag ends at the first space; only the first 17 bytes are looked at (bounded work per line)
            const void* spc = len ? memchr(out.data() + p, ' ', len < 17 ? len : 17) : nullptr;
            const size_t tagLen = spc ? static_cast<size_t>(static_cast<const char*>(spc) - (out.data() + p)) : len;
            if (tagLen > 16) {   // no tag of interest is that long
                if (first) done = true;
                first = false;
                continue;
            }
            const std::string tag = out.substr(p, tagLen);
            if (first) {
                first = false;
                if (tag != "DW32LOADTEST") done = true;   // ParseOutput rejects the whole stream as well
                continue;
            }
            if (tag == "END") {
                done = true;
            } else if (tag == "BEGIN") {
                b.begin = true;
            } else if (IsBreakTag(tag)) {
                const size_t vlen = len > tagLen ? len - tagLen - 1 : 0;
                const std::wstring val =
                    vlen ? util::Utf8ToWide(out.substr(p + tagLen + 1, vlen < 1100 ? vlen : 1100)) : std::wstring();
                if (ApplyBreakRecord(b, tag, val).empty()) changed = true;
            }
        }
        return changed;
    }
};

// T29i (t29h P1): the parent's own "a debugger is attached" check (the only one that stops the timeout, review_T29 G1),
// tried up to 'tries' times ~25 ms apart; stops early when the child has ended. Used with tries > 1 only right before
// the parent would call the child's (pre-BEGIN) DBGWAIT_END 1 contradicted: a single check can miss a debugger
// (e.g. under CPU load), and a miss there means a kill on timeout or a wrong "did not see it" in the report.
bool ParentSeesDebugger(HANDLE proc, int tries)
{
    for (int i = 0;; ++i) {
        BOOL dbg = FALSE;
        if (::CheckRemoteDebuggerPresent(proc, &dbg) && dbg) return true;
        if (i + 1 >= tries || ::WaitForSingleObject(proc, 25) != WAIT_TIMEOUT) return false;
    }
}

} // namespace

Result Run(const std::wstring& childExe, const std::wstring& target, DWORD timeoutMs, HANDLE hCancel)
{
    return Run(childExe, target, timeoutMs, hCancel, RunOptions());
}

Result Run(const std::wstring& childExe, const std::wstring& target, DWORD timeoutMs, HANDLE hCancel,
           const RunOptions& opt)
{
    Result r;
    r.childExe = childExe;
    r.target = util::FullPath(target);
    if (r.target.empty()) r.target = target;
    r.timeoutMs = timeoutMs;
    const bool brk = opt.breakOnEntry;   // T29b
    if (brk) {
        r.breakRequested = true;
        r.waitDebuggerSec = opt.waitDebuggerSec > kMaxWaitDebuggerSec ? kMaxWaitDebuggerSec : opt.waitDebuggerSec;
        // T29f: the PE headers already tell that no break is possible: no wait for a debugger (LoadTest.h)
        if (!BreakPrecheck(r.target, &r.breakPrecheckCode, &r.breakPrecheckText)) r.waitDebuggerSec = 0;
    }
    auto fail = [&r](const wchar_t* step) {
        r.launchError = ::GetLastError();
        r.launchStep = step;
        r.outcome = Outcome::LaunchFailed;
        return r;
    };

    // Pipe: both ends are created non-inheritable; then only the write end is made inheritable (checked), and only
    // it is put into the child's handle list.
    HandleGuard rd, wr;
    if (!::CreatePipe(&rd.h, &wr.h, nullptr, 1 << 16)) return fail(L"CreatePipe");
    if (!::SetHandleInformation(wr.h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) return fail(L"SetHandleInformation");

    SIZE_T attrSize = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<unsigned char> attrBuf(attrSize ? attrSize : 64);
    AttrListGuard attr;
    {
        LPPROC_THREAD_ATTRIBUTE_LIST a = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
        if (!::InitializeProcThreadAttributeList(a, 1, 0, &attrSize)) return fail(L"InitializeProcThreadAttributeList");
        attr.a = a;
    }
    HANDLE inherit[1] = {wr.h};
    if (!::UpdateProcThreadAttribute(attr.a, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr,
                                     nullptr))
        return fail(L"UpdateProcThreadAttribute");

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = attr.a;
    std::wstring cmd = L"\"" + childExe + L"\" --loadtest \"" + r.target + L"\" h:" +
                       std::to_wstring(static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(wr.h)));
    if (brk) cmd += L" --break-entry " + std::to_wstring(r.waitDebuggerSec);   // T29b (only when on)
    const std::wstring workDir = util::DirName(r.target);

    PROCESS_INFORMATION pi{};
    auto launch = [&](DWORD extraFlags) -> bool {
        std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
        cmdBuf.push_back(L'\0');
        pi = PROCESS_INFORMATION{};
        return ::CreateProcessW(childExe.c_str(), cmdBuf.data(), nullptr, nullptr, TRUE,
                                CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | extraFlags, nullptr,
                                workDir.empty() ? nullptr : workDir.c_str(), &si.StartupInfo, &pi) != FALSE;
    };
    if (!launch(0)) return fail(L"CreateProcess");
    HandleGuard proc, thread, job;
    proc.h = pi.hProcess;
    thread.h = pi.hThread;
    r.childPid = pi.dwProcessId;
    KillOnUnwind killGuard(job, proc);   // disarmed once the child is known to be dead / finished (see below)

    // Kill-on-close job: also takes down anything the target's DllMain may start. Nested jobs need Win8+. On Win7,
    // when we already run inside a job, the assignment fails; if that job allows breakaway, the (still suspended)
    // child is recreated with CREATE_BREAKAWAY_FROM_JOB and assigned again. Without a job the test still runs, only
    // the child itself is killed then (the report says so).
    job.h = ::CreateJobObjectW(nullptr, nullptr);
    if (!job.h) {
        r.jobError = util::Format(L"CreateJobObject failed, error %lu", ::GetLastError());
    } else {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
        if (!::SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &li, sizeof(li))) {
            r.jobError = util::Format(L"SetInformationJobObject failed, error %lu", ::GetLastError());
        } else if (::AssignProcessToJobObject(job.h, proc.h)) {
            r.usedJob = true;
        } else {
            const DWORD assignErr = ::GetLastError();
            // Tell "not in any job" from "in a job that does not allow breakaway" (and from a failed query).
            BOOL inJob = FALSE;
            bool canBreakaway = false;
            std::wstring why;
            if (!::IsProcessInJob(::GetCurrentProcess(), nullptr, &inJob)) {
                why = util::Format(L"IsProcessInJob failed, error %lu", ::GetLastError());
            } else if (!inJob) {
                why = L"this process is not in a job, so nesting is not the reason";
            } else {
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION own{};
                if (!::QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &own, sizeof(own),
                                                 nullptr)) {
                    why = util::Format(L"this process is in a job, but QueryInformationJobObject failed, error %lu",
                                       ::GetLastError());
                } else if (!(own.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_BREAKAWAY_OK)) {
                    why = L"this process is in a job that does not allow breakaway";
                } else {
                    canBreakaway = true;
                }
            }
            if (!canBreakaway) {
                r.jobError = util::Format(L"AssignProcessToJobObject failed, error %lu; ",
                                          static_cast<unsigned long>(assignErr)) + why;
            } else {
                ::TerminateProcess(proc.h, 0xDEADu);   // suspended: no target code has run
                ::WaitForSingleObject(proc.h, 5000);
                proc.Reset();
                thread.Reset();
                if (!launch(CREATE_BREAKAWAY_FROM_JOB)) return fail(L"CreateProcess (CREATE_BREAKAWAY_FROM_JOB)");
                proc.h = pi.hProcess;
                thread.h = pi.hThread;
                r.childPid = pi.dwProcessId;
                r.jobBreakaway = true;
                if (::AssignProcessToJobObject(job.h, proc.h))
                    r.usedJob = true;
                else
                    r.jobError = util::Format(L"AssignProcessToJobObject failed after breakaway, error %lu",
                                              ::GetLastError());
            }
        }
        if (!r.usedJob) job.Reset();
    }
    wr.Reset();   // the child owns the only write end now
    if (attr.a) {
        ::DeleteProcThreadAttributeList(attr.a);
        attr.a = nullptr;
    }

    const DWORD startTick = ::GetTickCount();
    if (::ResumeThread(thread.h) == static_cast<DWORD>(-1)) {
        const DWORD e = ::GetLastError();
        KillChild(job.h, proc.h);
        killGuard.armed = false;
        ::SetLastError(e);
        return fail(L"ResumeThread");
    }
    thread.Reset();

    // Wait loop. Everything the child sends is untrusted (it runs target code): reads are bounded per round and in
    // total (Drain); after kDrainRoundBytes the wait slice is 0 so cancel / timeout are still checked every round.
    std::string out;
    HANDLE waits[2] = {proc.h, hCancel};
    const DWORD nWaits = hCancel ? 2 : 1;
    bool kill = false;
    // T29b: with break on entry the timeout runs from 'countFrom' only while 'counting' (see LoadTest.h). Without it
    // both stay at their initial values (startTick, true): the loop is the same as before.
    DWORD countFrom = startTick;
    bool counting = true;
    bool waiting = false;
    DWORD waitStart = 0;
    BreakScan scan;
    BreakProgress prog;
    const auto report = [&]() {
        if (brk && opt.onProgress) opt.onProgress(opt.progressCtx, prog);
    };
    if (brk) {
        prog.childPid = r.childPid;
        prog.waitSeconds = r.waitDebuggerSec;
        prog.skipCode = r.breakPrecheckCode;   // T29f: known before the launch (the GUI shows it at once)
        prog.skipText = r.breakPrecheckText;
        report();
    }
    for (;;) {
        const DrainStatus ds = Drain(rd.h, &out);
        if (ds == DrainStatus::Full) {
            r.outputOverflow = true;
            r.outcome = Outcome::NoResult;
            kill = true;
            break;
        }
        if (brk) {
            const DWORD now = ::GetTickCount();
            const bool sawWait = scan.b.sawWaitDbg, sawWaitEnd = scan.b.sawWaitEnd, sawArmed = scan.b.armed,
                       sawSkip = !scan.b.skipCode.empty();
            bool changed = scan.Scan(out);
            if (!sawWait && scan.b.sawWaitDbg && !prog.waitEnded) {
                waiting = true;
                waitStart = now;
                prog.waitingForDebugger = true;
                prog.waitStartTick = now;
            }
            const bool newWaitEnd = !sawWaitEnd && scan.b.sawWaitEnd;
            if (newWaitEnd && !prog.waitEnded) {
                waiting = false;
                prog.waitingForDebugger = false;
                prog.waitEnded = true;
                countFrom = now;   // the full timeout from the end of the wait (stopped below if a debugger is seen)
            }
            if (waiting && now - waitStart >= r.waitDebuggerSec * 1000u + kWaitGraceMs) {
                // the child should have ended its wait by now: count again (it may be stuck before DBGWAIT_END)
                waiting = false;
                prog.waitingForDebugger = false;
                prog.waitEnded = true;
                countFrom = now;
                changed = true;
            }
            if (!sawArmed && scan.b.armed) {
                prog.armed = true;
                prog.int3Address = scan.b.int3;
                prog.originalEntry = scan.b.entry;
            }
            if (!sawSkip && !scan.b.skipCode.empty()) {
                prog.skipCode = scan.b.skipCode;
                prog.skipText = scan.b.skipText;
            }
            // T29f (review_T29 G1): "attached" is only what the parent sees itself; DBGWAIT_END 1 is the child's claim
            if (!r.debuggerSeenByParent && ParentSeesDebugger(proc.h, 1)) {
                r.debuggerSeenByParent = true;
                prog.debuggerAttached = true;
                changed = true;
            }
            counting = !waiting && !r.debuggerSeenByParent;
            if (prog.timeoutCounting != counting) {
                prog.timeoutCounting = counting;
                changed = true;
            }
            if (changed) report();
        }
        const DWORD el = ::GetTickCount() - countFrom;
        if (counting && el >= timeoutMs) {
            // The child may have written RESULT/END and exited right at the deadline: look before judging, so that
            // it takes the normal path (final drain + parse) instead of being reported as a timeout.
            if (::WaitForSingleObject(proc.h, 0) == WAIT_OBJECT_0) break;
            // T29i (t29h P1): the child claimed a debugger before BEGIN, but the parent has not seen one yet: look
            // again for a moment before the kill (the parent's own check; the claim alone never stops the timeout)
            if (brk && scan.b.attached && !r.debuggerSeenByParent && ParentSeesDebugger(proc.h, 10)) {
                r.debuggerSeenByParent = true;
                prog.debuggerAttached = true;
                counting = false;
                prog.timeoutCounting = false;
                report();
                continue;
            }
            if (::WaitForSingleObject(proc.h, 0) == WAIT_OBJECT_0) break;   // T29i: it may have ended meanwhile
            r.outcome = Outcome::Timeout;
            kill = true;
            break;
        }
        DWORD slice = (counting && timeoutMs - el < 50) ? timeoutMs - el : 50;
        if (ds == DrainStatus::Budget) slice = 0;
        const DWORD w = ::WaitForMultipleObjects(nWaits, waits, FALSE, slice);
        if (w == WAIT_OBJECT_0) break;
        if (w == WAIT_OBJECT_0 + 1) {
            r.outcome = Outcome::Cancelled;
            kill = true;
            break;
        }
        if (w == WAIT_FAILED) {
            r.outcome = Outcome::NoResult;
            r.protocolError = util::Format(L"wait failed, error %lu", ::GetLastError());
            kill = true;
            break;
        }
    }
    // T29b: a test process that a debugger holds stopped (e.g. at the break) cannot finish exiting before the debugger
    // continues or detaches; it is terminated all the same, but Run does not wait the full 5 s for that.
    // T29f: the child claimed a debugger (DBGWAIT_END 1) but the parent never saw one while the child kept running
    // until it was killed (timeout / cancel). A child that ended by itself may simply have been faster than the
    // parent's ~50 ms check (a debugger that continues at once; during process exit the check already says "no"), so
    // its pre-BEGIN claim is not contradicted then.
    // T29i (t29h P1): on cancel the parent looks again for a moment first (a timeout already did, see above), so a
    // debugger that a single check missed is not reported as "not seen". Only the parent's own check counts.
    if (brk && kill && scan.b.attached && !r.debuggerSeenByParent &&
        (r.outcome == Outcome::Timeout || r.outcome == Outcome::Cancelled)) {
        if (r.outcome == Outcome::Cancelled && ParentSeesDebugger(proc.h, 4)) {
            r.debuggerSeenByParent = true;
            prog.debuggerAttached = true;
        } else {
            r.debuggerUnconfirmed = true;
        }
    }
    if (kill) KillChild(job.h, proc.h, (brk && (r.debuggerSeenByParent || scan.b.attached)) ? 500 : 5000);
    killGuard.armed = false;   // the child has ended (exited by itself or killed above)
    // Final drain: what the child wrote before it ended is at most one pipe buffer, but a process that got hold of
    // the write end (without a job) could keep writing: bounded by kMaxOutputBytes and by time.
    const DWORD drainStart = ::GetTickCount();
    while (!r.outputOverflow) {
        const DrainStatus ds = Drain(rd.h, &out);
        if (ds == DrainStatus::Full) r.outputOverflow = true;
        if (ds != DrainStatus::Budget || ::GetTickCount() - drainStart > 1000) break;
    }
    DWORD code = STILL_ACTIVE;
    if (::GetExitCodeProcess(proc.h, &code) && code != STILL_ACTIVE) {
        r.childExited = true;
        r.childExitCode = code;
        // Timeout was decided, but the child ended by itself between the check at the deadline and the kill (its exit
        // code is not the one KillChild sets): it was not killed while running, so judge it by what it reported
        // (review T15b suggestion 2).
        if (r.outcome == Outcome::Timeout && code != 0xDEADu) r.outcome = Outcome::NotRun;
    }
    job.Reset();   // KILL_ON_JOB_CLOSE: nothing started by the test survives
    r.elapsedMs = ::GetTickCount() - startTick;
    r.outputBytes = out.size();

    ParseOutput(out, &r);
    // T33f (review_T33 G1): the parent reads the target-side copies of shadowed API-set names itself (the child's
    // records only name them; a protocol field could be forged by the tested code after BEGIN)
    // T33i (N1): only files in the target's directory, at most kMaxShadowFileChecks, none after a cancel
    ClassifyShadows(&r, r.target, hCancel);
    if (r.outputOverflow) {
        r.outcome = Outcome::NoResult;
        r.protocolError = util::Format(L"output too large (more than %llu bytes); the test process was terminated",
                                       static_cast<unsigned long long>(kMaxOutputBytes));
    }
    if (r.outcome == Outcome::NotRun) {
        if (r.sawResult && r.protocolError.empty()) r.outcome = r.loadOk ? Outcome::Loaded : Outcome::LoadFailed;
        else r.outcome = Outcome::NoResult;
    }
    if (brk) {   // T29b: last progress call
        if (!r.breakArmed && r.breakSkipCode.empty() && !r.breakPrecheckCode.empty()) {   // T29f: the parent's reason
            r.breakSkipCode = r.breakPrecheckCode;
            r.breakSkipText = r.breakPrecheckText;
        }
        if (r.breakArmed && !prog.armed) {
            prog.armed = true;
            prog.int3Address = r.breakInt3;
            prog.originalEntry = r.breakEntry;
        }
        if (prog.skipCode.empty() && !r.breakSkipCode.empty()) {
            prog.skipCode = r.breakSkipCode;
            prog.skipText = r.breakSkipText;
        }
        prog.waitingForDebugger = false;
        prog.finished = true;
        report();
    }
    return r;
}

// =====================================================================================================
// child side
// =====================================================================================================

namespace {

// Own declarations of the ntdll notification types (winternl.h is not needed for this).
struct DwUnicodeString {
    USHORT Length;          // bytes
    USHORT MaximumLength;
    PWSTR Buffer;
};
struct DwDllNotificationData {   // LDR_DLL_LOADED/UNLOADED_NOTIFICATION_DATA (identical layouts)
    ULONG Flags;
    const DwUnicodeString* FullDllName;
    const DwUnicodeString* BaseDllName;
    PVOID DllBase;
    ULONG SizeOfImage;
};
typedef VOID(CALLBACK* DwDllNotificationFn)(ULONG reason, const DwDllNotificationData* data, PVOID ctx);
typedef LONG(NTAPI* DwLdrRegisterDllNotification)(ULONG flags, DwDllNotificationFn fn, PVOID ctx, PVOID* cookie);
constexpr ULONG kReasonLoaded = 1;
constexpr ULONG kReasonUnloaded = 2;

struct ChildPipe {
    HANDLE h = nullptr;
    CRITICAL_SECTION cs;
};
ChildPipe g_pipe;

void WriteRaw(const std::string& line)
{
    ::EnterCriticalSection(&g_pipe.cs);
    const char* p = line.data();
    DWORD left = static_cast<DWORD>(line.size());
    while (left) {
        DWORD n = 0;
        if (!::WriteFile(g_pipe.h, p, left, &n, nullptr) || n == 0) break;   // parent gone: nothing to do
        p += n;
        left -= n;
    }
    ::LeaveCriticalSection(&g_pipe.cs);
}

void WriteRecord(const char* tag, const std::wstring& value)
{
    std::string line(tag);
    if (!value.empty()) {
        std::string v = util::WideToUtf8(value);
        for (char& c : v)
            if (c == '\n' || c == '\r') c = ' ';   // keep one record per line, whatever the value
        line += ' ';
        line += v;
    }
    line += '\n';
    WriteRaw(line);
}

void BreakOnLoaded(const DwDllNotificationData* data);   // T29b, below

// Runs under the loader lock: only kernel32 calls and heap allocations, no loading.
VOID CALLBACK OnDllNotification(ULONG reason, const DwDllNotificationData* data, PVOID)
{
    if (!data) return;
    const DwUnicodeString* name = data->FullDllName ? data->FullDllName : data->BaseDllName;
    std::wstring path;
    if (name && name->Buffer) path.assign(name->Buffer, name->Length / sizeof(wchar_t));
    if (reason == kReasonLoaded) {
        WriteRecord("LOAD", path);
        BreakOnLoaded(data);   // T29b: nothing unless the break option is on
    }
    else if (reason == kReasonUnloaded) WriteRecord("UNLOAD", path);
}

bool InImage(DWORD rva, size_t size, DWORD imageSize)
{
    return rva != 0 && rva < imageSize && size <= imageSize - rva;
}

std::string ImageStr(const unsigned char* base, DWORD rva, DWORD imageSize)
{
    if (rva == 0 || rva >= imageSize) return std::string();
    size_t len = 0;
    const char* p = reinterpret_cast<const char*>(base + rva);
    if (!util::SafeStrLenA(p, imageSize - rva, &len)) return std::string();
    return std::string(p, len);
}

std::wstring ModulePath(HMODULE h, const std::wstring& fallback)
{
    wchar_t buf[1024] = {};
    const DWORD n = ::GetModuleFileNameW(h, buf, _countof(buf));
    return (n && n < _countof(buf)) ? std::wstring(buf, n) : fallback;
}

// EXE targets: since Windows 8 LoadLibrary maps an EXE but does not resolve its imports (Windows 7 does). To report
// what the process loader would report, walk the mapped image's import directory in the child and load each import
// (plain search order, with the target directory added by SetDllDirectoryW) and resolve each imported function.
// The target's entry point is never called. Returns 0 or the first Win32 error.
// Deviations from the real loader (also stated in the report): imports are processed DLL by DLL (LoadLibrary, which
// already runs that DLL's DllMain, then its functions are resolved), whereas the loader maps and snaps the whole
// import graph first and runs the DllMains afterwards; so the first error found and the DllMain order can differ
// for a target with several broken imports. A descriptor without a readable name gives ERROR_BAD_EXE_FORMAT.
DWORD EmulateExeImports(HMODULE hmod)
{
    const unsigned char* base = reinterpret_cast<const unsigned char*>(reinterpret_cast<ULONG_PTR>(hmod) & ~ULONG_PTR(3));
    const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const IMAGE_NT_HEADERS* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const DWORD imageSize = nt->OptionalHeader.SizeOfImage;
    if (nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT) return 0;
    const IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dir.VirtualAddress == 0 || dir.Size == 0) return 0;

    for (DWORD off = dir.VirtualAddress;; off += sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
        if (!InImage(off, sizeof(IMAGE_IMPORT_DESCRIPTOR), imageSize)) return 0;
        const IMAGE_IMPORT_DESCRIPTOR* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + off);
        if (d->Name == 0 && d->FirstThunk == 0) return 0;
        const std::string dllA = ImageStr(base, d->Name, imageSize);
        if (dllA.empty()) {
            // The real loader refuses such an image (STATUS_INVALID_IMAGE_FORMAT): report it, do not skip it.
            WriteRecord("IMPORT_FAIL", util::Format(L"(import descriptor at RVA 0x%lX has no readable DLL name)",
                                                    static_cast<unsigned long>(off)));
            return ERROR_BAD_EXE_FORMAT;
        }
        const std::wstring dll = util::AcpToWide(dllA);
        // Search order here: the child exe's directory first (the application directory of THIS process), then the
        // SetDllDirectoryW directory (= the target's directory), then system dirs and PATH. A real start of the
        // target searches the target's directory first. This is equivalent as long as no DLLs sit next to the
        // Dependencies exe (true for the release layout; SHADOWED covers DLLs the host had already loaded).
        HMODULE h = ::LoadLibraryW(dll.c_str());
        if (!h) {
            const DWORD e = ::GetLastError();
            WriteRecord("IMPORT_FAIL", dll);
            return e ? e : ERROR_MOD_NOT_FOUND;
        }
        // Prefer the unbound lookup table; an IAT entry that is already an address (bound / snapped by an older
        // loader) is not an RVA inside the image and is skipped.
        const DWORD thunkRva = d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk;
        for (DWORD t = thunkRva;; t += sizeof(IMAGE_THUNK_DATA)) {
            if (!InImage(t, sizeof(IMAGE_THUNK_DATA), imageSize)) break;
            const IMAGE_THUNK_DATA* th = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + t);
            const ULONG_PTR v = static_cast<ULONG_PTR>(th->u1.AddressOfData);
            if (v == 0) break;
            std::wstring sym;
            FARPROC fp = nullptr;
            if (IMAGE_SNAP_BY_ORDINAL(th->u1.Ordinal)) {
                const WORD ord = static_cast<WORD>(IMAGE_ORDINAL(th->u1.Ordinal));
                fp = ::GetProcAddress(h, MAKEINTRESOURCEA(ord));
                sym = util::Format(L"#%u", static_cast<unsigned>(ord));
            } else {
                if (v >= imageSize) continue;   // already an address
                const std::string name = ImageStr(base, static_cast<DWORD>(v) + 2, imageSize);   // skip Hint
                if (name.empty()) continue;
                fp = ::GetProcAddress(h, name.c_str());
                sym = util::AcpToWide(name);
            }
            if (!fp) {
                const DWORD e = ::GetLastError();
                WriteRecord("SYMBOL_FAIL", dll + L"!" + sym);
                return e ? e : ERROR_PROC_NOT_FOUND;
            }
        }
        WriteRecord("IMPORT_OK", ModulePath(h, dll) + L"\t" + dll);
    }
}

HANDLE OpenResultPipe(const std::wstring& arg)
{
    if (arg.size() > 2 && (arg[0] == L'h' || arg[0] == L'H') && arg[1] == L':') {
        wchar_t* end = nullptr;
        const unsigned long long v = wcstoull(arg.c_str() + 2, &end, 10);
        if (!end || *end != L'\0' || v == 0) return nullptr;
        HANDLE h = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(v));
        if (::GetFileType(h) != FILE_TYPE_PIPE) return nullptr;
        // Not inherited any further: whatever the target's DllMain starts cannot keep the parent's pipe open.
        ::SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0);
        return h;
    }
    if (util::StartsWithNoCase(arg, L"\\\\.\\pipe\\")) {
        HANDLE h = ::CreateFileW(arg.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        return h == INVALID_HANDLE_VALUE ? nullptr : h;
    }
    return nullptr;
}

// ---- S4: same-name DLLs hidden by modules the test process had loaded before the test ----

struct PreModule {
    std::wstring name;   // base name as the loader knows it
    std::wstring path;
};

// Modules of this process (except the exe itself), taken before anything of the target is loaded. Toolhelp is in
// kernel32 (no new DLL). ERROR_BAD_LENGTH = the module list changed during the snapshot: retried.
std::vector<PreModule> SnapshotModules()
{
    std::vector<PreModule> mods;
    HANDLE snap = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 5 && snap == INVALID_HANDLE_VALUE; ++i) {
        snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
        if (snap == INVALID_HANDLE_VALUE && ::GetLastError() != ERROR_BAD_LENGTH) break;
    }
    if (snap == INVALID_HANDLE_VALUE) return mods;
    const HMODULE self = ::GetModuleHandleW(nullptr);
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    for (BOOL ok = ::Module32FirstW(snap, &me); ok; ok = ::Module32NextW(snap, &me)) {
        if (me.hModule == self) continue;
        mods.push_back(PreModule{me.szModule, me.szExePath});
    }
    ::CloseHandle(snap);
    return mods;
}

struct FileId {
    bool ok = false;
    DWORD volume = 0, high = 0, low = 0;
};

FileId GetFileId(const std::wstring& path)
{
    FileId id;
    HANDLE h = ::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return id;
    BY_HANDLE_FILE_INFORMATION fi{};
    if (::GetFileInformationByHandle(h, &fi)) {
        id.ok = true;
        id.volume = fi.dwVolumeSerialNumber;
        id.high = fi.nFileIndexHigh;
        id.low = fi.nFileIndexLow;
    }
    ::CloseHandle(h);
    return id;
}

// Same file? File identity (volume serial + file index) handles hard links and the WOW64 System32 -> SysWOW64
// redirection (both paths are opened in this process' view); falls back to comparing the full paths.
bool SameFile(const std::wstring& a, const std::wstring& b)
{
    const FileId x = GetFileId(a), y = GetFileId(b);
    if (x.ok && y.ok) return x.volume == y.volume && x.high == y.high && x.low == y.low;
    return util::EqualNoCase(util::NormalizeKey(a), util::NormalizeKey(b));
}

// Names in the import directory of a mapped image (base = image base, no low tag bits). Bounded.
std::vector<std::wstring> ImportedDllNames(const unsigned char* base)
{
    std::vector<std::wstring> names;
    const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x10000) return names;
    const IMAGE_NT_HEADERS* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR_MAGIC) return names;
    const DWORD imageSize = nt->OptionalHeader.SizeOfImage;
    if (nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT) return names;
    const IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dir.VirtualAddress == 0 || dir.Size == 0) return names;
    for (DWORD off = dir.VirtualAddress, n = 0; n < 4096; off += sizeof(IMAGE_IMPORT_DESCRIPTOR), ++n) {
        if (!InImage(off, sizeof(IMAGE_IMPORT_DESCRIPTOR), imageSize)) break;
        const IMAGE_IMPORT_DESCRIPTOR* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + off);
        if (d->Name == 0 && d->FirstThunk == 0) break;
        std::wstring name = util::AcpToWide(ImageStr(base, d->Name, imageSize));
        if (name.empty()) continue;
        if (name.find(L'.') == std::wstring::npos) name += L".dll";   // the loader appends ".dll" as well
        names.push_back(name);
    }
    return names;
}

// Writes SHADOWED records. 'dir' check: a pre-loaded module whose name also exists in the target's directory.
// 'import' check: a pre-loaded module the target imports by name. In both cases the file a normal start of the
// target would use (KnownDLL -> system dir; else the target's directory; else system dir / Windows dir) is compared
// with the file the test process has loaded. The target image is mapped as an image resource only (no code runs,
// no imports, no loader notification) to read its import names; this happens before BEGIN.
void ReportShadowed(const std::wstring& target, bool isDll)
{
    (void)isDll;   // same search order for both: LOAD_WITH_ALTERED_SEARCH_PATH starts in the target's directory
    const std::vector<PreModule> mods = SnapshotModules();
    if (mods.empty()) return;
    const std::wstring targetDir = util::DirName(target);
    std::vector<std::wstring> written;

    auto check = [&](const PreModule& m, bool fromImports) {
        if (written.size() >= kMaxShadowed) return;
        for (const std::wstring& w : written)
            if (util::EqualNoCase(w, m.name)) return;
        const std::wstring inDir = targetDir.empty() ? std::wstring() : util::Combine(targetDir, m.name);
        const bool hasInDir = !inDir.empty() && util::FileExists(inDir) && !SameFile(inDir, target);
        if (!fromImports && !hasInDir) return;
        std::wstring expected;
        bool expectedInSystem = false;
        if (knowndlls::IsKnownDll(m.name, util::SelfMachine())) {
            expected = util::Combine(util::System32Dir(), m.name);
            expectedInSystem = true;
        } else if (hasInDir) {
            expected = inDir;
        } else {
            for (const std::wstring& d : {util::System32Dir(), util::WindowsDir()}) {
                const std::wstring c = util::Combine(d, m.name);
                if (util::FileExists(c)) {
                    expected = c;
                    expectedInSystem = true;
                    break;
                }
            }
        }
        if (expected.empty() || SameFile(expected, m.path)) return;
        // A side-by-side copy (comctl32 v6 from WinSxS) instead of the system dir copy depends on activation
        // contexts / manifests, not on shadowing: a documented caveat of its own, not reported here.
        if (fromImports && expectedInSystem && util::NormalizeKey(m.path).find(L"\\winsxs\\") != std::wstring::npos)
            return;
        written.push_back(m.name);
        WriteRecord("SHADOWED", m.name + L"\t" + expected + L"\t" + m.path + (fromImports ? L"\timport" : L"\tdir"));
    };

    for (const PreModule& m : mods) check(m, false);

    // Import names: map the target as an image resource (no code, no imports, works for DLL and EXE).
    HMODULE res = ::LoadLibraryExW(target.c_str(), nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE);
    if (!res) return;
    const unsigned char* base =
        reinterpret_cast<const unsigned char*>(reinterpret_cast<ULONG_PTR>(res) & ~ULONG_PTR(3));
    const std::vector<std::wstring> imports = ImportedDllNames(base);
    ::FreeLibrary(res);
    for (const std::wstring& imp : imports)
        for (const PreModule& m : mods)
            if (util::EqualNoCase(m.name, imp)) {
                check(m, true);
                break;
            }
}

// ---- T29b: break at the tested DLL's entry point (scheme A of internal design notes) ----
// In the LOADED notification of the tested DLL (loader lock held, before its TLS callbacks / entry point run) the
// EntryPoint of its LDR_DATA_TABLE_ENTRY is redirected to a private stub:
//   x64: cmp edx,1 / jne +8 / lock inc dword [rip+counter] / int3 / jmp qword [rip+0] / dq <original entry>
//   x86: cmp dword [esp+8],1 / jne +8 / lock inc dword [counter] / int3 / jmp <original entry>
// Page 0 of the stub allocation holds the code (RW while written, then RX - an ordinary executable page, so it is a
// valid CFG call target; never PAGE_TARGETS_INVALID), page 1 the hit counter (RW). Nothing is ever freed (DETACH and
// THREAD_ATTACH calls still go through the stub; the child ends with TerminateProcess). The tested image's code and the
// file on disk are never changed. Every check failure leaves everything untouched and only writes BREAK_SKIP.
// The LDR_DATA_TABLE_ENTRY / PEB offsets are undocumented but unchanged since Windows 7 (RESULT.md "Offsets"); the
// cross-checks (DllBase, EntryPoint == DllBase + AddressOfEntryPoint) turn a layout change into a skip.

#ifdef _WIN64
constexpr size_t kOffPebLdr = 0x18, kOffLdrInLoadOrder = 0x10, kOffEntryDllBase = 0x30, kOffEntryEntryPoint = 0x38,
                 kOffEntryFlags = 0x68;
#else
constexpr size_t kOffPebLdr = 0x0C, kOffLdrInLoadOrder = 0x0C, kOffEntryDllBase = 0x18, kOffEntryEntryPoint = 0x1C,
                 kOffEntryFlags = 0x34;
#endif
constexpr ULONG kLdrProcessAttachCalled = 0x00080000;
constexpr DWORD kStatusWx86Breakpoint = 0x4000001F;   // a 64-bit debugger's view of a WOW64 int3
typedef LONG(NTAPI* DwLdrFindEntryForAddress)(PVOID address, PVOID* entry);

struct BreakState {
    std::wstring target, targetLong;        // full path, and its long form when that differs ("" otherwise)
    std::wstring baseName, baseNameLong;
    FileId targetId;
    unsigned char* stub = nullptr;          // page 0: code, page 1: counter
    DWORD pageSize = 0;
    volatile LONG* hits = nullptr;          // incremented by the stub before the int3
    unsigned char* volatile int3 = nullptr; // set (before the entry point is redirected) once armed
    volatile LONG matched = 0;              // the LOADED notification of the target was handled (once)
    volatile LONG armed = 0;
    volatile LONG vehHits = 0;
    volatile LONG sameNameSeen = 0;         // a LOADED notification with the target's base name was not identified
    DwLdrFindEntryForAddress find = nullptr;
};
BreakState* g_brk = nullptr;   // allocated by ChildMain only when the option is on (no static object in the GUI)

void BreakSkip(const wchar_t* code, const std::wstring& text)
{
    WriteRecord("BREAK_SKIP", std::wstring(code) + L"\t" + text);
}

bool SameUs(const DwUnicodeString* us, const std::wstring& s)
{
    if (!us || !us->Buffer || s.empty() || us->Length / sizeof(wchar_t) != s.size()) return false;
    return ::CompareStringOrdinal(us->Buffer, static_cast<int>(s.size()), s.c_str(), static_cast<int>(s.size()), TRUE) ==
           CSTR_EQUAL;
}

// The tested file? Full path (case-insensitive), else - same base name, other path form (8.3, SUBST, \\?\ ...) - the
// file identity (CreateFile + GetFileInformationByHandle: allowed under the loader lock, no module is loaded).
bool IsBreakTarget(BreakState& b, const DwDllNotificationData* d)
{
    if (SameUs(d->FullDllName, b.target) || SameUs(d->FullDllName, b.targetLong)) return true;
    if (!SameUs(d->BaseDllName, b.baseName) && !SameUs(d->BaseDllName, b.baseNameLong)) return false;
    // T29f (review_T29 S2): same base name, other path - from here on a failed identification is "not-matched"
    bool same = false;
    if (b.targetId.ok && d->FullDllName && d->FullDllName->Buffer) {
        const FileId id = GetFileId(std::wstring(d->FullDllName->Buffer, d->FullDllName->Length / sizeof(wchar_t)));
        same = id.ok && id.volume == b.targetId.volume && id.high == b.targetId.high && id.low == b.targetId.low;
    }
    if (!same) b.sameNameSeen = 1;
    return same;
}

template <typename T> T& LdrField(unsigned char* entry, size_t off) { return *reinterpret_cast<T*>(entry + off); }

// LDR_DATA_TABLE_ENTRY of the module at 'base': LdrFindEntryForAddress, else a walk of PEB->Ldr->InLoadOrderModuleList.
unsigned char* FindLdrEntry(const BreakState& b, void* base)
{
    PVOID e = nullptr;
    if (b.find && b.find(base, &e) >= 0 && e) return static_cast<unsigned char*>(e);
#ifdef _WIN64
    unsigned char* peb = reinterpret_cast<unsigned char*>(__readgsqword(0x60));
#else
    unsigned char* peb = reinterpret_cast<unsigned char*>(static_cast<ULONG_PTR>(__readfsdword(0x30)));
#endif
    unsigned char* ldr = peb ? *reinterpret_cast<unsigned char**>(peb + kOffPebLdr) : nullptr;
    if (!ldr) return nullptr;
    LIST_ENTRY* head = reinterpret_cast<LIST_ENTRY*>(ldr + kOffLdrInLoadOrder);
    int n = 0;
    for (LIST_ENTRY* x = head->Flink; x && x != head && n < 65536; x = x->Flink, ++n)
        if (LdrField<PVOID>(reinterpret_cast<unsigned char*>(x), kOffEntryDllBase) == base)
            return reinterpret_cast<unsigned char*>(x);
    return nullptr;
}

// Called from OnDllNotification (LOADED, loader lock held) until the tested file was seen once.
void TryArmBreak(BreakState& b, const DwDllNotificationData* d)
{
    if (!IsBreakTarget(b, d)) return;
    if (::InterlockedCompareExchange(&b.matched, 1, 0) != 0) return;
    unsigned char* base = static_cast<unsigned char*>(d->DllBase);
    const ULONG size = d->SizeOfImage;
    if (!base || size < sizeof(IMAGE_DOS_HEADER) + sizeof(IMAGE_NT_HEADERS)) {
        BreakSkip(L"bad-image", L"the load notification carries no image base / size");
        return;
    }
    const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        static_cast<ULONG>(dos->e_lfanew) > size - sizeof(IMAGE_NT_HEADERS)) {
        BreakSkip(L"bad-image", L"the mapped image has no valid DOS header");
        return;
    }
    const IMAGE_NT_HEADERS* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        BreakSkip(L"bad-image", L"the mapped image has no valid PE header");
        return;
    }
    if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR_MAGIC || nt->FileHeader.Machine != util::SelfMachine()) {
        BreakSkip(L"bitness", L"the mapped image does not have the test process' bitness");
        return;
    }
    const DWORD aoep = nt->OptionalHeader.AddressOfEntryPoint;
    if (aoep == 0) {
        BreakSkip(L"no-entry-point", kSkipNoEntryText);
        return;
    }
    unsigned char* e = FindLdrEntry(b, base);
    if (!e || LdrField<PVOID>(e, kOffEntryDllBase) != base) {
        BreakSkip(L"ldr-entry", L"the loader's module entry of the tested DLL was not found (unknown Windows version?)");
        return;
    }
    const ULONG_PTR entry = LdrField<ULONG_PTR>(e, kOffEntryEntryPoint);
    const ULONG_PTR expected = reinterpret_cast<ULONG_PTR>(base) + aoep;
    const bool cor = nt->OptionalHeader.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR &&
                     nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR].VirtualAddress != 0;
    if (entry == 0 && cor) {
        BreakSkip(L"il-only", kSkipIlOnlyText);
        return;
    }
    if (entry != expected || aoep >= size) {
        BreakSkip(L"entry-mismatch",
                  util::Format(L"the loader's entry point 0x%llX is not the image's entry point 0x%llX (nothing changed)",
                               static_cast<unsigned long long>(entry), static_cast<unsigned long long>(expected)));
        return;
    }
    if (LdrField<ULONG>(e, kOffEntryFlags) & kLdrProcessAttachCalled) {
        BreakSkip(L"attach-called", L"the loader has already called the entry point of the tested DLL");
        return;
    }

    // stub (the page is RW since ChildMain allocated it)
    unsigned char* p = b.stub;
    unsigned char* i3 = nullptr;
#ifdef _WIN64
    const unsigned char head[] = {0x83, 0xFA, 0x01, 0x75, 0x08, 0xF0, 0xFF, 0x05};   // cmp edx,1 / jne +8 / lock inc [rip+]
    memcpy(p, head, sizeof(head));
    const LONG disp = static_cast<LONG>(b.pageSize) - 12;   // counter (page 1) relative to the end of the lock inc
    memcpy(p + 8, &disp, 4);
    i3 = p + 12;
    const unsigned char tail[] = {0xCC, 0xFF, 0x25, 0, 0, 0, 0};   // int3 / jmp qword [rip+0]
    memcpy(p + 12, tail, sizeof(tail));
    memcpy(p + 19, &entry, 8);
#else
    const unsigned char head[] = {0x83, 0x7C, 0x24, 0x08, 0x01, 0x75, 0x08, 0xF0, 0xFF, 0x05};   // cmp [esp+8],1 / jne +8 / lock inc [abs]
    memcpy(p, head, sizeof(head));
    const DWORD counter = static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(b.hits));
    memcpy(p + 10, &counter, 4);
    i3 = p + 14;
    p[14] = 0xCC;   // int3
    p[15] = 0xE9;   // jmp rel32
    const DWORD rel = static_cast<DWORD>(entry - reinterpret_cast<ULONG_PTR>(p + 20));
    memcpy(p + 16, &rel, 4);
#endif
    DWORD old = 0;
    if (!::VirtualProtect(b.stub, b.pageSize, PAGE_EXECUTE_READ, &old)) {
        BreakSkip(L"protect", util::Format(L"the stub could not be made executable (VirtualProtect error %lu; dynamic "
                                           L"code not allowed?)", ::GetLastError()));
        return;
    }
    ::FlushInstructionCache(::GetCurrentProcess(), b.stub, b.pageSize);
    b.int3 = i3;   // the VEH knows the address before the loader can call the stub
    ::InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(e + kOffEntryEntryPoint), b.stub);
    ::InterlockedExchange(&b.armed, 1);
    WriteRecord("BREAK_ARMED", util::Format(L"%llX %llX", static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(i3)),
                                            static_cast<unsigned long long>(entry)));
    const std::wstring ods = util::Format(
        L"DW32LOADTEST BREAK_ARMED int3=0x%llX entry=0x%llX pid=%lu\n"
        L"Dependencies Load Test: the test process stops at an int3 right before the entry point (DllMain / "
        L"_DllMainCRTStartup) of %s, after its TLS callbacks. Continue to run it, or step into the jump that follows "
        L"the int3 to reach the original entry point 0x%llX.\n",
        static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(i3)), static_cast<unsigned long long>(entry),
        ::GetCurrentProcessId(), b.target.c_str(), static_cast<unsigned long long>(entry));
    // S1: the loader lock is held here; without a debugger OutputDebugString may wait for a DBWIN listener (DebugView)
    // while the parent's timeout runs. The text is for a debugger's output window, so only with one.
    if (::IsDebuggerPresent()) ::OutputDebugStringW(ods.c_str());
}

void BreakOnLoaded(const DwDllNotificationData* data)
{
    BreakState* b = g_brk;
    if (b && !b->matched) TryArmBreak(*b, data);
}

// Skips the stub's int3 when no debugger handled it (none attached, or it passed the exception on). Everything else
// goes on to the normal handlers (CONTINUE_SEARCH): the job's DIE_ON_UNHANDLED_EXCEPTION semantics are unchanged.
LONG CALLBACK BreakVeh(PEXCEPTION_POINTERS ep)
{
    BreakState* b = g_brk;
    if (!b || !ep || !ep->ExceptionRecord || !ep->ContextRecord) return EXCEPTION_CONTINUE_SEARCH;
    unsigned char* i3 = b->int3;
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (!i3 || ep->ExceptionRecord->ExceptionAddress != i3 ||
        (code != static_cast<DWORD>(EXCEPTION_BREAKPOINT) && code != kStatusWx86Breakpoint))
        return EXCEPTION_CONTINUE_SEARCH;
    ::InterlockedIncrement(&b->vehHits);
#ifdef _WIN64
    ep->ContextRecord->Rip = reinterpret_cast<DWORD64>(i3 + 1);
#else
    ep->ContextRecord->Eip = static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(i3 + 1));
#endif
    return EXCEPTION_CONTINUE_EXECUTION;
}

// Before BEGIN. Returns true when the break can still be armed during the load (then g_brk is set and the VEH is in
// place); otherwise a BREAK_SKIP was written and nothing is armed.
bool PrepareBreak(const std::wstring& target, bool isDll, bool notify, HMODULE ntdll)
{
    if (!isDll) {
        BreakSkip(L"exe", kSkipExeText);
        return false;
    }
    if (!notify) {
        BreakSkip(L"no-notify", L"LdrRegisterDllNotification is not available in this Windows version");
        return false;
    }
    HMODULE already = nullptr;
    if (::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, target.c_str(), &already) && already) {
        BreakSkip(L"already-loaded", L"the tested file is already loaded in the test process (one of its own modules): "
                                     L"its entry point is not called again");
        return false;
    }
    BreakState* b = new (std::nothrow) BreakState;
    if (!b) {
        BreakSkip(L"stub-alloc", L"out of memory");
        return false;
    }
    SYSTEM_INFO si{};
    ::GetSystemInfo(&si);
    b->pageSize = si.dwPageSize ? si.dwPageSize : 4096;
    b->stub = static_cast<unsigned char*>(::VirtualAlloc(nullptr, 2 * static_cast<SIZE_T>(b->pageSize),
                                                         MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!b->stub) {
        BreakSkip(L"stub-alloc", util::Format(L"VirtualAlloc failed, error %lu", ::GetLastError()));
        delete b;
        return false;
    }
    b->hits = reinterpret_cast<volatile LONG*>(b->stub + b->pageSize);
    b->target = target;
    b->baseName = util::BaseName(target);
    wchar_t longBuf[4096] = {};
    const DWORD n = ::GetLongPathNameW(target.c_str(), longBuf, _countof(longBuf));
    if (n && n < _countof(longBuf) && !util::EqualNoCase(std::wstring(longBuf, n), target)) {
        b->targetLong.assign(longBuf, n);
        b->baseNameLong = util::BaseName(b->targetLong);
    }
    b->targetId = GetFileId(target);
    if (ntdll)
        b->find = reinterpret_cast<DwLdrFindEntryForAddress>(
            reinterpret_cast<void*>(::GetProcAddress(ntdll, "LdrFindEntryForAddress")));
    if (!::AddVectoredExceptionHandler(1, &BreakVeh)) {
        BreakSkip(L"stub-alloc", L"AddVectoredExceptionHandler failed");
        return false;   // b and its pages stay allocated (unused); the process ends soon anyway
    }
    g_brk = b;
    return true;
}

// Waits up to 'seconds' for a debugger (polls IsDebuggerPresent every 50 ms). WAITDBG before, DBGWAIT_END after.
void WaitForDebugger(const std::wstring& target, DWORD seconds)
{
    const DWORD pid = ::GetCurrentProcessId();
    WriteRecord("WAITDBG", util::Format(L"%lu %lu", pid, seconds));
    ::OutputDebugStringW(util::Format(L"DW32LOADTEST WAITDBG pid=%lu seconds=%lu\nDependencies Load Test: attach a "
                                      L"debugger to process %lu to stop at the entry point of %s (it waits up to %lu s)."
                                      L"\n", pid, seconds, pid, target.c_str(), seconds).c_str());
    const DWORD t0 = ::GetTickCount();
    bool attached = ::IsDebuggerPresent() != FALSE;
    while (!attached && ::GetTickCount() - t0 < seconds * 1000u) {
        ::Sleep(50);
        attached = ::IsDebuggerPresent() != FALSE;
    }
    WriteRecord("DBGWAIT_END", util::Format(L"%d %lu", attached ? 1 : 0, ::GetTickCount() - t0));
    if (attached)
        ::OutputDebugStringW(util::Format(L"DW32LOADTEST DEBUGGER_ATTACHED\nDependencies Load Test: debugger attached; "
                                          L"loading %s now. A breakpoint (int3) before its entry point follows (WinDbg "
                                          L"stops at its attach breakpoint first: continue with g).\n",
                                          target.c_str()).c_str());
}

} // namespace

bool ParseChildOptions(int argc, wchar_t** argv, ChildOptions* o)
{
    *o = ChildOptions();
    for (int i = 0; i < argc; ++i) {
        if (util::EqualNoCase(argv[i], L"--break-entry") && i + 1 < argc) {
            const wchar_t* s = argv[++i];
            wchar_t* end = nullptr;
            if (!s || *s < L'0' || *s > L'9') return false;
            const unsigned long v = wcstoul(s, &end, 10);
            if (!end || *end != L'\0' || v > kMaxWaitDebuggerSec) return false;
            o->breakOnEntry = true;
            o->waitDebuggerSec = static_cast<DWORD>(v);
        } else {
            return false;
        }
    }
    return true;
}

int ChildMain(const std::wstring& file, const std::wstring& pipeArg)
{
    return ChildMain(file, pipeArg, ChildOptions());
}

int ChildMain(const std::wstring& file, const std::wstring& pipeArg, const ChildOptions& opt)
{
    // No critical-error / missing-file / GP-fault boxes (and no WER dialog) in the test process.
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX | SEM_NOGPFAULTERRORBOX);

    g_pipe.h = OpenResultPipe(pipeArg);
    if (!g_pipe.h || file.empty()) return 2;
    ::InitializeCriticalSection(&g_pipe.cs);

    std::wstring target = util::FullPath(file);
    if (target.empty()) target = file;
    WORD machine = 0;
    bool isDll = true;
    ReadTargetInfo(target, &machine, &isDll, nullptr);   // a non-PE file still goes to LoadLibrary (-> 193)

    WriteRecord("DW32LOADTEST", std::to_wstring(kProtocolVersion));
    WriteRecord("PID", std::to_wstring(::GetCurrentProcessId()));
    WriteRecord("ARCH", util::SelfIs64Bit() ? L"x64" : L"x86");
    WriteRecord("TARGET", target);
    WriteRecord("MODE", isDll ? L"dll" : L"exe");

    // S4: before anything of the target is loaded (and before the notification is registered), compare the modules
    // this process already has with the DLLs the target would get. Best effort: an error here only loses warnings.
    try {
        ReportShadowed(target, isDll);
    } catch (...) {
    }

    PVOID cookie = nullptr;
    bool notify = false;
    const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    if (ntdll) {
        auto reg = reinterpret_cast<DwLdrRegisterDllNotification>(
            reinterpret_cast<void*>(::GetProcAddress(ntdll, "LdrRegisterDllNotification")));
        notify = reg && reg(0, &OnDllNotification, nullptr, &cookie) >= 0;
    }
    WriteRecord("NOTIFY", notify ? L"1" : L"0");

    if (!isDll) {
        const std::wstring dir = util::DirName(target);
        if (!dir.empty()) ::SetDllDirectoryW(dir.c_str());
    }

    // T29b: break at the entry point (only with the option): checks, stub page + VEH, then the wait for a debugger.
    if (opt.breakOnEntry && PrepareBreak(target, isDll, notify, ntdll) && opt.waitDebuggerSec)
        WaitForDebugger(target, opt.waitDebuggerSec > kMaxWaitDebuggerSec ? kMaxWaitDebuggerSec : opt.waitDebuggerSec);

    WriteRecord("BEGIN", std::wstring());
    HMODULE h = ::LoadLibraryExW(target.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    DWORD err = h ? 0 : ::GetLastError();
    if (BreakState* b = g_brk) {   // T29b
        if (b->armed)
            WriteRecord("BREAK_HIT", util::Format(L"%ld %ld", *b->hits, b->vehHits));
        else if (!b->matched && b->sameNameSeen)   // T29f (review_T29 S2)
            BreakSkip(L"not-matched", L"a module with the tested file's name was loaded, but it could not be "
                                      L"identified as the tested file (other path, file ID not readable or different)");
        else if (!b->matched)
            BreakSkip(L"not-notified", L"the loader sent no load notification for the tested file: the load failed "
                                       L"before the loader reported it (e.g. a missing dependency)");
    }
    if (h && !isDll) {
        WriteRecord("IMPORT_OK", target);   // the EXE is mapped (no loader notification for it)
        err = EmulateExeImports(h);
    }
    const bool ok = h && err == 0;
    if (!ok && err == 0) err = ERROR_GEN_FAILURE;
    WriteRecord("RESULT", util::Format(L"%d %lu %llX", ok ? 1 : 0, static_cast<unsigned long>(err),
                                       static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(h))));
    WriteRecord("END", std::wstring());

    // Leave without DLL_PROCESS_DETACH / CRT teardown: the target's code must not run any further.
    ::TerminateProcess(::GetCurrentProcess(), ok ? 0u : 1u);
    return ok ? 0 : 1;   // not reached
}

} // namespace loadtest
