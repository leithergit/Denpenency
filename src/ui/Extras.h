// Extras.h - T8 interface stubs for the extra features implemented by T14 (res\extras*.rc2).
// Each returns true when it handled the command; false = not implemented (the frame shows a stub message).
// T14 keeps these signatures.
#pragma once
#include <windows.h>
#include <string>

class ModuleTree;
class Document;

namespace Extras {

bool ExportReport(HWND hWndOwner, const Document& doc);
bool ShowProblems(HWND hWndOwner, const Document& doc);
bool ShowManifest(HWND hWndOwner, const Document& doc);
bool ShowApiSets(HWND hWndOwner);
bool ShowKnownDlls(HWND hWndOwner);
// Find a module in the tree; 'next' = F3 (continue the previous search) instead of opening the dialog.
// T18b3: 'tree' = the active tab's tree, nullptr without a tab (the search then reports "no file is open"). The Find
// window does not keep a tree pointer: every later search fetches GetFrameHost()->ActiveTree() (the published tab).
bool FindInTree(HWND hWndOwner, ModuleTree* tree, bool next);

}  // namespace Extras
