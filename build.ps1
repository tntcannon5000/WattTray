# Builds build\WattTray.exe and build\WattTray-Setup.exe with Zig (used as a portable clang).
# Zig 0.17.1 is looked for under tools\ first, then on PATH.
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
$zig = Get-ChildItem tools -Filter zig.exe -Recurse -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty FullName
if (-not $zig) { $zig = (Get-Command zig -ErrorAction SilentlyContinue).Source }
if (-not $zig) { throw 'zig.exe not found under tools\ or on PATH (https://ziglang.org/download/)' }
$env:ZIG_GLOBAL_CACHE_DIR = "$PSScriptRoot\tools\cache"
$env:ZIG_LOCAL_CACHE_DIR  = "$PSScriptRoot\tools\cache"
New-Item -ItemType Directory -Force build | Out-Null
if (-not (Test-Path src\watttray.ico)) { & powershell -NoProfile -ExecutionPolicy Bypass -File src\make-icon.ps1 }

$flags = @('-target', 'x86_64-windows-gnu', '-Os', '-s', '-nostdlib', '-ffreestanding', '-fno-builtin',
           '-fno-stack-protector', '-fno-stack-check', '-Wall', '-Wl,--subsystem,windows',
           '-isystem', (Join-Path (Split-Path $zig) 'lib\libc\include\any-windows-any'))

function Invoke-Zig([string[]]$a) {
    & $zig cc @a
    if ($LASTEXITCODE) { throw "zig cc failed ($LASTEXITCODE)" }
}

Invoke-Zig ($flags + @('src\watttray.c', 'src\watttray.rc', '-o', 'build\WattTray.exe',
                       '-lkernel32', '-luser32', '-lgdi32', '-lshell32', '-ladvapi32'))
Invoke-Zig ($flags + @('src\setup.c', 'src\setup.rc', '-o', 'build\WattTray-Setup.exe',
                       '-lkernel32', '-luser32', '-ladvapi32', '-lole32', '-lcomctl32'))
Remove-Item build\*.pdb, build\*.lib -ErrorAction SilentlyContinue
Get-ChildItem build\*.exe | ForEach-Object {
    [pscustomobject]@{ Name = $_.Name; Bytes = $_.Length; SHA256 = (Get-FileHash $_.FullName -Algorithm SHA256).Hash.ToLower() }
} | Format-Table -AutoSize
