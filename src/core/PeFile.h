// PeFile.h - read-only PE (PE32 / PE32+) parser (T3). Namespace: global (PLAN §1.3 contract).
// No UI code. The file is mapped only for the duration of Load(); afterwards no handle or view is held,
// so the analysed file is never locked.
//
// Robustness: every RVA / count / string is bounds checked, all reads go through util::FileMap's
// SEH-protected helpers and every loop has an upper bound. Work and memory per file are bounded by
// whole-file budgets that are charged BEFORE anything is allocated:
//   - two memory budgets, charged for every stored element (sizeof) plus its string heap (long strings
//     only; SSO strings are free), for temporary tables (export address / name / ordinal tables, section
//     table, RVA index) and for every failed string read (kMaxNameLen, which bounds the scanning work):
//       main budget min(kMaxParseMemory, 64 * fileSize + 4 MB): imports, delay imports, exports, sections;
//       reference budget min(kMaxRefParseMemory, 64 * fileSize + 4 MB): manifest and bound imports.
//     The informational tables therefore can never starve the dependency tables (or vice versa). Within the
//     main budget the parse order is imports, delay imports, exports (an exhausted budget stays exhausted,
//     so a table read later is cut first); within the reference budget the manifest is read before the
//     bound imports;
//   - count budgets for total import functions and total export entries (scaled by the file size).
// Tables that share / overlap offsets therefore cannot multiply memory without limit: an exhausted budget
// makes the affected table incomplete (see the error policy). The bound is on the parsed data; the error /
// warning lists are capped separately (256 entries each, names in messages shortened to 256 chars). The
// last 16 error slots are reserved for budget / out-of-memory errors and a final "N more error(s) not
// listed" note, so the reason a table was cut is always visible; an empty import name is reported once per
// module (plus a count), not once per thunk.
// RVA -> file offset lookups use a sorted section index (O(log sections)).
// Corrupt input never crashes or hangs.
//
// Error policy (DECISIONS.md 2026-11-12 "PE 损坏文件策略"):
//   fatal (Load() == false, LastError() set): cannot open / map, not MZ, e_lfanew outside the file,
//     NT headers truncated, no "PE\0\0" (incl. NE / LE), unknown optional header magic, SizeOfOptionalHeader
//     smaller than the fixed part of the optional header, optional header unreadable, out of memory.
//   everything else is per directory: Load() returns true, the parsed part is kept, the problem goes to
//     Errors() and the matching *Complete() flag becomes false:
//     - header level (HeadersValid() stays true): NumberOfRvaAndSizes larger than SizeOfOptionalHeader
//       allows (truncated to min(N, 16, room)), section table partly outside the file (truncated),
//       SectionAlignment 0 (mapped flat), section raw data past the end of the file (the missing part is
//       unreadable instead of zero filled, so the directories living there report their own errors).
//     - imports / delay imports: unreadable descriptor / name / thunk, empty DLL name, table limits or
//       budgets exceeded -> that module gets PeImportModule::incomplete (or the table stops there);
//       modules parsed before stay. ImportsComplete() / DelayImportsComplete().
//     - exports: tables not (fully) readable, counts above the limits / budgets, unreadable name or
//       forwarder strings, ordinal wrap-around (Base + index > 0xFFFFFFFF) -> ExportsComplete() false.
//       T6: treat a missing export of an incomplete table as "unknown", not "not found".
//     - resources / manifest, CLR header, bound imports: ResourcesComplete(), ClrComplete(),
//       BoundImportsComplete().
//   Warnings() are informational (file still fully understood): NumberOfRvaAndSizes > 16 that fits,
//     export names referring to ordinals outside the EAT, delay import without a name table, bound IAT
//     entries in an import table without OriginalFirstThunk, ...
//   Load() == true therefore does NOT mean the file is intact: check HasErrors() / the *Complete() flags.
//   After a failed Load() the data parsed so far stays available; HeadersValid() tells whether Info() /
//   Sections() are meaningful.
//
// Known differences from the loader's view of the image (accepted, none of them can crash or hang; T17a):
//   SizeOfHeaders is not clamped to the first section's VA, SizeOfRawData is not rounded up to
//   FileAlignment, and overlapping sections resolve to the first section in table order. Real-world images
//   do not rely on any of this (a -scan of System32 parses every file the same way).
//
// Manifest (RT_MANIFEST) ids, matching the loader:
//   1 = CREATEPROCESS_MANIFEST_RESOURCE_ID: process default activation context of an EXE (ignored for DLLs).
//   2 = ISOLATIONAWARE_MANIFEST_RESOURCE_ID: activation context a DLL's static imports are resolved in.
//   3 = ISOLATIONAWARE_NOSTATICIMPORT_MANIFEST_RESOURCE_ID: only used by ISOLATION_AWARE_ENABLED code
//       (delay-load / LoadLibrary), never for static imports.
//   Lookup order: EXE 1, 2, 3; DLL 2, 3 (id 1 ignored). Manifest() holds the first one found and
//   PeInfo::manifestId tells which. T5: use it for static import resolution only when
//   manifestId == (isDll ? 2 : 1).
//
// WOW64: paths below %windir%\System32 (also as "\\?\", "\\.\", "\??\", 8.3 short or relative forms) are
// opened with file system redirection disabled. subst drives, junctions / symlinks and UNC admin shares
// (\\host\C$\Windows\System32) pointing at System32 are NOT recognised (they get the redirected view).
#pragma once
#include <windows.h>
#include <string>
#include <vector>

