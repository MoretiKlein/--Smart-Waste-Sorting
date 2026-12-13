@echo off
chcp 65001 >nul
cd /d "%~dp0"

rem ============================================================
rem  start_gateway_mock.bat  --  只用假数据预览页面
rem
rem  不需要 AK/SK、不需要装 SDK、不会碰真实设备，
rem  用来先看看页面长什么样、按钮和布局合不合意。
rem
rem  双击运行，1 秒后自动打开 http://127.0.0.1:8765
rem ============================================================

echo.
echo ============================================================
echo   Trash bin dashboard - MOCK MODE (fake data)
echo   no AK/SK needed, real servos are NOT touched
echo   browser will open automatically: http://127.0.0.1:8765
echo ============================================================
echo.

python iotda_gateway.py --mock --open

echo.
echo ------------------------------------------------------------
echo   Mock gateway stopped. Press any key to close this window.
echo ------------------------------------------------------------
pause >nul
