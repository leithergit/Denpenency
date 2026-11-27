// Sxs.cpp - see Sxs.h (T5).
#include "core/Sxs.h"
#include "util/Path.h"
#include "util/Str.h"
#include <algorithm>
#include <cstddef>
#include <cstring>

// ---------------------------------------------------------------- ActCtx
ActCtx::ActCtx(const ActCtx& o) : m_h(o.m_h)
{
    if (m_h) AddRefActCtx(m_h);
}

ActCtx& ActCtx::operator=(const ActCtx& o)
{
    if (this != &o) {
        if (o.m_h) AddRefActCtx(o.m_h);
        Reset();
        m_h = o.m_h;
    }
    return *this;
}

ActCtx& ActCtx::operator=(ActCtx&& o) noexcept
{
    if (this != &o) {
        Reset();
        m_h = o.m_h;
        o.m_h = nullptr;
    }
    return *this;
}

void ActCtx::Reset()
{
    if (m_h) {
        ReleaseActCtx(m_h);
        m_h = nullptr;
    }
}

namespace {

constexpr size_t kMaxManifest = 1u << 20;       // 1 MB
constexpr size_t kMaxQuery = 1u << 20;          // QueryActCtxW result cap
constexpr DWORD kMaxAssemblies = 256;
constexpr DWORD kMaxFilesPerAssembly = 1024;
constexpr size_t kMaxDeps = 64;
constexpr size_t kMaxScanDirs = 4096;
constexpr size_t kMaxScanFiles = 512;

volatile LONG g_tempCounter = 0;

WORD ProcessorArch(WORD machine)
{
    switch (machine) {
    case IMAGE_FILE_MACHINE_I386:  return PROCESSOR_ARCHITECTURE_INTEL;
    case IMAGE_FILE_MACHINE_AMD64: return PROCESSOR_ARCHITECTURE_AMD64;
    case IMAGE_FILE_MACHINE_ARM64: return 12;   // PROCESSOR_ARCHITECTURE_ARM64
    case IMAGE_FILE_MACHINE_ARMNT: return PROCESSOR_ARCHITECTURE_ARM;
    case IMAGE_FILE_MACHINE_IA64:  return PROCESSOR_ARCHITECTURE_IA64;
    default:                       return PROCESSOR_ARCHITECTURE_UNKNOWN;
    }
}

// Is a WinSxS directory name prefix (before the first '_') acceptable for the target?
bool ArchDirOk(const std::wstring& dirName, WORD machine)
{
    size_t us = dirName.find(L'_');
    if (us == std::wstring::npos) return true;
    std::wstring a = util::ToLowerAscii(dirName.substr(0, us));
    if (a == L"msil") return true;
    switch (machine) {
    case IMAGE_FILE_MACHINE_I386:  return a == L"x86" || a == L"wow64";
    case IMAGE_FILE_MACHINE_AMD64: return a == L"amd64";
    case IMAGE_FILE_MACHINE_ARM64: return a == L"arm64";
    case IMAGE_FILE_MACHINE_ARMNT: return a == L"arm";
    default:                       return true;
    }
}

// String inside a QueryActCtxW buffer, bounds checked. lenBytes == 0 -> up to the terminating 0.
std::wstring BufStr(const std::vector<BYTE>& buf, PCWSTR p, DWORD lenBytes)
{
    if (!p) return std::wstring();
    const BYTE* lo = buf.data();
    const BYTE* hi = lo + buf.size();
    const BYTE* b = reinterpret_cast<const BYTE*>(p);
    if (b < lo || b >= hi) return std::wstring();
    size_t maxChars = (size_t)(hi - b) / sizeof(wchar_t);
    size_t n = lenBytes ? std::min<size_t>(lenBytes / sizeof(wchar_t), maxChars) : maxChars;
    size_t len = 0;
    while (len < n && p[len]) ++len;
    return std::wstring(p, len);
}

// minSize: size of the structure the caller casts buf->data() to; a smaller answer is rejected.
bool Query(HANDLE h, PVOID sub, ULONG cls, size_t minSize, std::vector<BYTE>* buf)
{
    SIZE_T need = 0;
    if (!QueryActCtxW(0, h, sub, cls, nullptr, 0, &need)) {
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) return false;
    }
    if (need == 0 || need < minSize || need > kMaxQuery) return false;
    buf->assign(need + sizeof(wchar_t), 0);
    SIZE_T got = 0;
    if (!QueryActCtxW(0, h, sub, cls, buf->data(), need, &got)) return false;
    return true;
}

// value of attr="..." inside an encoded assembly identity
std::wstring IdentityAttr(const std::wstring& enc, const wchar_t* attr)
{
    std::wstring key = std::wstring(attr) + L"=\"";
    std::wstring low = util::ToLowerAscii(enc);
    size_t p = low.find(util::ToLowerAscii(key));
    if (p == std::wstring::npos) return std::wstring();
    p += key.size();
    size_t e = enc.find(L'"', p);
    if (e == std::wstring::npos) return std::wstring();
    return enc.substr(p, e - p);
}

bool IsNameSafe(const std::wstring& n)
{
    if (n.empty() || n.size() > 255) return false;
    for (wchar_t c : n)
        if (c < 32 || wcschr(L"\\/:*?\"<>|", c)) return false;
    return n != L"." && n != L"..";
}

// ---- version helpers ("a.b.c.d")
struct Ver { unsigned v[4] = { 0, 0, 0, 0 }; bool ok = false; };
Ver ParseVer(const std::wstring& s)
{
    Ver r;
    size_t i = 0;
    int part = 0;
    if (s.empty()) return r;
    while (part < 4) {
        unsigned long long x = 0;
        size_t st = i;
        while (i < s.size() && s[i] >= L'0' && s[i] <= L'9' && x < 0x10000) x = x * 10 + (s[i++] - L'0');
        if (i == st || x > 0xFFFF) return r;
        r.v[part++] = (unsigned)x;
        if (i == s.size()) break;
        if (s[i] != L'.') return r;
        ++i;
    }
    r.ok = i == s.size();
    return r;
}
int CmpVer(const Ver& a, const Ver& b)
{
    for (int i = 0; i < 4; ++i)
        if (a.v[i] != b.v[i]) return a.v[i] < b.v[i] ? -1 : 1;
    return 0;
}