struct PeImportFunc {
    std::string name;          // empty when imported by ordinal (or when the name string was empty / unreadable)
    WORD  hint = 0;            // hint (by-name imports only)
    WORD  ordinal = 0;         // ordinal (by-ordinal imports only)
    bool  byOrdinal = false;
};

struct PeImportModule {
    std::string dllName;       // as written in the import table (original case); may be empty if corrupt
    bool  delayLoad = false;
    DWORD delayAttributes = 0; // IMAGE_DELAYLOAD_DESCRIPTOR::Attributes (1 = RvaBased); 0 for static imports
    std::vector<PeImportFunc> funcs;
    bool  incomplete = false;  // funcs (or dllName) could not be read completely; see PeFile::Errors()
};

struct PeExport {
    DWORD ordinal = 0;         // biased ordinal (Base + index); never wraps (such slots are dropped)
    DWORD rva = 0;             // address table entry (for forwarders: RVA of the forwarder string)
    WORD  nameIndex = 0xFFFF;  // index into the name pointer table (the "hint"); 0xFFFF = no name / >= 65535
    std::string name;          // empty = exported by ordinal only
    std::string forwarder;     // "DLL.Func" / "DLL.#123" when the RVA lies inside the export directory
    bool  isForwarder = false; // RVA lies inside the export directory; forwarder empty = string unreadable
};

struct PeBoundImport {         // informational only
    std::string dllName;
    DWORD timeDateStamp = 0;
    std::vector<std::pair<std::string, DWORD>> forwarderRefs;   // (dll name, timestamp)
};

struct PeSection {
    char  name[9] = {};        // NUL terminated copy of the 8-byte name
    DWORD virtualAddress = 0, virtualSize = 0, pointerToRawData = 0, sizeOfRawData = 0, characteristics = 0;
};

struct PeInfo {
    WORD  machine = 0;
    bool  is64 = false;        // PE32+
    bool  isDll = false;
    bool  isDotNet = false;    // CLR header (COM descriptor directory) present
    WORD  subsystem = 0, characteristics = 0, dllCharacteristics = 0;
    ULONGLONG imageBase = 0;
    DWORD sizeOfImage = 0, entryPoint = 0, checksum = 0, timeDateStamp = 0;
    ULONGLONG fileSize = 0;

    // additions to the §1.3 contract
    WORD  magic = 0;           // 0x10B / 0x20B
    WORD  numberOfSections = 0;
    BYTE  majorLinkerVersion = 0, minorLinkerVersion = 0;
    WORD  majorOsVersion = 0, minorOsVersion = 0;
    WORD  majorImageVersion = 0, minorImageVersion = 0;
    WORD  majorSubsystemVersion = 0, minorSubsystemVersion = 0;
    DWORD sectionAlignment = 0, fileAlignment = 0, sizeOfHeaders = 0, sizeOfCode = 0;
    ULONGLONG sizeOfStackReserve = 0, sizeOfStackCommit = 0, sizeOfHeapReserve = 0, sizeOfHeapCommit = 0;
    DWORD numberOfRvaAndSizes = 0; // raw header value; only min(this, 16, room in the optional header) are used
    IMAGE_DATA_DIRECTORY dataDirectory[IMAGE_NUMBEROF_DIRECTORY_ENTRIES] = {};
    DWORD clrFlags = 0;        // IMAGE_COR20_HEADER::Flags (COMIMAGE_FLAGS_*) when isDotNet
    WORD  clrMajorRuntime = 0, clrMinorRuntime = 0;
    DWORD manifestId = 0;      // RT_MANIFEST resource id that was read (1/2/3), 0 = none (see header comment)
    std::string exportDllName; // name stored in the export directory (may be empty)
};

