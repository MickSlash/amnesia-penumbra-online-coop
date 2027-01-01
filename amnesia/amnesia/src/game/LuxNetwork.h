// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "LuxBase.h"
#include "network/NetSession.h"
#include "network/Prediction.h"
#include "network/MessageBridge.h"
#include "network/HostTransport.h"
#include <chrono>
#include <deque>
#include <map>
#include <memory>
#include <functional>
struct cLuxCheckpointValidation;
struct cLuxCheckpointCapture;
class cLuxCoopPlayer_SaveData;
// Stato di un collegamento host-ospite (protocollo 20). Il client ne ha uno,
// verso l'host. L'host ne ha uno per ospite (fino a 3): cLuxNetwork ne "lega"
// uno alla volta (Bind), che diventa i propri campi qui sotto, e scambia
// gpBase->mpPlayer2 con il giocatore di quell'ospite. Fuori dal ciclo degli
// ospiti resta legato il primo (ID 2): con due giocatori nulla cambia rispetto
// alla 0.6.3. Il codice per un ospite usa questi campi come prima.
struct cLuxNetLink {
    std::unique_ptr<online::Session> mSession;
    // Giocatore dell'ospite mentre il collegamento non è legato (quando lo è,
    // il giocatore è gpBase->mpPlayer2).
    cLuxPlayer* mLinkPlayer = NULL;
    uint8_t mPreviousButtons = 0;
    cLuxPlayer* mRemotePlayer2 = NULL; // observer; MapHandler owns player lifetime
    struct DeferredAction { online::ActionRequest request; std::chrono::steady_clock::time_point received; };
    std::deque<DeferredAction> mDeferredActions;
    std::deque<online::Presentation> mPendingPlayerSounds;
    unsigned mInputNewTicks = 0, mInputReusedTicks = 0, mInputIdleTicks = 0, mInputCaughtUp = 0;
    std::chrono::steady_clock::time_point mInputQueueReportAt;
    uint32_t mAppliedLookSequence = 0;
    bool mHasLookSequence = false;
    bool mHostLoadScreenPending = false;
    bool mRemoteRotate = false;
    cVector3f mRemoteSpawnFeet = cVector3f(0);
    bool mObservedRemoteMovement = false;
    bool mLoggedRemoteInput = false;
    uint32_t mEpoch = 0, mSnapshotSequence = 0;
    std::string mHostMapFile;
    float mSnapshotAccumulator = 0, mSnapshotBackupAccumulator = 0, mWorldReplicationAccumulator = 0;
    bool mMapAnnounced = false;
    std::chrono::steady_clock::time_point mMapWaitStart;
    bool mRemoteInteractHeld = false;
    std::map<uint32_t, std::vector<uint8_t>> mEntityBytes;
    std::map<uint32_t, online::EntityState> mEntityStates;
    uint32_t mEntitySequence = 0;
    std::map<uint32_t, std::chrono::steady_clock::time_point> mEntityMotionAt;
    std::map<uint32_t, bool> mEntityMotionSettled;
    // Last time each entity was sent; ReplicateWorld serves the stalest first.
    std::map<uint32_t, std::chrono::steady_clock::time_point> mEntitySentAt;
    bool mFillRemoteStartingOil = false;
    bool mBaselineSent = false;
    std::vector<uint8_t> mInventoryBytes;
    uint32_t mInventoryRevision = 0;
    std::vector<uint8_t> mJournalBytes;
    uint32_t mJournalRevision = 0;
    bool mHasHostLife = false;
    online::Snapshot mHostLife;
    bool mRecovering = false, mEverConnected = false;
    uint32_t mConnectionGeneration = 0;
    std::chrono::steady_clock::time_point mRetryAt, mRecoveryStart;
    bool mInputLeaseSeen = false, mInputLeasePaused = false;
    std::chrono::steady_clock::time_point mInputLeaseAt;
    std::deque<online::Presentation> mPendingPresentation;
    std::map<std::string, std::vector<uint8_t>> mLightBytes;
    std::array<std::vector<uint8_t>, 2> mFogBytes;
    using MediaKey = std::pair<uint8_t, uint32_t>;
    std::map<MediaKey, std::vector<uint8_t>> mMediaBytes;
    std::map<MediaKey, online::MediaState> mMediaStates;
    std::array<std::vector<uint8_t>, 2> mGlobalAudioBytes;
    uint32_t mUnsendableLoggedEpoch[2] = {0, 0}; // journal, inventory
    // Un'interazione appena applicata: replica del mondo a questo ospite subito.
    bool mReplicateNow = false;
    // Con 3-4 giocatori: questo ospite è già stato segnalato come assente.
    bool mAbsentLogged = false;
    // Roster della lobby già mandato a questo ospite.
    std::vector<uint8_t> mLobbyBytes;
    std::chrono::steady_clock::time_point mLobbySentAt;
};
// Engine-facing adapter. Socket/protocol details remain in network/.
class cLuxNetwork : public iLuxUpdateable, protected cLuxNetLink {
public:
    cLuxNetwork();
    ~cLuxNetwork();
    void OnStart();
    void Update(float afTimeStep);
    void OnDraw(float afFrameTime);
    void OnExit();
    online::Session& GetSession() { return *mSession; }
    // Called once in the P2 simulation tick, never from the renderer.
    bool ApplyRemotePlayerInput();
    bool OwnsRemotePlayer2() const;
    void Reset();
    void SendLocalInput(online::PlayerInput input, float timeStep);
    // Opt-in QA driver: normal movement/actions, never world state or scripts.
    bool UpdateQADrive(float timeStep);
    bool IsClientReplica() const { return mSession->GetRole() == online::Role::Client; }
    bool ClientObjectControlsLook() const { return IsClientReplica() && mClientObjectLook; }
    // LookAt degli script o visuale bloccata: comanda l'host.
    bool ClientScriptControlsLook() const { return IsClientReplica() && mClientScriptLook; }
    bool SharedIntroView() const { return mSession->IsWorldApplied(mEpoch) && (IsClientReplica() ? mClientSharedIntro : mSession->GetRole() == online::Role::Host && mHasHostLife && (mHostLife.players[1].flags & 64)); }
    // Host: il giocatore è di un ospite (di qualunque collegamento).
    bool OwnsPlayerInput(const cLuxPlayer* player) const;
    bool RemoteRotateHeld() const { return mRemoteRotate; }
    bool HasNetworkPlayers() const { return mSession->GetRole() != online::Role::Offline && OwnsRemotePlayer2(); }
    bool WaitingForMap() const;
    // Schermata di caricamento condivisa fra due mappe.
    void HostLoadScreenShown();
    bool HoldLoadScreen() const;
    void LoadScreenFading();
    bool UsesSharedInventory() const { return mSession->GetRole() != online::Role::Offline; }
    void SendLocalAction(online::PlayerAction action, bool pressed);
    void SendInventoryAction(online::PlayerAction action, const std::string& item, const std::string& secondItem = "");
    void OnMapEnter(cLuxMap* map);
    void OnGameStart();
    void QueuePresentation(online::Presentation event);
    void MusicChanged(int priority, float fadeTime);
    bool Host(uint16_t port);
    // Giocatori della partita (2..4): l'host sceglie quanti ne accetta prima
    // di ospitare; con 2 la sessione è quella della 0.6.3 (un solo peer).
    void SetCapacity(int players);
    int Capacity() const { return mCapacity; }
    // Capienza della sessione in corso: la propria sull'host, quella dell'host
    // (dal roster) sul client.
    int SessionCapacity() const { online::LobbyState lobby; return IsClientReplica() ? (mSession->ReadLobby(lobby) ? int(lobby.capacity) : 2) : mCapacity; }
    // Esegue fn con ciascun giocatore degli altri ospiti al posto di P2:
    // sull'host lega a turno i collegamenti dal secondo in poi, sul client
    // scambia gli avatar degli altri ospiti. Poi torna com'era.
    void ForEachExtraPlayer(const std::function<void()>& fn);
    // I giocatori oltre P1 e P2 (altri ospiti sull'host, avatar sul client).
    void ExtraPlayers(std::vector<cLuxPlayer*>& out) const;
    // ID di rete di un giocatore di questo PC (0 se sconosciuto).
    uint8_t PlayerId(const cLuxPlayer* player) const;
    // Aggiorna tutti i giocatori remoti (input dell'host e simulazione) una
    // volta per tick logico: chiamato da cLuxMapHandler::Update.
    void UpdateRemotePlayers(float timeStep);
    // Avvisa ogni ospite prima di un caricamento sincrono.
    void BeginMapLoad();
    // Salvataggi con 3-4 giocatori: stato degli ospiti oltre il primo (P2),
    // con ID e identità; al caricamento torna al giocatore con la stessa
    // identità o, se non c'è, allo stesso ID.
    void SaveExtraPlayers(cContainerVec<cLuxCoopPlayer_SaveData>& out);
    void LoadExtraPlayers(cContainerVec<cLuxCoopPlayer_SaveData>& saved, cLuxMap* map);
    // Lobby prepartita (protocollo 20). Il roster ha l'host per primo.
    struct RosterEntry { uint8_t id = 0; std::string name; bool ready = false, connected = false, self = false; uint16_t ping = 0; };
    std::vector<RosterEntry> Roster() const;
    // Colore tenue del giocatore (1 beige/oro, 2 blu, 3 verde, 4 bordeaux):
    // lobby, nickname sopra il personaggio, elenco dei compagni.
    static cColor PlayerColor(uint8_t id) {
        switch(id) {
        case 1: return cColor(0.86f, 0.77f, 0.57f, 1);
        case 2: return cColor(0.57f, 0.67f, 0.82f, 1);
        case 3: return cColor(0.61f, 0.76f, 0.60f, 1);
        case 4: return cColor(0.77f, 0.56f, 0.65f, 1);
        }
        return cColor(0.8f, 0.8f, 0.8f, 1);
    }
    // Host: almeno un ospite collegato; client: collegato all'host.
    bool SessionConnected() const { return AnyLink([](const cLuxNetLink& link) { return link.mSession && link.mSession->Connected(); }); }
    int ConnectedPlayers() const;
    // Host: il giocatore di un ospite che non c'è (disconnesso da più del
    // tempo di attesa o uscito): resta nel mondo per il rientro, ma non è un
    // bersaglio e non blocca i trigger di gruppo.
    bool PlayerAbsent(const cLuxPlayer* player) const;
    // Con 3-4 giocatori un ospite scollegato da più di così non ferma più la
    // campagna degli altri (con 2 giocatori la pausa resta come nella 0.6.3).
    static int AbsentAfterSeconds() { return 45; }
    // Host: tutti i presenti sono pronti e c'è almeno un ospite.
    bool LobbyAllReady() const;
    // Host: controlli lato server prima di avviare o continuare la campagna.
    bool StartAllowed(bool continueSave, std::string& why) const;
    bool LocalReady() const { return mSession->LocalReady(); }
    void SetLocalReady(bool ready);
    // Host: toglie dalla lobby il giocatore con questo ID.
    void Kick(uint8_t id);
    // Nickname di questo PC (Online/Nickname; di norma il nome Steam o
    // dell'utente di Windows).
    const std::string& Nickname() const { return mNickname; }
    void SetNickname(const std::string& name);
    bool Join(const std::string& address, uint16_t port);
    void Disconnect(bool menuHandlesReset = false);
    bool Reconnect();
    // Steam (lobby, inviti, rete con relay). La lobby nasce con Host() quando
    // Steam è attivo; chi accetta un invito entra con JoinSteamHost().
    bool SteamAvailable() const;
    bool SteamLobbyOpen() const;
    bool SteamSession() const { return mSteamBridge.Running(); }
    const std::string& SteamNotice() const { return mSteamNotice; }
    void SetSteamNotice(const std::string& notice) { mSteamNotice = notice; }
    bool CanReconnect() const { return mLastRole != online::Role::Offline; }
    bool ClearOnlineImage() const { return mClearImage && mSession->GetRole() != online::Role::Offline; }
    bool ClearImagePreference() const { return mClearImage; }
    void SetClearImage(bool clear);
    std::string ConnectionStatus() const;
    // Testi dell'interfaccia online: italiano se il gioco è in italiano.
    static bool ItalianText();
private:
    // Collegamenti degli ospiti (vedi cLuxNetLink): mLinks[mBound] è il guscio
    // vuoto di quello legato, i cui dati sono i campi della base.
    std::vector<cLuxNetLink> mLinks;
    size_t mBound = 0;
    int mCapacity = 2;
    std::unique_ptr<online::HostTransport> mTransport;
    void Bind(size_t index);
    template<class F> void ForEachLink(F f) { const size_t previous = mBound; for(size_t i = 0; i < mLinks.size(); ++i) { Bind(i); f(); } Bind(previous); }
    // f(stato, ID dell'ospite) su ogni collegamento, senza cambiare quello legato
    // (sicuro anche mentre un ospite è legato, per esempio durante il suo input).
    template<class F> void EachLink(F f) {
        f(static_cast<cLuxNetLink&>(*this), BoundPlayerId());
        for(size_t i = 0; i < mLinks.size(); ++i) if(i != mBound) f(mLinks[i], uint8_t(online::HostPlayerId + 1 + i));
    }
    // Vero se f vale per il collegamento legato o per uno parcheggiato.
    template<class F> bool AnyLink(F f) const {
        if(f(static_cast<const cLuxNetLink&>(*this))) return true;
        for(size_t i = 0; i < mLinks.size(); ++i) if(i != mBound && f(mLinks[i])) return true;
        return false;
    }
    uint8_t BoundPlayerId() const { return uint8_t(online::HostPlayerId + 1 + mBound); }
    bool HostingMany() const { return mTransport != nullptr; }
    // Partita con più di due giocatori (host con HostTransport, o client che ha
    // visto un roster o uno snapshot da 3-4): niente migrazione dell'host.
    bool mSawManyPlayers = false;
    bool MultiPlayerSession() const { online::LobbyState lobby; return HostingMany() || mSawManyPlayers || (mSession->ReadLobby(lobby) && lobby.capacity > 2); }
    void PollTransport();
    void FlushTransport();
    void StopTransport();
    bool StartHostSessions(uint16_t port, bool resume);
    void UpdateLinkConnection();
    bool UpdateLinkPlayer(cLuxMap* map);
    // Client: avatar degli altri ospiti (ID 3..4 o 2..4 escluso il proprio).
    struct ExtraAvatar { uint8_t id = 0; cLuxPlayer* player = NULL; };
    std::vector<ExtraAvatar> mExtraAvatars;
    void UpdateExtraAvatars(cLuxMap* map, const online::Snapshot& shown);
    std::string mNickname;
    void UpdateLobbyRoster();
    struct PendingPlayerSave { int id = 0; uint64_t identity = 0; std::shared_ptr<cLuxCoopPlayer_SaveData> data; };
    std::vector<PendingPlayerSave> mPendingPlayerSaves;
    void ApplyPendingPlayerSave(cLuxMap* map);
    // AMNESIA_NET_TEST_PARTY: prova con 3-4 istanze vere (host e client).
    void UpdatePartyTest(cLuxMap* map);
    // AMNESIA_NET_TEST_LOBBY: lobby dal menu con 2-4 istanze (Pronto, avvio
    // rifiutato, rimozione di un giocatore, nuova campagna per tutti).
    void UpdateLobbyTest();
    unsigned mLobbyTestStage = 0; bool mLobbyTestKicked = false;
    std::chrono::steady_clock::time_point mLobbyTestAt;
    // Identificazione dei giocatori (protocollo 20): nickname sopra i compagni
    // (Online/Nameplates: 0 nascosti, 1 sempre se in vista, 2 solo guardandoli
    // da vicino - predefinito -, 3 entro una distanza), mai attraverso muri o
    // porte chiuse; elenco dei compagni tenendo premuto F6; sovrimpressione di
    // rete con F7; F9 segna un bug nel log con uno screenshot.
    void DrawCompanions();
    void DrawNetOverlay();
    void UpdateIdentityKeys();
    void MarkBug();
    int mNameplateMode = 2;
    bool mRosterKeyDown = false, mOverlayOn = false, mOverlayKeyDown = false, mBugKeyDown = false;
    int mRosterKey = 0, mOverlayKey = 0, mBugKey = 0;
    float mFrameTimeAvg = 0;
    std::map<uint8_t, std::string> mRosterNames;
    std::map<uint8_t, bool> mTestNameplatesLogged;
    int mNameplateShotFrames = -1; bool mPartyBugMarked = false;
    std::chrono::steady_clock::time_point mRosterNamesAt;
    std::chrono::steady_clock::time_point mPartyLogAt;
    bool mPartyHostPassed = false, mPartyTargetsDone = false, mPartyClientPassed = false;
    // Raccolta: un acciarino davanti a ogni ospite, preso con i suoi comandi.
    std::map<uint8_t, int> mPartyItemStart; std::map<uint8_t, bool> mPartyItemDone;
    bool mPartyItemsSpawned = false, mPartyItemsPassed = false;
    // AMNESIA_NET_TEST_PARTY_CAMPAIGN: salvataggio/caricamento, cambio di
    // livello e morte condivisa con 3-4 giocatori. AMNESIA_NET_TEST_PARTY_MAPS:
    // le 33 mappe della campagna in sequenza.
    unsigned mPartyStage = 0; size_t mPartyMapIndex = 0;
    std::chrono::steady_clock::time_point mPartyStageAt, mPartyMapsStart;
    std::map<uint8_t, std::pair<int, float>> mPartySaved;
    void UpdatePartyCampaign(cLuxMap* map, int expected);
    bool PartyEveryoneInWorld(int expected, std::string* detail = NULL);
    std::map<uint8_t, cVector3f> mPartyAvatarStart;
    std::map<uint8_t, bool> mPartyAvatarMoved;
    uint16_t mSmokeSeconds = 0;
    std::string mQADriveFile;
    unsigned mQADriveSerial = 0;
    int mQADriveFrames = 0;
    online::PlayerInput mQADriveInput;
    bool mQADriveInteract = false, mQADrivePreviousInteract = false;
    bool mQADriveAttack = false, mQADrivePreviousAttack = false;
    float mQADriveTelemetryTime = 0;
    bool mOriginalFocusWait = true;
    std::chrono::steady_clock::time_point mSmokeStart;
    uint32_t mInputSequence = 0, mInputTick = 0;
    float mInputAccumulator = 0;
    // Host: diagnostica della coda dei comandi (ReportInputQueue).
    void ReportInputQueue(bool hasInput, bool repeated);
    static bool LegacyInput();
    static bool KinematicPrediction();
    static bool LegacyCamera();
    uint32_t mJumpPressSequence = 0;
    cLuxPlayer* mSoundOwner = NULL;
    float mLeverDriveWait = 0;
    tString mArrivalSound;
    std::chrono::steady_clock::time_point mSoundReportAt;
    unsigned mTestOwnStepSounds = 0, mTestPartnerStepSounds = 0;
    std::chrono::steady_clock::time_point mPredictedPickupSoundAt;
public:
    // Suoni dei giocatori nella partita online (passi, voce, oggetti usati).
    // Il gioco li suona come GUI sul PC che simula il giocatore, cioè per il
    // client sull'host: chi li produce li deve sentire come GUI, il compagno
    // nel mondo dove si trova (solo i suoni «nel mondo»). true: gestito qui.
    bool RoutePlayerSound(const tString& sound, eSoundEntryType type, float volume);
    void PlayWorldSound(const tString& sound, const cVector3f& position, float volume);
    // Porta verso un'altra mappa: il suono d'apertura subito anche al client,
    // quello d'arrivo quando il client ha caricato la nuova mappa.
    void ShareMapChangeSounds(const tString& startSound, const tString& endSound);
    cLuxPlayer* SetSoundOwner(cLuxPlayer* player) { cLuxPlayer* previous = mSoundOwner; mSoundOwner = player; return previous; }
private:
    bool mReplicateWorldNow = false;
    float mTestLeanLatency = -1;
    int mTestPickupId = 0;
    std::chrono::steady_clock::time_point mTestPickupAt;
    bool mEffectsTestDoubleJump = false;
    // Oggetti raccolti dal client: nascosti subito, riappaiono se l'host non
    // li toglie entro 1,5 s.
    struct PendingPickup { int id; std::chrono::steady_clock::time_point at; };
    std::vector<PendingPickup> mPendingPickups;
public:
    void PredictItemPickup(iLuxEntity* entity);
private:
    void UpdateGameShot();
    bool mGameShotDone = false; int mGameShotCount = 0;
    std::chrono::steady_clock::time_point mGameShotAt;
    online::MessageBridge mSteamBridge;
    uint64_t mSteamHost = 0;
    bool mSteamJoining = false;
    std::string mSteamNotice;
    void UpdateSteam();
    bool JoinSteamHost(uint64_t owner);
    bool StartSteamHost(uint16_t port);
    // Media della telecamera rifatta sul client (vedi ApplyReplica): piedi
    // mostrati negli ultimi tick, 0 = giocatore locale, 1 = compagno.
    std::deque<cVector3f> mCameraFeet[2];
    std::map<const cLuxPlayer*, std::deque<cVector3f>> mCameraFeetExtra; // altri ospiti
    void ReportCamera(const cVector3f& camera, const cVector3f& smoothed, const cVector3f& feet);
    unsigned mCameraFrames = 0, mCameraOver5cm = 0, mCameraOver10cm = 0;
    float mCameraSum = 0, mCameraMax = 0;
    cVector3f mCameraLastFeet = cVector3f(0);
    std::chrono::steady_clock::time_point mCameraReportAt, mCameraMovedAt;
    bool mFlashbackSlowLogged = false;
    // Linea temporale degli snapshot dal tick dell'host (non dall'arrivo).
    std::chrono::steady_clock::time_point mSnapshotTimeline;
    bool mHasSnapshotTimeline = false;
    void ReportPrediction(float error);
    unsigned mCorrectionPoses = 0, mCorrectionsOver2cm = 0, mCorrectionsOver10cm = 0;
    float mCorrectionSum = 0, mCorrectionMax = 0;
    std::chrono::steady_clock::time_point mCorrectionReportAt;
    int mPendingLookYaw = 0, mPendingLookPitch = 0;
    bool mClientObjectLook = false, mClientScriptLook = false;
    bool mClientSharedIntro = false, mIntroCameraTestObserved = false;
    bool mClientLoadScreen = false, mClientLoadScreenReleased = false;
    std::chrono::steady_clock::time_point mClientLoadScreenAt;
    online::MovementPrediction mPrediction;
    online::VerticalPrediction mVerticalPrediction;
    uint8_t mLocalInputButtons = 0;
    bool mPredictionTestObserved = false, mPredictionSmoothTestObserved = false;
    bool PlaceRemotePlayer2();
    void UpdateReplication(float timeStep);
    void LoadReplicaMap(const online::MapState& map);
    void ApplyReplica(cLuxPlayer* player, const online::PlayerState& state, bool localView);
    uint32_t mReceivedSequence = 0;
    bool mReceivedSnapshot = false, mTestMovement = false;
    std::chrono::steady_clock::time_point mLastSnapshotAt;
    struct TimedSnapshot { online::Snapshot state; std::chrono::steady_clock::time_point received, timeline; };
    std::deque<TimedSnapshot> mSnapshots;
    uint32_t mActionSequence = 0;
    bool mLoggedWorldReplica = false;
    struct PendingEntity {
        online::EntityState state; std::vector<uint8_t> bytes;
        bool changed, settling, propertiesChanged, liveMover;
    };
    std::map<uint32_t, int> mReplicaIDs;
    struct PropMotion {
        online::EntityState target;
        std::vector<cMatrixf> from;
        cMatrixf fromMesh;
        float elapsed = 0;
    };
    std::map<uint32_t, PropMotion> mPropMotion;
    void UpdatePropMotion(cLuxMap* map, float timeStep);
    // Client: nemici interpolati fra due pose dell'host (corpo e mesh), come
    // gli oggetti fisici; prima la posa arrivata a 20 Hz veniva applicata di
    // colpo e i nemici avanzavano a scatti anche con una rete buona.
    struct EnemyMotion {
        cVector3f fromPosition, toPosition;
        cMatrixf fromMesh, toMesh;
        float elapsed = 0;
    };
    std::map<uint32_t, EnemyMotion> mEnemyMotion;
    void UpdateEnemyMotion(cLuxMap* map, float timeStep);
    bool mTestEnemyInterpolated = false;
    bool mTestDarknessStarted = false, mTestDarknessObserved = false;
    bool mTestDarknessDiagnostic = false;
    bool mTestPropsStarted = false, mTestPropMotionObserved = false;
    unsigned mTestPropInterpolated = 0, mTestPropSettled = 0;
    std::map<std::string, std::vector<cMatrixf>> mTestPropBase;
    bool mTestStartingOilObserved = false;
    void UpdateVisibilityPropsTest(cLuxMap* map);
    void ReplicateWorld(cLuxMap* map);
    void ApplyWorldEntity(cLuxMap* map, const online::EntityState& entity);
    bool mBaselineApplied = false;
    bool mTestPickupSpawned = false, mTestPickupFinished = false, mClientMoved = false;
    int mTestInitialTinderboxes = 0;
    float mTestActionTimer = 0;
    cVector3f mReplicaInitialFeet;
    uint32_t mAppliedInventoryRevision = 0;
    bool mAppliedInventory = false;
    uint32_t mAppliedJournalRevision = 0;
    bool mAppliedJournal = false;
    bool mTestPotionRequested = false, mTestPotionUsed = false, mTestSaveLoaded = false, mTestTransitionStarted = false;
    bool mClientDead = false;
    bool mHasClientLife = false;
    online::Snapshot mClientLife;
    std::chrono::steady_clock::time_point mClientDeathStart;
    bool mWasClient = false, mHadClientConnection = false;
    std::string mConnectAddress = "127.0.0.1";
    uint16_t mConnectPort = online::DefaultPort;
    online::Checkpoint mRecoveryCheckpoint, mSendingCheckpoint;
    std::shared_ptr<cLuxCheckpointValidation> mCheckpointValidation;
    std::shared_ptr<cLuxCheckpointCapture> mCheckpointCapture;
    uint64_t mCheckpointContext = 0; // invalidates work across explicit session changes
    bool mCheckpointStaleTestTriggered = false;
    int64_t mReplicationTotalUs = 0, mReplicationMaxUs = 0;
    uint32_t mReplicationSamples = 0;
    int64_t mSnapshotGapTotalMs = 0, mSnapshotGapMaxMs = 0;
    uint32_t mSnapshotGapSamples = 0;
    std::chrono::steady_clock::time_point mReplicationStatsAt;
    uint32_t mCheckpointID = 0, mCheckpointOffset = 0, mLastCheckpointEpoch = 0;
    uint64_t mCheckpointHash = 0;
    float mCheckpointTimer = 0;
    float mCheckpointPacer = 0;
    // Checkpoint stream is in its 4 KiB/s congestion mode (diagnostics only).
    bool mCheckpointSlowed = false;
    std::chrono::steady_clock::time_point mCheckpointSlowLogAt;
    bool mMigrationHost = false, mMigrationAttempted = false;
    int mRecoveryTest = 0;
    bool mRecoveryTestFixtures = false, mRecoveryTestInterrupted = false, mRecoveryTestResumed = false;
    std::chrono::steady_clock::time_point mRecoveryTestAt;
    uint32_t mJournalTestLastEpoch = 0;
    void UpdateRecoveryTest();
    void UpdateCheckpoint(float timeStep);
    bool PromoteFromCheckpoint();
    bool mTestDeathStarted = false, mTestDeathObserved = false, mTestRevived = false;
    bool mTestHasLifeSnapshot = false, mTestLastSentDead = false;
    bool mTestEnemySpawned = false, mTestEnemyHunting = false, mTestEnemyMoved = false;
    bool mTestEnemyDamage = false, mTestHasEnemyReplica = false, mTestReplicaEnemyMoved = false;
    cVector3f mTestEnemyInitialPosition, mTestReplicaEnemyInitialPosition;
    bool mLoggedLighting = false;
    void ApplyPresentation(cLuxMap* map, const online::Presentation& event);
    void ReplicateLights(cLuxMap* map);
    using MediaKey = std::pair<uint8_t, uint32_t>;
    std::map<MediaKey, int> mReplicaMediaIDs;
    std::map<int, float> mMusicFadeTimes;
    bool mMediaBaselineApplied = false;
    bool mTestMediaSpawned = false, mTestMediaChanged = false, mTestMediaRemoved = false;
    bool mTestMediaRestoreLogged = false, mTestLanternRemoteLogged = false, mTestLanternLocalLogged = false;
    bool mTestLanternRequested = false, mTestLanternIndependentLogged = false;
    unsigned mTestLanternOnSounds = 0, mTestLanternOffSounds = 0;
    bool mTestLanternAudioBaseline = false, mTestLanternOffRequested = false, mTestLanternOnRequested = false;
    bool mTestLanternAudioToggles = false, mTestLanternDrainRequested = false, mTestLanternEmptyRequested = false;
    bool mTestLanternAudioCounts = false;
    struct TestLanternSound {
        cSoundEntry* entry;
        int id;
        std::string asset;
        std::chrono::steady_clock::time_point queuedAt;
    };
    std::deque<TestLanternSound> mTestLanternSounds;
    bool mTestLanternDisabled = false, mTestLanternHandsLogged = false, mTestSnapshotBackupLogged = false;
    online::Role mLastRole = online::Role::Offline;
    bool mClearImage = true;
    unsigned mMenuTestStage = 0, mMenuTestExits = 0;
    std::chrono::steady_clock::time_point mMenuTestAt;
    void UpdateMenuTest();
    unsigned mCampaignStartTestStage = 0;
    void UpdateCampaignStartTest();
    void UpdateMediaTest(cLuxMap* map, float elapsed);
    void UpdateEffectsTest(cLuxMap* map);
    void UpdateStairsTest(cLuxMap* map, float dt);
    // AMNESIA_NET_TEST_FLASHBACK: flashback effects reach the client; destroyed
    // GUI elements and held-item removal no longer use freed memory.
    void UpdateFlashbackTest(cLuxMap* map);
    unsigned mFlashbackTestStage = 0;
    std::chrono::steady_clock::time_point mFlashbackTestAt;
    cGuiGfxElement* mTestDeadGfx = NULL; // deliberately dangling after DestroyGfx
    int mTestDeadGfxFrames = 0;
    void DiagnoseLocalReplica(const online::PlayerState& local, std::chrono::steady_clock::time_point now);
    cVector3f mLastLocalFeet;
    bool mHasLastLocalFeet = false;
    std::chrono::steady_clock::time_point mLastSnapLogAt, mLanternDarkSince, mLanternDiagAt;
    bool mTestNoticeLogged[2] = {false, false};
    bool mTestInputGapLogged = false; // AMNESIA_NET_TEST_INPUT_GAP
    bool mTestLeanLogged = false; float mTestLeanMaxRoll = 0; // AMNESIA_NET_TEST_LEAN
    void UpdateItemPathTest(); bool mItemPathTestDone = false; // AMNESIA_NET_TEST_ITEM_PATH
    // AMNESIA_NET_TEST_DOOR: a physical door the host swings open; both log its resting pose.
    void UpdateDoorTest(cLuxMap* map);
    // AMNESIA_NET_TEST_BREAK_HELD=<nome> (host): il giocatore 2 tiene un oggetto
    // della mappa mentre lo script lo rompe: il legno della carrucola
    // (06_distillery.map, trascinato) o un'urna (03_archives.map, in mano).
    void UpdateBreakHeldTest(cLuxMap* map);
    // AMNESIA_NET_TEST_LANDING=<parte>/<parti> (host senza ospiti collegati):
    // in ogni mappa della campagna e per ogni punto di arrivo mette un ospite
    // accanto all'host e controlla che sia dalla stessa parte dei muri e che
    // non cada.
    void UpdateLandingTest(cLuxMap* map);
    int mLandingIndex = -1, mLandingBad = 0, mLandingCount = 0;
    unsigned mBreakHeldStage = 0;
    int mBreakHeldState = 0;
    float mBreakHeldAt = 0;
    unsigned mDoorTestStage = 0;
    cVector3f mDoorTestOrigin;
    float mDoorTestYaw = 0, mDoorTestPushAt = 0, mDoorTestDirection = 1;
    bool mDoorTestDebrisSeen = false;
    // AMNESIA_NET_TEST_FAIRNESS: a rarely changing entity among 80 constant movers.
    void UpdateFairnessTest(cLuxMap* map);
    unsigned mFairnessTestStage = 0;
    std::chrono::steady_clock::time_point mFairnessTestAt;
    // AMNESIA_NET_TEST_SPAWN: P2 recreated while the host is boxed in a crawl space.
    bool mSpawnTestStarted = false;
    std::chrono::steady_clock::time_point mSpawnTestAt;
    // AMNESIA_NET_TEST_LEVEL_DOOR: a level door with an authoring path
    // ("C:/SVN/...") must still produce a valid map announcement.
    bool mLevelDoorTestStarted = false;
    std::chrono::steady_clock::time_point mLevelDoorTestAt;
    // AMNESIA_NET_TEST_GATE: both-players latch on the 07_archives_cellar lever gate.
    void UpdateGateTest(cLuxMap* map);
    // AMNESIA_NET_TEST_LEVERS: il client tira una leva e gira una ruota in rete.
    void UpdateLeverTest(cLuxMap* map);
    bool UpdateLeverDrive(float timeStep);
    void DriveLeverLocally(cLuxMap* map, cLuxPlayer* player, unsigned target, float timeStep);
    unsigned mLeverTestStage = 0;
    std::chrono::steady_clock::time_point mLeverTestAt;
    float mLeverMaxAngle = 0, mWheelMaxAngle = 0, mLeverLimitSeconds = -1, mLeverGrabSeconds = -1, mWheelGrabSeconds = -1, mWheelStartAngle = 0;
    bool mLeverHasStart = false;
    float mLeverLastLog = 0;
    unsigned mLeverStatesSeen = 0;
    cVector3f mLeverStartUp, mLeverStartForward;
    int mLeverDriveTarget = 0;
    float mLeverDriveTime = 0;
    bool mLeverDriveHeld = false, mLeverDriveDone = false, mLeverSeenStartValid = false;
    float mLeverSeenMax = 0;
    std::vector<cMatrixf> mLeverSeenStarts;
    unsigned mGateTestStage = 0;
    std::chrono::steady_clock::time_point mGateTestAt;
    cVector3f mGateTestHostStart;
    bool mStairsBuilt=false,mStairsReady=false,mStairsHostPassed=false;
    unsigned mStairsStage=0;
    cVector3f mStairsOrigin=cVector3f(100,30,100),mStairsPrevious;
    float mStairsAge=0,mStairsApex=0,mStairsMaxStep=0,mStairsMaxReverse=0;
    unsigned mEffectsTestStage = 0, mEffectsTestStarts = 0, mEffectsTestEnds = 0;
    bool mEffectsTestProgressSeen = false, mEffectsTestRemoteSkip = false;
    std::chrono::steady_clock::time_point mEffectsTestAt;
    cVector3f mEffectsTestFeet;
    float mEffectsTestBaseFov = 0;
    float mEffectsTestJumpBase = 0, mEffectsTestJumpApex = 0;
    bool mEffectsTestJumpImmediate = false;
    cVector3f mEffectsTestHostFeet;
    bool mEffectsTestJumpReady = false;
    cVector3f mEffectsTestJumpSpawn;
    int mNextMediaID = 1000000000; // give unsaved runtime objects stable engine IDs
    bool ReplicateMedia(cLuxMap* map);
    void ApplyMedia(cLuxMap* map, const online::MediaState& state);
};

// Il giocatore a cui appartengono i suoni GUI suonati in questo blocco.
class cLuxSoundOwnerScope
{
public:
    explicit cLuxSoundOwnerScope(cLuxPlayer* apPlayer) : mpPrevious(gpBase->mpNetwork ? gpBase->mpNetwork->SetSoundOwner(apPlayer) : NULL) {}
    ~cLuxSoundOwnerScope() { if(gpBase->mpNetwork) gpBase->mpNetwork->SetSoundOwner(mpPrevious); }
private:
    cLuxPlayer* mpPrevious;
};
