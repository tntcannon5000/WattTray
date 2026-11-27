# Renders sample readings for each candidate in Dump() (watttray.c) into tools\out\sheet_4x.png.
param([int]$NV = 8, [int]$Scale = 4)
$Root = Split-Path $PSScriptRoot; $sp = Join-Path $PSScriptRoot out; New-Item -ItemType Directory -Force $sp | Out-Null
Set-Location $Root
$env:ZIG_GLOBAL_CACHE_DIR = "$Root\tools\cache"; $env:ZIG_LOCAL_CACHE_DIR = "$Root\tools\cache"
$zig = Get-ChildItem tools -Filter zig.exe -Recurse -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty FullName; if (-not $zig) { $zig = (Get-Command zig).Source }
$a = @('cc', '-target', 'x86_64-windows-gnu', '-Os', '-nostdlib', '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fno-stack-check', '-Wall', '-DWT_DUMP',
       '-isystem', "$(Split-Path $zig)\lib\libc\include\any-windows-any", '-Wl,--subsystem,windows', 'src\watttray.c', 'src\watttray.rc',
       '-o', "$sp\wtdump.exe", '-lkernel32', '-luser32', '-lgdi32', '-lshell32', '-ladvapi32')
& $zig @a
if ($LASTEXITCODE) { exit 1 }
Remove-Item "$sp\wt_dump.raw" -ErrorAction SilentlyContinue
$p = Start-Process "$sp\wtdump.exe" -WorkingDirectory $sp -PassThru; $p.WaitForExit(20000) | Out-Null
Add-Type -AssemblyName System.Drawing
$raw = [IO.File]::ReadAllBytes("$sp\wt_dump.raw")
$S = 24; $W = $NV * $S; $H = $raw.Length / 4 / $W
$cell = 34
$bmp = New-Object Drawing.Bitmap ($NV * $cell), ([int]($H / $S) * $cell)
$g = [Drawing.Graphics]::FromImage($bmp); $g.Clear([Drawing.Color]::FromArgb(28, 28, 28)); $g.Dispose()
for ($y = 0; $y -lt $H; $y++) { for ($x = 0; $x -lt $W; $x++) {
    $i = ($y * $W + $x) * 4; $al = $raw[$i + 3]; if (-not $al) { continue }
    $r = [int](($raw[$i + 2] * $al + 28 * (255 - $al)) / 255); $gg = [int](($raw[$i + 1] * $al + 28 * (255 - $al)) / 255); $b = [int](($raw[$i] * $al + 28 * (255 - $al)) / 255)
    $cx = [math]::Floor($x / $S); $cy = [math]::Floor($y / $S)
    $bmp.SetPixel($cx * $cell + 5 + ($x % $S), $cy * $cell + 5 + ($y % $S), [Drawing.Color]::FromArgb($r, $gg, $b))
} }
$bmp.Save("$sp\sheet_1x.png")
$z = New-Object Drawing.Bitmap ($bmp.Width * $Scale), ($bmp.Height * $Scale)
$g = [Drawing.Graphics]::FromImage($z); $g.InterpolationMode = 'NearestNeighbor'; $g.PixelOffsetMode = 'Half'; $g.DrawImage($bmp, 0, 0, $z.Width, $z.Height); $g.Dispose()
$z.Save("$sp\sheet_4x.png"); "rows: $([int]($H / $S))"

