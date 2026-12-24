@echo off
rem m1-test: install m1probe from this stick and report whether the Mali-G52
rem ran its job. Windows requests administrator approval if needed. Output: m1-out.txt here.
setlocal EnableExtensions DisableDelayedExpansion
set "T70PS=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
if exist "%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe" set "T70PS=%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe"
"%T70PS%" -NoProfile -NonInteractive -Command "if ([Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {exit 0}; exit 1"
if not errorlevel 1 goto t70_admin
if defined T70_ADMIN_CHILD exit /b 5
"%T70PS%" -NoProfile -ExecutionPolicy Bypass -File "%~dp0elevate.ps1" -Tool m1-test
exit /b %errorlevel%
:t70_admin
endlocal
set OUT=%~dp0m1-out.txt
set INF=%~dp0m1probe\m1probe.inf
set KEY="HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA678E\0\Device Parameters"
echo m1-test %date% %time% > "%OUT%"

echo == GPU device from the firmware >> "%OUT%"
pnputil /enum-devices /instanceid "ACPI\HANA678E\0" >> "%OUT%" 2>&1

echo == installing %INF% >> "%OUT%"
echo Installing the driver. If Windows asks about the publisher, choose Install anyway.
pnputil /add-driver "%INF%" /install >> "%OUT%" 2>&1
timeout /t 5 /nobreak >nul

echo == device after install >> "%OUT%"
pnputil /enum-devices /instanceid "ACPI\HANA678E\0" >> "%OUT%" 2>&1

echo == results >> "%OUT%"
reg query %KEY% >> "%OUT%" 2>&1

type "%OUT%"
echo.
echo Result 0x1 = the GPU ran the job. Results saved to %OUT%
pause
