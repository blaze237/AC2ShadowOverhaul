@echo off
rem Carries the previous release's AC2ShadowOverhaul.ini over to this version. Double-click it, or drop your old ini on it.
powershell.exe -NoProfile -STA -ExecutionPolicy Bypass -File "%~dp0UpdateSettings.ps1" "%~1"
echo.
pause
