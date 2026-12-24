@echo off
rem m5-dod-update: with malidod already installed, install the newer build
rem from this stick, restart the device, and show what it reports.
rem Windows requests administrator approval if needed. Output: m5-dod-out.txt here.
setlocal EnableExtensions DisableDelayedExpansion
set "T70PS=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
if exist "%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe" set "T70PS=%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe"
"%T70PS%" -NoProfile -NonInteractive -Command "if ([Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {exit 0}; exit 1"
if not errorlevel 1 goto t70_admin
if defined T70_ADMIN_CHILD exit /b 5
"%T70PS%" -NoProfile -ExecutionPolicy Bypass -File "%~dp0elevate.ps1" -Tool m5-dod-update
exit /b %errorlevel%
:t70_admin
endlocal
set HERE=%~dp0
set OUT=%HERE%m5-dod-out.txt
set KEY="HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7402\0\Device Parameters"
echo m5-dod-update %date% %time% > "%OUT%"

echo == installing the new malidod >> "%OUT%"
pnputil /add-driver "%HERE%malidod\malidod.inf" /install >> "%OUT%" 2>&1
rem Forget the previous run's trace so this run's stands alone.
for %%v in (Seen_QueryInterface Fail_QueryInterface Seen_QueryChildRelations Fail_QueryChildRelations Seen_QueryChildStatus Fail_QueryChildStatus Seen_QueryDeviceDescriptor Fail_QueryDeviceDescriptor Seen_IsSupportedVidPn Fail_IsSupportedVidPn Seen_RecommendFunctionalVidPn Fail_RecommendFunctionalVidPn Seen_EnumVidPnCofuncModality Fail_EnumVidPnCofuncModality Seen_SetVidPnSourceVisibility Fail_SetVidPnSourceVisibility Seen_CommitVidPn Fail_CommitVidPn Seen_UpdateActiveVidPnPresentPath Fail_UpdateActiveVidPnPresentPath Seen_RecommendMonitorModes Fail_RecommendMonitorModes Seen_QueryVidPnHWCapability Fail_QueryVidPnHWCapability Seen_PresentDisplayOnly Fail_PresentDisplayOnly Seen_SetPointerPosition Fail_SetPointerPosition Seen_SetPointerShape Fail_SetPointerShape Seen_DispatchIoRequest Fail_DispatchIoRequest LastFailedDdi QAI_1 QAI_1_Size QAI_2 QAI_2_Size CommitStatus CommitNoPath Presents MonitorAddMode Fail_AddSourceMode Fail_AddTargetMode QAI_47 QAI_47_Size) do reg delete %KEY% /v %%v /f >nul 2>&1

echo == restarting the device (the screen may flash) >> "%OUT%"
pnputil /enable-device "ACPI\RKCP7402\0" >> "%OUT%" 2>&1
pnputil /restart-device "ACPI\RKCP7402\0" >> "%OUT%" 2>&1
timeout /t 10 /nobreak >nul

echo == device >> "%OUT%"
pnputil /enum-devices /instanceid "ACPI\RKCP7402\0" >> "%OUT%" 2>&1
echo == driver registry values >> "%OUT%"
reg query %KEY% >> "%OUT%" 2>&1
type "%OUT%"
echo.
echo Results saved to %OUT%
pause
