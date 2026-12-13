@echo off
rem ============================================================
rem  start_server.bat  --  ESP32-CAM photo receiver launcher
rem
rem  Double-click this file. It switches to its own folder first,
rem  so you don't need to cd anywhere or type the long path.
rem
rem  Keep this window open while testing. Ctrl+C or close it stops
rem  the server.
rem ============================================================

chcp 65001 >nul
cd /d "%~dp0"

echo.
echo ============================================================
echo   ESP32-CAM photo receiver
echo   folder: %~dp0
echo ============================================================
echo.

python upload_server.py

echo.
echo ------------------------------------------------------------
echo   Server has stopped. Press any key to close this window.
echo ------------------------------------------------------------
pause >nul
