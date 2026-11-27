@echo off
rem Runs the freshly built installer silently. Opened via explorer.exe so it runs outside
rem any app sandbox, exactly as a double-click would.
"%~dp0..\build\WattTray-Setup.exe" /quiet
echo %ERRORLEVEL% > "%~dp0install-quiet.done"
