# a-malikm.ps1 - round A: malikm alone on GPU0, then the GPU's first jobs
# through Panfrost (the software-DLL path: libgallium_d3d10.dll loaded by
# each test, GALLIUM_DRIVER=panfrost, which talks to malikm).
#
#   powershell -ExecutionPolicy Bypass -File <bundle>\device-round\a-malikm.ps1 [-KeepInstalled] [-Force] [-Probation N]
#
# Steps, each logged to results\A-<time>\round.log before it runs:
#   checks     our driver packages in the store (none of mtkmali*.inf or
#              maliwddm.inf may be there), GPU0 and its ranges, SPM0
#   install    GPU0 disabled, malikm from <bundle>\malikm installed, put on
#              probation (Mt6789Probation = N, 3 unless -Probation says
#              otherwise; 0 for none), GPU0 enabled: its first start is
#              start 1 of N, and the start that would be N is refused
#   m3-test    m3test (malikm alone: GPU_ID, reset, MMU, one job), then the
#              triangle on softpipe, on Panfrost, on Panfrost with
#              PAN_MESA_DEBUG=sync, and present (a small window at the top
#              left corner turns red, green, blue, a second each)
#   m4-trace   the triangle's image, and pandecode's dump of every job chain
#   copytest, gsso, fl11test, indirecttest, emucheck (ARM64, x64, x86):
#              Panfrost with PAN_MESA_DEBUG=sync
#   stop       GPU0 disabled (the driver's stop and power-off run and are
#              recorded), malikm taken out of the store
#   collect    the probation's values deleted (the round came back); the
#              record, device state, events, setupapi, into one zip
#
# The Mesa tests are skipped when GPU0 did not start or m3test failed
# (-Force runs them anyway). -KeepInstalled leaves malikm installed and
# GPU0 running at the end instead of the stop step.
#
# Exit: 0 every step ran and passed; 1 a test failed; 2 a check stopped the
# round before anything was installed.
#
# SPDX-License-Identifier: GPL-2.0

param([switch]$KeepInstalled, [switch]$Force, [ValidateRange(0, 100)][int]$Probation = 3)

. (Join-Path $PSScriptRoot 'common.ps1')
Open-Round 'A' | Out-Null
$pkg = Join-Path $Bundle 'malikm\malikm.inf'
$mesa = Join-Path $ToolDir 'mesa'
$arm = Join-Path $ToolDir 'arm64'
$dll = Join-Path $mesa 'libgallium_d3d10.dll'
# Copies of test programs under other names, outside the round's folder.
$bin = Join-Path $Bundle 'results\bin'
$script:bad = 0
$script:info = 0
$script:up = $false
$script:gpuOk = $false
$script:triOk = $false

# ---- checks: nothing is installed when one fails ----
$script:abort = ''
Step 'driver packages in the store' {
  $d = @(Save-Drivers 'drivers-before.txt')
  $old = @($d | Where-Object { $_.Original -match '^mtkmali.*\.inf$' })
  $wddm = @($d | Where-Object { $_.Original -eq 'maliwddm.inf' })
  if ($old.Count) {
    Add-Abort "the old GPU packages are still in the store: $(($old | ForEach-Object { "$($_.Oem) $($_.Original)" }) -join ', ')"
  }
  if ($wddm.Count) {
    Add-Abort "maliwddm is installed ($(($wddm | ForEach-Object { $_.Oem }) -join ', ')): run b-recover.ps1 first"
  }
  if ($script:abort) { "STOP: $script:abort" } else { "$($d.Count) package(s), none in the way" }
}
Step 'GPU0 present' {
  Save-Output 'gpu0-before.txt' { Get-DeviceReport "$GpuId\*" | Format-List }
  Save-Output 'disp-before.txt' { Get-DeviceReport "$DispId\*" | Format-List }
  if (-not @(Get-GpuInstances | Where-Object { $_.Present }).Count) {
    Add-Abort "no $GpuId device: this firmware has no GPU0"
  }
  Get-GpuLine
}
Step 'GPU0 resources' {
  $m = Test-GpuResources
  if ($m) { Add-Abort "GPU0 lacks $m (firmware without the MT6789 GPU0 _CRS)" }
  if ($m) { "missing $m" } else { 'Mali and MFG_TOP present, or not readable before a driver starts' }
}
Step 'SPM0 MFG power interface' {
  $i = @(Get-SpmInterfaces)
  $on = @($i | Where-Object { $_.Linked })
  $i | Format-Table -AutoSize | Out-File -Encoding utf8 (Join-Path $script:Out 'spm0.txt')
  Save-Output 'spm0-device.txt' { foreach ($x in $i) { Get-DeviceReport $x.Device | Format-List } }
  if ($on.Count -ne 1) { Add-Abort "$($on.Count) enabled SPM0 MFG power interfaces, not 1 (MtkSpm not running?)" }
  "$($i.Count) registered, $($on.Count) enabled$(if ($on.Count) { ': ' + (($on | ForEach-Object { $_.Device }) -join ', ') })"
}
Step 'package in the bundle' {
  if (-not (Test-Path $pkg)) { Add-Abort "no $pkg"; return "missing $pkg" }
  $t = Get-Content $pkg -Raw
  $dv = [regex]::Match($t, '(?im)^\s*DriverVer\s*=\s*([^;\r\n]+)').Groups[1].Value.Trim()
  Get-ChildItem (Split-Path $pkg) | Format-Table Name, Length -AutoSize | Out-File -Encoding utf8 (Join-Path $script:Out 'package.txt')
  "malikm DriverVer $dv"
}
Step 'record before install' { Save-Record 'before' }

