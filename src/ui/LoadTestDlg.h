// LoadTestDlg.h - interface of the isolated LoadLibrary test (T15, implemented in LoadTestDlg.cpp). No ATL/WTL
// types, so it can be included from App.cpp's loadtest branch.
#pragma once
#include <windows.h>
#include <string>

namespace LoadTestDlg {

// Parent-side UI: warn, spawn the other-bitness / same-bitness child with "--loadtest <file> <pipe>",
// show the result. T29c: the warning is a dialog (IDD_LOADTEST_CONFIRM, caption "Dependencies - Load Test", Cancel =
// default) with the "break at the DLL's entry point" option (unchecked every time, disabled for an EXE) and, T30a, a
// "Wait up to [n] seconds (1-3600)" field for the wait for a debugger (starts at loadtest::kDefaultWaitDebuggerSec = 120
// every time; Debug builds take the initial value from DW32_TEST_LT_WAITDBG_SEC). Returns true when handled (also when
// the user cancelled or an error box was shown).
// closePending (optional, T17b1): the frame is closing (its m_closePending); Run then does not start anything
// after the file picker returned (the WM_CLOSE the frame posted to the picker looks like a plain cancel).
bool Run(HWND hWndOwner, const std::wstring& targetFile, const bool* closePending = nullptr);

}  // namespace LoadTestDlg

// Child-side entry for the hidden "--loadtest <file> <pipe>" mode. Called from wWinMain BEFORE the WTL
// module is initialised: must not create windows. Returns the process exit code (see LoadTestDlg.cpp).
int RunLoadTestMode(const std::wstring& file, const std::wstring& pipeName);
