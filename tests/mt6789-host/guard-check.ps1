# guard-check.ps1 - tools/device-round/guard.ps1 against tools/mt6789-record.py
# on the rings guard-cases.py wrote: Get-GuardLines must give the decoder's
# "start guard:" lines for every one of them, word for word.
#
# usage: guard-check.ps1 <OUT of guard-cases.py>   (reads OUT.bin and OUT.json)
#
# Windows PowerShell 5.1 (the tablet's) or PowerShell 7. Exit 0 when all match.
#
# SPDX-License-Identifier: GPL-2.0

param([Parameter(Mandatory = $true)][string]$Cases)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\..\tools\device-round\guard.ps1')

$size = 16384
$all = [IO.File]::ReadAllBytes((Resolve-Path "$Cases.bin").Path)
# Two steps: Windows PowerShell 5.1 sends a JSON array down the pipeline
# as one object, so @(... | ConvertFrom-Json) would hold one element.
$exp = Get-Content -Raw (Resolve-Path "$Cases.json").Path | ConvertFrom-Json
$exp = @($exp)
if ($all.Length -ne $exp.Count * $size) { throw "$Cases.bin has $($all.Length) bytes for $($exp.Count) rings" }

$bad = 0
$sw = [Diagnostics.Stopwatch]::StartNew()
for ($i = 0; $i -lt $exp.Count; $i++) {
  $ring = New-Object byte[] $size
  [Array]::Copy($all, $i * $size, $ring, 0, $size)
  $got = @(Get-GuardLines $ring)
  $want = @($exp[$i].lines)
  if (($got -join "`n") -ne ($want -join "`n")) {
    $bad++
    if ($bad -le 5) {
      Write-Host "$($exp[$i].ring) at Next $($exp[$i].next):"
      $want | ForEach-Object { Write-Host "  decoder:   $_" }
      $got | ForEach-Object { Write-Host "  guard.ps1: $_" }
    }
  }
}

# What is not a record is named so, not guessed at.
$forms = @(
  @{ What = 'no value'; Data = $null; Want = '^start guard: not read \(no Mt6789Record\)$' },
  @{ What = 'a short value'; Data = (New-Object byte[] 100); Want = '^start guard: not read \(not a version 1 record' },
  @{ What = 'a header too short'; Data = (New-Object byte[] 8); Want = '^start guard: not read \(8 bytes, not a record\)$' }
)
$long = New-Object byte[] ($size + 4)
[Array]::Copy($all, 0, $long, 0, $size)
$forms += @{ What = 'a record 4 bytes long'; Data = $long; Want = '^start guard: not read \(not a version 1 record' }
foreach ($f in $forms) {
  $l = @(Get-GuardLines $f.Data)
  if ($l.Count -ne 1 -or $l[0] -notmatch $f.Want) { $bad++; Write-Host "$($f.What): $($l -join ' | ')" }
}

Write-Host ("PowerShell {0}: {1} rings and {2} other values, {3} differ ({4:N1} s)" -f
  $PSVersionTable.PSVersion, $exp.Count, $forms.Count, $bad, $sw.Elapsed.TotalSeconds)
if ($bad) { exit 1 }
exit 0
