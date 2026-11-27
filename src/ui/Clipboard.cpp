// Clipboard.cpp - see Clipboard.h.
#include "Clipboard.h"
#include "core/DepGraph.h"
#include "util/Path.h"
#include "util/Str.h"
#include "util/Wow64.h"
#include <shlobj.h>
#include <cstdint>
#include <cstring>
#include <new>
#include <unordered_map>
#include <unordered_set>

namespace ui {

namespace {
const LONGLONG kBudgetMs = 75;   // hard cap for the OpenClipboard retry loop (see Clipboard.h for the real upper bound)
const DWORD kDropEffectCopy = 1; // DROPEFFECT_COPY (oleidl.h; not included for one constant)

LONGLONG NowMs()
{
    LARGE_INTEGER f = {}, c = {};
    ::QueryPerformanceFrequency(&f);
    ::QueryPerformanceCounter(&c);
    return f.QuadPart > 0 ? c.QuadPart * 1000 / f.QuadPart : 0;
}

// OpenClipboard with the retry policy of Clipboard.h. Waits before try 1..6 (nominal); the sum of the waits is 67 ms,
// but Sleep rounds up to the timer tick, so the loop is bounded by the time budget instead: each wait is clamped to
// what is left, and no wait starts after the budget.
bool OpenClipboardWithRetry(HWND owner)
{
    static const DWORD kWaitMs[] = {0, 2, 5, 10, 20, 30};
    const LONGLONG start = NowMs();
    for (DWORD wait : kWaitMs) {
        if (wait) {
            const LONGLONG left = kBudgetMs - (NowMs() - start);
            if (left <= 0)
                break;
            ::Sleep(wait < static_cast<DWORD>(left) ? wait : static_cast<DWORD>(left));
        }
        if (::OpenClipboard(owner))
            return true;
    }
    return false;
}

// Owns an HGLOBAL until the clipboard took it (Release) - every other exit frees it.
struct GlobalBlock {
    HGLOBAL h = nullptr;
    GlobalBlock() = default;
    GlobalBlock(const GlobalBlock&) = delete;
    GlobalBlock& operator=(const GlobalBlock&) = delete;
    ~GlobalBlock() { if (h) ::GlobalFree(h); }
    void Release() { h = nullptr; }
};
}  // namespace

ClipResult CopyTextToClipboardEx(HWND owner, const std::wstring& text)
{
    if (text.empty())
        return ClipResult::Ok;

    // Build the block first: the clipboard is then held only for EmptyClipboard + SetClipboardData.
    const SIZE_T bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!mem)
        return ClipResult::NoMemory;
    void* p = ::GlobalLock(mem);
    if (!p) {
        ::GlobalFree(mem);
        return ClipResult::NoMemory;
    }
    std::memcpy(p, text.c_str(), bytes);
    ::GlobalUnlock(mem);

    if (!OpenClipboardWithRetry(owner)) {
        ::GlobalFree(mem);
        return ClipResult::Busy;
    }
    bool ok = false;
    if (::EmptyClipboard())
        ok = ::SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
    ::CloseClipboard();
    if (!ok) {
        ::GlobalFree(mem);   // the clipboard owns the block only after a successful SetClipboardData
        return ClipResult::Failed;
    }
    return ClipResult::Ok;
}

bool CopyTextToClipboard(HWND owner, const std::wstring& text)
{
    return CopyTextToClipboardEx(owner, text) == ClipResult::Ok;
}

// ------------------------------------------------------------------------------------------------ files (T20)

