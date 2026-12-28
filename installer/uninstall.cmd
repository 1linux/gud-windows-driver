@echo off
rem Double-click to uninstall. Asks for administrator rights.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0uninstall.ps1" -Pause
