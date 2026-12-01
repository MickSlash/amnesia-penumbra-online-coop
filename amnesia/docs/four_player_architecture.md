# Amnesia online co-op fino a 4 giocatori: architettura

Documento della versione 0.7.0 (protocollo 20). Descrive come la mod a due
giocatori della 0.6.3 è stata estesa a 2, 3 o 4 giocatori, le dipendenze dal
codice dello schermo diviso originale e i rischi che restano.

## Punto di partenza

La mod di Amnesia nasce da un co-op locale a schermo diviso per due giocatori,
poi portato online:

- `gpBase->mpPlayer` è P1 (l'host, o il giocatore locale sul client);
- `gpBase->mpPlayer2` è un secondo `cLuxPlayer` completo (indice 1) con il
  proprio corpo Newton, telecamera, lanterna e avatar. Sull'host lo muovono gli
  input del client, sul client rappresenta l'host;
- la sessione di rete (`online::Session`) accetta un solo peer, lo snapshot
  porta esattamente due giocatori.

L'audit dei riferimenti al secondo giocatore (circa 1.100 in una trentina di
file) li divide così:

| Gruppo | File principali | Trattamento |
| --- | --- | --- |
| Schermo diviso locale (viewport, HUD, pad, input grezzo, menu doppi) | `LuxInputHandler`, `LuxMapHandler` (viewport e post-effetti), `LuxMainMenu*`, `ImGuiDebugMenu` | Invariato: non serve online |
| Giocatore remoto e rete | `LuxNetwork*`, `network/*` | Generalizzato a N collegamenti |
| Sistemi che scorrono "entrambi i giocatori" | `LuxEnemy`, `LuxMapHelper::ShapeDamage`, `LuxTypes` (trigger), `LuxEntity` (sguardi), aree (`Liquid`, `SlimeDamage`, `Sticky`, `Insanity`), morte (`LuxPlayerHelpers`), inventario, rendering degli avatar | Generalizzati con `CoopPlayers()` |
| Codice che usa solo `gpBase->mpPlayer` (porte, leve, ruote, cassetti, raccolta, script) | `LuxProp_*`, funzioni di script | Invariato: funziona per ogni giocatore tramite lo scambio act-as |
| Codifiche 0/1 del "giocatore che agisce" | trigger, timer | ID del giocatore (1..4) |
| Salvataggio di P2 | `LuxSaveHandler`, `LuxSavedGameTypes` | Vedi "Salvataggi" |

## Strategia scelta

### Collegamenti per ospite e scambio di P2

Un rifacimento totale del giocatore (P1..P4 come entità permanenti in tutti i
sistemi) avrebbe toccato tutto il codice dello schermo diviso con un rischio
alto per la versione a due giocatori. La scelta è un contesto per ospite
legato a turno:

- `cLuxNetLink` raccoglie tutto lo stato host-ospite che nella 0.6.3 era in
  `cLuxNetwork` (sessione, epoch della mappa, sequenze, code di input e azioni,
  ciò che è già stato mandato di mondo, media, luci, inventario e diario,
  ripresa, schermata di caricamento, roster della lobby);
- `cLuxNetwork` eredita da `cLuxNetLink`: il collegamento "legato" sono i suoi
  campi, gli altri sono parcheggiati in `mLinks`. `Bind(i)` scambia i dati
  (scambi O(1) di contenitori) e scambia `gpBase->mpPlayer2` con il giocatore
  di quell'ospite;
- fuori dai cicli resta legato il primo ospite (ID 2): con due giocatori il
  codice esegue esattamente il percorso della 0.6.3;
- `ForEachLink` lega a turno ogni ospite e poi ripristina il legame precedente
  (sicuro anche se annidato); `EachLink` scrive nello stato di ogni ospite senza
  cambiare legame (eventi di presentazione, suoni, schermata di caricamento,
  roster), quindi è sicuro anche durante l'input di un ospite.

