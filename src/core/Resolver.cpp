// Resolver.cpp - see Resolver.h (T5).
#include "core/Resolver.h"
#include "core/KnownDlls.h"
#include "core/Sxs.h"
#include "util/Path.h"
#include "util/Str.h"
#include "util/Wow64.h"
#include <algorithm>
#include <unordered_set>

namespace {

constexpr size_t kMaxCache = 65536;
constexpr size_t kMaxNameChars = 255;    // one path component
constexpr size_t kMaxPathChars = 32767;

bool IsSep(wchar_t c) { return c == L'\\' || c == L'/'; }

bool IsDeviceName(const std::wstring& baseName)
{
    // Stem up to the first '.', trailing blanks ignored ("nul .txt" is a device too).
    size_t dot = baseName.find(L'.');
    std::wstring stem = util::ToLowerAscii(std::wstring_view(baseName).substr(0, dot));
    while (!stem.empty() && (stem.back() == L' ')) stem.pop_back();
    static const wchar_t* const kNames[] = { L"con", L"prn", L"aux", L"nul", L"conin$", L"conout$", L"clock$" };
    for (const wchar_t* n : kNames)
        if (stem == n) return true;
    if (stem.size() == 4 && (stem.compare(0, 3, L"com") == 0 || stem.compare(0, 3, L"lpt") == 0)) {
        wchar_t d = stem[3];
        if (d >= L'1' && d <= L'9') return true;
        if (d == 0xB9 || d == 0xB2 || d == 0xB3) return true;   // superscript 1 2 3
    }
    return false;
}

// "%windir%\System32[\...]" seen by the TARGET: x86 target -> SysWOW64; 64-bit target in a 32-bit
// tool -> Sysnative (redirection stays enabled; no Wow64FsRedirectGuard needed). Other paths unchanged.
std::wstring MapForTarget(const std::wstring& path, WORD machine)
{
    if (!util::OsIs64Bit()) return path;
    const std::wstring sys32 = util::Combine(util::WindowsDir(), L"System32");
    std::wstring p = util::StripLongPrefix(path);
    if (p.size() < sys32.size() || !util::StartsWithNoCase(p, sys32)) return path;
    if (p.size() > sys32.size() && !IsSep(p[sys32.size()])) return path;   // "System32x"
    const wchar_t* repl = nullptr;
    if (machine == IMAGE_FILE_MACHINE_I386) repl = L"SysWOW64";
    else if (!util::SelfIs64Bit()) repl = L"Sysnative";
    if (!repl) return path;
    // T17 (T16a N1): keep the casing of the directory part as given ("C:\Windows" vs GetSystemWindowsDirectoryW's
    // "C:\WINDOWS"), so a 32-bit tool prints the same application directory as a 64-bit one; only the System32
    // component is replaced.
    constexpr size_t kSys32Len = 8;   // wcslen(L"System32")
    return p.substr(0, sys32.size() - kSys32Len) + repl + p.substr(sys32.size());
}

bool IsForcedSystem(const std::wstring& name)
{
    return util::EqualNoCase(name, L"ntdll.dll") || util::EqualNoCase(name, L"kernel32.dll") ||
           util::EqualNoCase(name, L"kernelbase.dll");
}

} // namespace

const wchar_t* ResolveHowName(ResolveHow how)
{
    switch (how) {
    case ResolveHow::NotFound:      return L"NOT_FOUND";
    case ResolveHow::Absolute:      return L"Fullpath";
    case ResolveHow::ApiSet:        return L"ApiSetSchema";
    case ResolveHow::Sxs:           return L"SxS";
    case ResolveHow::KnownDll:      return L"WellKnownDlls";
    case ResolveHow::AppDir:        return L"ApplicationDirectory";
    case ResolveHow::SystemDir:     return L"System32Folder";
    case ResolveHow::System16Dir:   return L"System16Folder";
    case ResolveHow::WindowsDir:    return L"WindowsFolder";
    case ResolveHow::WorkingDir:    return L"WorkingDirectory";
    case ResolveHow::PathEnv:       return L"Environment";
    case ResolveHow::UserFolder:    return L"UserDefined";
    case ResolveHow::ApiSetNoHost:  return L"ApiSetNoHost";
    case ResolveHow::ApiSetUnknown: return L"ApiSetNoSchema";
    }
    return L"?";
}

// ---------------------------------------------------------------------------------------------------------

