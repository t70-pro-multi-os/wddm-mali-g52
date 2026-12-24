# SPDX-License-Identifier: GPL-2.0
# Companion to the Windows GPU batch tools. No arbitrary command or script path.
param(
    [Parameter(Mandatory)]
    [ValidateSet('wddm-probe','maliwddm-counters','m1-test','m3-test','m5-pair-test',
        'm5-dod-test','m5-dod-update','m5-wddm-test','m5-wddm-check','m5-wddm-logs',
        'm5-win-install','m5-win-check')]
    [string]$Tool,
    [switch]$Relaunched,
    [Parameter(ValueFromRemainingArguments=$true)][string[]]$Options = @()
)
$ErrorActionPreference = 'Stop'

function Test-ToolOptions([string]$Name, [string[]]$Options) {
    if (!$Options.Count) { return $true } # Let the tool display its usage.
    if ($Name -eq 'maliwddm-counters') {
        return $Options.Count -eq 1 -and $Options[0] -in 'install','uninstall','check'
    }
    if ($Name -ne 'wddm-probe') { return $false }
    if ($Options.Count -eq 1) { return $Options[0] -in 'off','default','check','watch' }
    if ($Options[0] -eq 'watch') { return $Options.Count -eq 2 -and $Options[1] -eq 'uart' }
    if ($Options[0] -notin 'set','keep' -or $Options.Count -gt 8 -or
        $Options[1] -notmatch '\A(?:1300|2[0-9]00|3[01]00)\z') { return $false }
    for ($i=2; $i -lt $Options.Count; ++$i) {
        if ($Options[$i] -notin 'phys','gpummu','uart','nobudget','nonlocalbudget',
            'nopowerddi','norotoffset','gethandledata') { return $false }
    }
    return $true
}

if (!(Test-ToolOptions $Tool $options)) { throw "Unsupported arguments for $Tool." }
if ($Relaunched) {
    $principal = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent())
    if (!$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { exit 5 }
    $env:T70_ADMIN_CHILD = '1'
    $target = Join-Path $PSScriptRoot ($Tool + '.cmd')
    & $target @options
    exit $LASTEXITCODE
}
$line = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -Tool {1} -Relaunched' -f $PSCommandPath,$Tool
if ($options.Count) { $line += ' ' + ($options -join ' ') }
try {
    $p = Start-Process -FilePath (Join-Path $PSHOME 'powershell.exe') -ArgumentList $line -Verb RunAs -Wait -PassThru -WorkingDirectory (Get-Location).ProviderPath
    if ($null -eq $p.ExitCode) { throw 'The tool did not return a status.' }
    exit $p.ExitCode
} catch {
    $e = $_.Exception
    while ($e.InnerException) { $e = $e.InnerException }
    if ($e -is [ComponentModel.Win32Exception] -and $e.NativeErrorCode -eq 1223) { exit 1223 }
    throw
}