ClipResult CopyFilesToClipboard(HWND owner, const std::vector<std::wstring>& paths, size_t* copied,
    size_t* sameName) noexcept
{
    if (copied)
        *copied = 0;
    if (sameName)
        *sameName = 0;

    // 1. The distinct non-empty paths (util::NormalizeKey: case, '/' vs '\', "\\?\" prefix), in the caller's order, in
    //    the form that goes on the clipboard. Nothing is allocated for the clipboard yet: a std::bad_alloc here leaves
    //    the clipboard untouched (it is caught here: the function is noexcept).
    std::vector<std::wstring> list;
    size_t chars = 0;   // wide characters of the path block, terminators included, without the final NUL
    size_t dupNames = 0;
    try {
        std::unordered_set<std::wstring> seen;
        seen.reserve(paths.size());
        list.reserve(paths.size());
        for (const std::wstring& p : paths) {
            if (p.empty() || p.find(L'\0') != std::wstring::npos)
                continue;
            if (!seen.insert(util::NormalizeKey(p)).second)
                continue;
            // "\\?\C:\x" goes on as "C:\x" when that is a legacy path (< 1024): Explorer parses it reliably. A path
            // of 1024 or more stays as it is (the prefix is needed there; Explorer may fail to paste it).
            // review_T20 re-review 1 O11: the prefix is only dropped when Win32 parsing leaves the result unchanged
            // (FullPath(stored) == stored): "\\?\C:\d\x.dll." or a "\.\" / "\..\" component would name another file.
            std::wstring stored = util::StripLongPrefix(p);
            if (stored != p && (stored.size() >= 1024 || util::FullPath(stored) != stored))
                stored = p;
            const size_t limit = SIZE_MAX / sizeof(wchar_t) / 4;   // far beyond anything GlobalAlloc can give
            if (chars > limit || stored.size() + 1 > limit - chars)
                return ClipResult::NoMemory;
            chars += stored.size() + 1;
            list.push_back(std::move(stored));
        }
        if (sameName && list.size() > 1) {
            // Files of different directories with the same base name (System32\COMCTL32.dll and the WinSxS
            // comctl32.dll): all of them stay on the clipboard (the shell asks what to do when it pastes). K = how many
            // files share their base name (case-insensitive) with another one; a pair counts 2.
            std::unordered_map<std::wstring, size_t> names;
            names.reserve(list.size());
            for (const std::wstring& f : list) {
                std::wstring n = util::BaseName(f);
                if (!n.empty())
                    ::CharUpperBuffW(&n[0], static_cast<DWORD>(n.size()));
                ++names[std::move(n)];
            }
            for (const auto& kv : names)
                if (kv.second > 1)
                    dupNames += kv.second;
        }
    } catch (...) {
        return ClipResult::NoMemory;
    }
    if (list.empty())
        return ClipResult::Ok;
    if (chars + 1 > (SIZE_MAX - sizeof(DROPFILES)) / sizeof(wchar_t))
        return ClipResult::NoMemory;

    // 2. DROPFILES + the double-NUL terminated list, and the "Preferred DropEffect" DWORD - both before the clipboard
    //    is opened (it is then held only for EmptyClipboard + two SetClipboardData calls).
    GlobalBlock drop, effect;
    drop.h = ::GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + (chars + 1) * sizeof(wchar_t));
    if (!drop.h)
        return ClipResult::NoMemory;
    {
        void* p = ::GlobalLock(drop.h);
        if (!p)
            return ClipResult::NoMemory;   // ~GlobalBlock frees the block
        DROPFILES* df = static_cast<DROPFILES*>(p);
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        wchar_t* w = reinterpret_cast<wchar_t*>(static_cast<BYTE*>(p) + sizeof(DROPFILES));
        for (const std::wstring& path : list) {
            std::memcpy(w, path.c_str(), (path.size() + 1) * sizeof(wchar_t));   // with its NUL
            w += path.size() + 1;
        }
        *w = L'\0';   // the list's final NUL (the block is zero-initialised as well)
        ::GlobalUnlock(drop.h);
    }
    // The registered format must exist before the clipboard is opened; 0 = could not be registered (stay without it).
    const UINT effectFormat = ::RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    if (effectFormat) {
        effect.h = ::GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
        if (effect.h) {
            if (DWORD* e = static_cast<DWORD*>(::GlobalLock(effect.h))) {
                *e = kDropEffectCopy;
                ::GlobalUnlock(effect.h);
            } else {
                ::GlobalFree(effect.h);
                effect.h = nullptr;
            }
        }
    }

    // 3. Put them on the clipboard.
    if (!OpenClipboardWithRetry(owner))
        return ClipResult::Busy;
    bool ok = false;
    if (::EmptyClipboard() && ::SetClipboardData(CF_HDROP, drop.h) != nullptr) {
        drop.Release();   // the clipboard owns the block now
        ok = true;
        if (effect.h && ::SetClipboardData(effectFormat, effect.h) != nullptr)
            effect.Release();
    }
    ::CloseClipboard();
    if (!ok)
        return ClipResult::Failed;   // ~GlobalBlock frees whatever the clipboard did not take
    if (copied)
        *copied = list.size();
    if (sameName)
        *sameName = dupNames;
    return ClipResult::Ok;
}

std::wstring LibraryFilePath(const DepModule* m)
{
    if (!m || m->IsMissing() || (m->flags & ModuleFlag::ApiSetVirtual) || m->path.empty())
        return std::wstring();
    return m->path;
}

