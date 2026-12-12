# b-check.ps1 - round B, after the reboot b-prepare.ps1 started: what
# maliwddm and dxgkrnl made of GPU0, then the WDDM checks.
#
#   powershell -ExecutionPolicy Bypass -File <bundle>\device-round\b-check.ps1 [-Force] [-NoPrompt]
#
# Steps, each logged to results\B2-<time>\round.log before it runs:
#   state      the boot (and an unexpected shutdown before it), GPU0 and
#              DISP with their problem codes, every display adapter, the
#              current mode, the monitor, dxdiag, the display class keys
#   record     Mt6789Record and maliwddm's trace values; the UMD's logs of
#              every process since the boot (dwm.exe, LogonUI.exe)
#   m5-wddm-check  m5test: one job through the D3DKMT calls alone; then
#              m5test wddm (the WDDM version the driver chose)
#   d3dprobe   what DXGI and D3D11 offer on each adapter
#   drawing    emucheck (ARM64, x64, x86), triangle, copytest, gsso,
#              fl11test and indirecttest as Chromium's GPU process, gltri
#              (OpenGL), vkprobe (Vulkan): all on the Mali adapter ("hw").
#              Skipped when m5test failed (-Force runs them).
#   the screen when GPU0 runs with maliwddm and a probation is set, it
#              asks whether the screen can be seen; Y deletes the
#              probation's values of both drivers (maliwddm drives the
#              panel). Otherwise they stay: after a refused start, GPU0 is
#              not running and b-recover.ps1 is next. -NoPrompt: not asked.
#   collect    the record again, events, setupapi, dumps, into one zip
#
# Exit: 0 every counted step passed; 1 one failed.
#
# SPDX-License-Identifier: GPL-2.0

param([switch]$Force, [switch]$NoPrompt)

. (Join-Path $PSScriptRoot 'common.ps1')
Open-Round 'B2' | Out-Null
$mesa = Join-Path $ToolDir 'mesa'
$arm = Join-Path $ToolDir 'arm64'
$bin = Join-Path $Bundle 'results\bin'
$script:bad = 0
$script:info = 0
$script:m5ok = $false
$classKey = 'HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}'

function Result([string]$Tag, $Code, [switch]$Info) {
  if ($Code -is [int] -and $Code -eq 0) { return "pass (exit 0)" }
  if ($Info) { $script:info++; return "not passed, for information (exit $(Format-Exit $Code))" }
  $script:bad++
  return "FAIL (exit $(Format-Exit $Code))"
}