Ogni giocatore è simulato una volta per tick: `cLuxMapHandler::Update` chiama
`cLuxNetwork::UpdateRemotePlayers`, che per ogni ospite applica il suo input
(`ApplyRemotePlayerInput`) e aggiorna il suo giocatore. Gli input di un ospite
arrivano solo alla sua `Session` (il peer ENet è legato alla sessione dal
`HostTransport`), quindi un client non può agire per un altro: i messaggi non
portano un ID scelto dal client.

### Registro dei giocatori

- `CoopPlayers(out, max)` (in `LuxBase.h`) restituisce tutti i giocatori della
  partita: P1, il giocatore spostato da un act-as, P2 e i giocatori degli altri
  ospiti (host) o i loro avatar (client), senza duplicati;
- `CoopPlayerId(player)` dà l'ID stabile 1..4 (1 l'host), anche durante uno
  scambio act-as; `CoopPlayerById(id)` fa il contrario;
- l'ID di rete è assegnato dal `Welcome` (2..4) ed è legato all'identità a 64
  bit del client: chi rientra riprende lo stesso ID e lo stesso `cLuxPlayer`
  (stato conservato), gli altri non cambiano identità;
- `PlayerAbsent(player)`: con 3-4 giocatori un ospite uscito o scollegato da più
  di 45 s resta fermo nel mondo per il rientro ma non è più un bersaglio, non
  blocca i trigger di gruppo e non ferma la campagna degli altri.

### Scambio act-as annidabile

`cLuxPlayer::CoopBeginActAs/CoopEndActAs` puntano `gpBase->mpPlayer` al
giocatore che ha attivato uno script. Il valore precedente di "giocatore
spostato" ora è in una pila: un callback annidato non perde più P1.

## Rete (protocollo 20)

| Elemento | 0.6.3 (protocollo 19) | 0.7.0 (protocollo 20) |
| --- | --- | --- |
| Host | una `Session` con il proprio socket, 1 peer | 2 giocatori: identico; 3-4: `HostTransport` con un socket e una `Session` per ospite |
| Welcome | ID 2 fisso | ID 2..4 assegnato dall'host |
| Snapshot e Life | 159 byte, 2 giocatori | 18 + 72 byte per giocatore (2..4, 162 byte a due), ogni giocatore con il suo ID; `players[0]` l'host, `players[1]` il destinatario, poi gli altri ospiti |
| Peer | pronto, porta | pronto, porta, nickname |
| Lobby | - | roster: fase, capienza, per giocatore ID, pronto, collegato, ping, nickname |
| Presentation | destinatario 0/1/2 | 0 = tutti, altrimenti l'ID |
| Espulsione | - | motivo di disconnessione dedicato: il client torna al menu senza riprovare |

Ogni ospite ha la propria `Session`: sequenze di input, coda dei comandi con
buffer contro il jitter, RTT, timeout, handshake, barriera MapReady/WorldReady,
code affidabili e controllo della pressione (`BulkReady`) restano per peer, come
nella 0.6.3 per l'unico client. Un ospite lento riempie solo le proprie code.

La simulazione dell'host non aspetta nessuno durante il gioco; aspetta tutti
nelle barriere della campagna (caricamento di una mappa e applicazione del
mondo), come nella 0.6.3 aspettava il client. Un ospite che non riesce a
caricare entro 45 s viene staccato (la sessione resta per il rientro).

Le build incompatibili sono rifiutate al collegamento (versione di ENet nella
connessione e intestazione di ogni messaggio): una 0.6.x non si collega a una
0.7.

## Lobby

Il menu online nativo è diventato una lobby: nickname, capienza (2, 3 o 4),
quattro posti con ruolo, nickname, Pronto/Non pronto, ping e stato nel colore
del giocatore; l'host può togliere un giocatore e avviare una nuova campagna o
continuare il salvataggio. I controlli sono lato host (`StartAllowed`): ruolo
host, almeno due giocatori, tutti i presenti pronti, salvataggio esistente. Un
client non ha un messaggio per avviare: solo l'host può farlo.

