@echo off
rem start-server.bat                          run the server on this computer
rem start-server.bat add-user NAME "KEY"      authorise a public key
rem start-server.bat list-users ^| remove-user NAME ^| list-sessions ^| fingerprint
title CK Collab server
call "%~dp0setup.bat" || goto failed
"%USERPROFILE%\.ckcollab\venv\Scripts\python.exe" "%~dp0collab_server.py" %*
if "%~1"=="" pause
exit /b

:failed
pause
exit /b 1
