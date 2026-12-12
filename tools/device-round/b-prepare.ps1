# b-prepare.ps1 - round B, before the reboot: maliwddm takes GPU0 and the
# display from MtkDisplay. Run it only after round A passed.
#
#   powershell -ExecutionPolicy Bypass -File <bundle>\device-round\b-prepare.ps1 [-NoReboot] [-Force] [-Probation N]
#
# Steps, each logged to results\B1-<time>\round.log before it runs:
#   checks     round A's last result passed (-Force skips this), no
#              mtkmali*.inf in the store, GPU0 and SPM0 there, MtkDisplay
#              found
#   malikm     GPU0 disabled (the driver's stop is recorded), malikm out of
#              the store
#   keep       MtkDisplay's package exported to C:\mali\keep\mtkdisplay with
#              its oemN, CatalogFile and DriverVer (keep.txt); the round
#              stops here if the copy is not complete
#   MtkDisplay out of the store (the panel stays on the firmware's
#              framebuffer through Windows' basic display driver)
#   maliwddm   installed from <bundle>\maliwddm on the disabled GPU0, put
#              on probation (Mt6789Probation = N, 3 unless -Probation says
#              otherwise; 0 for none), GPU0 enabled; its first start is
#              recorded and saved
#   reboot     in 20 seconds (-NoReboot leaves it to the caller). After it,
#              run b-check.ps1. If the screen stays dark, hold the power
#              button to restart: every start of maliwddm counts, and the
#              one that would be the Nth is refused, so Windows comes up on
#              the basic display driver; then b-check.ps1, and b-recover.ps1
#              to put MtkDisplay back.
#
# The UMD log folder C:\mali\log is left on, so the UMD's log of every
# process from the next boot (dwm.exe, LogonUI.exe) is there for b-check.
#
# Exit: 0 maliwddm installed; 1 a step after the first removal failed; 2 a
# check stopped the round before anything was changed.
#
# SPDX-License-Identifier: GPL-2.0

param([switch]$NoReboot, [switch]$Force, [ValidateRange(0, 100)][int]$Probation = 3)

. (Join-Path $PSScriptRoot 'common.ps1')
Open-Round 'B1' | Out-Null
$pkg = Join-Path $Bundle 'maliwddm\maliwddm.inf'
$keepDir = Join-Path $Keep 'mtkdisplay'
$script:abort = ''
$script:bad = 0
$script:disp = @()

# ---- checks: nothing is changed when one fails ----
Step 'round A passed' {
  $a = Get-ChildItem (Join-Path $Bundle 'results') -Directory -Filter 'A-*' -ErrorAction SilentlyContinue |
       Sort-Object Name | Select-Object -Last 1
  if (-not $a) { if (-not $Force) { Add-Abort 'no round A results (results\A-*)' }; return 'no round A results' }
  $j = @(Get-Content (Join-Path $a.FullName 'summary.json') -Raw -ErrorAction SilentlyContinue | ConvertFrom-Json)
  $m3 = "$((@($j | Where-Object { $_.Name -eq 'm3-test: m3test (malikm alone, one job)' }) | Select-Object -First 1 | ForEach-Object { $_.Result }))"
  $tri = "$((@($j | Where-Object { $_.Name -eq 'm3-test: triangle, Panfrost, PAN_MESA_DEBUG=sync' }) | Select-Object -First 1 | ForEach-Object { $_.Result }))"
  $ok = ($m3 -match '^pass') -and ($tri -match '^pass')
  if (-not $ok -and -not $Force) { Add-Abort "round A $($a.Name) did not pass m3test and the synced triangle" }
  if (-not $m3) { $m3 = '(not run)' }
  if (-not $tri) { $tri = '(not run)' }
  "$($a.Name): m3test $m3; triangle with sync $tri"
}
Step 'driver packages in the store' {
  $d = @(Save-Drivers 'drivers-before.txt')
  $old = @($d | Where-Object { $_.Original -match '^mtkmali.*\.inf$' })
  if ($old.Count) { Add-Abort "the old GPU packages are still in the store: $(($old | ForEach-Object { $_.Oem }) -join ', ')" }
  # MtkDisplay: the package DISP is installed with, else one by its name.
  $bound = @(Get-BoundInf "$DispId\*")
  $script:disp = @($d | Where-Object { $bound -contains $_.Oem })
  if (-not $script:disp.Count) { $script:disp = @($d | Where-Object { $_.Original -match '^mtkdisplay' }) }
  if ($script:disp.Count -ne 1) {
    Add-Abort "$($script:disp.Count) packages for $DispId (MtkDisplay), not 1$(if ($script:disp.Count) { ': ' + (($script:disp | ForEach-Object { "$($_.Oem) $($_.Original)" }) -join ', ') })"
  }
  "$($d.Count) package(s); MtkDisplay: $(($script:disp | ForEach-Object { "$($_.Oem) $($_.Original) $($_.DriverVer)" }) -join ', ')"
}
Step 'GPU0, DISP and SPM0' {
  Save-Output 'gpu0-before.txt' { Get-DeviceReport "$GpuId\*" | Format-List }
  Save-Output 'disp-before.txt' { Get-DeviceReport "$DispId\*" | Format-List }
  Save-Output 'display-before.txt' { Get-CimInstance Win32_VideoController | Format-List Name, PNPDeviceID, Status, DriverVersion, InstalledDisplayDrivers, CurrentHorizontalResolution, CurrentVerticalResolution, CurrentRefreshRate, VideoModeDescription }
  $spm = @(Get-SpmInterfaces | Where-Object { $_.Linked })
  if (-not @(Get-GpuInstances | Where-Object { $_.Present }).Count) { Add-Abort 'no GPU0' }
  if ($spm.Count -ne 1) { Add-Abort "$($spm.Count) enabled SPM0 MFG power interfaces, not 1" }
  "$(Get-GpuLine); SPM0 interfaces enabled: $($spm.Count)"
}
Step 'package in the bundle' {
  if (-not (Test-Path $pkg)) { Add-Abort "no $pkg"; return "missing $pkg" }
  $t = Get-Content $pkg -Raw
  Get-ChildItem (Split-Path $pkg) | Format-Table Name, Length -AutoSize | Out-File -Encoding utf8 (Join-Path $script:Out 'package.txt')
  "maliwddm DriverVer $([regex]::Match($t, '(?im)^\s*DriverVer\s*=\s*([^;\r\n]+)').Groups[1].Value.Trim())"
}
Step 'record before' { Save-Record 'before' }

