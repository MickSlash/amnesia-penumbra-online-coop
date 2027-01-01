# SPDX-License-Identifier: GPL-3.0-or-later
# Suite di regressione di Amnesia online a 2 giocatori: ogni prova è un processo
# a parte, con porte e profili propri, due alla volta (-Parallel). Una prova parte
# solo se resta memoria: ogni istanza del gioco impegna circa 600 MB, e quando
# Windows la finisce vanno in crash anche programmi che non c'entrano.
# Una prova non riuscita si ripete da sola, senza altre istanze: se allora passa
# l'esito è RETRY (la macchina era carica, o la prova è instabile), non PASS.
# Vengono chiusi solo i processi avviati dalle prove stesse.
param(
    [Parameter(Mandatory)][string]$GameDirectory,
    [string]$Executable,
    [string]$Out = "$PSScriptRoot/../../build/suite/$([DateTime]::Now.ToString('yyyyMMdd_HHmmss'))",
    [string[]]$Only = @(),
    [ValidateRange(1,4)][int]$Parallel = 2,
    [int]$TestMB = 1300,    # due istanze
    [int]$ReserveMB = 1200, # da lasciare sempre liberi
    [int]$TimeoutMinutes = 12
)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path -LiteralPath $Out).Path
$tests = [ordered]@{
    'recovery_migrate'   = 'RunRecoveryGameTest.ps1 -Mode migrate'
    'recovery_reconnect' = 'RunRecoveryGameTest.ps1 -Mode reconnect'
    'impaired_gate'      = 'RunImpairedNetworkTest.ps1 -StartMap 07_archives_cellar.map -Gate'
    'impaired'           = 'RunImpairedNetworkTest.ps1 -Media -Prediction'
    'campaign_start'     = 'RunCampaignStartTest.ps1'
    'campaign_media'     = 'RunGameSmoke.ps1 -Media'
    'steam_rejoin'       = 'RunSteamInviteTest.ps1 -Rejoin'
    'steam_invite'       = 'RunSteamInviteTest.ps1'
    'host_player'        = 'RunHostPlayerTest.ps1'
    'movement_stop'      = 'RunMovementStopTest.ps1'
    'replication'        = 'RunGameSmoke.ps1 -Replication'
    'prediction'         = 'RunGameSmoke.ps1 -Prediction -Replication'
    'snapshot_blackout'  = 'RunGameSmoke.ps1 -SnapshotBlackout -Replication'
    'enemy'              = 'RunGameSmoke.ps1 -Enemy'
    'levers'             = 'RunGameSmoke.ps1 -Levers -StartMap 05_wine_cellar.map'
    'lean'               = 'RunGameSmoke.ps1 -Lean'
    'door'               = 'RunGameSmoke.ps1 -Door'
    'effects'            = 'RunGameSmoke.ps1 -Effects'
    'flashback'          = 'RunGameSmoke.ps1 -Flashback'
    'stairs'             = 'RunGameSmoke.ps1 -Stairs'
    'level_door'         = 'RunGameSmoke.ps1 -LevelDoor'
    'spawn'              = 'RunGameSmoke.ps1 -Spawn'
    'fairness'           = 'RunGameSmoke.ps1 -Fairness'
    'input_gap'          = 'RunGameSmoke.ps1 -InputGap'
    'item_path'          = 'RunGameSmoke.ps1 -ItemPath'
    'break_held'         = 'RunGameSmoke.ps1 -BreakHeld'
    'break_held_urn'     = 'RunGameSmoke.ps1 -BreakHeld -HeldProp vase02_ghost_1 -StartMap 03_archives.map'
    'landing'            = 'RunLandingTest.ps1 -Parts 2'
    'online_menu'        = 'RunGameSmoke.ps1 -OnlineMenu'
    'transport'          = 'RunTransportTests.ps1'
    'crash_diag'         = 'RunCrashDiagnosticsTest.ps1'
}
if ($Only.Count -eq 1) { $Only = $Only[0] -split ',' }
foreach ($name in $Only) { if (!$tests.Contains($name)) { throw "Prova sconosciuta: $name" } }
$shell = (Get-Process -Id $PID).Path
$port = 27300
function Start-Test([string]$Name, [string]$Suffix = '') {
    $file, $rest = $tests[$Name] -split ' ', 2
    $path = Join-Path $PSScriptRoot $file
    $command = "& '$path' $rest"
    $parameters = (Get-Command $path).Parameters.Keys
    if ($parameters -contains 'GameDirectory') { $command += " -GameDirectory '$GameDirectory'" }
    if ($parameters -contains 'Port') { $command += " -Port $script:port"; $script:port += 200 }
    if ($Executable -and $parameters -contains 'Executable') { $command += " -Executable '$Executable'" }
    $log = Join-Path $Out "$Name$Suffix.txt"
    # Il codice di uscita vale solo se lo script lancia un'eccezione.
    $script = "`$ErrorActionPreference='Stop'; try { $command *>&1 | Out-File -Encoding utf8 '$log'; exit 0 } catch { `$_ | Out-String | Out-File -Append -Encoding utf8 '$log'; exit 1 }"
    $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($script))
    $process = Start-Process -FilePath $shell -ArgumentList '-NoProfile', '-ExecutionPolicy', 'Bypass', '-EncodedCommand', $encoded -WindowStyle Hidden -PassThru
    $null = $process.Handle
    [pscustomobject]@{ Name = $Name; Process = $process; Log = $log; At = [DateTime]::Now }
}
function Stop-Tree([int]$Id) {
    Get-CimInstance Win32_Process -Filter "ParentProcessId=$Id" | ForEach-Object { Stop-Tree $_.ProcessId }
    Stop-Process -Id $Id -Force -ErrorAction SilentlyContinue
}
function Complete-Test($Run) {
    if (!$Run.Process.HasExited) {
        if (([DateTime]::Now - $Run.At).TotalMinutes -lt $TimeoutMinutes) { return $null }
        Stop-Tree $Run.Process.Id; $Run.Process.WaitForExit()
        "Oltre $TimeoutMinutes minuti" | Out-File -Append -Encoding utf8 $Run.Log
        return 'FAIL'
    }
    if ($Run.Process.ExitCode -eq 0) { 'PASS' } else { 'FAIL' }
}
# Memoria impegnabile, meno quella che le prove appena avviate devono ancora prendere.
function Test-Memory($Running) {
    $free = (Get-CimInstance Win32_OperatingSystem).FreeVirtualMemory / 1KB
    $young = @($Running | Where-Object { ([DateTime]::Now - $_.At).TotalSeconds -lt 40 }).Count
    $free - $young * $TestMB -ge $TestMB + $ReserveMB
}
function Report([string]$Status, $Run) {
    $line = '{0} {1} {2}s' -f $Status, $Run.Name, [int]([DateTime]::Now - $Run.At).TotalSeconds
    Write-Output $line; $line | Add-Content -LiteralPath (Join-Path $Out 'summary.txt')
}
$queue = New-Object Collections.Queue
foreach ($name in $tests.Keys) { if (!$Only.Count -or $Only -contains $name) { $queue.Enqueue($name) } }
$started = [DateTime]::Now; $running = @(); $retry = @(); $failed = @(); $unstable = @(); $total = $queue.Count
while ($queue.Count -or $running.Count) {
    # Senza altre prove in corso si aspetta fino a un minuto che si liberi memoria.
    if (!$running.Count -and $queue.Count) { for ($i = 0; $i -lt 30 -and !(Test-Memory $running); $i++) { Start-Sleep -Seconds 2 }
        if (!(Test-Memory $running)) { throw 'Memoria insufficiente: chiudere altri programmi e ripetere.' } }
    while ($queue.Count -and $running.Count -lt $Parallel -and (Test-Memory $running)) { $running += Start-Test $queue.Dequeue(); Start-Sleep -Seconds 1 }
    $left = @()
    foreach ($run in $running) {
        $status = Complete-Test $run
        if (!$status) { $left += $run } elseif ($status -eq 'PASS') { Report 'PASS' $run } else { Report 'FAIL (in parallelo)' $run; $retry += $run.Name }
    }
    $running = $left; Start-Sleep -Milliseconds 500
}
foreach ($name in $retry) {
    $run = Start-Test $name '-retry'
    do { Start-Sleep -Milliseconds 500; $status = Complete-Test $run } until ($status)
    if ($status -eq 'PASS') { Report 'RETRY (passata da sola)' $run; $unstable += $name } else { Report 'FAIL' $run; $failed += $name }
}
$line = "Totale $total, passate al primo colpo $($total - $retry.Count), passate da sole $($unstable.Count), fallite $($failed.Count), $([int]([DateTime]::Now - $started).TotalMinutes) min. Registri: $Out"
Write-Output $line; $line | Add-Content -LiteralPath (Join-Path $Out 'summary.txt')
if ($failed.Count) { throw "Prove fallite: $($failed -join ', ')" }
