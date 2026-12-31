@echo off
cd /d "%~dp0"
python scripts\pull_wifi_fw.py %*
pause
