// PeFile.cpp - read-only PE parser (T3). See PeFile.h for the error policy.
#include "core/PeFile.h"
#include "util/FileMap.h"
#include "util/Path.h"
#include "util/Str.h"
#include "util/Wow64.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <functional>
#include <new>
#include <queue>
#include <utility>

namespace {

const DWORD kMaxBoundImports = 4096;        // descriptors
const DWORD kMaxBoundForwarderRefs = 4096;  // forwarder references, whole table
const DWORD kMaxResEntries = 4096;
const size_t kMaxWarnings = 256;
const size_t kMaxErrors = 256;
// The last kReservedErrors slots of Errors() only take key errors (budget exhausted, out of memory) and the final
// "N more errors not listed" note, so a flood of per-entry errors can never hide why a table was cut.
const size_t kReservedErrors = 16;

inline uint64_t AlignUp(uint64_t v, uint64_t a) { return a ? (v + a - 1) / a * a : v; }

// Names come from the file: convert before putting them into a format argument (never use %hs on
// file content - an encoding error would make util::Format return the bare format string).
// Shortened to kShowName chars so that the (capped) Errors() / Warnings() lists stay small even when every
// message quotes a kMaxNameLen-long name.
const size_t kShowName = 256;
inline std::wstring W(const std::string& s)
{
    if (s.size() <= kShowName) return util::AcpToWide(s);
    return util::AcpToWide(s.data(), kShowName) + L"...";
}

std::wstring SysMessage(DWORD code)
{
    wchar_t* buf = nullptr;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, code, 0, reinterpret_cast<wchar_t*>(&buf), 0, nullptr);
    std::wstring s;
    if (n && buf) s = util::Trim(std::wstring_view(buf, n));
    if (buf) LocalFree(buf);
    return s;
}

// Expands 8.3 components. The file itself may only exist in the real System32 (invisible to a WOW64
// process), so the longest prefix that can be expanded is used and the rest is appended unchanged.
std::wstring LongPathBestEffort(const std::wstring& p)
{
    if (p.find(L'~') == std::wstring::npos) return p;
    std::wstring head = p, tail;
    for (int i = 0; i < 64 && !head.empty(); ++i) {
        const DWORD need = GetLongPathNameW(head.c_str(), nullptr, 0);
        if (need) {
            std::wstring buf(need, L'\0');
            const DWORD got = GetLongPathNameW(head.c_str(), &buf[0], need);
            if (got && got < need) {
                buf.resize(got);
                return buf + tail;
            }
        }
        const size_t s = head.find_last_of(L"\\/");
        if (s == std::wstring::npos || s < 3) break;
        tail = head.substr(s) + tail;
        head.resize(s);
    }
    return p;
}

// Paths typed by the user below %windir%\System32 mean the real System32, also for a Win32 build.
// Accepts relative, "/", "..", "\\?\", "\??\", "\\.\" and 8.3 forms (see PeFile.h for what is not covered).
bool WantNoRedirect(const std::wstring& path)
{
    if (!util::IsWow64Process()) return false;
    std::wstring full = util::FullPath(path);
    if (full.empty()) return false;
    // "\\.\C:\..." (device namespace) -> "C:\..."
    if (full.size() >= 6 && full[0] == L'\\' && full[1] == L'\\' && full[2] == L'.' && full[3] == L'\\' &&
        ((full[4] >= L'A' && full[4] <= L'Z') || (full[4] >= L'a' && full[4] <= L'z')) && full[5] == L':')
        full.erase(0, 4);
    full = LongPathBestEffort(util::StripLongPrefix(full));
    const std::wstring sys32 = util::WindowsDir() + L"\\System32\\";
    return util::StartsWithNoCase(full, sys32);
}

struct MapSec {
    DWORD    va;
    uint64_t extent;   // virtual extent (VirtualSize aligned to SectionAlignment)
    uint64_t raw;      // effective PointerToRawData
    uint64_t backed;   // bytes of the extent that come from the file (rest reads as zero)
    uint64_t limit;    // readable bytes of the extent (== extent, or == backed for a truncated section)
};

template <class OH>
void FillOptional(const OH& o, PeInfo& info)
{
    info.majorLinkerVersion = o.MajorLinkerVersion;
    info.minorLinkerVersion = o.MinorLinkerVersion;
    info.sizeOfCode = o.SizeOfCode;
    info.entryPoint = o.AddressOfEntryPoint;
    info.imageBase = o.ImageBase;
    info.sectionAlignment = o.SectionAlignment;
    info.fileAlignment = o.FileAlignment;
    info.majorOsVersion = o.MajorOperatingSystemVersion;
    info.minorOsVersion = o.MinorOperatingSystemVersion;
    info.majorImageVersion = o.MajorImageVersion;
    info.minorImageVersion = o.MinorImageVersion;
    info.majorSubsystemVersion = o.MajorSubsystemVersion;
    info.minorSubsystemVersion = o.MinorSubsystemVersion;
    info.sizeOfImage = o.SizeOfImage;
    info.sizeOfHeaders = o.SizeOfHeaders;
    info.checksum = o.CheckSum;
    info.subsystem = o.Subsystem;
    info.dllCharacteristics = o.DllCharacteristics;
    info.sizeOfStackReserve = o.SizeOfStackReserve;
    info.sizeOfStackCommit = o.SizeOfStackCommit;
    info.sizeOfHeapReserve = o.SizeOfHeapReserve;
    info.sizeOfHeapCommit = o.SizeOfHeapCommit;
    info.numberOfRvaAndSizes = o.NumberOfRvaAndSizes;
}

// Memory budgets of a file. The main budget is shared by the tables the dependency analysis needs (imports,
// delay imports, exports, plus the section table / index and the export work tables); the informational tables
// (manifest, bound imports) have their own reference budget, so a forged bound table can never take the budget
// of the imports / exports (and vice versa). Callers charge BEFORE they allocate:
//   - a container element costs Elem<T>() = 2 * sizeof(T): covers the vector growth slack (x1.5) and most of
//     the reallocation copy;
//   - a std::string costs Str(len): 0 when it fits the small string buffer (MSVC: <= 15 chars), otherwise
//     len + 48 (heap block rounded to 16 plus heap header, generously);
//   - temporary tables cost their exact size.
// A failed string read is charged kMaxNameLen as well: it may have scanned that much (bounds the CPU spent on
// tables whose strings are all unreadable). Once Charge() returned false the caller must stop the table.
// A failed charge is not added (Used() <= Limit() always: it is what was really allowed), but the budget
// stays exhausted: every later charge fails too, so the tables of the same budget parsed after the exhausting one
// are cut as well (Run() therefore parses imports first, then delay imports, then exports; manifest before bound).
class MemBudget {
public:
    explicit MemBudget(uint64_t limit) : m_limit(limit) {}
    bool Charge(uint64_t bytes)
    {
        if (m_exhausted || bytes > m_limit - m_used) {
            m_exhausted = true;
            return false;
        }
        m_used += bytes;
        return true;
    }
    bool ChargeFailure() { return Charge(PeFile::kMaxNameLen); }
    uint64_t Limit() const { return m_limit; }
    uint64_t Used() const { return m_used; }
    uint64_t Remaining() const { return m_exhausted ? 0 : m_limit - m_used; }
    static uint64_t Str(size_t len) { return len < 16 ? 0 : static_cast<uint64_t>(len) + 48; }
    template <class T> static uint64_t Elem() { return 2 * sizeof(T); }
private:
    uint64_t m_limit;
    uint64_t m_used = 0;
    bool m_exhausted = false;
};

// Non-overlapping piece [lo, hi) of the RVA space owned by section m_map[owner] (the first section of the
// table that covers it, like the old linear scan).
struct MapSeg {
    uint64_t lo, hi;
    uint32_t owner;
};

