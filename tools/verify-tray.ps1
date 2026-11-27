# Live-vs-mockup check for the WattTray tray icon.
#  - optionally installs the current build silently (via Explorer, outside the app sandbox)
#  - renders the expected icon for the battery reading right now (same code, same size/theme)
#  - finds the live icon with UI Automation and captures its pixels from the screen
#  - diffs live vs expected; writes a zoomed side-by-side (live | mockup) and a 3x tray strip
# Usage: tools\verify-tray.ps1 [-Install]   (writes tools\out\verify.png and verify_tray3x.png)
param([switch]$Install, [string]$OutPng)
$ErrorActionPreference = 'Stop'
$Root = Split-Path $PSScriptRoot; $sp = Join-Path $PSScriptRoot out; New-Item -ItemType Directory -Force $sp | Out-Null; if (-not $OutPng) { $OutPng = "$sp\verify.png" }
Set-Location $Root
Add-Type -AssemblyName System.Drawing, System.Windows.Forms, UIAutomationClient, UIAutomationTypes
Add-Type 'using System.Runtime.InteropServices; public static class D6 { [DllImport("user32.dll")] public static extern bool SetProcessDPIAware(); }'
[D6]::SetProcessDPIAware() | Out-Null

# renderer (WT_DUMP build of the same source)
$env:ZIG_GLOBAL_CACHE_DIR = "$Root\tools\cache"; $env:ZIG_LOCAL_CACHE_DIR = "$Root\tools\cache"
$zig = Get-ChildItem tools -Filter zig.exe -Recurse -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty FullName; if (-not $zig) { $zig = (Get-Command zig).Source }
$a = @('cc', '-target', 'x86_64-windows-gnu', '-Os', '-nostdlib', '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fno-stack-check', '-DWT_DUMP',
       '-isystem', "$(Split-Path $zig)\lib\libc\include\any-windows-any", '-Wl,--subsystem,windows', 'src\watttray.c', 'src\watttray.rc',
       '-o', "$sp\wtdump.exe", '-lkernel32', '-luser32', '-lgdi32', '-lshell32', '-ladvapi32')
& $zig @a 2>&1 | Out-Null
if ($LASTEXITCODE) { throw 'renderer build failed' }

$exe = "$env:LOCALAPPDATA\Programs\WattTray\WattTray.exe"
if ($Install) {
    $t0 = Get-Date
    Remove-Item tools\install-quiet.done -ErrorAction SilentlyContinue
    explorer.exe "$Root\tools\install-quiet.cmd"
    while (-not (Test-Path tools\install-quiet.done) -and ((Get-Date) - $t0).TotalSeconds -lt 60) { Start-Sleep -Milliseconds 500 }
    if (-not (Test-Path tools\install-quiet.done)) { throw 'installer did not finish' }
    "install exit: $((Get-Content tools\install-quiet.done).Trim())"
    Start-Sleep 3
}
$p = Get-Process WattTray -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $exe } | Select-Object -First 1
if (-not $p) { throw 'WattTray is not running' }
"installed exe == build: $((Get-FileHash $exe).Hash -eq (Get-FileHash "$Root\build\WattTray.exe").Hash)   (pid $($p.Id), started $($p.StartTime.ToString('T')))"

