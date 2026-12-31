@echo off
cd /d "%~dp0"
python scripts\restore_android.py %*
pause