LibraryCopy CopyLibraryFiles(HWND owner, const std::vector<std::wstring>& paths) noexcept
{
    LibraryCopy r;
    std::vector<std::wstring> files;
    try {
        // review_T21 M1: no Wow64FsRedirectGuard - a 32-bit build's "Sysnative" paths (64-bit target) only exist with
        // redirection ON; FileAccessPath turns a "System32" path (the real one, as PeFile opened it) into "Sysnative".
        files.reserve(paths.size());
        for (const std::wstring& p : paths) {
            bool exists = false;
            if (!p.empty()) {
                const std::wstring api = util::ToFileApiPath(FileAccessPath(p));
                const DWORD a = ::GetFileAttributesW(api.c_str());
                exists = a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
            }
            if (exists)
                files.push_back(ShellPath(p));   // the name Explorer (64-bit) knows: Sysnative -> System32
            else
                ++r.skipped;
        }
    } catch (...) {
        r.clip = ClipResult::NoMemory;
        r.skipped = paths.size();
        return r;
    }
    r.clip = CopyFilesToClipboard(owner, files, &r.copied, &r.sameName);
    if (r.clip != ClipResult::Ok)
        r.copied = r.sameName = 0;
    return r;
}

std::wstring LibraryCopyMessage(const LibraryCopy& r, const wchar_t* prefix) noexcept
{
    std::wstring text;
    try {
        const std::wstring pre = prefix ? prefix : L"Copy Library";
        switch (r.clip) {
        case ClipResult::Ok:
            break;
        case ClipResult::Busy:
            return pre + L": the clipboard is in use by another program. Try again.";
        case ClipResult::NoMemory:
            return pre + L": not enough memory.";
        default:
            return pre + L": the files could not be copied to the clipboard.";
        }
        if (r.copied == 0) {
            text = pre + L": no file to copy";
            if (r.skipped)
                text += L" (" + std::to_wstring(r.skipped) + L" skipped)";
            return text;
        }
        text = L"Copied " + std::to_wstring(r.copied) + L" file(s)";
        if (r.skipped)
            text += L", skipped " + std::to_wstring(r.skipped);
        if (r.sameName)
            text += L"; " + std::to_wstring(r.sameName) + L" share a file name (paste will ask)";
    } catch (...) {
        text.clear();   // out of memory: an empty text (the callers' SetStatus then clears the status line)
    }
    return text;
}

// ------------------------------------------------------------------------------------------------ WOW64 path forms

namespace {
// Expands 8.3 components ("C:\WINDOWS\SYSTEM~1\x.dll"). The file itself may only exist in the real System32 (invisible
// to a WOW64 process with redirection on), so the longest prefix that can be expanded is used and the rest is appended
// unchanged (the same rule as PeFile.cpp LongPathBestEffort).
std::wstring LongPathBestEffort(const std::wstring& p)
{
    if (p.find(L'~') == std::wstring::npos)
        return p;
    std::wstring head = p, tail;
    for (int i = 0; i < 64 && !head.empty(); ++i) {
        const DWORD need = ::GetLongPathNameW(head.c_str(), nullptr, 0);
        if (need) {
            std::wstring buf(need, L'\0');
            const DWORD got = ::GetLongPathNameW(head.c_str(), &buf[0], need);
            if (got && got < need) {
                buf.resize(got);
                return buf + tail;
            }
        }
        const size_t s = head.find_last_of(L"\\/");
        if (s == std::wstring::npos || s < 3)
            break;
        tail = head.substr(s) + tail;
        head.resize(s);
    }
    return p;
}

// 'path' below "%windir%\<from>\" -> the same below "%windir%\<to>\"; "" when it is not below it. 'path' is a full path
// without a "\\?\" prefix.
std::wstring Rebase(const std::wstring& path, const wchar_t* from, const wchar_t* to)
{
    const std::wstring dir = util::WindowsDir() + L"\\" + from + L"\\";
    if (path.size() <= dir.size() || !util::StartsWithNoCase(path, dir))
        return std::wstring();
    return util::WindowsDir() + L"\\" + to + L"\\" + path.substr(dir.size());
}
}  // namespace

std::wstring FileAccessPath(const std::wstring& path)
{
    if (path.empty() || !util::IsWow64Process())
        return path;
    std::wstring full = util::FullPath(path);
    if (full.empty())
        return path;
    // "\\.\C:\..." (device namespace) -> "C:\..." (as PeFile.cpp WantNoRedirect)
    if (full.size() >= 6 && full[0] == L'\\' && full[1] == L'\\' && full[2] == L'.' && full[3] == L'\\' &&
        ((full[4] >= L'A' && full[4] <= L'Z') || (full[4] >= L'a' && full[4] <= L'z')) && full[5] == L':')
        full.erase(0, 4);
    full = LongPathBestEffort(util::StripLongPrefix(full));
    std::wstring native = Rebase(full, L"System32", L"Sysnative");
    return native.empty() ? path : native;
}

std::wstring ShellPath(const std::wstring& path)
{
    if (path.empty() || !util::IsWow64Process())
        return path;
    const std::wstring plain = util::StripLongPrefix(path);
    std::wstring shell = Rebase(plain, L"Sysnative", L"System32");
    if (shell.empty())
        return path;
    return plain.size() == path.size() ? shell : util::AddLongPrefix(shell);
}

}  // namespace ui
