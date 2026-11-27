// Report.h - report export of a DepGraph (T14): text tree, JSON, CSV. Pure Win32 + STL, no UI, no ATL.
//
// All three formats are built from the finished graph in memory (iterative walks, never recursive) and are
// encoded as UTF-8 WITH a byte order mark (EF BB BF) by Encode(). Lone UTF-16 surrogates in names are replaced
// by U+FFFD before the conversion.
//
// ---- The tree (text and JSON) ----
//   Same tree as the command-line test tool's -chain output: the root, then for every module its Static / Delay out-edges in import order
//   (Forwarded edges are not part of it). A module's full subtree appears ONCE, under the edge that has
//   DepEdge::treeChild; every other edge to an already expanded module is a leaf marked "repeated". That includes
//   an edge that points back to the root (a dependency cycle): it is a "repeated" leaf, not an unmarked one.
//
// ---- JSON (one object, the root node; same node structure as the predecessor tool's JsonReport) ----
//   Node fields (2-space indent, UTF-8):
//     "name"             string  the name as imported (root: file name)
//     "id"               number  [extra] DepModule id: the same module has the same id wherever it appears;
//                                the number of distinct ids == "Modules" of the text header / CSV row count
//     "path"             string  full path, "" when not found
//     "found"            bool    a file was found and it is usable (not missing / wrong machine / API set w/o host)
//     "is64Bit"          bool    machine is x64 / ARM64 / IA64
//     "machineType"      string  same strings as the original: "x64 (64-bit)", "x86 (32-bit)", "ARM", "ARM64",
//                                otherwise "Unknown (<decimal machine value>)"; "" when not found
//     "isDelayLoad"      bool    the edge from the parent is a delay-load import (root: false)
//     "error"            string  only present when something is wrong: "not found", "machine mismatch",
//                                "parse failed: <reason>", "api set without host", "partial tables"
//                                (like the original: omitted on nodes without a problem)
//     "resolvedBy"       string  [extra] how the name was resolved (ResolveHowName: "AppDir", "System32", ...)
//     "repeated"         bool    [extra] only present (true) on a leaf whose module is expanded elsewhere
//     "incomplete"       bool    [extra] only on the root, only when the analysis was cancelled (partial graph)
//     "missingFunctions" array   symbols the importer wants that the target does not export ("Func" / "#12")
//     "dependencies"     array   child nodes
//   Differences from the predecessor tool's JsonReport (all 9 original fields keep name, type and nesting):
//     * extra fields: id, resolvedBy, repeated, incomplete (readers that ignore unknown keys are unaffected);
//     * the file starts with a UTF-8 BOM (strict parsers such as Python json.load(encoding="utf-8") / Node JSON.parse
//       need the BOM stripped: use encoding "utf-8-sig" / strip U+FEFF); the original is BOM-less;
//     * a repeated module is written as a leaf with "repeated": true (its subtree is under its first occurrence);
//       an API set is an ordinary node (found = true, path = host DLL, resolvedBy = "ApiSetSchema");
//     * empty arrays are written on one line ("[]"); the original writes them over several lines;
//     * machineType of an ARMNT image (IMAGE_FILE_MACHINE_ARMNT 0x1C4, Thumb-2, the Windows ARM machine) is
//       written "ARM" like 0x1C0; the original knows only 0x1C0 and writes "Unknown (452)" for ARMNT. Kept on
//       purpose (router decision 2026-11-13, review T14 N1): it only affects 32-bit ARM PEs.
//
// ---- CSV (RFC 4180, CRLF, header row, one row per module of the graph incl. the root) ----
//   Id,Name,Path,Status,Machine,Level,ResolvedBy,Flags,ImportedBy,Imports,MissingSymbols,Problems
//   Status: OK / WARN / MISSING / MISMATCH / PARSE-FAILED / API-SET. Flags: ';'-separated words.
//   Formula injection: Name / Path / Machine values (taken from untrusted PE files) that start with = + - @ TAB or CR
//   get a leading apostrophe ('=1+1.dll) before the RFC 4180 quoting, so that Excel does not evaluate them.
//
// ---- Text ----
//   Header (file, machine, counts, complete / INCOMPLETE), a legend, the indented tree
//   "name  [STATUS]  path  (x64)  (delay-load)  (repeated, see above)  missing: a, b", and the problem list.
#pragma once
#include <windows.h>
#include <string>
#include "core/DepGraph.h"

namespace report {

enum class Format { Text, Json, Csv };

const wchar_t* FormatName(Format f);   // "Text", "JSON", "CSV"
const wchar_t* FormatExt(Format f);    // "txt", "json", "csv" (no dot)

// Report text (UTF-16, no BOM).
std::wstring Build(Format f, const DepGraph& g);
// UTF-8 bytes with BOM of a UTF-16 string.
std::string Encode(const std::wstring& text);
// Writes 'bytes' to 'path' (created / replaced). The data goes to a uniquely named temporary file next to the
// target ("<path>.dw32<pid>_<n>.tmp", created with CREATE_NEW) and replaces 'path' by MoveFileEx, so a failure
// never damages an existing file; the temporary file is removed on failure (a crash can leave it behind).
// Paths of 240+ characters are used with the "\\?\" prefix. Because the file is REPLACED, not rewritten, an
// existing target loses its ACL, read-only / hidden attributes and hard links, and a symbolic link as target is
// replaced by the file itself (acceptable for a freshly exported report; review T14 P2).
// On failure returns false and sets *err (a Win32 error, never 0).
bool WriteBytes(const std::wstring& path, const std::string& bytes, DWORD* err);
// Build + Encode + WriteBytes.
bool WriteReport(const std::wstring& path, Format f, const DepGraph& g, DWORD* err);

// The string / field encoders of the JSON / CSV writers (exposed for selftest-report): a JSON string literal with
// the quotes (\" \ \n \r \t, other control characters as \u00xx) and one CSV field (formula prefix, RFC 4180 quoting).
std::wstring JsonString(const std::wstring& s);
std::wstring CsvField(const std::wstring& s);

// One problem as a single line (no newline): "KIND  name[!symbol]  <- importer  [delay-load] [benign] xN : detail".
std::wstring ProblemLine(const DepGraph& g, const DepProblem& p);
// "OK" / "WARN" / "MISSING" / "MISMATCH" / "PARSE-FAILED" / "API-SET" for a module (WARN: partial tables or an
// importer asks for symbols the module does not export).
const wchar_t* ModuleStatus(const DepGraph& g, const DepModule& m);

}  // namespace report
