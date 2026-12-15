@echo off
call "%~dp0setup.bat" || goto failed
start "" "%USERPROFILE%\.ckcollab\venv\Scripts\pythonw.exe" "%~dp0collab_client.py"
exit /b 0

:failed
pause
exit /b 1
