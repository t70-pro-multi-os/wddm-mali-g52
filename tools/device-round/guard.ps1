# guard.ps1 - what the next start's guard will find in a Mt6789Record value,
# in the words of tools/mt6789-record.py ("start guard: ..."), for the
# summary of a round on the tablet, where there is no Python. Dot-sourced by
# common.ps1; CI checks it against the decoder on the host test's rings.
#
# The scan is MtGuardScan (drivers/common/mt6789_calc.c), as the decoder's
# Ring.guard() has it: from the newest entry back, the first GUARD entry
# that refused for a hang (it carries the step it refused on) or the first
# entry of the power sequences or of the GPU's start and stop. A BEGIN there
# is a step that never came back, and the next start refuses. A refusal of
# the probation (verdict 5) is passed over: nothing had hung.
#
# Also here: the probation's values (Mt6789Probation, Mt6789ProbationBoots
# under a driver's service Parameters key), set, read and deleted, and the
# guard's values for a round's summary.
#
# SPDX-License-Identifier: GPL-2.0

$script:RecMagic = 1196570452        # "T7RG", 0x47523754
$script:RecHeader = 32
$script:RecEntry = 32
$script:RecCapacity = 511
$script:RecBegin = 0x8000
$script:RecGuard = 0x72
$script:RecGuardProbation = 5
$script:RecSteps = @{
  0x20 = 'RAIL_SELECT'; 0x21 = 'VGPU_ON'; 0x22 = 'VSRAM_ON'; 0x27 = 'BUS_RELEASE'; 0x28 = 'REF_ON'
  0x29 = 'PLL_PROGRAM'; 0x2A = 'PLL_ON'; 0x2B = 'MUX_PLL'; 0x2C = 'BG3D_ON'; 0x2D = 'MFGTOP_CONFIG'
  0x2E = 'MFGTOP_DCM'; 0x2F = 'ON_DONE'; 0x30 = 'BUS_IDLE'; 0x31 = 'BG3D_OFF'; 0x32 = 'MUX_REF'
  0x33 = 'PLL_OFF'; 0x38 = 'BUS_PROTECT'; 0x39 = 'REF_OFF'; 0x3A = 'VSRAM_OFF'; 0x3B = 'VGPU_OFF'
  0x3F = 'OFF_DONE'; 0x40 = 'UNWIND'; 0x41 = 'CLEAR'; 0x50 = 'GPU_ID'; 0x51 = 'GPU_RESET'
  0x52 = 'GPU_PRESENT'; 0x53 = 'GPU_FEATURES'; 0x54 = 'GPU_CORES'; 0x55 = 'GPU_AS'; 0x57 = 'GPU_READY'
  0x58 = 'GPU_OFF'; 0x59 = 'GPU_AGAIN'; 0x60 = 'FIRST_JOB'; 0x72 = 'GUARD'
}

# The name tools/mt6789-record.py gives a step (only the steps the guard
# can name are in the table; others are "step 0xNN").
function Get-RecStepName([long]$Step) {
  $s = $Step -band [long]-32769                      # step & ~BEGIN: bit 15 cleared, the rest kept
  if ($s -ge 0x23 -and $s -le 0x26) { return "MFG_ON($($s - 0x23))" }
  if ($s -ge 0x34 -and $s -le 0x37) { return "MFG_OFF($($s - 0x34))" }
  if ($s -ge 0 -and $s -le 0x7FFF -and $script:RecSteps.ContainsKey([int]$s)) { return $script:RecSteps[[int]$s] }
  return ('step 0x{0:X2}' -f $s)
}

# Writer byte and session byte, as "maliwddm, session byte 3".
function Get-RecWho([long]$Value) {
  if ($Value -eq 0) { return '0' }
  $w = [int]($Value -band 0xFF)
  $name = if ($w -eq 0x57) { 'maliwddm' } elseif ($w -eq 0x4B) { 'malikm' } else { 'writer 0x{0:X2}' -f $w }
  return "$name, session byte $(($Value -shr 8) -band 0xFF)"
}

