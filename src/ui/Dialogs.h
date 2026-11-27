// Dialogs.h - the modal dialogs (T8 interface, implemented by T13 in res\dialogs*.rc2; T20 changed ShowProperties).
// Each returns true when it handled the command; false = not handled (the caller then shows a message in the
// status bar). Signatures are stable except ShowProperties, which takes the caller's IFrameHost since T20 (I9).
// No ATL/WTL types.
#pragma once
#include <windows.h>
#include <string>

class IFrameHost;

namespace Dialogs {

bool ShowSettings(HWND hWndOwner);
bool ShowSearchFolders(HWND hWndOwner);
// T20 (I9 strict): 'host' = the calling pane's Host() (its own view): the module is looked up in THAT view's document
// (not in the published view's). nullptr = no pane context: only the file system is searched (no document).
bool ShowProperties(HWND hWndOwner, const std::wstring& moduleName, IFrameHost* host);
bool ShowAbout(HWND hWndOwner);

}  // namespace Dialogs