class Parser {
public:
    explicit Parser(const util::FileMap& fm)
        : m_fm(fm), m_fileSize(fm.Size()),
          m_funcBudget(std::min<uint64_t>(PeFile::kMaxTotalImportFuncs, m_fileSize / 4 + 65536)),
          m_exportBudget(std::min<uint64_t>(PeFile::kMaxTotalExportEntries, m_fileSize / 4 + 65536)),
          m_mem(std::min<uint64_t>(PeFile::kMaxParseMemory, 64 * m_fileSize + (4u << 20))),
          m_refMem(std::min<uint64_t>(PeFile::kMaxRefParseMemory, 64 * m_fileSize + (4u << 20)))
    {}

    // results
    PeInfo info;
    bool headersValid = false;
    std::vector<PeSection> sections;
    std::vector<PeImportModule> imports;
    std::vector<PeExport> exports;
    DWORD ordinalBase = 0;
    DWORD numExportFuncs = 0;
    std::string manifest;
    std::vector<PeBoundImport> bound;
    std::vector<std::wstring> warnings;
    std::vector<std::wstring> errors;
    std::wstring err;   // fatal error (Run() == false)
    bool importsOk = true, delayOk = true, exportsOk = true, resOk = true, clrOk = true, boundOk = true;
    uint64_t MemoryCharged() const { return m_mem.Used(); }
    uint64_t RefMemoryCharged() const { return m_refMem.Used(); }

    // false only for header level errors; every directory is parsed independently.
    // Order: the dependency tables first (imports, delay imports, exports share the main budget in this
    // priority), then the informational ones (manifest before bound imports in the reference budget).
    bool Run()
    {
        info.fileSize = m_fileSize;
        if (!ParseHeaders()) { NoteDroppedErrors(); return false; }
        Guard([this] { ParseImports(); }, &importsOk, L"import table");
        Guard([this] { ParseDelayImports(); }, &delayOk, L"delay import table");
        Guard([this] { ParseExports(); }, &exportsOk, L"export table");
        Guard([this] { ParseManifest(); }, &resOk, L"resources");
        Guard([this] { ParseClr(); }, &clrOk, L"CLR header");
        Guard([this] { ParseBoundImports(); }, &boundOk, L"bound import table");
        NoteDroppedErrors();
        return true;
    }

private:
    bool Fail(std::wstring m) { err = std::move(m); return false; }
    void Warn(std::wstring m) { if (warnings.size() < kMaxWarnings) warnings.push_back(std::move(m)); }
    // Ordinary errors use the first kMaxErrors - kReservedErrors slots; callers in per-entry loops test
    // ErrorsFull() first so that they do not format messages that would be dropped anyway.
    bool ErrorsFull() const { return errors.size() >= kMaxErrors - kReservedErrors; }
    void Error(std::wstring m)
    {
        if (!ErrorsFull()) errors.push_back(std::move(m));
        else ++m_droppedErrors;
    }
    void DropError() { ++m_droppedErrors; }
    // Key errors (budget exhausted, out of memory): may use the reserved slots except the very last one.
    void KeyError(std::wstring m)
    {
        if (errors.size() < kMaxErrors - 1) errors.push_back(std::move(m));
        else ++m_droppedErrors;
    }
    void NoteDroppedErrors()
    {
        if (m_droppedErrors && errors.size() < kMaxErrors)
            errors.push_back(util::Format(L"%llu more error(s) not listed", m_droppedErrors));
    }
    void ImpError(std::wstring m) { importsOk = false; Error(std::move(m)); }
    void DelayError(std::wstring m) { delayOk = false; Error(std::move(m)); }
    void ExpError(std::wstring m) { exportsOk = false; Error(std::move(m)); }
    const IMAGE_DATA_DIRECTORY& Dir(int i) const { return info.dataDirectory[i]; }

    template <class F> void Guard(F f, bool* ok, const wchar_t* what)
    {
        try {
            f();
        } catch (const std::bad_alloc&) {
            *ok = false;
            KeyError(util::Format(L"out of memory while parsing the %s", what));
        }
    }

    static bool AddRva(DWORD base, uint64_t delta, DWORD* out)
    {
        uint64_t v = static_cast<uint64_t>(base) + delta;
        if (v > 0xFFFFFFFFull) return false;
        *out = static_cast<DWORD>(v);
        return true;
    }

    // ---- RVA translation ----
    // off = file offset of rva; fileAvail = bytes readable from the file at off within the same region;
    // virtAvail = readable bytes of the region (in memory) starting at rva (fileAvail..virtAvail reads as 0).
    bool Map(DWORD rva, uint64_t* off, uint64_t* fileAvail, uint64_t* virtAvail) const
    {
        if (m_flat) {   // SectionAlignment < page size: the image is mapped 1:1 (RVA == file offset)
            if (rva >= m_flatLimit) return false;
            *off = rva;
            *fileAvail = rva < m_fileSize ? m_fileSize - rva : 0;
            *virtAvail = m_flatLimit - rva;
            return true;
        }
        // O(log sections): binary search in the precomputed index (see BuildMapIndex).
        auto it = std::upper_bound(m_seg.begin(), m_seg.end(), static_cast<uint64_t>(rva),
                                   [](uint64_t v, const MapSeg& s) { return v < s.lo; });
        if (it != m_seg.begin() && rva < (--it)->hi) {
            const MapSec& s = m_map[it->owner];
            const uint64_t d = rva - s.va;
            if (d >= s.limit) return false;   // truncated section: the data is missing from the file
            *off = s.raw + d;
            *fileAvail = d < s.backed ? s.backed - d : 0;
            *virtAvail = s.limit - d;
            return true;
        }
        if (rva < m_hdrSize) {
            uint64_t hdrFile = std::min<uint64_t>(m_hdrSize, m_fileSize);
            *off = rva;
            *fileAvail = rva < hdrFile ? hdrFile - rva : 0;
            *virtAvail = m_hdrSize - rva;
            return true;
        }
        return false;
    }

    bool ReadRva(DWORD rva, void* dst, size_t n) const
    {
        if (n == 0) return true;
        uint64_t off = 0, fa = 0, va = 0;
        if (!Map(rva, &off, &fa, &va) || n > va) return false;
        size_t fromFile = static_cast<size_t>(std::min<uint64_t>(n, fa));
        if (fromFile && !m_fm.Read(off, dst, fromFile)) return false;
        if (fromFile < n) memset(static_cast<BYTE*>(dst) + fromFile, 0, n - fromFile);
        return true;
    }
    template <class T> bool ReadRvaT(DWORD rva, T* out) const { return ReadRva(rva, out, sizeof(T)); }

    bool ReadStrRva(DWORD rva, std::string* out, size_t maxLen = PeFile::kMaxNameLen) const
    {
        out->clear();
        uint64_t off = 0, fa = 0, va = 0;
        if (!Map(rva, &off, &fa, &va)) return false;
        uint64_t inFile = std::min(fa, va);
        size_t lim = static_cast<size_t>(std::min<uint64_t>(maxLen, inFile));
        if (lim && m_fm.ReadCStrA(off, lim, out)) return true;
        // The terminator may be in the zero-filled tail of the section (raw data shorter than virtual).
        if (inFile < va && inFile < maxLen) {
            std::string s(static_cast<size_t>(inFile), '\0');
            if (inFile && !m_fm.Read(off, &s[0], s.size())) return false;
            if (memchr(s.data(), 0, s.size())) s.resize(strlen(s.c_str()));
            *out = std::move(s);
            return true;
        }
        return false;
    }

    bool VaToRva(ULONGLONG va, DWORD* rva) const
    {
        if (va < info.imageBase || va - info.imageBase > 0xFFFFFFFFull) return false;
        *rva = static_cast<DWORD>(va - info.imageBase);
        return true;
    }

