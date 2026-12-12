@echo off
rem Stops the service install.cmd installed. It finishes the delivery it is
rem in the middle of, and goes on from there when started again.
rem
rem     stop.cmd [service-name]
setlocal
set "NAME=%~1"
if "%NAME%"=="" set "NAME=ppd-webhook-adapter"

sc.exe query "%NAME%" | find "STOPPED" >nul
if not errorlevel 1 goto :stopped

net stop "%NAME%"
if errorlevel 1 exit /b 1
exit /b 0

:stopped
echo The service "%NAME%" is not running.
exit /b 0