# ---- state ----
Step 'the boot' {
  $os = Get-CimInstance Win32_OperatingSystem
  Save-Output 'boot-events.txt' {
    Get-WinEvent -FilterHashtable @{ LogName = 'System'; Id = 41, 6008, 1074, 1001, 12, 13 } -MaxEvents 30 -ErrorAction SilentlyContinue |
      Sort-Object TimeCreated | Format-List TimeCreated, Id, ProviderName, Message
  }
  $kp = @(Get-WinEvent -FilterHashtable @{ LogName = 'System'; Id = 41; StartTime = $os.LastBootUpTime.AddMinutes(-1) } -ErrorAction SilentlyContinue)
  "booted $($os.LastBootUpTime.ToString('yyyy-MM-dd HH:mm:ss'))$(if ($kp.Count) { ', after an unexpected shutdown (Kernel-Power 41)' })"
}
Step 'GPU0' {
  Save-Output 'gpu0.txt' { Get-DeviceReport "$GpuId\*" | Format-List }
  Get-GpuLine
}
Step 'DISP (MtkDisplay is out: no driver expected)' {
  $r = @(Get-DeviceReport "$DispId\*" | Where-Object { $_.Present })
  Save-Output 'disp.txt' { $r | Format-List }
  ($r | ForEach-Object { "$($_.InstanceId): $($_.Status), problem $(Prop $_ 'ProblemCode'), $(Prop $_ 'DriverInfPath')" }) -join '; '
}
Step 'display adapters' {
  Save-Output 'display-devices.txt' { Get-PnpDevice -Class Display -ErrorAction SilentlyContinue | ForEach-Object { Get-DeviceReport $_.InstanceId } | Format-List }
  $v = @(Get-CimInstance Win32_VideoController)
  Save-Output 'display-adapters.txt' {
    $v | Format-List Name, PNPDeviceID, Status, ConfigManagerErrorCode, DriverVersion, DriverDate, InstalledDisplayDrivers,
                     CurrentHorizontalResolution, CurrentVerticalResolution, CurrentBitsPerPixel, CurrentRefreshRate,
                     VideoModeDescription, AdapterRAM, VideoProcessor
  }
  ($v | ForEach-Object { "$($_.Name) [$($_.Status), error $($_.ConfigManagerErrorCode)] $($_.CurrentHorizontalResolution)x$($_.CurrentVerticalResolution)@$($_.CurrentRefreshRate)" }) -join '; '
}
Step 'monitor and modes' {
  Save-Output 'monitor.txt' {
    foreach ($c in 'WmiMonitorID', 'WmiMonitorBasicDisplayParams', 'WmiMonitorConnectionParams', 'WmiMonitorListedSupportedSourceModes') {
      "== $c"
      Get-CimInstance -Namespace root\wmi -ClassName $c -ErrorAction SilentlyContinue | Format-List *
    }
  }
  & reg.exe export 'HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers' (Join-Path $script:Out 'graphicsdrivers.reg') /y 2>&1 | Out-Null
  'saved'
}
Step 'display class keys (UMD names, settings)' {
  Save-Output 'display-class.txt' {
    Get-ChildItem "Registry::$classKey" -ErrorAction SilentlyContinue | Where-Object { $_.PSChildName -match '^\d{4}$' } | ForEach-Object {
      "== $($_.PSChildName)"
      Get-ItemProperty $_.PSPath | Select-Object * -ExcludeProperty PS* | Format-List
    }
  }
  'saved'
}
Step 'dxdiag' {
  $f = Join-Path $script:Out 'dxdiag.txt'
  $c = Run-Tool 'dxdiag' "$env:windir\System32\dxdiag.exe" "/whql:off /t `"$f`"" -Timeout 120
  $until = (Get-Date).AddSeconds(60)
  while (-not (Test-Path $f) -and (Get-Date) -lt $until) { Start-Sleep -Seconds 2 }
  if (Test-Path $f) { "written ($((Get-Item $f).Length) bytes)" } else { "no report (exit $(Format-Exit $c))" }
}

# ---- record ----
Step 'record after the boot' { Save-Record 'boot' }
Step 'UMD logs since the boot' {
  Save-UmdLog 'boot'
  $n = @(Get-ChildItem (Join-Path $script:Out 'boot-umd') -File -ErrorAction SilentlyContinue)
  "$($n.Count) file(s): $(($n | ForEach-Object { $_.Name }) -join ', ')"
}

# ---- m5-wddm-check ----
Step 'm5test (one job through D3DKMT alone)' {
  $c = Run-Tool 'm5test' (Join-Path $arm 'm5test.exe') -Timeout 120
  $script:m5ok = ($c -is [int] -and $c -eq 0)
  Result 'm5test' $c
}
Step 'm5test wddm (the WDDM version decision)' { Result 'm5test-wddm' (Run-Tool 'm5test-wddm' (Join-Path $arm 'm5test.exe') 'wddm' -Timeout 60) -Info }
Step 'record after m5test' { Save-Record 'm5test' }
Step 'd3dprobe (every adapter)' { Result 'd3dprobe' (Run-Tool 'd3dprobe' (Join-Path $arm 'd3dprobe.exe') -Timeout 180) -Info }

# ---- drawing on the Mali adapter ----
if ($script:m5ok -or $Force) {
  foreach ($a in 'arm64', 'x64', 'x86') {
    Step "emucheck $a hw (the UMD a $a process gets, one triangle)" {
      $c = Run-Tool "emucheck-$a" (Join-Path $ToolDir "$a\emucheck.exe") 'hw' -Timeout 120
      if ($a -eq 'x86') { Result "emucheck-$a" $c -Info } else { Result "emucheck-$a" $c }
    }
  }
  Step 'triangle hw' { Result 'triangle' (Run-Tool 'triangle' (Join-Path $mesa 'triangle.exe') 'hw' -Timeout 120) }
  Step 'copytest hw' { Result 'copytest' (Run-Tool 'copytest' (Join-Path $mesa 'copytest.exe') 'hw' -Timeout 180) }
  Step 'gsso hw (no geometry shaders expected)' { Result 'gsso' (Run-Tool 'gsso' (Join-Path $mesa 'gsso.exe') 'hw nogs' -Timeout 300) }
  foreach ($t in 'fl11test', 'indirecttest') {
    $d = Join-Path $bin $t
    New-Item -ItemType Directory -Force $d | Out-Null
    if (Test-Path (Join-Path $arm "$t.exe")) { Copy-Item -Force (Join-Path $arm "$t.exe") (Join-Path $d 'msedge.exe') }
  }
  Step 'fl11test hw as msedge.exe --type=gpu-process' {
    Result 'fl11test' (Run-Tool 'fl11test' (Join-Path $bin 'fl11test\msedge.exe') 'hw --type=gpu-process' -Timeout 180) -Info
  }
  Step 'indirecttest hw as msedge.exe --type=gpu-process' {
    Result 'indirecttest' (Run-Tool 'indirecttest' (Join-Path $bin 'indirecttest\msedge.exe') 'hw --type=gpu-process' -Timeout 180) -Info
  }
  Step 'gltri (OpenGL through the adapter''s ICD)' {
    Result 'gltri' (Run-Tool 'gltri' (Join-Path $arm 'gltri.exe') 'system' -Timeout 120) -Info
  }
  Step 'vkprobe (Vulkan, the ICD the adapter names)' {
    $icd = $null
    Get-ChildItem "Registry::$classKey" -ErrorAction SilentlyContinue | Where-Object { $_.PSChildName -match '^\d{4}$' } | ForEach-Object {
      $v = Get-RegValue $_.PSPath 'VulkanDriverName'
      if ($v -and -not $icd) { $icd = @($v)[0] }
    }
    $arg = 'loader'
    if ($icd) {
      # VulkanDriverName names the ICD's JSON; the DLL is beside it.
      $j = Get-Content $icd -Raw -ErrorAction SilentlyContinue | ConvertFrom-Json -ErrorAction SilentlyContinue
      $lib = Prop (Prop $j 'ICD') 'library_path'
      if ($lib) {
        $dllPath = if ([IO.Path]::IsPathRooted($lib)) { $lib } else { Join-Path (Split-Path $icd) $lib }
        if (Test-Path $dllPath) { $arg = "`"$dllPath`"" }
      }
    }
    Write-Log "  VulkanDriverName $icd"
    # As a program sees it (no PAN_I_WANT_A_BROKEN_VULKAN_DRIVER), with five
    # seconds of frames through the swap chain.
    Result 'vkprobe' (Run-Tool 'vkprobe' (Join-Path $arm 'vkprobe.exe') "$arg --as-app --window 5" -Timeout 180) -Info
    # The frame rate at the screen's size: through the D3D11 swap chain (its
    # .err names the swap chain it got), then through the CPU one.
    Result 'vkprobe-max' (Run-Tool 'vkprobe-max' (Join-Path $arm 'vkprobe.exe') "$arg --as-app --window 5 --maximized" -Timeout 180) -Info
    Result 'vkprobe-max-cpu' (Run-Tool 'vkprobe-max-cpu' (Join-Path $arm 'vkprobe.exe') "$arg --as-app --window 5 --maximized" -Vars @{ MESA_VK_WSI_DEBUG = 'nod3d11' } -Timeout 180) -Info
  }
  Step 'record after the drawing tests' { Save-Record 'tests' }
} else {
  Skip 'drawing tests (emucheck, triangle, copytest, gsso, fl11test, indirecttest, gltri, vkprobe)' 'm5test did not pass; -Force runs them'
}

