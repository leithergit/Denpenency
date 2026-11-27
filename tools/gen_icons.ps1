<#
.SYNOPSIS
  Build-time generator for the toolbar icon set (res\toolbar\*.ico, toolbar_ids.h, toolbar_icons.rc2).

.DESCRIPTION
  Draws every icon with System.Drawing (GraphicsPath, anti-aliased) at 16/20/24/32/40/48 px,
  and writes multi-frame .ico files whose frames are plain 32bpp BGRA DIB (BMP) frames + AND mask
  (no PNG frames -> LoadImage / ImageList / LoadIconWithScaleDown on Win7 all work).
  T19b: also renders the application icon app.ico (res\app.ico, resource IDI_APP = 103, referenced from app.rc):
  16/20/24/32/40/48/64 px DIB frames + one 256 px PNG-compressed frame (Vista+ standard; a 256 px DIB would add
  ~264 KB to every exe; Win7 SP1 = the minimum OS supports PNG icon frames, nothing below 256 px uses PNG).
  Output is deterministic: same script + same GDI+ => identical bytes.
  System.Drawing is used ONLY here (dev machine, build time). Nothing in the product depends on it.

  Run:  powershell -NoProfile -ExecutionPolicy Bypass -File tools\gen_icons.ps1
        [-OutDir <dir>] [-PreviewPath <png>] [-PreviewZoom 1] [-Verify]
        -Check
  Default output: res\toolbar\*.ico + toolbar_ids.h + toolbar_icons.rc2, and res\app.ico.
  With an explicit -OutDir everything (app.ico included) goes into that directory.

  -Verify      after writing, parse every .ico back (own parser + System.Drawing.Icon) and check
               frame sizes / bit depth / alpha; exit code 1 on failure.
               NOT read-only: the files are WRITTEN first (with the default OutDir that overwrites res\), and only the
               fresh output is parsed, so -Verify cannot notice that res\ differs from what this script produces.
  -Check       read-only drift check (review_T19b O3): generates everything into a unique temporary directory under
               %TEMP% (removed at the end), compares every generated file byte for byte with the committed one in
               res\toolbar\ / res\app.ico (and reports files of res\toolbar\ that the script no longer generates),
               never writes res\. Exit code 1 on any difference. Cannot be combined with -OutDir / -Verify / -PreviewPath.
  -PreviewPath render a contact sheet (all icons x all sizes, light + dark background) from the .ico files.
#>
param(
    [string]$OutDir = '',
    [string]$PreviewPath = '',
    [int]$PreviewZoom = 1,
    [switch]$Verify,
    [switch]$Check
)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'

