@echo off
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0pyrowave_aio.ps1" %*
pause
