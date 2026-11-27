# Generates src\watttray.ico: an amber lightning bolt on a graphite tile, drawn natively at
# each size (no downscaling blur), PNG-compressed entries. Optional -Preview writes a PNG sheet.
param([string]$Out = "$PSScriptRoot\watttray.ico", [string]$Preview)
Add-Type -AssemblyName System.Drawing
$sizes = 16, 20, 24, 32, 40, 48, 64, 256

function New-RoundRect([single]$x, [single]$y, [single]$w, [single]$h, [single]$r) {
    $p = New-Object System.Drawing.Drawing2D.GraphicsPath
    $d = 2 * $r
    $p.AddArc($x, $y, $d, $d, 180, 90); $p.AddArc($x + $w - $d, $y, $d, $d, 270, 90)
    $p.AddArc($x + $w - $d, $y + $h - $d, $d, $d, 0, 90); $p.AddArc($x, $y + $h - $d, $d, $d, 90, 90)
    $p.CloseFigure(); $p
}

function Draw-Icon([int]$s) {
    $bmp = New-Object System.Drawing.Bitmap $s, $s, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = 'AntiAlias'; $g.PixelOffsetMode = 'HighQuality'; $g.CompositingQuality = 'HighQuality'
    $k = $s / 32.0
    $inset = if ($s -le 20) { 0 } else { [single](1 * $k) }
    $w = $s - 2 * $inset
    $tile = New-RoundRect $inset $inset $w $w ([single][math]::Max(3, 7 * $k))

    # tile: graphite vertical gradient
    $rect = New-Object System.Drawing.RectangleF $inset, $inset, $w, $w
    $bg = New-Object System.Drawing.Drawing2D.LinearGradientBrush $rect, ([System.Drawing.Color]::FromArgb(255, 58, 63, 72)), ([System.Drawing.Color]::FromArgb(255, 24, 26, 31)), 90
    $g.FillPath($bg, $tile)
    if ($s -ge 32) {   # hairline highlight on the upper rim
        $hl = New-Object System.Drawing.Drawing2D.LinearGradientBrush $rect, ([System.Drawing.Color]::FromArgb(48, 255, 255, 255)), ([System.Drawing.Color]::FromArgb(0, 255, 255, 255)), 90
        $pen = New-Object System.Drawing.Pen $hl, ([single][math]::Max(1, $k))
        $g.DrawPath($pen, $tile)
    }

    # bolt (32-unit grid), slightly larger at tiny sizes for legibility
    $b = if ($s -le 20) { 1.2 } else { 1.08 }
    $c = 16.0
    $pts = @(@(18.6, 3.5), @(8.2, 17.6), @(14.6, 17.6), @(12.6, 28.5), @(23.8, 13.6), @(17.3, 13.6), @(18.6, 3.5)) |
        ForEach-Object { New-Object System.Drawing.PointF ([single](($c + ($_[0] - $c) * $b) * $k)), ([single](($c + ($_[1] - $c) * $b) * $k)) }
    $bolt = New-Object System.Drawing.Drawing2D.GraphicsPath
    $bolt.AddPolygon([System.Drawing.PointF[]]$pts)
    if ($s -ge 32) {   # soft drop shadow
        $m = New-Object System.Drawing.Drawing2D.Matrix
        $m.Translate(0, [single](0.9 * $k))
        $sh = $bolt.Clone(); $sh.Transform($m)
        $g.FillPath((New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::FromArgb(90, 0, 0, 0))), $sh)
    }
    $br = New-Object System.Drawing.RectangleF 0, ([single](3 * $k)), $s, ([single](26 * $k))
    $fill = New-Object System.Drawing.Drawing2D.LinearGradientBrush $br, ([System.Drawing.Color]::FromArgb(255, 255, 226, 102)), ([System.Drawing.Color]::FromArgb(255, 255, 160, 28)), 90
    $g.FillPath($fill, $bolt)
    $g.Dispose()
    $bmp
}

$bitmaps = foreach ($s in $sizes) { , (Draw-Icon $s) }
$pngs = foreach ($bm in $bitmaps) { $ms = New-Object System.IO.MemoryStream; $bm.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png); , $ms.ToArray() }

$fs = [System.IO.File]::Create($Out); $bw = New-Object System.IO.BinaryWriter $fs
$bw.Write([uint16]0); $bw.Write([uint16]1); $bw.Write([uint16]$sizes.Count)
$off = 6 + 16 * $sizes.Count
for ($i = 0; $i -lt $sizes.Count; $i++) {
    $s = $sizes[$i]; $d = if ($s -ge 256) { 0 } else { $s }
    $bw.Write([byte]$d); $bw.Write([byte]$d); $bw.Write([byte]0); $bw.Write([byte]0)
    $bw.Write([uint16]1); $bw.Write([uint16]32); $bw.Write([uint32]$pngs[$i].Length); $bw.Write([uint32]$off)
    $off += $pngs[$i].Length
}
foreach ($p in $pngs) { $bw.Write($p) }
$bw.Close()

if ($Preview) {   # sheet: each size at 1x on dark and light, then 4x zoom of the small ones
    $sheet = New-Object System.Drawing.Bitmap 760, 420
    $g = [System.Drawing.Graphics]::FromImage($sheet)
    $g.Clear([System.Drawing.Color]::FromArgb(32, 32, 32))
    $g.FillRectangle((New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::FromArgb(243, 243, 243))), 0, 140, 760, 140)
    $g.InterpolationMode = 'NearestNeighbor'; $g.PixelOffsetMode = 'Half'
    $x = 10
    for ($i = 0; $i -lt $sizes.Count - 1; $i++) {
        $s = $sizes[$i]
        $g.DrawImage($bitmaps[$i], $x, 20, $s, $s); $g.DrawImage($bitmaps[$i], $x, 160, $s, $s)
        $x += $s + 14
    }
    $g.DrawImage($bitmaps[$sizes.Count - 1], 600, 10, 128, 128)
    $x = 10
    foreach ($i in 0..3) { $s = $sizes[$i]; $g.DrawImage($bitmaps[$i], $x, 290, $s * 4, $s * 4); $x += $s * 4 + 16 }
    $sheet.Save($Preview)
}