## Identificazione

- Colori tenui: 1 beige/oro, 2 blu, 3 verde, 4 bordeaux.
- Nickname sopra il compagno (`Online/Nameplates`): 0 nascosto, 1 sempre se in
  vista (25 m), 2 solo guardandolo da vicino (15 m, predefinito), 3 entro 8 m.
  Si mostra solo se la testa è visibile: il raggio si ferma su muri e porte
  chiuse come la vista dei nemici.
- F6 (tenuto): elenco dei compagni con ruolo, vivo/morto, collegato, ping; nessuna
  posizione.
- Modelli: tutti i giocatori usano l'avatar della 0.6.3; nessun nuovo asset.

## Sistemi generalizzati

- **Nemici**: bersaglio fra tutti i giocatori vivi e presenti con la regola
  originale estesa (il più vicino in modo netto vince, altrimenti scelta casuale
  fra i comparabili alla prima scoperta, poi resta); vista, FOV, bagliore,
  allucinazioni, terrore e flashback su tutti. Il danno resta per posizione.
- **Trigger**: le aree "Player" scattano per il primo giocatore che entra (uno
  qualunque dei 4); quelli che chiudono la strada alle spalle
  (`CoopCallbackNeedsAllPlayers`, oggi `07_archives_cellar`/`PastFirstGate`)
  aspettano tutti i presenti, con una maschera per ID. Il "giocatore che agisce"
  di trigger e timer è l'ID.
- **Morte**: condivisa come nella 0.6.3, ora per tutti: chiunque muoia, muoiono
  tutti e tutti rinascono al checkpoint.
- **Collisioni fra giocatori**: nessuna, con una lista di corpi da attraversare
  nel motore (`iCharacterBody::SetIgnoreBodies`), anche nella previsione del
  client. Restano le collisioni con mondo, porte, oggetti e nemici.
- **Inventario**: condiviso e autorevole sull'host come nella 0.6.3.

## Salvataggi e ripresa

- Il salvataggio della 0.6.3 contiene P1 e P2; la 0.7.0 aggiunge
  `mvExtraPlayers`: per ogni ospite oltre il primo l'ID, l'identità del PC e
  lo stato del giocatore (posizione, salute, sanità, olio, acciarini, lanterna,
  accovacciamento, terrore). I salvataggi della 0.6.3 non lo hanno e si
  caricano come prima. Lo stato momentaneo (un'azione in corso) non viene
  salvato per questi giocatori: `cLuxPlayer_SaveData` lo possiede e le copie
  del contenitore lo libererebbero due volte.
- Al caricamento lo stato torna al giocatore con la stessa identità o, se
  non c'è, a quello con lo stesso ID; chi non è ancora rientrato lo riceve
  quando entra nel mondo e lo conserva nei salvataggi successivi.
- In partita il posto di un ospite scollegato resta suo (stessa identità,
  stesso ID, stesso `cLuxPlayer`). Con 3-4 giocatori, dopo 45 s è assente:
  la campagna continua per gli altri e, se non ci sono posti liberi, un PC con
  un'identità nuova può prendere quel posto ereditandone il giocatore.
- Con due giocatori la pausa e il recupero restano quelli della 0.6.3.

## Limiti e rischi

- **Migrazione dell'host**: solo a due giocatori. Con 3-4 è disattivata (due
  client potrebbero promuoversi insieme) e l'host non cattura checkpoint per
  essa.
- **Inviti Steam**: il ponte crea già un socket locale per ogni utente e la
  lobby ha tanti posti quanti giocatori; la prova automatica usa il Steam finto,
  non quattro account reali.
- **Funzioni "Player2" degli script delle storie personalizzate**: valgono per
  il primo ospite; le storie originali non le usano.
- **Costo sull'host**: la replica del mondo viene preparata per ogni ospite.
- I punti dello schermo diviso locale restano a due giocatori per scelta.
