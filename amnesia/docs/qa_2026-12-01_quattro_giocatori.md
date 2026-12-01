# QA 1 dicembre 2026: Amnesia online da 2 a 4 giocatori (0.7.0 RC, protocollo 20)

Branch `feature/amnesia-four-player-coop`, partita da `main` (bcd5781, Amnesia
0.6.3, protocollo 19). Tutte le prove su un PC (Windows 11, GPU AMD), istanze
reali del gioco con audio a zero e finestre piccole. Architettura:
[four_player_architecture.md](four_player_architecture.md).

## Stati usati

- **VERIFIED WITH n REAL CLIENTS**: n istanze reali del gioco (host compreso)
  sullo stesso PC, con prova automatica.
- **STEAM FAKE VERIFIED**: con `AMNESIA_NET_TEST_STEAM_FAKE` (porte UDP al
  posto degli account; lobby, richiesta di ingresso e ponte dei messaggi sono il
  codice vero).
- **AUTOMATED TEST ONLY**: solo prove automatiche, nessuna partita a mano.
- **IMPLEMENTED / UNVERIFIED**: scritto e compilato, senza prova.
- **BLOCKED**: serve qualcosa che non posso fare da solo.

Nessuna voce è VERIFIED ON TWO PHYSICAL PCS, REAL STEAM VERIFIED o provata da
quattro persone.

## Baseline della 0.6.3 e regressione a due giocatori

Suite di 28 prove (trasporto, replica, previsione, nemici, leve, inclinazione,
porte, effetti, flashback, scale, porte di livello, spawn, equità, buchi di
input, percorsi degli oggetti, menu, rete disturbata, cancello di
`07_archives_cellar`, host, arresto, ripresa, migrazione, inizio campagna,
inviti Steam finti e rientro).

| Build | PASS | FAIL |
| --- | --- | --- |
| 0.6.3 (prima delle modifiche) | 25 | 3: `enemy`, `effects`, `host_player`* |
| 0.7.0 RC, prima tappa | 26 | 2: `enemy`, `effects` |
| 0.7.0 RC, build finale | 25 | 3: `enemy`, `effects`, `movement_stop`** |

\* `host_player` nella baseline ha usato il client di test già ricompilato con il
protocollo 20 contro il gioco della 0.6.3: non è un difetto della 0.6.3. Con la
0.7.0 passa. `enemy` (il Grunt si muove ma non colpisce entro i 60 s) ed
`effects` (manca la pietra emotiva attesa dalla prova) falliscono uguali
prima e dopo: difetti preesistenti delle prove, non regressioni.

\*\* `movement_stop` è fallita una volta leggendo la telemetria di prova a
metà ("Missing live position telemetry" dopo 10 s); ripetuta tre volte da
sola: 3 PASS su 3.

### Fluidità a due giocatori (prova `prediction`, rete locale)

Correzioni della previsione del client su circa 1.500 pose per esecuzione.

| Esecuzione | Oltre 2 cm | Oltre 10 cm | Massima |
| --- | --- | --- | --- |
| 0.6.3 (4 esecuzioni) | 19, 56, 15, 26 | 0, 2, 0, 0 | 6,1 / 12,1 / 5,6 / 6,6 cm |
| 0.7.0 RC (4 esecuzioni) | 42, 13, 28, 23 | 0, 0, 0, 0 | 9,7 / 5,7 / 6,9 / 5,7 cm |

Le distribuzioni si sovrappongono: nessuna regressione misurabile. Costo della
replica sull'host con un ospite: 271-273 µs (0.6.3) e 277-294 µs (0.7.0).

Rete disturbata (`impaired`, RTT circa 185 ms, perdite): 0.6.3 53 correzioni
oltre 2 cm, 4 oltre 10 cm, massima 25,7 cm; 0.7.0 74, 6, 27,2 cm (una
esecuzione per parte).

## Prove a 3 e 4 istanze (`RunMultiPlayerSmoke.ps1`)