// ---- minimal XML scan
struct ManifestXml {
    std::vector<SxsAssemblyIdentity> deps;
    std::vector<std::wstring> rootFiles;   // <file name=".."> of the manifest's own assembly
    std::wstring rootName;                 // <assemblyIdentity name> of the manifest's own assembly
    SxsAssemblyIdentity root;              // full <assemblyIdentity> of the manifest's own assembly (T16-D1)
    bool filesTruncated = false;           // more than kMaxScanFiles root <file> entries: the rest was dropped
    bool depsTruncated = false;            // more than kMaxDeps <dependentAssembly> references: the rest was dropped
};

std::wstring LocalName(const std::wstring& qn)
{
    size_t c = qn.rfind(L':');
    return c == std::wstring::npos ? qn : qn.substr(c + 1);
}

// XML character / predefined entities in an attribute value: &amp; &lt; &gt; &quot; &apos; &#N; &#xN;.
// Anything else (unknown entity, bad number, 0, surrogate, > 0xFFFF) is kept literally. The decoded text is
// still validated by the callers (IsNameSafe), so "&#92;" cannot smuggle a path separator.
std::wstring DecodeXmlEntities(const std::wstring& s)
{
    if (s.find(L'&') == std::wstring::npos) return s;
    std::wstring r;
    r.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (s[i] != L'&') { r += s[i++]; continue; }
        size_t semi = s.find(L';', i + 1);
        if (semi == std::wstring::npos || semi - i > 10) { r += s[i++]; continue; }
        std::wstring ent = s.substr(i + 1, semi - i - 1);
        unsigned long cp = 0;
        if (ent == L"amp") cp = L'&';
        else if (ent == L"lt") cp = L'<';
        else if (ent == L"gt") cp = L'>';
        else if (ent == L"quot") cp = L'"';
        else if (ent == L"apos") cp = L'\'';
        else if (ent.size() >= 2 && ent[0] == L'#') {
            const bool hex = ent[1] == L'x' || ent[1] == L'X';
            size_t d = hex ? 2 : 1;
            bool ok = d < ent.size();
            for (; d < ent.size() && ok; ++d) {
                wchar_t c = ent[d];
                int v = (c >= L'0' && c <= L'9') ? c - L'0'
                      : (hex && c >= L'a' && c <= L'f') ? c - L'a' + 10
                      : (hex && c >= L'A' && c <= L'F') ? c - L'A' + 10 : -1;
                if (v < 0) ok = false;
                else cp = cp * (hex ? 16 : 10) + (unsigned long)v;
            }
            if (!ok || cp == 0 || cp > 0xFFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0;
        }
        if (cp == 0) { r += s[i++]; continue; }
        r += (wchar_t)cp;
        i = semi + 1;
    }
    return r;
}

void ParseAttrs(const std::wstring& t, size_t b, size_t e, std::vector<std::pair<std::wstring, std::wstring>>* out)
{
    size_t i = b;
    while (i < e && out->size() < 64) {
        while (i < e && (iswspace(t[i]) || t[i] == L'/')) ++i;
        size_t ns = i;
        while (i < e && !iswspace(t[i]) && t[i] != L'=' && t[i] != L'/') ++i;
        std::wstring name = t.substr(ns, i - ns);
        while (i < e && iswspace(t[i])) ++i;
        if (i >= e || t[i] != L'=') { if (name.empty()) ++i; continue; }
        ++i;
        while (i < e && iswspace(t[i])) ++i;
        if (i >= e) break;
        wchar_t q = t[i];
        if (q != L'"' && q != L'\'') continue;
        size_t vs = ++i;
        while (i < e && t[i] != q) ++i;
        out->emplace_back(LocalName(name), DecodeXmlEntities(t.substr(vs, i - vs)));
        if (i < e) ++i;
    }
}

std::wstring Attr(const std::vector<std::pair<std::wstring, std::wstring>>& a, const wchar_t* n)
{
    for (auto& kv : a)
        if (util::EqualNoCase(kv.first, n)) return kv.second;
    return std::wstring();
}

SxsAssemblyIdentity IdentityFromAttrs(const std::vector<std::pair<std::wstring, std::wstring>>& a)
{
    SxsAssemblyIdentity id;
    id.name = Attr(a, L"name");
    id.version = Attr(a, L"version");
    id.publicKeyToken = Attr(a, L"publicKeyToken");
    id.processorArchitecture = Attr(a, L"processorArchitecture");
    id.type = Attr(a, L"type");
    id.language = Attr(a, L"language");
    return id;
}

ManifestXml ParseManifestXml(const std::wstring& t)
{
    ManifestXml r;
    size_t i = 0;
    int depDepth = 0;        // inside <dependentAssembly>
    int assemblyDepth = 0;   // nesting of elements
    while (i < t.size()) {
        size_t lt = t.find(L'<', i);
        if (lt == std::wstring::npos) break;
        if (t.compare(lt, 4, L"<!--") == 0) {
            size_t e = t.find(L"-->", lt + 4);
            if (e == std::wstring::npos) break;
            i = e + 3;
            continue;
        }
        if (lt + 1 < t.size() && (t[lt + 1] == L'?' || t[lt + 1] == L'!')) {
            size_t e = t.find(L'>', lt + 1);
            if (e == std::wstring::npos) break;
            i = e + 1;
            continue;
        }
        // tag end, respecting quotes
        size_t e = lt + 1;
        wchar_t q = 0;
        while (e < t.size()) {
            wchar_t c = t[e];
            if (q) { if (c == q) q = 0; }
            else if (c == L'"' || c == L'\'') q = c;
            else if (c == L'>') break;
            ++e;
        }
        if (e >= t.size()) break;
        bool closing = t[lt + 1] == L'/';
        bool selfClosing = e > lt && t[e - 1] == L'/';
        size_t ns = lt + 1 + (closing ? 1 : 0);
        size_t ne = ns;
        while (ne < e && !iswspace(t[ne]) && t[ne] != L'/' && t[ne] != L'>') ++ne;
        std::wstring name = LocalName(t.substr(ns, ne - ns));
        if (closing) {
            if (util::EqualNoCase(name, L"dependentAssembly") && depDepth > 0) --depDepth;
            if (assemblyDepth > 0) --assemblyDepth;
        } else {
            if (util::EqualNoCase(name, L"dependentAssembly") && !selfClosing) ++depDepth;
            if (util::EqualNoCase(name, L"assemblyIdentity") || util::EqualNoCase(name, L"file")) {
                std::vector<std::pair<std::wstring, std::wstring>> a;
                ParseAttrs(t, ne, selfClosing ? e - 1 : e, &a);
                if (util::EqualNoCase(name, L"file")) {
                    if (depDepth == 0) {
                        if (r.rootFiles.size() < kMaxScanFiles) {
                            std::wstring f = Attr(a, L"name");
                            if (IsNameSafe(f)) r.rootFiles.push_back(f);
                        } else {
                            r.filesTruncated = true;
                        }
                    }
                } else if (depDepth > 0) {
                    SxsAssemblyIdentity id = IdentityFromAttrs(a);
                    if (!id.name.empty()) {
                        if (r.deps.size() < kMaxDeps) r.deps.push_back(id);
                        else r.depsTruncated = true;
                    }
                } else if (r.rootName.empty()) {
                    r.root = IdentityFromAttrs(a);
                    r.rootName = r.root.name;
                }
            }
            if (!selfClosing) ++assemblyDepth;
        }
        i = e + 1;
    }
    return r;
}