// The one definition of the bitness / machine predicates: DepGraph uses these too (review T6 suggestion 2).
bool Resolver::IsTarget64(WORD machine)
{
    return machine == IMAGE_FILE_MACHINE_AMD64 || machine == IMAGE_FILE_MACHINE_ARM64 ||
           machine == IMAGE_FILE_MACHINE_IA64;
}

// Can a candidate whose COFF machine is 'cand' (bitness already checked) be loaded into a 'target' process?
// Strict: a known target machine accepts only the same machine (AMD64 <-> ARM64 never accept each other).
// ARM64EC / ARM64X are not modelled: an ARM64X image carries IMAGE_FILE_MACHINE_ARM64 in its header and is
// accepted for an ARM64 target; an AMD64 / ARM64EC image is rejected for an ARM64 target although an ARM64EC
// process could load it (possible later extension). Unknown target machines fall back to bitness only.
bool Resolver::MachineCompatible(WORD target, WORD cand)
{
    switch (target) {
    case IMAGE_FILE_MACHINE_I386:
    case IMAGE_FILE_MACHINE_AMD64:
    case IMAGE_FILE_MACHINE_ARM64:
    case IMAGE_FILE_MACHINE_ARMNT:
    case IMAGE_FILE_MACHINE_IA64:
        return cand == target;
    default:
        return true;
    }
}

bool Resolver::NormalizeName(const std::wstring& in, std::wstring* out)
{
    out->clear();
    if (in.empty() || in.size() > kMaxPathChars) return false;
    for (wchar_t c : in) {
        if (c < 0x20 || c == L'<' || c == L'>' || c == L'"' || c == L'|' || c == L'?' || c == L'*') return false;
    }
    // ':' only as the drive colon of "X:\..."; no UNC, no "\\.\" / "\\?\" / "\??\", no rooted "\x".
    bool absolute = false;
    if (in.size() >= 3 && in[1] == L':' && IsSep(in[2]) &&
        ((in[0] >= L'A' && in[0] <= L'Z') || (in[0] >= L'a' && in[0] <= L'z'))) {
        absolute = true;
    } else if (IsSep(in[0])) {
        return false;
    }
    if (in.find(L':', absolute ? 2 : 0) != std::wstring::npos) return false;

    std::wstring s = in;
    // Every component: not empty (except the drive), <= 255 chars, no device name, no "." / ".." games
    // for relative names (they would escape the search directories).
    size_t start = absolute ? 3 : 0;
    while (start <= s.size()) {
        size_t end = start;
        while (end < s.size() && !IsSep(s[end])) ++end;
        std::wstring comp = s.substr(start, end - start);
        if (comp.empty()) return false;          // "a\\b", trailing separator, "C:\"
        if (comp.size() > kMaxNameChars) return false;
        if (!absolute && (comp == L"." || comp == L"..")) return false;
        if (IsDeviceName(comp)) return false;
        if (end >= s.size()) break;
        start = end + 1;
    }
    std::wstring base = util::BaseName(s);
    if (base.empty()) return false;
    // Loader: trailing '.' means "no extension" (it is removed); a name without extension gets ".dll".
    if (s.back() == L'.') {
        while (!s.empty() && s.back() == L'.') s.pop_back();
        if (s.empty() || IsSep(s.back())) return false;
    } else if (util::Extension(base).empty()) {
        s += L".dll";
    }
    *out = std::move(s);
    return true;
}