| Prova | Esito |
| --- | --- |
| 4 giocatori, rete locale | PASS: corpi distinti, ognuno si muove con i propri comandi, ogni client riceve 4 giocatori e vede gli altri muoversi, il nemico sceglie come bersaglio ciascuno (sonda con un giocatore vicino e gli altri lontani), ogni ospite raccoglie il proprio acciarino e il punto va a lui |
| 3 giocatori, rete locale | PASS (stesse verifiche) |
| 4 giocatori, inviti Steam finti (`-SteamFake`) | PASS: lobby, richiesta di ingresso e ponte dei messaggi per 3 amici |
| Lobby a 4 dal menu (`-Lobby`) | PASS: roster con nickname e pronto su tutte le istanze, avvio rifiutato finché non sono tutti pronti, il quarto giocatore tolto torna al menu ("L'host ti ha tolto dalla lobby"), nuova campagna dal pulsante del menu per i 3 presenti |
| 4 giocatori, latenze asimmetriche (`-NetworkProfile asymmetric`) | PASS dopo la correzione qui sotto |
| Campagna a 4 (`-Campaign`) | PASS: salvataggio e caricamento conservano lo stato di ogni ospite (giocatore 2 nel posto di P2, 3 e 4 riconosciuti per identità del PC), cambio di livello con tutti nel mondo nuovo, morte di un ospite: muoiono tutti e rinascono insieme |
| 33 mappe della campagna a 4 (`-Maps`) | PASS: tutte caricate in 175 s, per ognuna tutti gli ospiti con il mondo applicato e un corpo entro 2 m dall'host (3-7 s per mappa) |
| Rientro a 3 (`-Rejoin`) | PASS: il client del giocatore 2 si chiude di colpo; dopo 45 s l'host lo segna assente e la campagna continua (il giocatore 3 continua a muoversi); riavviato dallo stesso PC riprende il posto 2 e la partita in corso |
| Nickname e colori (`-Nameplates 1` e `2`) | PASS: nickname disegnati con il nome e il colore giusti (host beige/oro, 2 blu, 3 verde) sia in modalità "sempre se in vista" sia in quella predefinita "guardando il compagno"; screenshot controllati a occhio: nome sopra lo stickman del colore del giocatore |
| Segnale di bug F9 | PASS: una riga `[NET/BUGMARK]` e uno screenshot per istanza |
| Elenco dei compagni (F6) e statistiche (F7) | PASS: screenshot controllato a occhio (nomi, ruoli, vivo, ping, FPS, RTT) |
| Lobby a 1280x720 e 1920x1080 | Screenshot controllati a occhio: finestra nativa, posti colorati, Rimuovi, nessun testo sovrapposto. Trovato e corretto: il campo Nickname vuoto e Giocatori fermo a 2 (il menu nasce prima che la rete legga i valori salvati) |
| `NetworkTests` (protocollo) | 23 PASS, compresa una prova UDP reale con tre posti e due aperti: ID 2 e 3, terzo rifiutato, input isolati per ospite, roster, rientro con lo stesso ID |

Le prove guidano i giocatori con comandi di prova (movimento, mira, clic), non
con mouse e tastiera: sono test automatici, non partite.

### Latenze asimmetriche

Relay UDP per client (solo il traffico della prova): client 1 a 10 ms per
direzione, client 2 a 40 ms con jitter di 10 ms, client 3 a 75 ms con jitter di
15 ms e un pacchetto perso ogni 33.

| Giocatore | RTT misurato | Correzioni oltre 2 cm | Oltre 10 cm | Pausa massima fra snapshot |
| --- | --- | --- | --- | --- |
| 2 | 65 ms | 228 su 4.326 pose | 14 | 149 ms |
| 3 | 142 ms | 146 su 3.395 | 8 | 150 ms |
| 4 | 221 ms (perdite 0,1%) | 158 su 3.321 | 38 | 150 ms |

Le correzioni massime (1-3 m) sono lo spostamento voluto che la prova fa prima
della raccolta. Il client peggiore non rallenta gli altri: pause e code degli
altri ospiti uguali alla prova senza relay (le pause di 130-150 ms vengono dalle
4 istanze sullo stesso PC). Costo della replica sull'host: 0,1-0,3 ms con un
ospite, 0,5 ms con due, 0,8-1,1 ms con tre (massimi isolati 6-21 ms all'arrivo
di un ospite o a un caricamento).

### Difetti trovati e corretti con queste prove

- **Avviso di caricamento prima del Welcome**: all'arrivo di un ospite l'host
  annuncia la mappa e manda tre copie non sequenziate dell'avviso di
  caricamento; con pacchetti in disordine una arrivava prima del Welcome e il
  client chiudeva il collegamento. Difetto già nella 0.6.3, mai visto senza
  jitter. Il client non ancora pronto ora la ignora (prova in `NetworkTests`).