std::wstring WinSxSDir()
{
    return util::Combine(util::WindowsDir(), L"WinSxS");
}

// *.dll files of an assembly directory. Last resort for SYSTEM assemblies under %windir%\WinSxS only
// (QueryActCtxW gives ulFileCount == 0 for e.g. Common-Controls 6.0 on current Windows and the component
// manifest in WinSxS\Manifests is usually compressed; WinSxS-scan fallback). Never used for private
// assemblies: the loader redirects only the files their manifest declares.
// Returns true when the kMaxScanFiles cap cut the list (more files existed).
bool AddDirDlls(const std::wstring& dir, const std::wstring& assembly, const std::wstring& version,
                std::vector<SxsFile>* out)
{
    WIN32_FIND_DATAW fd;
    // ToFileApiPath: a deep assembly directory (>= 240 chars) needs the \\?\ prefix for FindFirstFileEx
    HANDLE f = FindFirstFileExW(util::ToFileApiPath(util::Combine(dir, L"*.dll")).c_str(), FindExInfoBasic, &fd,
                                FindExSearchNameMatch, nullptr, 0);
    if (f == INVALID_HANDLE_VALUE) return false;
    size_t n = 0;
    bool truncated = false;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (n >= kMaxScanFiles) { truncated = true; break; }
        ++n;
        SxsFile sf;
        sf.assembly = assembly;
        sf.version = version;
        sf.dllName = fd.cFileName;
        sf.path = util::Combine(dir, fd.cFileName);
        out->push_back(sf);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    return truncated;
}

// Files declared with <file name=".."> (already IsNameSafe-filtered by ParseManifestXml) -> dir\name.
void AddDeclaredFiles(const std::wstring& dir, const std::vector<std::wstring>& names, const std::wstring& assembly,
                      const std::wstring& version, bool rootAssembly, std::vector<SxsFile>* out)
{
    if (dir.empty()) return;
    for (const std::wstring& n : names) {
        SxsFile sf;
        sf.assembly = assembly;
        sf.version = version;
        sf.dllName = n;
        sf.path = util::Combine(dir, n);
        sf.rootAssembly = rootAssembly;
        out->push_back(sf);
    }
}

// Diagnostic text (Error()): several notes are joined with "; ".
void AppendNote(std::wstring* err, const std::wstring& note)
{
    if (!err->empty()) *err += L"; ";
    *err += note;
}

// path / dir may carry a "\\?\" (or "\\?\UNC\") prefix: compared without it.
bool IsUnderDir(const std::wstring& pathIn, const std::wstring& dirIn)
{
    const std::wstring path = util::StripLongPrefix(pathIn);
    const std::wstring dir = util::StripLongPrefix(dirIn);
    return path.size() > dir.size() + 1 && util::StartsWithNoCase(path, dir + L"\\");
}

bool WriteTempManifest(const std::string& bytes, std::wstring* path)
{
    wchar_t tmp[1024 + 2] = {};
    DWORD n = GetTempPathW(1024 + 1, tmp);
    if (n == 0 || n > 1024) return false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        LONG c = InterlockedIncrement(&g_tempCounter);
        std::wstring p = util::Combine(tmp, util::Format(L"dw%lu_%ld_%lu.manifest", GetCurrentProcessId(), c,
                                                         GetTickCount()));
        HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_NEW,
                               FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_FILE_EXISTS) continue;
            return false;
        }
        DWORD wr = 0;
        BOOL ok = WriteFile(h, bytes.data(), (DWORD)bytes.size(), &wr, nullptr) && wr == bytes.size();
        CloseHandle(h);
        if (!ok) { DeleteFileW(p.c_str()); return false; }
        *path = p;
        return true;
    }
    return false;
}

// ---- RT_MANIFEST id 1 of a PE file, read with plain ReadFile (the PE is never mapped as an image / loaded).
// Used for a private assembly shipped as "<name>.dll" (its manifest must be resource 24/1, the loader's rule;
// PeFile only reports id 2/3 for DLLs). Every offset / count is bounds checked against the file size.
class PeReader {
public:
    explicit PeReader(const std::wstring& path)
        : m_h(CreateFileW(util::ToFileApiPath(path).c_str(), GENERIC_READ,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL, nullptr))
    {
        LARGE_INTEGER sz = {};
        if (m_h != INVALID_HANDLE_VALUE && GetFileSizeEx(m_h, &sz) && sz.QuadPart > 0)
            m_size = (ULONGLONG)sz.QuadPart;
    }
    ~PeReader() { if (m_h != INVALID_HANDLE_VALUE) CloseHandle(m_h); }
    PeReader(const PeReader&) = delete;
    PeReader& operator=(const PeReader&) = delete;

    bool At(ULONGLONG off, void* dst, DWORD n) const
    {
        if (m_h == INVALID_HANDLE_VALUE || off > m_size || n > m_size - off) return false;
        LARGE_INTEGER li;
        li.QuadPart = (LONGLONG)off;
        DWORD rd = 0;
        return SetFilePointerEx(m_h, li, nullptr, FILE_BEGIN) && ReadFile(m_h, dst, n, &rd, nullptr) && rd == n;
    }

    // RVA range -> file offset, inside the raw data of one section.
    bool RvaToOffset(DWORD rva, DWORD len, ULONGLONG* off) const
    {
        for (const IMAGE_SECTION_HEADER& s : m_sections) {
            if (rva < s.VirtualAddress) continue;
            const ULONGLONG rel = (ULONGLONG)rva - s.VirtualAddress;
            if (rel + len > s.SizeOfRawData) continue;
            *off = (ULONGLONG)s.PointerToRawData + rel;
            return true;
        }
        return false;
    }

