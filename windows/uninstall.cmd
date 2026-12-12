@echo off
rem Stops and removes the service install.cmd installed. The folder stays as
rem it is: the program, its configuration, its state and its log.
rem
rem     uninstall.cmd [service-name]
setlocal
set "NAME=%~1"
if "%NAME%"=="" set "NAME=ppd-webhook-adapter"

sc.exe query "%NAME%" >nul 2>&1
if errorlevel 1 goto :absent

sc.exe query "%NAME%" | find "STOPPED" >nul
if errorlevel 1 net stop "%NAME%"

sc.exe delete "%NAME%"
if errorlevel 1 exit /b 1
echo Removed the service "%NAME%". Its configuration and state are still in "%~dp0".
exit /b 0

:absent
echo There is no service "%NAME%".
exit /b 0
