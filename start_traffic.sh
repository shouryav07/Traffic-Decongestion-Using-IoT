#!/usr/bin/env bash
# TraffiSense AI — Vision Server v6.0 launcher
# Run:  bash start_traffic.sh   |   Ctrl+C to stop
set -e
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

echo ""
echo " ╔══════════════════════════════════════════════════════╗"
echo " ║      TraffiSense AI — Vision Server  v6.0            ║"
echo " ╚══════════════════════════════════════════════════════╝"
echo ""
echo " Open your ESP32 dashboard in a browser (ESP32 IP)."
echo ""

command -v python3 &>/dev/null || { echo "[ERROR] python3 not found."; exit 1; }
echo " [SETUP] Checking dependencies..."
pip3 install flask opencv-python numpy requests Pillow --quiet --exists-action i 2>/dev/null || true
echo " [START] Press Ctrl+C to stop"
echo ""
python3 traffic_vision.py
