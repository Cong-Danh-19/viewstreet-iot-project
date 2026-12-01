@echo off
setlocal
chcp 65001 >nul
title Viewstreets - Mo phong Cam bien ESP32-CAM
cd /d "%~dp0"

where node >nul 2>nul
if errorlevel 1 (
  echo [LOI] Chua cai Node.js!
  pause
  exit /b 1
)

if "%~1"=="" (
  node simulate-sensors.js node_98b78c
) else (
  node simulate-sensors.js %*
)
pause