# The lines tools/mt6789-record.py prints under its header for this value:
# "start guard: ..." and, for a refusal, the lines under it; none for a
# record that is not malikm's or maliwddm's.
function Get-GuardLines([byte[]]$Data) {
  $want = $script:RecHeader + $script:RecCapacity * $script:RecEntry
  if (-not $Data) { return @('start guard: not read (no Mt6789Record)') }
  if ($Data.Length -lt $script:RecHeader) { return @("start guard: not read ($($Data.Length) bytes, not a record)") }
  $magic = [BitConverter]::ToUInt32($Data, 0)
  $version = [BitConverter]::ToUInt16($Data, 4)
  $hs = [BitConverter]::ToUInt16($Data, 6)
  $es = [BitConverter]::ToUInt16($Data, 8)
  $cap = [BitConverter]::ToUInt16($Data, 10)
  $next = [long][BitConverter]::ToUInt32($Data, 12)
  if ($magic -ne $script:RecMagic -or $version -ne 1 -or $hs -ne $script:RecHeader -or $es -ne $script:RecEntry -or
      $cap -ne $script:RecCapacity -or $Data.Length -ne $want) {
    return @("start guard: not read (not a version 1 record: magic 0x{0:X8}, version {1}, {2} bytes)" -f $magic, $version, $Data.Length)
  }
  $cap = $script:RecCapacity
  # The guard is malikm's and maliwddm's: a record with entries and none of
  # theirs (mtkvcu's, writer V) gets no line, as from the decoder.
  $kept = 0
  $gpu = $false
  for ($i = 0; $i -lt $cap -and -not $gpu; $i++) {
    $o = $script:RecHeader + $i * $script:RecEntry
    if ([BitConverter]::ToUInt32($Data, $o) -eq 0) { continue }
    $kept++
    $w = [int]$Data[$o + 4]
    if ($w -eq 0x57 -or $w -eq 0x4B) { $gpu = $true }
  }
  if ($kept -and -not $gpu) { return @() }
  $oldest = if ($next -gt $cap) { $next - $cap + 1 } else { 1 }
  for ($seq = $next; $seq -ge $oldest -and $seq -ge 1; $seq--) {
    $o = $script:RecHeader + [int](($seq - 1) % $cap) * $script:RecEntry
    $eseq = [long][BitConverter]::ToUInt32($Data, $o)
    if ($eseq -eq 0 -or $eseq -ne $seq) { continue }
    $rawStep = [int][BitConverter]::ToUInt16($Data, $o + 6)
    $step = $rawStep -band 0x7FFF
    if ($step -eq $script:RecGuard) {
      $status = [long][BitConverter]::ToUInt32($Data, $o + 8)
      if ($status -lt 2147483648) { continue }         # NT_SUCCESS: it let its start go on
      if ([BitConverter]::ToUInt32($Data, $o + 28) -eq $script:RecGuardProbation) { continue }
      $hStep = [long][BitConverter]::ToUInt32($Data, $o + 16)
      $hSeq = [long][BitConverter]::ToUInt32($Data, $o + 20)
      $hWho = [long][BitConverter]::ToUInt32($Data, $o + 24)
      $gone = if ($hSeq -lt $next - $cap + 1) { '; the BEGIN itself is no longer in the ring' } else { '' }
      return @(
        "start guard: THE NEXT START REFUSES: seq $hSeq $(Get-RecStepName $hStep) by $(Get-RecWho $hWho) did not come back",
        "  carried by the GUARD entry seq $eseq$gone",
        "  to try once anyway: Mt6789GuardOverride = 1 (REG_DWORD) under the driver's service Parameters key")
    }
    if (-not (($step -ge 0x20 -and $step -le 0x41) -or ($step -ge 0x50 -and $step -le 0x60))) { continue }
    $writer = [long]$Data[$o + 4]
    $session = [long]$Data[$o + 5]
    if ($rawStep -band $script:RecBegin) {
      return @(
        "start guard: THE NEXT START REFUSES: seq $seq $(Get-RecStepName $step) by $(Get-RecWho ($writer -bor ($session -shl 8))) did not come back",
        "  to try once anyway: Mt6789GuardOverride = 1 (REG_DWORD) under the driver's service Parameters key")
    }
    return @("start guard: the next start goes on (the newest step of the sequences, seq $seq $(Get-RecStepName $step), came back)")
  }
  return @('start guard: the next start goes on (no step of the sequences in the ring)')
}

# What the drivers' guards left: Mt6789Guard (0, or the status a refused
# start failed with) under GPU0's Device Parameters (malikm) and its
# maliwddm subkey, and an override still set on a service.
# ---- the probation (drivers/common/mt6789.h) ----
# Through .NET's registry classes, so that a value set is flushed to the
# disk at once (RegFlushKey): the driver's start that may hang the tablet
# comes right after. The root and path are variables for the host checks.
$script:RegRoot = [Microsoft.Win32.Registry]::LocalMachine
$script:ServicesPath = 'SYSTEM\CurrentControlSet\Services'

# The driver's service Parameters key, or $null when the service or the
# key is not there. Write: opened for writing; Create: made when missing
# (the service key never is).
function Open-ParamsKey([string]$Driver, [switch]$Create, [switch]$Write) {
  $w = [bool]($Create -or $Write)
  $svc = $script:RegRoot.OpenSubKey("$($script:ServicesPath)\$Driver", $w)
  if (-not $svc) { return $null }
  try {
    if ($Create) { return $svc.CreateSubKey('Parameters') }
    return $svc.OpenSubKey('Parameters', $w)
  } finally { $svc.Close() }
}

