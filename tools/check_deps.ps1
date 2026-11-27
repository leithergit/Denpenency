<#
.SYNOPSIS
  Audits Dependencies build outputs: only classic Windows system DLLs (whitelist), Win7-compatible
  headers, no Win8+ API imports, security flags intact. Exit code 1 on any failure.
.PARAMETER BinRoot
  Root containing <Platform>\<Configuration>\*.exe (default: ..\bin).
.PARAMETER Files
  Explicit list of files to audit (overrides BinRoot scan).
.PARAMETER Dumpbin
  Explicit path of a v143 (14.3x/14.4x) dumpbin.exe. Default: located via vswhere (same rule as build.ps1).
.NOTES
  Whitelists must stay in sync with the import libraries in Common.props / Dependencies.vcxproj:
    base   (Common.props)  : kernel32 user32 gdi32 comctl32 comdlg32 shell32 advapi32 ole32 uxtheme version shlwapi
    GUI    (+ vcxproj)     : the above + oleaut32 msimg32   (atls.lib is static, imports nothing)
  Adding a system DLL = edit the .lib list AND the matching whitelist here.
#>
[CmdletBinding()]
param(
    [string]$BinRoot,
    [string[]]$Files,
    [string]$Dumpbin
)
$ErrorActionPreference = 'Stop'
# ($PSScriptRoot is empty inside param defaults on PowerShell 5.1 with -File, so resolve it here.)
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
if (-not $BinRoot) { $BinRoot = Join-Path $scriptDir '..\bin' }

# ---- locate dumpbin: pinned to v143 (MSVC 14.3x/14.4x), never v145 ----
function Find-Dumpbin {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        $vs = & $vswhere -latest -products * -property installationPath
        if ($vs) {
            $d = Get-ChildItem (Join-Path $vs 'VC\Tools\MSVC') -Directory -ErrorAction SilentlyContinue |
                 Where-Object { $_.Name -match '^14\.[34][0-9]\.' } |
                 Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
            if ($d) {
                $p = Join-Path $d.FullName 'bin\Hostx64\x64\dumpbin.exe'
                if (Test-Path $p) { return $p }
            }
        }
    }
    # fallback: dumpbin on PATH, accepted only if it lives in a 14.3x/14.4x toolset directory
    $cmd = Get-Command dumpbin.exe -ErrorAction SilentlyContinue
    if ($cmd -and $cmd.Source -match '\\MSVC\\14\.[34][0-9]\.') { return $cmd.Source }
    throw 'v143 (14.3x/14.4x) dumpbin.exe not found (install the MSVC v143 toolset; v145 is not acceptable)'
}
if (-not $Dumpbin) { $Dumpbin = Find-Dumpbin }
if ($Dumpbin -notmatch '\\14\.[34][0-9]\.') { Write-Host "ERROR: dumpbin is not from a v143 toolset: $Dumpbin" -ForegroundColor Red; exit 1 }
$dumpbin = $Dumpbin
Write-Host "dumpbin : $dumpbin"

# ---- policy ----
# Whitelists: full file names, lower case (extension is significant: .dll only, no .drv/.ocx/.cpl ...).
$allowedBase = @('kernel32.dll','user32.dll','gdi32.dll','comctl32.dll','comdlg32.dll','shell32.dll',
                 'advapi32.dll','ole32.dll','uxtheme.dll','version.dll','shlwapi.dll')          # == Common.props
$allowedGui  = $allowedBase + @('oleaut32.dll','msimg32.dll')                                   # == + vcxproj (WTL)
# Forbidden patterns, matched against the lower-case name without extension. Message is dedicated.
$forbidden = @('^msvcp','^vcruntime','^msvcr','^ucrtbase','^api-ms-win-','^ext-ms-','^mfc','^atl','^vcomp',
               '^concrt','^vccorlib','^onecore','^mincore','^windowsapp')