# ------------------------------------------------------------------ -Check (read-only drift check, see .DESCRIPTION)
if ($Check) {
    if ($OutDir -ne '' -or $Verify -or $PreviewPath -ne '') { Write-Host '-Check cannot be combined with -OutDir / -Verify / -PreviewPath'; exit 2 }
    $resDir = Join-Path (Split-Path -Parent $PSScriptRoot) 'res'
    $tmp = Join-Path ([System.IO.Path]::GetTempPath()) ('gen_icons_check_' + [guid]::NewGuid().ToString('N'))
    $checkFail = 0
    try {
        New-Item -ItemType Directory -Path $tmp | Out-Null
        # a child run does the generation, so every exit path of the generator leaves this process in charge of the cleanup.
        # The child is the same host as this run (powershell.exe or pwsh.exe; review_T19b O4-R: $PSHOME of pwsh 7 has no
        # powershell.exe)
        & (Get-Process -Id $PID).Path -NoProfile -ExecutionPolicy Bypass -File $PSCommandPath -OutDir $tmp | Out-Host
        if ($LASTEXITCODE -ne 0) { Write-Host "FAIL: the generator itself failed (exit $LASTEXITCODE)"; $checkFail++ }
        else {
            $generated = @(Get-ChildItem -LiteralPath $tmp -File)
            foreach ($f in $generated) {
                $ref = if ($f.Name -eq 'app.ico') { Join-Path $resDir 'app.ico' } else { Join-Path $resDir ('toolbar\' + $f.Name) }
                if (-not (Test-Path -LiteralPath $ref)) { Write-Host "DIFF missing in res: $ref"; $checkFail++; continue }
                if ((Get-FileHash -LiteralPath $f.FullName -Algorithm SHA256).Hash -ne (Get-FileHash -LiteralPath $ref -Algorithm SHA256).Hash) {
                    Write-Host "DIFF content differs: $ref"; $checkFail++
                }
            }
            $names = @($generated | ForEach-Object { $_.Name })
            foreach ($f in @(Get-ChildItem -LiteralPath (Join-Path $resDir 'toolbar') -File)) {
                if ($names -notcontains $f.Name) { Write-Host "DIFF not generated any more: $($f.FullName)"; $checkFail++ }
            }
            if ($checkFail -eq 0) { Write-Host "Check OK: $($generated.Count) generated files are byte-identical to res\ (nothing was written there)" }
        }
    }
    finally { Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue }
    if ($checkFail -gt 0) { Write-Host "Check FAILED: $checkFail difference(s)"; exit 1 }
    exit 0
}
Add-Type -AssemblyName System.Drawing

$defaultOut = [string]::IsNullOrEmpty($OutDir)
if ($defaultOut) { $OutDir = Join-Path (Split-Path -Parent $PSScriptRoot) 'res\toolbar' }
if (-not (Test-Path -LiteralPath $OutDir)) { New-Item -ItemType Directory -Path $OutDir | Out-Null }
$OutDir = (Resolve-Path -LiteralPath $OutDir).Path
$AppDir = $OutDir; if ($defaultOut) { $AppDir = Split-Path -Parent $OutDir }       # res\app.ico (IDI_APP lives in resource.h / app.rc)

$Sizes   = @(16, 20, 24, 32, 40, 48)     # 100% .. 300% DPI
$AppSizes = @(16, 20, 24, 32, 40, 48, 64, 256)   # app.ico: 256 is the only PNG frame
$IdBase  = 4000                          # resource ID range 4000-4099 (see toolbar_ids.h)

# name (file base) -> resource ID macro suffix, in ID order
$IconNames = @('open','refresh','close_doc','expand_all','collapse_all','find','full_paths','undecorate',
               'problems','copy_library','copy_deps','load_test','export','settings')

# ------------------------------------------------------------------ palette
$Pal = @{
    blue = '3589F0'; blueD = '17509E'; blueL = 'CFE5FB'
    yel  = 'FFD35E'; yelM = 'E8A91C'; yelD = '9A6B08'
    grn  = '2DB458'; grnD = '17702F'
    red  = 'E5483D'; redD = '9E2219'
    org  = 'FF8A1E'; orgD = 'A8520A'
    amb  = 'FFC20E'; ambD = '8A5A00'
    slate= '6A7C93'; slateD='39465A'; slateL='9AA8BA'
    page = 'FFFFFF'; pageE = '4C5A72'; pageF = 'D3DAE4'; pageG='EEF1F6'
}

# ------------------------------------------------------------------ drawing state / helpers
$script:G = $null; $script:K = 1.0; $script:S = 16; $script:Shadow = $false
$script:BrushCache = @{}

function Col([string]$hex, [int]$a = 255) {
    [System.Drawing.Color]::FromArgb($a, [Convert]::ToInt32($hex.Substring(0,2),16),
        [Convert]::ToInt32($hex.Substring(2,2),16), [Convert]::ToInt32($hex.Substring(4,2),16))
}
function Br([string]$hex, [int]$a = 255) {
    if ($script:Shadow) { $hex = '000000'; $a = 255 }
    $key = "$hex/$a"
    if (-not $script:BrushCache.ContainsKey($key)) { $script:BrushCache[$key] = New-Object System.Drawing.SolidBrush (Col $hex $a) }
    $script:BrushCache[$key]
}
function Px([double]$v) { [single][math]::Round($v * $script:K, [MidpointRounding]::AwayFromZero) }     # grid -> snapped pixel
function Wd([double]$u) { [single][math]::Max(1, [math]::Floor($u * $script:K + 0.25)) }                 # stroke width (px)
function Ed() { Wd 1 }                                                                                   # outline width (px)

function New-Poly($pts) {
    $n = [int]($pts.Count / 2)
    $arr = New-Object 'System.Drawing.PointF[]' $n
    for ($i = 0; $i -lt $n; $i++) { $arr[$i] = New-Object System.Drawing.PointF (Px $pts[2*$i]), (Px $pts[2*$i+1]) }
    $gp = New-Object System.Drawing.Drawing2D.GraphicsPath
    $gp.AddPolygon($arr)
    $gp
}
function New-Ellipse([double]$x, [double]$y, [double]$w, [double]$h) {
    $gp = New-Object System.Drawing.Drawing2D.GraphicsPath
    $gp.AddEllipse((Px $x), (Px $y), ((Px ($x + $w)) - (Px $x)), ((Px ($y + $h)) - (Px $y)))
    $gp
}
function New-RRect([double]$x, [double]$y, [double]$w, [double]$h, [double]$r) {
    $x0 = Px $x; $y0 = Px $y; $x1 = Px ($x + $w); $y1 = Px ($y + $h)
    $d = 2 * [math]::Max(0, [math]::Round($r * $script:K, [MidpointRounding]::AwayFromZero))
    $gp = New-Object System.Drawing.Drawing2D.GraphicsPath
    if ($d -le 0) { $gp.AddRectangle((New-Object System.Drawing.RectangleF $x0, $y0, ($x1-$x0), ($y1-$y0))); return $gp }
    $gp.AddArc($x0, $y0, $d, $d, 180, 90)
    $gp.AddArc($x1 - $d, $y0, $d, $d, 270, 90)
    $gp.AddArc($x1 - $d, $y1 - $d, $d, $d, 0, 90)
    $gp.AddArc($x0, $y1 - $d, $d, $d, 90, 90)
    $gp.CloseFigure()
    $gp
}
# fill a path, then an inward outline of 'edgeUnits' (0 = none)
function Shape($path, [string]$fill, [string]$edge = '', [double]$edgeUnits = 1, [int]$fillAlpha = 255) {
    $script:G.FillPath((Br $fill $fillAlpha), $path)
    if ($edge -ne '' -and -not $script:Shadow) {
        $w = [math]::Max(1, [math]::Floor($edgeUnits * $script:K + 0.25))
        $pen = New-Object System.Drawing.Pen (Col $edge), ([single]$w)
        $pen.Alignment = [System.Drawing.Drawing2D.PenAlignment]::Inset
        $pen.LineJoin = [System.Drawing.Drawing2D.LineJoin]::Round
        $script:G.DrawPath($pen, $path)
        $pen.Dispose()
    }
}
function Line([double]$x1, [double]$y1, [double]$x2, [double]$y2, [string]$hex, [double]$u = 2, [string]$cap = 'Flat') {
    $w = Wd $u
    $off = 0.0; if (([int]$w) % 2 -eq 1) { $off = 0.5 }
    if ($script:Shadow) { $hex = '000000' }
    $pen = New-Object System.Drawing.Pen (Col $hex), $w
    $pen.StartCap = [System.Drawing.Drawing2D.LineCap]::$cap
    $pen.EndCap   = [System.Drawing.Drawing2D.LineCap]::$cap
    $pen.LineJoin = [System.Drawing.Drawing2D.LineJoin]::Miter
    $script:G.DrawLine($pen, ((Px $x1) + $off), ((Px $y1) + $off), ((Px $x2) + $off), ((Px $y2) + $off))
    $pen.Dispose()
}
function Polyline($pts, [string]$hex, [double]$u = 2, [string]$join = 'Miter') {
    $w = Wd $u
    $off = 0.0; if (([int]$w) % 2 -eq 1) { $off = 0.5 }
    if ($script:Shadow) { $hex = '000000' }
    $n = [int]($pts.Count / 2)
    $arr = New-Object 'System.Drawing.PointF[]' $n
    for ($i = 0; $i -lt $n; $i++) { $arr[$i] = New-Object System.Drawing.PointF ((Px $pts[2*$i]) + $off), ((Px $pts[2*$i+1]) + $off) }
    $pen = New-Object System.Drawing.Pen (Col $hex), $w
    $pen.LineJoin = [System.Drawing.Drawing2D.LineJoin]::$join
    $pen.StartCap = [System.Drawing.Drawing2D.LineCap]::Flat
    $pen.EndCap = [System.Drawing.Drawing2D.LineCap]::Flat
    $script:G.DrawLines($pen, $arr)
    $pen.Dispose()
}
function Rect([double]$x, [double]$y, [double]$w, [double]$h, [string]$fill, [string]$edge = '', [int]$a = 255) {
    Shape (New-RRect $x $y $w $h 0) $fill $edge 1 $a
}

# document sheet with folded corner
function Page([double]$x, [double]$y, [double]$w, [double]$h, [double]$fold, [string]$fill = $Pal.page) {
    Shape (New-Poly ($x,$y, ($x+$w-$fold),$y, ($x+$w),($y+$fold), ($x+$w),($y+$h), $x,($y+$h))) $fill $Pal.pageE 1
    Shape (New-Poly (($x+$w-$fold),$y, ($x+$w-$fold),($y+$fold), ($x+$w),($y+$fold))) $Pal.pageF $Pal.pageE 1
}
function Badge([double]$x, [double]$y, [double]$d, [string]$fill, [string]$edge) {
    Shape (New-Ellipse $x $y $d $d) $fill $edge 1
}

# ------------------------------------------------------------------ the icons (16-unit design grid)
function Draw-open {
    # open folder: dark back with tab, light slanted front panel
    Shape (New-Poly (1,3, 6,3, 8,5, 13,5, 13,12, 1,12)) $Pal.yelM $Pal.yelD 1
    Rect 3 6 9 5 'FFFFFF' '' 200      # paper sticking out
    Shape (New-Poly (4,8, 15,8, 12,14, 1,14)) $Pal.yel $Pal.yelD 1
}
function Draw-refresh {
    $K = $script:K; $cx = 8 * $K; $cy = 8 * $K; $r = 5 * $K
    $w = Wd 2.2
    $col = $Pal.blue; if ($script:Shadow) { $col = '000000' }
    $pen = New-Object System.Drawing.Pen (Col $col), $w
    $script:G.DrawArc($pen, [single]($cx-$r), [single]($cy-$r), [single](2*$r), [single](2*$r), -50, 262)
    $pen.Dispose()
    $a = (212) * [math]::PI / 180
    $ex = $cx + $r * [math]::Cos($a); $ey = $cy + $r * [math]::Sin($a)
    $tx = -[math]::Sin($a); $ty = [math]::Cos($a); $nx = [math]::Cos($a); $ny = [math]::Sin($a)
    $hw = [math]::Max($w * 1.7, 3.2 * $K); $hl = [math]::Max($w * 2.0, 4.2 * $K)
    $bx = $ex - $tx * 0.3 * $K; $by = $ey - $ty * 0.3 * $K
    $pts = New-Object 'System.Drawing.PointF[]' 3
    $pts[0] = New-Object System.Drawing.PointF ([single]($bx + $nx*$hw)), ([single]($by + $ny*$hw))
    $pts[1] = New-Object System.Drawing.PointF ([single]($bx - $nx*$hw)), ([single]($by - $ny*$hw))
    $pts[2] = New-Object System.Drawing.PointF ([single]($bx + $tx*$hl)), ([single]($by + $ty*$hl))
    $script:G.FillPolygon((Br $Pal.blue), $pts)
}
function Draw-close_doc {
    Page 2 1 10 13 3
    Line 4 6 8 6 $Pal.slateL 1
    Line 4 8 6 8 $Pal.slateL 1
    Badge 5 5 10 $Pal.red $Pal.redD
    Line 8 8 12 12 'FFFFFF' 2
    Line 12 8 8 12 'FFFFFF' 2
}
function Draw-tree_rows {
    Rect 1 2 8 2 $Pal.slate
    Rect 4 6 8 2 $Pal.slate
    Rect 4 10 4 2 $Pal.slate
    Line 2.5 4 2.5 11 $Pal.slateL 1
    Line 2 7 4 7 $Pal.slateL 1
    Line 2 11 4 11 $Pal.slateL 1
}
function Draw-expand_all {
    Draw-tree_rows
    Badge 7 7 8 $Pal.grn $Pal.grnD
    Line 9 11 13 11 'FFFFFF' 2
    Line 11 9 11 13 'FFFFFF' 2
}
function Draw-collapse_all {
    Draw-tree_rows
    Badge 7 7 8 $Pal.org $Pal.orgD
    Line 9 11 13 11 'FFFFFF' 2
}
function Draw-find {
    Shape (New-Ellipse 1 1 10 10) $Pal.blueL $Pal.blue 2
    Line 10 10 14 14 $Pal.slateD 3 'Round'
}
function Draw-full_paths {
    Shape (New-RRect 1 4 14 9 1) $Pal.page $Pal.blue 1
    Rect 3 6 4 5 $Pal.yel $Pal.yelD
    Line 8 6 10 11 $Pal.blue 1.2
    Rect 11 7 2 2 $Pal.blue
    Rect 11 10 2 1 $Pal.slateL
}
function Draw-undecorate {
    Shape (New-RRect 1 3 12 12 3) $Pal.grn $Pal.grnD 1
    Polyline (4,12, 7,4, 10,12) 'FFFFFF' 2
    Line 5 9.5 9 9.5 'FFFFFF' 1.5
    Shape (New-Poly (12,0, 13,3, 16,4, 13,5, 12,8, 11,5, 8,4, 11,3)) $Pal.amb $Pal.orgD 1
}
function Draw-problems {
    Shape (New-Poly (8,1, 15,14, 1,14)) $Pal.amb $Pal.ambD 1
    Rect 7 5 2 5 '3A2A00'
    Rect 7 11 2 2 '3A2A00'
}
function Draw-copy_library {
    Page 1 1 9 11 3 $Pal.pageG
    Page 5 4 10 11 3
    Rect 7 8 6 3 $Pal.blue
    Line 7 13 12 13 $Pal.slateL 1
}
function Draw-copy_deps {
    Shape (New-Poly (1,4, 6,4, 8,6, 15,6, 15,14, 1,14)) $Pal.yelM $Pal.yelD 1
    Page 4 1 8 8 2
    Rect 5 4 6 2 $Pal.blue
    Shape (New-RRect 1 8 14 7 1) $Pal.yel $Pal.yelD 1
    Shape (New-Poly (7,9, 9,9, 9,11, 12,11, 8,14, 4,11, 7,11)) $Pal.grn $Pal.grnD 1
}
function Draw-load_test {
    $flask = New-Poly (6,1, 10,1, 10,6, 15,14, 1,14, 6,6)
    Shape $flask 'E6F1FC'
    $script:G.SetClip($flask)
    $script:G.FillRectangle((Br $Pal.grn), (Px 0), (Px 9), (Px 16), (Px 6))
    $script:G.ResetClip()
    if (-not $script:Shadow) {
        $pen = New-Object System.Drawing.Pen (Col $Pal.slateD), ([single](Ed))
        $pen.Alignment = [System.Drawing.Drawing2D.PenAlignment]::Inset
        $pen.LineJoin = [System.Drawing.Drawing2D.LineJoin]::Round
        $script:G.DrawPath($pen, $flask); $pen.Dispose()
    }
    Rect 5 1 6 1 $Pal.slateD
    Rect 5 11 2 2 'FFFFFF' '' 220
    Rect 9 10 2 2 'FFFFFF' '' 220
}
function Draw-export {
    Page 1 1 10 13 3
    Line 3 6 8 6 $Pal.slateL 1
    Line 3 8 6 8 $Pal.slateL 1
    Shape (New-Poly (5,9, 10,9, 10,6, 15,11, 10,16, 10,13, 5,13)) $Pal.org $Pal.orgD 1
}
function Draw-settings {
    $K = $script:K; $cx = 8 * $K; $cy = 8 * $K
    $ro = 7.2 * $K; $rr = 5.2 * $K
    $pts = New-Object System.Collections.Generic.List[System.Drawing.PointF]
    for ($i = 0; $i -lt 8; $i++) {
        $c = $i * 45.0
        foreach ($pr in @(@($rr, -19), @($ro, -11), @($ro, 11), @($rr, 19))) {
            $a = ($c + $pr[1]) * [math]::PI / 180
            $pts.Add((New-Object System.Drawing.PointF ([single]($cx + $pr[0]*[math]::Cos($a))), ([single]($cy + $pr[0]*[math]::Sin($a)))))
        }
    }
    $gp = New-Object System.Drawing.Drawing2D.GraphicsPath
    $gp.FillMode = [System.Drawing.Drawing2D.FillMode]::Alternate
    $gp.AddPolygon($pts.ToArray())
    $hr = 2.6 * $K
    $gp.AddEllipse([single]($cx-$hr), [single]($cy-$hr), [single](2*$hr), [single](2*$hr))
    Shape $gp $Pal.blue $Pal.blueD 1
}
function Draw-app {
    # application icon: blue tile, an executable (window) at the top and its dependency tree below it.
    # Integer grid coordinates only: the 1-unit connectors are pixel-aligned fills (crisp at every size).
    Shape (New-RRect 0 0 16 16 3.5) $Pal.blue $Pal.blueD 1
    Rect 4 6 1 7 'FFFFFF'          # trunk
    Rect 4 8 4 1 'FFFFFF'          # branch -> child 1
    Rect 4 12 4 1 'FFFFFF'         # branch -> child 2
    Rect 2 2 8 4 'FFFFFF'          # the executable: a window ...
    Rect 2 2 8 1.5 $Pal.slateD     # ... with a title bar
    Rect 8 7 6 3 $Pal.yel          # dependency 1
    Rect 8 11 6 3 $Pal.grn         # dependency 2
}

# ------------------------------------------------------------------ rendering
function Render-Icon([string]$name, [int]$size) {
    $script:S = $size; $script:K = $size / 16.0
    $bmp = New-Object System.Drawing.Bitmap $size, $size, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $fn = "Draw-$name"
    function Setup($b) {
        $g = [System.Drawing.Graphics]::FromImage($b)
        $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
        $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::Half
        $g.CompositingQuality = [System.Drawing.Drawing2D.CompositingQuality]::HighQuality
        $g.Clear([System.Drawing.Color]::Transparent)
        $g
    }
    $g = Setup $bmp
    if ($size -ge 24) {
        # soft 1px-ish drop shadow: render silhouette opaque black, blit with alpha 0.30 offset downwards
        $sh = New-Object System.Drawing.Bitmap $size, $size, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
        $script:G = Setup $sh; $script:G.TranslateTransform(0.5, 0.5); $script:Shadow = $true
        & $fn
        $script:G.Dispose(); $script:Shadow = $false
        $cm = New-Object System.Drawing.Imaging.ColorMatrix
        $cm.Matrix33 = 0.30
        $ia = New-Object System.Drawing.Imaging.ImageAttributes
        $ia.SetColorMatrix($cm)
        $off = [int][math]::Max(1, [math]::Round($script:K * 0.5, [MidpointRounding]::AwayFromZero))
        $g.DrawImage($sh, (New-Object System.Drawing.Rectangle 0, $off, $size, $size), 0, 0, $size, $size,
            [System.Drawing.GraphicsUnit]::Pixel, $ia)
        $sh.Dispose(); $ia.Dispose()
    }
    $g.TranslateTransform(0.5, 0.5)   # compensate GDI+ AA half-pixel shift so integer grid coordinates land on pixel edges
    $script:G = $g
    & $fn
    $g.Dispose(); $script:G = $null
    $bmp
}

# ------------------------------------------------------------------ ICO writer / reader
function Get-DibFrame([System.Drawing.Bitmap]$bmp) {
    $w = $bmp.Width; $h = $bmp.Height
    $rect = New-Object System.Drawing.Rectangle 0, 0, $w, $h
    $bd = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $raw = New-Object byte[] ($w * $h * 4)
    [System.Runtime.InteropServices.Marshal]::Copy($bd.Scan0, $raw, 0, $raw.Length)
    $bmp.UnlockBits($bd)
    $stride = $w * 4
    $maskStride = [int]([math]::Ceiling($w / 32.0) * 4)
    $ms = New-Object System.IO.MemoryStream
    $bw = New-Object System.IO.BinaryWriter $ms
    $bw.Write([int]40); $bw.Write([int]$w); $bw.Write([int]($h * 2)); $bw.Write([int16]1); $bw.Write([int16]32)
    $bw.Write([int]0); $bw.Write([int]($stride * $h + $maskStride * $h)); $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0)
    $row = New-Object byte[] $stride
    for ($y = $h - 1; $y -ge 0; $y--) {                     # bottom-up
        [Array]::Copy($raw, $y * $stride, $row, 0, $stride)
        for ($x = 0; $x -lt $w; $x++) {                      # fully transparent -> zero colour (determinism)
            if ($row[$x*4+3] -eq 0) { $row[$x*4] = 0; $row[$x*4+1] = 0; $row[$x*4+2] = 0 }
        }
        $bw.Write($row)
    }
    $bw.Write((New-Object byte[] ($maskStride * $h)))        # AND mask: all 0 (alpha channel rules)
    $bw.Flush()
    ,($ms.ToArray())
}
function Get-PngFrame([System.Drawing.Bitmap]$bmp) {
    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    ,($ms.ToArray())
}
function Write-Ico([string]$path, $frames) {   # $frames: array of @{Size=..; Data=byte[]}
    $ms = New-Object System.IO.MemoryStream
    $bw = New-Object System.IO.BinaryWriter $ms
    $bw.Write([int16]0); $bw.Write([int16]1); $bw.Write([int16]$frames.Count)
    $offset = 6 + 16 * $frames.Count
    foreach ($f in $frames) {
        $bw.Write([byte]($f.Size -band 255)); $bw.Write([byte]($f.Size -band 255)); $bw.Write([byte]0); $bw.Write([byte]0)   # 256 -> 0
        $bw.Write([int16]1); $bw.Write([int16]32); $bw.Write([int]$f.Data.Length); $bw.Write([int]$offset)
        $offset += $f.Data.Length
    }
    foreach ($f in $frames) { $bw.Write([byte[]]$f.Data) }
    $bw.Flush()
    [System.IO.File]::WriteAllBytes($path, $ms.ToArray())
}
function Read-Ico([string]$path) {
    $b = [System.IO.File]::ReadAllBytes($path)
    if ([BitConverter]::ToInt16($b, 0) -ne 0 -or [BitConverter]::ToInt16($b, 2) -ne 1) { throw "$path : bad ICONDIR" }
    $n = [BitConverter]::ToInt16($b, 4)
    $res = @()
    for ($i = 0; $i -lt $n; $i++) {
        $e = 6 + 16 * $i
        $ew = [int]$b[$e]; $eh = [int]$b[$e+1]; if ($ew -eq 0) { $ew = 256 }; if ($eh -eq 0) { $eh = 256 }
        $planes = [BitConverter]::ToInt16($b, $e+4); $ebpp = [BitConverter]::ToInt16($b, $e+6)
        $len = [BitConverter]::ToInt32($b, $e+8); $off = [BitConverter]::ToInt32($b, $e+12)
        if ($off + $len -gt $b.Length) { throw "$path : frame $i exceeds file" }
        if ($b[$off] -eq 0x89 -and $b[$off+1] -eq 0x50 -and $b[$off+2] -eq 0x4E -and $b[$off+3] -eq 0x47) {   # PNG frame (only the 256 px one)
            $pw = ([int]$b[$off+16] -shl 24) -bor ([int]$b[$off+17] -shl 16) -bor ([int]$b[$off+18] -shl 8) -bor [int]$b[$off+19]
            $ph = ([int]$b[$off+20] -shl 24) -bor ([int]$b[$off+21] -shl 16) -bor ([int]$b[$off+22] -shl 8) -bor [int]$b[$off+23]
            if ($pw -ne $ew -or $ph -ne $eh -or $b[$off+24] -ne 8 -or $b[$off+25] -ne 6 -or $ebpp -ne 32 -or $planes -ne 1) { throw "$path : PNG frame $i header mismatch (${pw}x$ph depth=$($b[$off+24]) type=$($b[$off+25]))" }
            if ($ew -ne 256) { throw "$path : PNG frame $i is only allowed at 256 px" }
            $pms = New-Object System.IO.MemoryStream (,([byte[]]$b[$off..($off+$len-1)]))
            $pbmp = New-Object System.Drawing.Bitmap $pms
            $po = 0; $pc = 0; $pp = 0
            for ($y = 0; $y -lt $ph; $y++) { for ($x = 0; $x -lt $pw; $x++) { $a = $pbmp.GetPixel($x, $y).A; if ($a -eq 255) { $po++ } elseif ($a -eq 0) { $pc++ } else { $pp++ } } }
            $res += @{ Size = $pw; Bpp = 32; Bitmap = $pbmp; Opaque = $po; Clear = $pc; Partial = $pp; Png = $true }
            continue
        }
        $hs = [BitConverter]::ToInt32($b, $off); $w = [BitConverter]::ToInt32($b, $off+4); $h2 = [BitConverter]::ToInt32($b, $off+8)
        $bpp = [BitConverter]::ToInt16($b, $off+14); $comp = [BitConverter]::ToInt32($b, $off+16)
        if ($hs -ne 40 -or $w -ne $ew -or $h2 -ne 2 * $eh -or $bpp -ne 32 -or $ebpp -ne 32 -or $comp -ne 0 -or $planes -ne 1) {
            throw "$path : frame $i header mismatch (hs=$hs w=$w h=$h2 bpp=$bpp comp=$comp)"
        }
        $bmp = New-Object System.Drawing.Bitmap $w, $eh, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
        $p = $off + 40; $opaque = 0; $clear = 0; $part = 0
        for ($y = $eh - 1; $y -ge 0; $y--) {
            for ($x = 0; $x -lt $w; $x++) {
                $a = $b[$p+3]
                $bmp.SetPixel($x, $y, [System.Drawing.Color]::FromArgb($a, $b[$p+2], $b[$p+1], $b[$p]))
                if ($a -eq 255) { $opaque++ } elseif ($a -eq 0) { $clear++ } else { $part++ }
                $p += 4
            }
        }
        $res += @{ Size = $w; Bpp = $bpp; Bitmap = $bmp; Opaque = $opaque; Clear = $clear; Partial = $part }
    }
    ,$res
}

# ------------------------------------------------------------------ generate
$idLines = New-Object System.Collections.Generic.List[string]
$rcLines = New-Object System.Collections.Generic.List[string]
$idLines.Add('// toolbar_ids.h - toolbar icon resource IDs. GENERATED by tools\gen_icons.ps1 (do not edit by hand).')
$idLines.Add('// Reserved ID range: 4000-4099 (ICON resources only). Other ranges: see resource.h header comment.')
$idLines.Add('#pragma once')
$idLines.Add('')
$rcLines.Add('// toolbar_icons.rc2 - toolbar icon resources, to be #included by app.rc. GENERATED by tools\gen_icons.ps1.')
$rcLines.Add('// Each .ico holds 16/20/24/32/40/48 px 32bpp (BMP/DIB) frames. Paths are relative to res\ (the app.rc folder).')
$rcLines.Add('// NOTE: the exe icon is the ICON resource with the lowest ID: IDI_APP (103, app.rc -> res\app.ico) stays below 4000.')
$rcLines.Add('#include "toolbar\toolbar_ids.h"')
$rcLines.Add('')

$i = 0
foreach ($name in $IconNames) {
    $frames = @()
    foreach ($s in $Sizes) {
        $bmp = Render-Icon $name $s
        $frames += @{ Size = $s; Data = (Get-DibFrame $bmp) }
        $bmp.Dispose()
    }
    Write-Ico (Join-Path $OutDir "$name.ico") $frames
    $macro = 'IDI_TB_' + $name.ToUpperInvariant()
    $idLines.Add(('#define {0,-26} {1}' -f $macro, ($IdBase + $i)))
    $rcLines.Add(('{0,-26} ICON "toolbar\\{1}.ico"' -f $macro, $name))
    $i++
}
$idLines.Add('')
$idLines.Add('#define IDI_TB_FIRST               4000')
$idLines.Add(('#define IDI_TB_LAST                {0}' -f ($IdBase + $IconNames.Count - 1)))
$enc = New-Object System.Text.ASCIIEncoding
[System.IO.File]::WriteAllText((Join-Path $OutDir 'toolbar_ids.h'), (($idLines -join "`r`n") + "`r`n"), $enc)
[System.IO.File]::WriteAllText((Join-Path $OutDir 'toolbar_icons.rc2'), (($rcLines -join "`r`n") + "`r`n"), $enc)
Write-Host ("Generated {0} icons x {1} sizes into {2}" -f $IconNames.Count, $Sizes.Count, $OutDir)

# application icon (IDI_APP): 16..64 DIB frames, 256 PNG frame
$appFrames = @()
foreach ($s in $AppSizes) {
    $bmp = Render-Icon 'app' $s
    if ($s -ge 256) { $appFrames += @{ Size = $s; Data = (Get-PngFrame $bmp) } } else { $appFrames += @{ Size = $s; Data = (Get-DibFrame $bmp) } }
    $bmp.Dispose()
}
Write-Ico (Join-Path $AppDir 'app.ico') $appFrames
Write-Host ("Generated app.ico ({0} frames: {1}) into {2}" -f $AppSizes.Count, ($AppSizes -join '/'), $AppDir)

# ------------------------------------------------------------------ verify
$allFrames = @{}
if ($Verify -or $PreviewPath -ne '') {
    $fail = 0
    foreach ($name in $IconNames) {
        $path = Join-Path $OutDir "$name.ico"
        try {
            $fr = Read-Ico $path
            $allFrames[$name] = $fr
            $got = ($fr | ForEach-Object { $_.Size }) -join ','
            if ($got -ne ($Sizes -join ',')) { throw "frame sizes $got" }
            foreach ($f in $fr) {
                if (($f.Opaque + $f.Partial) -lt ($f.Size * 2) -or $f.Clear -lt ($f.Size)) { throw "frame $($f.Size): suspicious alpha (opaque=$($f.Opaque) clear=$($f.Clear))" }
                $ic = New-Object System.Drawing.Icon $path, $f.Size, $f.Size
                if ($ic.Width -ne $f.Size) { throw "System.Drawing.Icon picked $($ic.Width) for $($f.Size)" }
                $ic.Dispose()
            }
        } catch { Write-Host "FAIL $name : $_"; $fail++ }
    }
    # app.ico: sizes, DIB frames up to 64 px, a PNG frame at 256 px only, 32bpp, alpha
    try {
        $path = Join-Path $AppDir 'app.ico'
        $fr = Read-Ico $path
        $allFrames['app'] = $fr
        $got = ($fr | ForEach-Object { $_.Size }) -join ','
        if ($got -ne ($AppSizes -join ',')) { throw "frame sizes $got" }
        foreach ($f in $fr) {
            if (($f.Opaque + $f.Partial) -lt ($f.Size * 2) -or ($f.Clear + $f.Partial) -lt 4) { throw "frame $($f.Size): suspicious alpha (opaque=$($f.Opaque) clear=$($f.Clear))" }
            if ($f.Size -eq 256 -and -not ($f.ContainsKey('Png') -and $f.Png)) { throw '256 px frame is not PNG' }
            if ($f.Size -lt 256 -and $f.ContainsKey('Png')) { throw "frame $($f.Size) must be a DIB" }
            if ($f.Size -lt 256) {   # System.Drawing.Icon (GDI+/ComCtl) cannot select the PNG frame; the 256 px one is checked by the PNG parser in Read-Ico
                $ic = New-Object System.Drawing.Icon $path, $f.Size, $f.Size
                if ($ic.Width -ne $f.Size) { throw "System.Drawing.Icon picked $($ic.Width) for $($f.Size)" }
                $ic.Dispose()
            }
        }
    } catch { Write-Host "FAIL app.ico : $_"; $fail++ }
    if ($fail -gt 0) { Write-Host "$fail icon(s) failed verification"; exit 1 }
    Write-Host "Verify OK: $($IconNames.Count) icons, sizes $($Sizes -join '/'), 32bpp BGRA DIB frames; app.ico sizes $($AppSizes -join '/') (256 = PNG)"
}

# ------------------------------------------------------------------ preview sheet
if ($PreviewPath -ne '') {
    $cell = 56; $labelW = 118; $pad = 10; $rowH = 60; $headH = 26
    $zoomW = 72; $pressW = 56
    $blockW = $labelW + $Sizes.Count * $cell + $zoomW + $pressW
    $W = $pad * 3 + $blockW * 2
    $PreviewNames = @($IconNames) + @('app')
    $H = $headH + $PreviewNames.Count * $rowH + $pad
    $sheet = New-Object System.Drawing.Bitmap $W, $H, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($sheet)
    $g.Clear([System.Drawing.Color]::FromArgb(255, 128, 128, 128))
    $font = New-Object System.Drawing.Font 'Segoe UI', 9
    $themes = @(@{ Name='light  (toolbar #F0F0F0)'; Bg=(Col 'F0F0F0'); Fg=(Col '202020'); Press=(Col 'C9DEF5') },
                @{ Name='dark   (#2B2B2B)';         Bg=(Col '2B2B2B'); Fg=(Col 'E8E8E8'); Press=(Col '4A5D78') })
    $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::NearestNeighbor
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::Half
    for ($t = 0; $t -lt 2; $t++) {
        $th = $themes[$t]; $bx = $pad + $t * ($blockW + $pad)
        $bgB = New-Object System.Drawing.SolidBrush $th.Bg
        $fgB = New-Object System.Drawing.SolidBrush $th.Fg
        $g.FillRectangle($bgB, $bx, 0, $blockW, $H)
        $g.DrawString(($th.Name + '     sizes ' + ($Sizes -join ' / ') + '  |  16px x3  |  pressed'), $font, $fgB, ($bx + 4), 4)
        for ($r = 0; $r -lt $PreviewNames.Count; $r++) {
            $name = $PreviewNames[$r]; $y0 = $headH + $r * $rowH
            $g.DrawString($name, $font, $fgB, ($bx + 4), ($y0 + 18))
            $x = $bx + $labelW
            foreach ($f in @($allFrames[$name] | Where-Object { $Sizes -contains $_.Size })) {
                $g.DrawImage($f.Bitmap, $x + [int](($cell - $f.Size) / 2), $y0 + [int](($rowH - $f.Size) / 2), $f.Size, $f.Size)
                $x += $cell
            }
            $f16 = $allFrames[$name][0]
            $g.DrawImage($f16.Bitmap, $x + 10, $y0 + 6, 48, 48)
            $x += $zoomW
            $f32 = $allFrames[$name][3]
            $pb = New-Object System.Drawing.SolidBrush $th.Press
            $g.FillRectangle($pb, $x + 6, $y0 + 6, 44, 44)
            $pp = New-Object System.Drawing.Pen (Col '3C7FB1')
            $g.DrawRectangle($pp, $x + 6, $y0 + 6, 43, 43)
            $g.DrawImage($f32.Bitmap, $x + 12, $y0 + 12, 32, 32)
            $pb.Dispose(); $pp.Dispose()
        }
        $bgB.Dispose(); $fgB.Dispose()
    }
    $g.Dispose()
    $out = $sheet
    if ($PreviewZoom -gt 1) {
        $out = New-Object System.Drawing.Bitmap ($W * $PreviewZoom), ($H * $PreviewZoom), ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
        $g2 = [System.Drawing.Graphics]::FromImage($out)
        $g2.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::NearestNeighbor
        $g2.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::Half
        $g2.DrawImage($sheet, 0, 0, $W * $PreviewZoom, $H * $PreviewZoom)
        $g2.Dispose()
    }
    $dir = Split-Path -Parent $PreviewPath
    if ($dir -and -not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Path $dir | Out-Null }
    $out.Save($PreviewPath, [System.Drawing.Imaging.ImageFormat]::Png)
    Write-Host "Preview written: $PreviewPath"
}
