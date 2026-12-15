@echo off
rem Creates the private Python environment in %USERPROFILE%\.ckcollab and the user's key.
setlocal
set "CKC_HOME=%USERPROFILE%\.ckcollab"
set "VENV=%CKC_HOME%\venv"
if exist "%VENV%\ready" exit /b 0

set "PY=python"
where py >nul 2>nul && set "PY=py -3"
%PY% -c "import sys; sys.exit(0 if sys.version_info >= (3, 10) else 1)" >nul 2>nul || goto nopython

echo Installing the CK Collab Python environment, this takes a minute...
if not exist "%VENV%\Scripts\python.exe" %PY% -m venv "%VENV%" || goto failed
"%VENV%\Scripts\python.exe" -m pip install --disable-pip-version-check -r "%~dp0requirements.txt" || goto failed
"%VENV%\Scripts\python.exe" "%~dp0collab_client.py" keygen || goto failed
echo ok> "%VENV%\ready"
exit /b 0

:nopython
echo Python 3.10 or newer is required: https://www.python.org/downloads/
exit /b 1

:failed
echo Setup failed, see the messages above.
exit /b 1
