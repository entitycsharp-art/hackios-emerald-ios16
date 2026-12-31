@echo off
cd /d "%~dp0"
python scripts\boot_ios_usb.py %*
pause
