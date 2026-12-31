@echo off
cd /d "%~dp0"
python scripts\log_and_screenshot.py %*
pause
