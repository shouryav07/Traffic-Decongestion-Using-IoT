@echo off
title TraffiSense AI — Vision Server v6.0
cd /d "%~dp0"

echo.
echo  ╔══════════════════════════════════════════════════════╗
echo  ║      TraffiSense AI — Vision Server  v6.0            ║
echo  ╚══════════════════════════════════════════════════════╝
echo.
echo  IMPORTANT: Open your ESP32 dashboard in a browser (ESP32 IP).
echo             Do NOT open localhost:5000 — that is only the vision API.
echo.

python --version >nul 2>&1
if errorlevel 1 (
    echo  [ERROR] Python not found. Install from https://python.org
    pause & exit /b 1
)

echo  [SETUP] Checking dependencies...
pip install flask opencv-python numpy requests Pillow --quiet --exists-action i
if errorlevel 1 echo  [WARN] Some packages may have failed. Continuing...

echo.
echo  [START] Starting vision server... Press Ctrl+C to stop.
echo.
python traffic_vision.py

echo.
echo  [STOPPED] Server exited.
pause
