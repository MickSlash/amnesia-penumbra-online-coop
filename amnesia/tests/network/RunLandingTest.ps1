param(
    [Parameter(Mandatory=$true)][string]$GameDirectory,
    [string]$Executable = "$PSScriptRoot/../../amnesia/src/game/x64/Release/Lux.exe",
    [int]$Port = 27600,
    # Istanze in parallelo: ognuna controlla la sua parte delle 33 mappe.
    [ValidateRange(1,4)][int]$Parts = 3
)
# Punti di arrivo della campagna (cambi di livello e checkpoint): l'ospite messo
# accanto all'host deve stare dalla stessa parte dei muri e non cadere. Serve solo
# l'host: la prova crea il giocatore 2 senza rete.
$ErrorActionPreference = 'Stop'
$gamePath = (Resolve-Path -LiteralPath $GameDirectory).Path
$exePath = (Resolve-Path -LiteralPath $Executable).Path
$runPath = Join-Path (Resolve-Path -LiteralPath "$PSScriptRoot/../..").Path 'build/landing'
New-Item -ItemType Directory -Force -Path $runPath | Out-Null
$runId = [DateTime]::UtcNow.ToString('yyyyMMddHHmmss') + '_' + [Guid]::NewGuid().ToString('N').Substring(0,8)
$settings = Join-Path $runPath 'settings.cfg'
@'
<Main ShowMenu="false" ShowPreMenu="false" SaveConfig="false" DefaultProfileName="net_test" UpdateLogActive="false" />
<Graphics TextureQuality="2" Shadows="0" SSAOActive="false" />
<Engine LimitFPS="true" />
<Screen Width="640" Height="480" Display="0" FullScreen="false" Vsync="false" />
<Physics PhysicsAccuracy="2" UpdatesPerSec="60" />
<Sound Volume="0" />
'@ | Set-Content -LiteralPath $settings -Encoding utf8
$baseConfig = [IO.File]::ReadAllText((Join-Path $gamePath 'config/main_init.cfg'))
$names = 'AMNESIA_NET_ROLE','AMNESIA_NET_PORT','AMNESIA_NET_SMOKE_SECONDS','AMNESIA_NET_TEST_LANDING'
$saved = @{}; foreach ($name in $names) { $saved[$name] = [Environment]::GetEnvironmentVariable($name) }
$runs = @()
try {
    for ($part = 0; $part -lt $Parts; $part++) {
        $profile = "OnlineCoopLanding_${runId}_$part"
        $init = $baseConfig -replace 'MainSaveFolder\s*=\s*"[^"]*"', "MainSaveFolder = `"$profile`""
        $init = $init -replace 'DefaultMainSettings(SDL2)?\s*=\s*"[^"]*"', "DefaultMainSettings`$1 = `"$settings`""
        $initPath = Join-Path $runPath "$part-init.cfg"
        $init | Set-Content -LiteralPath $initPath -Encoding utf8
        $env:AMNESIA_NET_ROLE = 'host'; $env:AMNESIA_NET_PORT = [string]($Port + $part)
        $env:AMNESIA_NET_SMOKE_SECONDS = '600'; $env:AMNESIA_NET_TEST_LANDING = "$part/$Parts"
        $process = Start-Process -FilePath $exePath -WorkingDirectory $gamePath -ArgumentList $initPath -WindowStyle Hidden -PassThru
        $null = $process.Handle
        $runs += [pscustomobject]@{ Process = $process; Log = Join-Path ([Environment]::GetFolderPath('MyDocuments')) "Amnesia/$profile/hpl.log"; Part = $part }
    }
    $deadline = [DateTime]::UtcNow.AddSeconds(420)
    while (@($runs | Where-Object { !$_.Process.HasExited }).Count -and [DateTime]::UtcNow -lt $deadline) { Start-Sleep -Milliseconds 500 }
    $bad = @(); $checked = 0; $maps = 0
    foreach ($run in $runs) {
        if (!$run.Process.HasExited) { throw "Landing test timeout (part $($run.Part)): $($run.Log)" }
        if ($run.Process.ExitCode -ne 0) { throw "Game process exited with $($run.Process.ExitCode): $($run.Log)" }
        $log = [IO.File]::ReadAllText($run.Log); [IO.File]::WriteAllText((Join-Path $runPath "$($run.Part).log"), $log)
        $result = [regex]::Match($log, '(PASS|FAILED) landing checked=(\d+)')
        if (!$result.Success) { throw "Part $($run.Part) did not finish: $($run.Log)" }
        $checked += [int]$result.Groups[2].Value
        $maps += [regex]::Matches($log, 'Landing map done').Count
        $bad += [regex]::Matches($log, 'Landing BAD [^\r\n]*') | ForEach-Object { $_.Value }
    }
    $bad | ForEach-Object { Write-Output $_ }
    if ($maps -ne 33) { throw "Only $maps of 33 campaign maps checked" }
    if ($bad.Count) { throw "$($bad.Count) of $checked landings put the guest outside or let it fall" }
    Write-Output "PASS: $checked landings on 33 maps keep the guest beside the host"
} finally {
    foreach ($name in $names) { [Environment]::SetEnvironmentVariable($name, $saved[$name]) }
    foreach ($run in $runs) { if (!$run.Process.HasExited) { Stop-Process -Id $run.Process.Id -Force } }
}