    // ---- headers ----
    // Returns false only for the fatal header errors listed in PeFile.h.
    bool ParseHeaders()
    {
        IMAGE_DOS_HEADER dos;
        if (!m_fm.ReadAt(0, &dos)) return Fail(util::Format(L"file too small for a DOS header (%llu bytes)", m_fileSize));
        if (dos.e_magic != IMAGE_DOS_SIGNATURE) return Fail(L"not a PE file (no MZ signature)");
        if (dos.e_lfanew < 0 || static_cast<uint64_t>(dos.e_lfanew) >= m_fileSize)
            return Fail(util::Format(L"invalid e_lfanew 0x%08lX (file size %llu)", static_cast<DWORD>(dos.e_lfanew), m_fileSize));
        if (static_cast<uint64_t>(dos.e_lfanew) + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER) > m_fileSize)
            return Fail(util::Format(L"file truncated: NT headers at 0x%08lX run past the end of the file (%llu bytes)",
                                     static_cast<DWORD>(dos.e_lfanew), m_fileSize));
        const uint64_t nt = static_cast<DWORD>(dos.e_lfanew);
        DWORD sig = 0;
        if (!m_fm.ReadAt(nt, &sig)) return Fail(L"cannot read the PE signature");
        if ((sig & 0xFFFF) == IMAGE_OS2_SIGNATURE || (sig & 0xFFFF) == IMAGE_OS2_SIGNATURE_LE)
            return Fail(util::Format(L"16-bit %s executable, not a PE file", (sig & 0xFFFF) == IMAGE_OS2_SIGNATURE ? L"NE" : L"LE"));
        if (sig != IMAGE_NT_SIGNATURE) return Fail(util::Format(L"no PE signature at e_lfanew 0x%08lX", static_cast<DWORD>(nt)));
        IMAGE_FILE_HEADER fh;
        if (!m_fm.ReadAt(nt + sizeof(DWORD), &fh)) return Fail(L"cannot read the COFF file header");
        info.machine = fh.Machine;
        info.numberOfSections = fh.NumberOfSections;
        info.timeDateStamp = fh.TimeDateStamp;
        info.characteristics = fh.Characteristics;
        info.isDll = (fh.Characteristics & IMAGE_FILE_DLL) != 0;

