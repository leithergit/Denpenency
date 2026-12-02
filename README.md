# Dependencies (native Win32)

**English** | [简体中文](README.zh-CN.md)

A native Win32 / WTL tool that shows the DLL dependencies of Windows PE files (.exe, .dll, .ocx, .sys, ...). 

## Features

- **Dependency tree** with three tree build modes (Options > Tree Build Behaviour: Child Only / Recursive on Direct Imports Only / Recursive), import-cycle and missing / wrong-architecture markers, Expand All / Collapse All and Find in Tree (Ctrl+F).
- **Imports and exports** of the selected module in fast virtual lists: sorting, filtering, copying, and C++ name undecoration (View > Undecorate C++ Names, F10).
- **Module list** of every resolved module (path, how it was resolved, architecture, version, ...), plus a **Problems** view (Ctrl+P) that collects missing modules, missing functions, wrong-architecture modules and PE errors.
- **Windows loader rules**: API sets, KnownDLLs, side-by-side (SxS) assemblies from embedded manifests, delay-load imports (shown with a clock badge), user search folders (Options > Search Folders...). View menu viewers for the Manifest, API Set Schema and Known DLLs.
- **x86 and x64**: either build analyses both 32-bit and 64-bit files.
- **Tabs**: one tab per analysed file, several analyses at once; Ctrl+Tab / Ctrl+Shift+Tab to switch, Ctrl+W to close.
- **Load Test**: really loads the file in a separate test process and reports the last module that loaded and the Windows error code (126 / 127 / 193, ...).
- **Copy All Dependencies to Folder**: copies the dependencies of a file into a folder, for example to build a portable package.
- **Export Report** (Ctrl+S): text tree, JSON, or CSV module list.
- **Small and self-contained**: static CRT, no MFC / msvcp / msvcr / vcruntime; only Windows system DLLs are used. Per-monitor DPI aware.

## System requirements

- Windows 7 SP1 or later (Windows 7, 8, 8.1, 10, 11 are declared in the manifest).
- x86 and x64 builds. Statically linked: no Visual C++ Redistributable needs to be installed.

## Building

Requirements: Visual Studio 2022 (or a newer Visual Studio with the MSVC v143 build tools installed), the "Desktop development with C++" workload, and Windows SDK 10. The platform toolset is pinned to v143 in `DW32Toolset.props`.

- Visual Studio: open `Dependencies.sln` and build `Release | x64` or `Release | Win32`.
- MSBuild (Developer Command Prompt):

  ```
  msbuild Dependencies.sln /m /p:Configuration=Release /p:Platform=x64
  msbuild Dependencies.sln /m /p:Configuration=Release /p:Platform=Win32
  ```

- Script (builds Release x64 and Release Win32 by default):

  ```
  powershell -NoProfile -ExecutionPolicy Bypass -File build.ps1
  ```

Output: `bin\<Platform>\<Configuration>\Dependencies.exe` (Platform is `x64` or `Win32`).

## Usage

- **Download**: get a prebuilt package from Releases. The win-x64 package contains `Dependencies_x64.exe` and `Dependencies_x86.exe`; keep both in the same folder so that either one can Load Test files of the other architecture. The win-x86 package contains only `Dependencies_x86.exe` (for 32-bit Windows). No installation and no Visual C++ runtime are needed.
- **Open files**: File > Open... (Ctrl+O), File > Open Recent, drag and drop one or more files onto the window, or pass file paths on the command line (`Dependencies.exe file1.dll file2.exe`).
- **Load Test** (Options > Load Test...): the DllMain (and TLS callbacks) of the file and of all its dependencies **run** in the test process, so only test files you trust. For a DLL, the confirmation dialog offers "Break at the DLL's entry point (int3) and wait for a debugger to attach", with "Wait up to [n] seconds" (default 120, range 1-3600). The test process must have the same architecture as the target: to test files of the other architecture, put both builds in the same folder named `Dependencies_x86.exe` and `Dependencies_x64.exe` (the win-x64 release package is already laid out this way).
- **Copy All Dependencies to Folder...** (File menu, or the context menu of the tree root): options for the VC/MFC runtime libraries ("Include VC/MFC runtime libraries (VCRuntime: vcruntime, msvcp, MFC, ATL, UCRT ...)", **checked by default**: these are copied even when they come from the system folder), Windows system libraries, the main file and delay-load dependencies; name conflicts: Skip / Overwrite / Rename. When this computer has several versions of the same VC++ 2015-2026 runtime files (vcruntime140, msvcp140, mfc140u ...: the program folder, System32 / SysWOW64, the Redist folders of each Visual Studio installation), the copy first asks which set to use (Release and Debug separately): every set shows its toolset (VS2019 / VS2022 / VS2026 ...), file version, source folder, Windows 7 compatibility and whether it exports everything the program imports, and the newest Windows 7 compatible set is selected by default ("Recommended"). With only one version nothing is asked. When a file of the chosen set is not written under its own name (Skip or Rename and the folder already has that file, or the folder holds the analysed program's own copy), the summary warns and lists it.
- **Icon legend**: Help > About Dependencies... shows what every tree icon means (executable, DLL, KnownDLLs, API set, SxS, .NET, not found, wrong CPU architecture, invalid file, import cycle, already shown elsewhere, delay-load).
- Settings are stored in `settings.ini` next to the exe (or under `%APPDATA%\Dependencies` when that folder is not writable).

## Known limitations

- Building with Visual Studio 2026 / MSVC 14.5x (v145 toolset) gives binaries that do not run on Windows 7, and the same goes for any program that needs the 14.5x VC runtime. This project is pinned to v143 for this reason.
- The SxS fallback for manifests of the other architecture is not a full SxS implementation (no publisher policy).
- `.local` redirection, `SetDllDirectory` and other run-time changes to the search order are not modeled. ARM64EC / ARM64X hybrid images are not modeled, and ARM64 has not been tested.
- At most 64 files are opened in one drag-and-drop or command line.

## License

This project is licensed under the MIT License; see `LICENSE`.

Third-party: WTL (Windows Template Library) in `third_party/wtl` keeps its own license, the Microsoft Public License (MS-PL); see `third_party/wtl/LICENSE`.
