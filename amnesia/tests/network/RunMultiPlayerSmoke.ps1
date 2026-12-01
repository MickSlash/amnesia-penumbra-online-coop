param(
    [Parameter(Mandatory=$true)][string]$GameDirectory,
    [ValidateRange(2,4)][int]$Players = 4,
    [string]$Executable = "$PSScriptRoot/../../amnesia/src/game/x64/Release/Lux.exe",
    [int]$Port = 27240,
    [ValidatePattern('^[a-zA-Z0-9_-]+\.map$')][string]$StartMap = '02_entrance_hall.map',
    [ValidateRange(30,900)][int]$Duration = 70,
    # Condizioni di rete fra ogni client e l'host, con un relay UDP per client
    # (solo il traffico della prova): none (diretto), lan, rtt20, rtt50, rtt100,
    # rtt150, rtt200, loss1, loss3, loss5, jitter, asymmetric (client 1: RTT 20 ms,
    # client 2: RTT 80 ms, client 3: RTT 150 ms con il 3% di perdite).
    [ValidateSet('none','lan','rtt20','rtt50','rtt100','rtt150','rtt200','loss1','loss3','loss5','jitter','asymmetric')][string]$NetworkProfile = 'none',
    # Inviti Steam finti (AMNESIA_NET_TEST_STEAM_FAKE, porte UDP locali al posto
    # degli account): l'host apre la lobby, ogni client entra dalla richiesta di
    # Steam e passa per il ponte dei messaggi. Non equivale a account Steam reali.
    [switch]$SteamFake,
    # Lobby dal menu (AMNESIA_NET_TEST_LOBBY): tutti partono dal menu, i client
    # premono Pronto, l'host verifica il rifiuto dell'avvio, toglie il quarto
    # giocatore (con 3 o più) e avvia una nuova campagna per i presenti.
    [switch]$Lobby,
    # Dopo la prova party: salvataggio/caricamento con lo stato di ogni ospite,
    # cambio di livello, morte condivisa e rinascita (AMNESIA_NET_TEST_PARTY_CAMPAIGN).
    [switch]$Campaign,
    # Dopo la prova party: le 33 mappe della campagna, una dopo l'altra, con
    # mondo applicato e punto di comparsa valido per tutti (AMNESIA_NET_TEST_PARTY_MAPS).
    [switch]$Maps,
    # Con 3-4 giocatori: dopo la prova party il client 1 si chiude di colpo,
    # resta assente più di 45 s (gli altri continuano) e rientra dallo stesso PC
    # (stessa identità): riprende il suo posto.
    [switch]$Rejoin,
    # Modalità dei nickname sopra i compagni (0..3; -1 = quella del gioco).
    [ValidateRange(-1,3)][int]$Nameplates = -1,
    # Risoluzione della finestra dell'host (per esempio 1280x720) e screenshot
    # della lobby (con -Lobby).
    [ValidatePattern('^\d{3,4}x\d{3,4}$')][string]$HostResolution = '480x360',
    [switch]$Visual
)
# Prova con 2-4 istanze reali del gioco sullo stesso PC (protocollo 20):
# un host e fino a tre client, ognuno con il proprio profilo, nickname e log.
# I client si muovono con i propri comandi; l'host verifica corpi distinti e
# movimento di ogni ospite e che un nemico scelga come bersaglio ciascuno;
# ogni client verifica di ricevere tutti i giocatori e di vederli muoversi.
# Audio a zero, finestre piccole, impostazioni grafiche leggere; vengono chiusi
# solo i processi avviati da questa prova. Alla fine: metriche per giocatore.
$ErrorActionPreference = 'Stop'
$gamePath = (Resolve-Path -LiteralPath $GameDirectory).Path
$exePath = (Resolve-Path -LiteralPath $Executable).Path
$repoPath = (Resolve-Path -LiteralPath "$PSScriptRoot/../..").Path
if ($Rejoin -and $Players -lt 3) { throw 'Rejoin needs 3 or 4 players' }
$runPath = Join-Path $repoPath "build/multiplayer/p${Players}_$(if ($Lobby) { 'lobby' } elseif ($Rejoin) { 'rejoin' } elseif ($Maps) { 'maps' } elseif ($Campaign) { 'campaign' } elseif ($SteamFake) { 'steam' } else { $NetworkProfile })"
if ($SteamFake -and $NetworkProfile -ne 'none') { throw 'SteamFake uses the message bridge; choose NetworkProfile none' }
New-Item -ItemType Directory -Force -Path $runPath | Out-Null
$runId = [DateTime]::UtcNow.ToString('yyyyMMddHHmmss') + '_' + [Guid]::NewGuid().ToString('N').Substring(0,8)
# Profilo per client: ritardo in ogni direzione (ms), jitter (ms), un pacchetto
# perso ogni N (0 = nessuno).
function Get-Profile([int]$client) {
    switch ($NetworkProfile) {
        'lan'        { return @(1, 1, 0) }
        'rtt20'      { return @(10, 0, 0) }
        'rtt50'      { return @(25, 0, 0) }
        'rtt100'     { return @(50, 0, 0) }
        'rtt150'     { return @(75, 0, 0) }
        'rtt200'     { return @(100, 0, 0) }
        'loss1'      { return @(25, 0, 100) }
        'loss3'      { return @(25, 0, 33) }
        'loss5'      { return @(25, 0, 20) }
        'jitter'     { return @(25, 30, 0) }
        'asymmetric' { if ($client -eq 1) { return @(10, 2, 0) } elseif ($client -eq 2) { return @(40, 10, 0) } else { return @(75, 15, 33) } }
        default      { return $null }
    }
}
$relaySource = @'
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Net;
using System.Net.Sockets;
using System.Threading;
public static class CoopPartyRelay {
    class Pending { public byte[] Data; public EndPoint Target; public Socket Socket; public long Due; }
    // Un client: front = porta a cui si collega, server = porta dell'host.
    public static string Run(int front, int server, int delay, int jitter, int dropEvery, int seconds) {
        using(var a = new Socket(AddressFamily.InterNetwork, SocketType.Dgram, ProtocolType.Udp))
        using(var b = new Socket(AddressFamily.InterNetwork, SocketType.Dgram, ProtocolType.Udp)) {
            a.Bind(new IPEndPoint(IPAddress.Loopback, front)); b.Bind(new IPEndPoint(IPAddress.Loopback, 0));
            EndPoint host = new IPEndPoint(IPAddress.Loopback, server), client = null;
            var queue = new List<Pending>(); var clock = Stopwatch.StartNew(); var random = new Random(front);
            var buffer = new byte[65536]; long received = 0, dropped = 0, forwarded = 0;
            while(clock.ElapsedMilliseconds < seconds*1000L) {
                for(int side=0; side<2; ++side) {
                    var socket = side==0 ? a : b;
                    for(int count=0; count<64; ++count) {
                        EndPoint source = new IPEndPoint(IPAddress.Any, 0); int n;
                        try { if(socket.Available==0) break; n=socket.ReceiveFrom(buffer, ref source); }
                        catch(SocketException error) { if(error.SocketErrorCode==SocketError.ConnectionReset) continue; throw; }
                        if(side==0) client=source;
                        received++;
                        if((dropEvery>0 && received % dropEvery == 0) || queue.Count >= 4096) { dropped++; continue; }
                        EndPoint target = side==0 ? host : client; if(target==null) continue;
                        var data = new byte[n]; Array.Copy(buffer,data,n);
                        queue.Add(new Pending { Data=data, Target=target, Socket=side==0 ? b : a, Due=clock.ElapsedMilliseconds+delay+(jitter>0?random.Next(jitter+1):0) });
                    }
                }
                for(int i=0; i<queue.Count;) {
                    if(queue[i].Due>clock.ElapsedMilliseconds) { ++i; continue; }
                    var p=queue[i]; queue.RemoveAt(i);
                    try { p.Socket.SendTo(p.Data,p.Target); forwarded++; }
                    catch(SocketException error) { if(error.SocketErrorCode==SocketError.ConnectionReset) { dropped++; continue; } throw; }
                }
                Thread.Sleep(1);
            }
            return "received="+received+" forwarded="+forwarded+" dropped="+dropped+" oneWayDelayMs="+delay+" jitterMs="+jitter+" dropEvery="+dropEvery;
        }
    }
}
'@
$relayFile = Join-Path $runPath 'relay.cs'; $relaySource | Set-Content -LiteralPath $relayFile -Encoding utf8
$relayScript = Join-Path $runPath 'relay.ps1'
@'
param([string]$Source,[int]$Front,[int]$Server,[int]$Delay,[int]$Jitter,[int]$DropEvery,[int]$Duration)
$ErrorActionPreference='Stop'
Add-Type -Path $Source
[CoopPartyRelay]::Run($Front,$Server,$Delay,$Jitter,$DropEvery,$Duration)
'@ | Set-Content -LiteralPath $relayScript -Encoding utf8
$settingsPath = Join-Path $runPath 'settings.cfg'
@'
<Main ShowMenu="true" ShowPreMenu="false" SaveConfig="false" DefaultProfileName="net_test" UpdateLogActive="false" />
<Graphics TextureQuality="2" Shadows="0" SSAOActive="false" />
<Engine LimitFPS="true" />
<Screen Width="480" Height="360" Display="0" FullScreen="false" Vsync="false" />
<Physics PhysicsAccuracy="2" UpdatesPerSec="60" />
<Sound Volume="0" />
<Online AutoProfile="true" />
'@ | Set-Content -LiteralPath $settingsPath -Encoding utf8
$hostSettings = Join-Path $runPath 'host-settings.cfg'
$hostSize = $HostResolution.Split('x')
$hostText = [IO.File]::ReadAllText($settingsPath) -replace 'Width="480" Height="360"', "Width=`"$($hostSize[0])`" Height=`"$($hostSize[1])`""
$hostLobbySettings = Join-Path $runPath 'host-lobby-settings.cfg'
$hostText | Set-Content -LiteralPath $hostLobbySettings -Encoding utf8
($hostText -replace 'ShowMenu="true"', 'ShowMenu="false"') | Set-Content -LiteralPath $hostSettings -Encoding utf8
$baseConfig = [IO.File]::ReadAllText((Join-Path $gamePath 'config/main_init.cfg'))
$names = @('AMNESIA_NET_TEST_PANELS','AMNESIA_QA_LOBBY_SHOT','AMNESIA_QA_NAMEPLATE_SHOT','AMNESIA_NET_TEST_IDENTITY','AMNESIA_NET_NAMEPLATES','AMNESIA_NET_TEST_PARTY_CAMPAIGN','AMNESIA_NET_TEST_PARTY_MAPS','AMNESIA_NET_TEST_LOBBY','AMNESIA_NET_TEST_PREDICTION','AMNESIA_NET_ROLE','AMNESIA_NET_PORT','AMNESIA_NET_ADDRESS','AMNESIA_NET_SMOKE_SECONDS','AMNESIA_NET_TEST_MOVEMENT','AMNESIA_NET_TEST_PARTY','AMNESIA_NET_PLAYERS','AMNESIA_NET_NAME','AMNESIA_NET_TEST_STEAM_FAKE','AMNESIA_NET_TEST_STEAM_JOIN','AMNESIA_NET_TEST_STEAM_FRIEND','AMNESIA_STEAM_PRESENCE')
$saved = @{}; foreach ($name in $names) { $saved[$name] = [Environment]::GetEnvironmentVariable($name) }
$roles = @('host') + @(1..($Players-1) | ForEach-Object { "client$_" })
$logs = @{}; $processes = @(); $relays = @(); $instances = @{}
function Start-Instance([string]$role) {
    foreach ($entry in $instances[$role].Env.GetEnumerator()) { [Environment]::SetEnvironmentVariable($entry.Key, $entry.Value) }
    $style = if ($Visual) { 'Normal' } else { 'Hidden' }
    return Start-Process -FilePath $exePath -WorkingDirectory $gamePath -ArgumentList $instances[$role].Init -WindowStyle $style -PassThru
}
function Read-Log([string]$path) {
    if (!(Test-Path $path)) { return '' }
    $stream = [IO.File]::Open($path, 'Open', 'Read', 'ReadWrite')
    try { return (New-Object IO.StreamReader($stream)).ReadToEnd() } finally { $stream.Dispose() }
}
function Wait-Log([string]$role, [string]$marker, [int]$seconds) {
    $until = [DateTime]::UtcNow.AddSeconds($seconds)
    while ([DateTime]::UtcNow -lt $until) { if ((Read-Log $logs[$role]).Contains($marker)) { return $true }; Start-Sleep -Milliseconds 500 }
    return $false
}
$shellPath = (Get-Process -Id $PID).Path
try {
    foreach ($role in $roles) {
        $client = if ($role -eq 'host') { 0 } else { [int]$role.Substring(6) }
        $connectPort = $Port
        $profileValues = if ($client) { Get-Profile $client } else { $null }
        if ($profileValues) {
            $connectPort = $Port + 10 + $client
            $relay = Start-Process -FilePath $shellPath -WindowStyle Hidden -PassThru -ArgumentList @('-NoProfile','-File',$relayScript,'-Source',$relayFile,'-Front',$connectPort,'-Server',$Port,'-Delay',$profileValues[0],'-Jitter',$profileValues[1],'-DropEvery',$profileValues[2],'-Duration',($Duration+45)) -RedirectStandardOutput (Join-Path $runPath "relay$client.log") -RedirectStandardError (Join-Path $runPath "relay$client.err")
            $null = $relay.Handle; $relays += $relay
            Start-Sleep -Seconds 2
            if ($relay.HasExited) { throw "Relay $client failed to start" }
        }
        $profile = "OnlineCoopParty_${runId}_$role"
        $logs[$role] = Join-Path ([Environment]::GetFolderPath('MyDocuments')) "Amnesia/$profile/hpl.log"
        $init = $baseConfig -replace 'MainSaveFolder\s*=\s*"[^"]*"', "MainSaveFolder = `"$profile`""
        if ($Visual) { $init = $init -replace 'GameName\s*=\s*"[^"]*"', "GameName = `"Amnesia Online QA [$role]`"" }
        $init = $init -replace 'DefaultMainSettings(SDL2)?\s*=\s*"[^"]*"', "DefaultMainSettings`$1 = `"$(if ($role -eq 'host' -and !$Lobby) { $hostSettings } elseif ($role -eq 'host') { $hostLobbySettings } else { $settingsPath })`""
        if ($role -eq 'host' -and !$Lobby) { $init = $init -replace 'File\s*=\s*"00_rainy_hall.map"', "File = `"$StartMap`"" }
        $initPath = Join-Path $runPath "$role-init.cfg"
        $init | Set-Content -LiteralPath $initPath -Encoding utf8
        $envs = [ordered]@{
            'AMNESIA_NET_ROLE' = $(if ($role -eq 'host') { 'host' } else { 'client' })
            'AMNESIA_NET_PORT' = [string]$connectPort
            'AMNESIA_NET_ADDRESS' = '127.0.0.1'
            'AMNESIA_NET_SMOKE_SECONDS' = [string]$Duration
            'AMNESIA_NET_TEST_LOBBY' = $(if ($Lobby) { '1' } else { $null })
            'AMNESIA_NET_TEST_PARTY_CAMPAIGN' = $(if ($Campaign -and $role -eq 'host') { '1' } else { $null })
            'AMNESIA_NET_TEST_PARTY_MAPS' = $(if ($Maps -and $role -eq 'host') { '1' } else { $null })
            'AMNESIA_NET_TEST_MOVEMENT' = $(if ($role -ne 'host' -and !$Lobby) { '1' } else { $null })
            # Il movimento di prova passa dalla previsione, come quello di un giocatore:
            # le correzioni misurate sono quelle reali.
            'AMNESIA_NET_TEST_PREDICTION' = $(if ($role -ne 'host' -and !$Lobby) { '1' } else { $null })
            'AMNESIA_NET_TEST_PARTY' = $(if ($Lobby) { $null } else { '1' })
            'AMNESIA_NET_PLAYERS' = [string]$Players
            'AMNESIA_NET_NAME' = $(if ($role -eq 'host') { 'QAHost' } else { "QAGuest$client" })
            'AMNESIA_NET_TEST_STEAM_FAKE' = $(if ($SteamFake) { [string]($Port + 100 + $client) } else { $null })
            'AMNESIA_NET_TEST_STEAM_JOIN' = $(if ($SteamFake -and $client) { [string]($Port + 100) } else { $null })
            'AMNESIA_NET_TEST_STEAM_FRIEND' = $(if ($SteamFake -and !$client) { [string]($Port + 101) } else { $null })
            'AMNESIA_STEAM_PRESENCE' = $null
            'AMNESIA_NET_TEST_IDENTITY' = $(if ($client) { [string](1000 + $client) } else { $null })
            'AMNESIA_NET_NAMEPLATES' = $(if ($Nameplates -ge 0) { [string]$Nameplates } else { $null })
            'AMNESIA_QA_LOBBY_SHOT' = $(if ($Lobby -and $role -eq 'host') { Join-Path $runPath "lobby-$HostResolution.bmp" } else { $null })
            'AMNESIA_NET_TEST_PANELS' = $(if ($Nameplates -ge 1) { '1' } else { $null })
            'AMNESIA_QA_NAMEPLATE_SHOT' = $(if ($Nameplates -ge 1) { Join-Path $runPath "$role-nameplate.bmp" } else { $null })
        }
        $instances[$role] = @{ Init = $initPath; Env = $envs }
        $processes += Start-Instance $role
        # L'host carica la mappa prima che arrivino gli ospiti; poi uno alla volta.
        Start-Sleep -Seconds $(if ($role -eq 'host') { 4 } else { 2 })
    }
    if ($Rejoin) {
        if (!(Wait-Log 'host' "PASS party host players=$Players" 120)) { throw 'Party did not start before the rejoin test' }
        Start-Sleep -Seconds 3
        Copy-Item $logs['client1'] (Join-Path $runPath 'client1-first.log') -Force
        Stop-Process -Id $processes[1].Id -Force   # il client 1 si chiude di colpo
        if (!(Wait-Log 'host' 'Player 2 absent; the campaign continues' 80)) { throw 'Host did not mark player 2 absent after 45 s' }
        Write-Output 'PASS: player 2 crashed; after 45 s the host marks it absent and the campaign continues'
        Start-Sleep -Seconds 8
        $absentAt = (Read-Log $logs['host']).IndexOf('Player 2 absent')
        $after = (Read-Log $logs['host']).Substring($absentAt)
        $values = [regex]::Matches($after, 'id3_moved_m=([0-9.]+)') | ForEach-Object { $_.Groups[1].Value } | Select-Object -Unique
        if (@($values).Count -lt 2) { throw 'Player 3 did not keep moving while player 2 was absent' }
        Write-Output "PASS: player 3 kept moving while player 2 was absent ($(@($values).Count) different positions)"
        $processes[1] = Start-Instance 'client1'
        if (!(Wait-Log 'host' 'Partner reconnected; rebuilding authoritative baseline player=2 (was absent)' 90)) { throw 'Returning player 2 did not get its slot back' }
        if (!(Wait-Log 'client1' "PASS party client id=2 players=$Players" 120)) { throw 'Returning player 2 did not receive the running game' }
        Write-Output 'PASS: player 2 restarted from the same PC, got slot 2 back and the running game'
    }
    $deadline = [DateTime]::UtcNow.AddSeconds($Duration + 60)
    while (@($processes | Where-Object { !$_.HasExited }).Count -gt 0 -and [DateTime]::UtcNow -lt $deadline) { Start-Sleep -Milliseconds 250 }
    foreach ($p in $processes) {
        if (!$p.HasExited) { throw 'Multiplayer smoke timeout; inspect runtime logs' }
        $p.Refresh()
        if ($p.ExitCode -ne 0) { throw "Game process exited with $($p.ExitCode)" }
    }
    $culture = [Globalization.CultureInfo]::InvariantCulture
    foreach ($role in $roles) {
        $log = [IO.File]::ReadAllText($logs[$role])
        [IO.File]::WriteAllText((Join-Path $runPath "$role.log"), $log)
        if (!$log.Contains('Protocol handshake accepted') -or !$log.Contains('Smoke test finished')) { throw "$role did not finish a handshake and clean exit: $($logs[$role])" }
        if ($Lobby) {
            if ($log.Contains('FAIL lobby')) { throw "$role lobby failure: " + ([regex]::Match($log, 'FAIL lobby[^
]*').Value) }
            if ($role -eq 'host') {
                if (!$log.Contains('start refused while not ready')) { throw 'Host did not refuse the start before everyone was ready' }
                $match = [regex]::Match($log, 'PASS lobby host players=(\d)')
                if (!$match.Success) { throw 'Host did not start the campaign for everyone from the lobby' }
                Write-Output "PASS: host refused the start while not ready$(if ($Players -ge 3) { ", removed player $Players" }) and started the campaign for $($match.Groups[1].Value) players"
            } elseif ($Players -ge 3 -and $role -eq "client$($Players-1)") {
                if (!$log.Contains('PASS lobby client removed by the host')) { throw "$role was not removed by the host" }
                Write-Output "PASS: $role removed from the lobby by the host and back to the menu"
            } else {
                $match = [regex]::Match($log, 'PASS lobby client id=(\d) joined the campaign')
                if (!$match.Success) { throw "$role did not join the campaign from the lobby" }
                Write-Output "PASS: $role (player $($match.Groups[1].Value)) pressed Ready and joined the campaign"
            }
            continue
        }
        if ($SteamFake) {
            $marker = if ($role -eq 'host') { 'Steam lobby and relay bridge started' } else { 'Connecting to the host through Steam' }
            if (!$log.Contains($marker)) { throw "$role did not use the Steam lobby and message bridge" }
            Write-Output "PASS: $role through the fake Steam lobby and message bridge"
        }
        if ($role -eq 'host') {
            if (!$log.Contains("PASS party host players=$Players")) { throw "Host did not see $($Players-1) guests with distinct bodies moving" }
            if (!$log.Contains('PASS party enemy targets every player')) { throw 'Enemy did not target every player' }
            Write-Output "PASS: host sees $($Players-1) guests with distinct bodies moving on their own input"
            Write-Output "PASS: enemy targets every player"
            if (!$log.Contains('PASS party every guest picked up its own item') -or $log.Contains('FAIL party item')) { throw 'Not every guest picked up its own item' }
            Write-Output "PASS: every guest picked up its own item (interaction routed to the right player)"
            if ($log.Contains('FAIL party campaign')) { throw ('Party campaign: ' + [regex]::Match($log, 'FAIL party campaign[^
]*').Value) }
            if ($Campaign) {
                foreach ($marker in @('PASS party save/load kept every guest''s own state','PASS party level change with every guest','PASS party shared death and revival for every player')) {
                    if (!$log.Contains($marker)) { throw "Missing: $marker" }
                }
                Write-Output 'PASS: save/load kept every guest''s state; level change and shared death/revival with every player'
            }
            if ($Maps) {
                $done = [regex]::Matches($log, 'Party map (\d+)/33 (\S+) players=\d+ seconds=([0-9.]+)')
                foreach ($m in $done) { Write-Output ("MAP: " + $m.Groups[1].Value + "/33 " + $m.Groups[2].Value + " " + ([double]::Parse($m.Groups[3].Value, $culture)).ToString('0.0', $culture) + ' s') }
                if (!$log.Contains('PASS party loaded every campaign map')) { throw "Only $($done.Count) of 33 campaign maps loaded for every player" }
                Write-Output 'PASS: all 33 campaign maps loaded with every player in the world'
            }
            $perf = [regex]::Matches($log, 'Replication role=host average_us=(\d+) max_us=(\d+)') | Select-Object -Skip 1
            if ($perf.Count) { Write-Output ("METRIC: host replication average_us=" + [int](($perf | ForEach-Object { [int]$_.Groups[1].Value } | Measure-Object -Average).Average) + " max_us=" + (($perf | ForEach-Object { [int]$_.Groups[2].Value } | Measure-Object -Maximum).Maximum)) }
        } else {
            $match = [regex]::Match($log, "PASS party client id=(\d) players=$Players")
            if (!$match.Success) { throw "$role did not receive and see every player" }
            if (!$Lobby -and !$Rejoin -and !$log.Contains('[NET/BUGMARK] player=')) { throw "$role did not write the F9 bug marker" }
            Write-Output "PASS: $role (player $($match.Groups[1].Value)) receives $Players players and sees the others move"
            $rtt = [regex]::Matches($log, '\[NET/STATS\] rtt_ms=(\d+) rtt_variance_ms=(\d+) reliable_loss_per_mille=(\d+)') | Select-Object -Skip 1
            $pred = [regex]::Matches($log, 'poses=(\d+) over_2cm=(\d+) over_10cm=(\d+) mean_cm=([0-9.]+) max_cm=([0-9.]+)')
            $gaps = [regex]::Matches($log, 'Player state intervals average_ms=(\d+) max_ms=(\d+)')
            $line = "METRIC: $role"
            if ($rtt.Count) { $line += " rtt_ms=" + [int](($rtt | ForEach-Object { [int]$_.Groups[1].Value } | Measure-Object -Average).Average) + " rtt_var_ms=" + [int](($rtt | ForEach-Object { [int]$_.Groups[2].Value } | Measure-Object -Average).Average) + " loss_per_mille_max=" + (($rtt | ForEach-Object { [int]$_.Groups[3].Value } | Measure-Object -Maximum).Maximum) }
            if ($pred.Count) {
                $poses = ($pred | ForEach-Object { [int]$_.Groups[1].Value } | Measure-Object -Sum).Sum
                $over2 = ($pred | ForEach-Object { [int]$_.Groups[2].Value } | Measure-Object -Sum).Sum
                $over10 = ($pred | ForEach-Object { [int]$_.Groups[3].Value } | Measure-Object -Sum).Sum
                $max = ($pred | ForEach-Object { [double]::Parse($_.Groups[5].Value, $culture) } | Measure-Object -Maximum).Maximum
                $line += " prediction_poses=$poses corrections_over_2cm=$over2 over_10cm=$over10 max_correction_cm=" + $max.ToString('0.0', $culture)
            }
            if ($gaps.Count) { $line += " snapshot_gap_avg_ms=" + $gaps[$gaps.Count-1].Groups[1].Value + " snapshot_gap_max_ms=" + (($gaps | ForEach-Object { [int]$_.Groups[2].Value } | Measure-Object -Maximum).Maximum) }
            Write-Output $line
        }
    }
    if ($Nameplates -ge 1) {
        $plates = foreach ($role in $roles) { [regex]::Matches([IO.File]::ReadAllText((Join-Path $runPath "$role.log")), 'Nameplate shown for player (\d) name=(\S+) mode=\d distance_m=([0-9.]+) color=([0-9.,]+)') | ForEach-Object { "${role}: player $($_.Groups[1].Value) '$($_.Groups[2].Value)' at $($_.Groups[3].Value) m colour $($_.Groups[4].Value)" } }
        # A due giocatori l'host resta fermo e il client lo inquadra di rado:
        # nessun nickname è un avviso, non un errore.
        if (!$plates -and $Players -ge 3) { throw 'No nameplate was drawn' }
        if (!$plates) { Write-Output 'WARN: no nameplate was drawn (two players: the host rarely comes into view)' }
        foreach ($line in $plates) { Write-Output "NAMEPLATE: $line" }
    }
    foreach ($r in $relays) { if (!$r.HasExited) { $r.WaitForExit(60000) | Out-Null } }
    for ($i = 1; $i -lt $Players; ++$i) { $relayLog = Join-Path $runPath "relay$i.log"; if (Test-Path $relayLog) { Write-Output ("RELAY client${i}: " + ((Get-Content $relayLog) -join ' ')) } }
    Write-Output "PASS: $Players real game instances, $(if ($SteamFake) { 'fake Steam invites' } else { "network profile $NetworkProfile" }) ($runPath)"
} finally {
    foreach ($p in $processes) { if (!$p.HasExited) { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue } }
    foreach ($r in $relays) { if (!$r.HasExited) { Stop-Process -Id $r.Id -Force -ErrorAction SilentlyContinue } }
    foreach ($name in $names) { [Environment]::SetEnvironmentVariable($name, $saved[$name]) }
}
