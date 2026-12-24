# SPDX-License-Identifier: GPL-2.0
# Host-only. No Windows device, registry, or consent UI is accessed.
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$dir = Join-Path $root 'tools/windows'
$round = Join-Path $root 'tools/device-round'
function Read-Functions($Path, $Names) {
    $errors = $null
    $ast = [Management.Automation.Language.Parser]::ParseFile($Path,[ref]$null,[ref]$errors)
    if ($errors) { throw $errors[0] }
    foreach ($name in $Names) {
        $node = $ast.Find({param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq $name}, $true)
        if (!$node) { throw "Missing $name" }
        $node.Extent.Text
    }
}
$helper = Join-Path $dir 'elevate.ps1'
. ([scriptblock]::Create((Read-Functions $helper 'Test-ToolOptions')))
foreach ($cmd in 'm1-test','m3-test','m5-pair-test','m5-dod-test','m5-dod-update','m5-wddm-test',
                 'm5-wddm-check','m5-wddm-logs','m5-win-install','m5-win-check','wddm-probe','maliwddm-counters') {
    $text = Get-Content -Raw -LiteralPath (Join-Path $dir ($cmd + '.cmd'))
    if (!$text.Contains('elevate.ps1" -Tool ' + $cmd) -or $text.Contains('net session') -or
        !$text.Contains('WindowsBuiltInRole]::Administrator') -or !$text.Contains('if defined T70_ADMIN_CHILD')) {
        throw "Launcher did not guard $cmd"
    }
    if (Test-ToolOptions $cmd @('broken & argument')) { throw "Unexpected argument in $cmd" }
}
foreach ($option in 'install','check','uninstall') {
    if (!(Test-ToolOptions 'maliwddm-counters' @($option))) { throw $option }
}
foreach ($option in 'check','off','default','watch','watch uart','set 2000','keep 3100 phys uart','set 1300 gpummu nobudget') {
    if (!(Test-ToolOptions 'wddm-probe' ($option -split ' '))) { throw $option }
}
foreach ($option in 'set','set 2000&','set 2000 bad','default uart','set 31','watch no') {
    if (Test-ToolOptions 'wddm-probe' ($option -split ' ')) { throw $option }
}
# A mock ShellExecute request only. The child never runs.
function Start-Process {
    [CmdletBinding()]
    param($FilePath,$ArgumentList,$Verb,$WorkingDirectory,[switch]$Wait,[switch]$PassThru)
    if ($Verb -ne 'RunAs' -or !$Wait -or !$PassThru -or $WorkingDirectory -ne (Get-Location).ProviderPath) {
        throw 'Missing elevation options'
    }
    $global:T70TestLine = $ArgumentList
    [pscustomobject]@{ExitCode=37}
}
& $helper -Tool wddm-probe set 2000 phys uart
if ($LASTEXITCODE -ne 37 -or $global:T70TestLine -notlike '*-Tool wddm-probe -Relaunched set 2000 phys uart') {
    throw "Probe arguments lost: $global:T70TestLine"
}
$common = Join-Path $round 'common.ps1'
$fn = Read-Functions $common 'Request-RoundAdmin'
foreach ($case in @(
    @{Name='A'; Tool='a-malikm'; Switches=@{Probation=0; KeepInstalled=$true}; Want='-KeepInstalled -Probation 0'},
    @{Name='B'; Tool='b-check'; Switches=@{Force=$true; NoPrompt=$true}; Want='-Force -NoPrompt'},
    @{Name='R'; Tool='b-recover'; Switches=@{NoReboot=$true}; Want='-NoReboot'}
)) {
    $path = Join-Path $round ($case.Tool + '.ps1')
    Read-Functions $path @()
    if (!(Get-Content -LiteralPath $path -Raw).Contains('$PSBoundParameters')) { throw "No options in $path" }
    $runner = [scriptblock]::Create($fn.Replace('$PSScriptRoot','$round').Replace('exit $child.ExitCode','return $child.ExitCode'))
    . $runner
    function Test-Admin { return $false }
    $status = Request-RoundAdmin $case.Name $case.Switches
    if ($status -ne 37 -or !$global:T70TestLine.EndsWith('"' + $path + '" -Relaunched ' + $case.Want)) {
        throw "Round arguments lost: $global:T70TestLine"
    }
}
Remove-Variable T70TestLine -Scope Global
Write-Host 'GPU UAC launch and argument checks passed.'
