# SPDX-License-Identifier: GPL-3.0-or-later
# Controllo delle librerie x64 fatto dal launcher (errore 0xc000007b, issue 1).
# Non serve il gioco. Carica il launcher già compilato e prova cartelle finte.
param([string]$Launcher = "$PSScriptRoot/../build/AmnesiaCoop.exe")
$ErrorActionPreference = 'Stop'
$assembly = [Reflection.Assembly]::Load([IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $Launcher).Path))
$check = $assembly.GetType('GameRuntime')
if (!$check) { throw 'GameRuntime non è nel launcher' }
$root = Join-Path ([IO.Path]::GetTempPath()) ('coop-runtime-' + [Guid]::NewGuid().ToString('N'))
$x64 = Join-Path $env:WINDIR 'System32\winmm.dll'; $x86 = Join-Path $env:WINDIR 'SysWOW64\winmm.dll'
if (![Environment]::Is64BitProcess) { throw 'Serve PowerShell a 64 bit' }
$names = 'OpenAL32.dll', 'MSVCP140.dll', 'VCRUNTIME140.dll', 'VCRUNTIME140_1.dll'
$failed = 0
function Test-Case([string]$Name, [hashtable]$Bin, [hashtable]$System, [string]$Expected) {
    $folder = Join-Path $root ([Guid]::NewGuid().ToString('N'))
    foreach ($part in @(@('bin', $Bin), @('system', $System))) {
        $target = Join-Path $folder $part[0]; New-Item -ItemType Directory -Force $target | Out-Null
        foreach ($entry in $part[1].GetEnumerator()) {
            if ($entry.Value -eq 'broken') { [IO.File]::WriteAllText((Join-Path $target $entry.Key), 'MZ') }
            else { Copy-Item -LiteralPath $entry.Value -Destination (Join-Path $target $entry.Key) }
        }
    }
    $result = $check.GetMethod('Problem').Invoke($null, [object[]]@([string](Join-Path $folder 'bin'), [string](Join-Path $folder 'system')))
    $shown = if ($result) { Split-Path -Leaf $result } else { '' }
    if ($shown -eq $Expected) { Write-Output "PASS $Name" } else { $script:failed++; Write-Output "FAIL ${Name}: '$shown' invece di '$Expected'" }
}
function All([string]$Source, [hashtable]$Change = @{}) {
    $set = @{}; foreach ($name in $names) { $set[$name] = $Source }
    foreach ($key in $Change.Keys) { if ($Change[$key]) { $set[$key] = $Change[$key] } else { $set.Remove($key) } }
    $set
}
try {
    Test-Case 'tutto in bin' (All $x64) @{} ''
    Test-Case 'tutto in System32' @{} (All $x64) ''
    Test-Case 'OpenAL assente (0.7.0 su un PC senza OpenAL)' @{} (All $x64 @{ 'OpenAL32.dll' = $null }) 'OpenAL32.dll'
    Test-Case 'OpenAL a 32 bit copiato in bin, giusto in System32' @{ 'OpenAL32.dll' = $x86 } (All $x64) 'OpenAL32.dll'
    Test-Case 'runtime Visual C++ assente' (All $x64 @{ 'VCRUNTIME140_1.dll' = $null }) @{} 'VCRUNTIME140_1.dll'
    Test-Case 'file troncato' (All $x64 @{ 'MSVCP140.dll' = 'broken' }) (All $x64) 'MSVCP140.dll'
    foreach ($case in @(@(-1073741701, $true), @(-1073741515, $true), @(0, $false), @(1, $false), @(-1073741819, $false))) {
        $value = $check.GetMethod('LoadFailure').Invoke($null, [object[]]@([int]$case[0]))
        $label = 'codice di uscita 0x{0:X8}' -f $case[0]
        if ($value -eq $case[1]) { Write-Output "PASS $label" } else { $failed++; Write-Output "FAIL $label" }
    }
} finally { Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue }
if ($failed) { throw "$failed prove non riuscite" }
