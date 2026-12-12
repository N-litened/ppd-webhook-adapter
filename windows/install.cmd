@echo off
rem Installs ppd-webhook-adapter as a Windows service that starts with Windows.
rem
rem     install.cmd [service-name]
rem
rem Run it from an elevated command prompt, in the folder the program is in.
rem The service runs this folder's ppd-webhook-adapter.exe with this folder's
rem ppd-webhook-adapter.toml, and keeps its state and its log here too. To run
rem a second adapter, copy the folder and install the copy under another name.
setlocal
set "NAME=%~1"
if "%NAME%"=="" set "NAME=ppd-webhook-adapter"
set "DIR=%~dp0"

fsutil dirty query %SystemDrive% >nul 2>&1
if errorlevel 1 goto :not_elevated
if not exist "%DIR%ppd-webhook-adapter.exe" goto :no_program

set "NEW_CONFIG="
if exist "%DIR%ppd-webhook-adapter.toml" goto :create
copy /y "%DIR%ppd-webhook-adapter.example.toml" "%DIR%ppd-webhook-adapter.toml" >nul
if errorlevel 1 goto :failed
set "NEW_CONFIG=1"

:create
sc.exe create "%NAME%" binPath= "\"%DIR%ppd-webhook-adapter.exe\" --service --config \"%DIR%ppd-webhook-adapter.toml\"" start= delayed-auto obj= "NT AUTHORITY\LocalService" DisplayName= "Pippodrome webhook adapter (%NAME%)"
if errorlevel 1 goto :failed
sc.exe description "%NAME%" "Forwards the trade, client and account changes of a Pippodrome trading server as webhook events." >nul
rem Started again when it ends unexpectedly: after 5 s, then 30 s, then every minute.
sc.exe failure "%NAME%" reset= 86400 actions= restart/5000/restart/30000/restart/60000 >nul
rem The service runs as LocalService, the least privileged account that
rem reaches the network; it may write only the folders it is given.
icacls "%DIR%." /grant "NT AUTHORITY\LocalService:(OI)(CI)M" /Q >nul
if errorlevel 1 goto :failed

echo Installed the service "%NAME%".
if defined NEW_CONFIG (
  echo Now edit "%DIR%ppd-webhook-adapter.toml", then run start.cmd.
) else (
  echo Run start.cmd to start it.
)
exit /b 0

:not_elevated
echo This needs an elevated command prompt: right-click Command Prompt, "Run as administrator".
exit /b 1

:no_program
echo ppd-webhook-adapter.exe is not in "%DIR%": run this from the build's output folder.
exit /b 1

:failed
echo The service was not installed.
exit /b 1