    // Headers + section table; resource directory RVA / size.
    bool Open(DWORD* resRva, DWORD* resSize)
    {
        IMAGE_DOS_HEADER dos;
        if (!At(0, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0) return false;
        const ULONGLONG nt = (ULONGLONG)dos.e_lfanew;
        DWORD sig = 0;
        IMAGE_FILE_HEADER fh;
        WORD magic = 0;
        if (!At(nt, &sig, 4) || sig != IMAGE_NT_SIGNATURE || !At(nt + 4, &fh, sizeof(fh))) return false;
        const ULONGLONG opt = nt + 4 + sizeof(fh);
        if (!At(opt, &magic, 2)) return false;
        size_t numOff = 0, dirOff = 0;
        if (magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
            numOff = offsetof(IMAGE_OPTIONAL_HEADER32, NumberOfRvaAndSizes);
            dirOff = offsetof(IMAGE_OPTIONAL_HEADER32, DataDirectory);
        } else if (magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
            numOff = offsetof(IMAGE_OPTIONAL_HEADER64, NumberOfRvaAndSizes);
            dirOff = offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory);
        } else {
            return false;
        }
        const size_t resEnd = dirOff + (IMAGE_DIRECTORY_ENTRY_RESOURCE + 1) * sizeof(IMAGE_DATA_DIRECTORY);
        DWORD numDirs = 0;
        IMAGE_DATA_DIRECTORY rd = {};
        if (fh.SizeOfOptionalHeader < resEnd || !At(opt + numOff, &numDirs, 4) ||
            numDirs <= IMAGE_DIRECTORY_ENTRY_RESOURCE ||
            !At(opt + dirOff + IMAGE_DIRECTORY_ENTRY_RESOURCE * sizeof(IMAGE_DATA_DIRECTORY), &rd, sizeof(rd)) ||
            rd.VirtualAddress == 0 || rd.Size == 0)
            return false;
        if (fh.NumberOfSections == 0 || fh.NumberOfSections > 96) return false;
        m_sections.resize(fh.NumberOfSections);
        if (!At(opt + fh.SizeOfOptionalHeader, m_sections.data(),
                (DWORD)(m_sections.size() * sizeof(IMAGE_SECTION_HEADER))))
            return false;
        *resRva = rd.VirtualAddress;
        *resSize = rd.Size;
        return true;
    }

private:
    HANDLE m_h;
    ULONGLONG m_size = 0;
    std::vector<IMAGE_SECTION_HEADER> m_sections;
};

// Entry 'id' (or the first entry when id == 0xFFFFFFFF) of the resource directory at 'rel' (relative to the
// resource root). Returns the entry's OffsetToData field.
bool FindResEntry(const PeReader& pe, DWORD resRva, DWORD resSize, DWORD rel, DWORD id, DWORD* entry)
{
    IMAGE_RESOURCE_DIRECTORY dir;
    ULONGLONG off = 0;
    if (rel >= resSize || resSize - rel < sizeof(dir) || !pe.RvaToOffset(resRva + rel, sizeof(dir), &off) ||
        !pe.At(off, &dir, sizeof(dir)))
        return false;
    const DWORD count = (DWORD)dir.NumberOfNamedEntries + dir.NumberOfIdEntries;
    if (count == 0 || count > 4096) return false;
    const DWORD bytes = count * (DWORD)sizeof(IMAGE_RESOURCE_DIRECTORY_ENTRY);
    if (resSize - rel - sizeof(dir) < bytes) return false;
    std::vector<IMAGE_RESOURCE_DIRECTORY_ENTRY> ents(count);
    if (!pe.RvaToOffset(resRva + rel + (DWORD)sizeof(dir), bytes, &off) || !pe.At(off, ents.data(), bytes))
        return false;
    for (const IMAGE_RESOURCE_DIRECTORY_ENTRY& e : ents) {
        if (id == 0xFFFFFFFF || (!(e.Name & 0x80000000) && (e.Name & 0xFFFF) == id)) {
            *entry = e.OffsetToData;
            return true;
        }
    }
    return false;
}

bool ReadEmbeddedManifest1(const std::wstring& path, std::string* out)
{
    out->clear();
    PeReader pe(path);
    DWORD resRva = 0, resSize = 0, e = 0;
    if (!pe.Open(&resRva, &resSize)) return false;
    // type 24 (RT_MANIFEST) -> name 1 -> first language -> IMAGE_RESOURCE_DATA_ENTRY
    if (!FindResEntry(pe, resRva, resSize, 0, 24, &e) || !(e & 0x80000000)) return false;
    if (!FindResEntry(pe, resRva, resSize, e & 0x7FFFFFFF, 1, &e) || !(e & 0x80000000)) return false;
    if (!FindResEntry(pe, resRva, resSize, e & 0x7FFFFFFF, 0xFFFFFFFF, &e) || (e & 0x80000000)) return false;
    IMAGE_RESOURCE_DATA_ENTRY de;
    ULONGLONG off = 0;
    if (e >= resSize || resSize - e < sizeof(de) || !pe.RvaToOffset(resRva + e, sizeof(de), &off) ||
        !pe.At(off, &de, sizeof(de)))
        return false;
    if (de.Size == 0 || de.Size > kMaxManifest || !pe.RvaToOffset(de.OffsetToData, de.Size, &off)) return false;
    out->resize(de.Size);
    if (!pe.At(off, &(*out)[0], de.Size)) { out->clear(); return false; }
    return true;
}

// ---- private assembly identity match (the loader rejects a private manifest whose identity differs).
std::wstring NormToken(const std::wstring& t)
{
    std::wstring r = util::ToLowerAscii(t);
    return r.empty() ? std::wstring(L"null") : r;
}

bool IsStrongName(const SxsAssemblyIdentity& id)
{
    return NormToken(id.publicKeyToken) != L"null";
}

bool IsNeutralLanguage(const std::wstring& l)
{
    return l.empty() || util::EqualNoCase(l, L"neutral");
}

