@echo off
rem IP-camera bridge setup wizard for Windows 10/11: double-click this file (unpack the whole archive first).
if not exist "%~dp0install.ps1" (
  echo install.ps1 not found next to this file. Unpack bridge.zip completely and run the wizard from that folder.
  pause
  exit /b 1
)
powershell.exe -NoProfile -ExecutionPolicy Bypass -STA -File "%~dp0install.ps1"