$uia = [System.Windows.Automation.AutomationElement]::RootElement
$best = $null
for ($attempt = 0; $attempt -lt 8; $attempt++) {
    $tray = $uia.FindFirst([System.Windows.Automation.TreeScope]::Children, (New-Object System.Windows.Automation.PropertyCondition ([System.Windows.Automation.AutomationElement]::ClassNameProperty), 'Shell_TrayWnd'))
    $btn = $null
    foreach ($e in $tray.FindAll([System.Windows.Automation.TreeScope]::Descendants, [System.Windows.Automation.Condition]::TrueCondition)) {
        if (-not $btn -and $e.Current.Name -match '^(Discharging|Charging|Plugged in|On battery|No battery|Rate unavailable)') { $btn = $e }
    }
    if (-not $btn) { throw 'live icon not found on the taskbar (hidden in overflow?)' }
    $r = $btn.Current.BoundingRectangle

    Remove-Item "$sp\wt_one.raw" -ErrorAction SilentlyContinue
    Start-Process "$sp\wtdump.exe" -ArgumentList 'live' -WorkingDirectory $sp -Wait
    $cx = [int]($r.X + $r.Width / 2); $cy = [int]($r.Y + $r.Height / 2)
    $W = 44; $cap = New-Object System.Drawing.Bitmap $W, $W
    [System.Drawing.Graphics]::FromImage($cap).CopyFromScreen($cx - $W / 2, $cy - $W / 2, 0, 0, $cap.Size)
    $raw = [IO.File]::ReadAllBytes("$sp\wt_one.raw")
    $S = [int][math]::Sqrt($raw.Length / 4)
    $reading = (Get-Content "$sp\wt_one.txt" -Encoding Unicode) -join ' | '
    $bg = $cap.GetPixel(1, 1)
    $exp = New-Object 'int[]' ($S * $S * 3)
    for ($i = 0; $i -lt $S * $S; $i++) {
        $pa = $raw[$i * 4 + 3]
        $exp[$i * 3]     = [int](($raw[$i * 4 + 2] * $pa + $bg.R * (255 - $pa)) / 255)
        $exp[$i * 3 + 1] = [int](($raw[$i * 4 + 1] * $pa + $bg.G * (255 - $pa)) / 255)
        $exp[$i * 3 + 2] = [int](($raw[$i * 4]     * $pa + $bg.B * (255 - $pa)) / 255)
    }
    $round = $null
    foreach ($ox in 0..($W - $S)) { foreach ($oy in 0..($W - $S)) {
        $sum = 0; $max = 0
        for ($y = 0; $y -lt $S; $y += 2) { for ($x = 0; $x -lt $S; $x += 2) {
            $c = $cap.GetPixel($ox + $x, $oy + $y); $i = ($y * $S + $x) * 3
            $d = ([math]::Abs($c.R - $exp[$i]) + [math]::Abs($c.G - $exp[$i + 1]) + [math]::Abs($c.B - $exp[$i + 2])) / 3
            $sum += $d
        } }
        if (-not $round -or $sum -lt $round.Sum) { $round = @{ Sum = $sum; Ox = $ox; Oy = $oy } }
    } }
    # exact full-resolution diff at the best offset
    $sum = 0; $max = 0
    for ($y = 0; $y -lt $S; $y++) { for ($x = 0; $x -lt $S; $x++) {
        $c = $cap.GetPixel($round.Ox + $x, $round.Oy + $y); $i = ($y * $S + $x) * 3
        $d = ([math]::Abs($c.R - $exp[$i]) + [math]::Abs($c.G - $exp[$i + 1]) + [math]::Abs($c.B - $exp[$i + 2])) / 3
        $sum += $d; if ($d -gt $max) { $max = $d }
    } }
    $mean = $sum / ($S * $S)
    if (-not $best -or $mean -lt $best.Mean) { $best = [pscustomobject]@{ Mean = $mean; Max = $max; Ox = $round.Ox; Oy = $round.Oy; Reading = $reading; Cap = $cap; Exp = $exp; S = $S; Rect = $r } }
    if ($best.Mean -lt 1.5) { break }
    Start-Sleep -Milliseconds 600     # reading may have changed between render and capture
}
"reading: $($best.Reading)"
"icon: $($best.S) px in a $([int]$best.Rect.Width)x$([int]$best.Rect.Height) slot"
"diff live vs mockup: mean $([math]::Round($best.Mean,2)), max $([math]::Round($best.Max,1)) (of 255)  ->  $(if ($best.Mean -lt 1.5) {'MATCH'} else {'MISMATCH'})"

$Z = 8; $S = $best.S
$img = New-Object System.Drawing.Bitmap (2 * $S * $Z + 30), ($S * $Z + 20)
$ig = [System.Drawing.Graphics]::FromImage($img); $ig.Clear([System.Drawing.Color]::FromArgb(70, 70, 70))
for ($y = 0; $y -lt $S; $y++) { for ($x = 0; $x -lt $S; $x++) {
    $ig.FillRectangle((New-Object System.Drawing.SolidBrush ($best.Cap.GetPixel($best.Ox + $x, $best.Oy + $y))), 10 + $x * $Z, 10 + $y * $Z, $Z, $Z)
    $i = ($y * $S + $x) * 3
    $ig.FillRectangle((New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::FromArgb($best.Exp[$i], $best.Exp[$i + 1], $best.Exp[$i + 2]))), 20 + $S * $Z + $x * $Z, 10 + $y * $Z, $Z, $Z)
} }
$img.Save($OutPng)
$sc = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
$strip = New-Object System.Drawing.Bitmap 360, 72
[System.Drawing.Graphics]::FromImage($strip).CopyFromScreen($sc.Right - 470, $sc.Bottom - 72, 0, 0, $strip.Size)
$z3 = New-Object System.Drawing.Bitmap 1080, 216
$zg = [System.Drawing.Graphics]::FromImage($z3); $zg.InterpolationMode = 'NearestNeighbor'; $zg.PixelOffsetMode = 'Half'; $zg.DrawImage($strip, 0, 0, 1080, 216)
$z3.Save(($OutPng -replace '\.png$', '_tray3x.png'))