// Key of a reference for the fallback's visited / queued set (case-insensitive; null token and neutral language
// normalised so "" / "null" and "" / "neutral" are the same reference). T17 (review_T16D1 re-review 1 N1): an empty or
// "*" architecture is the target's own (as IdentityMatches / FindInWinSxS treat it) and a parsable version is written in
// its canonical form ("1.00.0.0" == "1.0.0.0"), so spellings that resolve to the same assembly share one key / slot.
std::wstring RefKey(const SxsAssemblyIdentity& id, WORD machine)
{
    std::wstring arch = util::ToLowerAscii(id.processorArchitecture);
    if (arch.empty() || arch == L"*") arch = sxs::ArchPrefix(machine);
    std::wstring ver = id.version;
    const Ver pv = ParseVer(ver);
    if (pv.ok)
        ver = std::to_wstring(pv.v[0]) + L"." + std::to_wstring(pv.v[1]) + L"." + std::to_wstring(pv.v[2]) + L"." +
              std::to_wstring(pv.v[3]);
    return util::ToLowerAscii(id.name + L"|" + ver + L"|" + arch + L"|" + NormToken(id.publicKeyToken) + L"|" +
                              (IsNeutralLanguage(id.language) ? std::wstring() : id.language));
}

bool IdentityMatches(const SxsAssemblyIdentity& ref, const SxsAssemblyIdentity& def, WORD machine)
{
    if (!util::EqualNoCase(ref.name, def.name)) return false;
    if (!def.type.empty() && !util::EqualNoCase(def.type, L"win32")) return false;
    if (!ref.version.empty()) {   // private assemblies: exact version, no publisher policy
        const Ver a = ParseVer(ref.version), b = ParseVer(def.version);
        if (a.ok ? !(b.ok && CmpVer(a, b) == 0) : !util::EqualNoCase(ref.version, def.version)) return false;
    }
    std::wstring ra = util::ToLowerAscii(ref.processorArchitecture);
    if (ra.empty() || ra == L"*") ra = sxs::ArchPrefix(machine);
    const std::wstring da = util::ToLowerAscii(def.processorArchitecture);
    if (!(da.empty() || da == L"*" || da == L"msil" || da == ra)) return false;
    if (NormToken(ref.publicKeyToken) != NormToken(def.publicKeyToken)) return false;
    const std::wstring& rl = ref.language;
    const std::wstring& dl = def.language;
    if (rl == L"*" || dl == L"*") return true;
    if (IsNeutralLanguage(rl)) return IsNeutralLanguage(dl);
    const size_t dash = rl.find(L'-');
    return util::EqualNoCase(dl, rl) || (dash != std::wstring::npos && util::EqualNoCase(dl, rl.substr(0, dash)));
}

} // namespace

// ---------------------------------------------------------------- sxs namespace
namespace sxs {

const wchar_t* ArchPrefix(WORD machine)
{
    switch (machine) {
    case IMAGE_FILE_MACHINE_I386:  return L"x86";
    case IMAGE_FILE_MACHINE_AMD64: return L"amd64";
    case IMAGE_FILE_MACHINE_ARM64: return L"arm64";
    case IMAGE_FILE_MACHINE_ARMNT: return L"arm";
    case IMAGE_FILE_MACHINE_IA64:  return L"ia64";
    default:                       return L"*";
    }
}

std::wstring ManifestToText(const std::string& bytes)
{
    const BYTE* p = reinterpret_cast<const BYTE*>(bytes.data());
    size_t n = bytes.size();
    std::wstring out;
    bool utf16 = false, be = false;
    if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) { p += 3; n -= 3; }
    else if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) { utf16 = true; p += 2; n -= 2; }
    else if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) { utf16 = true; be = true; p += 2; n -= 2; }
    else if (n >= 2 && p[0] != 0 && p[1] == 0) utf16 = true;
    else if (n >= 2 && p[0] == 0 && p[1] != 0) { utf16 = true; be = true; }
    if (utf16) {
        out.resize(n / 2);
        for (size_t i = 0; i < n / 2; ++i)
            out[i] = be ? (wchar_t)((p[2 * i] << 8) | p[2 * i + 1]) : (wchar_t)(p[2 * i] | (p[2 * i + 1] << 8));
    } else if (n > 0 && n < 0x7FFFFFFF) {
        UINT cp = CP_UTF8;
        int w = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, (LPCSTR)p, (int)n, nullptr, 0);
        if (w <= 0) { cp = CP_ACP; w = MultiByteToWideChar(cp, 0, (LPCSTR)p, (int)n, nullptr, 0); }
        if (w > 0) {
            out.resize((size_t)w);
            MultiByteToWideChar(cp, cp == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0, (LPCSTR)p, (int)n, &out[0], w);
        }
    }
    while (!out.empty() && out.back() == 0) out.pop_back();
    return out;
}

bool ReadSmallFile(const std::wstring& path, std::string* out, size_t maxBytes)
{
    out->clear();
    HANDLE h = CreateFileW(util::ToFileApiPath(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz = {};
    bool ok = GetFileSizeEx(h, &sz) && sz.QuadPart >= 0 && (unsigned long long)sz.QuadPart <= maxBytes;
    if (ok && sz.QuadPart > 0) {
        out->resize((size_t)sz.QuadPart);
        DWORD rd = 0;
        ok = ReadFile(h, &(*out)[0], (DWORD)sz.QuadPart, &rd, nullptr) && rd == (DWORD)sz.QuadPart;
        if (!ok) out->clear();
    }
    CloseHandle(h);
    return ok;
}

std::vector<SxsAssemblyIdentity> ParseDependencies(const std::wstring& manifestText)
{
    return ParseManifestXml(manifestText).deps;
}

std::wstring FindInWinSxS(const SxsAssemblyIdentity& id, WORD machine, const std::wstring& dllName)
{
    if (!IsNameSafe(id.name) || id.name.size() > 200) return std::wstring();
    if (!dllName.empty() && !IsNameSafe(dllName)) return std::wstring();
    std::wstring token = util::ToLowerAscii(id.publicKeyToken);
    if (token.empty() || token == L"null") token = L"none";
    if (!IsNameSafe(token) || token.size() > 32) return std::wstring();
    std::vector<std::wstring> arches;
    std::wstring arch = util::ToLowerAscii(id.processorArchitecture);
    if (arch.empty() || arch == L"*") {
        arches.push_back(ArchPrefix(machine));
        if (machine == IMAGE_FILE_MACHINE_I386) arches.push_back(L"wow64");
    } else {
        if (!IsNameSafe(arch) || arch.size() > 16) return std::wstring();
        arches.push_back(arch);
        if (arch == L"x86") arches.push_back(L"wow64");
    }
    Ver want = ParseVer(id.version);
    const std::wstring root = WinSxSDir();
    std::wstring lname = util::ToLowerAscii(id.name);
    for (const std::wstring& a : arches) {
        std::wstring prefix = a + L"_" + lname + L"_" + token + L"_";
        std::wstring pattern = util::Combine(root, prefix + L"*");
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories, nullptr,
                                    FIND_FIRST_EX_LARGE_FETCH);
        if (f == INVALID_HANDLE_VALUE) continue;
        std::wstring best;
        Ver bestVer;
        size_t count = 0;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            std::wstring dn = fd.cFileName;
            if (dn.size() <= prefix.size() || !util::StartsWithNoCase(dn, prefix)) continue;
            size_t ve = dn.find(L'_', prefix.size());
            Ver v = ParseVer(dn.substr(prefix.size(), ve == std::wstring::npos ? std::wstring::npos : ve - prefix.size()));
            if (!v.ok) continue;
            if (want.ok && (v.v[0] != want.v[0] || CmpVer(v, want) < 0)) continue;   // same major, >= requested
            if (!best.empty() && CmpVer(v, bestVer) <= 0) continue;
            std::wstring dir = util::Combine(root, dn);
            if (!dllName.empty() && !util::FileExists(util::Combine(dir, dllName))) continue;
            best = dir;
            bestVer = v;
        } while (++count < kMaxScanDirs && FindNextFileW(f, &fd));
        FindClose(f);
        if (!best.empty()) return best;
    }
    return std::wstring();
}

} // namespace sxs