int Resolver::ProbePe(const std::wstring& path, WORD* machine, bool* is64)
{
    if (machine) *machine = 0;
    if (is64) *is64 = false;
    std::wstring api = util::ToFileApiPath(path);
    if (api.empty()) return 0;
    HANDLE h = CreateFileW(api.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;   // missing, directory, no access
    BYTE buf[4096];
    DWORD got = 0;
    int rc = -1;
    if (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got >= sizeof(IMAGE_DOS_HEADER)) {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(buf);
        if (dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 && dos->e_lfanew < 0x10000000) {
            // signature (4) + file header (20) + optional header magic (2)
            BYTE nt[4 + sizeof(IMAGE_FILE_HEADER) + 2];
            bool have = false;
            DWORD off = (DWORD)dos->e_lfanew;
            if ((ULONGLONG)off + sizeof(nt) <= got) {
                memcpy(nt, buf + off, sizeof(nt));
                have = true;
            } else {
                LARGE_INTEGER li;
                li.QuadPart = off;
                DWORD n = 0;
                if (SetFilePointerEx(h, li, nullptr, FILE_BEGIN) && ReadFile(h, nt, sizeof(nt), &n, nullptr) &&
                    n == sizeof(nt))
                    have = true;
            }
            if (have && memcmp(nt, "PE\0\0", 4) == 0) {
                IMAGE_FILE_HEADER fh;
                memcpy(&fh, nt + 4, sizeof(fh));
                WORD magic = 0;
                memcpy(&magic, nt + 4 + sizeof(fh), sizeof(magic));
                if (magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC || magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
                    if (machine) *machine = fh.Machine;
                    if (is64) *is64 = magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC;
                    rc = 1;
                }
            }
        }
    }
    CloseHandle(h);
    return rc;
}

// ---------------------------------------------------------------------------------------------------------

Resolver::Resolver(const SearchConfig& cfg, WORD targetMachine)
    : m_cfg(cfg), m_machine(targetMachine), m_target64(IsTarget64(targetMachine))
{
    const bool hooked = !m_cfg.systemDir.empty() || !m_cfg.windowsDir.empty();
    auto map = [&](const std::wstring& p) { return hooked ? p : MapForTarget(p, m_machine); };

    m_systemDir = m_cfg.systemDir.empty() ? util::SystemDirForMachine(m_machine) : m_cfg.systemDir;
    m_windowsDir = m_cfg.windowsDir.empty() ? util::WindowsDir() : m_cfg.windowsDir;

    if (m_cfg.overrideKnownDlls) {
        m_knownSorted = m_cfg.knownDlls;
        std::sort(m_knownSorted.begin(), m_knownSorted.end(), util::ILess());
    } else {
        m_knownSorted = knowndlls::ListForMachine(m_machine).names;   // already sorted (ILess)
    }

    std::unordered_set<std::wstring> seen;
    auto add = [&](std::vector<Dir>* v, const std::wstring& dir, ResolveHow how) {
        if (dir.empty() || !util::IsAbsolute(dir)) return;   // relative PATH items etc. are ignored
        std::wstring d = map(dir);
        while (d.size() > 3 && IsSep(d.back())) d.pop_back();
        std::wstring key = util::ToLowerAscii(d);
        if (!seen.insert(key).second) return;                // first occurrence wins anyway
        v->push_back(Dir{ d, how });
    };

    if (m_cfg.userFoldersFirst)
        for (const auto& f : m_cfg.userFolders) add(&m_dirsBefore, f, ResolveHow::UserFolder);
    add(&m_dirs, m_cfg.appDir, ResolveHow::AppDir);
    add(&m_dirs, m_systemDir, ResolveHow::SystemDir);
    add(&m_dirs, util::Combine(m_windowsDir, L"System"), ResolveHow::System16Dir);
    add(&m_dirs, m_windowsDir, ResolveHow::WindowsDir);
    add(&m_dirs, m_cfg.workingDir, ResolveHow::WorkingDir);
    if (m_cfg.usePathEnv) {
        std::vector<std::wstring> pathDirs = m_cfg.pathDirs.empty() ? util::GetPathDirs() : m_cfg.pathDirs;
        for (const auto& p : pathDirs) add(&m_dirs, util::ExpandEnv(p), ResolveHow::PathEnv);
    }
    if (!m_cfg.userFoldersFirst)
        for (const auto& f : m_cfg.userFolders) add(&m_dirs, f, ResolveHow::UserFolder);
}

Resolver::~Resolver() = default;

void Resolver::ClearCache()
{
    AcquireSRWLockExclusive(&m_lock);
    m_cache.clear();
    ReleaseSRWLockExclusive(&m_lock);
}

bool Resolver::IsKnown(const std::wstring& name) const
{
    return std::binary_search(m_knownSorted.begin(), m_knownSorted.end(), name, util::ILess());
}

bool Resolver::CheckCandidate(const std::wstring& path, ResolveResult* r) const
{
    WORD m = 0;
    bool is64 = false;
    int rc = ProbePe(path, &m, &is64);
    if (rc == 0) return false;
    // rc < 0 (not a PE / truncated header): skipped and the search goes on. Approximation - the loader may
    // instead fail the load (STATUS_INVALID_IMAGE_NOT_MZ); reported as rejectedPath with rejectedMachine 0.
    if (rc < 0 || is64 != m_target64 || !MachineCompatible(m_machine, m)) {
        if (r->rejectedPath.empty()) {
            r->rejectedPath = path;
            r->rejectedMachine = rc < 0 ? 0 : m;
        }
        return false;
    }
    r->machine = m;
    return true;
}

ResolveResult Resolver::SearchFile(const std::wstring& name, bool relativeWithDir, const SxsContext* sxs) const
{
    ResolveResult r;
    r.name = name;
    if (!relativeWithDir && sxs) {
        std::wstring p;
        if (sxs->FindDll(name, &p) && util::FileExists(p)) {
            r.path = p;
            r.how = ResolveHow::Sxs;
            return r;
        }
    }

    const std::wstring key = util::ToLowerAscii(name);
    AcquireSRWLockShared(&m_lock);
    auto it = m_cache.find(key);
    if (it != m_cache.end()) {
        r = it->second;
        ReleaseSRWLockShared(&m_lock);
        return r;
    }
    ReleaseSRWLockShared(&m_lock);

    bool done = false;
    if (!relativeWithDir) {
        if (IsForcedSystem(name)) {
            std::wstring p = util::Combine(m_systemDir, name);
            if (IsKnown(name) || util::FileExists(p)) {
                r.path = p;
                r.how = IsKnown(name) ? ResolveHow::KnownDll : ResolveHow::SystemDir;
            }
            done = true;   // never taken from anywhere else
        } else if (IsKnown(name)) {
            r.path = util::Combine(m_systemDir, name);
            r.how = ResolveHow::KnownDll;
            done = true;
        }
    }
    if (!done) {
        for (const auto* list : { &m_dirsBefore, &m_dirs }) {
            for (const Dir& d : *list) {
                std::wstring cand = util::Combine(d.path, name);
                if (CheckCandidate(cand, &r)) {
                    r.path = cand;
                    r.how = d.how;
                    done = true;
                    break;
                }
            }
            if (done) break;
        }
    }

    AcquireSRWLockExclusive(&m_lock);
    if (m_cache.size() >= kMaxCache) m_cache.clear();
    m_cache.emplace(key, r);
    ReleaseSRWLockExclusive(&m_lock);
    return r;
}

ResolveResult Resolver::Resolve(const std::wstring& dllName, const std::wstring& importerPath,
                                const SxsContext* sxs) const
{
    ResolveResult r;
    std::wstring name;
    if (!NormalizeName(dllName, &name)) {
        r.name = dllName;
        r.invalidName = true;
        return r;
    }

    // 1. absolute path
    if (util::IsAbsolute(name)) {
        r.name = name;
        std::wstring p = (m_cfg.systemDir.empty() && m_cfg.windowsDir.empty()) ? MapForTarget(name, m_machine) : name;
        if (CheckCandidate(p, &r)) {
            r.path = p;
            r.how = ResolveHow::Absolute;
        }
        return r;
    }
    const bool relativeWithDir = name.find_first_of(L"\\/") != std::wstring::npos;
    if (relativeWithDir) return SearchFile(name, true, nullptr);

    // 2. API set
    const ApiSetSchema& schema = m_cfg.apiSetSchema ? *m_cfg.apiSetSchema : ApiSetSchema::Process();
    std::wstring host;
    ApiSetLookup look = schema.Lookup(name, importerPath, &host);
    switch (look) {
    case ApiSetLookup::Resolved: {
        std::wstring hostNorm;
        if (!NormalizeName(host, &hostNorm) || util::IsAbsolute(hostNorm) ||
            hostNorm.find_first_of(L"\\/") != std::wstring::npos) {
            r.name = name;
            r.apiSet = look;
            r.apiSetHost = host;
            return r;   // NotFound
        }
        // The host is searched like an ordinary import of the same importer, including the importer's SxS
        // context. Real hosts (kernelbase, ucrtbase, ...) are KnownDLLs / system DLLs that no manifest
        // redirects, so the choice does not matter in practice. Whether the loader consults the activation
        // context for an API set host is not verified; a manifest that redirects a host name would be
        // honoured here.
        ResolveResult h = SearchFile(hostNorm, false, sxs);
        r = h;
        r.name = name;
        r.apiSet = look;
        r.apiSetHost = hostNorm;
        if (h.Found()) r.how = ResolveHow::ApiSet;
        return r;
    }
    case ApiSetLookup::NoHost:
        r.name = name;
        r.apiSet = look;
        r.how = ResolveHow::ApiSetNoHost;
        return r;
    case ApiSetLookup::NoSchema: {
        r = SearchFile(name, false, sxs);
        r.apiSet = look;
        if (!r.Found() && (util::StartsWithNoCase(name, L"api-") || util::StartsWithNoCase(name, L"ext-")))
            r.how = ResolveHow::ApiSetUnknown;
        return r;
    }
    case ApiSetLookup::NotFound:
    case ApiSetLookup::NotApiSet:
    default:
        r = SearchFile(name, false, sxs);
        r.apiSet = look;
        return r;
    }
}
