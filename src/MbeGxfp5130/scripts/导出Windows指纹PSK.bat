@echo off
chcp 65001 >nul
echo Running Goodix GXFP5130 Windows PSK & Driver Export...
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0export_windows_psk.ps1"
echo.
pause