namespace {

// WinSxS-scan part of the fallback: the DLLs of the best matching %windir%\WinSxS directory. False: none found.
bool AddWinSxSAssembly(const SxsAssemblyIdentity& id, WORD machine, std::vector<SxsFile>* files, std::wstring* err)
{
    std::wstring dir = sxs::FindInWinSxS(id, machine, std::wstring());
    if (dir.empty()) return false;
    std::wstring dn = util::BaseName(dir);
    std::wstring version;
    // "<arch>_<name>_<token>_<version>_..." -> version
    {
        std::vector<std::wstring> parts;
        size_t s = 0;
        while (parts.size() < 5) {
            size_t e = dn.find(L'_', s);
            parts.push_back(dn.substr(s, e == std::wstring::npos ? std::wstring::npos : e - s));
            if (e == std::wstring::npos) break;
            s = e + 1;
        }
        if (parts.size() >= 4) version = parts[3];
    }
    if (AddDirDlls(dir, id.name, version, files))
        AppendNote(err, L"WinSxS assembly directory has more than 512 DLLs, list truncated: " + dir);
    return true;
}

enum class PrivateProbe { NotFound, Found, Rejected };

// Private assembly probing of the fallback (T16-D1), in the loader's documented order ("Assembly Searching
// Sequence"), for each base directory - "<appdir>\<language>\", "<appdir>\<primary language>\" (only for a
// culture-specific reference), then "<appdir>\":
//     <base>\<name>.dll                (manifest = RT_MANIFEST resource id 1 of that DLL)
//     <base>\<name>.manifest
//     <base>\<name>\<name>.dll         (RT_MANIFEST id 1)
//     <base>\<name>\<name>.manifest
// The first candidate that exists and carries a manifest decides, like the loader: if its <assemblyIdentity>
// does not match the reference (name, type, exact version, processorArchitecture, publicKeyToken, language)
// the search stops (Rejected, the loader fails with "component identity ... does not match"). A "<name>.dll"
// without RT_MANIFEST id 1 is skipped (approximation: it is not an assembly manifest). The user-UI-language
// fallback cultures of the loader (e.g. en-us, en) are not probed. Only the <file> entries of the found
// manifest are redirected, in the manifest's directory; its own <dependentAssembly> references go to 'deps'.
PrivateProbe ProbePrivateAssembly(const SxsAssemblyIdentity& ref, const std::wstring& appDir, WORD machine,
                                  std::vector<SxsFile>* files, std::wstring* err,
                                  std::vector<SxsAssemblyIdentity>* deps)
{
    if (appDir.empty() || !IsNameSafe(ref.name) || ref.name.size() > 200) return PrivateProbe::NotFound;
    std::vector<std::wstring> bases;
    const std::wstring lang = util::ToLowerAscii(ref.language);
    if (!IsNeutralLanguage(lang) && lang != L"*" && IsNameSafe(lang) && lang.size() <= 32) {
        bases.push_back(util::Combine(appDir, lang));
        const size_t dash = lang.find(L'-');
        if (dash != std::wstring::npos && dash > 0) bases.push_back(util::Combine(appDir, lang.substr(0, dash)));
    }
    bases.push_back(appDir);
    for (const std::wstring& b : bases) {
        const std::wstring sub = util::Combine(b, ref.name);
        const struct { std::wstring path; bool dll; } cands[4] = {
            { util::Combine(b, ref.name + L".dll"), true },
            { util::Combine(b, ref.name + L".manifest"), false },
            { util::Combine(sub, ref.name + L".dll"), true },
            { util::Combine(sub, ref.name + L".manifest"), false },
        };
        for (const auto& c : cands) {
            if (!util::FileExists(c.path)) continue;
            std::string bytes;
            if (c.dll) {
                if (!ReadEmbeddedManifest1(c.path, &bytes) || bytes.empty()) continue;
            } else if (!sxs::ReadSmallFile(c.path, &bytes, kMaxManifest) || bytes.empty()) {
                AppendNote(err, L"private assembly " + ref.name + L": manifest empty, unreadable or larger than 1 MB: " +
                                    c.path);
                return PrivateProbe::Rejected;
            }
            const ManifestXml px = ParseManifestXml(sxs::ManifestToText(bytes));
            if (!IdentityMatches(ref, px.root, machine)) {
                AppendNote(err, L"private assembly " + ref.name + L": identity in " + c.path +
                                    L" does not match the reference");
                return PrivateProbe::Rejected;
            }
            AddDeclaredFiles(util::DirName(c.path), px.rootFiles, ref.name,
                             px.root.version.empty() ? ref.version : px.root.version, false, files);
            if (px.filesTruncated)
                AppendNote(err, L"manifest of assembly " + ref.name +
                                    L" declares more than 512 <file> entries, the rest is ignored");
            if (px.depsTruncated)
                AppendNote(err, L"manifest of assembly " + ref.name +
                                    L" declares more than 64 dependent assemblies, the rest is ignored");
            deps->insert(deps->end(), px.deps.begin(), px.deps.end());
            return PrivateProbe::Found;
        }
    }
    return PrivateProbe::NotFound;
}

} // namespace

