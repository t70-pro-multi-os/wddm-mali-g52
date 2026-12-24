@echo off
rem m5-wddm-check: run AFTER a reboot that followed m5-wddm-test.cmd (a
rem restart-device keeps the old maliwddm image loaded; setupapi says
rem "restart required"). Runs m5test and saves the device state and the
rem driver's trace, including Build (the CI run number of the image that
rem is actually running). Output: m5-wddm-check.txt here.
setlocal EnableExtensions DisableDelayedExpansion
set "T70PS=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
if exist "%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe" set "T70PS=%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe"
"%T70PS%" -NoProfile -NonInteractive -Command "if ([Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {exit 0}; exit 1"
if not errorlevel 1 goto t70_admin
if defined T70_ADMIN_CHILD exit /b 5
"%T70PS%" -NoProfile -ExecutionPolicy Bypass -File "%~dp0elevate.ps1" -Tool m5-wddm-check
exit /b %errorlevel%
:t70_admin
endlocal
set HERE=%~dp0
set OUT=%HERE%m5-wddm-check.txt
set DEV=ACPI\HANA678E\0
set KEY="HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA678E\0\Device Parameters"
echo m5-wddm-check %date% %time% > "%OUT%"
echo == devices >> "%OUT%"
pnputil /enum-devices /instanceid "%DEV%" >> "%OUT%" 2>&1
pnputil /enum-devices /instanceid "ACPI\RKCP7403\0" >> "%OUT%" 2>&1
echo == m5test >> "%OUT%"
"%HERE%m5test.exe" >> "%OUT%" 2>&1
echo m5test exit code %ERRORLEVEL% >> "%OUT%"
echo == driver trace >> "%OUT%"
reg query %KEY%\maliwddm >> "%OUT%" 2>&1
echo == malidod trace >> "%OUT%"
reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7403\0\Device Parameters" >> "%OUT%" 2>&1
echo == UMD names: ours and Basic Render's >> "%OUT%"
powershell -NoProfile -Command "Get-ChildItem 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}' -ErrorAction SilentlyContinue | ForEach-Object { $p = Get-ItemProperty $_.PSPath; if ($p.UserModeDriverName -or $p.DriverDesc) { '{0}: {1} | UMD: {2}' -f $_.PSChildName, $p.DriverDesc, ($p.UserModeDriverName -join ',') } }" >> "%OUT%" 2>&1
echo == display adapters >> "%OUT%"
powershell -NoProfile -Command "Get-CimInstance Win32_VideoController | Format-List Name,Status,DriverVersion,CurrentHorizontalResolution,CurrentVerticalResolution" >> "%OUT%" 2>&1
type "%OUT%"
echo.
echo Results saved to %OUT%
pause