class PeFile {
public:
    // Per-table hard limits (exceeding one makes that table incomplete, see the error policy).
    static const DWORD kMaxImportModules = 4096;
    static const DWORD kMaxFuncsPerModule = 65536;
    static const DWORD kMaxExports = 1u << 20;
    static const DWORD kMaxNameLen = 0x8000;
    static const DWORD kMaxManifestSize = 4u << 20;
    // Whole-file count budgets: min(cap, fileSize / 4 + 65536).
    static const DWORD kMaxTotalImportFuncs = 1u << 20;        // static + delay, all modules
    static const DWORD kMaxTotalExportEntries = 1u << 20;      // stored export entries
    // Shared memory budget for everything the parser stores or allocates temporarily (see the header
    // comment): min(kMaxParseMemory, 64 * fileSize + 4 MB). Exceeding it marks the table being read
    // incomplete with a "memory budget exhausted" error.
    static const DWORD kMaxParseMemory = 40u << 20;
    // Separate reference budget of the informational tables (manifest, bound imports): min(kMaxRefParseMemory,
    // 64 * fileSize + 4 MB). Worst case per file: kMaxParseMemory + kMaxRefParseMemory charged.
    static const DWORD kMaxRefParseMemory = 8u << 20;
    // Superseded by kMaxParseMemory (no longer used by the parser); kept for source compatibility.
    static const DWORD kMaxTotalNameBytes = 64u << 20;

    PeFile() = default;

    // Parses the file. Returns false only on a header level error (see the error policy) and stores a
    // message in *err (if not null) and LastError(). true does not mean "intact": see HasErrors().
    // Paths below %windir%\System32 are opened with WOW64 file system redirection disabled (a Win32 build
    // then sees the real 64-bit System32, matching what the user typed); use %windir%\SysWOW64 for the
    // 32-bit view. The mapping is released before Load() returns.
    bool Load(const std::wstring& path, std::wstring* err);

    bool HeadersValid() const { return m_headersValid; }
    const std::wstring& Path() const { return m_path; }
    const std::wstring& LastError() const { return m_err; }

    const PeInfo& Info() const { return m_info; }
    const std::vector<PeSection>& Sections() const { return m_sections; }
    // Static imports first (table order), then delay-load imports (table order).
    const std::vector<PeImportModule>& Imports() const { return m_imports; }
    // Sorted by ordinal; an ordinal exported under several names appears once per name.
    const std::vector<PeExport>& Exports() const { return m_exports; }
    DWORD OrdinalBase() const { return m_ordinalBase; }
    DWORD NumberOfExportFunctions() const { return m_numExportFuncs; }   // EAT size from the header (incl. empty slots)
    // Raw RT_MANIFEST bytes (usually UTF-8, possibly with BOM); empty when none.
    const std::string& Manifest() const { return m_manifest; }
    const std::vector<PeBoundImport>& BoundImports() const { return m_bound; }
    const std::vector<std::wstring>& Warnings() const { return m_warnings; }

    // Per-directory damage (data parsed before the problem is kept). Capped at 256 entries.
    const std::vector<std::wstring>& Errors() const { return m_errors; }
    bool HasErrors() const { return !m_errors.empty(); }
    // Completeness of each directory; true when the directory is absent or was read completely.
    // All false after a failed Load().
    bool ImportsComplete() const { return m_importsComplete; }
    bool DelayImportsComplete() const { return m_delayComplete; }
    bool ExportsComplete() const { return m_exportsComplete; }
    bool ResourcesComplete() const { return m_resourcesComplete; }   // resource walk / manifest
    bool ClrComplete() const { return m_clrComplete; }
    bool BoundImportsComplete() const { return m_boundComplete; }
    // Bytes charged against the main memory budget (imports / exports / sections) by the last Load()
    // (diagnostics / calibration); <= kMaxParseMemory.
    unsigned long long ParseMemoryCharged() const { return m_memCharged; }
    // Bytes charged against the reference budget (manifest / bound imports); <= kMaxRefParseMemory.
    unsigned long long RefMemoryCharged() const { return m_refMemCharged; }

    // Helpers for display.
    static const wchar_t* MachineName(WORD machine);     // "x64", "x86", "ARM64", ... or "unknown"
    static const wchar_t* SubsystemName(WORD subsystem); // "GUI", "Console", ...

private:
    void Reset();
    bool Fail(const std::wstring& msg);

    std::wstring m_path;
    std::wstring m_err;
    bool m_headersValid = false;
    PeInfo m_info;
    std::vector<PeSection> m_sections;
    std::vector<PeImportModule> m_imports;
    std::vector<PeExport> m_exports;
    DWORD m_ordinalBase = 0;
    DWORD m_numExportFuncs = 0;
    std::string m_manifest;
    std::vector<PeBoundImport> m_bound;
    std::vector<std::wstring> m_warnings;
    std::vector<std::wstring> m_errors;
    bool m_importsComplete = false;
    bool m_delayComplete = false;
    bool m_exportsComplete = false;
    bool m_resourcesComplete = false;
    bool m_clrComplete = false;
    bool m_boundComplete = false;
    unsigned long long m_memCharged = 0;
    unsigned long long m_refMemCharged = 0;
};
