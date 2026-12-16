# build-assets.ps1 -- Generate all WiX MSI & Burn DarkTheme assets for ahk-mcp
# from resources/src/{icon-master.png, panel-master.png}.
#
# Usage:
#   powershell.exe -NoProfile -ExecutionPolicy Bypass -File packaging\build-assets.ps1

[cmdletbinding()]
param()

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

$here = $PSScriptRoot
$root = (Resolve-Path (Join-Path $here '..')).Path
$resDir = Join-Path $root 'resources'
$srcDir = Join-Path $resDir 'src'
$setupAssets = Join-Path $here 'setup\assets'
$packIco = Join-Path $here 'pack_ico.py'

New-Item -ItemType Directory -Force -Path $resDir, $setupAssets | Out-Null

$iconMasterPath = Join-Path $srcDir 'icon-master.png'
$panelMasterPath = Join-Path $srcDir 'panel-master.png'
if (-not (Test-Path -LiteralPath $iconMasterPath -PathType Leaf)) {
    throw "Missing icon master artwork: $iconMasterPath"
}
if (-not (Test-Path -LiteralPath $panelMasterPath -PathType Leaf)) {
    throw "Missing panel master artwork: $panelMasterPath"
}

$tmpDir = Join-Path $env:TEMP ("ahk-mcp-art-" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force -Path $tmpDir | Out-Null

function New-RoundedRectPath {
    param(
        [float]$X, [float]$Y, [float]$W, [float]$H, [float]$R
    )
    $path = [System.Drawing.Drawing2D.GraphicsPath]::new()
    if ($R -le 0) {
        $path.AddRectangle([System.Drawing.RectangleF]::new($X, $Y, $W, $H))
        return $path
    }
    $d = [Math]::Min($R * 2.0, [Math]::Min($W, $H))
    $path.AddArc($X, $Y, $d, $d, 180, 90)
    $path.AddArc($X + $W - $d, $Y, $d, $d, 270, 90)
    $path.AddArc($X + $W - $d, $Y + $H - $d, $d, $d, 0, 90)
    $path.AddArc($X, $Y + $H - $d, $d, $d, 90, 90)
    $path.CloseFigure()
    return $path
}

function Save-SquircleIconFrame {
    param(
        [System.Drawing.Image]$Master,
        [int]$Size,
        [string]$OutPath
    )
    $bmp = [System.Drawing.Bitmap]::new($Size, $Size, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.Clear([System.Drawing.Color]::Transparent)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
    $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality

    # Crop tightly around the metallic obsidian squircle in icon-master.png
    $pad = if ($Size -le 24) { 0.5 } else { [Math]::Max(1.0, $Size * 0.03) }
    $inner = $Size - 2.0 * $pad
    $radius = $inner * 0.215
    $clip = New-RoundedRectPath -X $pad -Y $pad -W $inner -H $inner -R $radius
    $g.SetClip($clip)

    $srcRect = [System.Drawing.RectangleF]::new(131.0, 131.0, 762.0, 768.0)
    $dstRect = [System.Drawing.RectangleF]::new($pad, $pad, $inner, $inner)
    $g.DrawImage($Master, $dstRect, $srcRect, [System.Drawing.GraphicsUnit]::Pixel)
    $g.ResetClip()

    # Subtle outer 1px rim definition so light & dark Windows backgrounds frame cleanly
    $rimPen = [System.Drawing.Pen]::new([System.Drawing.Color]::FromArgb(140, 54, 66, 76), [Math]::Max(1.0, $Size / 64.0))
    $g.DrawPath($rimPen, $clip)
    $rimPen.Dispose()
    $clip.Dispose()
    $g.Dispose()

    $bmp.Save($OutPath, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
}

function Save-UiButtonSprite {
    param(
        [int]$Width, [int]$Height, [float]$Radius,
        [System.Drawing.Color]$TopColor,
        [System.Drawing.Color]$BottomColor,
        [System.Drawing.Color]$BorderColor,
        [string]$OutPath
    )
    $bmp = [System.Drawing.Bitmap]::new($Width, $Height, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.Clear([System.Drawing.Color]::Transparent)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality

    $rect = [System.Drawing.RectangleF]::new(0.5, 0.5, $Width - 1.0, $Height - 1.0)
    $path = New-RoundedRectPath -X $rect.X -Y $rect.Y -W $rect.Width -H $rect.Height -R $Radius
    $brush = [System.Drawing.Drawing2D.LinearGradientBrush]::new(
        [System.Drawing.PointF]::new(0, 0),
        [System.Drawing.PointF]::new(0, $Height),
        $TopColor,
        $BottomColor
    )
    $g.FillPath($brush, $path)
    $pen = [System.Drawing.Pen]::new($BorderColor, 1.0)
    $g.DrawPath($pen, $path)
    $pen.Dispose()
    $brush.Dispose()
    $path.Dispose()
    $g.Dispose()

    $bmp.Save($OutPath, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
}

function Save-SmallBadgeIcon {
    param(
        [string]$Kind,
        [string]$OutIco
    )
    $frames = @()
    foreach ($sz in @(16, 32)) {
        $bmp = [System.Drawing.Bitmap]::new($sz, $sz, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.Clear([System.Drawing.Color]::Transparent)
        $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
        $g.TextRenderingHint = [System.Drawing.Text.TextRenderingHint]::AntiAliasGridFit

        $m = [Math]::Max(1.0, $sz / 16.0)
        if ($Kind -eq 'exclam' -or $Kind -eq 'info') {
            $bg = if ($Kind -eq 'exclam') { [System.Drawing.Color]::FromArgb(255, 245, 158, 11) } else { [System.Drawing.Color]::FromArgb(255, 34, 197, 94) }
            $bd = if ($Kind -eq 'exclam') { [System.Drawing.Color]::FromArgb(255, 180, 83, 9) } else { [System.Drawing.Color]::FromArgb(255, 21, 128, 61) }
            $fg = if ($Kind -eq 'exclam') { [System.Drawing.Color]::FromArgb(255, 19, 22, 27) } else { [System.Drawing.Color]::White }
            $b = [System.Drawing.SolidBrush]::new($bg)
            $p = [System.Drawing.Pen]::new($bd, $m)
            $g.FillEllipse($b, $m, $m, $sz - 2 * $m, $sz - 2 * $m)
            $g.DrawEllipse($p, $m, $m, $sz - 2 * $m, $sz - 2 * $m)
            $font = [System.Drawing.Font]::new('Segoe UI', $sz * 0.56, [System.Drawing.FontStyle]::Bold, [System.Drawing.GraphicsUnit]::Pixel)
            $sf = [System.Drawing.StringFormat]::new()
            $sf.Alignment = [System.Drawing.StringAlignment]::Center
            $sf.LineAlignment = [System.Drawing.StringAlignment]::Center
            $tb = [System.Drawing.SolidBrush]::new($fg)
            $glyph = if ($Kind -eq 'exclam') { '!' } else { 'i' }
            $g.DrawString($glyph, $font, $tb, [System.Drawing.RectangleF]::new(0, 0, $sz, $sz), $sf)
            $tb.Dispose(); $sf.Dispose(); $font.Dispose(); $p.Dispose(); $b.Dispose()
        } else {
            # Clean folder glyph with emerald '+' (new) or emerald up-arrow (up)
            $scale = $sz / 32.0
            $tab = New-RoundedRectPath -X (3 * $scale) -Y (5 * $scale) -W (11 * $scale) -H (6 * $scale) -R (2 * $scale)
            $body = New-RoundedRectPath -X (3 * $scale) -Y (8.5 * $scale) -W (26 * $scale) -H (18.5 * $scale) -R (2.5 * $scale)
            $fBrush = [System.Drawing.SolidBrush]::new([System.Drawing.Color]::FromArgb(255, 43, 52, 64))
            $fPen = [System.Drawing.Pen]::new([System.Drawing.Color]::FromArgb(255, 139, 148, 158), [Math]::Max(1.0, 1.3 * $scale))
            $g.FillPath($fBrush, $tab)
            $g.FillPath($fBrush, $body)
            $g.DrawPath($fPen, $body)

            $accPen = [System.Drawing.Pen]::new([System.Drawing.Color]::FromArgb(255, 74, 222, 128), [Math]::Max(1.8, 2.5 * $scale))
            $accPen.StartCap = [System.Drawing.Drawing2D.LineCap]::Round
            $accPen.EndCap = [System.Drawing.Drawing2D.LineCap]::Round
            if ($Kind -eq 'new') {
                $g.DrawLine($accPen, 16 * $scale, 13.5 * $scale, 16 * $scale, 22.5 * $scale)
                $g.DrawLine($accPen, 11.5 * $scale, 18 * $scale, 20.5 * $scale, 18 * $scale)
            } else {
                $g.DrawLine($accPen, 16 * $scale, 22.5 * $scale, 16 * $scale, 13.5 * $scale)
                $g.DrawLine($accPen, 12 * $scale, 17.5 * $scale, 16 * $scale, 13.2 * $scale)
                $g.DrawLine($accPen, 20 * $scale, 17.5 * $scale, 16 * $scale, 13.2 * $scale)
            }
            $accPen.Dispose(); $fPen.Dispose(); $fBrush.Dispose(); $body.Dispose(); $tab.Dispose()
        }

        $g.Dispose()
        $fPath = Join-Path $tmpDir "$Kind-$sz.png"
        $bmp.Save($fPath, [System.Drawing.Imaging.ImageFormat]::Png)
        $bmp.Dispose()
        $frames += $fPath
    }
    python3 $packIco --out $OutIco @frames
    if ($LASTEXITCODE -ne 0) { throw "pack_ico failed for $OutIco" }
}

try {
    $iconMaster = [System.Drawing.Image]::FromFile($iconMasterPath)
    $panelMaster = [System.Drawing.Image]::FromFile($panelMasterPath)

    # 1. logo.png (64x64 RGBA squircle)
    $logoPng = Join-Path $resDir 'logo.png'
    Save-SquircleIconFrame -Master $iconMaster -Size 64 -OutPath $logoPng

    # 2. ahk-mcp.ico (16, 24, 32, 48, 64, 128, 256)
    $icoFrames = @()
    foreach ($sz in @(16, 24, 32, 48, 64, 128, 256)) {
        $f = Join-Path $tmpDir "app-$sz.png"
        Save-SquircleIconFrame -Master $iconMaster -Size $sz -OutPath $f
        $icoFrames += $f
    }
    $appIco = Join-Path $resDir 'ahk-mcp.ico'
    python3 $packIco --out $appIco @icoFrames
    if ($LASTEXITCODE -ne 0) { throw 'pack_ico failed for ahk-mcp.ico' }

    # 3. MSI UI small icons
    Save-SmallBadgeIcon -Kind 'exclam' -OutIco (Join-Path $resDir 'exclam.ico')
    Save-SmallBadgeIcon -Kind 'info'   -OutIco (Join-Path $resDir 'info.ico')
    Save-SmallBadgeIcon -Kind 'new'    -OutIco (Join-Path $resDir 'new.ico')
    Save-SmallBadgeIcon -Kind 'up'     -OutIco (Join-Path $resDir 'up.ico')

    # 4. resources/dialog.bmp (493x312, 24bpp): left 154px dark panel, right 339px white
    $dialogBmp = [System.Drawing.Bitmap]::new(493, 312, [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
    $g = [System.Drawing.Graphics]::FromImage($dialogBmp)
    $g.Clear([System.Drawing.Color]::White)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
    $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g.TextRenderingHint = [System.Drawing.Text.TextRenderingHint]::AntiAliasGridFit

    # Crop vertical obsidian band (ratio 154:312 ~= 0.4936 -> 505x1024 centered)
    $srcDialog = [System.Drawing.RectangleF]::new(259.5, 0.0, 505.0, 1024.0)
    $dstDialog = [System.Drawing.RectangleF]::new(0.0, 0.0, 154.0, 312.0)
    $g.DrawImage($panelMaster, $dstDialog, $srcDialog, [System.Drawing.GraphicsUnit]::Pixel)

    # Smooth vertical-feathered dark scrim so typography stays crisp without box seams
    $scrimRect = [System.Drawing.Rectangle]::new(0, 92, 154, 128)
    $scrim = [System.Drawing.Drawing2D.LinearGradientBrush]::new(
        $scrimRect,
        [System.Drawing.Color]::Transparent,
        [System.Drawing.Color]::Transparent,
        [System.Drawing.Drawing2D.LinearGradientMode]::Vertical
    )
    $cb = [System.Drawing.Drawing2D.ColorBlend]::new()
    $cb.Colors = @(
        [System.Drawing.Color]::FromArgb(0, 10, 14, 18),
        [System.Drawing.Color]::FromArgb(145, 10, 14, 18),
        [System.Drawing.Color]::FromArgb(145, 10, 14, 18),
        [System.Drawing.Color]::FromArgb(0, 10, 14, 18)
    )
    $cb.Positions = @(0.0, 0.25, 0.75, 1.0)
    $scrim.InterpolationColors = $cb
    $g.FillRectangle($scrim, $scrimRect)
    $scrim.Dispose()

    $sepPen = [System.Drawing.Pen]::new([System.Drawing.Color]::FromArgb(255, 28, 72, 48), 1.0)
    $g.DrawLine($sepPen, 153, 0, 153, 312)
    $sepPen.Dispose()

    # Crisp centered brand lockup ("AHK" white + "MCP" emerald)
    $sfCenter = [System.Drawing.StringFormat]::new()
    $sfCenter.Alignment = [System.Drawing.StringAlignment]::Center
    $sfCenter.LineAlignment = [System.Drawing.StringAlignment]::Center

    $fontBig = [System.Drawing.Font]::new('Segoe UI', 27.0, [System.Drawing.FontStyle]::Bold, [System.Drawing.GraphicsUnit]::Pixel)
    $fontSub = [System.Drawing.Font]::new('Segoe UI', 23.0, [System.Drawing.FontStyle]::Bold, [System.Drawing.GraphicsUnit]::Pixel)
    $whiteBrush = [System.Drawing.SolidBrush]::new([System.Drawing.Color]::FromArgb(255, 248, 250, 252))
    $greenBrush = [System.Drawing.SolidBrush]::new([System.Drawing.Color]::FromArgb(255, 52, 211, 153))
    $shadowBrush = [System.Drawing.SolidBrush]::new([System.Drawing.Color]::FromArgb(190, 0, 0, 0))
    $accentBrush = [System.Drawing.SolidBrush]::new([System.Drawing.Color]::FromArgb(255, 245, 158, 11))

    $g.DrawString('AHK', $fontBig, $shadowBrush, [System.Drawing.RectangleF]::new(1, 122, 154, 30), $sfCenter)
    $g.DrawString('AHK', $fontBig, $whiteBrush, [System.Drawing.RectangleF]::new(0, 121, 154, 30), $sfCenter)
    $g.DrawString('MCP', $fontSub, $shadowBrush, [System.Drawing.RectangleF]::new(1, 151, 154, 26), $sfCenter)
    $g.DrawString('MCP', $fontSub, $greenBrush, [System.Drawing.RectangleF]::new(0, 150, 154, 26), $sfCenter)

    # Small emerald/amber hardware accent bar beneath lockup
    $g.FillRectangle($greenBrush, 45, 184, 44, 2)
    $g.FillRectangle($accentBrush, 91, 184, 18, 2)

    $fontBig.Dispose(); $fontSub.Dispose()
    $whiteBrush.Dispose(); $greenBrush.Dispose(); $shadowBrush.Dispose(); $accentBrush.Dispose()
    $sfCenter.Dispose(); $g.Dispose()
    $dialogBmp.Save((Join-Path $resDir 'dialog.bmp'), [System.Drawing.Imaging.ImageFormat]::Bmp)
    $dialogBmp.Dispose()

    # 5. resources/banner.bmp (493x58, 24bpp): left 368px white, right 125px dark strip
    $bannerBmp = [System.Drawing.Bitmap]::new(493, 58, [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
    $g = [System.Drawing.Graphics]::FromImage($bannerBmp)
    $g.Clear([System.Drawing.Color]::White)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
    $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g.TextRenderingHint = [System.Drawing.Text.TextRenderingHint]::AntiAliasGridFit

    # Crop top-upper architectural tiles + emerald seams (ratio 125:58 ~= 2.155 -> 780x362)
    $srcBanner = [System.Drawing.RectangleF]::new(122.0, 210.0, 780.0, 362.0)
    $dstBanner = [System.Drawing.RectangleF]::new(368.0, 0.0, 125.0, 58.0)
    $g.DrawImage($panelMaster, $dstBanner, $srcBanner, [System.Drawing.GraphicsUnit]::Pixel)

    $bScrim = [System.Drawing.SolidBrush]::new([System.Drawing.Color]::FromArgb(115, 10, 13, 18))
    $g.FillRectangle($bScrim, 368, 0, 125, 58)
    $bScrim.Dispose()

    $leftSep = [System.Drawing.Pen]::new([System.Drawing.Color]::FromArgb(255, 28, 72, 48), 1.0)
    $g.DrawLine($leftSep, 368, 0, 368, 58)
    $leftSep.Dispose()

    $sfRow = [System.Drawing.StringFormat]::new()
    $sfRow.Alignment = [System.Drawing.StringAlignment]::Center
    $sfRow.LineAlignment = [System.Drawing.StringAlignment]::Center

    $fontB1 = [System.Drawing.Font]::new('Segoe UI', 16.0, [System.Drawing.FontStyle]::Bold, [System.Drawing.GraphicsUnit]::Pixel)
    $fontB2 = [System.Drawing.Font]::new('Segoe UI', 16.0, [System.Drawing.FontStyle]::Bold, [System.Drawing.GraphicsUnit]::Pixel)
    $wb = [System.Drawing.SolidBrush]::new([System.Drawing.Color]::FromArgb(255, 248, 250, 252))
    $gb = [System.Drawing.SolidBrush]::new([System.Drawing.Color]::FromArgb(255, 52, 211, 153))
    $sb = [System.Drawing.SolidBrush]::new([System.Drawing.Color]::FromArgb(200, 0, 0, 0))

    $g.DrawString('AHK', $fontB1, $sb, [System.Drawing.RectangleF]::new(374, 17, 56, 26), $sfRow)
    $g.DrawString('AHK', $fontB1, $wb, [System.Drawing.RectangleF]::new(373, 16, 56, 26), $sfRow)
    $g.DrawString('MCP', $fontB2, $sb, [System.Drawing.RectangleF]::new(425, 17, 60, 26), $sfRow)
    $g.DrawString('MCP', $fontB2, $gb, [System.Drawing.RectangleF]::new(424, 16, 60, 26), $sfRow)

    $fontB1.Dispose(); $fontB2.Dispose(); $wb.Dispose(); $gb.Dispose(); $sb.Dispose(); $sfRow.Dispose()
    $g.Dispose()
    $bannerBmp.Save((Join-Path $resDir 'banner.bmp'), [System.Drawing.Imaging.ImageFormat]::Bmp)
    $bannerBmp.Dispose()

    # 6. Burn DarkTheme PNG UI sprites (matching rgy DarkTheme dimensions)
    Save-UiButtonSprite -Width 88 -Height 28 -Radius 5 `
        -TopColor ([System.Drawing.Color]::FromArgb(255, 29, 143, 72)) `
        -BottomColor ([System.Drawing.Color]::FromArgb(255, 21, 118, 57)) `
        -BorderColor ([System.Drawing.Color]::FromArgb(255, 42, 184, 96)) `
        -OutPath (Join-Path $setupAssets 'btn-primary.png')

    Save-UiButtonSprite -Width 88 -Height 28 -Radius 5 `
        -TopColor ([System.Drawing.Color]::FromArgb(255, 38, 172, 88)) `
        -BottomColor ([System.Drawing.Color]::FromArgb(255, 28, 142, 70)) `
        -BorderColor ([System.Drawing.Color]::FromArgb(255, 74, 222, 128)) `
        -OutPath (Join-Path $setupAssets 'btn-primary-hover.png')

    Save-UiButtonSprite -Width 88 -Height 28 -Radius 5 `
        -TopColor ([System.Drawing.Color]::FromArgb(255, 17, 94, 46)) `
        -BottomColor ([System.Drawing.Color]::FromArgb(255, 14, 82, 39)) `
        -BorderColor ([System.Drawing.Color]::FromArgb(255, 30, 158, 76)) `
        -OutPath (Join-Path $setupAssets 'btn-primary-pressed.png')

    Save-UiButtonSprite -Width 88 -Height 28 -Radius 5 `
        -TopColor ([System.Drawing.Color]::FromArgb(255, 36, 42, 50)) `
        -BottomColor ([System.Drawing.Color]::FromArgb(255, 29, 34, 41)) `
        -BorderColor ([System.Drawing.Color]::FromArgb(255, 56, 64, 75)) `
        -OutPath (Join-Path $setupAssets 'btn-secondary.png')

    Save-UiButtonSprite -Width 88 -Height 28 -Radius 5 `
        -TopColor ([System.Drawing.Color]::FromArgb(255, 46, 54, 64)) `
        -BottomColor ([System.Drawing.Color]::FromArgb(255, 38, 44, 52)) `
        -BorderColor ([System.Drawing.Color]::FromArgb(255, 76, 86, 100)) `
        -OutPath (Join-Path $setupAssets 'btn-secondary-hover.png')

    Save-UiButtonSprite -Width 88 -Height 28 -Radius 5 `
        -TopColor ([System.Drawing.Color]::FromArgb(255, 25, 29, 35)) `
        -BottomColor ([System.Drawing.Color]::FromArgb(255, 22, 26, 31)) `
        -BorderColor ([System.Drawing.Color]::FromArgb(255, 45, 51, 59)) `
        -OutPath (Join-Path $setupAssets 'btn-secondary-pressed.png')

    Save-UiButtonSprite -Width 472 -Height 102 -Radius 6 `
        -TopColor ([System.Drawing.Color]::FromArgb(255, 28, 34, 42)) `
        -BottomColor ([System.Drawing.Color]::FromArgb(255, 24, 29, 36)) `
        -BorderColor ([System.Drawing.Color]::FromArgb(255, 44, 52, 62)) `
        -OutPath (Join-Path $setupAssets 'card-bg.png')

    # divider.png (472x1 solid)
    $div = [System.Drawing.Bitmap]::new(472, 1, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $gd = [System.Drawing.Graphics]::FromImage($div)
    $gd.Clear([System.Drawing.Color]::FromArgb(255, 38, 44, 54))
    $gd.Dispose()
    $div.Save((Join-Path $setupAssets 'divider.png'), [System.Drawing.Imaging.ImageFormat]::Png)
    $div.Dispose()

    Write-Host ">> Generated ahk-mcp MSI + Burn setup artwork in $resDir and $setupAssets"
} finally {
    if ($iconMaster) { $iconMaster.Dispose() }
    if ($panelMaster) { $panelMaster.Dispose() }
    if (Test-Path -LiteralPath $tmpDir) { Remove-Item -LiteralPath $tmpDir -Recurse -Force }
}
