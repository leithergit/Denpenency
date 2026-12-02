# Dependencies（原生 Win32 版）

[English](README.md) | **简体中文**

用原生 Win32 / WTL 编写的工具，用来查看 Windows PE 文件（.exe、.dll、.ocx、.sys 等）的 DLL 依赖。

## 功能

- **依赖树**：三种树构建方式（Options > Tree Build Behaviour：Child Only / Recursive on Direct Imports Only / Recursive），标记导入循环、缺失模块和 CPU 架构不匹配的模块，支持 Expand All / Collapse All 和树内查找 Find in Tree（Ctrl+F）。
- **导入 / 导出列表**：显示选中模块的导入和导出，用虚拟列表实现，速度快；支持排序、过滤、复制，以及 C++ 名称反修饰（View > Undecorate C++ Names，F10）。
- **模块列表**：列出所有已解析的模块（路径、解析方式、架构、版本等）。另有 **Problems** 视图（Ctrl+P），汇总缺失模块、缺失函数、架构不匹配的模块和 PE 解析错误。
- **按 Windows 加载器规则解析**：API Set、KnownDLLs、内嵌 manifest 中的并行程序集（SxS）、延迟加载导入（以时钟角标显示）、用户搜索目录（Options > Search Folders...）。View 菜单提供 Manifest、API Set Schema、Known DLLs 查看窗口。
- **x86 与 x64**：任一位数的构建都能分析 32 位和 64 位文件。
- **多标签页**：每个被分析的文件一个标签，可同时分析多个文件；Ctrl+Tab / Ctrl+Shift+Tab 切换，Ctrl+W 关闭。
- **加载测试**（Load Test）：在单独的测试进程中真正加载文件，报告最后一个加载成功的模块和 Windows 错误码（126 / 127 / 193 等）。
- **复制所有依赖到目录**（Copy All Dependencies to Folder）：把文件的依赖复制到一个目录，例如用来制作绿色版程序包。
- **导出报告**（Export Report，Ctrl+S）：文本树、JSON 或 CSV 模块列表。
- **小巧、无额外依赖**：静态 CRT，不依赖 MFC / msvcp / msvcr / vcruntime，只使用 Windows 系统 DLL。支持按显示器 DPI 缩放。

## 系统要求

- Windows 7 SP1 及以上（manifest 中声明支持 Windows 7、8、8.1、10、11）。
- 提供 x86 和 x64 两个版本。静态链接，无需安装 Visual C++ 运行库。

## 构建

需要：Visual Studio 2022（或装有 MSVC v143 生成工具的更新版 Visual Studio）及"使用 C++ 的桌面开发"工作负载、Windows SDK 10。平台工具集在 `DW32Toolset.props` 中固定为 v143。

- Visual Studio：打开 `Dependencies.sln`，生成 `Release | x64` 或 `Release | Win32`。
- MSBuild（在开发者命令提示符中）：

  ```
  msbuild Dependencies.sln /m /p:Configuration=Release /p:Platform=x64
  msbuild Dependencies.sln /m /p:Configuration=Release /p:Platform=Win32
  ```

- 脚本（默认构建 Release x64 和 Release Win32）：

  ```
  powershell -NoProfile -ExecutionPolicy Bypass -File build.ps1
  ```

输出：`bin\<Platform>\<Configuration>\Dependencies.exe`（Platform 为 `x64` 或 `Win32`）。

## 用法

- **下载**：从 Releases 下载预编译包。win-x64 包含 `Dependencies_x64.exe` 和 `Dependencies_x86.exe`，二者放在同一目录即可互相对另一种位数的文件做 Load Test；win-x86 包只含 `Dependencies_x86.exe`（用于 32 位 Windows）。无需安装，也无需 Visual C++ 运行库。
- **打开文件**：File > Open...（Ctrl+O）、File > Open Recent、把一个或多个文件拖放到窗口上，或在命令行传入文件路径（`Dependencies.exe file1.dll file2.exe`）。
- **加载测试**（Options > Load Test...）：文件本身及其所有依赖的 DllMain（以及 TLS 回调）会在测试进程中**真正执行**，因此只测试你信任的文件。对 DLL，确认对话框提供选项"Break at the DLL's entry point (int3) and wait for a debugger to attach"（在 DLL 入口点注入 int3 断点并等待调试器附加），以及"Wait up to [n] seconds"（等待秒数，默认 120，范围 1-3600）。测试进程必须与目标文件的架构相同：要测试另一种架构的文件，请把两个版本放在同一目录，并分别命名为 `Dependencies_x86.exe` 和 `Dependencies_x64.exe`（win-x64 发行包已按此布局）。
- **Copy All Dependencies to Folder...**（File 菜单，或依赖树根节点的右键菜单）：可选择是否包含 VC/MFC 运行库（"Include VC/MFC runtime libraries (VCRuntime: vcruntime, msvcp, MFC, ATL, UCRT ...)"，**默认勾选**，即使这些库位于系统目录也会复制）、Windows 系统库、主文件本身、延迟加载的依赖；同名冲突处理：Skip（跳过）/ Overwrite（覆盖）/ Rename（重命名）。如果本机存在同名 VC++ 2015-2026 运行库（vcruntime140、msvcp140、mfc140u 等）的多个版本（程序目录、System32 / SysWOW64、各 Visual Studio 安装的 Redist 目录），开始复制前会弹框让你选择使用哪一套（Release 与 Debug 分别选择）：每套显示工具集（VS2019 / VS2022 / VS2026 等）、文件版本、来源目录、是否兼容 Windows 7、是否导出了程序需要的全部函数，默认选中最新的 Windows 7 兼容套（"Recommended"）；只有一个版本时不弹框。若所选套的某个文件未能以原名写入（Skip / Rename 且目标目录已有同名文件，或目标目录就是被分析程序自带该文件的目录），复制结果中会给出警告并列出该文件。
- **图标图例**：Help > About Dependencies... 中列出依赖树中每种图标的含义（可执行文件、DLL、KnownDLLs、API Set、SxS、.NET、未找到、CPU 架构不匹配、文件无效、导入循环、已在别处显示、延迟加载）。
- 设置保存在 exe 同目录的 `settings.ini` 中（该目录不可写时保存到 `%APPDATA%\Dependencies`）。

## 已知限制

- 用 Visual Studio 2026 / MSVC 14.5x（v145 工具集）构建的程序无法在 Windows 7 上运行，需要 14.5x 版 VC 运行库的程序也是如此。本工程因此固定使用 v143。
- 对另一种架构的 manifest 采用的 SxS 回退解析不是完整的 SxS 实现（不支持发布者策略 publisher policy）。
- 不模拟 `.local` 重定向、`SetDllDirectory` 等运行时对搜索顺序的修改。ARM64EC / ARM64X 混合映像未建模，ARM64 未经测试。
- 一次拖放或命令行最多打开 64 个文件。

## 许可

本项目采用 MIT 许可，见 `LICENSE`。

第三方组件：WTL（Windows Template Library）位于 `third_party/wtl`，沿用其自身许可 Microsoft Public License（MS-PL），见 `third_party/wtl/LICENSE`。