# A REG_DWORD as an unsigned number, or $null.
function Get-DwordValue($Key, [string]$Name) {
  if (-not $Key) { return $null }
  $v = $Key.GetValue($Name)
  if ($null -eq $v -or $Key.GetValueKind($Name) -ne [Microsoft.Win32.RegistryValueKind]::DWord) { return $null }
  return ([long]$v -band 4294967295)
}

# Mt6789Probation = Limit, the count deleted, flushed: the driver's next
# start is start 1 of Limit. "FAIL: ..." when the service is not there or
# the values did not read back.
function Set-Probation([string]$Driver, [int]$Limit) {
  $k = Open-ParamsKey $Driver -Create
  if (-not $k) { return "FAIL: no $Driver service" }
  try {
    $k.DeleteValue('Mt6789ProbationBoots', $false)
    $k.SetValue('Mt6789Probation', $Limit, [Microsoft.Win32.RegistryValueKind]::DWord)
    $k.Flush()
    $l = Get-DwordValue $k 'Mt6789Probation'
    $b = Get-DwordValue $k 'Mt6789ProbationBoots'
  } finally { $k.Close() }
  if ($l -ne $Limit -or $null -ne $b) { return "FAIL: $Driver Mt6789Probation reads back $l, Mt6789ProbationBoots $b" }
  return "$Driver on probation: Mt6789Probation $Limit, flushed"
}

# Both values deleted and flushed.
function Clear-Probation([string]$Driver) {
  $k = Open-ParamsKey $Driver -Write
  if (-not $k) { return "$Driver none set" }
  try {
    $had = @('Mt6789Probation', 'Mt6789ProbationBoots' | Where-Object { $null -ne $k.GetValue($_) })
    foreach ($n in $had) { $k.DeleteValue($n, $false) }
    $k.Flush()
    $left = @('Mt6789Probation', 'Mt6789ProbationBoots' | Where-Object { $null -ne $k.GetValue($_) })
  } finally { $k.Close() }
  if ($left.Count) { return "FAIL: $Driver $($left -join ', ') still there" }
  if ($had.Count) { return "$Driver probation deleted" }
  return "$Driver none set"
}

# The probation as it stands, '' when it is not set: the count so far and
# what the next start will be.
function Get-Probation([string]$Driver) {
  $k = Open-ParamsKey $Driver
  if (-not $k) { return '' }
  try {
    $l = Get-DwordValue $k 'Mt6789Probation'
    $b = Get-DwordValue $k 'Mt6789ProbationBoots'
    $other = $null -ne $k.GetValue('Mt6789Probation')
  } finally { $k.Close() }
  if ($null -eq $l) {
    if ($other) { return 'Mt6789Probation is not a REG_DWORD (no probation)' }
    if ($null -ne $b) { return "Mt6789ProbationBoots $b left without Mt6789Probation (no probation)" }
    return ''
  }
  if ($l -eq 0) { return 'Mt6789Probation 0 (no probation)' }
  if ($null -eq $b) { $b = 0 }
  $next = if ($b -ge 4294967295) { $b } else { $b + 1 }
  $fate = if ($next -ge $l) { "the next start, $next of $l, is refused" } else { "the next start is $next of $l" }
  return "probation $b of $l starts counted; $fate"
}

# The guard's values for the summary: Mt6789Guard of each driver (0 went
# on, else the status it refused with), an override still set, and the
# probation.
function Get-GuardState([string]$InstanceId) {
  $dp = "Registry::HKLM\SYSTEM\CurrentControlSet\Enum\$InstanceId\Device Parameters"
  $parts = @()
  $where = [ordered]@{ 'malikm' = $dp; 'maliwddm' = "$dp\maliwddm" }
  foreach ($drv in $where.Keys) {
    $k = Get-Item -LiteralPath $where[$drv] -ErrorAction SilentlyContinue
    if (-not $k) { continue }
    $v = $k.GetValue('Mt6789Guard')
    if ($null -eq $v) { continue }
    if ([long]$v -eq 0) { $parts += "$drv Mt6789Guard 0 (went on)" }
    else { $parts += ('{0} Mt6789Guard 0x{1:X8} (refused)' -f $drv, $v) }
  }
  foreach ($drv in 'malikm', 'maliwddm') {
    $k = Open-ParamsKey $drv
    if ($k) {
      try { $v = $k.GetValue('Mt6789GuardOverride') } finally { $k.Close() }
      if ($null -ne $v) { $parts += "$drv Mt6789GuardOverride $v still set" }
    }
    $p = Get-Probation $drv
    if ($p) { $parts += "$drv $p" }
  }
  return ($parts -join '; ')
}
