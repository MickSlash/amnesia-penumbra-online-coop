# SPDX-License-Identifier: GPL-3.0-or-later
param([string]$Executable = "$PSScriptRoot/../amnesia/src/game/x64/Release/Lux.exe")
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path -LiteralPath "$PSScriptRoot/..").Path
$exe = (Resolve-Path -LiteralPath $Executable).Path
& "$PSScriptRoot/BuildLauncher.ps1"
if ($LASTEXITCODE -ne 0) { throw 'Could not build the graphical launcher.' }
# Use a fresh directory; never overwrite an older package or include game data.
$destination = Join-Path $repo ('build/packages/AmnesiaOnlineCoop_' + [DateTime]::UtcNow.ToString('yyyyMMdd_HHmmss') + '_' + [Guid]::NewGuid().ToString('N').Substring(0,6))
New-Item -ItemType Directory -Path "$destination/bin", "$destination/tools" -Force | Out-Null
Copy-Item -LiteralPath $exe -Destination "$destination/bin/Lux.exe"
$symbols = Join-Path (Split-Path -Parent $exe) 'Lux.pdb'
if (Test-Path -LiteralPath $symbols) {
    New-Item -ItemType Directory -Path "$destination/symbols" -Force | Out-Null
    Copy-Item -LiteralPath $symbols -Destination "$destination/symbols/Lux.pdb"
}
Copy-Item -LiteralPath "$repo/build/AmnesiaCoop.exe" -Destination "$destination/AmnesiaCoop.exe"
Copy-Item -LiteralPath "$repo/build/assets" -Destination "$destination/assets" -Recurse
# OpenAL Soft, runtime Visual C++ x64, licenze di terzi e prova di caricamento.
& "$PSScriptRoot/CopyRuntime.ps1" -Package $destination
Copy-Item -LiteralPath "$PSScriptRoot/StartOnlineCoop.ps1" -Destination "$destination/tools/StartOnlineCoop.ps1"
# Latency diagnosis for players (VPN path vs internet line); see the script header.
Copy-Item -LiteralPath "$PSScriptRoot/NetworkProbe.ps1" -Destination "$destination/tools/NetworkProbe.ps1"
Copy-Item -LiteralPath "$repo/../README.md" -Destination "$destination/README.md"
Copy-Item -LiteralPath "$repo/docs/online_installazione_it.md" -Destination "$destination/LEGGIMI.md"
Copy-Item -LiteralPath "$repo/LICENSE" -Destination "$destination/LICENSE"
$commit = (& git -c "safe.directory=$($repo.Replace('\','/'))" -C $repo rev-parse HEAD).Trim()
$protocol = [int][regex]::Match((Get-Content -Raw -LiteralPath "$repo/amnesia/src/game/network/NetSession.h"), 'ProtocolVersion\s*=\s*(\d+)').Groups[1].Value
$manifest = [ordered]@{
    protocol = $protocol
    sourceCommit = $commit
    sourceRepository = 'https://github.com/TheBorn/Amnesia-The-Dark-Descent---Local-Co-op-Mod'
    builtExecutableSha256 = (Get-FileHash -LiteralPath "$destination/bin/Lux.exe" -Algorithm SHA256).Hash
    builtSymbolsSha256 = $(if (Test-Path -LiteralPath "$destination/symbols/Lux.pdb") { (Get-FileHash -LiteralPath "$destination/symbols/Lux.pdb" -Algorithm SHA256).Hash } else { $null })
    launcherSha256 = (Get-FileHash -LiteralPath "$destination/AmnesiaCoop.exe" -Algorithm SHA256).Hash
    steamIntegration = 'Optional App ID 57300 presence; original installed steam_api64.dll and active Steam license required; no Steam runtime redistributed.'
    openALSha256 = (Get-FileHash -LiteralPath "$destination/bin/OpenAL32.dll" -Algorithm SHA256).Hash
    scope = 'Experimental Windows x64; no game assets; see LEGGIMI.md for tested scope and installation.'
}
$manifest | ConvertTo-Json | Set-Content -LiteralPath "$destination/manifest.json" -Encoding utf8
# GPL recipients get the exact tracked source including dependency notices.
& git -c "safe.directory=$($repo.Replace('\','/'))" -C $repo archive --format=zip "--output=$destination/source.zip" HEAD
if ($LASTEXITCODE -ne 0) { throw 'Could not archive the corresponding source.' }
Compress-Archive -LiteralPath $destination -DestinationPath "$destination.zip"
Write-Output "Package: $destination.zip"
Write-Output "Launcher: $destination/AmnesiaCoop.exe (double-click)"
