@echo off
rem Double-click to install. Asks for administrator rights.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" -Pause
