@echo off
setlocal
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run-bridge.ps1"
endlocal