        const uint64_t oh = nt + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER);
        const WORD soh = fh.SizeOfOptionalHeader;
        WORD magic = 0;
        if (soh < sizeof(WORD) || !m_fm.ReadAt(oh, &magic)) return Fail(L"optional header missing or truncated");
        info.magic = magic;
        size_t ddOff = 0;
        const IMAGE_DATA_DIRECTORY* dd = nullptr;
        IMAGE_OPTIONAL_HEADER32 o32;
        IMAGE_OPTIONAL_HEADER64 o64;
        memset(&o32, 0, sizeof(o32));
        memset(&o64, 0, sizeof(o64));
        if (magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
            ddOff = offsetof(IMAGE_OPTIONAL_HEADER32, DataDirectory);
            if (soh < ddOff) return Fail(util::Format(L"SizeOfOptionalHeader too small (%u)", soh));
            if (!m_fm.Read(oh, &o32, std::min<size_t>(sizeof(o32), soh))) return Fail(L"optional header truncated");
            FillOptional(o32, info);
            dd = o32.DataDirectory;
        } else if (magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
            ddOff = offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory);
            if (soh < ddOff) return Fail(util::Format(L"SizeOfOptionalHeader too small (%u)", soh));
            if (!m_fm.Read(oh, &o64, std::min<size_t>(sizeof(o64), soh))) return Fail(L"optional header truncated");
            FillOptional(o64, info);
            info.is64 = true;
            dd = o64.DataDirectory;
        } else {
            return Fail(util::Format(L"unknown optional header magic 0x%04X", magic));
        }

        // From here on nothing is fatal: problems are recorded in errors and the parse continues.
        // The loader only uses NumberOfRvaAndSizes as an upper bound for the directory index.
        const DWORD room = static_cast<DWORD>((soh - ddOff) / sizeof(IMAGE_DATA_DIRECTORY));
        DWORD ndirs = std::min<DWORD>(info.numberOfRvaAndSizes, IMAGE_NUMBEROF_DIRECTORY_ENTRIES);
        if (info.numberOfRvaAndSizes > room) {
            Error(util::Format(L"NumberOfRvaAndSizes (%lu) does not fit in the optional header (%u bytes); using %lu",
                               info.numberOfRvaAndSizes, soh, std::min<DWORD>(ndirs, room)));
            ndirs = std::min<DWORD>(ndirs, room);
        } else if (info.numberOfRvaAndSizes > IMAGE_NUMBEROF_DIRECTORY_ENTRIES) {
            Warn(util::Format(L"NumberOfRvaAndSizes (%lu) is larger than %u; extra entries ignored",
                              info.numberOfRvaAndSizes, IMAGE_NUMBEROF_DIRECTORY_ENTRIES));
        }
        for (DWORD i = 0; i < ndirs; ++i) info.dataDirectory[i] = dd[i];

        // Section table (entries past the end of the file are dropped)
        const uint64_t secOff = oh + soh;
        uint64_t nsec = fh.NumberOfSections;
        if (!m_fm.InRange(secOff, nsec * sizeof(IMAGE_SECTION_HEADER))) {
            const uint64_t fit = secOff < m_fileSize ? (m_fileSize - secOff) / sizeof(IMAGE_SECTION_HEADER) : 0;
            Error(util::Format(L"section table (%llu entries at 0x%llX) runs past the end of the file; %llu entries read",
                               nsec, secOff, fit));
            nsec = fit;
        }
        // Raw table + PeSection list + mapping table (the index is charged in BuildMapIndex). The table comes
        // from the file (<= 65535 * 40 bytes), so this always fits the budget (>= 4 MB + 64 x file size).
        if (!m_mem.Charge(nsec * (sizeof(IMAGE_SECTION_HEADER) + sizeof(PeSection) + sizeof(MapSec)))) {
            KeyError(util::Format(L"section table (%llu entries) exceeds the memory budget; sections ignored", nsec));
            nsec = 0;
        }
        std::vector<IMAGE_SECTION_HEADER> sh(static_cast<size_t>(nsec));
        if (nsec && !m_fm.Read(secOff, sh.data(), sh.size() * sizeof(IMAGE_SECTION_HEADER))) {
            Error(L"cannot read the section table");
            sh.clear();
        }
        sections.reserve(sh.size());
        for (const IMAGE_SECTION_HEADER& s : sh) {
            PeSection ps;
            memcpy(ps.name, s.Name, IMAGE_SIZEOF_SHORT_NAME);
            ps.name[IMAGE_SIZEOF_SHORT_NAME] = '\0';
            ps.virtualAddress = s.VirtualAddress;
            ps.virtualSize = s.Misc.VirtualSize;
            ps.pointerToRawData = s.PointerToRawData;
            ps.sizeOfRawData = s.SizeOfRawData;
            ps.characteristics = s.Characteristics;
            sections.push_back(ps);
        }
        headersValid = true;

        const DWORD sa = info.sectionAlignment, fa = info.fileAlignment;
        m_hdrSize = info.sizeOfHeaders;
        if (sa == 0) {
            Error(L"invalid SectionAlignment (0); the image is treated as mapped 1:1");
            m_flat = true;
        } else {
            m_flat = sa < 0x1000;
        }
        if (m_flat) {
            m_flatLimit = std::max<uint64_t>(info.sizeOfImage, m_fileSize);
            for (size_t i = 0; i < sh.size(); ++i) {
                const IMAGE_SECTION_HEADER& s = sh[i];
                if (!s.PointerToRawData || !s.SizeOfRawData) continue;
                const uint64_t vs = s.Misc.VirtualSize ? s.Misc.VirtualSize : s.SizeOfRawData;
                const uint64_t need = std::min<uint64_t>(s.SizeOfRawData, vs);
                if (s.PointerToRawData >= m_fileSize || need > m_fileSize - s.PointerToRawData) {
                    Error(util::Format(L"section %u (%s) raw data 0x%lX+0x%llX exceeds the file size 0x%llX (truncated file)",
                                       static_cast<unsigned>(i), W(sections[i].name).c_str(), s.PointerToRawData, need, m_fileSize));
                    m_flatLimit = m_fileSize;   // nothing past the end of the file is readable
                }
            }
            return true;
        }

        m_map.reserve(sh.size());
        for (size_t i = 0; i < sh.size(); ++i) {
            const IMAGE_SECTION_HEADER& s = sh[i];
            const uint64_t vs = s.Misc.VirtualSize ? s.Misc.VirtualSize : s.SizeOfRawData;
            MapSec m;
            m.va = s.VirtualAddress;
            m.extent = AlignUp(vs, sa);
            m.raw = (fa >= 0x200) ? (s.PointerToRawData & ~0x1FFu) : s.PointerToRawData;
            m.backed = s.PointerToRawData ? std::min<uint64_t>(s.SizeOfRawData, m.extent) : 0;
            m.limit = m.extent;
            if (m.backed && (m.raw >= m_fileSize || m.backed > m_fileSize - m.raw)) {
                // Tolerate a raw size rounded past the end of file as long as the real data (VirtualSize) is present.
                const uint64_t need = std::min<uint64_t>(m.backed, vs);
                const uint64_t have = m.raw < m_fileSize ? m_fileSize - m.raw : 0;
                if (need > have) {
                    Error(util::Format(L"section %u (%s) raw data 0x%llX+0x%llX exceeds the file size 0x%llX (truncated file)",
                                       static_cast<unsigned>(i), W(sections[i].name).c_str(), m.raw, m.backed, m_fileSize));
                    m.limit = have;   // the missing part is unreadable, not zero
                }
                m.backed = have;
            }
            if (m.extent == 0) continue;
            m_map.push_back(m);
        }
        BuildMapIndex();
        return true;
    }

    // Builds m_seg: the RVA space covered by m_map, split into sorted, non-overlapping pieces, each owned by
    // the FIRST section (table order) covering it - the same answer the old linear scan gave, so overlapping
    // sections keep their meaning. Sweep line with a min-heap of the active section indices: O(n log n).
    void BuildMapIndex()
    {
        struct Ev { uint64_t x; uint32_t idx; bool start; };
        const size_t n = m_map.size();
        if (!n) return;
        if (!m_mem.Charge(n * (2 * sizeof(Ev) + 2 * sizeof(MapSeg) + sizeof(uint32_t) + 1))) {
            KeyError(util::Format(L"section index (%zu sections) exceeds the memory budget; sections ignored", n));
            return;
        }
        std::vector<Ev> ev;
        ev.reserve(2 * n);
        for (size_t i = 0; i < n; ++i) {
            ev.push_back({ m_map[i].va, static_cast<uint32_t>(i), true });
            ev.push_back({ m_map[i].va + m_map[i].extent, static_cast<uint32_t>(i), false });
        }
        std::sort(ev.begin(), ev.end(), [](const Ev& a, const Ev& b) { return a.x < b.x; });
        std::vector<char> active(n, 0);
        std::vector<uint32_t> heapStore;
        heapStore.reserve(n);
        std::priority_queue<uint32_t, std::vector<uint32_t>, std::greater<uint32_t>> heap(std::greater<uint32_t>(),
                                                                                            std::move(heapStore));
        m_seg.reserve(2 * n);
        size_t k = 0;
        while (k < ev.size()) {
            const uint64_t x = ev[k].x;
            for (; k < ev.size() && ev[k].x == x; ++k) {
                if (ev[k].start) { active[ev[k].idx] = 1; heap.push(ev[k].idx); }
                else active[ev[k].idx] = 0;
            }
            while (!heap.empty() && !active[heap.top()]) heap.pop();   // lazy removal of ended sections
            if (heap.empty() || k == ev.size()) continue;
            const uint64_t next = ev[k].x;
            const uint32_t owner = heap.top();
            if (!m_seg.empty() && m_seg.back().hi == x && m_seg.back().owner == owner) m_seg.back().hi = next;
            else m_seg.push_back({ x, next, owner });
        }
    }

    // ---- thunk arrays (import name table / delay import name table) ----
    enum class Thunks { Ok, Incomplete, Stop };   // Stop = a whole-file budget is exhausted

    void ImportBudgetError(bool memory)
    {
        if (m_importBudgetHit) return;
        m_importBudgetHit = true;
        if (memory)
            KeyError(util::Format(L"memory budget exhausted while reading imports (%llu bytes for a %llu-byte file); remaining imports skipped",
                                  m_mem.Limit(), m_fileSize));
        else
            KeyError(util::Format(L"import function budget exhausted (%llu functions for a %llu-byte file); remaining imports skipped",
                                  m_funcBudget, m_fileSize));
    }

    // iatFallback: the table is the IAT (no OriginalFirstThunk); bound entries (addresses) are detected.
    // Empty names are reported once per module (the first one) plus a count, not once per thunk.
    Thunks ReadThunks(DWORD rva, bool vaFormat, bool iatFallback, const std::string& dll, std::vector<PeImportFunc>* out,
                      bool delay)
    {
        DWORD emptyNames = 0;
        const Thunks r = ReadThunksImpl(rva, vaFormat, iatFallback, dll, out, delay, &emptyNames);
        if (emptyNames > 1) {
            if (delay) delayOk = false; else importsOk = false;
            if (ErrorsFull()) DropError();
            else Error(util::Format(L"%s: %lu imports have an empty name", W(dll).c_str(), emptyNames));
        }
        return r;
    }

    Thunks ReadThunksImpl(DWORD rva, bool vaFormat, bool iatFallback, const std::string& dll, std::vector<PeImportFunc>* out,
                          bool delay, DWORD* emptyNames)
    {
        auto report = [&](std::wstring m) { if (delay) DelayError(std::move(m)); else ImpError(std::move(m)); };
        const size_t tsz = info.is64 ? sizeof(ULONGLONG) : sizeof(DWORD);
        bool damaged = false;
        for (DWORD k = 0;; ++k) {
            if (k >= PeFile::kMaxFuncsPerModule) {
                report(util::Format(L"%s: more than %lu imported functions (unterminated thunk table?)", W(dll).c_str(), PeFile::kMaxFuncsPerModule));
                return Thunks::Incomplete;
            }
            DWORD trva = 0;
            ULONGLONG v = 0;
            if (!AddRva(rva, static_cast<uint64_t>(k) * tsz, &trva) || !ReadRva(trva, &v, tsz)) {
                report(util::Format(L"%s: import thunk %lu at RVA 0x%08lX is unreadable", W(dll).c_str(), k, trva));
                return Thunks::Incomplete;
            }
            if (v == 0) break;
            if (m_importFuncs >= m_funcBudget) {
                if (delay) delayOk = false; else importsOk = false;
                ImportBudgetError(false);
                return Thunks::Stop;
            }
            PeImportFunc f;
            const bool byOrd = info.is64 ? (v & IMAGE_ORDINAL_FLAG64) != 0 : (v & IMAGE_ORDINAL_FLAG32) != 0;
            if (byOrd) {
                f.byOrdinal = true;
                f.ordinal = static_cast<WORD>(v & 0xFFFF);
            } else {
                if (iatFallback && v >= info.sizeOfImage) {
                    report(util::Format(L"%s: no OriginalFirstThunk and the IAT is bound (entry 0x%llX is an address); "
                                     L"function names unavailable", W(dll).c_str(), v));
                    return Thunks::Incomplete;
                }
                DWORD nameRva = 0, strRva = 0;
                bool ok = vaFormat ? VaToRva(v, &nameRva) : (v <= 0xFFFFFFFFull);
                if (ok && !vaFormat) nameRva = static_cast<DWORD>(v);
                WORD hint = 0;
                if (!ok || !AddRva(nameRva, 2, &strRva) || !ReadRvaT(nameRva, &hint) || !ReadStrRva(strRva, &f.name)) {
                    report(util::Format(L"%s: import name %lu (thunk 0x%llX) is unreadable", W(dll).c_str(), k, v));
                    if (!m_mem.ChargeFailure()) { ImportBudgetError(true); return Thunks::Stop; }
                    return Thunks::Incomplete;
                }
                f.hint = hint;
                if (f.name.empty()) {
                    // only the first one is formatted (and only while there is room in Errors())
                    if (++*emptyNames == 1) {
                        if (ErrorsFull()) { if (delay) delayOk = false; else importsOk = false; DropError(); }
                        else report(util::Format(L"%s: import %lu (hint %u) has an empty name", W(dll).c_str(), k, hint));
                    }
                    damaged = true;
                }
            }
            if (!m_mem.Charge(MemBudget::Elem<PeImportFunc>() + MemBudget::Str(f.name.size()))) {
                if (delay) delayOk = false; else importsOk = false;
                ImportBudgetError(true);
                return Thunks::Stop;
            }
            ++m_importFuncs;
            out->push_back(std::move(f));
        }
        return damaged ? Thunks::Incomplete : Thunks::Ok;
    }

    // Charges one module entry (+ its name). false = stop the table (budget exhausted, error recorded).
    bool ChargeModule(const PeImportModule& m, bool delay)
    {
        if (m_mem.Charge(MemBudget::Elem<PeImportModule>() + MemBudget::Str(m.dllName.size()))) return true;
        if (delay) delayOk = false; else importsOk = false;
        ImportBudgetError(true);
        return false;
    }

    // Reads the DLL name of an import / delay import descriptor and charges the module.
    // false = stop the table (budget).
    bool ReadDllName(DWORD rva, DWORD index, bool delay, PeImportModule* m)
    {
        auto report = [&](std::wstring s) { if (delay) DelayError(std::move(s)); else ImpError(std::move(s)); };
        const wchar_t* kind = delay ? L"delay import" : L"import";
        if (!ReadStrRva(rva, &m->dllName)) {
            report(util::Format(L"%s descriptor %lu: DLL name (RVA 0x%08lX) is unreadable", kind, index, rva));
            m->incomplete = true;
            if (!m_mem.ChargeFailure()) { ImportBudgetError(true); return false; }
            return ChargeModule(*m, delay);
        }
        if (m->dllName.empty()) {
            report(util::Format(L"%s descriptor %lu: empty DLL name (RVA 0x%08lX)", kind, index, rva));
            m->incomplete = true;
        }
        return ChargeModule(*m, delay);
    }

    void ParseImports()
    {
        const IMAGE_DATA_DIRECTORY& d = Dir(IMAGE_DIRECTORY_ENTRY_IMPORT);
        if (!d.VirtualAddress) return;
        for (DWORD i = 0;; ++i) {
            if (i >= PeFile::kMaxImportModules) {
                ImpError(util::Format(L"more than %lu import descriptors; the rest is ignored", PeFile::kMaxImportModules));
                return;
            }
            IMAGE_IMPORT_DESCRIPTOR desc;
            DWORD rva = 0;
            if (!AddRva(d.VirtualAddress, static_cast<uint64_t>(i) * sizeof(desc), &rva) || !ReadRvaT(rva, &desc)) {
                if (i == 0) ImpError(util::Format(L"import directory (RVA 0x%08lX) is unreadable (outside the image or past the end of the file)", d.VirtualAddress));
                else ImpError(util::Format(L"import descriptor %lu is unreadable (unterminated table)", i));
                return;
            }
            // Same termination rule as the Windows loader.
            if (desc.Name == 0 || desc.FirstThunk == 0) return;
            PeImportModule m;
            if (!ReadDllName(desc.Name, i, false, &m)) return;
            const bool fallback = desc.OriginalFirstThunk == 0;
            const DWORD thunks = fallback ? desc.FirstThunk : desc.OriginalFirstThunk;
            const Thunks r = ReadThunks(thunks, false, fallback, m.dllName, &m.funcs, false);
            if (r != Thunks::Ok) m.incomplete = true;
            if (m.incomplete) importsOk = false;
            imports.push_back(std::move(m));
            if (r == Thunks::Stop) return;
        }
    }

    void ParseDelayImports()
    {
        const IMAGE_DATA_DIRECTORY& d = Dir(IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT);
        if (!d.VirtualAddress) return;
        for (DWORD i = 0;; ++i) {
            if (i >= PeFile::kMaxImportModules) {
                DelayError(util::Format(L"more than %lu delay import descriptors; the rest is ignored", PeFile::kMaxImportModules));
                return;
            }
            IMAGE_DELAYLOAD_DESCRIPTOR desc;
            DWORD rva = 0;
            if (!AddRva(d.VirtualAddress, static_cast<uint64_t>(i) * sizeof(desc), &rva) || !ReadRvaT(rva, &desc)) {
                if (i == 0) DelayError(util::Format(L"delay import directory (RVA 0x%08lX) is unreadable (outside the image or past the end of the file)", d.VirtualAddress));
                else DelayError(util::Format(L"delay import descriptor %lu is unreadable (unterminated table)", i));
                return;
            }
            if (desc.DllNameRVA == 0) return;
            // Old (VC6) format: addresses are VAs. It only ever existed for PE32; PE32+ values are RVAs.
            const bool vaFormat = !(desc.Attributes.AllAttributes & 1) && !info.is64;
            DWORD nameRva = desc.DllNameRVA, intRva = desc.ImportNameTableRVA;
            PeImportModule m;
            m.delayLoad = true;
            m.delayAttributes = desc.Attributes.AllAttributes;
            if (vaFormat && !VaToRva(desc.DllNameRVA, &nameRva)) {
                // Kept as an unnamed, incomplete module (consumers see that something is missing).
                DelayError(util::Format(L"delay import descriptor %lu: DLL name VA 0x%08lX is outside the image", i, desc.DllNameRVA));
                m.incomplete = true;
                if (!ChargeModule(m, true)) return;
                imports.push_back(std::move(m));
                continue;
            }
            if (!ReadDllName(nameRva, i, true, &m)) return;
            Thunks r = Thunks::Ok;
            if (!desc.ImportNameTableRVA) {
                Warn(util::Format(L"delay import %s has no import name table", W(m.dllName).c_str()));
            } else if (vaFormat && !VaToRva(desc.ImportNameTableRVA, &intRva)) {
                DelayError(util::Format(L"delay import %s: name table VA 0x%08lX is outside the image",
                                        W(m.dllName).c_str(), desc.ImportNameTableRVA));
                r = Thunks::Incomplete;
            } else {
                r = ReadThunks(intRva, vaFormat, false, m.dllName, &m.funcs, true);
            }
            if (r != Thunks::Ok) m.incomplete = true;
            if (m.incomplete) delayOk = false;
            imports.push_back(std::move(m));
            if (r == Thunks::Stop) return;
        }
    }

    // ---- exports ----
    // Reads up to 'count' table entries of 'elem' bytes at rva, but only the part backed by the file
    // (no allocation for zero-filled virtual space). *virtCount = entries addressable in the region.
    // The table is charged to the memory budget; *overBudget = true (and false returned) when it does not fit.
    template <class T>
    bool ReadTable(DWORD rva, DWORD count, std::vector<T>* out, uint64_t* virtCount, bool* overBudget)
    {
        out->clear();
        *virtCount = 0;
        uint64_t off = 0, fa = 0, va = 0;
        if (!Map(rva, &off, &fa, &va)) return false;
        *virtCount = va / sizeof(T);
        const uint64_t backed = std::min<uint64_t>(count, std::min(fa, va) / sizeof(T));
        if (!m_mem.Charge(backed * sizeof(T))) {
            *overBudget = true;
            return false;
        }
        out->resize(static_cast<size_t>(backed));
        if (backed && !m_fm.Read(off, out->data(), out->size() * sizeof(T))) {
            out->clear();
            return false;
        }
        return true;
    }

    void ExportBudgetError(bool memory)
    {
        if (m_exportBudgetHit) return;
        m_exportBudgetHit = true;
        exportsOk = false;
        if (memory)
            KeyError(util::Format(L"memory budget exhausted while reading exports (%llu bytes for a %llu-byte file); remaining exports skipped",
                                  m_mem.Limit(), m_fileSize));
        else
            KeyError(util::Format(L"export entry budget exhausted (%llu entries for a %llu-byte file); remaining exports skipped",
                                  m_exportBudget, m_fileSize));
    }

    void ParseExports()
    {
        const IMAGE_DATA_DIRECTORY& d = Dir(IMAGE_DIRECTORY_ENTRY_EXPORT);
        if (!d.VirtualAddress) return;
        IMAGE_EXPORT_DIRECTORY ed;
        if (!ReadRvaT(d.VirtualAddress, &ed)) {
            ExpError(util::Format(L"export directory (RVA 0x%08lX) is unreadable (outside the image or past the end of the file)", d.VirtualAddress));
            return;
        }
        ordinalBase = ed.Base;
        numExportFuncs = ed.NumberOfFunctions;
        DWORD nf = ed.NumberOfFunctions, nn = ed.NumberOfNames;
        if (nf > PeFile::kMaxExports) {
            ExpError(util::Format(L"export address table too large (%lu entries); only %lu read", nf, PeFile::kMaxExports));
            nf = PeFile::kMaxExports;
        }
        if (nn > PeFile::kMaxExports) {
            ExpError(util::Format(L"export name table too large (%lu entries); only %lu read", nn, PeFile::kMaxExports));
            nn = PeFile::kMaxExports;
        }
        // Ordinals are Base + index; a table that would wrap past 0xFFFFFFFF is cut there.
        const uint64_t maxSlots = 0x100000000ull - ed.Base;
        if (nf > maxSlots) {
            ExpError(util::Format(L"ordinal base 0x%08lX + %lu address table entries wraps past 0xFFFFFFFF; only %llu read",
                                  ed.Base, nf, maxSlots));
            nf = static_cast<DWORD>(maxSlots);
        }
        if (ed.Name) {
            bool fits;
            if (!ReadStrRva(ed.Name, &info.exportDllName)) {
                Warn(util::Format(L"export DLL name (RVA 0x%08lX) is unreadable", ed.Name));
                fits = m_mem.ChargeFailure();
            } else {
                fits = m_mem.Charge(MemBudget::Str(info.exportDllName.size()));
            }
            if (!fits) {
                info.exportDllName.clear();
                ExportBudgetError(true);
                return;
            }
        }

        // Address table: only the file-backed part is stored, slots in zero-filled space are empty (0).
        std::vector<DWORD> eat;
        bool overBudget = false;
        if (nf) {
            uint64_t virt = 0;
            if (!ReadTable(ed.AddressOfFunctions, nf, &eat, &virt, &overBudget)) {
                if (overBudget) { ExportBudgetError(true); return; }
                ExpError(util::Format(L"export address table (RVA 0x%08lX, %lu entries) is unreadable", ed.AddressOfFunctions, nf));
                nf = 0;
            } else if (nf > virt) {
                ExpError(util::Format(L"export address table (RVA 0x%08lX, %lu entries) runs past its section; %llu entries read",
                                      ed.AddressOfFunctions, nf, virt));
                nf = static_cast<DWORD>(virt);
            }
        }
        // Name pointer / ordinal tables: entries must come from the file (a zero name RVA is never valid).
        std::vector<DWORD> names;
        std::vector<WORD> ords;
        size_t nnUse = 0;
        if (nn) {
            uint64_t v1 = 0, v2 = 0;
            const bool okN = ReadTable(ed.AddressOfNames, nn, &names, &v1, &overBudget);
            const bool okO = okN && ReadTable(ed.AddressOfNameOrdinals, nn, &ords, &v2, &overBudget);
            if (overBudget) { ExportBudgetError(true); return; }
            if (!okN || !okO) {
                ExpError(util::Format(L"export %s table (RVA 0x%08lX, %lu entries) is unreadable",
                                      okN ? L"ordinal" : L"name", okN ? ed.AddressOfNameOrdinals : ed.AddressOfNames, nn));
            } else {
                nnUse = std::min(names.size(), ords.size());
                if (nnUse < nn)
                    ExpError(util::Format(L"export name / ordinal tables (%lu entries) are not fully present in the file; %zu read",
                                          nn, nnUse));
            }
        }
        // (slot, name index) pairs, sorted by slot then by name index
        std::vector<std::pair<DWORD, DWORD>> named;
        if (!m_mem.Charge(nnUse * sizeof(named[0]))) { ExportBudgetError(true); return; }
        named.reserve(nnUse);
        DWORD badOrd = 0;
        for (size_t j = 0; j < nnUse; ++j) {
            if (ords[j] >= nf) { ++badOrd; continue; }
            named.emplace_back(ords[j], static_cast<DWORD>(j));
        }
        if (badOrd) Warn(util::Format(L"%lu export name(s) refer to ordinals outside the address table", badOrd));
        std::sort(named.begin(), named.end());

        // Exact upper bound of the entries produced below (one per name, one per unnamed non-empty slot):
        // the result vector is reserved once (no growth slack / reallocation copy) and charged up front.
        // The reserve may take at most half of the remaining budget (the Elem<T>() = 2 * sizeof(T) rule):
        // the other half is left for the name / forwarder strings, so a huge table of long names still
        // yields its first entries instead of a reserve that leaves no room for a single string.
        uint64_t want = 0;
        for (size_t slot = 0, q = 0; slot < nf; ++slot) {
            if (slot >= eat.size() && q >= named.size()) break;
            uint64_t c = 0;
            for (; q < named.size() && named[q].first == slot; ++q) ++c;
            want += c ? c : (slot < eat.size() && eat[slot] ? 1 : 0);
        }
        const uint64_t byCount = std::min<uint64_t>(want, m_exportBudget);
        const uint64_t cap = std::min<uint64_t>(byCount, m_mem.Remaining() / MemBudget::Elem<PeExport>());
        (void)m_mem.Charge(cap * sizeof(PeExport));   // cap * sizeof <= Remaining() / 2: always fits
        exports.reserve(static_cast<size_t>(cap));
        // Called before every new entry: false = stop (entry count or memory budget reached).
        auto room = [&]() -> bool {
            if (exports.size() < cap) return true;
            ExportBudgetError(cap < byCount);
            return false;
        };

        const uint64_t fwdLo = d.VirtualAddress, fwdHi = fwdLo + d.Size;
        size_t p = 0;
        for (DWORD slot = 0; slot < nf; ++slot) {
            if (slot >= eat.size() && p >= named.size()) break;   // only empty slots left
            const DWORD rva = slot < eat.size() ? eat[slot] : 0;
            const bool hasName = p < named.size() && named[p].first == slot;
            if (!rva && !hasName) continue;
            const DWORD ordinal = ed.Base + slot;   // cannot wrap (nf limited above)
            const bool isFwd = rva && rva >= fwdLo && rva < fwdHi;
            std::string fwd;
            if (isFwd && !ReadStrRva(rva, &fwd)) {
                ExpError(util::Format(L"forwarder string of ordinal %lu (RVA 0x%08lX) is unreadable", ordinal, rva));
                if (!m_mem.ChargeFailure()) { ExportBudgetError(true); return; }
            }
            bool any = false;
            for (; p < named.size() && named[p].first == slot; ++p) {
                const DWORD j = named[p].second;
                std::string nm;
                if (!names[j] || !ReadStrRva(names[j], &nm) || nm.empty()) {
                    ExpError(util::Format(L"export name %lu (RVA 0x%08lX, ordinal %lu) is %s", j, names[j], ordinal,
                                          nm.empty() && names[j] ? L"unreadable or empty" : L"unreadable"));
                    if (!m_mem.ChargeFailure()) { ExportBudgetError(true); return; }
                    continue;
                }
                if (!room()) return;
                if (!m_mem.Charge(MemBudget::Str(nm.size()) + MemBudget::Str(fwd.size()))) { ExportBudgetError(true); return; }
                PeExport e;
                e.ordinal = ordinal;
                e.rva = rva;
                e.nameIndex = j < 0xFFFF ? static_cast<WORD>(j) : static_cast<WORD>(0xFFFF);
                e.name = std::move(nm);
                e.forwarder = fwd;
                e.isForwarder = isFwd;
                exports.push_back(std::move(e));
                any = true;
            }
            if (!any && rva) {
                if (!room()) return;
                if (!m_mem.Charge(MemBudget::Str(fwd.size()))) { ExportBudgetError(true); return; }
                PeExport e;
                e.ordinal = ordinal;
                e.rva = rva;
                e.forwarder = std::move(fwd);
                e.isForwarder = isFwd;
                exports.push_back(std::move(e));
            }
        }
    }

    // ---- informational directories ----
    void ParseBoundImports()
    {
        const IMAGE_DATA_DIRECTORY& d = Dir(IMAGE_DIRECTORY_ENTRY_BOUND_IMPORT);
        if (!d.VirtualAddress || !d.Size) return;
        // Every descriptor / forwarder reference is charged (element + name) to the memory budget, the whole
        // table is limited to kMaxBoundImports descriptors and kMaxBoundForwarderRefs references, and a
        // reference / descriptor that cannot be right (name offset 0 = the table itself, empty or unreadable
        // name) ends the table as corrupt: forged tables cannot reuse one name for millions of entries.
        // The charges go to the reference budget (m_refMem), never to the budget of imports / exports.
        auto report = [&](std::wstring m) { boundOk = false; Error(std::move(m)); };
        auto budgetError = [&] {
            boundOk = false;
            KeyError(util::Format(L"memory budget exhausted while reading bound imports (%llu bytes for a %llu-byte file)",
                                  m_refMem.Limit(), m_fileSize));
        };
        auto readName = [&](DWORD nameOff, std::string* out) -> bool {
            DWORD rva = 0;
            if (nameOff == 0 || !AddRva(d.VirtualAddress, nameOff, &rva) || !ReadStrRva(rva, out)) {
                (void)m_refMem.ChargeFailure();   // the table stops right after this, no need to test
                return false;
            }
            return !out->empty();
        };
        uint64_t pos = 0;
        DWORD refsTotal = 0;
        for (DWORD n = 0;; ++n) {
            if (n >= kMaxBoundImports) {
                report(util::Format(L"more than %lu bound import descriptors; the rest is ignored", kMaxBoundImports));
                return;
            }
            IMAGE_BOUND_IMPORT_DESCRIPTOR b;
            DWORD rva = 0;
            if (pos + sizeof(b) > d.Size) return;
            if (!AddRva(d.VirtualAddress, pos, &rva) || !ReadRvaT(rva, &b)) { report(L"bound import table is unreadable"); return; }
            pos += sizeof(b);
            if (b.TimeDateStamp == 0 && b.OffsetModuleName == 0) return;
            PeBoundImport bi;
            bi.timeDateStamp = b.TimeDateStamp;
            if (!readName(b.OffsetModuleName, &bi.dllName)) {
                report(util::Format(L"bound import descriptor %lu: module name (offset 0x%X) is unreadable or empty",
                                    n, b.OffsetModuleName));
                return;
            }
            if (!m_refMem.Charge(MemBudget::Elem<PeBoundImport>() + MemBudget::Str(bi.dllName.size()))) {
                budgetError();
                return;
            }
            for (WORD r = 0; r < b.NumberOfModuleForwarderRefs; ++r) {
                if (refsTotal >= kMaxBoundForwarderRefs) {
                    report(util::Format(L"more than %lu bound import forwarder references; the rest is ignored",
                                        kMaxBoundForwarderRefs));
                    bound.push_back(std::move(bi));
                    return;
                }
                ++refsTotal;
                IMAGE_BOUND_FORWARDER_REF fr;
                if (pos + sizeof(fr) > d.Size || !AddRva(d.VirtualAddress, pos, &rva) || !ReadRvaT(rva, &fr)) {
                    report(L"bound import forwarder reference is unreadable");
                    bound.push_back(std::move(bi));
                    return;
                }
                pos += sizeof(fr);
                std::string nm;
                if (!readName(fr.OffsetModuleName, &nm)) {
                    report(util::Format(L"bound import %s: forwarder reference %u name (offset 0x%X) is unreadable or empty",
                                        W(bi.dllName).c_str(), static_cast<unsigned>(r), fr.OffsetModuleName));
                    bound.push_back(std::move(bi));
                    return;
                }
                if (!m_refMem.Charge(MemBudget::Elem<std::pair<std::string, DWORD>>() + MemBudget::Str(nm.size()))) {
                    budgetError();
                    bound.push_back(std::move(bi));
                    return;
                }
                bi.forwarderRefs.emplace_back(std::move(nm), fr.TimeDateStamp);
            }
            bound.push_back(std::move(bi));
        }
    }

    void ParseClr()
    {
        const IMAGE_DATA_DIRECTORY& d = Dir(IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR);
        if (!d.VirtualAddress || !d.Size) return;
        info.isDotNet = true;
        IMAGE_COR20_HEADER c;
        if (!ReadRvaT(d.VirtualAddress, &c)) {
            clrOk = false;
            Error(util::Format(L"CLR header (RVA 0x%08lX) is unreadable", d.VirtualAddress));
            return;
        }
        info.clrFlags = c.Flags;
        info.clrMajorRuntime = c.MajorRuntimeVersion;
        info.clrMinorRuntime = c.MinorRuntimeVersion;
    }

    // Finds the entry with the given id (or the first id entry when id == ~0u) in the resource directory at
    // 'dirOff' (relative to the resource section). Returns 1 found, 0 not found, -1 unreadable.
    int FindResEntry(DWORD dirOff, DWORD id, DWORD* childOff, bool* isDir) const
    {
        const DWORD base = Dir(IMAGE_DIRECTORY_ENTRY_RESOURCE).VirtualAddress;
        IMAGE_RESOURCE_DIRECTORY rd;
        DWORD rva = 0;
        if (!AddRva(base, dirOff, &rva) || !ReadRvaT(rva, &rd)) return -1;
        const DWORD cnt = std::min<DWORD>(static_cast<DWORD>(rd.NumberOfNamedEntries) + rd.NumberOfIdEntries, kMaxResEntries);
        for (DWORD i = 0; i < cnt; ++i) {
            DWORD e[2] = {};
            if (!AddRva(base, static_cast<uint64_t>(dirOff) + sizeof(rd) + static_cast<uint64_t>(i) * sizeof(e), &rva) ||
                !ReadRva(rva, e, sizeof(e)))
                return -1;
            if (e[0] & 0x80000000u) continue;   // named entry
            if (id == ~0u || (e[0] & 0xFFFF) == id) {
                *childOff = e[1] & 0x7FFFFFFFu;
                *isDir = (e[1] & 0x80000000u) != 0;
                return 1;
            }
        }
        return 0;
    }

    // Manifest id order follows the loader (see PeFile.h): EXE 1, 2, 3; DLL 2, 3 (id 1 is ignored for DLLs).
    void ParseManifest()
    {
        const IMAGE_DATA_DIRECTORY& d = Dir(IMAGE_DIRECTORY_ENTRY_RESOURCE);
        if (!d.VirtualAddress) return;
        auto report = [&](std::wstring m) { resOk = false; Error(std::move(m)); };
        DWORD typeOff = 0;
        bool isDir = false;
        int r = FindResEntry(0, 24 /* RT_MANIFEST */, &typeOff, &isDir);
        if (r < 0) { report(L"resource directory is unreadable"); return; }
        if (r == 0 || !isDir) return;
        static const DWORD exeOrder[] = { 1, 2, 3 };
        static const DWORD dllOrder[] = { 2, 3 };
        const DWORD* order = info.isDll ? dllOrder : exeOrder;
        const int count = info.isDll ? 2 : 3;
        for (int k = 0; k < count; ++k) {
            DWORD nameOff = 0;
            r = FindResEntry(typeOff, order[k], &nameOff, &isDir);
            if (r < 0) { report(L"RT_MANIFEST resource directory is unreadable"); return; }
            if (r == 0 || !isDir) continue;
            DWORD langOff = 0;
            r = FindResEntry(nameOff, ~0u, &langOff, &isDir);
            if (r <= 0 || isDir) { report(util::Format(L"RT_MANIFEST #%lu is malformed", order[k])); continue; }
            IMAGE_RESOURCE_DATA_ENTRY de;
            DWORD rva = 0;
            if (!AddRva(d.VirtualAddress, langOff, &rva) || !ReadRvaT(rva, &de)) {
                report(util::Format(L"RT_MANIFEST #%lu data entry is unreadable", order[k]));
                continue;
            }
            if (de.Size > PeFile::kMaxManifestSize) {
                report(util::Format(L"RT_MANIFEST #%lu is too large (%lu bytes)", order[k], de.Size));
                continue;
            }
            if (!m_refMem.Charge(MemBudget::Str(de.Size))) {   // reference budget (parsed before bound imports)
                resOk = false;
                KeyError(util::Format(L"RT_MANIFEST #%lu (%lu bytes) exceeds the memory budget (%llu bytes for a %llu-byte file)",
                                      order[k], de.Size, m_refMem.Limit(), m_fileSize));
                return;
            }
            std::string data(de.Size, '\0');
            if (de.Size && !ReadRva(de.OffsetToData, &data[0], data.size())) {
                report(util::Format(L"RT_MANIFEST #%lu data (RVA 0x%08lX) is unreadable", order[k], de.OffsetToData));
                continue;
            }
            manifest = std::move(data);
            info.manifestId = order[k];
            return;
        }
    }

    const util::FileMap& m_fm;
    uint64_t m_fileSize;
    std::vector<MapSec> m_map;
    bool m_flat = false;
    uint64_t m_flatLimit = 0;
    uint64_t m_hdrSize = 0;
    std::vector<MapSeg> m_seg;          // RVA lookup index over m_map (BuildMapIndex)
    // whole-file budgets; declared in this order on purpose (the constructor derives them from m_fileSize)
    uint64_t m_funcBudget;
    uint64_t m_exportBudget;
    MemBudget m_mem;                    // imports, delay imports, exports, section table / index
    MemBudget m_refMem;                 // manifest, bound imports (informational tables)
    uint64_t m_droppedErrors = 0;       // errors not stored because Errors() was full
    uint64_t m_importFuncs = 0;
    bool m_importBudgetHit = false;
    bool m_exportBudgetHit = false;
};

} // namespace