// ---------------------------------------------------------------- SxsContext
std::shared_ptr<const SxsContext> SxsContext::ForPe(const std::wstring& pePath, const std::string& manifest,
                                                    bool isDll, WORD machine, std::wstring* err)
{
    if (err) err->clear();
    std::string bytes = manifest;
    if (bytes.empty()) {
        if (isDll) return nullptr;
        const std::wstring ext = pePath + L".manifest";
        if (!sxs::ReadSmallFile(ext, &bytes, kMaxManifest)) {
            if (!util::FileExists(ext)) return nullptr;
            // present but too large / unreadable: not silently ignored - an empty context carrying the error
            auto ctx = std::make_shared<SxsContext>();
            ctx->m_machine = machine;
            ctx->m_error = L"external manifest too large (> 1 MB) or unreadable: " + ext;
            if (err) *err = ctx->m_error;
            return ctx;
        }
        if (bytes.empty()) return nullptr;
    }
    return FromManifest(bytes, util::DirName(pePath), machine, err);
}

std::shared_ptr<const SxsContext> SxsContext::FromManifest(const std::string& manifest, const std::wstring& assemblyDir,
                                                           WORD machine, std::wstring* err)
{
    if (manifest.empty()) return nullptr;
    auto ctx = std::make_shared<SxsContext>();
    ctx->m_machine = machine;
    std::wstring text = sxs::ManifestToText(manifest.size() > kMaxManifest ? manifest.substr(0, kMaxManifest) : manifest);
    ManifestXml xml = ParseManifestXml(text);
    ctx->m_deps = xml.deps;

    bool built = false;
    std::wstring tmp;
    if (manifest.size() <= kMaxManifest && WriteTempManifest(manifest, &tmp)) {
        ACTCTXW ac = {};
        ac.cbSize = sizeof(ac);
        ac.lpSource = tmp.c_str();
        if (!assemblyDir.empty()) {
            ac.dwFlags |= ACTCTX_FLAG_ASSEMBLY_DIRECTORY_VALID;
            ac.lpAssemblyDirectory = assemblyDir.c_str();
        }
        WORD pa = ProcessorArch(machine);
        if (pa != PROCESSOR_ARCHITECTURE_UNKNOWN) {
            ac.dwFlags |= ACTCTX_FLAG_PROCESSOR_ARCHITECTURE_VALID;
            ac.wProcessorArchitecture = pa;
        }
        HANDLE h = CreateActCtxW(&ac);
        DWORD le = GetLastError();
        DeleteFileW(tmp.c_str());
        if (h != INVALID_HANDLE_VALUE && h != nullptr) {
            ctx->m_ctx = ActCtx(h);
            built = ctx->BuildFromActCtx(assemblyDir, xml.rootFiles, xml.rootName);
            if (!built) {
                ctx->m_ctx.Reset();
                ctx->m_files.clear();
            }
        } else {
            ctx->m_error = util::Format(L"CreateActCtx failed (error %lu)", le);
        }
    } else {
        ctx->m_error = manifest.size() > kMaxManifest ? L"manifest too large (> 1 MB), only the XML fallback is used"
                                                      : L"cannot write temporary manifest";
    }
    if (xml.filesTruncated)
        AppendNote(&ctx->m_error, L"manifest declares more than 512 <file> entries, the rest is ignored");
    if (!built) {
        // Only the fallback depends on the XML reference list (the OS reads the manifest itself).
        if (xml.depsTruncated)
            AppendNote(&ctx->m_error, L"manifest declares more than 64 dependent assemblies, the rest is ignored");
        // Files of the manifest's own assembly live next to the PE. Added FIRST, like the root assembly (index 1)
        // of a real activation context: a root <file> wins over a same-named file of a dependent assembly.
        AddDeclaredFiles(assemblyDir, xml.rootFiles, xml.rootName, std::wstring(), true, &ctx->m_files);
        ctx->BuildFromScan(assemblyDir);
    }
    if (err) *err = ctx->m_error;
    return ctx;
}

