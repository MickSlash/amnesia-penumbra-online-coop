# SPDX-License-Identifier: GPL-3.0-or-later
param([Parameter(Mandatory=$true)][string]$EvidenceFile)
$ErrorActionPreference='Stop'
$root=(Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$gitRoot=$root.Replace('\','/')
$revision=(& git -c "safe.directory=$gitRoot" -C $root rev-parse HEAD).Trim()
if($LASTEXITCODE-ne0) {throw 'Commit the source before packaging'}
# Solo i file della mod: il repository contiene anche altri progetti.
$changes=& git -c "safe.directory=$gitRoot" -C $root status --porcelain -- .
if($LASTEXITCODE-ne0 -or $changes) {throw 'Source changes must be committed before packaging'}
$exe=Join-Path $root 'build/package-candidate/bin/PenumbraCoop.exe'
$launcher=Join-Path $root 'build/package-candidate/PenumbraCoopLauncher.exe'
$evidence=Get-Content -LiteralPath $EvidenceFile -Raw | ConvertFrom-Json
if($evidence.game_sha256 -ne (Get-FileHash -LiteralPath $exe -Algorithm SHA256).Hash) {throw 'Test evidence does not match the game binary'}
if($evidence.launcher_sha256 -ne (Get-FileHash -LiteralPath $launcher -Algorithm SHA256).Hash) {throw 'Test evidence does not match the launcher'}
if(!$evidence.protocol_pass -or !$evidence.native_full_pass -or !$evidence.native_intro_pass -or !$evidence.native_hammer_pass -or !$evidence.native_hammer_impaired_pass -or !$evidence.steam_presence_pass -or !$evidence.native_campaign_pass -or !$evidence.native_campaign_impaired_pass -or !$evidence.native_resume_pass) {throw 'Required prototype checks have not passed'}
$version='0.7'
$name="PenumbraOnlineCoop_${version}_" + (Get-Date -Format 'yyyyMMdd_HHmmss') + '_' + $revision.Substring(0,8)
$packages=Join-Path $root 'packages'
$release=Join-Path $packages $name
New-Item -ItemType Directory -Path (Join-Path $release 'bin') -Force | Out-Null
Copy-Item -LiteralPath $exe -Destination (Join-Path $release 'bin/PenumbraCoop.exe')
# Runtime Visual C++ x86 accanto all'exe (distribuzione locale ammessa da Microsoft).
$vs=& "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath
$crt=Get-ChildItem (Join-Path $vs 'VC\Redist\MSVC') -Recurse -Filter vcruntime140.dll | Where-Object { $_.FullName -match '\\x86\\Microsoft\.VC\d+\.CRT\\' -and $_.FullName -notmatch 'onecore' } | Select-Object -First 1
if(!$crt) {throw 'Runtime Visual C++ x86 non trovato'}
foreach($dll in @('vcruntime140.dll','msvcp140.dll')) { Copy-Item -LiteralPath (Join-Path $crt.DirectoryName $dll) -Destination (Join-Path $release "bin/$dll") }
Copy-Item -LiteralPath $launcher -Destination (Join-Path $release 'PenumbraCoopLauncher.exe')
foreach($file in @('README.md','BUILD.md','TESTS.md','THIRD_PARTY.md','LICENSE','upstream.json')) {
    Copy-Item -LiteralPath (Join-Path $root $file) -Destination (Join-Path $release $file)
}
Copy-Item -LiteralPath $EvidenceFile -Destination (Join-Path $release 'validation.json')
$source=Join-Path $release 'PenumbraOnlineCoop-source.zip'
& git -c "safe.directory=$gitRoot" -C $root archive --format=zip "--output=$source" HEAD -- .
if($LASTEXITCODE-ne0) {throw 'Source archive failed'}
$hashes=@()
Get-ChildItem -LiteralPath $release -File -Recurse | ForEach-Object {
    $hashes+=[ordered]@{file=$_.FullName.Substring($release.Length+1).Replace('\','/'); sha256=(Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash; bytes=$_.Length}
}
# Il protocollo si legge dal codice, così il manifest non resta indietro
$protocolMatch=[regex]::Match((Get-Content -LiteralPath (Join-Path $root 'game/network/NetSession.h') -Raw), 'ProtocolVersion\s*=\s*(\d+)')
if(-not $protocolMatch.Success) {throw 'ProtocolVersion not found in game/network/NetSession.h'}
$manifest=[ordered]@{version="$version-experimental"; protocol_version=[int]$protocolMatch.Groups[1].Value; source_commit=$revision; created_utc=[DateTime]::UtcNow.ToString('o'); full_campaign_certified=$false; files=$hashes}
$manifest | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $release 'manifest.json') -Encoding UTF8
$zip=Join-Path $packages ($name+'.zip')
Compress-Archive -LiteralPath $release -DestinationPath $zip
Write-Output $zip
Write-Output $release
Get-FileHash -LiteralPath $zip -Algorithm SHA256
