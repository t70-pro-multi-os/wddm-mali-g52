# probation-check.ps1 - the probation's values as tools/device-round sets,
# reads and deletes them (guard.ps1: Set-Probation, Get-Probation,
# Clear-Probation, Get-GuardState), on a scratch key under HKCU standing in
# for HKLM\SYSTEM\CurrentControlSet\Services. The driver's side (the count
# it writes) is set here the way MtProbationCount leaves it.
#
# usage: probation-check.ps1
#
# Windows PowerShell 5.1 (the tablet's) or PowerShell 7. Exit 0 when every
# check holds.
#
# SPDX-License-Identifier: GPL-2.0

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\..\tools\device-round\guard.ps1')

$base = 'Software\MaliProbationTest'
$root = [Microsoft.Win32.Registry]::CurrentUser
$script:RegRoot = $root
$script:ServicesPath = "$base\Services"
$dword = [Microsoft.Win32.RegistryValueKind]::DWord
$bad = 0
$n = 0

function Want([string]$What, $Got, $Expected) {
  $script:n++
  if ("$Got" -ceq "$Expected") { Write-Host "ok   ${What}: $Got"; return }
  Write-Host "FAIL ${What}: got '$Got', expected '$Expected'"
  $script:bad++
}

# The value as the driver writes it, or any other value by hand.
function Put([string]$Name, $Value, $Kind = $dword) {
  $k = $root.OpenSubKey("$base\Services\maliwddm\Parameters", $true)
  try { $k.SetValue($Name, $Value, $Kind) } finally { $k.Close() }
}

function Names {
  $k = $root.OpenSubKey("$base\Services\maliwddm\Parameters")
  if (-not $k) { return '(no key)' }
  try { return (@($k.GetValueNames() | Sort-Object) -join ',') } finally { $k.Close() }
}

$root.DeleteSubKeyTree($base, $false)
try {
  # The install makes the service key; Parameters may not be there yet.
  $root.CreateSubKey("$base\Services\maliwddm").Close()
  Want 'not set' (Get-Probation 'maliwddm') ''
  Want 'nothing to delete' (Clear-Probation 'maliwddm') 'maliwddm none set'
  Want 'no service: refused' (Set-Probation 'malikm' 3) 'FAIL: no malikm service'
  Want 'no service: no key made' ($null -eq $root.OpenSubKey("$base\Services\malikm")) $true

  Want 'set' (Set-Probation 'maliwddm' 3) 'maliwddm on probation: Mt6789Probation 3, flushed'
  Want 'set: the values' (Names) 'Mt6789Probation'
  Want 'before the first start' (Get-Probation 'maliwddm') 'probation 0 of 3 starts counted; the next start is 1 of 3'
  Put 'Mt6789ProbationBoots' 1
  Want 'one start' (Get-Probation 'maliwddm') 'probation 1 of 3 starts counted; the next start is 2 of 3'
  Put 'Mt6789ProbationBuild' 94
  Want 'one start of a build' (Get-Probation 'maliwddm') 'probation 1 of 3 starts counted for build 94; the next start is 2 of 3'
  Put 'Mt6789ProbationBuild' 0
  Put 'Mt6789ProbationBoots' 2
  Want 'two starts' (Get-Probation 'maliwddm') 'probation 2 of 3 starts counted; the next start, 3 of 3, is refused'
  Want 'in the summary' (Get-GuardState 'ACPI\MALI0000\0') 'maliwddm probation 2 of 3 starts counted; the next start, 3 of 3, is refused'
  Put 'Mt6789ProbationBoots' 3
  Want 'refused' (Get-Probation 'maliwddm') 'probation 3 of 3 starts counted; the next start, 4 of 3, is refused'
  Put 'Mt6789ProbationBoots' ([int]-1)
  Want 'the top' (Get-Probation 'maliwddm') 'probation 4294967295 of 3 starts counted; the next start, 4294967295 of 3, is refused'

  # Set again, as a new round does: the count starts over, of no build.
  Want 'set again' (Set-Probation 'maliwddm' 2) 'maliwddm on probation: Mt6789Probation 2, flushed'
  Want 'set again: the count gone' (Names) 'Mt6789Probation'

  # Deleted: its three values, and the key's other values left alone.
  Put 'Mt6789ProbationBoots' 1
  Put 'Mt6789ProbationBuild' 0
  Put 'Mt6789GuardOverride' 1
  Want 'override in the summary' (Get-GuardState 'ACPI\MALI0000\0') 'maliwddm Mt6789GuardOverride 1 still set; maliwddm probation 1 of 2 starts counted; the next start, 2 of 2, is refused'
  Want 'deleted' (Clear-Probation 'maliwddm') 'maliwddm probation deleted'
  Want 'deleted: the values' (Names) 'Mt6789GuardOverride'
  Want 'deleted: none' (Get-Probation 'maliwddm') ''
  Want 'deleted: the summary' (Get-GuardState 'ACPI\MALI0000\0') 'maliwddm Mt6789GuardOverride 1 still set'
  Want 'deleted again' (Clear-Probation 'maliwddm') 'maliwddm none set'

  # What the driver does not take for a probation.
  Put 'Mt6789ProbationBoots' 4
  Want 'a count alone' (Get-Probation 'maliwddm') 'Mt6789ProbationBoots 4 left without Mt6789Probation (no probation)'
  Want 'a count alone: deleted' (Clear-Probation 'maliwddm') 'maliwddm probation deleted'
  Put 'Mt6789Probation' 0
  Want 'a limit of 0' (Get-Probation 'maliwddm') 'Mt6789Probation 0 (no probation)'
  Put 'Mt6789Probation' '3' ([Microsoft.Win32.RegistryValueKind]::String)
  Want 'a string' (Get-Probation 'maliwddm') 'Mt6789Probation is not a REG_DWORD (no probation)'
  Want 'a string: deleted' (Clear-Probation 'maliwddm') 'maliwddm probation deleted'
} finally {
  $root.DeleteSubKeyTree($base, $false)
}

Write-Host "PowerShell $($PSVersionTable.PSVersion): $n checks, $bad failed"
exit $(if ($bad) { 1 } else { 0 })
