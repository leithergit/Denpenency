<#
.SYNOPSIS
  Builds Dependencies.exe from Dependencies.sln with the MSVC v143 toolset and audits the result.
.DESCRIPTION
  - Locates MSBuild through vswhere (Visual Studio 2022 or newer with the C++ desktop workload).
  - Requires the v143 toolset (MSVC 14.3x / 14.4x). v145 is refused: its STL no longer supports Windows 7.
  - Builds every requested configuration; output goes to bin\<Platform>\<Configuration>\.
  - Runs tools\check_deps.ps1 on the built executables (system DLL whitelist, Win7 header/API checks).
.PARAMETER Configs
  Configurations to build, "Configuration|Platform". Default: Release|x64, Release|Win32.
  With -File a single comma-separated string also works: -Configs "Release|x64,Debug|x64".
.PARAMETER Clean
  Rebuild instead of an incremental build.
.PARAMETER NoAudit
  Skip tools\check_deps.ps1.
.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File build.ps1
  powershell -NoProfile -ExecutionPolicy Bypass -File build.ps1 -Configs "Release|x64,Debug|x64" -Clean
#>
[CmdletBinding()]
param(
    [string[]]$Configs = @('Release|x64', 'Release|Win32'),
    [switch]$Clean,
    [switch]$NoAudit
)
$ErrorActionPreference = 'Stop'
$Configs = @($Configs | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
$root = $PSScriptRoot
$sln = Join-Path $root 'Dependencies.sln'
$vcxproj = Join-Path $root 'Dependencies.vcxproj'

function Die([string]$m) { Write-Host "build.ps1: ERROR: $m" -ForegroundColor Red; exit 1 }

if (-not (Test-Path -LiteralPath $sln)) { Die "solution not found: $sln" }

# ---- locate MSBuild ----
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) { Die 'vswhere.exe not found; install Visual Studio with the "Desktop development with C++" workload' }
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) { Die 'no Visual Studio installation with MSVC x86/x64 tools found' }
$msbuild = Join-Path $vsPath 'MSBuild\Current\Bin\amd64\MSBuild.exe'
if (-not (Test-Path $msbuild)) { $msbuild = Join-Path $vsPath 'MSBuild\Current\Bin\MSBuild.exe' }
if (-not (Test-Path $msbuild)) { Die "MSBuild.exe not found under $vsPath" }
Write-Host "MSBuild : $msbuild"

# ---- v143 toolset check (never fall back to v145) ----
$msvcRoot = Join-Path $vsPath 'VC\Tools\MSVC'
$v143 = Get-ChildItem $msvcRoot -Directory -ErrorAction SilentlyContinue |
    Where-Object { $_.Name -match '^14\.[34][0-9]\.' } | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
if (-not $v143) {
    $have = (Get-ChildItem $msvcRoot -Directory -ErrorAction SilentlyContinue | ForEach-Object Name) -join ', '
    Die "MSVC v143 toolset (14.3x/14.4x) not installed (found: $have). Install 'MSVC v143 build tools' with the Visual Studio Installer."
}
Write-Host "Toolset : MSVC $($v143.Name)"

# The literal <PlatformToolset> may be rewritten by a VS retarget; DW32Toolset.props still pins v143.
$xmlText = [regex]::Replace((Get-Content -LiteralPath $vcxproj -Raw), '(?s)<!--.*?-->', '')
if ($xmlText -notmatch '<Import\b[^>]*?\bProject\s*=\s*["''][^"'']*DW32Toolset\.props["'']') {
    Die 'Dependencies.vcxproj no longer imports DW32Toolset.props; restore it so v143 stays pinned.'
}
$lit = [regex]::Matches($xmlText, '<PlatformToolset>([^<]*)</PlatformToolset>') | ForEach-Object { $_.Groups[1].Value }
if ($lit | Where-Object { $_ -ne 'v143' }) {
    Write-Host "build.ps1: WARNING: Dependencies.vcxproj has PlatformToolset '$($lit -join ',')' (VS retarget?). DW32Toolset.props still forces v143; please set it back." -ForegroundColor Yellow
}
# Common.props (target DW32CheckToolset) additionally fails the build if MSBuild resolves anything but v143 / 14.3x-14.4x.

# ---- build ----
$target = if ($Clean) { 'Rebuild' } else { 'Build' }
$built = @()
foreach ($c in $Configs) {
    $parts = $c.Split('|')
    if ($parts.Count -ne 2 -or -not $parts[0] -or -not $parts[1]) { Die "bad config '$c' (use e.g. 'Release|x64')" }
    $cfg, $plat = $parts
    Write-Host "`n=== $target $cfg|$plat ===" -ForegroundColor Cyan
    & $msbuild $sln "-t:$target" "-p:Configuration=$cfg" "-p:Platform=$plat" -m -nologo -v:minimal '-consoleloggerparameters:Summary;WarningsOnly;ErrorsOnly'
    if ($LASTEXITCODE -ne 0) { Die "build failed for $c (exit $LASTEXITCODE)" }
    $built += $c
}
Write-Host "`nBuilt: $($built -join ', ')" -ForegroundColor Green

# ---- dependency audit ----
if (-not $NoAudit) {
    $files = @($built | ForEach-Object { $cfg, $plat = $_.Split('|'); Join-Path $root "bin\$plat\$cfg\Dependencies.exe" })
    Write-Host "`n=== check_deps ===" -ForegroundColor Cyan
    & (Join-Path $root 'tools\check_deps.ps1') -Files $files
    if ($LASTEXITCODE -ne 0) { Die 'dependency audit failed' }
}

Write-Host "`nbuild.ps1: OK" -ForegroundColor Green
exit 0