# Must be loaded dynamically (LoadLibrary/GetProcAddress), never imported.
$dynamicOnly = @('dbghelp','ntdll')
# Win8+ APIs that must not appear in the import table (must be GetProcAddress'd instead).
$blacklist = @('GetDpiForWindow','GetDpiForSystem','GetSystemMetricsForDpi','SystemParametersInfoForDpi',
    'AdjustWindowRectExForDpi','EnableNonClientDpiScaling','SetThreadDpiAwarenessContext',
    'SetProcessDpiAwarenessContext','GetProcessDpiAwareness','SetProcessDpiAwareness','GetDpiForMonitor',
    'GetThreadDpiAwarenessContext','GetAwarenessFromDpiAwarenessContext','AreDpiAwarenessContextsEqual',
    'GetDpiFromDpiAwarenessContext','IsValidDpiAwarenessContext','GetWindowDpiAwarenessContext',
    'GetSystemDpiForProcess','LogicalToPhysicalPointForPerMonitorDPI','PhysicalToLogicalPointForPerMonitorDPI',
    'SetDefaultDllDirectories','AddDllDirectory','RemoveDllDirectory','IsWow64Process2',
    'CreateFile2','CopyFile2','GetSystemTimePreciseAsFileTime','WaitOnAddress','WakeByAddressSingle','WakeByAddressAll',
    'GetCurrentPackageId','GetCurrentPackageFullName','SetThreadDescription','GetThreadDescription',
    'GetSystemCpuSetInformation','CreateFileMapping2','VirtualAlloc2','MapViewOfFile3','CreateFileMappingFromApp',
    'GetOverlappedResultEx','GetFirmwareType','SetProcessMitigationPolicy','GetProcessMitigationPolicy',
    'PrefetchVirtualMemory','DiscardVirtualMemory','OfferVirtualMemory','EnableMouseInPointer','GetPointerInfo')
$blacklistPrefix = @('PathCch')
$blacklistRegex  = 'ForDpi$|DpiAwarenessContext'
$maxVer = [version]'6.1'

# ---- collect files ----
# `powershell -File check_deps.ps1 -Files a,b` delivers ONE string "a,b" ( -File does not parse arrays): split it on ',' unless
# the whole string is an existing path (a path that really contains a comma). In-process calls (& check_deps.ps1 -Files @(...)) pass through.
if ($Files) { $Files = @($Files | ForEach-Object { if (Test-Path -LiteralPath $_) { $_ } else { $_ -split ',' } } | ForEach-Object { "$_".Trim() } | Where-Object { $_ }) }
if (-not $Files -or $Files.Count -eq 0) {
    if (-not (Test-Path $BinRoot)) { Write-Host "ERROR: bin root not found: $BinRoot"; exit 1 }
    $Files = Get-ChildItem $BinRoot -Recurse -File | Where-Object { $_.Extension -in '.exe','.dll' } |
             Select-Object -ExpandProperty FullName
}
if (-not $Files -or $Files.Count -eq 0) { Write-Host "ERROR: no binaries to audit under $BinRoot"; exit 1 }

$failures = 0
function Fail([string]$file, [string]$msg) {
    $script:failures++
    Write-Host ("  FAIL [{0}] {1}" -f (Split-Path $file -Leaf), $msg) -ForegroundColor Red
}

# Runs dumpbin; returns @{ Ok = <bool>; Lines = <string[]> }. Checks exit code and empty output.
function Invoke-Dumpbin([string]$switch, [string]$file) {
    $out = @(& $dumpbin /nologo $switch $file 2>&1 | ForEach-Object { "$_" })
    $code = $LASTEXITCODE
    if ($code -ne 0) {
        Fail $file "dumpbin $switch failed (exit $code): $($out | Where-Object { $_.Trim() } | Select-Object -First 1)"
        return @{ Ok = $false; Lines = @() }
    }
    if (-not ($out | Where-Object { $_.Trim() })) {
        Fail $file "dumpbin $switch produced no output"
        return @{ Ok = $false; Lines = @() }
    }
    return @{ Ok = $true; Lines = $out }
}

