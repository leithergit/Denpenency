// Sxs.h - side-by-side (activation context) DLL redirection for a PE (T5). Pure Win32 + STL, no UI.
//
// How a context is built (SxsContext::ForPe), without ever loading the analysed PE:
//   1. the manifest bytes (PeFile::Manifest() for the RT_MANIFEST id that applies - 1 for an EXE,
//      2 for a DLL - or, for an EXE without an embedded manifest, "<exe>.manifest") are written to a
//      unique temp file "%TEMP%\dw<pid>_<n>.manifest";
//   2. CreateActCtxW(lpSource = temp file, ACTCTX_FLAG_ASSEMBLY_DIRECTORY_VALID = directory of the PE,
//      ACTCTX_FLAG_PROCESSOR_ARCHITECTURE_VALID = architecture of the TARGET); the temp file is deleted;
//   3. all assemblies / files of the context are enumerated with QueryActCtxW
//      (ActivationContextDetailedInformation, AssemblyDetailedInformationInActivationContext,
//       FileInformationInAssemblyOfAssemblyInActivationContext) into an immutable table
//      dll name -> full path (%windir%\WinSxS\<assembly dir>\<dll> for WinSxS assemblies, the manifest
//      directory for private assemblies, the PE directory for files of the PE's own manifest).
//      Current Windows (observed on 10.0.26300) reports ulFileCount == 0 for WinSxS assemblies such as
//      Common-Controls and for private assemblies. Then only the files the assembly's manifest declares
//      (<file name=".."/>) are taken, like the loader:
//        - root assembly (the PE's own manifest): its <file> entries, in the PE directory;
//        - other assemblies: the <file> entries of the manifest QueryActCtxW reports
//          (lpAssemblyManifestPath: a *.manifest <= 1 MB, or a private "<name>.dll" whose RT_MANIFEST id 1 is
//          read with a bounded ReadFile-based resource walk - never loaded), in the assembly directory;
//        - last resort, ONLY for system assemblies in %windir%\WinSxS\<dir> whose component manifest
//          cannot be read or parsed (e.g. compressed): the *.dll files of that directory.
//      A private assembly with no readable declaration gets no redirects (an undeclared DLL that happens
//      to sit in the assembly directory is never redirected).
//      Limits: at most 512 <file> entries per manifest / 512 DLLs per WinSxS directory are used; when the cap
//      cuts a list, Error() says so (the context itself is still returned). XML entities in attribute values
//      (&amp; &lt; &gt; &quot; &apos; &#N; &#xN;) are decoded in the XML scan, like the OS does.
//   Nothing is ever activated (ActivateActCtx is not used), so other threads are not affected.
//   4. fallback when CreateActCtxW fails or gives assemblies of the wrong architecture (e.g. a
//      cross-bitness query that the OS answers with the tool's architecture; an x86 target analysed by
//      the x64 tool fails with ERROR_INVALID_PARAMETER (87)): a minimal XML parse of the
//      <dependentAssembly><assemblyIdentity .../> entries, then per reference (T16-D1):
//        - with a publicKeyToken: a scan of %windir%\WinSxS for "<arch>_<name>_<publicKeyToken>_<version>_..."
//          directories (highest version with the same major version), then private probing;
//        - without a publicKeyToken: private probing first, the WinSxS scan as last resort;
//        - private probing = the loader's order in the PE directory ("<lang>\" subdirectories first for a
//          culture-specific reference): <name>.dll (RT_MANIFEST id 1), <name>.manifest, <name>\<name>.dll,
//          <name>\<name>.manifest; the first manifest found must match the reference identity (exact version,
//          architecture, token, language) or the search stops with a note in Error(); its <file> entries are
//          redirected and its own references are followed (duplicates / cycles skipped, at most 64 UNIQUE
//          references in total, more than 64 references in one manifest: the rest is dropped - both with a
//          note in Error()). The files of the PE's own manifest come first (like the root assembly of a real
//          context). An assembly found in WinSxS is not parsed for nested references (known limitation).
//      No publisher policy / .config redirect is applied. Result flagged with FromWinSxSScan().
//
// Thread safety: SxsContext is immutable after ForPe() and may be shared between threads
// (std::shared_ptr<const SxsContext>). The activation context handle is released in the destructor.
#pragma once
#include <windows.h>
#include <memory>
#include <string>
#include <vector>