bool SxsContext::BuildFromActCtx(const std::wstring& assemblyDir, const std::vector<std::wstring>& rootFiles,
                                 const std::wstring& rootName)
{
    HANDLE h = m_ctx.Get();
    std::vector<BYTE> buf;
    if (!Query(h, nullptr, ActivationContextDetailedInformation, sizeof(ACTIVATION_CONTEXT_DETAILED_INFORMATION), &buf)) {
        m_error = util::Format(L"QueryActCtxW(detailed) failed (error %lu)", GetLastError());
        return false;
    }
    DWORD count = reinterpret_cast<const ACTIVATION_CONTEXT_DETAILED_INFORMATION*>(buf.data())->ulAssemblyCount;
    if (count > kMaxAssemblies) count = kMaxAssemblies;
    const std::wstring winsxs = WinSxSDir();
    for (DWORD ai = 1; ai <= count; ++ai) {
        DWORD idx = ai;
        if (!Query(h, &idx, AssemblyDetailedInformationInActivationContext,
                   sizeof(ACTIVATION_CONTEXT_ASSEMBLY_DETAILED_INFORMATION), &buf)) continue;
        const auto* asi = reinterpret_cast<const ACTIVATION_CONTEXT_ASSEMBLY_DETAILED_INFORMATION*>(buf.data());
        std::wstring enc = BufStr(buf, asi->lpAssemblyEncodedAssemblyIdentity, asi->ulEncodedAssemblyIdentityLength);
        // "\\?\" prefix (if the OS ever reports one) removed so the WinSxS comparisons below and the paths
        // handed out stay in the usual form
        std::wstring manifestPath = util::StripLongPrefix(
            BufStr(buf, asi->lpAssemblyManifestPath, asi->ulManifestPathLength));
        std::wstring dirName = BufStr(buf, asi->lpAssemblyDirectoryName, asi->ulAssemblyDirectoryNameLength);
        DWORD files = std::min<DWORD>(asi->ulFileCount, kMaxFilesPerAssembly);
        bool root = ai == 1;
        if (!root && !dirName.empty() && !ArchDirOk(dirName, m_machine)) {
            m_error = L"activation context resolved a different architecture: " + dirName;
            return false;
        }
        std::wstring name = enc.substr(0, enc.find(L','));
        std::wstring version = IdentityAttr(enc, L"version");
        std::wstring dir;
        if (root) dir = assemblyDir;
        else if (!dirName.empty() && IsNameSafe(dirName) &&
                 (manifestPath.empty() || IsUnderDir(manifestPath, winsxs)))
            dir = util::Combine(winsxs, dirName);
        else if (!manifestPath.empty()) dir = util::DirName(manifestPath);
        else if (!dirName.empty() && IsNameSafe(dirName)) dir = util::Combine(winsxs, dirName);
        std::vector<BYTE> fbuf;
        const size_t before = m_files.size();
        for (DWORD fi = 0; fi < files; ++fi) {
            ACTIVATION_CONTEXT_QUERY_INDEX qi = { ai, fi };
            if (!Query(h, &qi, FileInformationInAssemblyOfAssemblyInActivationContext,
                       sizeof(ASSEMBLY_FILE_DETAILED_INFORMATION), &fbuf)) continue;
            const auto* fdi = reinterpret_cast<const ASSEMBLY_FILE_DETAILED_INFORMATION*>(fbuf.data());
            std::wstring fname = BufStr(fbuf, fdi->lpFileName, fdi->ulFilenameLength);
            std::wstring fpath = BufStr(fbuf, fdi->lpFilePath, fdi->ulPathLength);
            if (!IsNameSafe(fname)) continue;
            SxsFile sf;
            sf.assembly = name;
            sf.version = version;
            sf.dllName = fname;
            sf.rootAssembly = root;
            if (!fpath.empty() && util::IsAbsolute(fpath)) sf.path = util::Combine(fpath, fname);
            else if (!dir.empty()) sf.path = util::Combine(dir, fname);
            else continue;
            m_files.push_back(sf);
        }
        if (m_files.size() != before) continue;
        // The OS resolved the assembly but listed no files (ulFileCount == 0, observed on 10.0.26300 for
        // WinSxS and private assemblies alike). Only files the assembly manifest declares are redirected.
        if (root) {
            AddDeclaredFiles(dir, rootFiles, name.empty() ? rootName : name, version, true, &m_files);
            continue;
        }
        if (dir.empty()) continue;
        // A private assembly that is a DLL with an embedded manifest (manifestPath = the DLL): its RT_MANIFEST
        // id 1 is read the same way as in the fallback (T16-D1).
        std::string mbytes;
        if ((util::EndsWithNoCase(manifestPath, L".manifest")
                 ? sxs::ReadSmallFile(manifestPath, &mbytes, kMaxManifest)
                 : (util::EndsWithNoCase(manifestPath, L".dll") && !IsUnderDir(manifestPath, winsxs) &&
                    ReadEmbeddedManifest1(manifestPath, &mbytes))) &&
            !mbytes.empty())
        {
            // px.deps / depsTruncated are not used here: the OS already followed the references itself.
            const ManifestXml px = ParseManifestXml(sxs::ManifestToText(mbytes));
            AddDeclaredFiles(dir, px.rootFiles, name, version, false, &m_files);
            if (px.filesTruncated)
                AppendNote(&m_error, L"manifest of assembly " + name +
                                         L" declares more than 512 <file> entries, the rest is ignored");
        }
        // Last resort, system assemblies only: the component manifest under WinSxS\Manifests may be compressed
        // or unreadable -> the DLLs of the %windir%\WinSxS\<assembly> directory.
        if (m_files.size() == before && IsUnderDir(dir, winsxs) && util::DirExists(dir) &&
            AddDirDlls(dir, name, version, &m_files))
            AppendNote(&m_error, L"WinSxS assembly directory has more than 512 DLLs, list truncated: " + dir);
    }
    return true;
}

// Fallback when the OS gives no usable activation context (e.g. an x86 manifest analysed by the x64 tool:
// CreateActCtxW fails with error 87). Order per reference, like the loader's search sequence:
//   - strong-named reference (publicKeyToken set): %windir%\WinSxS first (only strong-named assemblies can be
//     installed there), then the private probing of the application directory;
//   - reference without publicKeyToken (a private assembly by definition): private probing first; the old
//     WinSxS scan is kept as a last resort only (WinSxS has no "..._none_..." directories in practice).
// Private assemblies may reference further assemblies: those are queued too. A reference is queued only once
// (key = RefKey; duplicates and cycles are skipped before they take a slot) and at most kMaxDeps UNIQUE
// references are processed in total; a further unique reference is dropped with a note in Error().
// Known limitation: an assembly found in %windir%\WinSxS is not parsed for nested references.
void SxsContext::BuildFromScan(const std::wstring& assemblyDir)
{
    m_scan = true;
    std::vector<SxsAssemblyIdentity> queue;
    std::vector<std::wstring> queued;   // RefKey of every entry of 'queue'
    bool dropped = false;
    auto enqueue = [&](const SxsAssemblyIdentity& d) {
        if (!d.type.empty() && !util::EqualNoCase(d.type, L"win32")) return;
        std::wstring key = RefKey(d, m_machine);
        if (std::find(queued.begin(), queued.end(), key) != queued.end()) return;
        if (queue.size() >= kMaxDeps) { dropped = true; return; }
        queued.push_back(std::move(key));
        queue.push_back(d);
    };
    for (const SxsAssemblyIdentity& d : m_deps) enqueue(d);
    for (size_t qi = 0; qi < queue.size(); ++qi) {
        const SxsAssemblyIdentity id = queue[qi];   // copy: the queue may grow below
        const bool strong = IsStrongName(id);
        if (strong && AddWinSxSAssembly(id, m_machine, &m_files, &m_error)) continue;
        std::vector<SxsAssemblyIdentity> more;
        const PrivateProbe pp = ProbePrivateAssembly(id, assemblyDir, m_machine, &m_files, &m_error, &more);
        for (const SxsAssemblyIdentity& d : more) enqueue(d);
        if (pp != PrivateProbe::NotFound) continue;
        if (!strong) AddWinSxSAssembly(id, m_machine, &m_files, &m_error);
    }
    if (dropped) AppendNote(&m_error, L"more than 64 assembly references, the rest is ignored");
}

bool SxsContext::FindDll(const std::wstring& dllName, std::wstring* path, const SxsFile** file) const
{
    for (const SxsFile& f : m_files) {
        if (util::EqualNoCase(f.dllName, dllName)) {
            if (path) *path = f.path;
            if (file) *file = &f;
            return true;
        }
    }
    return false;
}
