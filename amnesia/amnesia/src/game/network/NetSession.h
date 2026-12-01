// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include <array>
#include <deque>
#include <map>
#include "Checkpoint.h"
#include "PlayerInput.h"
#include "InputQueue.h"
struct _ENetHost;
struct _ENetPeer;
struct _ENetEvent;
namespace online {
// 12: enemies stream unreliable motion like props; older peers would drop it.
// 13: lean buttons in client input; mirrored entity scales (18_cistern Slime_20).
// 14: entity flag 128 = broken swing door.
// 15: no wire change; refuses hosts that still inflate item image paths per
//     save/load (their late-campaign inventory never reaches the client).
// 16: no wire change; refuses hosts that send authoring drive paths from the
//     original .ent files (bucket_of_tar item image, castle door debris).
// 17: un comando di movimento per tick logico; ogni pacchetto ripete gli
//     ultimi comandi (InputBatch) e l'host li consuma uno per tick
//     (InputQueue), come in Penumbra. Prima l'host teneva solo l'ultimo input
//     ricevuto (inviato a 30 Hz): comandi arrivati insieme non venivano mai
//     simulati e la previsione del client veniva corretta.
// 18: lo snapshot porta l'inclinazione (Q/E) di ogni giocatore separata dal
//     resto: il client la calcola da sé per la propria visuale.
// 20: da 2 a 4 giocatori. Welcome assegna l'ID 2..4; snapshot e Life portano
//     da 2 a 4 giocatori con il loro ID (players[0] l'host, players[1] il
//     destinatario, poi gli altri ospiti); Peer porta il nickname; nuovo
//     messaggio Lobby con il roster; Presentation::target è l'ID (0 = tutti).
constexpr uint16_t ProtocolVersion = 20;
constexpr size_t MaxPlayers = 4;
constexpr uint8_t HostPlayerId = 1;
constexpr size_t MaxNameBytes = 24;
constexpr uint32_t VoluntaryDisconnectReason = 0x414f0001;
// Protocollo 20: l'host ha tolto il giocatore dalla lobby (niente ripresa).
constexpr uint32_t KickedDisconnectReason = 0x414f0002;
constexpr uint16_t DefaultPort = 27020;
// ENet timeout outside map loads. ENet drops a peer once an unacknowledged
// reliable packet is this old; 3 s let a short host stall (an unannounced load,
// a slow frame) end the session. A dead peer is still detected within 12 s.
constexpr uint32_t OrdinaryTimeoutMinMs = 6000, OrdinaryTimeoutMaxMs = 12000;
// ENet UDP payload cap, leaving room for IP/UDP and VPN encapsulation.
constexpr uint32_t TransportDatagramBytes = 1200;
constexpr uint32_t ConservativeDatagramBytes = 576;
// Baselines plus out-of-order checkpoint chunks must leave room for a missing
// reliable packet. A 256 KiB cap can reject the very retransmit that drains it.
constexpr uint32_t TransportWaitingDataBytes = 4 * 1024 * 1024;
enum class Role { Offline, Host, Client };
enum class Message : uint8_t { Hello = 1, Welcome = 2, Input = 3, Snapshot = 4, Map = 5, MapReady = 6, Entity = 7, Action = 8, WorldReady = 9, Inventory = 10, Presentation = 11, Life = 12, Media = 13, Journal = 14, Peer = 15, Checkpoint = 16, CheckpointAck = 17, Loading = 18, WorldApplied = 19, InputBatch = 20, LoadScreen = 21, Lobby = 22 };
struct JournalEntry {
    uint8_t kind = 0; // note, diary, quest
    bool active = true;
    std::string group, name, nameEntry, textEntry, icon, image;
};
struct JournalState { uint32_t epoch = 0, revision = 0; std::vector<JournalEntry> entries; };
std::vector<uint8_t> EncodeJournal(const JournalState& state);
bool DecodeJournal(const uint8_t* data, size_t size, JournalState& state);
enum class PresentationKind : uint8_t { Note = 1, Diary = 2, Voice = 3, Message = 4, Light = 5, StopVoice = 6,
    Hint = 7, Fade = 8, ImageTrail = 9, Sepia = 10, RadialBlur = 11, BlurStart = 12, Flash = 13, FogColor = 14, FogProperties = 15,
    GuiSound = 16, SoundFade = 17, GlobalVolume = 18, GlobalSpeed = 19, Emotion = 20, Shake = 21, SanityGain = 22 };
struct Presentation {
    uint32_t epoch = 0;
    PresentationKind kind = PresentationKind::Message;
    uint8_t target = 0; // 0 = tutti, altrimenti l'ID del giocatore (1 = host)
    std::array<std::string, 4> text;
    std::array<int32_t, 6> values = {};
};
std::vector<uint8_t> EncodePresentation(const Presentation& event);
bool DecodePresentation(const uint8_t* data, size_t size, Presentation& event);
// Schermata di caricamento fra due mappe (protocollo 19): l'host manda la
// citazione già scelta (categoria e voce della lingua, così ognuno la legge
// nella propria lingua) e l'immagine; poi la chiusura, quando entrambi i
// giocatori hanno caricato e l'host ha finito il tempo di lettura.
struct LoadScreenInfo {
    uint8_t kind = 0; // 1 = mostra, 2 = chiudi
    std::string category, entry, image;
};
std::vector<uint8_t> EncodeLoadScreen(const LoadScreenInfo& info);
bool DecodeLoadScreen(const uint8_t* data, size_t size, LoadScreenInfo& info);
struct PlayerState {
    uint8_t id = 0; // ID di rete del giocatore, 1..MaxPlayers
    int32_t x = 0, y = 0, z = 0; // feet position, millimetres
    int16_t yaw = 0, pitch = 0;
    uint16_t health = 10000, sanity = 10000, oil = 10000;
    int16_t eyeHeight = 1700;
    uint16_t tinderboxes = 0;
    int16_t roll = 0, cameraX = 0, cameraZ = 0; // radians *1000; head offsets in mm
    uint16_t fov = 1200, aspect = 1000, lookSpeed = 1000; // *1000; aspect multiplier
    uint8_t flags = 4; // crouching, lantern, active, dead, scripted look, object-controlled look, shared intro view, ladder/ledge
    int16_t forwardSpeed = 0, sideSpeed = 0; // current local-axis velocity, mm/s
    uint16_t forwardMax = 0, sideMax = 0, acceleration = 0, deceleration = 0, backwardMax = 0; // mm/s, mm/s^2
    int16_t verticalSpeed = 0, verticalAcceleration = 0; // mm/s, mm/s^2
    uint16_t jumpSpeed = 0; // initial impulse velocity, mm/s; zero when jumping is unavailable
    uint8_t grounded = 0;
    // Velocità massima con la corsa / senza, nella situazione attuale (per
    // mille; 1000 da accovacciati o in aria) e corsa attiva (bit 0).
    uint16_t runForward = 1000, runBackward = 1000, runSide = 1000;
    uint8_t moveFlags = 0;
    // Inclinazione: spostamento laterale della testa (mm) e rotazione (mrad),
    // già compresi in cameraX/cameraZ e roll.
    int16_t leanMove = 0, leanRoll = 0;
};
struct Snapshot {
    uint32_t epoch = 0, sequence = 0, acknowledgedInput = 0;
    // players[0] è l'host, players[1] il destinatario (acknowledgedInput si
    // riferisce ai suoi comandi), players[2..playerCount-1] gli altri ospiti.
    uint8_t playerCount = 2;
    PlayerState players[MaxPlayers];
    Snapshot() { for(size_t i = 0; i < MaxPlayers; ++i) players[i].id = uint8_t(i + 1); }
    // L'indice del giocatore con questo ID, o -1.
    int IndexOf(uint8_t id) const { for(int i = 0; i < int(playerCount); ++i) if(players[i].id == id) return i; return -1; }
};
// Roster della lobby (protocollo 20): l'host lo manda a ogni ospite quando
// cambia e ogni secondo (ping). phase: 0 lobby, 1 caricamento, 2 partita.
// Statistiche del collegamento con il peer (sovrimpressione di rete).
struct PeerStats { uint32_t rtt = 0, rttVariance = 0; float loss = 0; };
struct LobbyPlayer { uint8_t id = 0; bool ready = false, connected = false; uint16_t ping = 0; std::string name; };
struct LobbyState { uint8_t phase = 0, capacity = 2; std::vector<LobbyPlayer> players; };
std::vector<uint8_t> EncodeLobby(const LobbyState& lobby);
bool DecodeLobby(const uint8_t* data, size_t size, LobbyState& lobby);
// Nickname: 1..24 byte ASCII stampabili, senza spazi agli estremi.
bool ValidName(const std::string& name);
struct MapState { uint32_t epoch = 0; uint64_t fingerprint = 0; std::string file; };
enum class PlayerAction : uint8_t { Interact = 1, Lantern = 2, Attack = 3, UseInventory = 4, CombineInventory = 5, Ignite = 6, Jump = 7, Scroll = 8 }; // Scroll: pressed = su
// inputSequence: il comando di movimento del client nel cui tick l'azione è
// avvenuta. L'host la applica dopo aver simulato quel comando, così la mira
// del giocatore 2 è quella che il client aveva al clic (protocollo 17).
struct ActionRequest { uint32_t epoch = 0, sequence = 0, inputSequence = 0; PlayerAction action = PlayerAction::Interact; bool pressed = false; std::string item, secondItem; };
struct InventoryItem {
    std::string name, subtype, image, value, extraValue, nameEntry, descriptionEntry;
    uint8_t type = 0;
    uint16_t count = 1;
    int32_t amount = 0; // *1000
};
struct InventoryState { uint32_t epoch = 0, revision = 0; std::vector<InventoryItem> items; };
std::vector<uint8_t> EncodeInventory(const InventoryState& inventory);
bool DecodeInventory(const uint8_t* data, size_t size, InventoryState& inventory);
using Transform = std::array<int32_t, 12>; // row-major 3x4, translation *1000, rotation *10000
enum class MediaKind : uint8_t { Sound = 1, Particle = 2, Music = 3 };
struct MediaState {
    uint32_t epoch = 0, id = 0;
    MediaKind kind = MediaKind::Sound;
    uint8_t flags = 0; // kind-specific properties; bit 7 = removed
    std::string name, file;
    Transform transform = {};
    std::array<int32_t, 12> values = {};
};
std::vector<uint8_t> EncodeMedia(const MediaState& state);
bool DecodeMedia(const uint8_t* data, size_t size, MediaState& state);
struct Animation { uint16_t index = 0, weight = 0; uint32_t time = 0; };
struct EntityState {
    uint32_t epoch = 0, id = 0;
    uint32_t sequence = 0; // shared serial across reliable lifecycle and live poses
    bool liveMotion = false; // local receive metadata, excluded from the wire
    std::string name, file;
    uint8_t type = 0, flags = 0; // active, interaction disabled, destroyed, lit, locked, closed, effects, broken
    uint16_t subtype = 0;
    Transform transform = {}; // mesh/spawn transform
    std::array<int32_t, 3> scale = {{1000,1000,1000}};
    std::vector<Transform> bodies;
    std::vector<Animation> animations;
};
std::vector<uint8_t> EncodeEntity(const EntityState& entity);
bool DecodeEntity(const uint8_t* data, size_t size, EntityState& entity);
std::vector<uint8_t> EncodeSnapshot(const Snapshot& snapshot);
bool DecodeSnapshot(const uint8_t* data, size_t size, Snapshot& snapshot);
// Reliable ordered checkpoint/death transitions, independent of movement loss.
std::vector<uint8_t> EncodeLife(const Snapshot& snapshot);
bool DecodeLife(const uint8_t* data, size_t size, Snapshot& snapshot);
std::vector<uint8_t> EncodeMap(const MapState& map);
bool DecodeMap(const uint8_t* data, size_t size, MapState& map);
std::vector<uint8_t> EncodeInput(const PlayerInput& input);
bool DecodeInput(const uint8_t* data, size_t size, PlayerInput& input);
// The newest movement commands of one map epoch, oldest first (1..MaxInputBatch).
constexpr size_t MaxInputBatch = 6;
std::vector<uint8_t> EncodeInputBatch(const std::vector<PlayerInput>& inputs);
bool DecodeInputBatch(const uint8_t* data, size_t size, std::vector<PlayerInput>& inputs);
class Session {
public:
    using Logger = std::function<void(const std::string&)>;
    explicit Session(Logger logger);
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    bool StartHost(uint16_t port, bool resume = false);
    // Host con più ospiti: la Session usa il socket di un HostTransport, che
    // le passa gli eventi del suo peer con HandleEvent (vedi HostTransport.h).
    bool AttachHost(_ENetHost* host, uint16_t port, bool resume = false);
    bool HostAttached() const { return host_ && !ownsHost_ && role_ == Role::Host; }
    bool OwnsPeer(const _ENetPeer* peer) const { return peer && peer == peer_; }
    uint64_t ExpectedIdentity() const { return expectedIdentity_; }
    void ForgetIdentity() { expectedIdentity_ = 0; checkpointAck_ = 0; }
    void HandleEvent(const _ENetEvent& event);
    // ID di rete: sull'host quello che il Welcome assegna a questo ospite
    // (impostabile prima di StartHost), sul client il proprio.
    uint8_t GuestPlayerId() const { return guestId_; }
    bool SetGuestPlayerId(uint8_t id) { if(role_ != Role::Offline || id <= HostPlayerId || id > MaxPlayers) return false; guestId_ = id; return true; }
    // Nickname locale (mandato con Peer) e quello del compagno.
    void SetLocalName(const std::string& name);
    const std::string& LocalName() const { return localName_; }
    const std::string& RemoteName() const { return remoteName_; }
    bool SendLobby(const LobbyState& lobby);
    bool ReadLobby(LobbyState& lobby) const { if(!ready_ || !hasLobby_) return false; lobby = lobby_; return true; }
    bool StartClient(const std::string& address, uint16_t port, bool resume = false);
    void Stop();
    // Chiude per un errore: con un socket proprio come Stop; con quello di un
    // HostTransport stacca solo il peer (il posto resta, l'ospite può rientrare).
    void Close() { if(host_ && !ownsHost_) RecoverConnection("session error"); else Stop(); }
    void CloseVoluntarily();
    bool PartnerLeftVoluntarily() const { return partnerLeftVoluntarily_; }
    // Client: l'host ci ha tolto dalla lobby. Host: toglie l'ospite di questa
    // sessione e ne dimentica l'identità (il posto torna libero).
    bool Kicked() const { return kicked_; }
    void Kick();
    // Host: da quanto il peer di questa sessione se n'è andato (0 se collegato
    // o mai collegato).
    uint32_t DisconnectedMs() const;
    // Fault injection used only by the opt-in QA driver. Retain session identity.
    void SuspendTransportForTest();
    void Poll(); // non-blocking; caller owns scheduling
    void Flush(); // spedisce subito ciò che è in coda (snapshot di questo tick)
    // Notify the partner before synchronous native loading blocks the game loop.
    void BeginMapLoad();
    void RecoverConnection(const char* reason);
    bool SendInput(const PlayerInput& input);
    bool ReadInput(PlayerInput& input) const; // newest received; expires after 250 ms
    // Host: the command to simulate on this tick, one per call (see InputQueue).
    bool NextInput(PlayerInput& input, bool& repeated);
    bool CatchUpInput(PlayerInput& input) { return ready_ && inputQueue_.CatchUp(input); }
    size_t InputQueueDepth() const { return inputQueue_.Depth(); }
    size_t InputQueueTarget() const { return inputQueue_.Target(); }
    InputQueue::Stats TakeInputStats() { return inputQueue_.TakeStats(); }
    bool SendSnapshot(const Snapshot& snapshot);
    // Low-rate reliable pose on control channel; never a life discontinuity.
    bool SendSnapshotBackup(const Snapshot& snapshot);
    uint32_t SnapshotBackupsReceived() const { return snapshotBackups_; }
    bool ReadSnapshot(Snapshot& snapshot) const;
    bool SendLife(const Snapshot& snapshot);
    bool ReadLife(Snapshot& snapshot);
    bool SendMap(const MapState& map);
    bool ReadMap(MapState& map) const;
    bool SendMapReady(uint32_t epoch);
    bool IsMapReady(uint32_t epoch) const;
    bool SendEntity(const EntityState& entity);
    // Complete replaceable poses; never wait behind reliable world/media data.
    bool SendEntityMotion(const EntityState& entity);
    bool ReadEntity(EntityState& entity);
    bool SendAction(const ActionRequest& action);
    bool ReadAction(ActionRequest& action);
    bool SendWorldReady(uint32_t epoch);
    bool IsWorldReady(uint32_t epoch) const;
    bool SendWorldApplied(uint32_t epoch);
    bool IsWorldApplied(uint32_t epoch) const;
    bool SendInventory(const InventoryState& inventory);
    bool ReadInventory(InventoryState& inventory) const;
    bool SendPresentation(const Presentation& event);
    bool ReadPresentation(Presentation& event);
    bool SendLoadScreen(const LoadScreenInfo& info);
    bool ReadLoadScreen(LoadScreenInfo& info);
    bool SendMedia(const MediaState& state);
    bool ReadMedia(MediaState& state);
    bool SendJournal(const JournalState& state);
    bool ReadJournal(JournalState& state) const;
    bool SendCheckpoint(const CheckpointChunk& chunk);
    bool ReadCheckpoint(Checkpoint& checkpoint);
    bool AcknowledgeCheckpoint(uint32_t id);
    uint32_t CheckpointAcknowledged() const { return checkpointAck_; }
    // Uncongested path delay: minimum smoothed RTT over the last 15-30 s.
    uint32_t RttBaseline() const;
    // False while queues on the path inflate the RTT above that baseline.
    bool BulkLinkClear() const;
    bool Connected() const { return ready_; }
    Role GetRole() const { return role_; }
    uint32_t Ping() const;
    PeerStats Stats() const;
    // A map load is in progress on either side (host notice until world applied).
    bool Loading() const { return ready_ && loading_; }
    // Milliseconds since the last application packet from the peer; 0 offline.
    uint32_t ApplicationAgeMs() const;
    void SetLobbyReady(bool ready);
    bool LobbyReady() const { return Connected() && localReady_ && remoteReady_; }
    bool LocalReady() const { return localReady_; }
    bool RemoteReady() const { return remoteReady_; }
    uint32_t Generation() const { return generation_; }
    bool AttemptActive() const { return peer_ != nullptr; }
    bool RetryAllowed() const { return !fatal_; }
    const std::string& RemoteAddress() const { return remoteAddress_; }
    uint16_t RemotePort() const { return remotePort_; }
    uint16_t ListenPort() const { return listenPort_; }
    void SetListenPort(uint16_t port) { listenPort_ = port; }
    uint64_t LocalIdentity() const { return identity_; }
    bool SetLocalIdentity(uint64_t identity) { if(role_ != Role::Offline || !identity) return false; identity_ = identity; return true; }
private:
    bool Initialize();
    void Maintain(uint32_t now);
    bool Send(const std::vector<uint8_t>& bytes, uint8_t channel, bool reliable, bool bulk = false);
    bool BulkReady(size_t bytes) const;
    void Receive(const uint8_t* data, size_t size, uint8_t channel);
    void Reject(const char* reason);
    void SetLoading(bool loading);
    void ClearPeerState();
    void BoundReliableRetries();
    Logger log_;
    _ENetHost* host_ = nullptr;
    _ENetPeer* peer_ = nullptr;
    Role role_ = Role::Offline;
    bool ownsHost_ = true; // false: socket di un HostTransport
    uint8_t guestId_ = 2;
    std::string localName_, remoteName_;
    LobbyState lobby_;
    bool hasLobby_ = false;
    bool initialized_ = false, ready_ = false, hasInput_ = false;
    uint32_t started_ = 0, lastInput_ = 0;
    uint32_t lastPoll_ = 0, lastPacket_ = 0;
    uint32_t lastDiagnostic_ = 0;
    uint32_t rttWindowMin_ = 0, rttPreviousMin_ = 0, rttWindowAt_ = 0;
    uint32_t transportDatagramBytes_ = TransportDatagramBytes, lastSocketError_ = 0;
    PlayerInput input_;
    InputQueue inputQueue_;
    std::deque<PlayerInput> sentInputs_;
    Snapshot snapshot_;
    MapState map_;
    bool hasSnapshot_ = false, hasMap_ = false;
    uint32_t readyEpoch_ = 0, snapshotBackups_ = 0;
    std::deque<EntityState> entities_;
    std::map<uint32_t, EntityState> entityMotion_;
    std::map<uint32_t, uint32_t> entitySequences_;
    std::deque<ActionRequest> actions_;
    uint32_t lastAction_ = 0;
    bool hasAction_ = false;
    uint32_t worldReadyEpoch_ = 0;
    uint32_t worldAppliedEpoch_ = 0, loadingStarted_ = 0, mapReadyAt_ = 0, oldestBulkQueue_ = 0, oldestBulkAt_ = 0;
    bool loading_ = false;
    InventoryState inventory_;
    bool hasInventory_ = false;
    std::deque<Presentation> presentation_;
    std::deque<LoadScreenInfo> loadScreen_;
    std::deque<MediaState> media_;
    std::deque<Snapshot> life_;
    bool hasLife_ = false;
    uint32_t lastLife_ = 0;
    JournalState journal_;
    bool hasJournal_ = false;
    uint64_t identity_ = 0, expectedIdentity_ = 0;
    uint32_t generation_ = 0;
    bool fatal_ = false, localReady_ = true, remoteReady_ = false;
    bool closing_ = false, partnerLeftVoluntarily_ = false, kicked_ = false;
    uint32_t closeStarted_ = 0, disconnectedAt_ = 0;
    uint16_t listenPort_ = DefaultPort, remotePort_ = DefaultPort;
    std::string remoteAddress_;
    CheckpointReceiver checkpointReceiver_;
    uint32_t checkpointAck_ = 0;
    uint32_t checkpointSent_ = 0, checkpointDelivered_ = 0;
};
}
