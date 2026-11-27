# WattTray

A tiny Windows tray meter that shows how fast your battery is charging or discharging, in watts.

![WattTray in the Windows 11 tray, showing 9.8 W next to the Wi-Fi and volume icons](docs/tray.png)

- **Green** while charging, **off-white** while discharging (graphite on a light taskbar).
- Updates **every second**, straight from the battery driver.
- **Hover** for the rate to 3 significant figures, e.g. "Discharging · 9.84 W".
- **Right-click** for a status line, *Start with Windows*, and *Exit*. The menu follows the dark/light theme.
- About **38 KB**, one thread, ~1.6 MB of memory, no measurable CPU. No .NET, no WMI, no runtime.

## Install

1. Download **`WattTray-Setup.exe`** from the [latest release](../../releases/latest).
2. Run it. It installs for your user only (no admin prompt), starts WattTray, and adds it to startup and the Start menu.

The installer is not code-signed yet, so SmartScreen may show "Windows protected your PC" the first time: choose **More info › Run anyway**. Each release lists the SHA-256 of its files in `SHA256SUMS.txt`.

Windows 11 normally hides new tray icons behind the `^` overflow; on a first install the setup pins WattTray to the taskbar.

**Uninstall:** *Settings › Apps › Installed apps › WattTray › Uninstall*.
**Silent install / uninstall:** `WattTray-Setup.exe /quiet`, and `"%LOCALAPPDATA%\Programs\WattTray\Uninstall.exe" /uninstall /quiet`.

Requires Windows 10 or 11 (x64) and a battery.

## How it stays light

- **One battery query per second**, sent directly to the battery driver (`IOCTL_BATTERY_QUERY_STATUS`, ~0.02 ms). Windows' own summary (`SystemBatteryState`) is a cached copy that can sit unchanged for tens of seconds, so it is only a fallback (no battery found, or more than one).
- **A 1 s coalescable timer**, matching the driver's refresh, so Windows can fold the wakeup into others. The timer is **stopped entirely while the display is off**.
- **The icon is redrawn only when the shown number changes**, from cached glyphs, so steady readings cost no font work. Explorer is messaged only when the icon's pixels change; the tooltip text is refreshed when the pointer reaches the icon.
- **EcoQoS**: the process asks Windows to schedule it on efficiency cores at low clocks, and trims its working set after startup.
- Plain C against Win32 with no C runtime.

Measured on a Windows 11 laptop over 60 s: 0 ms of CPU time (below the 15.6 ms accounting resolution), about 4 context switches per second, 1.6 MB working set.

## Design notes

- **Typeface:** Segoe UI Semibold, the taskbar clock's family. Digits are narrowed (to 88% at most) only when that makes them taller.
- **One height:** every reading is drawn at the same digit height, the tallest a decimal reading (`9.8`) can reach in the 24 px slot, so the number never changes size as it crosses 10 W.
- **Glyph rendering:** hinted grayscale glyphs from GDI (`GGO_GRAY8_BITMAP`), placed by their measured ink, since GDI's reported glyph boxes are not exact. Spacing is tight and proportional; a `1` gets extra room before the next digit and a `4` after the decimal point is tucked in a pixel.
- **Decimal point:** drawn on the pixel grid at full contrast, so the small dot reads as bigger.
- **Compositing:** a single anti-aliased alpha mask in one colour, with straight (not premultiplied) alpha as the shell expects for icons.

![Sample readings rendered at 4x](docs/readings.png)

## Build

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
```

Needs [Zig 0.17.1](https://ziglang.org/download/) (used as a portable clang), either unpacked under `tools\` or on `PATH`. Output goes to `build\`: `WattTray.exe` (the app) and `WattTray-Setup.exe` (the installer, which embeds the app).

- `src\watttray.c`: the app. `src\setup.c`: the installer and uninstaller. `src\make-icon.ps1`: regenerates the app icon.
- `tools\verify-tray.ps1 [-Install]`: installs the current build silently, then diffs the live tray icon pixel for pixel against a render of the same code.
- `tools\render-samples.ps1`: renders sample readings to `tools\out\` for design work.

Pushing a `v*` tag builds on GitHub Actions and publishes the installer as a release.

## License

[MIT](LICENSE)
