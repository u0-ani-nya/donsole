@echo off
chcp 65001 >nul 2>nul
rem ---------------------------------------------------------------
rem  Fix the integrity label of this folder (and everything inside).
rem  Run this once if the folder was extracted from a package whose
rem  files carry a "Low Mandatory Level" label (then the shell inside
rem  donsole ends up Low, and normal folders become unwritable).
rem
rem  Usage:  right-click -> Run as administrator, or in an admin cmd:
rem          fix-integrity.cmd
rem ---------------------------------------------------------------
setlocal
set "TARGET=%~dp0"
echo Target: %TARGET%
echo.
echo Current label:
icacls "%TARGET%" | findstr /i "Mandatory"
echo.
echo Setting integrity level to Medium ...
icacls "%TARGET%" /setintegritylevel Medium /t /c /q
if errorlevel 1 (
    echo.
    echo [FAILED] run this script as administrator.
    pause
    exit /b 1
)
echo.
echo Done. Now:
icacls "%TARGET%" | findstr /i "Mandatory"
echo.
echo You can start donsole-t.exe now.
pause
