# SPDX-License-Identifier: GPL-3.0-or-later
# Mette accanto a Lux.exe le librerie x64 che gli servono (OpenAL Soft e runtime
# Visual C++) e verifica che l'eseguibile si carichi. Usato dalla CI e da
# PackageOnlineCoop.ps1.
#
# Perché: il launcher avvia Lux.exe con la cartella del gioco originale come
# cartella di lavoro, e lì c'è un OpenAL32.dll a 32 bit. Senza OpenAL x64 in
# bin\ o in System32 Windows prova quello, e il gioco non parte con l'errore
# 0xc000007b (release fino alla 0.7.0). bin\ è la prima cartella in cui cerca.
param(
    [Parameter(Mandatory)][string]$Package,   # cartella che contiene bin\Lux.exe
    [switch]$SkipLoadTest
)
$ErrorActionPreference = 'Stop'
$bin = Join-Path (Resolve-Path -LiteralPath $Package).Path 'bin'
$lux = Join-Path $bin 'Lux.exe'
if (!(Test-Path -LiteralPath $lux)) { throw "Lux.exe non trovato in $bin" }
$thirdParty = (Resolve-Path -LiteralPath "$PSScriptRoot/../third_party").Path

function Test-X64([string]$Path) {
    $bytes = [IO.File]::ReadAllBytes($Path)
    if ($bytes.Length -lt 64) { return $false }
    $offset = [BitConverter]::ToInt32($bytes, 60)
    $offset -gt 0 -and $offset + 6 -le $bytes.Length -and [BitConverter]::ToUInt16($bytes, $offset + 4) -eq 0x8664
}

# OpenAL Soft 1.25.2, dal pacchetto ufficiale (vedi third_party/README.md).
$openal = Join-Path $thirdParty 'openal-soft/x64/OpenAL32.dll'
$expected = '3963B06E319180700BE0BCC0D027336664BB3A4975876B4A5442F10746FAB5B4'
if ((Get-FileHash -LiteralPath $openal -Algorithm SHA256).Hash -ne $expected) { throw 'third_party/openal-soft/x64/OpenAL32.dll non è quella attesa' }
Copy-Item -LiteralPath $openal -Destination $bin -Force

# Runtime Visual C++ x64 accanto all'eseguibile (distribuzione locale ammessa da
# Microsoft), dalla stessa versione di Visual Studio che compila.
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products '*' -property installationPath
$crt = Get-ChildItem (Join-Path $vs 'VC\Redist\MSVC') -Recurse -Filter vcruntime140_1.dll |
    Where-Object { $_.FullName -match '\\x64\\Microsoft\.VC\d+\.CRT\\' -and $_.FullName -notmatch 'onecore' } |
    Sort-Object { [version]$_.VersionInfo.FileVersionRaw } -Descending | Select-Object -First 1
if (!$crt) { throw 'Runtime Visual C++ x64 non trovato' }
foreach ($dll in 'vcruntime140.dll', 'vcruntime140_1.dll', 'msvcp140.dll') { Copy-Item (Join-Path $crt.DirectoryName $dll) $bin -Force }

foreach ($dll in Get-ChildItem -LiteralPath $bin -Filter *.dll) { if (!(Test-X64 $dll.FullName)) { throw "$($dll.Name) non è x64" } }

$licenses = Join-Path (Split-Path -Parent $bin) 'licenses'
New-Item -ItemType Directory -Force $licenses | Out-Null
Copy-Item -LiteralPath "$thirdParty/openal-soft/COPYING" -Destination "$licenses/openal-soft-COPYING.txt"
Copy-Item -LiteralPath "$thirdParty/openal-soft/LICENSE-pffft" -Destination "$licenses/openal-soft-LICENSE-pffft.txt"
Copy-Item -LiteralPath "$thirdParty/openal-soft/SOURCE.txt" -Destination "$licenses/openal-soft-SOURCE.txt"
if (Test-Path "$thirdParty/opus/COPYING") { Copy-Item -LiteralPath "$thirdParty/opus/COPYING" -Destination "$licenses/opus-COPYING.txt" }
Copy-Item -LiteralPath "$thirdParty/enet/LICENSE" -Destination "$licenses/enet-LICENSE.txt"

if (!$SkipLoadTest) {
    # Come sul PC di un giocatore: cartella di lavoro con un OpenAL32.dll che non
    # si può caricare in un processo x64. Basta che Windows carichi l'eseguibile:
    # senza configurazione il gioco esce o mostra un errore proprio.
    $cwd = Join-Path ([IO.Path]::GetTempPath()) ('coop-load-' + [Guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory $cwd | Out-Null
    $process = $null
    try {
        Copy-Item (Join-Path $env:WINDIR 'SysWOW64\winmm.dll') (Join-Path $cwd 'OpenAL32.dll')
        if (!('CoopErrorMode' -as [type])) { Add-Type 'using System.Runtime.InteropServices; public static class CoopErrorMode { [DllImport("kernel32.dll")] public static extern uint SetErrorMode(uint mode); }' }
        # Niente finestre di errore: il codice di uscita dice già tutto.
        $previous = [CoopErrorMode]::SetErrorMode(0x8003)
        $start = New-Object Diagnostics.ProcessStartInfo $lux, ('"' + (Join-Path $cwd 'missing.cfg') + '"')
        $start.WorkingDirectory = $cwd; $start.UseShellExecute = $false
        $process = [Diagnostics.Process]::Start($start)
        [void][CoopErrorMode]::SetErrorMode($previous)
        if ($process.WaitForExit(5000)) {
            $code = '0x{0:X8}' -f $process.ExitCode
            if ($code -in '0xC000007B', '0xC0000135', '0xC0000139', '0xC0000142') { throw "Lux.exe non si carica: $code" }
            Write-Output "Lux.exe si carica (uscita $code)"
        } else { $process.Kill(); $process.WaitForExit(); Write-Output 'Lux.exe si carica' }
    } finally {
        if ($process) { $process.Dispose() }
        Remove-Item -LiteralPath $cwd -Recurse -Force -ErrorAction SilentlyContinue
    }
}
Get-ChildItem -LiteralPath $bin -Filter *.dll | ForEach-Object { '{0} {1}' -f $_.Name, $_.VersionInfo.FileVersion }
