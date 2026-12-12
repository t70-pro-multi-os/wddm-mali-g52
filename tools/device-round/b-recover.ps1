# b-recover.ps1 - back to MtkDisplay: maliwddm out of the store, then the
# MtkDisplay package b-prepare.ps1 kept put back, then a reboot. For when
# the screen stayed dark after round B and the probation brought Windows
# up on the basic display driver (after b-check.ps1 has collected), or any
# time round B should be undone.
#
#   powershell -ExecutionPolicy Bypass -File <bundle>\device-round\b-recover.ps1 [-Package <folder>] [-NoReboot]
#
# -Package: the folder with MtkDisplay's INF, if not C:\mali\keep\mtkdisplay.
#
# Steps, each logged to results\R-<time>\round.log before it runs:
#   the record and GPU0's state as they are; GPU0 disabled; the
#   probation's values of both drivers deleted; maliwddm out of the store
#   (MtkDisplay is not added while maliwddm is still there); the kept
#   MtkDisplay added and installed on DISP; the state after; a reboot in 20
#   seconds (-NoReboot leaves it to the caller).
#
# GPU0 is left disabled and without a driver.
#
# Exit: 0 MtkDisplay is back; 1 it is not; 2 there was nothing to put back.
#
# SPDX-License-Identifier: GPL-2.0

param([string]$Package = '', [switch]$NoReboot)

. (Join-Path $PSScriptRoot 'common.ps1')
Open-Round 'R' | Out-Null
if (-not $Package) { $Package = Join-Path $Keep 'mtkdisplay' }
$script:inf = $null
$script:ok = $false

Step 'the kept MtkDisplay package' {
  $i = @(Get-ChildItem $Package -Recurse -Filter *.inf -ErrorAction SilentlyContinue)
  if ($i.Count -ne 1) { return "STOP: $($i.Count) INF files in $Package" }
  $script:inf = $i[0].FullName
  $t = Get-Content $script:inf -Raw
  $dv = [regex]::Match($t, '(?im)^\s*DriverVer\s*=\s*([^;\r\n]+)').Groups[1].Value.Trim()
  $note = Join-Path $Keep 'mtkdisplay.txt'
  if (Test-Path $note) { Copy-Item $note (Join-Path $script:Out 'keep-mtkdisplay.txt') }
  "$script:inf, DriverVer $dv"
}
if (-not $script:inf) {
  Close-Round "stopped: no MtkDisplay package in $Package"
  exit 2
}

Step 'record as it is' { Save-Record 'before' }
Step 'GPU0, DISP and the display as they are' {
  Save-Output 'gpu0-before.txt' { Get-DeviceReport "$GpuId\*" | Format-List }
  Save-Output 'disp-before.txt' { Get-DeviceReport "$DispId\*" | Format-List }
  Save-Output 'display-before.txt' { Get-CimInstance Win32_VideoController | Format-List Name, PNPDeviceID, Status, DriverVersion, CurrentHorizontalResolution, CurrentVerticalResolution }
  $d = @(Save-Drivers 'drivers-before.txt')
  "$(Get-GpuLine); $($d.Count) package(s)"
}
Step 'disable GPU0' {
  foreach ($d in @(Get-GpuInstances | Where-Object { $_.Present })) {
    & pnputil.exe /disable-device $d.InstanceId 2>&1 | Out-File -Encoding utf8 -Append (Join-Path $script:Out 'pnputil.txt')
  }
  Start-Sleep -Seconds 3
  Get-GpuLine
}
Step 'record after stop' { Save-Record 'stop' }
Step 'probation values deleted' { (@('malikm', 'maliwddm' | ForEach-Object { Clear-Probation $_ })) -join '; ' }
Step 'remove maliwddm from the store' { Remove-OurDriver '^maliwddm\.inf$' }
$r = $script:LastResult
if ($r -match '^still') {
  Write-Log 'maliwddm is still in the store: MtkDisplay is not added next to it. A reboot, then this script again.'
  Save-Logs 'R'
  Close-Round "stopped: maliwddm $r"
  exit 1
}
Step 'remove malikm too, if it is there' { Remove-OurDriver '^malikm\.inf$' }
Step 'add MtkDisplay' {
  $c = Add-Driver $script:inf
  foreach ($d in @(Get-PnpDevice -InstanceId "$DispId\*" -ErrorAction SilentlyContinue | Where-Object { $_.Present })) {
    & pnputil.exe /enable-device $d.InstanceId 2>&1 | Out-File -Encoding utf8 -Append (Join-Path $script:Out 'pnputil.txt')
  }
  "pnputil exit $c"
}
Step 'DISP with MtkDisplay' {
  Start-Sleep -Seconds 5
  $r = @(Get-DeviceReport "$DispId\*" | Where-Object { $_.Present })
  Save-Output 'disp-after.txt' { $r | Format-List }
  $bound = @(Get-BoundInf "$DispId\*")
  $x = @(Get-OurDrivers | Where-Object { $bound -contains $_.Oem })
  $script:ok = [bool]($x | Where-Object { $_.Original -match '^mtkdisplay' -or $_.Ids -match [regex]::Escape($DispId) })
  "$(($r | ForEach-Object { "$($_.InstanceId): $($_.Status), problem $(Prop $_ 'ProblemCode')" }) -join '; '); bound: $(($x | ForEach-Object { "$($_.Oem) $($_.Original) $($_.DriverVer)" }) -join ', ')"
}
Step 'driver packages at the end' { $d = @(Save-Drivers 'drivers-end.txt'); "$($d.Count) package(s)" }
Step 'events, setupapi' { Save-Logs 'R'; 'saved' }

Close-Round $(if ($script:ok) { 'MtkDisplay is back on DISP; reboot' } else { 'MtkDisplay is NOT bound to DISP' })
if (-not $NoReboot) {
  Write-Log 'rebooting in 20 s (shutdown /r)'
  & shutdown.exe /r /t 20 /c 'maliwddm round B undone: reboot' | Out-Null
}
exit $(if ($script:ok) { 0 } else { 1 })