if ($script:abort) {
  Write-Log "STOPPED before changing anything: $script:abort"
  Save-Logs 'stop'
  Close-Round "stopped: $script:abort"
  exit 2
}

# ---- malikm out ----
Step 'disable GPU0 (malikm stops, if it is bound)' {
  foreach ($d in @(Get-GpuInstances | Where-Object { $_.Present })) {
    & pnputil.exe /disable-device $d.InstanceId 2>&1 | Out-File -Encoding utf8 -Append (Join-Path $script:Out 'pnputil.txt')
  }
  Start-Sleep -Seconds 3
  Get-GpuLine
}
Step 'record after stop' { Save-Record 'stop' }
Step 'remove malikm from the store' {
  $r = Remove-OurDriver '^malikm\.inf$'
  if ($r -match '^still') { Add-Abort "malikm $r" }
  $r
}

# ---- keep MtkDisplay, then take it out ----
Step 'export MtkDisplay to C:\mali\keep\mtkdisplay' {
  if ($script:abort) { return 'not done' }
  $x = $script:disp[0]
  if (Test-Path $keepDir) { Remove-Item -Recurse -Force $keepDir }
  New-Item -ItemType Directory -Force $keepDir | Out-Null
  & pnputil.exe /export-driver $x.Oem $keepDir 2>&1 | Out-File -Encoding utf8 -Append (Join-Path $script:Out 'pnputil.txt')
  $inf = @(Get-ChildItem $keepDir -Recurse -Filter *.inf)
  if (-not $inf.Count -and $x.Folder -and (Test-Path $x.Folder)) {
    # pnputil could not: the driver store's folder as it is.
    Copy-Item -Recurse -Force (Join-Path $x.Folder '*') $keepDir
    $inf = @(Get-ChildItem $keepDir -Recurse -Filter *.inf)
  }
  # Complete: the INF, its catalog and every file it names that is in the
  # store's folder.
  $miss = @()
  if ($inf.Count -ne 1) { $miss += "$($inf.Count) INF files" }
  if ($inf.Count -ge 1) {
    $root = $inf[0].DirectoryName
    if ($x.CatalogFile -and -not (Test-Path (Join-Path $root $x.CatalogFile))) { $miss += $x.CatalogFile }
    if ($x.Folder -and (Test-Path $x.Folder)) {
      foreach ($f in @(Get-ChildItem $x.Folder -Recurse -File)) {
        $rel = $f.FullName.Substring($x.Folder.Length).TrimStart('\')
        if ($rel -match '\.(PNF)$') { continue }
        if (-not (Test-Path (Join-Path $root $rel))) { $miss += $rel }
      }
    }
  }
  $lines = @("oem=$($x.Oem)", "original=$($x.Original)", "DriverVer=$($x.DriverVer)", "CatalogFile=$($x.CatalogFile)",
             "ids=$($x.Ids)", "store=$($x.Folder)", "inf=$(if ($inf.Count) { $inf[0].FullName })",
             "exported=$(Get-Date -Format s)")
  $lines += Get-ChildItem $keepDir -Recurse -File | ForEach-Object { 'file={0} {1} {2}' -f $_.FullName.Substring($keepDir.Length + 1), $_.Length, (Get-FileHash $_.FullName -Algorithm SHA256).Hash }
  $lines | Out-File -Encoding utf8 (Join-Path $Keep 'mtkdisplay.txt')
  Copy-Item (Join-Path $Keep 'mtkdisplay.txt') (Join-Path $script:Out 'keep-mtkdisplay.txt')
  if ($miss.Count) { Add-Abort "the copy of MtkDisplay is not complete: $($miss -join ', ')"; return "INCOMPLETE: $($miss -join ', ')" }
  "$($x.Oem) $($x.Original) $($x.DriverVer) kept in $keepDir"
}

if ($script:abort) {
  # malikm may be gone already; MtkDisplay is untouched, so the display is as it was.
  Write-Log "STOPPED with MtkDisplay still installed: $script:abort"
  Save-Logs 'stop'
  Close-Round "stopped: $script:abort"
  exit 1
}

Step 'remove MtkDisplay from the store' {
  $x = $script:disp[0]
  Write-Log "  pnputil /delete-driver $($x.Oem) /uninstall /force"
  & pnputil.exe /delete-driver $x.Oem /uninstall /force 2>&1 | Out-File -Encoding utf8 -Append (Join-Path $script:Out 'pnputil.txt')
  $left = @(Get-OurDrivers | Where-Object { $_.Oem -eq $x.Oem })
  if ($left.Count) { Add-Abort "MtkDisplay $($x.Oem) is still in the store"; return "still there" }
  "removed $($x.Oem)"
}
Step 'DISP and the display after' {
  Start-Sleep -Seconds 3
  Save-Output 'disp-after-removal.txt' { Get-DeviceReport "$DispId\*" | Format-List }
  Save-Output 'display-after-removal.txt' { Get-CimInstance Win32_VideoController | Format-List Name, PNPDeviceID, Status, DriverVersion, CurrentHorizontalResolution, CurrentVerticalResolution }
  (@(Get-CimInstance Win32_VideoController | ForEach-Object { "$($_.Name) [$($_.Status)]" }) -join ', ')
}

if ($script:abort) {
  Write-Log "STOPPED: $script:abort. maliwddm is not installed; b-recover.ps1 puts MtkDisplay back."
  Save-Logs 'stop'
  Close-Round "stopped: $script:abort"
  exit 1
}

# ---- maliwddm in ----
Step 'UMD log on for the next boot (C:\mali\log)' { Start-UmdLog; 'on' }
Step 'install maliwddm (on probation, then GPU0 enabled)' {
  # GPU0 is still disabled from above, so the install does not start it:
  # the probation is set in the service key the install makes, before the
  # first start. Without it GPU0 stays disabled.
  $c = Add-Driver $pkg
  if (-not @(Get-OurDrivers | Where-Object { $_.Original -eq 'maliwddm.inf' }).Count) { $script:bad++; return "FAIL: maliwddm is not in the store (pnputil exit $c)" }
  $p = if ($Probation) { Set-Probation 'maliwddm' $Probation } else { 'no probation (-Probation 0)' }
  Write-Log "  $p"
  if ($p -match '^FAIL') { $script:bad++; return "pnputil exit $c; $p; GPU0 left disabled" }
  foreach ($d in @(Get-GpuInstances | Where-Object { $_.Present })) {
    & pnputil.exe /enable-device $d.InstanceId 2>&1 | Out-File -Encoding utf8 -Append (Join-Path $script:Out 'pnputil.txt')
  }
  "pnputil exit $c; $p"
}
Step 'GPU0 with maliwddm, before the reboot' {
  $l = Wait-Gpu 30
  Save-Output 'gpu0-after-install.txt' { Get-DeviceReport "$GpuId\*" | Format-List }
  Save-Output 'display-after-install.txt' { Get-CimInstance Win32_VideoController | Format-List Name, PNPDeviceID, Status, DriverVersion, CurrentHorizontalResolution, CurrentVerticalResolution }
  $l
}
Step 'record after install' { Save-Record 'install' }
Step 'maliwddm state for b-recover' {
  $w = @(Get-OurDrivers | Where-Object { $_.Original -eq 'maliwddm.inf' })
  $w | ForEach-Object { "maliwddm=$($_.Oem) $($_.DriverVer)" } | Out-File -Encoding utf8 -Append (Join-Path $Keep 'mtkdisplay.txt')
  ($w | ForEach-Object { $_.Oem }) -join ', '
}
Step 'driver packages at the end' { $d = @(Save-Drivers 'drivers-end.txt'); "$($d.Count) package(s)" }
Step 'events, setupapi' { Save-Logs 'B1'; 'saved' }

Close-Round $(if ($script:bad) { "$($script:bad) step(s) failed" } else { 'maliwddm installed; reboot, then b-check.ps1 (a dark screen: hold power to restart, see README.md)' })
if (-not $NoReboot -and -not $script:bad) {
  Write-Log 'rebooting in 20 s (shutdown /r); after it run b-check.ps1'
  & shutdown.exe /r /t 20 /c 'maliwddm round B: reboot' | Out-Null
}
exit $(if ($script:bad) { 1 } else { 0 })
