@echo off
rem Starts the service install.cmd installed.
rem
rem     start.cmd [service-name]
setlocal
set "NAME=%~1"
if "%NAME%"=="" set "NAME=ppd-webhook-adapter"

sc.exe query "%NAME%" | find "RUNNING" >nul
if not errorlevel 1 goto :running

net start "%NAME%"
if errorlevel 1 goto :failed
exit /b 0

:running
echo The service "%NAME%" is running already.
exit /b 0

:failed
echo The service "%NAME%" did not start. The reason is at the end of the log:
echo "%~dp0ppd-webhook-adapter.log", or the file log.file names in the configuration.
exit /b 1
