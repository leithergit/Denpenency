// App.cpp - entry point: WTL CAppModule + CMessageLoop (T1b skeleton, completed by T8).
// Contract kept for later tasks: top-level window class name is "Dependencies.MainWnd"
// (tools\smoke_gui.ps1 uses it), WM_CLOSE must make the process exit with code 0
// (CMainFrame handles WM_DESTROY itself with PostQuitMessage(0), see MainFrm.h).
//
// Command line:
//   Dependencies.exe [file ...]                   open the files (one tab each, T18b3; at most 64) right
//                                                      after start-up; arguments starting with '-' are ignored
//   Dependencies.exe --loadtest <file> <pipe> [--break-entry <s>]   hidden child mode (T15, T29b): no window,
//                                                      own exit code
#include "Wtl.h"
#include "MainFrm.h"
#include "LoadTestDlg.h"
#include "core/LoadTest.h"
#include "resource.h"
#include <shellapi.h>
#include <string>
#include <vector>

WTL::CAppModule _Module;   // the one and only definition (Wtl.h declares it extern)

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow)
{
    std::vector<std::wstring> initialFiles;
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    if (argv) {
        // The hidden child mode must return BEFORE _Module.Init(): no window, no WTL module.
        if (argc >= 4 && ::lstrcmpiW(argv[1], L"--loadtest") == 0) {
            std::wstring file = argv[2];
            std::wstring pipe = argv[3];
            if (argc > 4) {
                // T29b: "--break-entry <seconds>" (only passed when the break option is on)
                loadtest::ChildOptions opt;
                const bool ok = loadtest::ParseChildOptions(argc - 4, argv + 4, &opt);
                ::LocalFree(argv);
                return ok ? loadtest::ChildMain(file, pipe, opt) : 2;
            }
            ::LocalFree(argv);
            return RunLoadTestMode(file, pipe);
        }
        // T18b3 (mdi_design 6.3): every argument that does not start with '-' is a file (the frame opens at most
        // CMainFrame::kMaxBatchOpen of them). Out of memory: the files collected so far are opened.
        try {
            for (int i = 1; i < argc; ++i) {
                if (argv[i][0] == L'-' || argv[i][0] == L'\0')
                    continue;
                wchar_t full[MAX_PATH * 4] = L"";
                DWORD n = ::GetFullPathNameW(argv[i], static_cast<DWORD>(sizeof(full) / sizeof(full[0])), full, nullptr);
                initialFiles.push_back((n > 0 && n < sizeof(full) / sizeof(full[0])) ? std::wstring(full)
                                                                                     : std::wstring(argv[i]));
            }
        } catch (const std::bad_alloc&) {
        }
        ::LocalFree(argv);
    }

    INITCOMMONCONTROLSEX icc = { sizeof(icc),
        ICC_TREEVIEW_CLASSES | ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES | ICC_STANDARD_CLASSES | ICC_COOL_CLASSES };
    ::InitCommonControlsEx(&icc);

    HRESULT hr = _Module.Init(nullptr, hInst);
    if (FAILED(hr))
        return 1;

    int ret = 1;
    bool workersAbandoned = false;
    {
        WTL::CMessageLoop loop;
        _Module.AddMessageLoop(&loop);

        CMainFrame frame;
        if (frame.CreateFrame(nCmdShow, initialFiles) != nullptr)
            ret = loop.Run();
        workersAbandoned = frame.WorkersAbandoned();

        _Module.RemoveMessageLoop();
    }
    _Module.Term();

    // T9-fix (review_T9 general-1): an analysis worker missed the Shutdown join budget (5000 ms) and is still
    // running inside DepGraph::Build. Returning would make the CRT run exit(): atexit handlers and the
    // destructors of static objects - KnownDlls / ApiSet tables, Path constants... - that the worker still
    // reads (use-after-free, crash / WER at exit). The CRT is linked statically (/MT), so that teardown lives in
    // this EXE and runs ONLY from exit() after wWinMain returns: ExitProcess skips it entirely (it terminates
    // the other threads first, then sends DLL_PROCESS_DETACH to the DLLs - system DLLs only, none of which owns
    // our statics). Safe because everything that must persist is already done: the settings were written in
    // WM_DESTROY (SaveState -> INI via WritePrivateProfileString, synchronous); the frame and the WTL module are
    // gone; the OS reclaims memory and handles. No thread_local / TLS destructors exist in this program.
    // A killed worker never writes a user file or the settings: it reads PE files and the registry and
    // posts messages. The one thing it can write is the temp .manifest that Sxs (core) creates in %TEMP% while it
    // resolves a side-by-side manifest: killed in that window it leaves one stray file there (harmless, not
    // picked up by anything; T17b1 corrected the former "it only reads" claim, review_T9 R1-4).
    // ExitProcess vs TerminateProcess(GetCurrentProcess(), ret) (review_T9 R1-5): ExitProcess is kept. It also
    // skips the CRT teardown (the point of this branch) and additionally lets the system DLLs run their
    // DLL_PROCESS_DETACH (flush / release their own state), which TerminateProcess would skip. The risk that
    // speaks for TerminateProcess - a worker killed while it holds the loader lock - needs the worker to be inside
    // LoadLibrary / a DllMain at that moment; the only run-time library load of the program is the lazy dbghelp
    // load of core/Undecorate (driven by the UI thread), and the worker had its 5 s grace. Not observed in the
    // GUI tests (t9_gui item 7). If a hang here is ever seen,
    // TerminateProcess is the drop-in replacement (nothing that must persist is pending).
    // Exit code 0 as for a normal WM_CLOSE (smoke contract). Covered by the GUI regression tests.
    if (workersAbandoned) {
#ifdef _DEBUG
        // Negative control for the test (Debug only): return normally -> the race happens (exit code 3, see the
        // Debug hook in Document.cpp).
        wchar_t v[4] = L"";
        if (::GetEnvironmentVariableW(L"DW32_TEST_NO_FAST_EXIT", v, 4) == 1 && v[0] == L'1')
            return ret;
#endif
        ::ExitProcess(static_cast<UINT>(ret));   // 0: WM_DESTROY posts WM_QUIT with 0
    }
    return ret;
}
