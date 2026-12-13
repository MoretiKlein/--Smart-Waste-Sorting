@echo off
chcp 65001 >nul
cd /d "%~dp0"

rem ============================================================
rem  start_gateway.bat  --  本机网页网关（看满溢度 + 开关桶盖）
rem
rem  双击运行：窗口里启动网关，过 1 秒自动用默认浏览器打开页面。
rem  不要把 web\index.html 直接拖进浏览器 —— 那样没有后端，页面会提示连不上。
rem  窗口要一直开着；Ctrl+C 或关窗口就停止。
rem
rem  第一次用之前：
rem    1. 复制 config_local.py.example -> config_local.py，填 AK/SK/项目 ID
rem    2. pip install -r requirements.txt ^
rem         -i https://repo.huaweicloud.com/repository/pypi/simple
rem ============================================================

echo.
echo ============================================================
echo   Trash bin IoTDA dashboard
echo   folder: %~dp0
echo   browser will open automatically: http://127.0.0.1:8765
echo ============================================================
echo.

python iotda_gateway.py --open

echo.
echo ------------------------------------------------------------
echo   Gateway stopped. Press any key to close this window.
echo ------------------------------------------------------------
pause >nul