void PeFile::Reset()
{
    m_path.clear();
    m_err.clear();
    m_headersValid = false;
    m_info = PeInfo();
    m_sections.clear();
    m_imports.clear();
    m_exports.clear();
    m_ordinalBase = 0;
    m_numExportFuncs = 0;
    m_manifest.clear();
    m_bound.clear();
    m_warnings.clear();
    m_errors.clear();
    m_importsComplete = m_delayComplete = m_exportsComplete = false;
    m_resourcesComplete = m_clrComplete = m_boundComplete = false;
    m_memCharged = 0;
    m_refMemCharged = 0;
}

bool PeFile::Fail(const std::wstring& msg)
{
    m_err = msg;
    return false;
}

bool PeFile::Load(const std::wstring& path, std::wstring* err)
{
    Reset();
    if (err) err->clear();
    bool ok = false;
    try {
        m_path = path;
        util::FileMap fm;
        bool opened;
        if (WantNoRedirect(path)) {
            util::Wow64FsRedirectGuard guard;
            opened = fm.Open(path);
        } else {
            opened = fm.Open(path);
        }
        if (!opened) {
            const DWORD e = fm.LastError();
            if (e == ERROR_FILE_INVALID)
                Fail(L"cannot map the file (empty file?)");
            else
                Fail(util::Format(L"cannot open the file: %s (error %lu)", SysMessage(e).c_str(), e));
        } else {
            Parser p(fm);
            ok = p.Run();
            fm.Close();
            m_headersValid = p.headersValid;
            m_info = std::move(p.info);
            m_sections = std::move(p.sections);
            m_imports = std::move(p.imports);
            m_exports = std::move(p.exports);
            m_ordinalBase = p.ordinalBase;
            m_numExportFuncs = p.numExportFuncs;
            m_manifest = std::move(p.manifest);
            m_bound = std::move(p.bound);
            m_warnings = std::move(p.warnings);
            m_errors = std::move(p.errors);
            m_memCharged = p.MemoryCharged();
            m_refMemCharged = p.RefMemoryCharged();
            if (ok) {
                m_importsComplete = p.importsOk;
                m_delayComplete = p.delayOk;
                m_exportsComplete = p.exportsOk;
                m_resourcesComplete = p.resOk;
                m_clrComplete = p.clrOk;
                m_boundComplete = p.boundOk;
            } else {
                Fail(p.err);
            }
        }
    } catch (const std::bad_alloc&) {
        ok = false;
        m_importsComplete = m_delayComplete = m_exportsComplete = false;
        m_resourcesComplete = m_clrComplete = m_boundComplete = false;
        Fail(L"out of memory while parsing the file");
    }
    if (!ok && err) *err = m_err;
    return ok;
}