- **Salvataggio con 4 giocatori**: heap corrotto al salvataggio automatico,
  perché la copia dei dati di salvataggio dei giocatori 3-4 liberava due volte
  lo stato del giocatore. Corretto (gli ospiti oltre P2 si salvano in stato
  normale).
- **Lobby**: le sessioni dei posti 3-4 nascevano "pronte"; il messaggio di
  rimozione non compariva. Corretti.
- **Nickname al bordo dello schermo**: da vicinissimo il testo usciva in
  parte dall'inquadratura (screenshot). Ora non sotto 1 m e solo se il testo
  sta tutto nell'immagine.
- **Ospite con identità nuova**: con tutti i posti riservati restava fuori.
  Ora può prendere il posto di un assente da più di 45 s.

## Stato per funzionalità

| Funzionalità | Stato |
| --- | --- |
| Sessioni a 2 giocatori come nella 0.6.3 | VERIFIED WITH 2 REAL CLIENTS (suite di 28 prove) |
| Sessioni a 3 giocatori | VERIFIED WITH 3 REAL CLIENTS |
| Sessioni a 4 giocatori | VERIFIED WITH 4 REAL CLIENTS |
| Lobby: nickname, capienza, pronto, ping, rimozione, avvio solo host | VERIFIED WITH 4 REAL CLIENTS; grafica controllata a 1280x720 e 1920x1080 (non a 3440x1440, non in italiano) |
| Corpi e stati indipendenti, avatar visibili a tutti | VERIFIED WITH 4 REAL CLIENTS |
| Colori e nickname sopra i compagni | VERIFIED WITH 4 REAL CLIENTS (log e screenshot); non controllato a 1280x720 e oltre |
| F9 segnale di bug | VERIFIED WITH 3 REAL CLIENTS |
| F6 elenco dei compagni, F7 statistiche di rete | VERIFIED WITH 4 REAL CLIENTS (screenshot) |
| Interazioni (raccolta) per ogni ospite | VERIFIED WITH 4 REAL CLIENTS; porte, leve, ruote, cassetti a 3-4: AUTOMATED TEST ONLY a 2 giocatori |
| Nemici che considerano tutti | VERIFIED WITH 4 REAL CLIENTS (sonda di scelta del bersaglio) |
| Trigger di gruppo (`PastFirstGate`) | IMPLEMENTED / UNVERIFIED a 3-4 (la prova del cancello è a 2) |
| Cambi di livello, 33 mappe | VERIFIED WITH 4 REAL CLIENTS (caricamento e spawn, non partita) |
| Morte condivisa e checkpoint | VERIFIED WITH 4 REAL CLIENTS |
| Salvataggi per identità | VERIFIED WITH 4 REAL CLIENTS (stesso PC che rientra) |
| Assente oltre 45 s che non ferma gli altri | VERIFIED WITH 3 REAL CLIENTS |
| Ripresa di un ospite in partita a 3-4 (stesso PC) | VERIFIED WITH 3 REAL CLIENTS |
| Un PC con identità nuova al posto di un assente | IMPLEMENTED / UNVERIFIED (logica in `HostTransport`) |
| Migrazione dell'host | solo a 2 giocatori (come 0.6.3); disattivata a 3-4 |
| Inviti Steam fino a 3 amici | STEAM FAKE VERIFIED; reali: non provati |
| Avvio dall'invito con le Opzioni di avvio di Steam | IMPLEMENTED / UNVERIFIED |
| Rete con latenze asimmetriche | VERIFIED WITH 4 REAL CLIENTS (relay locale) |
| Due PC fisici | BLOCKED: sul secondo PC non c'è Amnesia |
| Campagna completa giocata da 4 persone | non fatta |

## Limiti noti

- Nella lobby a 1920x1080 compare un rettangolo grigio a destra, fuori dalla
  finestra: non attribuito (probabilmente il menu principale dietro).

- I nickname compaiono solo dopo il primo messaggio `Peer` (un istante dopo
  il collegamento).
- Gli stati momentanei (una leva tenuta) dei giocatori 3-4 non entrano nel
  salvataggio: ripartono in stato normale.
- Funzioni "Player2" degli script di storie personalizzate: valgono per il
  primo ospite.
- Ogni ospite costa al PC dell'host circa 0,3 ms per tick di replica.
- `enemy` ed `effects` della suite a due falliscono come nella 0.6.3.
