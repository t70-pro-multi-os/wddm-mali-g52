# common.ps1 - what the device-round scripts share. Dot-sourced by them, not
# run on its own. Windows PowerShell 5.1 or PowerShell 7 with Windows administrator consent.
#
# The bundle the scripts run from (README.md here):
#   <bundle>\device-round\   these scripts
#   <bundle>\malikm\         the signed malikm package
#   <bundle>\tools\          the test programs
#   <bundle>\results\        made here: one folder per run, and its zip
#
# SPDX-License-Identifier: GPL-2.0

Set-StrictMode -Version 2
$ErrorActionPreference = 'Continue'
$ProgressPreference = 'SilentlyContinue'

$Bundle = Split-Path $PSScriptRoot -Parent
$ToolDir = Join-Path $Bundle 'tools'
$GpuId = 'ACPI\HANA678E'       # GPU0: maliwddm, malikm or Mu-Silicium's MtkDisplay
# SPM0's MFG power interface (drivers/common/MfgPowerInterface.h).
$SpmInterface = '{50e6e1fd-4b2c-4ffc-ae53-518e156830d5}'
# The UMD writes <exe>-<pid>.txt here while the folder exists and has no
# file named "off" in it (mesa-patches/0021, 0048).
$UmdLog = 'C:\mali\log'

$script:Out = $null
$script:LogPath = $null
$script:Steps = New-Object System.Collections.ArrayList
$script:StepNo = 0
$script:LastResult = ''
$script:Started = Get-Date
# The start guard's verdict on the newest record read (Save-Record), for
# the summary.
$script:GuardLines = @()
$script:GuardState = ''

. (Join-Path $PSScriptRoot 'guard.ps1')