# ---- collect ----
Step 'GPU0 at the end' { Save-Output 'gpu0-end.txt' { Get-DeviceReport "$GpuId\*" | Format-List }; Get-GpuLine }

# ---- the screen, and the probation ----
# "If the screen can be seen, Y" in Korean, from its code points so that
# the file stays ASCII for Windows PowerShell 5.1.
$seen = -join [char[]](0xD654, 0xBA74, 0xC774, 0x20, 0xBCF4, 0xC774, 0xBA74, 0x20, 0x59)
Step 'the screen and the probation' {
  $state = @('malikm', 'maliwddm' | ForEach-Object { $p = Get-Probation $_; if ($p) { "${_} $p" } })
  if (-not $state.Count) { return 'no probation set' }
  $on = @(Get-DeviceReport "$GpuId\*" | Where-Object { $_.Present -and $_.Status -eq 'OK' -and (Prop $_ 'Service') -eq 'maliwddm' })
  if (-not $on.Count) { return "kept, not asked: GPU0 is not running with maliwddm (b-recover.ps1 is next); $($state -join '; ')" }
  if ($NoPrompt -or [Console]::IsInputRedirected) { return "kept, not asked (-NoPrompt); $($state -join '; ')" }
  Write-Log '  asking whether the screen can be seen'
  $a = "$(Read-Host $seen)"
  Write-Log "  answer: '$a'"
  if ($a -notmatch '^\s*[Yy]') { return "kept (answer '$a'); $($state -join '; ')" }
  $r = @('malikm', 'maliwddm' | ForEach-Object { Clear-Probation $_ })
  if (@($r | Where-Object { $_ -match '^FAIL' }).Count) { $script:bad++ }
  "screen seen: $($r -join '; ')"
}
Step 'driver packages' { $d = @(Save-Drivers 'drivers.txt'); "$($d.Count) package(s)" }
Step 'events since the boot, setupapi, dumps' { Save-Logs 'B2' (Get-CimInstance Win32_OperatingSystem).LastBootUpTime.AddMinutes(-1); 'saved' }
# dwm.exe keeps its log open until the next boot; new processes stop logging.
Stop-UmdLog

$note = if ($script:bad) { "$($script:bad) step(s) failed" } else { 'every counted step passed' }
if ($script:info) { $note += ", $($script:info) for information only did not pass" }
Close-Round $note
exit $(if ($script:bad) { 1 } else { 0 })
