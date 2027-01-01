@echo off
title WiVRn PyroWave VR - Steam Frame SSH Deploy Tool
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0deploy_to_steamframe.ps1" %*
if %ERRORLEVEL% NEQ 0 pause
