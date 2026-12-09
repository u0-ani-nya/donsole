@echo off
chcp 65001 >nul 2>nul
echo ==========================================
echo  donsole IL probe  (donsole 完整性级别探针)
echo ==========================================
echo.
echo [1] this probe process integrity level:
whoami /groups | findstr /i "Mandatory"
echo.
echo     S-1-16-4096 = Low   8192 = Medium   12288 = High
echo.
echo [2] parent process:
powershell -NoProfile -ExecutionPolicy Bypass -Command "try { $p = Get-CimInstance Win32_Process -Filter ('ProcessId=' + (Get-CimInstance Win32_Process -Filter ('ProcessId=' + $PID)).ParentProcessId); Write-Host ('    ' + $p.Name + '  pid=' + $p.ProcessId) } catch { Write-Host '    (unknown)' }" 2>nul
echo.
echo Writing result to IL-probe.txt ...
whoami /groups | findstr /i "Mandatory" > "%~dp0IL-probe.txt"
echo. >> "%~dp0IL-probe.txt"
echo pause >nul
pause