const wchar_t* PeFile::MachineName(WORD machine)
{
    switch (machine) {
    case IMAGE_FILE_MACHINE_I386:  return L"x86";
    case IMAGE_FILE_MACHINE_AMD64: return L"x64";
    case 0xAA64:                   return L"ARM64";
    case 0xA641:                   return L"ARM64EC";
    case 0xA64E:                   return L"ARM64X";
    case IMAGE_FILE_MACHINE_ARM:   return L"ARM";
    case IMAGE_FILE_MACHINE_ARMNT: return L"ARMNT";
    case IMAGE_FILE_MACHINE_IA64:  return L"IA64";
    case 0x0EBC:                   return L"EBC";
    case IMAGE_FILE_MACHINE_UNKNOWN: return L"unknown(0)";
    default:                       return L"unknown";
    }
}

const wchar_t* PeFile::SubsystemName(WORD subsystem)
{
    switch (subsystem) {
    case IMAGE_SUBSYSTEM_NATIVE:                   return L"Native";
    case IMAGE_SUBSYSTEM_WINDOWS_GUI:              return L"GUI";
    case IMAGE_SUBSYSTEM_WINDOWS_CUI:              return L"Console";
    case IMAGE_SUBSYSTEM_OS2_CUI:                  return L"OS/2 Console";
    case IMAGE_SUBSYSTEM_POSIX_CUI:                return L"POSIX Console";
    case IMAGE_SUBSYSTEM_NATIVE_WINDOWS:           return L"Native Win9x driver";
    case IMAGE_SUBSYSTEM_WINDOWS_CE_GUI:           return L"Windows CE GUI";
    case IMAGE_SUBSYSTEM_EFI_APPLICATION:          return L"EFI Application";
    case IMAGE_SUBSYSTEM_EFI_BOOT_SERVICE_DRIVER:  return L"EFI Boot Service Driver";
    case IMAGE_SUBSYSTEM_EFI_RUNTIME_DRIVER:       return L"EFI Runtime Driver";
    case IMAGE_SUBSYSTEM_EFI_ROM:                  return L"EFI ROM";
    case IMAGE_SUBSYSTEM_XBOX:                     return L"Xbox";
    case IMAGE_SUBSYSTEM_WINDOWS_BOOT_APPLICATION: return L"Windows Boot Application";
    default:                                       return L"Unknown";
    }
}