function Test-Admin {
  $p = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
  return $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

# One line to the console and to round.log. The file is opened, written
# through and closed for every line, so a hang leaves every line before it
# on the disk.
function Write-Log([string]$Text) {
  $line = '{0:HH:mm:ss.fff} {1}' -f (Get-Date), $Text
  Write-Host $line
  if (-not $script:LogPath) { return }
  $fs = New-Object IO.FileStream($script:LogPath, [IO.FileMode]::Append, [IO.FileAccess]::Write,
                                 [IO.FileShare]::ReadWrite, 4096, [IO.FileOptions]::WriteThrough)
  try {
    $b = [Text.Encoding]::UTF8.GetBytes($line + "`r`n")
    $fs.Write($b, 0, $b.Length)
    $fs.Flush($true)
  } finally { $fs.Close() }
}

function Request-RoundAdmin([string]$Name, [System.Collections.IDictionary]$Options) {
  if (Test-Admin) { return }
  if ($Options['Relaunched']) { throw 'The Windows administrator token is missing.' }
  $scripts = @{ A='a-malikm.ps1'; B='b-check.ps1'; R='b-recover.ps1' }
  $file = Join-Path $PSScriptRoot $scripts[$Name]
  $line = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -Relaunched' -f $file
  foreach ($flag in 'KeepInstalled','Force','NoPrompt','NoReboot') {
    if ($Options[$flag]) { $line += " -$flag" }
  }
  if ($Options.Keys -contains 'Probation') { $line += ' -Probation ' + [int]$Options['Probation'] }
  $exe = Join-Path $PSHOME 'powershell.exe'
  if ($PSVersionTable.PSEdition -eq 'Core') { $exe = Join-Path $PSHOME 'pwsh.exe' }
  try {
    $child = Start-Process -FilePath $exe -ArgumentList $line -Verb RunAs -WorkingDirectory (Get-Location).ProviderPath -Wait -PassThru -ErrorAction Stop
    if ($null -eq $child.ExitCode) { throw 'No exit code from the device round.' }
    exit $child.ExitCode
  } catch {
    $e = $_.Exception
    while ($e.InnerException) { $e = $e.InnerException }
    if ($e -is [ComponentModel.Win32Exception] -and $e.NativeErrorCode -eq 1223) { exit 1223 }
    throw
  }
}

function Open-Round([string]$Name, [System.Collections.IDictionary]$Options) {
  Request-RoundAdmin $Name $Options
  $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
  $script:Out = Join-Path $Bundle "results\$Name-$stamp"
  New-Item -ItemType Directory -Force $script:Out | Out-Null
  $script:LogPath = Join-Path $script:Out 'round.log'
  $script:Started = Get-Date
  $os = Get-CimInstance Win32_OperatingSystem
  Write-Log "${Name}: bundle $Bundle, results $($script:Out)"
  Write-Log ("Windows {0} build {1}, booted {2:yyyy-MM-dd HH:mm:ss}, PowerShell {3}" -f
             $os.Caption, $os.BuildNumber, $os.LastBootUpTime, $PSVersionTable.PSVersion)
  return $script:Out
}

# Runs one step: its name is on the disk before it starts, and its result
# and time after. The body's last output is the step's result, kept in
# $script:LastResult.
function Step([string]$Name, [scriptblock]$Body) {
  $script:StepNo++
  $id = '{0:D2}' -f $script:StepNo
  Write-Log "STEP $id begin: $Name"
  $sw = [Diagnostics.Stopwatch]::StartNew()
  $result = ''
  try {
    $r = @(& $Body)
    if ($r.Count) { $result = "$($r[-1])" }
  } catch {
    $result = "error: $($_.Exception.Message)"
  }
  $s = [int]$sw.Elapsed.TotalSeconds
  Write-Log "STEP $id end ($s s): $Name -> $result"
  [void]$script:Steps.Add([pscustomobject]@{ Step = $id; Name = $Name; Result = $result; Seconds = $s })
  $script:LastResult = $result
}

# A reason to stop. The checks all run and every reason is kept, so a round
# that stops names everything that was wrong, not only the last thing.
function Add-Abort([string]$Why) {
  if ($script:abort) { $script:abort = "$($script:abort); $Why" } else { $script:abort = $Why }
  Write-Log "  stop: $Why"
}

function Skip([string]$Name, [string]$Why) {
  $script:StepNo++
  $id = '{0:D2}' -f $script:StepNo
  Write-Log "STEP $id skipped: $Name ($Why)"
  [void]$script:Steps.Add([pscustomobject]@{ Step = $id; Name = $Name; Result = "skipped: $Why"; Seconds = 0 })
}

# A command's output into a file in the results.
function Save-Output([string]$File, [scriptblock]$Body) {
  $path = Join-Path $script:Out $File
  try { & $Body 2>&1 | Out-File -Encoding utf8 -Width 400 $path } catch { "error: $($_.Exception.Message)" | Out-File -Encoding utf8 -Append $path }
}

function Format-Exit($Code) {
  if ($Code -is [int] -and $Code -lt 0) { return ('{0} (0x{1:X8})' -f $Code, $Code) }
  return "$Code"
}

# A registry value, or $null when the key or the value is not there ('' is
# the key's default value). Get-ItemProperty fails on a missing value under
# Set-StrictMode instead.
function Get-RegValue([string]$Path, [string]$Name) {
  $k = Get-Item -LiteralPath $Path -ErrorAction SilentlyContinue
  if ($k) { return $k.GetValue($Name) }
  return $null
}

function Prop($Object, [string]$Name) {
  if ($Object -eq $null) { return $null }
  $p = $Object.PSObject.Properties[$Name]
  if ($p) { return $p.Value }
  return $null
}

# The UMD logs from now on. Files are never deleted while processes may
# still write them (the UMD opens them with FILE_SHARE_DELETE: a deleted
# log of dwm.exe would be lost).
function Start-UmdLog {
  New-Item -ItemType Directory -Force $UmdLog | Out-Null
  Remove-Item -Force (Join-Path $UmdLog 'off') -ErrorAction SilentlyContinue
}

# The UMD logs made since Since, into <tag>-umd\.
function Save-UmdLog([string]$Tag, [datetime]$Since = [datetime]::MinValue) {
  $f = @(Get-ChildItem $UmdLog -File -ErrorAction SilentlyContinue |
         Where-Object { $_.Name -ne 'off' -and $_.CreationTime -ge $Since })
  if (-not $f.Count) { return }
  $d = Join-Path $script:Out "$Tag-umd"
  New-Item -ItemType Directory -Force $d | Out-Null
  foreach ($x in $f) { Copy-Item $x.FullName $d -ErrorAction SilentlyContinue }
}

# Every UMD log into umd-log\, then no new process logs ("off"). Clean:
# also delete the logs (only when no process of the round is left).
function Stop-UmdLog([switch]$Clean) {
  if (-not (Test-Path $UmdLog)) { return }
  Save-UmdLog 'all'
  New-Item -ItemType File -Force (Join-Path $UmdLog 'off') | Out-Null
  if ($Clean) {
    Get-ChildItem $UmdLog -File | Where-Object { $_.Name -ne 'off' } | Remove-Item -Force -ErrorAction SilentlyContinue
  }
}

# Runs a test program with a time limit: stdout and stderr to <tag>.out and
# <tag>.err, the UMD's logs to <tag>-umd\. Vars: environment variables for
# this run alone ($null removes one). Returns the exit code, 'hang' or 'missing'.
function Run-Tool {
  param([string]$Tag, [string]$Exe, [string]$Arguments = '', [hashtable]$Vars = @{},
        [int]$Timeout = 180, [string]$WorkDir = '')
  if (-not (Test-Path $Exe)) { Write-Log "  ${Tag}: $Exe is not in the bundle"; return 'missing' }
  if (-not $WorkDir) { $WorkDir = $script:Out }
  Start-UmdLog
  $t0 = (Get-Date).AddSeconds(-1)
  $saved = @{}
  foreach ($k in $Vars.Keys) {
    $saved[$k] = [Environment]::GetEnvironmentVariable($k, 'Process')
    [Environment]::SetEnvironmentVariable($k, $Vars[$k], 'Process')
  }
  $envText = ($Vars.Keys | Sort-Object | ForEach-Object { "$_=$($Vars[$_])" }) -join ' '
  Write-Log "  run ${Tag}: $envText $Exe $Arguments"
  $code = $null
  try {
    $a = @{ FilePath = $Exe; WorkingDirectory = $WorkDir; NoNewWindow = $true; PassThru = $true
            RedirectStandardOutput = (Join-Path $script:Out "$Tag.out")
            RedirectStandardError = (Join-Path $script:Out "$Tag.err") }
    if ($Arguments) { $a.ArgumentList = $Arguments }
    $p = Start-Process @a
    $null = $p.Handle          # without it ExitCode can read as empty
    if (-not $p.WaitForExit($Timeout * 1000)) {
      Write-Log "  ${Tag}: still running after $Timeout s, stopped"
      Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
      $code = 'hang'
    } else {
      $p.WaitForExit()
      $code = $p.ExitCode
    }
  } catch {
    $code = "error: $($_.Exception.Message)"
  } finally {
    foreach ($k in $saved.Keys) { [Environment]::SetEnvironmentVariable($k, $saved[$k], 'Process') }
  }
  Save-UmdLog $Tag $t0
  Write-Log "  ${Tag}: exit $(Format-Exit $code)"
  return $code
}

# ---- devices ----

# GPU0's instances (normally one, ACPI\HANA678E\0), present or not.
function Get-GpuInstances {
  return @(Get-PnpDevice -InstanceId "$GpuId\*" -ErrorAction SilentlyContinue)
}

function Get-DeviceReport([string]$Pattern) {
  $keys = 'DEVPKEY_Device_ProblemCode', 'DEVPKEY_Device_ProblemStatus', 'DEVPKEY_Device_DevNodeStatus',
          'DEVPKEY_Device_DriverInfPath', 'DEVPKEY_Device_DriverVersion', 'DEVPKEY_Device_DriverDate',
          'DEVPKEY_Device_DriverProvider', 'DEVPKEY_Device_Service', 'DEVPKEY_Device_HardwareIds',
          'DEVPKEY_Device_Class', 'DEVPKEY_Device_FriendlyName', 'DEVPKEY_Device_DeviceDesc'
  foreach ($d in @(Get-PnpDevice -InstanceId $Pattern -ErrorAction SilentlyContinue)) {
    $o = [ordered]@{ InstanceId = $d.InstanceId; Present = $d.Present; Status = "$($d.Status)" }
    foreach ($p in @(Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName $keys -ErrorAction SilentlyContinue)) {
      $v = $p.Data
      if ($p.KeyName -eq 'DEVPKEY_Device_ProblemStatus' -and $v -ne $null) { $v = '0x{0:X8}' -f [uint32]([int64]$v -band 4294967295) }
      if ($p.KeyName -eq 'DEVPKEY_Device_DevNodeStatus' -and $v -ne $null) { $v = '0x{0:X8}' -f [uint32]$v }
      if ($v -is [array]) { $v = $v -join ', ' }
      $o[$p.KeyName -replace '^DEVPKEY_Device_', ''] = $v
    }
    [pscustomobject]$o
  }
}

# Status and problem code of GPU0, in one line for the log.
function Get-GpuLine {
  $r = @(Get-DeviceReport "$GpuId\*" | Where-Object { $_.Present })
  if (-not $r.Count) { return 'GPU0 not present' }
  return ($r | ForEach-Object {
    $inf = Prop $_ 'DriverInfPath'
    if (-not $inf) { $inf = 'no driver' }
    "$($_.InstanceId): $($_.Status), problem $(Prop $_ 'ProblemCode'), status $(Prop $_ 'ProblemStatus'), $inf $(Prop $_ 'Service')"
  }) -join '; '
}

# pnputil /disable-device or /enable-device on GPU0.
function Switch-Gpu([ValidateSet('disable', 'enable')][string]$To) {
  foreach ($d in @(Get-GpuInstances | Where-Object { $_.Present })) {
    & pnputil.exe "/$To-device" $d.InstanceId 2>&1 | Out-File -Encoding utf8 -Append (Join-Path $script:Out 'pnputil.txt')
  }
}

# Waits until GPU0 has started or reports a problem, up to Seconds.
function Wait-Gpu([int]$Seconds = 30) {
  $until = (Get-Date).AddSeconds($Seconds)
  do {
    $d = @(Get-GpuInstances | Where-Object { $_.Present })
    if ($d.Count -and ($d | Where-Object { $_.Status -eq 'OK' -or $_.Status -eq 'Error' })) { break }
    Start-Sleep -Seconds 1
  } while ((Get-Date) -lt $until)
  return (Get-GpuLine)
}

# The memory ranges and interrupts Windows gave GPU0 (needs a started
# driver), else the ones ACPI reported (LogConf\BootConfig).
function Get-GpuResources {
  $out = New-Object System.Collections.ArrayList
  foreach ($d in @(Get-GpuInstances | Where-Object { $_.Present })) {
    $alloc = @(Get-CimInstance Win32_PnPAllocatedResource -ErrorAction SilentlyContinue |
               Where-Object { $_.Dependent.DeviceID -eq $d.InstanceId })
    foreach ($a in $alloc) {
      $r = $a.Antecedent
      $cls = $r.CimSystemProperties.ClassName
      if ($cls -eq 'Win32_DeviceMemoryAddress') {
        $m = Get-CimInstance Win32_DeviceMemoryAddress -ErrorAction SilentlyContinue |
             Where-Object { $_.StartingAddress -eq $r.StartingAddress } | Select-Object -First 1
        if ($m) { [void]$out.Add([pscustomobject]@{ From = 'allocated'; Kind = 'memory'; Start = [uint64]$m.StartingAddress
                                                    Length = [uint64]$m.EndingAddress - [uint64]$m.StartingAddress + 1 }) }
      } elseif ($cls -eq 'Win32_IRQResource') {
        [void]$out.Add([pscustomobject]@{ From = 'allocated'; Kind = 'interrupt'; Start = [uint64]$r.IRQNumber; Length = 0 })
      }
    }
    if ($out.Count) { continue }
    $key = "Registry::HKLM\SYSTEM\CurrentControlSet\Enum\$($d.InstanceId)\LogConf"
    $bc = Get-RegValue $key 'BootConfig'
    if (-not $bc) { continue }
    # CM_RESOURCE_LIST, one full descriptor: Count, InterfaceType, BusNumber,
    # Version, Revision, Count, then the partial descriptors (20 bytes each
    # on a 64-bit Windows).
    $n = [BitConverter]::ToUInt32($bc, 16)
    if ($n -eq 0) { continue }
    $size = [int](($bc.Length - 20) / $n)
    for ($i = 0; $i -lt $n; $i++) {
      $o = 20 + $i * $size
      $type = $bc[$o]
      if ($type -eq 3) {
        [void]$out.Add([pscustomobject]@{ From = 'BootConfig'; Kind = 'memory'; Start = [BitConverter]::ToUInt64($bc, $o + 4)
                                          Length = [uint64][BitConverter]::ToUInt32($bc, $o + 12) })
      } elseif ($type -eq 2) {
        [void]$out.Add([pscustomobject]@{ From = 'BootConfig'; Kind = 'interrupt'; Start = [uint64][BitConverter]::ToUInt32($bc, $o + 8); Length = 0 })
      } else {
        [void]$out.Add([pscustomobject]@{ From = 'BootConfig'; Kind = "type $type"; Start = 0; Length = 0 })
      }
    }
  }
  return $out
}

# GPU0's ranges (docs/MT6789.md, "GPU0 in ACPI"): malikm needs the first two,
# maliwddm all of them (MT_HAVE_DISPLAY_ALL, drivers/common/mt6789.h).
$GpuNeeds = @(
  @{ Name = 'Mali'; Start = 0x13000000; Length = 0x4000; Display = $false },
  @{ Name = 'MFG_TOP'; Start = 0x13FBF000; Length = 0x1000; Display = $false },
  @{ Name = 'MMSYS'; Start = 0x14000000; Length = 0x1000; Display = $true },
  @{ Name = 'OVL0'; Start = 0x14005000; Length = 0x2000; Display = $true },
  @{ Name = 'RDMA0'; Start = 0x14007000; Length = 0x1000; Display = $true },
  @{ Name = 'COLOR0 to DITHER0'; Start = 0x14009000; Length = 0x7000; Display = $true },
  @{ Name = 'DSI0'; Start = 0x14013000; Length = 0x1000; Display = $true },
  @{ Name = 'DISP_PWM0'; Start = 0x1100E000; Length = 0x1000; Display = $true })

# Writes gpu0-resources.txt; returns the names of the ranges the driver needs
# and GPU0 has not ('' when none). Display: maliwddm's needs, else malikm's.
# An empty list (no BootConfig, no driver) is reported, not failed.
function Test-GpuResources([switch]$Display) {
  $res = @(Get-GpuResources)
  $lines = @($res | ForEach-Object { '{0,-10} {1,-9} 0x{2:X8} 0x{3:X}' -f $_.From, $_.Kind, $_.Start, $_.Length })
  $missing = @()
  if ($res.Count) {
    foreach ($n in $GpuNeeds) {
      $hit = $res | Where-Object { $_.Kind -eq 'memory' -and $_.Start -eq $n.Start -and $_.Length -ge $n.Length }
      $lines += '{0,-17} 0x{1:X8} 0x{2:X}: {3}' -f $n.Name, $n.Start, $n.Length, $(if ($hit) { 'present' } else { 'MISSING' })
      if (-not $hit -and ($Display -or -not $n.Display)) { $missing += $n.Name }
    }
    $irq = @($res | Where-Object { $_.Kind -eq 'interrupt' } | ForEach-Object { $_.Start })
    $lines += "interrupts: $($irq -join ', ') (the firmware gives GSIV 428, 429, 430)"
  } else {
    $lines += 'no resources readable (no driver started and no LogConf\BootConfig)'
  }
  $lines | Out-File -Encoding utf8 (Join-Path $script:Out 'gpu0-resources.txt')
  foreach ($l in $lines) { Write-Log "  $l" }
  return ($missing -join ', ')
}

# SPM0's interface instances and whether each is enabled (Linked).
function Get-SpmInterfaces {
  $base = "Registry::HKLM\SYSTEM\CurrentControlSet\Control\DeviceClasses\$SpmInterface"
  foreach ($k in @(Get-ChildItem -LiteralPath $base -ErrorAction SilentlyContinue)) {
    $inst = Get-RegValue $k.PSPath 'DeviceInstance'
    foreach ($s in @(Get-ChildItem -LiteralPath $k.PSPath -ErrorAction SilentlyContinue)) {
      $linked = Get-RegValue "$($s.PSPath)\Control" 'Linked'
      [pscustomobject]@{ Device = $inst; Linked = ($linked -eq 1) }
    }
  }
}

# ---- driver packages ----

# Every third-party driver package that is ours or binds GPU0: oemN, its
# original name, DriverVer, CatalogFile, class, the ACPI IDs it lists and its
# folder in the driver store. Read from the registry and the INF files, so the
# language of Windows does not matter.
function Get-DriverInfo([IO.FileInfo]$f) {
  $store = Join-Path $env:windir 'System32\DriverStore\FileRepository'
  $text = Get-Content -LiteralPath $f.FullName -Raw -ErrorAction SilentlyContinue
  if (-not $text) { return }
  $pkg = $null
  $db = "Registry::HKLM\SYSTEM\DriverDatabase\DriverInfFiles\$($f.Name)"
  $ids = Get-RegValue $db ''
  $active = Get-RegValue $db 'Active'
  if ($active) { $pkg = $active } elseif ($ids) { $pkg = @($ids)[-1] }
  $hw = @([regex]::Matches($text, '(?i)ACPI\\[A-Z0-9_&]+') | ForEach-Object { $_.Value.ToUpper() } | Sort-Object -Unique)
  $dv = [regex]::Match($text, '(?im)^\s*DriverVer\s*=\s*([^;\r\n]+)').Groups[1].Value.Trim()
  $cat = [regex]::Match($text, '(?im)^\s*CatalogFile(\.[A-Za-z0-9]+)?\s*=\s*([^;\r\n]+)').Groups[2].Value.Trim()
  $cls = [regex]::Match($text, '(?im)^\s*Class\s*=\s*([^;\r\n]+)').Groups[1].Value.Trim()
  # A package is <original name>_<architecture>_<hash>; ours name their
  # catalogs after the INF.
  $orig = if ($pkg) { $pkg -replace '_(arm64|amd64|x86|arm|ia64)_[0-9a-f]+$', '' } else { $cat -replace '\.cat$', '.inf' }
  [pscustomobject]@{
    Oem = $f.Name; Original = $orig; DriverVer = $dv; CatalogFile = $cat; Class = $cls
    Ids = ($hw -join ' '); Folder = $(if ($pkg) { Join-Path $store $pkg } else { '' })
  }
}

# The INF (oemN.inf) the devices matching Pattern are installed with.
function Get-BoundInf([string]$Pattern) {
  return @(Get-DeviceReport $Pattern | Where-Object { $_.Present } | ForEach-Object { Prop $_ 'DriverInfPath' } |
           Where-Object { $_ -match '^oem\d+\.inf$' } | Sort-Object -Unique)
}

function Get-OurDrivers {
  $names = '^(mtkmali.*|malikm|maliwddm|malivop|mtkdisplay.*)\.inf$'
  $bound = @(Get-BoundInf "$GpuId\*")
  foreach ($f in @(Get-ChildItem (Join-Path $env:windir 'INF\oem*.inf') -ErrorAction SilentlyContinue)) {
    $x = Get-DriverInfo $f
    if (-not $x) { continue }
    $ours = $x.Original -match $names -or $bound -contains $f.Name -or ($x.Ids -split ' ') -contains $GpuId
    if ($ours) { $x }
  }
}

function Save-Drivers([string]$File) {
  $d = @(Get-OurDrivers)
  Save-Output $File { if ($d.Count) { $d | Format-List } else { 'none' } }
  foreach ($x in $d) { Write-Log "  $($x.Oem) $($x.Original) DriverVer $($x.DriverVer), CatalogFile $($x.CatalogFile), $($x.Ids)" }
  if (-not $d.Count) { Write-Log '  no driver package of ours, and none for GPU0' }
  return $d
}

# pnputil /delete-driver for each package whose original name matches.
function Remove-OurDriver([string]$Pattern) {
  $done = @()
  foreach ($x in @(Get-OurDrivers | Where-Object { $_.Original -match $Pattern })) {
    Write-Log "  pnputil /delete-driver $($x.Oem) /uninstall /force ($($x.Original) $($x.DriverVer))"
    $o = & pnputil.exe /delete-driver $x.Oem /uninstall /force 2>&1
    $o | Out-File -Encoding utf8 -Append (Join-Path $script:Out 'pnputil.txt')
    Write-Log "  exit $LASTEXITCODE"
    $done += "$($x.Oem) $($x.Original)"
  }
  $left = @(Get-OurDrivers | Where-Object { $_.Original -match $Pattern })
  if ($left.Count) { return "still in the store: $(($left | ForEach-Object { $_.Oem }) -join ', ')" }
  if ($done.Count) { return "removed $($done -join ', ')" }
  return 'none was installed'
}

function Add-Driver([string]$Inf) {
  Write-Log "  pnputil /add-driver $Inf /install"
  $o = & pnputil.exe /add-driver $Inf /install 2>&1
  $code = $LASTEXITCODE
  $o | Out-File -Encoding utf8 -Append (Join-Path $script:Out 'pnputil.txt')
  # 3010: installed, a reboot is needed to finish.
  Write-Log "  exit $code"
  return $code
}

# ---- the record ----

# Mt6789Record (docs/MT6789-RECORD.md) as the raw value (record-<tag>.bin)
# and a reg export of the whole Device Parameters key (record-<tag>.reg),
# which also holds maliwddm's trace values. Decode on any computer with
# tools/mt6789-record.py.
function Save-Record([string]$Tag) {
  $got = @()
  $guard = @()
  $states = @()
  $i = 0
  foreach ($d in @(Get-GpuInstances)) {
    $sfx = if ($i) { "-$i" } else { '' }
    $i++
    $key = "HKLM\SYSTEM\CurrentControlSet\Enum\$($d.InstanceId)\Device Parameters"
    $v = Get-RegValue "Registry::$key" 'Mt6789Record'
    if (Test-Path -LiteralPath "Registry::$key") {
      & reg.exe export $key (Join-Path $script:Out "record-$Tag$sfx.reg") /y 2>&1 | Out-Null
    }
    $who = if ($i -gt 1) { "$($d.InstanceId): " } else { '' }
    if ($v) {
      [IO.File]::WriteAllBytes((Join-Path $script:Out "record-$Tag$sfx.bin"), [byte[]]$v)
      $g = @(Get-GuardLines ([byte[]]$v))
      $next = [BitConverter]::ToUInt32([byte[]]$v, 12)
      $sess = [BitConverter]::ToUInt32([byte[]]$v, 16)
      $verdict = if ($g.Count) { "; $($g[0])" } else { '' }
      $got += "$($d.InstanceId): $($v.Length) bytes, $next entries, $sess starts$verdict"
    } else {
      $g = @(Get-GuardLines $null)
      $got += "$($d.InstanceId): no Mt6789Record"
    }
    $guard += $g | ForEach-Object { "$who$_" }
    $state = Get-GuardState $d.InstanceId
    if ($state) { $states += "$who$state" }
  }
  if (-not $got.Count) { return 'no GPU0 instance' }
  foreach ($l in $guard) { Write-Log "  $l" }
  if ($states.Count) { Write-Log "  guard values: $($states -join '; ')" }
  $script:GuardLines = $guard
  $script:GuardState = $states -join '; '
  return ($got -join '; ')
}

# mtkvcu's record (docs/MT6789-VIDEO.md section 5): the same layout in
# VCU0's Device Parameters key, saved once as the round closes, as
# vcu-record.bin and vcu-record.reg. Nothing when there is no VCU0.
function Save-VideoRecord {
  $i = 0
  foreach ($d in @(Get-PnpDevice -InstanceId 'ACPI\HANA67C8\*' -ErrorAction SilentlyContinue)) {
    $sfx = if ($i) { "-$i" } else { '' }
    $i++
    try {
      $key = "HKLM\SYSTEM\CurrentControlSet\Enum\$($d.InstanceId)\Device Parameters"
      if (Test-Path -LiteralPath "Registry::$key") {
        & reg.exe export $key (Join-Path $script:Out "vcu-record$sfx.reg") /y 2>&1 | Out-Null
      }
      $v = Get-RegValue "Registry::$key" 'Mt6789Record'
      if ($v) {
        [IO.File]::WriteAllBytes((Join-Path $script:Out "vcu-record$sfx.bin"), [byte[]]$v)
        Write-Log "  $($d.InstanceId): Mt6789Record, $($v.Length) bytes"
      } else {
        Write-Log "  $($d.InstanceId): no Mt6789Record"
      }
    } catch {
      Write-Log "  $($d.InstanceId): record not saved ($($_.Exception.Message))"
    }
  }
}

# ---- what Windows logged ----

# Events since Since (by default a minute before the round began).
function Save-Logs([string]$Prefix, [datetime]$Since = [datetime]::MinValue) {
  $since = if ($Since -ne [datetime]::MinValue) { $Since } else { $script:Started.AddMinutes(-1) }
  foreach ($log in 'System', 'Microsoft-Windows-Kernel-PnP/Configuration', 'Microsoft-Windows-DxgKrnl-Admin',
                   'Microsoft-Windows-DxgKrnl-Operational', 'Application') {
    $name = ($log -replace '[/ ]', '-') -replace 'Microsoft-Windows-', ''
    Save-Output "$Prefix-events-$name.txt" {
      Get-WinEvent -FilterHashtable @{ LogName = $log; StartTime = $since } -ErrorAction SilentlyContinue |
        Sort-Object TimeCreated | Format-List TimeCreated, Id, LevelDisplayName, ProviderName, Message
    }
  }
  $sa = Join-Path $env:windir 'INF\setupapi.dev.log'
  if (Test-Path $sa) { Get-Content $sa -Tail 4000 | Out-File -Encoding utf8 (Join-Path $script:Out "$Prefix-setupapi.dev.log") }
  Save-Output "$Prefix-dumps.txt" {
    foreach ($p in "$env:windir\Minidump", "$env:windir\LiveKernelReports", "$env:windir\MEMORY.DMP") {
      Get-ChildItem $p -Recurse -File -ErrorAction SilentlyContinue | Sort-Object LastWriteTime |
        Format-Table LastWriteTime, Length, FullName -AutoSize
    }
  }
  # Small dumps of this boot or the last one, for the driver's crash.
  $boot = (Get-CimInstance Win32_OperatingSystem).LastBootUpTime.AddDays(-1)
  $mini = @(Get-ChildItem "$env:windir\Minidump\*.dmp" -ErrorAction SilentlyContinue | Where-Object { $_.LastWriteTime -gt $boot })
  if ($mini.Count) {
    New-Item -ItemType Directory -Force (Join-Path $script:Out 'minidump') | Out-Null
    $mini | Copy-Item -Destination (Join-Path $script:Out 'minidump')
  }
}

# summary.txt and summary.json, then the whole folder as a zip beside it.
function Close-Round([string]$Note = '') {
  $lines = @("$(Split-Path $script:Out -Leaf): $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')")
  if ($Note) { $lines += $Note }
  # What the next start of malikm or maliwddm will do, from the newest
  # record this round read (tools/mt6789-record.py prints the same lines).
  if ($script:GuardLines.Count) { $lines += $script:GuardLines }
  else { $lines += 'start guard: not read (this round read no Mt6789Record)' }
  # The values as the round leaves them (b-check may have deleted the
  # probation after its last record).
  $inst = @(Get-GpuInstances)
  if ($inst.Count) {
    $gv = @()
    for ($i = 0; $i -lt $inst.Count; $i++) {
      $st = Get-GuardState $inst[$i].InstanceId
      if ($st) { $gv += $(if ($i) { "$($inst[$i].InstanceId): $st" } else { $st }) }
    }
    $script:GuardState = $gv -join '; '
  }
  if ($script:GuardState) { $lines += "guard values: $($script:GuardState)" }
  $lines += ''
  $lines += $script:Steps | ForEach-Object { '{0} {1,-58} {2,5} s  {3}' -f $_.Step, $_.Name, $_.Seconds, $_.Result }
  $lines | Out-File -Encoding utf8 (Join-Path $script:Out 'summary.txt')
  $script:Steps | ConvertTo-Json -Depth 3 | Out-File -Encoding utf8 (Join-Path $script:Out 'summary.json')
  Write-Log 'summary:'
  foreach ($l in $lines) { Write-Host $l }
  Save-VideoRecord
  $zip = "$($script:Out).zip"
  try {
    Compress-Archive -Path (Join-Path $script:Out '*') -DestinationPath $zip -Force
    Write-Log "results: $($script:Out) and $zip ($((Get-Item $zip).Length) bytes)"
  } catch {
    Write-Log "results: $($script:Out) (zip failed: $($_.Exception.Message))"
  }
}
