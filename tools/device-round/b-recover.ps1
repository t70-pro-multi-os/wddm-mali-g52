# b-recover.ps1 - every maliwddm and malikm package out of the store, then a
# reboot: Windows draws the desktop with its basic display driver, or with
# Mu-Silicium's MtkDisplay when that is in the store. For when the screen
# stayed dark and the probation brought Windows up on the basic display driver
# (after b-check.ps1 has collected), or any time round B should be undone.
#
#   powershell -ExecutionPolicy Bypass -File <bundle>\device-round\b-recover.ps1 [-NoReboot]
#
# Steps, each logged to results\R-<time>\round.log before it runs:
#   the record and GPU0's state as they are; GPU0 disabled, so that no older
#   package of the store starts on it in between; the packages out of the
#   store; the probation's values of both drivers deleted; GPU0 enabled again
#   (without a driver it shows problem code 28); the state after; a reboot in
#   20 seconds (-NoReboot leaves it to the caller).
#
# With a package still in the store GPU0 stays disabled, and the probation as
# it is.
#
# Exit: 0 no maliwddm or malikm is left; 1 one is.
#
# SPDX-License-Identifier: GPL-2.0

param([switch]$NoReboot, [switch]$Relaunched)

. (Join-Path $PSScriptRoot 'common.ps1')
Open-Round 'R' $PSBoundParameters | Out-Null

Step 'record as it is' { Save-Record 'before' }
Step 'GPU0 and the display as they are' {
  Save-Output 'gpu0-before.txt' { Get-DeviceReport "$GpuId\*" | Format-List }
  Save-Output 'display-before.txt' { Get-CimInstance Win32_VideoController | Format-List Name, PNPDeviceID, Status, DriverVersion, CurrentHorizontalResolution, CurrentVerticalResolution }
  $d = @(Save-Drivers 'drivers-before.txt')
  "$(Get-GpuLine); $($d.Count) package(s)"
}
Step 'disable GPU0' {
  Switch-Gpu disable
  Start-Sleep -Seconds 3
  Get-GpuLine
}
Step 'record after stop' { Save-Record 'stop' }
Step 'remove maliwddm and malikm from the store' { Remove-OurDriver '^mali(wddm|km)\.inf$' }
$left = $script:LastResult -notmatch '^(removed|none)'
if ($left) {
  Skip 'probation values deleted, GPU0 enabled' 'a package is left'
} else {
  Step 'probation values deleted' { (@('malikm', 'maliwddm' | ForEach-Object { Clear-Probation $_ })) -join '; ' }
  Step 'enable GPU0' { Switch-Gpu enable; Start-Sleep -Seconds 3; Get-GpuLine }
}
Step 'the display after' {
  Save-Output 'gpu0-after.txt' { Get-DeviceReport "$GpuId\*" | Format-List }
  @(Get-CimInstance Win32_VideoController | ForEach-Object { "$($_.Name) [$($_.Status)] $($_.PNPDeviceID)" }) -join ', '
}
Step 'driver packages at the end' { $d = @(Save-Drivers 'drivers-end.txt'); "$($d.Count) package(s)" }
Step 'events, setupapi' { Save-Logs 'R'; 'saved' }

Close-Round $(if ($left) { 'maliwddm or malikm is still in the store: reboot, then this script again' } else { 'no maliwddm or malikm is left; reboot' })
if (-not $NoReboot) {
  Write-Log 'rebooting in 20 s (shutdown /r)'
  & shutdown.exe /r /t 20 /c 'maliwddm round B undone: reboot' | Out-Null
}
exit $(if ($left) { 1 } else { 0 })