if ($script:abort) {
  Write-Log "STOPPED before installing anything: $script:abort"
  Save-Logs 'stop'
  Close-Round "stopped: $script:abort"
  exit 2
}

# ---- install ----
Step 'VC++ runtime for the ARM64 test programs' {
  if ((Test-Path "$env:windir\System32\vcruntime140.dll") -and (Test-Path "$env:windir\System32\msvcp140.dll")) { return 'already installed' }
  $vc = Join-Path $ToolDir 'vcredist\vc_redist.arm64.exe'
  if (-not (Test-Path $vc)) { return "not installed, and no $vc" }
  $p = Start-Process $vc -ArgumentList '/install', '/quiet', '/norestart' -Wait -PassThru
  "vc_redist exit $($p.ExitCode)"
}
Step 'remove an older malikm' { Remove-OurDriver '^malikm\.inf$' }
Step 'install malikm (GPU0 disabled, put on probation, enabled)' {
  # Disabled first, so that the install does not start it: the probation
  # is set in the service key the install makes, before the first start.
  foreach ($d in @(Get-GpuInstances | Where-Object { $_.Present })) {
    & pnputil.exe /disable-device $d.InstanceId 2>&1 | Out-File -Encoding utf8 -Append (Join-Path $script:Out 'pnputil.txt')
  }
  Write-Log "  $(Get-GpuLine)"
  $c = Add-Driver $pkg
  $p = if ($Probation) { Set-Probation 'malikm' $Probation } else { 'no probation (-Probation 0)' }
  Write-Log "  $p"
  if ($p -match '^FAIL') { $script:bad++; return "pnputil exit $c; $p; GPU0 left disabled" }
  foreach ($d in @(Get-GpuInstances | Where-Object { $_.Present })) {
    & pnputil.exe /enable-device $d.InstanceId 2>&1 | Out-File -Encoding utf8 -Append (Join-Path $script:Out 'pnputil.txt')
  }
  "pnputil exit $c; $p"
}
Step 'GPU0 started with malikm' {
  $l = Wait-Gpu 30
  $r = @(Get-DeviceReport "$GpuId\*" | Where-Object { $_.Present })
  $script:up = [bool]($r | Where-Object { $_.Status -eq 'OK' -and (Prop $_ 'Service') -eq 'malikm' })
  Save-Output 'gpu0-after-install.txt' { $r | Format-List }
  if (-not $script:up) { $script:bad++ }
  $l
}
Step 'GPU0 resources with the driver' { $m = Test-GpuResources; if ($m) { "missing $m" } else { 'ok' } }
# From here on a hang does not come back at every boot: malikm stays
# loaded now, but Windows does not load it again (problem code 32) until
# its service is set back to 3 (the INF's) or the package is installed
# again. The first start, above, is not covered by this.
Step 'malikm not loaded at the next boot (service Start 4)' {
  $k = 'HKLM:\SYSTEM\CurrentControlSet\Services\malikm'
  if (-not (Test-Path $k)) { return 'no malikm service' }
  Set-ItemProperty $k -Name Start -Value 4 -Type DWord
  "Start $(Get-RegValue $k 'Start')"
}
Step 'record after start' { Save-Record 'start' }
Step 'malikm registry values' { Save-Output 'malikm-registry.txt' { reg.exe query "HKLM\SYSTEM\CurrentControlSet\Services\malikm" /s }; 'saved' }

# ---- tests ----
# Info: printed for the record, not counted as a failure.
function Result([string]$Tag, $Code, [switch]$Info) {
  if ($Code -is [int] -and $Code -eq 0) { return "pass (exit 0)" }
  if ($Info) { $script:info++; return "not passed, for information (exit $(Format-Exit $Code))" }
  $script:bad++
  return "FAIL (exit $(Format-Exit $Code))"
}