foreach ($f in $Files) {
    if (-not (Test-Path -LiteralPath $f)) { Fail $f "file not found: $f"; continue }
    $f = (Resolve-Path -LiteralPath $f).Path
    Write-Host "== $f"
    # Whitelist choice: the extended GUI list only for a GUI-subsystem binary (not named depcli*, a former console tool);
    # console (CUI) binaries get the base list.
    $rh = Invoke-Dumpbin '/headers' $f
    $isCui = $rh.Ok -and [bool]($rh.Lines | Where-Object { $_ -match '^\s*\d+\s+subsystem \(Windows CUI\)' })
    $isGui = $rh.Ok -and [bool]($rh.Lines | Where-Object { $_ -match '^\s*\d+\s+subsystem \(Windows GUI\)' })
    $isCli = $isCui -or -not $isGui -or ((Split-Path $f -Leaf) -like 'depcli*')
    $allowed = if ($isCli) { $allowedBase } else { $allowedGui }
    Write-Host ("  kind: {0}" -f $(if ($isCli) { 'console (base whitelist)' } else { 'GUI (base + oleaut32, msimg32)' }))

    # (a) dependents: only lines inside "Image has the following [delay load ]dependencies" ... "Summary"
    $r = Invoke-Dumpbin '/dependents' $f
    if ($r.Ok) {
        $dlls = @()
        $inSection = $false
        foreach ($line in $r.Lines) {
            if ($line -match '^\s*Image has the following (delay load )?dependencies') { $inSection = $true; continue }
            if ($line -match '^\s*Summary\b') { $inSection = $false; continue }
            if ($inSection -and $line -match '^\s+(\S+\.[A-Za-z0-9]+)\s*$') { $dlls += $Matches[1] }
        }
        $uniq = @($dlls | ForEach-Object { $_.ToLowerInvariant() } | Sort-Object -Unique)
        Write-Host ("  dependents: " + ($uniq -join ', '))
        if ($uniq.Count -eq 0) { Fail $f 'no dependents parsed (unexpected dumpbin output)' }
        foreach ($d in $uniq) {
            $n = [IO.Path]::GetFileNameWithoutExtension($d)
            $bad = $false
            # debug CRT first: the generic ^vcruntime / ^ucrtbase rules below would otherwise always hit before it
            if ($d -match 'ucrtbased|vcruntime\d+d') { Fail $f "debug CRT DLL dependency: $d"; continue }
            if ($dynamicOnly -contains $n) { Fail $f "forbidden static dependency: $d (must be loaded dynamically)"; continue }
            foreach ($p in $forbidden) {
                if ($n -match $p) { Fail $f "forbidden dependency: $d"; $bad = $true; break }
            }
            if (-not $bad -and ($allowed -notcontains $d)) { Fail $f "dependency not on whitelist: $d" }
        }
    }

    # (b) headers: subsystem version / OS version <= 6.01, security flags kept
    $r = $rh    # already fetched above (needed for the whitelist choice; its failure was reported there)
    if ($r.Ok) {
        $sub = $null; $os = $null; $x64 = $false
        foreach ($line in $r.Lines) {
            if ($line -match '^\s*([0-9]+\.[0-9]+)\s+subsystem version') { $sub = [version]$Matches[1] }
            elseif ($line -match '^\s*([0-9]+\.[0-9]+)\s+operating system version') { $os = [version]$Matches[1] }
            elseif ($line -match '^\s*8664\s+machine') { $x64 = $true }
        }
        Write-Host ("  subsystem version: {0}   OS version: {1}" -f $sub, $os)
        if (-not $sub) { Fail $f 'cannot read subsystem version' }
        elseif ($sub -gt $maxVer) { Fail $f "subsystem version $sub > 6.01" }
        if (-not $os) { Fail $f 'cannot read operating system version' }
        elseif ($os -gt $maxVer) { Fail $f "operating system version $os > 6.01" }
        $need = @('Dynamic base','NX compatible','Control Flow Guard')
        if ($x64) { $need += 'High Entropy Virtual Addresses' }
        foreach ($flag in $need) {
            if (-not ($r.Lines | Where-Object { $_ -match [regex]::Escape($flag) })) { Fail $f "missing security flag: $flag" }
        }
    }

    # (c) imports (regular + delay-load): Win8+ blacklist
    $r = Invoke-Dumpbin '/imports' $f
    if ($r.Ok) {
        $names = New-Object 'System.Collections.Generic.HashSet[string]'
        foreach ($line in $r.Lines) {
            # "   1A3 GetDpiForWindow" (hint name) or "   0000000140002B34   EA DecryptFileW" (delay load: rva hint name)
            if ($line -match '^\s+(?:[0-9A-Fa-f]+\s+){1,2}([A-Za-z_][A-Za-z0-9_@\?\$]*)\s*$') { [void]$names.Add($Matches[1]) }
        }
        if ($names.Count -eq 0) { Fail $f 'no imported symbols parsed (unexpected dumpbin output)' }
        $hit = @()
        foreach ($n in $names) {
            if ($blacklist -contains $n) { $hit += $n; continue }
            if ($n -match $blacklistRegex) { $hit += $n; continue }
            foreach ($p in $blacklistPrefix) { if ($n.StartsWith($p)) { $hit += $n; break } }
        }
        foreach ($h in ($hit | Sort-Object -Unique)) { Fail $f "Win8+ API in import table: $h" }
        Write-Host ("  imported symbols: {0}   blacklist hits: {1}" -f $names.Count, @($hit | Sort-Object -Unique).Count)
    }
}

if ($failures -gt 0) {
    Write-Host "check_deps: $failures failure(s)" -ForegroundColor Red
    exit 1
}
Write-Host ("check_deps: OK ({0} file(s))" -f $Files.Count) -ForegroundColor Green
exit 0
