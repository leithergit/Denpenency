// Clipboard.h - one shared "put this text on the clipboard" helper for the panes and viewers (T17b2; replaces the
// three private copies in ModuleList / SymbolList / Extras and the retry-less one in ModuleTree).
#pragma once
#include <windows.h>
#include <string>
#include <vector>

struct DepModule;   // core/DepGraph.h

namespace ui {

// Why a copy did not work (CopyTextToClipboardEx), so a caller with a status bar can say the right thing.
enum class ClipResult {
    Ok,         // the clipboard holds the text (also: empty text, nothing to do)
    NoMemory,   // the memory block for the text could not be allocated / locked; clipboard untouched
    Busy,       // OpenClipboard kept failing: another program holds the clipboard; clipboard untouched
    Failed,     // EmptyClipboard / SetClipboardData failed after the clipboard was opened
};

// Puts 'text' on the clipboard as CF_UNICODETEXT. An empty text is not an error and does nothing (Ok).
//
// OpenClipboard fails while another program (clipboard manager, remote desktop) holds the clipboard. The helper
// allocates the memory block BEFORE it opens the clipboard (so the clipboard is not emptied when the allocation fails
// and is held for the shortest possible time) and then retries opening it up to 6 times, with waits that grow
// (0, 2, 5, 10, 20, 30 ms nominal). The whole retry loop has a hard time budget of 75 ms (measured with the
// performance counter; each wait is clamped to what is left of it). Sleep() rounds up to the timer tick (about
// 15.6 ms by default; this process does not change it), so one wait can overshoot by up to a tick: the UI thread is
// blocked for about 75 ms + 1 tick, i.e. roughly 90 ms at the very worst, plus the time of the OpenClipboard calls
// themselves. It is not blocked at all when the clipboard is free (the normal case). On failure the previous clipboard
// content is untouched (except Failed).
ClipResult CopyTextToClipboardEx(HWND owner, const std::wstring& text);

// Same, true when the clipboard holds the text. Callers that have a status bar report a failure.
bool CopyTextToClipboard(HWND owner, const std::wstring& text);

// ---------------------------------------------------------------------------------------------------------------------
// Files (T20, "Copy Library"). The clipboard then holds what Explorer's own Copy puts
// there, so Explorer / any file manager can paste the files: CF_HDROP (DROPFILES, fWide = TRUE, every path ends with a
// NUL and the list with a second one) and the registered format "Preferred DropEffect" = DWORD DROPEFFECT_COPY (1).
//
// 'paths': full paths. Empty paths and paths with an embedded NUL are ignored; duplicates (util::NormalizeKey: without
// regard to case, '/' = '\', "\\?\" prefix ignored) are put on the clipboard once. A "\\?\" prefix is dropped when the
// path without it is shorter than 1024 ("\\?\C:\x" -> "C:\x") and Win32 parsing does not change it (a trailing '.'
// or ' ', a "." / ".." component keep the prefix); otherwise the path is written as given, and Explorer may fail to
// paste it.
// Case rules (review_T20 re-review 1 O12): the de-duplication key is the graph's own key (util::NormalizeKey), which
// folds ASCII case only - two paths that differ only in non-ASCII case are NOT merged (they would already be two
// modules of the graph); the same-name count below folds full Unicode case (CharUpperBuffW), so such a pair is at least
// reported in K. The files are NOT checked here (the shell reports a vanished file when it pastes); CopyLibraryFiles
// below filters. *copied (optional) = the number of distinct paths on the clipboard. *sameName (optional) = how many of
// those share their base name (case-insensitive) with another one: files of different directories but the same name
// (System32\COMCTL32.dll and the WinSxS comctl32.dll) are ALL kept (the shell asks on paste), a pair counts 2; the count
// is for a status hint (LibraryCopyMessage). No path left = Ok, *copied = 0, the clipboard is untouched (as for an empty
// text).
// Same retry / time budget as CopyTextToClipboardEx; both blocks are allocated BEFORE the clipboard is opened; a block
// is freed on every failure path (the clipboard owns it only after SetClipboardData succeeded); allocation failures
// (also std::bad_alloc while the list is built) give NoMemory with the clipboard untouched. If only the "Preferred
// DropEffect" block cannot be stored (or its format cannot be registered) the call is still Ok: without it every paste
// target copies by default. Never throws (noexcept).
ClipResult CopyFilesToClipboard(HWND owner, const std::vector<std::wstring>& paths, size_t* copied = nullptr,
    size_t* sameName = nullptr) noexcept;

// The file of a module of the dependency graph that "Copy Library" may copy: its full path, or an empty string for
// nullptr, a missing module (NotFound), an api-set virtual placeholder and any other module without a file.
// MAY THROW std::bad_alloc (it returns a copy of the path): call it inside a try, like the rest of the handler.
std::wstring LibraryFilePath(const DepModule* module);

// Result of CopyLibraryFiles: 'copied' files are on the clipboard (clip == Ok), 'skipped' entries of the input were not
// copyable (empty path = no file, or the file is gone / is a directory). Counting: an input entry that is a duplicate of
// another existing entry is neither copied nor skipped (so copied + skipped can be less than the input size); a missing
// file listed twice counts as skipped twice. 'sameName' = see CopyFilesToClipboard.
struct LibraryCopy {
    ClipResult clip = ClipResult::Ok;
    size_t copied = 0;
    size_t skipped = 0;
    size_t sameName = 0;
};

// One entry per selected item (an empty string for an item without a file, see LibraryFilePath): drops the entries
// whose file does not exist (GetFileAttributes of FileAccessPath(path), WOW64 redirection left ON - see below) and puts
// the rest on the clipboard with CopyFilesToClipboard, each as ShellPath(path) (a 32-bit build: "%windir%\Sysnative\x"
// goes on as "%windir%\System32\x", the name the 64-bit Explorer knows). With nothing left the clipboard is untouched.
// Never throws (noexcept; out of memory = clip NoMemory).
LibraryCopy CopyLibraryFiles(HWND owner, const std::vector<std::wstring>& paths) noexcept;

// Status bar text for a result: "Copied N file(s)" / "Copied N file(s), skipped M" / a reason for a failure; a "; K share
// a file name (paste will ask)" suffix is added when K > 0 (e.g. "Copied 365 file(s), skipped 48; 2 share a file name
// (paste will ask)"). 'prefix' (default "Copy Library") starts the messages that do not begin with "Copied"
// ("<prefix>: no file to copy", "<prefix>: not enough memory.", ...). Never throws; out of memory gives an empty text.
std::wstring LibraryCopyMessage(const LibraryCopy& r, const wchar_t* prefix = L"Copy Library") noexcept;

// ---------------------------------------------------------------------------------------------------------------------
// WOW64 path forms for file access to the graph's paths (review_T21 M1; used by CopyLibraryFiles and the T21 copy).
// A 32-bit build analysing a 64-bit target stores the target's system DLLs as "%windir%\Sysnative\..." (Resolver
// MapForTarget, KnownDlls): that alias exists only for a WOW64 process WITH redirection enabled, so it must never be
// used inside a util::Wow64FsRedirectGuard. Paths typed / opened under "%windir%\System32\..." mean the REAL System32
// (PeFile opens them with the guard, PeFile.cpp WantNoRedirect). Instead of a guard (which allows only CreateFileW /
// GetFileAttributesW / FileMap::Open, Wow64.h) these helpers turn every such path into one that works with
// redirection ON for any Win32 API (CopyFileExW included):
//   FileAccessPath: WOW64 process and the path (after GetFullPathName, "\\?\" / "\\.\X:" removal and an 8.3 expansion
//                   of the leading components, as WantNoRedirect) is below "%windir%\System32\" -> the same path below
//                   "%windir%\Sysnative\"; anything else (and every path in a 64-bit build / on a 32-bit OS) unchanged.
//   ShellPath:      WOW64 process and the path is below "%windir%\Sysnative\" -> the same path below
//                   "%windir%\System32\" (for other processes, e.g. a paste into the 64-bit Explorer); else unchanged.
//                   It ASSUMES the receiving process is 64-bit (review_T21 O-R4): a 32-bit file manager, or the file
//                   dialog of a 32-bit program, that gets such a path reads "System32" as SysWOW64 (the 32-bit DLL).
//                   Explorer - the main receiver (paste, "explorer /select,") - is 64-bit on a 64-bit OS.
// Both MAY THROW std::bad_alloc.
std::wstring FileAccessPath(const std::wstring& path);
std::wstring ShellPath(const std::wstring& path);

}  // namespace ui