# softpipe needs no GPU: it shows the test program and the DLL work here.
Step 'triangle, softpipe (no GPU)' {
  Result 'tri-softpipe' (Run-Tool 'tri-softpipe' (Join-Path $mesa 'triangle.exe') "`"$dll`"" @{ GALLIUM_DRIVER = 'softpipe' } -Timeout 120)
}

if ($script:up -or $Force) {
  Step 'm3-test: m3test (malikm alone, one job)' {
    $c = Run-Tool 'm3test' (Join-Path $arm 'm3test.exe') -Timeout 120
    $script:gpuOk = ($c -is [int] -and $c -eq 0)
    Result 'm3test' $c
  }
  Step 'record after m3test' { Save-Record 'm3test' }
} else {
  Skip 'm3-test: m3test (malikm alone, one job)' 'GPU0 did not start with malikm'
}

$pan = @{ GALLIUM_DRIVER = 'panfrost' }
$sync = @{ GALLIUM_DRIVER = 'panfrost'; PAN_MESA_DEBUG = 'sync' }
if ($script:gpuOk -or $Force) {
  Step 'm3-test: triangle, Panfrost' {
    Result 'tri-panfrost' (Run-Tool 'tri-panfrost' (Join-Path $mesa 'triangle.exe') "`"$dll`"" $pan -Timeout 120)
  }
  Step 'm3-test: triangle, Panfrost, PAN_MESA_DEBUG=sync' {
    $c = Run-Tool 'tri-sync' (Join-Path $mesa 'triangle.exe') "`"$dll`"" $sync -Timeout 120
    $script:triOk = ($c -is [int] -and $c -eq 0)
    Result 'tri-sync' $c
  }
  if (-not $script:triOk) {
    # m3-mesa.cmd's run: every malikm call the UMD makes, logged.
    Step 'm3-mesa: triangle, Panfrost, MALIKM_TRACE=1' {
      Result 'tri-trace' (Run-Tool 'tri-trace' (Join-Path $mesa 'triangle.exe') "`"$dll`"" @{ GALLIUM_DRIVER = 'panfrost'; MALIKM_TRACE = '1' } -Timeout 120)
    }
  }
  Step 'm3-test: present, Panfrost (top left corner: red, green, blue)' {
    # The GDI present path into a small window, each colour held a second,
    # for the person at the screen; the exit counts only for information.
    Write-Log '  watch the top left corner: a small window, red, then green, then blue'
    Result 'present' (Run-Tool 'present' (Join-Path $mesa 'present.exe') "`"$dll`" 1000" $pan -Timeout 60) -Info
  }
  Step 'record after m3-test' { Save-Record 'm3' }

  $trace = Join-Path $script:Out 'm4-trace'
  New-Item -ItemType Directory -Force $trace | Out-Null
  Step 'm4-trace: triangle image, Panfrost' {
    $c = Run-Tool 'm4-panfrost' (Join-Path $mesa 'triangle.exe') "`"$dll`"" $pan -Timeout 120 -WorkDir $trace
    if (Test-Path "$trace\triangle.ppm") { Move-Item -Force "$trace\triangle.ppm" "$trace\panfrost.ppm" }
    Result 'm4-panfrost' $c
  }
  Step 'm4-trace: triangle, PAN_MESA_DEBUG=trace (pandecode)' {
    $c = Run-Tool 'm4-trace' (Join-Path $mesa 'triangle.exe') "`"$dll`"" @{ GALLIUM_DRIVER = 'panfrost'; PAN_MESA_DEBUG = 'trace' } -Timeout 300 -WorkDir $trace
    if (Test-Path "$trace\triangle.ppm") { Move-Item -Force "$trace\triangle.ppm" "$trace\trace.ppm" }
    Result 'm4-trace' $c
  }
  Step 'm4-trace: triangle image, softpipe' {
    $c = Run-Tool 'm4-softpipe' (Join-Path $mesa 'triangle.exe') "`"$dll`"" @{ GALLIUM_DRIVER = 'softpipe' } -Timeout 120 -WorkDir $trace
    if (Test-Path "$trace\triangle.ppm") { Move-Item -Force "$trace\triangle.ppm" "$trace\softpipe.ppm" }
    Result 'm4-softpipe' $c
  }

  Step 'copytest, Panfrost' {
    Result 'copytest' (Run-Tool 'copytest' (Join-Path $mesa 'copytest.exe') "`"$dll`"" $sync -Timeout 180)
  }
  Step 'gsso, Panfrost (no geometry shaders expected)' {
    Result 'gsso' (Run-Tool 'gsso' (Join-Path $mesa 'gsso.exe') "`"$dll`" nogs" $sync -Timeout 300)
  }
  # fl11test and indirecttest as Chromium's GPU process (docs/CHROMIUM-VIDEO.md
  # C1): a copy named msedge.exe, --type=gpu-process, and the UMD told what
  # maliwddm would tell it (UmdReportFL11, a WDDM 1.3 KMD).
  $fl = @{ GALLIUM_DRIVER = 'panfrost'; PAN_MESA_DEBUG = 'sync'; D3D10UMD_UMDDDI = '101'; D3D10UMD_KMT_WDDM = '1300'; D3D10UMD_UMDFL11 = '1' }
  foreach ($t in 'fl11test', 'indirecttest') {
    $d = Join-Path $bin $t
    New-Item -ItemType Directory -Force $d | Out-Null
    if (Test-Path (Join-Path $arm "$t.exe")) { Copy-Item -Force (Join-Path $arm "$t.exe") (Join-Path $d 'msedge.exe') }
  }
  Step 'fl11test as msedge.exe --type=gpu-process, Panfrost' {
    Result 'fl11test' (Run-Tool 'fl11test' (Join-Path $bin 'fl11test\msedge.exe') "`"$dll`" --type=gpu-process" $fl -Timeout 180)
  }
  Step 'indirecttest as msedge.exe --type=gpu-process, Panfrost' {
    Result 'indirecttest' (Run-Tool 'indirecttest' (Join-Path $bin 'indirecttest\msedge.exe') "`"$dll`" --type=gpu-process" $fl -Timeout 180)
  }
  # Each architecture with its own build of the DLL: whether an x64
  # (emulated) and an x86 (WOW64) process reach malikm through Panfrost.
  foreach ($a in 'arm64', 'x64', 'x86') {
    $exe = Join-Path $ToolDir "$a\emucheck.exe"
    $adll = if ($a -eq 'arm64') { $dll } else { Join-Path $ToolDir "$a\libgallium_d3d10.dll" }
    Step "emucheck $a, Panfrost" {
      $c = Run-Tool "emucheck-$a" $exe "sw `"$adll`"" $sync -Timeout 120
      if ($a -eq 'arm64') { Result "emucheck-$a" $c } else { Result "emucheck-$a" $c -Info }
    }
  }
  Step 'record after the Mesa tests' { Save-Record 'mesa' }
} else {
  Skip 'Mesa tests (m3-test triangle, m4-trace, copytest, gsso, fl11test, indirecttest, emucheck)' 'm3test did not pass; -Force runs them'
}

# ---- stop, collect ----
if ($KeepInstalled) {
  Skip 'stop GPU0 and remove malikm' '-KeepInstalled'
  Step 'malikm loaded at boot again (service Start 3)' {
    $k = 'HKLM:\SYSTEM\CurrentControlSet\Services\malikm'
    if (Test-Path $k) { Set-ItemProperty $k -Name Start -Value 3 -Type DWord; "Start $(Get-RegValue $k 'Start')" } else { 'no malikm service' }
  }
} else {
  Step 'disable GPU0 (the driver stops and powers the GPU off)' {
    foreach ($d in @(Get-GpuInstances | Where-Object { $_.Present })) {
      & pnputil.exe /disable-device $d.InstanceId 2>&1 | Out-File -Encoding utf8 -Append (Join-Path $script:Out 'pnputil.txt')
    }
    Start-Sleep -Seconds 3
    Get-GpuLine
  }
  Step 'record after stop' { Save-Record 'stop' }
  Step 'remove malikm from the store' { Remove-OurDriver '^malikm\.inf$' }
  Step 'record after removal' { Save-Record 'removed' }
}
# The round came back to here: the starts it made are over.
Step 'malikm probation values deleted' { Clear-Probation 'malikm' }
Step 'device state' {
  Save-Output 'gpu0-end.txt' { Get-DeviceReport "$GpuId\*" | Format-List }
  Save-Output 'spm0-end.txt' { Get-SpmInterfaces | Format-Table -AutoSize }
  Get-GpuLine
}
Step 'driver packages at the end' { $d = @(Save-Drivers 'drivers-end.txt'); "$($d.Count) package(s)" }
Step 'events, setupapi, dumps' { Save-Logs 'A'; 'saved' }
Stop-UmdLog -Clean

$note = if ($script:bad) { "$($script:bad) step(s) failed" } else { 'every counted step passed' }
if ($script:info) { $note += ", $($script:info) for information only did not pass" }
Close-Round $note
exit $(if ($script:bad) { 1 } else { 0 })