// RAII owner of an activation context handle. Copy = AddRefActCtx, destruction = ReleaseActCtx.
class ActCtx {
public:
    ActCtx() = default;
    explicit ActCtx(HANDLE owned) : m_h(owned == INVALID_HANDLE_VALUE ? nullptr : owned) {}
    ActCtx(const ActCtx& o);
    ActCtx& operator=(const ActCtx& o);
    ActCtx(ActCtx&& o) noexcept : m_h(o.m_h) { o.m_h = nullptr; }
    ActCtx& operator=(ActCtx&& o) noexcept;
    ~ActCtx() { Reset(); }
    void Reset();
    HANDLE Get() const { return m_h; }
    bool Valid() const { return m_h != nullptr; }
private:
    HANDLE m_h = nullptr;
};

struct SxsFile {
    std::wstring assembly;   // assembly name ("Microsoft.Windows.Common-Controls"); root manifest: its own name
    std::wstring version;    // assembly version as resolved by the OS ("6.0.26100.4202"), may be empty
    std::wstring dllName;    // file name as written in the manifest ("comctl32.dll")
    std::wstring path;       // full path of the redirected file
    bool rootAssembly = false;   // file declared in the PE's own manifest
};

struct SxsAssemblyIdentity {   // <assemblyIdentity> of a <dependentAssembly>
    std::wstring name, version, publicKeyToken, processorArchitecture, type, language;
};

class SxsContext {
public:
    // pePath: full path of the PE; manifest: raw RT_MANIFEST bytes that apply (may be empty: then, for an
    // EXE, "<pePath>.manifest" is tried); isDll: DLL or EXE; machine: target IMAGE_FILE_MACHINE_*.
    // Returns nullptr when there is no manifest at all (no error). 'err' gets a diagnostic when the OS
    // refused the manifest (the WinSxS-scan fallback is still returned in that case). An external
    // "<exe>.manifest" that exists but is larger than 1 MB (or unreadable) gives an empty context (no
    // redirects) whose Error() - and 'err' - says so.
    static std::shared_ptr<const SxsContext> ForPe(const std::wstring& pePath, const std::string& manifest,
                                                   bool isDll, WORD machine, std::wstring* err = nullptr);
    // Same, from a manifest file / bytes directly (tests, -sxsentries on a .manifest file).
    static std::shared_ptr<const SxsContext> FromManifest(const std::string& manifest, const std::wstring& assemblyDir,
                                                          WORD machine, std::wstring* err = nullptr);

    // Redirected path of a DLL (plain file name, case-insensitive), or false.
    bool FindDll(const std::wstring& dllName, std::wstring* path, const SxsFile** file = nullptr) const;
    const std::vector<SxsFile>& Files() const { return m_files; }
    const std::vector<SxsAssemblyIdentity>& Dependencies() const { return m_deps; }   // parsed from the XML
    bool FromWinSxSScan() const { return m_scan; }      // fallback was used
    HANDLE Handle() const { return m_ctx.Get(); }       // nullptr for the fallback
    const std::wstring& Error() const { return m_error; }
    WORD Machine() const { return m_machine; }

    SxsContext() = default;
private:
    // rootFiles / rootName: <file> entries and name of the PE's own manifest (from the XML parse).
    bool BuildFromActCtx(const std::wstring& assemblyDir, const std::vector<std::wstring>& rootFiles,
                         const std::wstring& rootName);
    void BuildFromScan(const std::wstring& assemblyDir);   // fallback, see step 4 above

    ActCtx m_ctx;
    WORD m_machine = 0;
    bool m_scan = false;
    std::vector<SxsFile> m_files;
    std::vector<SxsAssemblyIdentity> m_deps;
    std::wstring m_error;
};

namespace sxs {

// Manifest bytes -> text (UTF-8 / UTF-16LE / UTF-16BE, with or without BOM; invalid UTF-8 -> ANSI code page).
std::wstring ManifestToText(const std::string& bytes);
// Reads "<file>" (e.g. an external .manifest), at most 'maxBytes'. No locking beyond the read itself.
bool ReadSmallFile(const std::wstring& path, std::string* out, size_t maxBytes = 1u << 20);
// Minimal, bounds safe XML scan of <dependentAssembly><assemblyIdentity> elements (namespace prefixes ok).
std::vector<SxsAssemblyIdentity> ParseDependencies(const std::wstring& manifestText);
// "%windir%\WinSxS\<dir>" of the best matching installed assembly that contains 'dllName' (empty: none).
std::wstring FindInWinSxS(const SxsAssemblyIdentity& id, WORD machine, const std::wstring& dllName);
// Architecture prefix of WinSxS directory names for a machine ("amd64", "x86", "arm64", ...).
const wchar_t* ArchPrefix(WORD machine);

} // namespace sxs
