// SPDX-License-Identifier: GPL-3.0-or-later
#include "LuxNetwork.h"
#include "LuxMainMenu.h"
#include "LuxSteam.h"
#include "LuxPlayer.h"
#include "LuxMapHandler.h"
#include "LuxMap.h"
#include "LuxInputHandler.h"
#include "LuxPlayerState.h"
#include "LuxPlayerHelpers.h"
#include "LuxPlayerHands.h"
#include "LuxHandObject.h"
#include "LuxPlayerAvatar.h"
#include "LuxProp.h"
#include "LuxArea.h"
#include "LuxProp_Lamp.h"
#include "LuxProp_EmotionStone.h"
#include "LuxMoveState_Normal.h"
#include "LuxProp_SwingDoor.h"
#include "LuxProp_Lever.h"
#include "LuxProp_Wheel.h"
#include "LuxEnemy.h"
#include "LuxInventory.h"
#include "LuxProp_Item.h"
#include "LuxSaveHandler.h"
#include "LuxEffectHandler.h"
#include "LuxJournal.h"
#include "LuxMessageHandler.h"
#include "LuxHintHandler.h"
#include "LuxMusicHandler.h"
#include "LuxHelpFuncs.h"
#include "LuxLoadScreenHandler.h"
#include "LuxSavedGameTypes.h"
#include "LuxSavedGame.h"
#include "LuxMapHelper.h"
#include "LuxAreaNodes.h"
#include "impl/tinyXML/tinyxml.h"
#include "resources/BinaryBuffer.h"
#include "../../../HPL2/dependencies/sources/zlib/zlib.h"
#include <cstring>
#include "resources/SoundEntityManager.h"
#include "resources/ParticleManager.h"
#include "network/ScriptPreloads.h"
#include "sound/SoundEntityData.h"
#include "sound/SoundChannel.h"
#include "scene/Node3D.h"
#include <cstdio>
#include <ctime>
#include "impl/ImGuiConsole.h"
#include <cstdlib>
#include <cmath>
#include <algorithm>
#include <future>
#include <thread>
#include <limits>
#include <stdexcept>
#include <atomic>
namespace {
bool TestFlag(const char* name) {
    const char* value = std::getenv(name);
    return value && std::string(value) == "1";
}
std::string MediaAssetName(std::string file) {
    std::replace(file.begin(), file.end(), '\\', '/');
    // Original .ent files can retain the author's E:/Projects/... pathname.
    // HPL already loaded these through its filename fallback. Transmit that
    // logical resource name rather than an unusable or absolute wire path.
    if(file.find(':') != std::string::npos || file.find("..") != std::string::npos || (!file.empty() && file[0] == '/'))
        file = cString::GetFileName(file);
    return file;
}
bool Port(const std::string& text, uint16_t& value) {
    if (text.empty() || text.size() > 5) return false;
    unsigned number = 0;
    for (char c : text) { if (c < '0' || c > '9') return false; number = number * 10 + (c - '0'); }
    if (!number || number > 65535) return false;
    value = uint16_t(number); return true;
}
// Local wall-clock time, HH:MM:SS.mmm. The [t=...] counters are per-PC
// monotonic clocks; this is what lines up with the partner's hpl.log and with
// tools/NetworkProbe.ps1 (PC clocks still differ by their own offset).
static std::string LocalClock() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    const int millis = int(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000);
    std::tm local = {};
    localtime_s(&local, &seconds);
    char text[16];
    std::snprintf(text, sizeof(text), "%02d:%02d:%02d.%03d", local.tm_hour, local.tm_min, local.tm_sec, millis);
    return text;
}
void NetLog(const std::string& line) {
    std::string text = line;
    if(line.compare(0, 10, "[NET/DIAG]") == 0 || line.compare(0, 16, "[NET/CONNECTION]") == 0 || line.compare(0, 14, "[NET/RECOVERY]") == 0)
        text += " @" + LocalClock();
    Log("%s\n", text.c_str());
    cImGuiConsole::AddLog("%s", text.c_str());
}
online::Transform PackTransform(const cMatrixf& matrix) {
    online::Transform result;
    for(int r = 0; r < 3; ++r) for(int c = 0; c < 4; ++c) {
        const float scale = c == 3 ? 1000.0f : 10000.0f;
        result[r * 4 + c] = int32_t(std::round(matrix.m[r][c] * scale));
    }
    return result;
}
cMatrixf UnpackTransform(const online::Transform& values) {
    cMatrixf result = cMatrixf::Identity;
    for(int r = 0; r < 3; ++r) for(int c = 0; c < 4; ++c)
        result.m[r][c] = values[r * 4 + c] / (c == 3 ? 1000.0f : 10000.0f);
    return result;
}
void EnsureMediaIDs(cWorld* world, int& next) {
    auto sounds = world->GetSoundEntityIterator();
    auto particles = world->GetParticleSystemIterator();
    while(sounds.HasNext()) next = std::max(next, sounds.Next()->GetUniqueID() + 1);
    while(particles.HasNext()) next = std::max(next, particles.Next()->GetUniqueID() + 1);
    sounds = world->GetSoundEntityIterator(); particles = world->GetParticleSystemIterator();
    while(sounds.HasNext()) { auto* object = sounds.Next(); if(object->GetUniqueID() < 0) object->SetUniqueID(next++); }
    while(particles.HasNext()) { auto* object = particles.Next(); if(object->GetUniqueID() < 0) object->SetUniqueID(next++); }
}
uint64_t MapFingerprint(const std::string& name) {
    uint64_t hash = 14695981039346656037ull;
    auto* searcher = gpBase->mpEngine->GetResources()->GetFileSearcher();
    for(int kind = 0; kind < 2; ++kind) {
        const tString file = kind ? cString::SetFileExt(name, "hps") : name;
        tWString path = searcher->GetFilePath(file);
        if(path.empty()) { if(!kind) return 0; hash ^= 0xff; hash *= 1099511628211ull; continue; }
        FILE* input = cPlatform::OpenFile(path, _W("rb"));
        if(!input) return 0;
        hash ^= uint8_t(kind); hash *= 1099511628211ull;
        uint8_t buffer[65536]; size_t count;
        while((count = std::fread(buffer, 1, sizeof(buffer), input)) != 0)
            for(size_t i = 0; i < count; ++i) { hash ^= buffer[i]; hash *= 1099511628211ull; }
        const bool error = std::ferror(input) != 0; std::fclose(input);
        if(error) return 0;
    }
    return hash;
}
void PreloadReplicaAssets(const std::string& map) {
    auto* resources = gpBase->mpEngine->GetResources();
    const auto path = resources->GetFileSearcher()->GetFilePath(cString::SetFileExt(map,"hps"));
    if(path.empty()) return;
    FILE* input = cPlatform::OpenFile(path,_W("rb")); if(!input) return;
    std::string script; char buffer[8192]; size_t count;
    while((count = std::fread(buffer,1,sizeof(buffer),input)) != 0 && script.size() <= 2*1024*1024) script.append(buffer,count);
    const bool error = std::ferror(input) != 0; std::fclose(input); if(error) return;
    const auto start = std::chrono::steady_clock::now(); unsigned sounds = 0, particles = 0;
    for(const auto& asset : online::ScriptPreloads(script)) {
        if(asset.particle) { resources->GetParticleManager()->Preload(asset.file); ++particles; }
        else { resources->GetSoundEntityManager()->Preload(asset.file); ++sounds; }
    }
    NetLog("[NET/MAP] Replica assets preloaded sounds=" + std::to_string(sounds) + " particles=" + std::to_string(particles) +
        " load_us=" + std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-start).count()));
}
}
static std::string CleanNickname(const std::string& text);
cLuxNetwork::cLuxNetwork() : iLuxUpdateable("LuxNetwork") { mSession.reset(new online::Session(NetLog)); mLinks.resize(1); }
cLuxNetwork::~cLuxNetwork() {
    for (const char* name : {"net_host", "net_join", "net_disconnect", "net_status", "net_ping"})
        cImGuiConsole::UnregisterCommand(name);
}
void cLuxNetwork::OnStart() {
    const auto lastRole = gpBase->mpMainConfig->GetString("Online","LastRole","");
    mLastRole = lastRole == "host" ? online::Role::Host : lastRole == "client" ? online::Role::Client : online::Role::Offline;
    mClearImage = gpBase->mpMainConfig->GetBool("Online","ClearImage",true);
    mCapacity = std::max(2, std::min(int(online::MaxPlayers), gpBase->mpMainConfig->GetInt("Online","Players",2)));
    {
        std::string name = gpBase->mpMainConfig->GetString("Online","Nickname","");
        if(const char* forced = std::getenv("AMNESIA_NET_NAME")) name = forced;
        if(CleanNickname(name).empty() && luxsteam::Available()) name = luxsteam::UserName(luxsteam::LocalUser());
        if(CleanNickname(name).empty()) { const char* user = std::getenv("USERNAME"); name = user ? user : "Player"; }
        mNickname = CleanNickname(name); if(mNickname.empty()) mNickname = "Player";
        mSession->SetLocalName(mNickname);
    }
    if(const char* players = std::getenv("AMNESIA_NET_PLAYERS")) mCapacity = std::max(2, std::min(int(online::MaxPlayers), std::atoi(players)));
    mNameplateMode = std::max(0, std::min(3, gpBase->mpMainConfig->GetInt("Online","Nameplates",2)));
    if(const char* plates = std::getenv("AMNESIA_NET_NAMEPLATES")) mNameplateMode = std::max(0, std::min(3, std::atoi(plates)));
    {
        // Tasti configurabili (F6..F11): elenco compagni, rete, bug.
        auto key = [](const tString& name, eKey fallback) {
            const tString keys[] = {"F6","F7","F9","F10","F11"}; const eKey codes[] = {eKey_F6,eKey_F7,eKey_F9,eKey_F10,eKey_F11};
            for(int i = 0; i < 5; ++i) if(cString::ToUpperCase(name) == keys[i]) return int(codes[i]);
            return int(fallback);
        };
        mRosterKey = key(gpBase->mpMainConfig->GetString("Online","RosterKey","F6"), eKey_F6);
        mOverlayKey = key(gpBase->mpMainConfig->GetString("Online","OverlayKey","F7"), eKey_F7);
        mBugKey = key(gpBase->mpMainConfig->GetString("Online","BugKey","F9"), eKey_F9);
    }
    const tString savedIdentity = gpBase->mpMainConfig->GetString("Online","ResumeIdentity","");
    char* identityEnd = NULL; const uint64_t identity = std::strtoull(savedIdentity.c_str(),&identityEnd,10);
    if(!savedIdentity.empty() && identityEnd && !*identityEnd && identity) mSession->SetLocalIdentity(identity);
    else {
        gpBase->mpMainConfig->SetString("Online","ResumeIdentity",std::to_string(mSession->LocalIdentity()));
        if(gpBase->mbSaveConfigAtExit) gpBase->mpMainConfig->Save();
    }
    // Prove: identità fissa per istanza (i profili di prova non salvano la
    // configurazione), così un client riavviato rientra come lo stesso PC.
    if(const char* fixed = std::getenv("AMNESIA_NET_TEST_IDENTITY")) { const uint64_t value = std::strtoull(fixed, NULL, 10); if(value) mSession->SetLocalIdentity(value); }
    mOriginalFocusWait = gpBase->mpEngine->GetWaitIfAppOutOfFocus();
    const char* smoke = std::getenv("AMNESIA_NET_SMOKE_SECONDS");
    if (smoke && Port(smoke, mSmokeSeconds) && mSmokeSeconds <= 900)
        mSmokeStart = std::chrono::steady_clock::now();
    else mSmokeSeconds = 0;
    mTestMovement = mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_MOVEMENT");
    if(mSmokeSeconds) { const char* test = std::getenv("AMNESIA_NET_TEST_RECOVERY"); if(test) mRecoveryTest = std::string(test) == "migrate" ? 2 : std::string(test) == "reconnect" ? 1 : 0; }
    const char* drive = std::getenv("AMNESIA_NET_TEST_DRIVE_FILE");
    if(mSmokeSeconds && drive && *drive) {
        mQADriveFile = drive;
        NetLog("[NET/QA] Input driver enabled; original physics and campaign scripts retained");
    }
    cImGuiConsole::RegisterCommand("net_host", "net_host [port] - listen (connectivity prototype)",
        [this](const cImGuiConsole::tArgs& args) {
            uint16_t port = online::DefaultPort;
            if (args.size() > 1 || (!args.empty() && !Port(args[0], port))) { NetLog("[NET] Usage: net_host [1..65535]"); return; }
            Host(port);
        });
    cImGuiConsole::RegisterCommand("net_join", "net_join IP [port] - connect (connectivity prototype)",
        [this](const cImGuiConsole::tArgs& args) {
            uint16_t port = online::DefaultPort;
            if (args.empty() || args.size() > 2 || (args.size() == 2 && !Port(args[1], port))) { NetLog("[NET] Usage: net_join IP [1..65535]"); return; }
            Join(args[0], port);
        });
    cImGuiConsole::RegisterCommand("net_disconnect", "net_disconnect - close session",
        [this](const cImGuiConsole::tArgs&) { Disconnect(); NetLog("[NET/CONNECTION] Session closed"); });
    cImGuiConsole::RegisterCommand("net_status", "net_status - role and handshake status",
        [this](const cImGuiConsole::tArgs&) {
            const char* role = mSession->GetRole() == online::Role::Host ? "host" : mSession->GetRole() == online::Role::Client ? "client" : "offline";
            NetLog(std::string("[NET] role=") + role + " connected=" + (mSession->Connected() ? "yes" : "no") + " protocol=" + std::to_string(online::ProtocolVersion) + "; epoch=" + std::to_string(mEpoch));
        });
    cImGuiConsole::RegisterCommand("net_ping", "net_ping - ENet round trip milliseconds",
        [this](const cImGuiConsole::tArgs&) { NetLog("[NET] RTT=" + std::to_string(mSession->Ping()) + " ms"); });
    // Environment leaves Amnesia's legacy init-config command line intact.
    const char* role = std::getenv("AMNESIA_NET_ROLE");
    if (!role) {
        if (mSmokeSeconds) gpBase->mpEngine->SetWaitIfAppOutOfFocus(false);
        return;
    }
    uint16_t port = online::DefaultPort;
    const char* portText = std::getenv("AMNESIA_NET_PORT");
    if (portText && !Port(portText, port)) { NetLog("[NET] Invalid AMNESIA_NET_PORT"); return; }
    // Prova della lobby: come dal menu, si parte "non pronto".
    if (TestFlag("AMNESIA_NET_TEST_LOBBY")) SetLocalReady(false);
    if (std::string(role) == "host") Host(port);
    else if (std::string(role) == "client") {
        const char* address = std::getenv("AMNESIA_NET_ADDRESS");
        // Prova degli inviti: il client entra solo dall'invito Steam (finto).
        if(std::getenv("AMNESIA_NET_TEST_STEAM_JOIN")) NetLog("[NET/STEAM] QA client waits for the Steam join request");
        else Join(address ? address : "127.0.0.1", port);
    } else NetLog("[NET] AMNESIA_NET_ROLE must be host or client");
    if (mSession->GetRole() != online::Role::Offline || mSmokeSeconds)
        gpBase->mpEngine->SetWaitIfAppOutOfFocus(false);
}
void cLuxNetwork::Update(float timeStep) {
    luxsteam::Update();
    UpdateSteam();
    gpBase->mpEngine->SetWaitIfAppOutOfFocus(
        mSession->GetRole() == online::Role::Offline && !mSmokeSeconds ? mOriginalFocusWait : false);
    PollTransport();
    if(!mTestLanternSounds.empty()) {
        // HPL starts a newly created GUI entry in the following sound update.
        // Validate its pointer and ID before inspecting that live channel.
        auto* handler = gpBase->mpEngine->GetSound()->GetSoundHandler();
        for(auto it = mTestLanternSounds.begin(); it != mTestLanternSounds.end();) {
            const bool valid = handler->IsValid(it->entry, it->id);
            auto* channel = valid ? it->entry->GetChannel() : NULL;
            const bool playing = channel && channel->IsPlaying() && channel->GetVolume() > 0;
            if(playing) {
                NetLog("[NET/TEST] Owner lantern audio channel playing=1 file=" + it->asset + " target=2");
                it = mTestLanternSounds.erase(it);
            } else if(!valid || std::chrono::steady_clock::now()-it->queuedAt > std::chrono::seconds(1)) {
                NetLog("[NET/TEST] Owner lantern audio channel FAILED file=" + it->asset);
                it = mTestLanternSounds.erase(it);
            } else ++it;
        }
    }
    ForEachLink([&] { UpdateLinkConnection(); });
    UpdateLobbyRoster();
    UpdateIdentityKeys();
    // QA -Replication: anche l'host cammina (i suoi passi devono arrivare al
    // client nella sua posizione, mentre il client riceve i propri).
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_PICKUP") && !TestFlag("AMNESIA_NET_TEST_CAMPAIGN") && mSession->GetRole() == online::Role::Host && gpBase->mpPlayer->GetCharacterBody()) {
        const float elapsed = std::chrono::duration<float>(std::chrono::steady_clock::now() - mSmokeStart).count();
        if(elapsed > 10 && elapsed < 14) gpBase->mpPlayer->GetCharacterBody()->Move(eCharDir_Forward, (int(elapsed) % 2) ? 1.0f : -1.0f);
    }
    // Diagnostica: suoni del mondo in riproduzione, ogni 10 s (host e client).
    if(mSmokeSeconds && mSession->Connected() && gpBase->mpMapHandler->GetCurrentMap()) {
        const auto soundNow = std::chrono::steady_clock::now();
        if(soundNow - mSoundReportAt > std::chrono::seconds(10)) {
            mSoundReportAt = soundNow;
            unsigned playing = 0, total = 0;
            auto it = gpBase->mpMapHandler->GetCurrentMap()->GetWorld()->GetSoundEntityIterator();
            while(it.HasNext()) { cSoundEntity* sound = it.Next(); if(sound->GetName() == "net_partner_sound") continue; ++total; if(!sound->IsStopped()) ++playing; }
            NetLog("[NET/MEDIA] World sounds epoch=" + std::to_string(mEpoch) + " total=" + std::to_string(total) + " playing=" + std::to_string(playing) +
                " map=" + gpBase->mpMapHandler->GetCurrentMap()->GetName());
        }
    }
    const auto replicationStart = std::chrono::steady_clock::now();
    ForEachLink([&] { UpdateReplication(timeStep); });
    // Gli snapshot di questo tick partono subito, non al Poll del tick dopo.
    FlushTransport();
    UpdateGameShot();
    if(!mPendingPickups.empty()) {
        const auto now = std::chrono::steady_clock::now();
        cLuxMap* map = gpBase->mpMapHandler->GetCurrentMap();
        for(auto it = mPendingPickups.begin(); it != mPendingPickups.end();) {
            if(now - it->at < std::chrono::milliseconds(1500)) { ++it; continue; }
            iLuxEntity* entity = map ? map->GetEntityByID(it->id) : NULL;
            if(entity && !entity->IsActive()) { entity->SetActive(true); NetLog("[NET/WORLD] Host kept an item the client tried to pick up; shown again"); }
            it = mPendingPickups.erase(it);
        }
    }
    if(mSession->GetRole() != online::Role::Offline) {
        const auto replicationEnd = std::chrono::steady_clock::now();
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(replicationEnd-replicationStart).count();
        mReplicationTotalUs += us; mReplicationMaxUs = std::max(mReplicationMaxUs,int64_t(us)); ++mReplicationSamples;
        if(!mReplicationStatsAt.time_since_epoch().count()) mReplicationStatsAt = replicationEnd;
        if(replicationEnd-mReplicationStatsAt >= std::chrono::seconds(5)) {
            NetLog("[NET/PERF] Replication role=" + std::string(IsClientReplica() ? "client" : "host") +
                " average_us=" + std::to_string(mReplicationTotalUs/mReplicationSamples) + " max_us=" + std::to_string(mReplicationMaxUs));
            if(IsClientReplica() && mSnapshotGapSamples) {
                NetLog("[NET/STATS] Player state intervals average_ms=" + std::to_string(mSnapshotGapTotalMs/mSnapshotGapSamples) +
                    " max_ms=" + std::to_string(mSnapshotGapMaxMs) + " samples=" + std::to_string(mSnapshotGapSamples));
                mSnapshotGapTotalMs = mSnapshotGapMaxMs = 0; mSnapshotGapSamples = 0;
            }
            mReplicationStatsAt = replicationEnd; mReplicationTotalUs = mReplicationMaxUs = mReplicationSamples = 0;
        }
    }
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_VISIBILITY_PROPS")) UpdateVisibilityPropsTest(gpBase->mpMapHandler->GetCurrentMap());
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_EFFECTS")) UpdateEffectsTest(gpBase->mpMapHandler->GetCurrentMap());
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_STAIRS")) UpdateStairsTest(gpBase->mpMapHandler->GetCurrentMap(),timeStep);
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_GATE")) UpdateGateTest(gpBase->mpMapHandler->GetCurrentMap());
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_LEVERS")) UpdateLeverTest(gpBase->mpMapHandler->GetCurrentMap());
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_FLASHBACK")) UpdateFlashbackTest(gpBase->mpMapHandler->GetCurrentMap());
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_FAIRNESS")) UpdateFairnessTest(gpBase->mpMapHandler->GetCurrentMap());
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_DOOR")) UpdateDoorTest(gpBase->mpMapHandler->GetCurrentMap());
    if(mSmokeSeconds && std::getenv("AMNESIA_NET_TEST_BREAK_HELD")) UpdateBreakHeldTest(gpBase->mpMapHandler->GetCurrentMap());
    if(mSmokeSeconds && std::getenv("AMNESIA_NET_TEST_LANDING")) UpdateLandingTest(gpBase->mpMapHandler->GetCurrentMap());
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_ITEM_PATH")) UpdateItemPathTest();
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_PARTY")) UpdatePartyTest(gpBase->mpMapHandler->GetCurrentMap());
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_SPAWN") && !IsClientReplica() && !mSpawnTestStarted &&
        mSession->Connected() && mSession->IsWorldApplied(mEpoch) && gpBase->mpPlayer2 && gpBase->mpMapHandler->GetCurrentMap()) {
        // A crouch-height crawl space with no room around the host (as under the
        // 15_prison_south hole): recreating P2 must not close the session.
        const auto now = std::chrono::steady_clock::now();
        if(!mSpawnTestAt.time_since_epoch().count()) mSpawnTestAt = now;
        else if(now - mSpawnTestAt >= std::chrono::seconds(2)) {
            mSpawnTestStarted = true;
            cLuxMap* map = gpBase->mpMapHandler->GetCurrentMap();
            auto* world = map->GetPhysicsWorld();
            const cVector3f origin(100, 30, 100);
            world->SetWorldSize(cVector3f(-200,-100,-200), cVector3f(200,100,200));
            auto box = [&](const char* name, cVector3f size, cVector3f position) {
                auto* body = world->CreateBody(name, world->CreateBoxShape(size, NULL));
                body->SetMass(0); body->SetPosition(origin + position); body->SetCollideCharacter(true);
            };
            box("online_qa_crawl_floor", cVector3f(4, .3f, 4), cVector3f(0, -.15f, 0));
            box("online_qa_crawl_ceiling", cVector3f(4, .3f, 4), cVector3f(0, 1.45f, 0));
            box("online_qa_crawl_wall_n", cVector3f(1.5f, 1.3f, .2f), cVector3f(0, .65f, -.65f));
            box("online_qa_crawl_wall_s", cVector3f(1.5f, 1.3f, .2f), cVector3f(0, .65f, .65f));
            box("online_qa_crawl_wall_e", cVector3f(.2f, 1.3f, 1.5f), cVector3f(.65f, .65f, 0));
            box("online_qa_crawl_wall_w", cVector3f(.2f, 1.3f, 1.5f), cVector3f(-.65f, .65f, 0));
            auto* host = gpBase->mpPlayer;
            static_cast<cLuxMoveState_Normal*>(host->GetMoveStateData(eLuxMoveState_Normal))->SetCrouch(true);
            host->GetCharacterBody()->SetFeetPosition(origin + cVector3f(0, .01f, 0));
            NetLog("[NET/TEST] Host crouched in a closed crawl space; recreating Player 2");
            gpBase->mpMapHandler->DestroyPlayer2(map);
            mRemotePlayer2 = NULL;
        }
    }
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_LEVEL_DOOR") && !IsClientReplica() && !mLevelDoorTestStarted &&
        mSession->Connected() && mSession->IsWorldApplied(mEpoch) && gpBase->mpMapHandler->GetCurrentMap()) {
        // 12_storage's door back to 09_back_hall, verbatim from the original map.
        const auto now = std::chrono::steady_clock::now();
        if(!mLevelDoorTestAt.time_since_epoch().count()) mLevelDoorTestAt = now;
        else if(now - mLevelDoorTestAt >= std::chrono::seconds(2)) {
            mLevelDoorTestStarted = true;
            // First a 4 s game-thread stall with no load notice (as when the notice
            // was lost on 2026-10-22): the client must wait, not drop the session.
            NetLog("[NET/TEST] Host game thread stalled 4 s without load notice");
            std::this_thread::sleep_for(std::chrono::seconds(4));
            NetLog("[NET/TEST] Host using level door map file C:/SVN/amnesia/redist/maps/main/ch01/09_back_hall.map");
            // Una citazione vera della campagna per la schermata condivisa.
            gpBase->mpLoadScreenHandler->SetupLoadText("LoadingText", "Ch01_Diary01_", 6, "game_loading_catacombs.jpg");
            gpBase->mpMapHandler->ChangeMap("C:/SVN/amnesia/redist/maps/main/ch01/09_back_hall.map", "", "door_level_wood_open", "door_level_wood_close");
        }
    }
    UpdateRecoveryTest();
    UpdateMenuTest();
    UpdateLobbyTest();
    UpdateCampaignStartTest();
    UpdateCheckpoint(timeStep);
    if(IsClientReplica() && gpBase->mpEngine->GetUpdater()->GetCurrentContainerName() != "Default") {
        online::PlayerInput idle; auto* camera = gpBase->mpPlayer->GetCamera();
        idle.yaw = int16_t(std::atan2(std::sin(camera->GetYaw()),std::cos(camera->GetYaw()))*1000);
        idle.pitch = int16_t(std::max(-1.571f,std::min(1.571f,camera->GetPitch()))*1000);
        SendLocalInput(idle,timeStep);
    }
    cLuxMap* map = gpBase->mpMapHandler->GetCurrentMap();
    if(map && mSession->Connected() && !gpBase->mpMapHandler->GetCoopMode()) {
        map->GetWorld()->SetActive(true);
        if(gpBase->mpEngine->GetUpdater()->GetCurrentContainerName() != "Default") {
            gpBase->mpEngine->GetUpdater()->RunMessageOnContainer("Default", eUpdateableMessage_Update, timeStep);
            gpBase->mpEngine->GetUpdater()->RunMessageOnContainer("Default", eUpdateableMessage_PostUpdate, timeStep);
            map = gpBase->mpMapHandler->GetCurrentMap();
        }
    }
    {
        bool stop = false;
        ForEachLink([&] { if(!stop && !UpdateLinkPlayer(map)) stop = HostingMany() ? false : true; });
        if(stop) return;
    }
    if (mSmokeSeconds && std::chrono::steady_clock::now() - mSmokeStart >= std::chrono::seconds(mSmokeSeconds)) {
        mSmokeSeconds = 0;
        NetLog("[NET/TEST] Player sounds own_steps=" + std::to_string(mTestOwnStepSounds) + " partner_steps=" + std::to_string(mTestPartnerStepSounds));
        NetLog("[NET/TEST] Smoke test finished; exiting cleanly");
        mSession->CloseVoluntarily(); // QA timer completion is an intentional exit, not a simulated crash.
        gpBase->mpEngine->Exit();
    }
}
// Lega il collegamento `index`: i suoi dati diventano i campi di cLuxNetLink
// e il suo giocatore gpBase->mpPlayer2 (sull'host). Con un solo collegamento
// non fa nulla.
void cLuxNetwork::Bind(size_t index) {
    if(index == mBound || index >= mLinks.size()) return;
    cLuxNetLink& self = *this;
    self.mLinkPlayer = gpBase->mpPlayer2;
    std::swap(self, mLinks[mBound]);
    std::swap(self, mLinks[index]);
    gpBase->mpPlayer2 = self.mLinkPlayer;
    mBound = index;
}
void cLuxNetwork::PollTransport() {
    if(mTransport) mTransport->Poll();
    else mSession->Poll();
}
void cLuxNetwork::FlushTransport() {
    if(mTransport) mTransport->Flush();
    else mSession->Flush();
}
void cLuxNetwork::StopTransport() {
    Bind(0);
    if(mTransport) { mTransport->Stop(); mTransport.reset(); }
    // Collegamenti degli altri ospiti: i loro giocatori restano finché la
    // mappa non li distrugge (DestroyExtraPlayers), le sessioni si chiudono.
    for(size_t i = 1; i < mLinks.size(); ++i) if(mLinks[i].mSession) mLinks[i].mSession->Stop();
}
// Due giocatori: la sessione con il proprio socket, come nella 0.6.3 (anche la
// migrazione dell'host resta). Tre o quattro: un HostTransport con una
// sessione per ospite, ID 2..capienza.
bool cLuxNetwork::StartHostSessions(uint16_t port, bool resume) {
    StopTransport();
    if(mCapacity <= 2) { mLinks.resize(1); return mSession->StartHost(port, resume); }
    mSession->Stop();
    if(!resume) mLinks.resize(1);
    mLinks.resize(size_t(mCapacity - 1));
    std::vector<online::Session*> sessions{mSession.get()};
    for(size_t i = 1; i < mLinks.size(); ++i) {
        if(!mLinks[i].mSession) {
            const std::string tag = " player=" + std::to_string(i + 2);
            mLinks[i].mSession.reset(new online::Session([tag](const std::string& line) { NetLog(line + tag); }));
        }
        mLinks[i].mSession->SetLocalIdentity(mSession->LocalIdentity());
        mLinks[i].mSession->SetLocalName(mSession->LocalName());
        mLinks[i].mSession->SetLobbyReady(mSession->LocalReady());
        sessions.push_back(mLinks[i].mSession.get());
    }
    mTransport.reset(new online::HostTransport(NetLog));
    mTransport->SetOpenSlots(size_t(mCapacity - 1));
    if(!mTransport->Start(port, sessions, resume)) { mTransport.reset(); mLinks.resize(1); return false; }
    NetLog("[NET/LOBBY] Hosting up to " + std::to_string(mCapacity) + " players");
    return true;
}
// Nickname: lettere ASCII stampabili, al più 24 byte (vedi online::ValidName).
static std::string CleanNickname(const std::string& text) {
    std::string clean;
    for(char c : text) if(c >= 32 && c <= 126 && clean.size() < online::MaxNameBytes) clean += c;
    while(!clean.empty() && clean.front() == ' ') clean.erase(clean.begin());
    while(!clean.empty() && clean.back() == ' ') clean.pop_back();
    return clean;
}
void cLuxNetwork::SetNickname(const std::string& name) {
    std::string clean = CleanNickname(name);
    if(clean.empty()) clean = "Player";
    mNickname = clean;
    gpBase->mpMainConfig->SetString("Online","Nickname",clean);
    EachLink([&](cLuxNetLink& link, uint8_t) { if(link.mSession) link.mSession->SetLocalName(clean); });
}
void cLuxNetwork::SetLocalReady(bool ready) {
    EachLink([&](cLuxNetLink& link, uint8_t) { if(link.mSession) link.mSession->SetLobbyReady(ready); });
}
std::vector<cLuxNetwork::RosterEntry> cLuxNetwork::Roster() const {
    std::vector<RosterEntry> roster;
    if(IsClientReplica()) {
        online::LobbyState lobby;
        if(mSession->ReadLobby(lobby)) {
            for(const auto& player : lobby.players) {
                RosterEntry entry; entry.id = player.id; entry.name = player.name; entry.ready = player.ready;
                entry.connected = player.connected; entry.ping = player.ping; entry.self = player.id == mSession->GuestPlayerId();
                if(entry.self) { entry.name = mNickname; entry.ready = mSession->LocalReady(); entry.ping = uint16_t(std::min<uint32_t>(65535, mSession->Ping())); }
                roster.push_back(entry);
            }
            return roster;
        }
        // Host della 0.6.x o roster non ancora arrivato: due giocatori.
        RosterEntry host; host.id = online::HostPlayerId; host.name = mSession->RemoteName(); host.ready = mSession->RemoteReady(); host.connected = mSession->Connected();
        host.ping = uint16_t(std::min<uint32_t>(65535, mSession->Ping()));
        RosterEntry self; self.id = mSession->GuestPlayerId(); self.name = mNickname; self.ready = mSession->LocalReady(); self.connected = mSession->Connected(); self.self = true;
        roster.push_back(host); roster.push_back(self);
        return roster;
    }
    RosterEntry host; host.id = online::HostPlayerId; host.name = mNickname; host.ready = mSession->LocalReady(); host.connected = true; host.self = true;
    roster.push_back(host);
    for(size_t i = 0; i < mLinks.size(); ++i) {
        const cLuxNetLink& link = i == mBound ? static_cast<const cLuxNetLink&>(*this) : mLinks[i];
        if(!link.mSession) continue;
        RosterEntry guest; guest.id = uint8_t(online::HostPlayerId + 1 + i);
        guest.connected = link.mSession->Connected();
        if(guest.connected || link.mEverConnected || link.mSession->ExpectedIdentity()) {
            guest.name = link.mSession->RemoteName(); guest.ready = guest.connected && link.mSession->RemoteReady();
            guest.ping = uint16_t(std::min<uint32_t>(65535, link.mSession->Ping()));
        }
        roster.push_back(guest);
    }
    return roster;
}
bool cLuxNetwork::PlayerAbsent(const cLuxPlayer* player) const {
    if(!player || mSession->GetRole() != online::Role::Host) return false;
    bool absent = false;
    AnyLink([&](const cLuxNetLink& link) {
        const cLuxPlayer* own = &link == static_cast<const cLuxNetLink*>(this) ? gpBase->mpPlayer2 : link.mLinkPlayer;
        if(own != player || !link.mSession) return false;
        absent = !link.mSession->Connected() && (!link.mRecovering || link.mSession->PartnerLeftVoluntarily() ||
            std::chrono::steady_clock::now() - link.mRecoveryStart > std::chrono::seconds(AbsentAfterSeconds()));
        return true;
    });
    return absent;
}
int cLuxNetwork::ConnectedPlayers() const {
    if(IsClientReplica()) { int n = 0; for(const auto& entry : Roster()) if(entry.connected) ++n; return n; }
    int n = 1; AnyLink([&](const cLuxNetLink& link) { if(link.mSession && link.mSession->Connected()) ++n; return false; });
    return n;
}
bool cLuxNetwork::LobbyAllReady() const {
    if(mSession->GetRole() != online::Role::Host || !mSession->LocalReady()) return false;
    bool anyGuest = false, allReady = true;
    AnyLink([&](const cLuxNetLink& link) {
        if(link.mSession && link.mSession->Connected()) { anyGuest = true; allReady = allReady && link.mSession->RemoteReady(); }
        return false;
    });
    return anyGuest && allReady;
}
bool cLuxNetwork::StartAllowed(bool continueSave, std::string& why) const {
    const bool it = ItalianText();
    if(mSession->GetRole() != online::Role::Host) { why = it ? "Solo l'host puo avviare la campagna." : "Only the host can start the campaign."; return false; }
    if(gpBase->mpMapHandler->MapIsLoaded()) { why = it ? "La campagna e gia in corso." : "The campaign is already running."; return false; }
    if(!LobbyAllReady()) { why = it ? "Servono almeno due giocatori, tutti pronti." : "At least two players are needed, all of them ready."; return false; }
    if(continueSave && !gpBase->mpSaveHandler->SaveFileExists()) { why = it ? "Nessun salvataggio da continuare." : "There is no saved game to continue."; return false; }
    why.clear(); return true;
}
void cLuxNetwork::Kick(uint8_t id) {
    if(mSession->GetRole() != online::Role::Host || id <= online::HostPlayerId) return;
    // Solo nella lobby: in partita il posto e lo stato restano per il rientro.
    if(gpBase->mpMapHandler->MapIsLoaded()) return;
    const size_t index = size_t(id - online::HostPlayerId - 1);
    if(index >= mLinks.size()) return;
    cLuxNetLink& link = index == mBound ? static_cast<cLuxNetLink&>(*this) : mLinks[index];
    if(!link.mSession) return;
    NetLog("[NET/LOBBY] Host removed player=" + std::to_string(id) + " name=" + link.mSession->RemoteName());
    link.mSession->Kick(); link.mEverConnected = false; link.mRecovering = false;
}
// Host: manda a ogni ospite il roster quando cambia e ogni secondo (ping).
void cLuxNetwork::UpdateLobbyRoster() {
    if(mSession->GetRole() != online::Role::Host) return;
    online::LobbyState lobby; lobby.capacity = uint8_t(mCapacity);
    lobby.phase = gpBase->mpMapHandler->MapIsLoaded() ? 2 : 0;
    for(const auto& entry : Roster()) {
        online::LobbyPlayer player; player.id = entry.id; player.name = online::ValidName(entry.name) ? entry.name : "";
        player.ready = entry.ready; player.connected = entry.connected; player.ping = entry.ping;
        lobby.players.push_back(player);
    }
    const auto bytes = online::EncodeLobby(lobby);
    if(bytes.empty()) return;
    const auto now = std::chrono::steady_clock::now();
    EachLink([&](cLuxNetLink& link, uint8_t) {
        if(!link.mSession || !link.mSession->Connected()) { link.mLobbyBytes.clear(); return; }
        if(link.mLobbyBytes == bytes && now - link.mLobbySentAt < std::chrono::seconds(1)) return;
        if(link.mSession->SendLobby(lobby)) { link.mLobbyBytes = bytes; link.mLobbySentAt = now; }
    });
}
// Prova con 3-4 istanze del gioco (RunMultiPlayerSmoke.ps1). I client si
// muovono con i propri comandi (AMNESIA_NET_TEST_MOVEMENT); l'host controlla
// che ogni ospite abbia un corpo distinto e si sia mosso dal punto di comparsa,
// poi che un nemico scelga come bersaglio ciascun giocatore. Ogni client
// controlla di ricevere tutti i giocatori e di vederli muoversi.
void cLuxNetwork::UpdatePartyTest(cLuxMap* map) {
    if(!map || !gpBase->mpPlayer->GetCharacterBody()) return;
    const int expected = std::max(2, std::min(int(online::MaxPlayers), std::atoi(std::getenv("AMNESIA_NET_PLAYERS") ? std::getenv("AMNESIA_NET_PLAYERS") : "2")));
    const auto now = std::chrono::steady_clock::now();
    const bool logNow = now - mPartyLogAt > std::chrono::seconds(2);
    if(logNow) mPartyLogAt = now;
    if(IsClientReplica()) {
        if(mSnapshots.empty() || mPartyClientPassed) return;
        const auto& latest = mSnapshots.back().state;
        int moving = 0;
        for(int i = 0; i < int(latest.playerCount); ++i) {
            const auto& p = latest.players[i];
            if(p.id == mSession->GuestPlayerId()) continue;
            const cVector3f feet(p.x / 1000.0f, p.y / 1000.0f, p.z / 1000.0f);
            if(!mPartyAvatarStart.count(p.id)) mPartyAvatarStart[p.id] = feet;
            if((feet - mPartyAvatarStart[p.id]).Length() > 0.5f) mPartyAvatarMoved[p.id] = true;
        }
        for(const auto& moved : mPartyAvatarMoved) if(moved.second) ++moving;
        int bodies = 0;
        for(const auto& avatar : mExtraAvatars) if(avatar.player && avatar.player->GetCharacterBody()) ++bodies;
        if(logNow) NetLog("[NET/TEST] Party client id=" + std::to_string(mSession->GuestPlayerId()) + " players=" + std::to_string(latest.playerCount) +
            " extra_avatars=" + std::to_string(bodies) + " others_moved=" + std::to_string(moving));
        // L'host non cammina: si contano gli altri ospiti (expected - 2).
        if(int(latest.playerCount) == expected && bodies == expected - 2 && moving >= expected - 2 && mClientMoved) {
            mPartyClientPassed = true;
            if(!mPartyBugMarked) { mPartyBugMarked = true; MarkBug(); }
            NetLog("[NET/TEST] PASS party client id=" + std::to_string(mSession->GuestPlayerId()) + " players=" + std::to_string(expected) +
                " avatars=" + std::to_string(bodies) + " moving=" + std::to_string(moving));
        }
        return;
    }
    if(mSession->GetRole() != online::Role::Host) return;
    int guests = 0, moved = 0; std::vector<iPhysicsBody*> bodies; std::string detail;
    EachLink([&](cLuxNetLink& link, uint8_t id) {
        cLuxPlayer* player = &link == static_cast<cLuxNetLink*>(this) ? gpBase->mpPlayer2 : link.mLinkPlayer;
        if(!link.mSession || !link.mSession->Connected() || !player || !player->GetCharacterBody()) return;
        ++guests;
        const float distance = (player->GetCharacterBody()->GetFeetPosition() - link.mRemoteSpawnFeet).Length();
        if(distance > 0.5f) ++moved;
        bodies.push_back(player->GetCharacterBody()->GetCurrentBody());
        detail += " id" + std::to_string(id) + "_moved_m=" + std::to_string(distance) + " name=" + link.mSession->RemoteName();
    });
    std::sort(bodies.begin(), bodies.end());
    const bool distinct = std::unique(bodies.begin(), bodies.end()) == bodies.end();
    if(logNow) NetLog("[NET/TEST] Party host guests=" + std::to_string(guests) + " moved=" + std::to_string(moved) + " distinct_bodies=" + std::to_string(distinct) + detail);
    if(!mPartyHostPassed && guests == expected - 1 && moved == guests && distinct) {
        mPartyHostPassed = true;
        NetLog("[NET/TEST] PASS party host players=" + std::to_string(expected) + " guests_moved=" + std::to_string(moved) + " distinct_bodies=1");
    }
    if(mPartyHostPassed && !mPartyTargetsDone) {
        mPartyTargetsDone = true;
        const cVector3f position = gpBase->mpPlayer->GetCharacterBody()->GetFeetPosition() + gpBase->mpPlayer->GetCamera()->GetForward() * 3.0f;
        map->CreateEntity("online_party_grunt", "entities/enemy/servant_grunt/servant_grunt.ent", cMath::MatrixTranslate(position), cVector3f(1));
        iLuxEntity* entity = map->GetEntityByName("online_party_grunt");
        if(entity && entity->GetEntityType() == eLuxEntityType_Enemy) {
            iLuxEnemy* enemy = static_cast<iLuxEnemy*>(entity);
            enemy->SetActive(true); enemy->ChangeState(eLuxEnemyState_Wait); enemy->SetDisabled(true);
            std::string report; const bool ok = enemy->TestPartyTargeting(report);
            NetLog(std::string("[NET/TEST] ") + (ok ? "PASS" : "FAIL") + " party enemy targets every player" + report);
            map->DestroyEntity(enemy);
        } else NetLog("[NET/TEST] FAIL party enemy fixture creation");
    }
    // Interazioni: ogni ospite raccoglie il proprio acciarino; deve andare a lui.
    if(mPartyTargetsDone && !mPartyItemsSpawned) {
        mPartyItemsSpawned = true;
        // Ogni ospite accanto all'host (il punto di partenza è libero), rivolto
        // come lui: il percorso fatto camminando può finire dietro una
        // ragnatela o un altro oggetto che prende il fuoco dell'interazione.
        auto* hostBody = gpBase->mpPlayer->GetCharacterBody();
        const float hostYaw = hostBody->GetYaw();
        const cVector3f right(std::cos(hostYaw), 0, -std::sin(hostYaw));
        const float offsets[] = {0, 0.7f, -0.7f, 1.4f, -1.4f};
        EachLink([&](cLuxNetLink& link, uint8_t id) {
            cLuxPlayer* player = &link == static_cast<cLuxNetLink*>(this) ? gpBase->mpPlayer2 : link.mLinkPlayer;
            if(!link.mSession || !link.mSession->Connected() || !player || !player->GetCamera() || !player->GetCharacterBody()) return;
            const cVector3f feet = hostBody->GetFeetPosition() + right * offsets[std::min<int>(id - 1, 4)] + cVector3f(0, 0.02f, 0);
            player->GetCharacterBody()->SetFeetPosition(feet); player->GetCharacterBody()->SetForceVelocity(cVector3f(0));
            player->GetCharacterBody()->SetYaw(hostYaw); player->GetCamera()->SetYaw(hostYaw); player->GetCamera()->SetPitch(0);
            const std::string name = "online_party_item_" + std::to_string(id);
            const cVector3f forward(-std::sin(hostYaw), 0, -std::cos(hostYaw));
            const cVector3f position = feet + cVector3f(0, 1.1f, 0) + forward * 0.8f;
            map->CreateEntity(name, "entities/item/tinderbox/tinderbox.ent", cMath::MatrixTranslate(position), cVector3f(1));
            iLuxEntity* fixture = map->GetEntityByName(name);
            if(fixture && fixture->GetEntityType() == eLuxEntityType_Prop) {
                iLuxProp* prop = static_cast<iLuxProp*>(fixture);
                for(int i = 0; i < prop->GetBodyNum(); ++i) prop->GetBody(i)->SetMass(0);
                mPartyItemStart[id] = player->GetTinderboxes(); mPartyItemDone[id] = false;
            }
        });
        NetLog("[NET/TEST] Party items spawned for " + std::to_string(mPartyItemStart.size()) + " guests");
    }
    if(mPartyItemsSpawned && !mPartyItemsPassed && !mPartyItemStart.empty()) {
        bool all = true;
        EachLink([&](cLuxNetLink& link, uint8_t id) {
            if(!mPartyItemStart.count(id) || mPartyItemDone[id]) return;
            cLuxPlayer* player = &link == static_cast<cLuxNetLink*>(this) ? gpBase->mpPlayer2 : link.mLinkPlayer;
            if(iLuxEntity* item = map->GetEntityByName("online_party_item_" + std::to_string(id))) {
                all = false;
                if(logNow && player && player->GetCamera() && item->GetEntityType() == eLuxEntityType_Prop && static_cast<iLuxProp*>(item)->GetBodyNum()) {
                    const cVector3f to = static_cast<iLuxProp*>(item)->GetBody(0)->GetLocalPosition() - player->GetCamera()->GetPosition();
                    const float angle = cMath::ToDeg(std::acos(std::max(-1.0f, std::min(1.0f, cMath::Vector3Dot(cMath::Vector3Normalize(to), player->GetCamera()->GetForward())))));
                    NetLog("[NET/TEST] Party item waiting player=" + std::to_string(id) + " distance_m=" + std::to_string(to.Length()) + " aim_error_deg=" + std::to_string(angle) +
                        " focus=" + (player->GetEntityInFocus() ? player->GetEntityInFocus()->GetName() : std::string("none")) +
                        " state=" + std::to_string(int(player->GetCurrentState())) + " active=" + std::to_string(player->IsActive()));
                }
                return;
            }
            mPartyItemDone[id] = true;
            const bool mine = player && player->GetTinderboxes() == mPartyItemStart[id] + 1;
            NetLog(std::string("[NET/TEST] ") + (mine ? "Party item picked by its own player " : "FAIL party item went to someone else, player ") + std::to_string(id));
        });
        for(const auto& done : mPartyItemDone) all = all && done.second;
        if(all) { mPartyItemsPassed = true; NetLog("[NET/TEST] PASS party every guest picked up its own item"); if(!mPartyBugMarked) { mPartyBugMarked = true; MarkBug(); } }
    }
    UpdatePartyCampaign(map, expected);
}
void cLuxNetwork::UpdateIdentityKeys() {
    // Prova: uno screenshot qualche fotogramma dopo il primo nickname disegnato.
    if(mNameplateShotFrames > 0 && --mNameplateShotFrames == 0) {
        const char* path = std::getenv("AMNESIA_QA_NAMEPLATE_SHOT");
        cBitmap* bitmap = gpBase->mpEngine->GetGraphics()->GetLowLevel()->CopyFrameBufferToBitmap();
        if(bitmap && path) { gpBase->mpEngine->GetResources()->GetBitmapLoaderHandler()->SaveBitmap(bitmap, cString::To16Char(path), 0); NetLog(std::string("[NET/TEST] Nameplate screenshot saved ") + path); }
        if(bitmap) hplDelete(bitmap);
    }
    if(mSession->GetRole() == online::Role::Offline || !gpBase->mpMapHandler->GetCurrentMap()) return;
    auto* keyboard = gpBase->mpEngine->GetInput()->GetKeyboard();
    mRosterKeyDown = keyboard->KeyIsDown(eKey(mRosterKey));
    // Prove: elenco dei compagni e statistiche sempre aperti (screenshot).
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_PANELS")) { mRosterKeyDown = true; mOverlayOn = true; }
    const bool overlay = keyboard->KeyIsDown(eKey(mOverlayKey));
    if(overlay && !mOverlayKeyDown) { mOverlayOn = !mOverlayOn; NetLog(std::string("[NET/DIAG] Network overlay ") + (mOverlayOn ? "on" : "off")); }
    mOverlayKeyDown = overlay;
    const bool bug = keyboard->KeyIsDown(eKey(mBugKey));
    if(bug && !mBugKeyDown) MarkBug();
    mBugKeyDown = bug;
    // Nomi del roster ogni secondo (per nickname e elenco senza rifarlo a ogni fotogramma).
    const auto now = std::chrono::steady_clock::now();
    if(now - mRosterNamesAt > std::chrono::seconds(1)) {
        mRosterNamesAt = now; mRosterNames.clear();
        for(const auto& entry : Roster()) mRosterNames[entry.id] = entry.name;
    }
}
// Segnalazione di un bug durante la partita: tutto quello che serve a capire
// la situazione in una riga del log, più uno screenshot nella cartella del log.
void cLuxNetwork::MarkBug() {
    cLuxMap* map = gpBase->mpMapHandler->GetCurrentMap();
    cLuxPlayer* self = gpBase->mpPlayer;
    if(!map || !self || !self->GetCharacterBody()) return;
    const cVector3f feet = self->GetCharacterBody()->GetFeetPosition();
    std::string nearby;
    cLuxEntityIterator it = map->GetEntityIterator();
    unsigned count = 0;
    while(it.HasNext() && count < 12) {
        iLuxEntity* entity = it.Next();
        if(!entity->GetMeshEntity()) continue;
        if((entity->GetMeshEntity()->GetWorldPosition() - feet).Length() > 5) continue;
        nearby += (nearby.empty() ? "" : ",") + entity->GetName(); ++count;
    }
    char text[512];
    std::snprintf(text, sizeof text, "[NET/BUGMARK] player=%d name=%s role=%s map=%s epoch=%u feet=%.2f,%.2f,%.2f yaw=%.2f health=%.0f sanity=%.0f oil=%.0f state=%d dead=%d players=%d rtt_ms=%u",
        CoopPlayerId(self), mNickname.c_str(), IsClientReplica() ? "client" : "host", map->GetName().c_str(), mEpoch, feet.x, feet.y, feet.z,
        self->GetCamera()->GetYaw(), self->GetHealth(), self->GetSanity(), self->GetLampOil(), int(self->GetCurrentState()), self->IsDead() ? 1 : 0,
        ConnectedPlayers(), mSession->Ping());
    NetLog(std::string(text) + " nearby=" + nearby);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const tWString file = gpBase->msBaseSavePath + _W("bugmark_") + cString::To16Char(std::to_string(ms)) + _W(".png");
    cBitmap* bitmap = gpBase->mpEngine->GetGraphics()->GetLowLevel()->CopyFrameBufferToBitmap();
    if(bitmap) { gpBase->mpEngine->GetResources()->GetBitmapLoaderHandler()->SaveBitmap(bitmap, file, 0); hplDelete(bitmap); }
    NetLog("[NET/BUGMARK] screenshot=" + cString::To8Char(file));
}
// Nickname sopra i compagni, nel colore del giocatore. Solo se la testa è in
// vista (raggio della mappa che si ferma su muri e porte chiuse, come la vista
// dei nemici) e secondo la modalità scelta; mai la posizione attraverso i muri.
void cLuxNetwork::DrawCompanions() {
    cLuxPlayer* self = gpBase->mpPlayer;
    if(!self || !self->GetCamera()) return;
    cCamera* camera = self->GetCamera();
    const cVector2f virtualSize = gpBase->mpGameHudSet->GetVirtualSize();
    const cMatrixf viewProjection = cMath::MatrixMul(camera->GetProjectionMatrix(), camera->GetViewMatrix());
    cLuxPlayer* all[4]; const int count = CoopPlayers(all, 4);
    struct Shown { uint8_t id; float distance; bool dead, absent; };
    std::vector<Shown> list;
    for(int i = 0; i < count; ++i) {
        cLuxPlayer* other = all[i];
        if(other == self || !other->GetCharacterBody() || !other->GetCamera()) continue;
        const uint8_t id = uint8_t(CoopPlayerId(other));
        const bool absent = PlayerAbsent(other);
        list.push_back({id, (other->GetCamera()->GetPosition() - camera->GetPosition()).Length(), other->IsDead(), absent});
        if(mNameplateMode == 0 || absent || other->IsDead()) continue;
        const cVector3f head = other->GetCamera()->GetPosition() + cVector3f(0, 0.32f, 0);
        const cVector3f toHead = head - camera->GetPosition();
        const float distance = toHead.Length();
        const float maxDistance = mNameplateMode == 1 ? 25.0f : mNameplateMode == 2 ? 15.0f : 8.0f;
        // Sotto un metro il compagno riempie la vista (e la testa è al bordo):
        // niente nome.
        if(distance < 1.0f || distance > maxDistance) continue;
        if(mNameplateMode == 2) {
            // Guardando il compagno: entro ~7 gradi dalla direzione di vista.
            const float cosine = cMath::Vector3Dot(toHead / distance, camera->GetForward());
            if(cosine < std::cos(cMath::ToRad(7.0f) + std::atan2(0.4f, distance))) continue;
        }
        const cVector3f view = cMath::MatrixMul(camera->GetViewMatrix(), head);
        if(view.z >= -0.05f) continue; // dietro la telecamera
        if(!gpBase->mpMapHelper->CheckLineOfSight(camera->GetPosition(), head, true) &&
           !gpBase->mpMapHelper->CheckLineOfSight(camera->GetPosition(), other->GetCamera()->GetPosition() - cVector3f(0, 0.5f, 0), true)) continue;
        const cVector3f clip = cMath::MatrixMulDivideW(viewProjection, head);
        // Solo se il testo sta tutto nell'inquadratura.
        if(std::fabs(clip.x) > 0.85f || clip.y > 0.9f || clip.y < -0.9f) continue;
        const cVector2f screen((clip.x * 0.5f + 0.5f) * virtualSize.x, (0.5f - clip.y * 0.5f) * virtualSize.y);
        auto name = mRosterNames.find(id);
        const std::string text = name != mRosterNames.end() && !name->second.empty() ? name->second : "Player " + std::to_string(id);
        cColor color = PlayerColor(id);
        color.a = std::max(0.35f, std::min(0.9f, 1.2f - distance / maxDistance));
        const float size = std::max(11.0f, std::min(17.0f, 20.0f - distance * 0.6f));
        gpBase->mpGameHudSet->DrawFont(gpBase->mpDefaultFont, cVector3f(screen.x, screen.y, 25), cVector2f(size, size), color,
            eFontAlign_Center, eGuiMaterial_FontNormal, cString::UTF8ToWChar(text).c_str());
        if(mSmokeSeconds && !mTestNameplatesLogged[id]) {
            mTestNameplatesLogged[id] = true;
            if(mNameplateShotFrames < 0 && std::getenv("AMNESIA_QA_NAMEPLATE_SHOT")) mNameplateShotFrames = 3;
            NetLog("[NET/TEST] Nameplate shown for player " + std::to_string(id) + " name=" + text + " mode=" + std::to_string(mNameplateMode) +
                " distance_m=" + std::to_string(distance) + " color=" + std::to_string(color.r) + "," + std::to_string(color.g) + "," + std::to_string(color.b));
        }
    }
    if(!mRosterKeyDown) return;
    // Elenco dei compagni (F6): nome, ruolo, vivo/morto, collegato, ping. Niente posizioni.
    const bool it = ItalianText();
    float y = 70;
    gpBase->mpGameHudSet->DrawFont(gpBase->mpDefaultFont, cVector3f(30, y, 26), cVector2f(16, 16), cColor(0.85f, 0.85f),
        eFontAlign_Left, eGuiMaterial_FontNormal, it ? _W("Compagni") : _W("Companions"));
    for(const auto& entry : Roster()) {
        // Un posto mai occupato non è un compagno.
        if(!entry.connected && entry.name.empty()) continue;
        y += 22;
        std::string line = entry.name.empty() ? "Player " + std::to_string(entry.id) : entry.name;
        line += entry.id == online::HostPlayerId ? (it ? " - host" : " - host") : (it ? " - giocatore " : " - player ") + std::to_string(entry.id);
        if(entry.self) line += it ? " (tu)" : " (you)";
        bool dead = false, absent = !entry.connected;
        for(const auto& shown : list) if(shown.id == entry.id) { dead = shown.dead; absent = absent || shown.absent; }
        if(entry.self) dead = self->IsDead();
        line += absent ? (it ? " - disconnesso" : " - disconnected") : dead ? (it ? " - morto" : " - dead") : (it ? " - vivo" : " - alive");
        if(!entry.self && entry.connected && entry.ping) line += " - " + std::to_string(entry.ping) + " ms";
        gpBase->mpGameHudSet->DrawFont(gpBase->mpDefaultFont, cVector3f(30, y, 26), cVector2f(15, 15), PlayerColor(entry.id),
            eFontAlign_Left, eGuiMaterial_FontNormal, cString::UTF8ToWChar(line).c_str());
    }
}
// F7: FPS, tempo del fotogramma, ID, giocatori, RTT, varianza, perdite, coda
// dei comandi, ritardo di interpolazione, ultima correzione; sull'host una riga
// per ogni ospite.
void cLuxNetwork::DrawNetOverlay() {
    std::vector<std::string> lines;
    char text[256];
    std::snprintf(text, sizeof text, "FPS %.0f  frame %.1f ms  player %d  players %d/%d  %s", mFrameTimeAvg > 0 ? 1.0f / mFrameTimeAvg : 0.0f,
        mFrameTimeAvg * 1000, CoopPlayerId(gpBase->mpPlayer), ConnectedPlayers(), IsClientReplica() ? std::max<int>(2, int(Roster().size())) : mCapacity,
        mSession->Loading() ? "loading" : WaitingForMap() ? "waiting" : "playing");
    lines.push_back(text);
    if(IsClientReplica()) {
        const online::PeerStats stats = mSession->Stats();
        std::snprintf(text, sizeof text, "host: rtt %u ms  jitter %u ms  loss %.1f%%  interp 100 ms  snapshots %u  correction %.1f cm",
            stats.rtt, stats.rttVariance, stats.loss * 100, unsigned(mSnapshots.size()), 100.0f * mCorrectionMax);
        lines.push_back(text);
    } else EachLink([&](cLuxNetLink& link, uint8_t id) {
        if(!link.mSession || !link.mSession->Connected()) return;
        const online::PeerStats stats = link.mSession->Stats();
        std::snprintf(text, sizeof text, "player %u %s: rtt %u ms  jitter %u ms  loss %.1f%%  input queue %u/%u  %s", unsigned(id), link.mSession->RemoteName().c_str(),
            stats.rtt, stats.rttVariance, stats.loss * 100, unsigned(link.mSession->InputQueueDepth()), unsigned(link.mSession->InputQueueTarget()),
            link.mSession->IsWorldApplied(link.mEpoch) ? "in game" : "loading");
        lines.push_back(text);
    });
    float y = 400;
    for(const auto& line : lines) {
        gpBase->mpGameHudSet->DrawFont(gpBase->mpDefaultFont, cVector3f(20, y, 27), cVector2f(12, 12), cColor(0.9f, 0.9f, 0.75f, 0.9f),
            eFontAlign_Left, eGuiMaterial_FontNormal, cString::To16Char(line).c_str());
        y += 15;
    }
}
void cLuxNetwork::SaveExtraPlayers(cContainerVec<cLuxCoopPlayer_SaveData>& out) {
    if(mSession->GetRole() != online::Role::Host) return;
    for(size_t i = 0; i < mLinks.size(); ++i) {
        if(i == mBound) continue;
        const cLuxNetLink& link = mLinks[i];
        if(!link.mLinkPlayer || !link.mLinkPlayer->GetCharacterBody()) continue;
        cLuxCoopPlayer_SaveData entry;
        entry.mlId = int(online::HostPlayerId + 1 + i);
        entry.msIdentity = link.mSession ? std::to_string(link.mSession->ExpectedIdentity()) : "0";
        entry.mData.FromPlayer(link.mLinkPlayer);
        // cLuxPlayer_SaveData possiede mpStateData (l'azione in corso, come una
        // leva tenuta) e lo libera nel distruttore: le copie del contenitore lo
        // libererebbero due volte. Gli ospiti oltre P2 ripartono in stato normale.
        if(entry.mData.mpStateData) { hplDelete(entry.mData.mpStateData); entry.mData.mpStateData = NULL; }
        entry.mData.mlState = eLuxPlayerState_Normal;
        out.Add(entry);
    }
    // Chi non è rientrato dall'ultimo caricamento conserva il suo stato.
    for(const auto& pending : mPendingPlayerSaves) out.Add(*pending.data);
}
void cLuxNetwork::LoadExtraPlayers(cContainerVec<cLuxCoopPlayer_SaveData>& saved, cLuxMap* map) {
    mPendingPlayerSaves.clear();
    cContainerVecIterator<cLuxCoopPlayer_SaveData> it = saved.GetIterator();
    while(it.HasNext()) {
        cLuxCoopPlayer_SaveData& entry = it.Next();
        // Vedi SaveExtraPlayers: niente stato posseduto, così le copie sono sicure.
        if(entry.mData.mpStateData) { hplDelete(entry.mData.mpStateData); entry.mData.mpStateData = NULL; entry.mData.mlState = eLuxPlayerState_Normal; }
        PendingPlayerSave pending; pending.id = entry.mlId;
        pending.identity = std::strtoull(entry.msIdentity.c_str(), NULL, 10);
        pending.data = std::make_shared<cLuxCoopPlayer_SaveData>(entry);
        mPendingPlayerSaves.push_back(pending);
    }
    if(!mPendingPlayerSaves.empty()) NetLog("[NET/SAVE] Saved state for " + std::to_string(mPendingPlayerSaves.size()) + " more players");
    ForEachLink([&] { ApplyPendingPlayerSave(map); });
}
// Collegamento legato: se il suo giocatore è nel mondo, gli dà lo stato salvato
// con la stessa identità (o con lo stesso ID).
void cLuxNetwork::ApplyPendingPlayerSave(cLuxMap* map) {
    if(mPendingPlayerSaves.empty() || mBound == 0 || !map) return;
    cLuxPlayer* player = gpBase->mpPlayer2;
    if(!player || !player->GetCharacterBody() || !mSession->Connected()) return;
    const uint64_t identity = mSession->ExpectedIdentity();
    auto match = mPendingPlayerSaves.end();
    for(auto it = mPendingPlayerSaves.begin(); it != mPendingPlayerSaves.end(); ++it)
        if(identity && it->identity == identity) match = it;
    if(match == mPendingPlayerSaves.end())
        for(auto it = mPendingPlayerSaves.begin(); it != mPendingPlayerSaves.end(); ++it)
            if(it->id == BoundPlayerId()) match = it;
    if(match == mPendingPlayerSaves.end()) return;
    match->data->mData.ToPlayer(map, player);
    if(player->IsDead()) player->SetHealth(50.0f);
    NetLog("[NET/SAVE] Restored saved state of player " + std::to_string(match->id) + " to player " + std::to_string(BoundPlayerId()) +
        (identity && match->identity == identity ? " (same PC)" : " (same slot)"));
    mPendingPlayerSaves.erase(match);
}
// Tutti gli ospiti attesi collegati, con il mondo della mappa attuale applicato
// e un corpo vicino all'host (punto di comparsa valido, nessuna caduta).
bool cLuxNetwork::PartyEveryoneInWorld(int expected, std::string* detail) {
    if(!gpBase->mpPlayer->GetCharacterBody()) return false;
    const cVector3f host = gpBase->mpPlayer->GetCharacterBody()->GetFeetPosition();
    int ready = 0; float farthest = 0;
    EachLink([&](cLuxNetLink& link, uint8_t) {
        cLuxPlayer* player = &link == static_cast<cLuxNetLink*>(this) ? gpBase->mpPlayer2 : link.mLinkPlayer;
        if(!link.mSession || !link.mSession->Connected() || !link.mSession->IsWorldApplied(link.mEpoch) || !player || !player->GetCharacterBody()) return;
        const float distance = (player->GetCharacterBody()->GetFeetPosition() - host).Length();
        farthest = std::max(farthest, distance);
        if(distance < 12) ++ready;
    });
    if(detail) *detail = "guests_in_world=" + std::to_string(ready) + " farthest_from_host_m=" + std::to_string(farthest);
    return ready == expected - 1;
}
static const char* const kCampaignMaps[] = {"00_rainy_hall","01_old_archives","02_entrance_hall","03_archives","04_wine_cellar_lab","05_wine_cellar",
    "06_distillery","07_archives_cellar","08_cellar_maze","09_back_hall","10_daniels_room","11_study","12_storage","13_machine_room","14_elevator",
    "15_prison_north","15_prison_south","16_cistern_entrance","17_control_room","18_cistern","19_morgue","20_sewer","21_torture_nave",
    "22_torture_chancel","23_torture_transept","24_torture_choir_east","24_torture_choir_west","25_cell_tunnels","26_torture_nave_redux",
    "26_zimmerman_vision","27_torture_chancel_redux","28_inner_sanctum","29_orb_chamber"};
static const int kCampaignMapCount = int(sizeof(kCampaignMaps) / sizeof(kCampaignMaps[0]));
void cLuxNetwork::UpdateLandingTest(cLuxMap* map) {
    if(!map || IsClientReplica() || !gpBase->mpPlayer->GetCharacterBody() || mLandingIndex >= kCampaignMapCount) return;
    int part = 0, parts = 1;
    std::sscanf(std::getenv("AMNESIA_NET_TEST_LANDING"), "%d/%d", &part, &parts);
    if(mLandingIndex < 0) { mLandingIndex = part; gpBase->mpMapHandler->ChangeMap(std::string(kCampaignMaps[part]) + ".map", "", "", ""); return; }
    if(map->GetName() != kCampaignMaps[mLandingIndex]) return;
    cLuxPlayer* host = gpBase->mpPlayer;
    gpBase->mpMapHandler->CreatePlayer2(map);
    cLuxPlayer* guest = gpBase->mpPlayer2;
    cLuxPlayer* previous = mRemotePlayer2; mRemotePlayer2 = guest;
    auto number = [](float value) { char text[24]; std::snprintf(text, sizeof(text), "%.2f", value); return std::string(text); };
    // Un secondo e mezzo di sola fisica del personaggio: dove si ferma?
    auto settle = [](cLuxPlayer* player) {
        iCharacterBody* body = player->GetCharacterBody();
        body->SetForceVelocity(0);
        for(int i = 0; i < 90; ++i) body->Update(1.0f / 60.0f);
        return body->GetFeetPosition();
    };
    for(int i = 0; i < map->GetPlayerStartNodeNum(); ++i) {
        cLuxNode_PlayerStart* start = map->GetPlayerStartNode(i);
        // 0 = cambio di livello e ingresso, 1 = rinascita al checkpoint.
        for(int path = 0; path < 2; ++path) {
            host->PlaceAtStartNode(start);
            gpBase->mpMapHandler->PlacePlayer2NearPlayer1();
            if(path == 0) PlaceRemotePlayer2();
            const cVector3f from = host->GetCharacterBody()->GetPosition(), to = guest->GetCharacterBody()->GetPosition();
            const cVector3f feet = guest->GetCharacterBody()->GetFeetPosition();
            const cVector3f between = to - from; const float distance = between.Length();
            const bool wall = distance > 0.01f && gpBase->mpMapHelper->GetClosestCharCollider(from, between / distance, distance, NULL, NULL, NULL);
            const float hostY = settle(host).y, guestY = settle(guest).y;
            const bool fell = guestY < hostY - 1.0f;
            ++mLandingCount;
            if(!wall && !fell) continue;
            ++mLandingBad;
            NetLog("[NET/TEST] Landing BAD " + map->GetName() + " " + start->GetName() + (path ? " checkpoint" : " level") +
                (wall ? " behind_wall" : "") + (fell ? " fell" : "") + " distance=" + number(distance) + " guest_y=" + number(guestY) + " host_y=" + number(hostY) +
                " feet=" + number(feet.x) + "," + number(feet.y) + "," + number(feet.z));
        }
    }
    gpBase->mpMapHandler->DestroyPlayer2(map); mRemotePlayer2 = previous == guest ? NULL : previous;
    NetLog("[NET/TEST] Landing map done " + map->GetName() + " starts=" + std::to_string(map->GetPlayerStartNodeNum()));
    mLandingIndex += parts;
    if(mLandingIndex < kCampaignMapCount) { gpBase->mpMapHandler->ChangeMap(std::string(kCampaignMaps[mLandingIndex]) + ".map", "", "", ""); return; }
    NetLog(std::string("[NET/TEST] ") + (mLandingBad ? "FAILED" : "PASS") + " landing checked=" + std::to_string(mLandingCount) + " bad=" + std::to_string(mLandingBad));
    mSmokeStart = std::chrono::steady_clock::now() - std::chrono::seconds(mSmokeSeconds);
}
void cLuxNetwork::UpdatePartyCampaign(cLuxMap* map, int expected) {
    const bool campaign = TestFlag("AMNESIA_NET_TEST_PARTY_CAMPAIGN"), maps = TestFlag("AMNESIA_NET_TEST_PARTY_MAPS");
    if((!campaign && !maps) || !mPartyTargetsDone || mPartyStage >= 90) return;
    const auto now = std::chrono::steady_clock::now();
    if(!mPartyStageAt.time_since_epoch().count()) mPartyStageAt = now;
    const float age = std::chrono::duration<float>(now - mPartyStageAt).count();
    auto next = [&](unsigned stage) { mPartyStage = stage; mPartyStageAt = now; };
    auto fail = [&](const std::string& why) { NetLog("[NET/TEST] FAIL party campaign " + why); mPartyStage = 99; };
    auto guestPlayer = [&](cLuxNetLink& link) { return &link == static_cast<cLuxNetLink*>(this) ? gpBase->mpPlayer2 : link.mLinkPlayer; };
    if(mPartyStage == 0) {
        if(age < 4 || (!mPartyItemsPassed && age < 25)) return;
        next(maps ? 50 : 1); mPartyMapsStart = now; return;
    }
    // --- Campagna: salvataggio e caricamento con lo stato di ogni ospite.
    if(mPartyStage == 1) {
        EachLink([&](cLuxNetLink& link, uint8_t id) {
            cLuxPlayer* player = guestPlayer(link);
            if(!player || !link.mSession || !link.mSession->Connected()) return;
            player->SetTinderboxes(10 + id); player->SetHealth(50.0f + id);
            mPartySaved[id] = {10 + id, 50.0f + id};
        });
        const bool loaded = gpBase->mpSaveHandler->AutoSave() && gpBase->mpSaveHandler->AutoLoad(false);
        NetLog(std::string("[NET/TEST] Party save/load requested ") + (loaded ? "loaded=1" : "loaded=0"));
        if(!loaded) { fail("save/load"); return; }
        next(2); return;
    }
    if(mPartyStage == 2) {
        if(!PartyEveryoneInWorld(expected)) { if(age > 60) fail("guests did not return after the load"); return; }
        bool all = true; std::string detail;
        EachLink([&](cLuxNetLink& link, uint8_t id) {
            if(!mPartySaved.count(id)) return;
            cLuxPlayer* player = guestPlayer(link);
            const bool ok = player && player->GetTinderboxes() == mPartySaved[id].first && std::fabs(player->GetHealth() - mPartySaved[id].second) < 0.5f;
            all = all && ok;
            detail += " id" + std::to_string(id) + (ok ? "=kept" : "=lost") + "(tinderboxes=" + std::to_string(player ? player->GetTinderboxes() : -1) + ")";
        });
        NetLog(std::string("[NET/TEST] ") + (all ? "PASS" : "FAIL") + " party save/load kept every guest's own state" + detail);
        if(!all) { mPartyStage = 99; return; }
        gpBase->mpMapHandler->ChangeMap("01_old_archives.map", "PlayerStartArea_1", "", "");
        NetLog("[NET/TEST] Party level change requested");
        next(3); return;
    }
    if(mPartyStage == 3) {
        std::string detail;
        if(gpBase->mpMapHandler->GetCurrentMap() && gpBase->mpMapHandler->GetCurrentMap()->GetName() == "01_old_archives" && PartyEveryoneInWorld(expected, &detail)) {
            NetLog("[NET/TEST] PASS party level change with every guest " + detail);
            next(4);
        } else if(age > 90) fail("level change " + detail);
        return;
    }
    if(mPartyStage == 4 && age > 3) {
        // Muore l'ultimo ospite: con la morte condivisa muoiono tutti e
        // rinascono insieme al checkpoint.
        cLuxPlayer* victim = NULL;
        EachLink([&](cLuxNetLink& link, uint8_t) { if(link.mSession && link.mSession->Connected() && guestPlayer(link)) victim = guestPlayer(link); });
        if(!victim) { fail("no guest to kill"); return; }
        // Lontano dagli altri: alla rinascita deve tornare accanto all'host.
        const cVector3f hostFeet = gpBase->mpPlayer->GetCharacterBody()->GetFeetPosition();
        cLuxNode_PlayerStart* far = NULL; float farDistance = 0;
        for(int i = 0; i < map->GetPlayerStartNodeNum(); ++i) {
            const float distance = (map->GetPlayerStartNode(i)->GetPosition() - hostFeet).Length();
            if(distance > farDistance) { far = map->GetPlayerStartNode(i); farDistance = distance; }
        }
        if(far) victim->PlaceAtStartNode(far);
        NetLog("[NET/TEST] Party victim moved away metres=" + std::to_string(farDistance));
        victim->SetHealth(0);
        bool allDead = gpBase->mpPlayer->IsDead();
        EachLink([&](cLuxNetLink& link, uint8_t) { cLuxPlayer* player = guestPlayer(link); if(player && link.mSession && link.mSession->Connected()) allDead = allDead && player->IsDead(); });
        NetLog(std::string("[NET/TEST] Party death of player ") + std::to_string(CoopPlayerId(victim)) + " every_player_dead=" + (allDead ? "1" : "0"));
        if(!allDead) { fail("shared death did not reach every player"); return; }
        next(5); return;
    }
    if(mPartyStage == 5) {
        bool allAlive = !gpBase->mpPlayer->IsDead();
        EachLink([&](cLuxNetLink& link, uint8_t) { cLuxPlayer* player = guestPlayer(link); if(player && link.mSession && link.mSession->Connected()) allAlive = allAlive && !player->IsDead(); });
        float farthest = 0;
        EachLink([&](cLuxNetLink& link, uint8_t) {
            cLuxPlayer* player = guestPlayer(link);
            if(player && player->GetCharacterBody() && link.mSession && link.mSession->Connected())
                farthest = std::max(farthest, (player->GetCharacterBody()->GetFeetPosition() - gpBase->mpPlayer->GetCharacterBody()->GetFeetPosition()).Length());
        });
        if(allAlive && farthest < 3 && PartyEveryoneInWorld(expected)) {
            NetLog("[NET/TEST] PASS party shared death and revival for every player farthest_m=" + std::to_string(farthest)); mPartyStage = 90;
        } else if(age > 40) fail("players did not revive together farthest_m=" + std::to_string(farthest));
        return;
    }
    // --- Mappe: tutta la campagna, una dopo l'altra.
    const auto& campaignMaps = kCampaignMaps;
    const size_t mapCount = size_t(kCampaignMapCount);
    if(mPartyStage == 50) {
        if(mPartyMapIndex >= mapCount) {
            NetLog("[NET/TEST] PASS party loaded every campaign map maps=" + std::to_string(mapCount) + " players=" + std::to_string(expected) +
                " seconds=" + std::to_string(int(std::chrono::duration<float>(now - mPartyMapsStart).count())));
            mPartyStage = 90; return;
        }
        gpBase->mpMapHandler->ChangeMap(std::string(campaignMaps[mPartyMapIndex]) + ".map", "", "", "");
        next(51); return;
    }
    if(mPartyStage == 51) {
        std::string detail;
        cLuxMap* current = gpBase->mpMapHandler->GetCurrentMap();
        if(current && current->GetName() == campaignMaps[mPartyMapIndex] && age > 2 && PartyEveryoneInWorld(expected, &detail)) {
            NetLog("[NET/TEST] Party map " + std::to_string(mPartyMapIndex + 1) + "/" + std::to_string(mapCount) + " " + campaignMaps[mPartyMapIndex] +
                " players=" + std::to_string(expected) + " seconds=" + std::to_string(age) + " " + detail);
            ++mPartyMapIndex; next(50);
        } else if(age > 120) fail("map " + std::string(campaignMaps[mPartyMapIndex]) + " " + detail);
    }
}
void cLuxNetwork::SetCapacity(int players) {
    players = std::max(2, std::min(int(online::MaxPlayers), players));
    if(mSession->GetRole() != online::Role::Offline) return;
    mCapacity = players;
}
bool cLuxNetwork::OwnsPlayerInput(const cLuxPlayer* player) const {
    if(mSession->GetRole() != online::Role::Host || !player) return false;
    if(mRemotePlayer2 && player == mRemotePlayer2) return true;
    for(size_t i = 0; i < mLinks.size(); ++i) if(i != mBound && mLinks[i].mRemotePlayer2 == player) return true;
    return false;
}
void cLuxNetwork::ExtraPlayers(std::vector<cLuxPlayer*>& out) const {
    if(IsClientReplica()) {
        for(const auto& avatar : mExtraAvatars) if(avatar.player) out.push_back(avatar.player);
        return;
    }
    for(size_t i = 0; i < mLinks.size(); ++i) if(i != mBound && mLinks[i].mLinkPlayer) out.push_back(mLinks[i].mLinkPlayer);
}
uint8_t cLuxNetwork::PlayerId(const cLuxPlayer* player) const {
    if(!player || mSession->GetRole() == online::Role::Offline) return 0;
    if(IsClientReplica()) {
        if(!player->IsPlayer2()) return mSession->GuestPlayerId();
        if(player == gpBase->mpPlayer2) return online::HostPlayerId;
        for(const auto& avatar : mExtraAvatars) if(avatar.player == player) return avatar.id;
        return 0;
    }
    if(!player->IsPlayer2()) return online::HostPlayerId;
    if(player == gpBase->mpPlayer2) return BoundPlayerId();
    for(size_t i = 0; i < mLinks.size(); ++i) if(i != mBound && mLinks[i].mLinkPlayer == player) return uint8_t(online::HostPlayerId + 1 + i);
    return 0;
}
void cLuxNetwork::ForEachExtraPlayer(const std::function<void()>& fn) {
    if(IsClientReplica()) {
        for(auto& avatar : mExtraAvatars) {
            if(!avatar.player) continue;
            cLuxPlayer* bound = gpBase->mpPlayer2;
            gpBase->mpPlayer2 = avatar.player;
            fn();
            avatar.player = gpBase->mpPlayer2;
            gpBase->mpPlayer2 = bound;
        }
        return;
    }
    const size_t previous = mBound;
    for(size_t i = 0; i < mLinks.size(); ++i) { if(i == previous) continue; Bind(i); if(gpBase->mpPlayer2) fn(); }
    Bind(previous);
}
void cLuxNetwork::UpdateRemotePlayers(float timeStep) {
    auto* handler = gpBase->mpMapHandler;
    // Colore tenue di ogni giocatore sul suo avatar (online; in locale resta
    // quello dello schermo diviso).
    {
        cLuxPlayer* all[4]; const int count = CoopPlayers(all, 4);
        for(int i = 0; i < count; ++i) if(all[i]->GetAvatar()) all[i]->GetAvatar()->SetColor(PlayerColor(uint8_t(CoopPlayerId(all[i]))));
    }
    if(IsClientReplica()) {
        if(OwnsRemotePlayer2() && gpBase->mpPlayer2) handler->UpdatePlayer2(timeStep);
        ForEachExtraPlayer([&] { if(gpBase->mpPlayer2->GetCharacterBody()) handler->UpdatePlayer2(timeStep); });
        return;
    }
    ForEachLink([&] {
        if(OwnsRemotePlayer2() && gpBase->mpPlayer2) { ApplyRemotePlayerInput(); handler->UpdatePlayer2(timeStep); }
    });
}
void cLuxNetwork::BeginMapLoad() {
    ForEachLink([&] { mSession->BeginMapLoad(); });
}
void cLuxNetwork::UpdateLinkConnection() {
    if(IsClientReplica() && mSession->PartnerLeftVoluntarily()) {
        NetLog("[NET/CONNECTION] Host left voluntarily; returning to main menu"); Disconnect();
    }
    const auto connectionNow = std::chrono::steady_clock::now();
    online::PlayerInput freshInput;
    const bool hostRole = mSession->GetRole() == online::Role::Host;
    if(hostRole && mSession->ReadInput(freshInput)) {
        // Field diagnostic: input that stopped arriving for a while, i.e. a
        // latency spike on the path or a stalled client. ReadInput already
        // treats input older than 250 ms as missing.
        if(mInputLeaseSeen && connectionNow - mInputLeaseAt > std::chrono::milliseconds(500))
            NetLog("[NET/DIAG] Client input resumed after a " +
                std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(connectionNow - mInputLeaseAt).count() + 250) +
                " ms gap; rtt_ms=" + std::to_string(mSession->Ping()));
        mInputLeaseSeen = true; mInputLeaseAt = connectionNow;
    }
    // Pause the campaign only after 3 s without client input. With 1 s, every
    // latency spike past a second froze the whole world for both players; on
    // resume the client saw doors, enemies and its partner seconds late and was
    // pulled back to where the host last had it (2026-10-22 report). Between
    // 250 ms and 3 s the host keeps simulating and P2 simply stands still.
    const bool leasePaused = hostRole && mSession->IsWorldApplied(mEpoch) &&
        mInputLeaseSeen && connectionNow - mInputLeaseAt > std::chrono::seconds(3);
    if(leasePaused != mInputLeasePaused)
        NetLog(leasePaused ? "[NET/DIAG] No client input for 3 s; campaign paused until it returns" :
            "[NET/DIAG] Client input returned; campaign resumed");
    mInputLeasePaused = leasePaused;
    if(mSession->Connected()) {
        if(mConnectionGeneration != mSession->Generation()) {
            mConnectionGeneration = mSession->Generation();
            mMapAnnounced = false; mAppliedJournal = false; mJournalBytes.clear();
            mInputLeaseSeen = mInputLeasePaused = false; mPrediction.Clear(); mVerticalPrediction.Clear(); mLocalInputButtons=0;
            mJournalTestLastEpoch = 0;
            if(IsClientReplica()) { mEpoch = 0; mBaselineApplied = false; mAppliedInventory = false; }
            if(mRecovering) NetLog("[NET/RECOVERY] Partner reconnected; rebuilding authoritative baseline" +
                std::string(HostingMany() ? " player=" + std::to_string(BoundPlayerId()) + (mAbsentLogged ? " (was absent)" : "") : ""));
            mAbsentLogged = false;
        }
        mEverConnected = true; mRecovering = false;
        mMigrationHost = false; mMigrationAttempted = false;
    } else if(mEverConnected && mSession->GetRole() != online::Role::Offline) {
        if(mSession->PartnerLeftVoluntarily()) mInputLeaseSeen = mInputLeasePaused = false;
        if(!mRecovering) { mRecovering = true; mRecoveryStart = connectionNow; mRetryAt = connectionNow; NetLog("[NET/RECOVERY] Connection lost; campaign paused for recovery" + std::string(HostingMany() ? " player=" + std::to_string(BoundPlayerId()) : "")); }
        if(HostingMany() && !mAbsentLogged && (mSession->PartnerLeftVoluntarily() || connectionNow - mRecoveryStart > std::chrono::seconds(AbsentAfterSeconds()))) {
            mAbsentLogged = true;
            NetLog("[NET/RECOVERY] Player " + std::to_string(BoundPlayerId()) + " absent; the campaign continues for the others until they return");
        }
        if(IsClientReplica() && mSession->RetryAllowed() && !mSession->AttemptActive() && connectionNow >= mRetryAt) {
            mSession->StartClient(mConnectAddress, mConnectPort, true); mRetryAt = connectionNow + std::chrono::seconds(1);
        }
        const auto missing = connectionNow - mRecoveryStart;
        // Migrazione dell'host solo a due giocatori: con 3-4 due client
        // potrebbero promuoversi insieme (due host, stati divergenti).
        if(!MultiPlayerSession() && !mMigrationHost && !mMigrationAttempted && !mSteamBridge.Running() && mSession->RetryAllowed() && !mSession->PartnerLeftVoluntarily()) {
            if(IsClientReplica() && missing >= std::chrono::seconds(12) && !mRecoveryCheckpoint.bytes.empty()) {
                mMigrationAttempted = true;
                if(!PromoteFromCheckpoint()) NetLog("[NET/RECOVERY] Promotion failed; campaign remains paused");
            } else if(mSession->GetRole() == online::Role::Host && missing >= std::chrono::seconds(8) && mSession->CheckpointAcknowledged()) {
                const auto address = mSession->RemoteAddress(); const auto port = mSession->RemotePort();
                mConnectAddress = address; mConnectPort = port;
                mSession->StartClient(address,port,true); mWasClient = true; mHadClientConnection = true;
                mMigrationAttempted = true;
                NetLog("[NET/RECOVERY] Former host yielded authority; reconnecting to partner");
            }
        }
    }
    if(IsClientReplica()) {
        mWasClient = true;
        if(mSession->Connected()) mHadClientConnection = true;
    }
    if(mWasClient && !IsClientReplica()) {
        mWasClient = mHadClientConnection = false;
        gpBase->mpEngine->GetUpdater()->BroadcastMessageToAll(eUpdateableMessage_Reset);
        gpBase->mpInputHandler->ChangeState(eLuxInputState_MainMenu);
        gpBase->mpEngine->GetUpdater()->SetContainer("MainMenu");
        NetLog("[NET/CONNECTION] Client session ended; replica world unloaded");
    }
}
bool cLuxNetwork::UpdateLinkPlayer(cLuxMap* map) {
    if(!IsClientReplica()) ApplyPendingPlayerSave(map);
    if (mRemotePlayer2 && mRemotePlayer2 != gpBase->mpPlayer2) mRemotePlayer2 = NULL;
    // Save loading can rebuild an online P2 without enabling split-screen.
    if(!mRemotePlayer2 && mSession->Connected() && gpBase->mpPlayer2 && !gpBase->mpMapHandler->GetCoopMode()) mRemotePlayer2 = gpBase->mpPlayer2;
    if (mSession->Connected() && map &&
        gpBase->mpPlayer->GetCharacterBody()) {
        if (!gpBase->mpPlayer2 && !gpBase->mpMapHandler->GetCoopMode()) {
            gpBase->mpMapHandler->CreatePlayer2(map);
            mRemotePlayer2 = gpBase->mpPlayer2;
            if(!IsClientReplica() && mFillRemoteStartingOil) {
                mRemotePlayer2->SetLampOil(100); mFillRemoteStartingOil = false;
                NetLog("[NET/LANTERN] New campaign Player 2 starts with oil=100");
            }
            if (!IsClientReplica() && !PlaceRemotePlayer2()) {
                gpBase->mpMapHandler->DestroyPlayer2(map);
                mRemotePlayer2 = NULL;
                NetLog("[NET/PLAYER] No safe remote spawn near Player 1; closing session");
                mSession->Close();
                return false;
            }
            mPreviousButtons = 0;
            mObservedRemoteMovement = false;
            mLoggedRemoteInput = false;
            mRemoteSpawnFeet = mRemotePlayer2->GetCharacterBody()->GetFeetPosition();
            NetLog(IsClientReplica() ? "[NET/PLAYER] Created host avatar in replica world" : "[NET/PLAYER] Created authoritative Player 2; full-screen host viewport retained");
        } else if (OwnsRemotePlayer2() && !mRemotePlayer2->GetCharacterBody()) {
            // MapHandler destroys P2 world entities on map leave. Reattach only
            // after P1 has entered and acquired a body in the new world.
            mRemotePlayer2->CreateWorldEntities(map);
            mRemotePlayer2->OnMapEnter(map);
            mRemotePlayer2->ReenterCurrentMoveState();
            gpBase->mpMapHandler->PlacePlayer2NearPlayer1();
            if (!IsClientReplica() && !PlaceRemotePlayer2()) {
                gpBase->mpMapHandler->DestroyPlayer2(map);
                mRemotePlayer2 = NULL;
                mSession->Close();
                return false;
            }
            mPreviousButtons = 0;
        }
    } else if (OwnsRemotePlayer2() && mSession->GetRole() == online::Role::Offline) {
        if (mSmokeSeconds && mRemotePlayer2->GetCharacterBody()) {
            cVector3f delta = mRemotePlayer2->GetCharacterBody()->GetFeetPosition() - mRemoteSpawnFeet;
            NetLog("[NET/TEST] P2 displacement=" + std::to_string(delta.x) + "," + std::to_string(delta.y) + "," + std::to_string(delta.z) +
                " bodyActive=" + (mRemotePlayer2->GetCharacterBody()->IsActive() ? "yes" : "no") +
                " speed=" + std::to_string(mRemotePlayer2->GetCharacterBody()->GetMoveSpeed(eCharDir_Forward)));
        }
        gpBase->mpMapHandler->DestroyPlayer2(map);
        mRemotePlayer2 = NULL;
        mPreviousButtons = 0;
        NetLog("[NET/PLAYER] Removed remote Player 2");
    }
    return true;
}
int CoopPlayers(cLuxPlayer** out, int max) {
    int n = 0;
    auto add = [&](cLuxPlayer* player) {
        if(!player || n >= max) return;
        for(int i = 0; i < n; ++i) if(out[i] == player) return;
        out[n++] = player;
    };
    // Durante un act-as gpBase->mpPlayer è un altro giocatore: quello spostato
    // resta nella partita.
    add(gpBase->mpPlayer); add(cLuxPlayer::CoopGetSwappedOutPlayer()); add(gpBase->mpPlayer2);
    if(gpBase->mpNetwork) {
        std::vector<cLuxPlayer*> extra; gpBase->mpNetwork->ExtraPlayers(extra);
        for(auto* player : extra) add(player);
    }
    return n;
}
int CoopPlayerId(const cLuxPlayer* player) {
    if(!player) return 0;
    if(gpBase->mpNetwork) { const int id = gpBase->mpNetwork->PlayerId(player); if(id) return id; }
    return player->IsPlayer2() ? 2 : 1;
}
cLuxPlayer* CoopPlayerById(int id) {
    cLuxPlayer* all[4]; const int n = CoopPlayers(all, 4);
    for(int i = 0; i < n; ++i) if(CoopPlayerId(all[i]) == id) return all[i];
    return NULL;
}
// Client: un avatar per ogni altro ospite dello snapshot (players[2..]). È un
// cLuxPlayer come quello dell'host (P2): corpo, telecamera, lanterna e avatar
// visibile, senza simulazione (la fisica del client è spenta), mosso dalle
// pose interpolate come il compagno. Gli ospiti spariti vengono tolti.
void cLuxNetwork::UpdateExtraAvatars(cLuxMap* map, const online::Snapshot& shown) {
    if(!map) return;
    for(auto it = mExtraAvatars.begin(); it != mExtraAvatars.end();) {
        if(!it->player) { it = mExtraAvatars.erase(it); continue; }
        if(shown.IndexOf(it->id) >= 2) { ++it; continue; }
        cLuxPlayer* bound = gpBase->mpPlayer2;
        gpBase->mpPlayer2 = it->player;
        gpBase->mpMapHandler->DestroyPlayer2(map);
        gpBase->mpPlayer2 = bound;
        mCameraFeetExtra.erase(it->player);
        NetLog("[NET/PLAYER] Removed avatar of player " + std::to_string(it->id));
        it = mExtraAvatars.erase(it);
    }
    for(int i = 2; i < int(shown.playerCount); ++i) {
        const auto& state = shown.players[i];
        if(state.id == mSession->GuestPlayerId()) continue;
        ExtraAvatar* avatar = NULL;
        for(auto& existing : mExtraAvatars) if(existing.id == state.id) avatar = &existing;
        cLuxPlayer* bound = gpBase->mpPlayer2;
        if(!avatar) {
            gpBase->mpPlayer2 = NULL;
            gpBase->mpMapHandler->CreatePlayer2(map);
            ExtraAvatar created; created.id = state.id; created.player = gpBase->mpPlayer2;
            gpBase->mpPlayer2 = bound;
            if(!created.player) continue;
            mExtraAvatars.push_back(created); avatar = &mExtraAvatars.back();
            NetLog("[NET/PLAYER] Created avatar of player " + std::to_string(state.id) + " in replica world");
        } else if(!avatar->player->GetCharacterBody()) {
            // Mappa nuova: il corpo è rimasto nel mondo precedente.
            gpBase->mpPlayer2 = avatar->player;
            avatar->player->CreateWorldEntities(map);
            avatar->player->OnMapEnter(map);
            avatar->player->ReenterCurrentMoveState();
            gpBase->mpPlayer2 = bound;
        }
        ApplyReplica(avatar->player, state, false);
    }
}
bool cLuxNetwork::OwnsRemotePlayer2() const {
    return mRemotePlayer2 && mRemotePlayer2 == gpBase->mpPlayer2;
}
void cLuxNetwork::UpdateLobbyTest() {
    if(!mSmokeSeconds || !TestFlag("AMNESIA_NET_TEST_LOBBY") || mLobbyTestStage >= 90) return;
    const int expected = std::max(2, std::min(int(online::MaxPlayers), std::atoi(std::getenv("AMNESIA_NET_PLAYERS") ? std::getenv("AMNESIA_NET_PLAYERS") : "2")));
    const auto now = std::chrono::steady_clock::now();
    if(!mLobbyTestAt.time_since_epoch().count()) mLobbyTestAt = now;
    const float age = std::chrono::duration<float>(now - mLobbyTestAt).count();
    auto* menu = gpBase->mpMainMenu;
    auto press = [&](const char* name) {
        auto* widget = menu ? menu->GetSet()->GetWidgetFromName(name) : NULL;
        return widget && widget->IsEnabled() && widget->ProcessMessage(eGuiMessage_ButtonPressed, cGuiMessageData(0));
    };
    auto names = [&]() {
        std::string text;
        for(const auto& entry : Roster()) text += " " + std::to_string(entry.id) + ":" + (entry.name.empty() ? "-" : entry.name) +
            (entry.connected ? (entry.ready ? "/ready" : "/not_ready") : "/away");
        return text;
    };
    auto fail = [&](const std::string& why) { NetLog("[NET/TEST] FAIL lobby " + why); mLobbyTestStage = 99; };
    if(std::chrono::duration<float>(now - mSmokeStart).count() > float(mSmokeSeconds) - 3 && mLobbyTestStage < 90) { fail("timeout at stage " + std::to_string(mLobbyTestStage) + names()); return; }
    if(mSession->GetRole() == online::Role::Host) {
        if(mLobbyTestStage == 0 && menu && !gpBase->mpMapHandler->MapIsLoaded()) { menu->SetWindowActive(eLuxMainMenuWindow_Online); mLobbyTestStage = 1; return; }
        if(mLobbyTestStage == 1 && ConnectedPlayers() == expected) {
            std::string why;
            if(StartAllowed(false, why)) { fail("start allowed before everyone was ready"); return; }
            NetLog("[NET/TEST] Lobby host sees players=" + std::to_string(expected) + names() + "; start refused while not ready");
            if(const char* shot = std::getenv("AMNESIA_QA_LOBBY_SHOT")) {
                cBitmap* bitmap = gpBase->mpEngine->GetGraphics()->GetLowLevel()->CopyFrameBufferToBitmap();
                if(bitmap) { gpBase->mpEngine->GetResources()->GetBitmapLoaderHandler()->SaveBitmap(bitmap, cString::To16Char(shot), 0); hplDelete(bitmap); NetLog(std::string("[NET/TEST] Lobby screenshot saved ") + shot); }
            }
            mLobbyTestStage = 2; mLobbyTestAt = now; return;
        }
        if(mLobbyTestStage == 2 && age > 2) {
            if(expected >= 3) {
                Kick(uint8_t(expected));
                NetLog("[NET/TEST] Lobby host removed player " + std::to_string(expected));
            }
            mLobbyTestStage = 3; mLobbyTestAt = now; return;
        }
        if(mLobbyTestStage == 3 && age > 3) {
            const int remaining = expected >= 3 ? expected - 1 : expected;
            if(ConnectedPlayers() != remaining) return;
            bool guestsReady = true;
            AnyLink([&](const cLuxNetLink& link) { if(link.mSession && link.mSession->Connected()) guestsReady = guestsReady && link.mSession->RemoteReady(); return false; });
            if(!guestsReady) return;
            // Come un giocatore: prima Pronto, poi (aggiornata la finestra) Nuova campagna.
            if(!LocalReady()) { if(!press("OnlineReady")) fail("host ready button unavailable"); mLobbyTestAt = now; return; }
            std::string why;
            if(!StartAllowed(false, why) || age < 0.5f) return;
            if(!press("OnlineNewCampaign")) { if(age > 5) fail("new campaign button unavailable"); return; }
            NetLog("[NET/TEST] Lobby host starts the campaign players=" + std::to_string(remaining) + names());
            mLobbyTestStage = 4; mLobbyTestAt = now; return;
        }
        if(mLobbyTestStage == 4 && gpBase->mpMapHandler->MapIsLoaded()) {
            int inGame = 0;
            AnyLink([&](const cLuxNetLink& link) { if(link.mSession && link.mSession->Connected() && link.mSession->IsWorldApplied(link.mEpoch)) ++inGame; return false; });
            if(inGame + 1 != (expected >= 3 ? expected - 1 : expected)) return;
            NetLog("[NET/TEST] PASS lobby host players=" + std::to_string(inGame + 1) + " map=" + gpBase->mpMapHandler->GetCurrentMap()->GetName());
            mLobbyTestStage = 90;
        }
        return;
    }
    if(!IsClientReplica() && !mSession->Kicked()) return;
    if(mSession->Kicked()) {
        if(mLobbyTestStage < 90) { NetLog("[NET/TEST] PASS lobby client removed by the host; status: " + ConnectionStatus()); mLobbyTestStage = 90; }
        return;
    }
    if(mLobbyTestStage == 0 && mSession->Connected() && int(Roster().size()) == expected) {
        if(menu) menu->SetWindowActive(eLuxMainMenuWindow_Online);
        NetLog("[NET/TEST] Lobby client id=" + std::to_string(mSession->GuestPlayerId()) + " sees" + names());
        mLobbyTestStage = 1; mLobbyTestAt = now; return;
    }
    if(mLobbyTestStage == 1 && age > 1) {
        if(!LocalReady() && !press("OnlineReady")) { fail("client ready button unavailable"); return; }
        mLobbyTestStage = 2; return;
    }
    if(mLobbyTestStage == 2 && gpBase->mpMapHandler->MapIsLoaded() && mBaselineApplied && mSession->IsWorldApplied(mEpoch)) {
        NetLog("[NET/TEST] PASS lobby client id=" + std::to_string(mSession->GuestPlayerId()) + " joined the campaign map=" + gpBase->mpMapHandler->GetCurrentMap()->GetName() + names());
        mLobbyTestStage = 90;
    }
}
void cLuxNetwork::UpdateMenuTest() {
    if(!mSmokeSeconds || !TestFlag("AMNESIA_NET_TEST_MENU") || mMenuTestStage >= 9) return;
    const char* role = std::getenv("AMNESIA_NET_ROLE");
    const bool client = role && std::string(role) == "client";
    const auto now = std::chrono::steady_clock::now();
    const float age = std::chrono::duration<float>(now-mMenuTestAt).count();
    auto fail = [&](const char* reason) {
        NetLog(std::string("[NET/TEST] Online menu FAILED: ")+reason);
        mMenuTestStage = 99; gpBase->mpEngine->Exit();
    };
    auto* mapHandler = gpBase->mpMapHandler;
    auto* menu = gpBase->mpMainMenu;
    if(mMenuTestStage == 0) {
        if(!mSession->Connected() || !mapHandler->MapIsLoaded() || !(client ? mBaselineApplied : mBaselineSent) ||
            std::chrono::duration<float>(now-mSmokeStart).count() < 5 ||
            (client ? mRecoveryCheckpoint.bytes.empty() : !mSession->CheckpointAcknowledged())) return;
        gpBase->mpEffectHandler->GetImageTrail()->FadeTo(1.8f,100);
        gpBase->mpEffectHandler->GetRadialBlur()->FadeTo(0.12f,100);
        mMenuTestStage = 1; mMenuTestAt = now; return;
    }
    if(mMenuTestStage == 1 && age > 0.3f) {
        cPostEffectParams_ImageTrail trail; mapHandler->GetPostEffect_ImageTrail()->GetParams(&trail);
        cPostEffectParams_RadialBlur radial; mapHandler->GetPostEffect_RadialBlur()->GetParams(&radial);
        if(trail.mfAmount < 1 || radial.mfSize <= 0 || mapHandler->GetPostEffect_ImageTrail()->IsActive() || mapHandler->GetPostEffect_RadialBlur()->IsActive()) {
            fail("clear image failed to suppress rendering while preserving script effects"); return;
        }
        gpBase->mpEngine->GetUpdater()->SetContainer("MainMenu");
        menu->SetWindowActive(eLuxMainMenuWindow_Online);
        auto* check = static_cast<cWidgetCheckBox*>(menu->GetSet()->GetWidgetFromName("OnlineClearImage"));
        if(!check) { fail("missing clear image checkbox"); return; }
        check->SetChecked(false,true);
        mMenuTestStage = 2; mMenuTestAt = now; return;
    }
    if(mMenuTestStage == 2 && age > 0.3f) {
        if(!mapHandler->GetPostEffect_ImageTrail()->IsActive() || !mapHandler->GetPostEffect_RadialBlur()->IsActive() || ClearImagePreference()) {
            fail("original effects were not restored by checkbox"); return;
        }
        auto* check = static_cast<cWidgetCheckBox*>(menu->GetSet()->GetWidgetFromName("OnlineClearImage"));
        check->SetChecked(true,true);
        mMenuTestStage = 3; mMenuTestAt = now; return;
    }
    if(mMenuTestStage == 3 && age > 0.3f) {
        if(mapHandler->GetPostEffect_ImageTrail()->IsActive() || mapHandler->GetPostEffect_RadialBlur()->IsActive() || !ClearImagePreference()) {
            fail("clear image did not reactivate"); return;
        }
        NetLog("[NET/TEST] Clear image checkbox suppresses and restores original blur without changing graphics preferences");
        if(!client) { menu->ExitMenu(eLuxMainMenuExit_ReturnToGame); mMenuTestStage = 8; return; }
        menu->ExitMenu(eLuxMainMenuExit_QuitToMenu);
        mMenuTestStage = 4; return;
    }
    if(mMenuTestStage == 4 && mSession->GetRole() == online::Role::Offline && !mapHandler->MapIsLoaded()) {
        mMenuTestAt = now; mMenuTestStage = 5; return;
    }
    if(mMenuTestStage == 5) {
        if(mSession->GetRole() != online::Role::Offline || mapHandler->MapIsLoaded() || gpBase->mpEngine->GetUpdater()->GetCurrentContainerName() != "MainMenu") {
            fail("exit returned to match automatically"); return;
        }
        if(age < (mMenuTestExits ? 2 : 10)) return;
        NetLog(mMenuTestExits ? "[NET/TEST] Save and exit stays at main menu with transport stopped" : "[NET/TEST] Exit stays at main menu with transport stopped");
        menu->SetWindowActive(eLuxMainMenuWindow_Online);
        mMenuTestStage = 6; mMenuTestAt = now; return;
    }
    if(mMenuTestStage == 6 && age > 0.2f) {
        auto* button = menu->GetSet()->GetWidgetFromName("OnlineReconnect");
        if(!button || !button->ProcessMessage(eGuiMessage_ButtonPressed,cGuiMessageData(0))) {
            fail("reconnect button unavailable"); return;
        }
        mMenuTestStage = 7; mMenuTestAt = now; return;
    }
    if(mMenuTestStage == 7 && mSession->Connected() && mBaselineApplied && mapHandler->MapIsLoaded()) {
        NetLog("[NET/TEST] Reconnect button restored complete campaign baseline");
        if(++mMenuTestExits < 2) {
            gpBase->mpEngine->GetUpdater()->SetContainer("MainMenu");
            menu->ExitMenu(eLuxMainMenuExit_QuitAndSave); mMenuTestStage = 4;
        } else { mMenuTestStage = 9; NetLog("[NET/TEST] Online menu exit/reconnect regression completed"); }
    }
    if(!client && mMenuTestStage == 8 && mSession->Generation() >= 3 && mBaselineSent) {
        mMenuTestStage = 9; NetLog("[NET/TEST] Online menu exit/reconnect regression completed");
    }
}
void cLuxNetwork::UpdateCampaignStartTest() {
    if(!mSmokeSeconds || !TestFlag("AMNESIA_NET_TEST_CAMPAIGN_START")) return;
    auto* map = gpBase->mpMapHandler->GetCurrentMap();
    const float age = std::chrono::duration<float>(std::chrono::steady_clock::now()-mSmokeStart).count();
    if(mCampaignStartTestStage == 0 && !IsClientReplica() && mSession->LobbyReady() && !map && age > 12) {
        auto* menu = gpBase->mpMainMenu;
        menu->SetWindowActive(eLuxMainMenuWindow_Online);
        auto* button = menu->GetSet()->GetWidgetFromName("OnlineNewCampaign");
        if(!button || !button->ProcessMessage(eGuiMessage_ButtonPressed,cGuiMessageData(0))) {
            NetLog("[NET/TEST] Campaign start FAILED: new campaign button unavailable"); gpBase->mpEngine->Exit(); return;
        }
        mCampaignStartTestStage = 1;
        NetLog("[NET/TEST] Campaign started through online lobby new campaign button");
    }
    if(!map || !mSession->IsWorldApplied(mEpoch)) return;
    if(!mTestStartingOilObserved) {
        const bool full = gpBase->mpPlayer->GetLampOil() > 99.99f &&
            (IsClientReplica() || (gpBase->mpPlayer2 && gpBase->mpPlayer2->GetLampOil() > 99.99f));
        NetLog(full ? "[NET/TEST] Original first level starts with full oil on both players" : "[NET/TEST] First-level starting oil FAILED");
        mTestStartingOilObserved = true;
    }
    if(!IsClientReplica() && mCampaignStartTestStage == 1) {
        const auto* step = map->GetVar("BlackoutStep");
        if(step && cString::ToInt(step->msVal.c_str(),0) >= 18 && gpBase->mpPlayer->IsActive()) {
            mCampaignStartTestStage = 2;
            NetLog("[NET/TEST] Original campaign intro completed; native timers released controls");
        }
    }
}
bool cLuxNetwork::UpdateQADrive(float timeStep) {
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_LEVERS") && IsClientReplica()) return UpdateLeverDrive(timeStep);
    if(mSmokeSeconds && (TestFlag("AMNESIA_NET_TEST_EFFECTS") || TestFlag("AMNESIA_NET_TEST_STAIRS"))) return true;
    if(mQADriveFile.empty() || !mSmokeSeconds) return false;
    cLuxPlayer* player = gpBase->mpPlayer;
    cLuxMap* map = gpBase->mpMapHandler->GetCurrentMap();
    if(!map || !player || !player->GetCharacterBody()) return true;
    FILE* command = std::fopen(mQADriveFile.c_str(), "rb");
    if(command) {
        unsigned serial; int frames, forward, strafe, yaw, pitch, interact, attack = 0;
        const int fields = std::fscanf(command, "%u %d %d %d %d %d %d %d", &serial, &frames, &forward, &strafe, &yaw, &pitch, &interact, &attack);
        if((fields == 7 || fields == 8) &&
            serial > mQADriveSerial && frames >= 0 && frames <= 120 && forward >= -1000 && forward <= 1000 && strafe >= -1000 && strafe <= 1000 &&
            yaw >= -3142 && yaw <= 3142 && pitch >= -1571 && pitch <= 1571 && (interact == 0 || interact == 1) && (attack == 0 || attack == 1)) {
            mQADriveSerial = serial; mQADriveFrames = frames;
            mQADriveInput.forward = int16_t(forward); mQADriveInput.strafe = int16_t(strafe);
            mQADriveInput.yaw = int16_t(yaw); mQADriveInput.pitch = int16_t(pitch);
            mQADriveInteract = interact != 0;
            mQADriveAttack = attack != 0;
        }
        std::fclose(command);
    }
    const bool active = mQADriveFrames > 0 && player->IsActive() && !player->IsDead() && !WaitingForMap();
    if(mQADriveFrames > 0) --mQADriveFrames;
    online::PlayerInput input = mQADriveInput;
    if(!active) { input.forward = input.strafe = 0; }
    if(active) {
        float delta = input.yaw / 1000.0f - player->GetCamera()->GetYaw();
        // Slow the QA feedback loop while it observes a delayed scripted camera.
        const float gain = IsClientReplica() && mClientScriptLook ? 0.05f : 0.5f;
        const float yawAdd = std::atan2(std::sin(delta), std::cos(delta)) * gain;
        const float pitchAdd = (input.pitch / 1000.0f - player->GetCamera()->GetPitch()) * 0.5f;
        input.lookYaw = int16_t(yawAdd * 10000); input.lookPitch = int16_t(pitchAdd * 10000);
        if(!ClientObjectControlsLook()) { player->AddYaw(yawAdd); player->AddPitch(pitchAdd); }
    }
    // Send the actual constrained view, just as physical mouse input does.
    const float driveYaw = player->GetCamera()->GetYaw();
    input.yaw = int16_t(std::atan2(std::sin(driveYaw), std::cos(driveYaw)) * 1000);
    input.pitch = int16_t(std::max(-1.571f, std::min(1.571f, player->GetCamera()->GetPitch())) * 1000);
    if(IsClientReplica()) SendLocalInput(input, timeStep);
    else if(active) {
        if(input.forward) player->Move(eCharDir_Forward, input.forward / 1000.0f);
        if(input.strafe) player->Move(eCharDir_Right, input.strafe / 1000.0f);
    }
    bool held = active && mQADriveInteract;
    if(held != mQADrivePreviousInteract) {
        if(IsClientReplica()) SendLocalAction(online::PlayerAction::Interact, held);
        else player->DoAction(eLuxPlayerAction_Interact, held);
        mQADrivePreviousInteract = held;
        NetLog(std::string("[NET/QA] Interact=") + (held ? "pressed" : "released") + " focus=" +
            (player->GetEntityInFocus() ? player->GetEntityInFocus()->GetName() : "none"));
    }
    const bool attack = active && mQADriveAttack;
    if(attack != mQADrivePreviousAttack) {
        if(IsClientReplica()) SendLocalAction(online::PlayerAction::Attack, attack);
        else player->DoAction(eLuxPlayerAction_Attack, attack);
        mQADrivePreviousAttack = attack;
    }
    mQADriveTelemetryTime += timeStep;
    if(mQADriveTelemetryTime >= 0.25f) {
        mQADriveTelemetryTime = 0;
        FILE* state = std::fopen((mQADriveFile + ".state").c_str(), "wb");
        if(state) {
            cVector3f feet = player->GetCharacterBody()->GetFeetPosition();
            std::fprintf(state, "%u %s %.4f %.4f %.4f %.4f %.4f %d %.2f %s\n", mEpoch, map->GetFileName().c_str(), feet.x, feet.y, feet.z,
                player->GetCamera()->GetYaw(), player->GetCamera()->GetPitch(), player->IsActive() ? 1 : 0, player->GetHealth(),
                player->GetEntityInFocus() ? player->GetEntityInFocus()->GetName().c_str() : "none");
            std::fclose(state);
        }
        FILE* acknowledgement = std::fopen((mQADriveFile + ".ack").c_str(), "wb");
        if(acknowledgement) { std::fprintf(acknowledgement, "%u\n", mQADriveSerial); std::fclose(acknowledgement); }
        if(!IsClientReplica() && gpBase->mpPlayer2 && gpBase->mpPlayer2->GetCharacterBody()) {
            FILE* peer = std::fopen((mQADriveFile + ".peer").c_str(), "wb");
            if(peer) {
                cLuxPlayer* p = gpBase->mpPlayer2; cVector3f feet = p->GetCharacterBody()->GetFeetPosition();
                std::fprintf(peer, "%.4f %.4f %.4f %.4f %.4f %.4f %d\n", feet.x, feet.y, feet.z,
                    p->GetCamera()->GetYaw(), p->GetCamera()->GetPitch(), p->GetLookSpeedMul(), int(p->GetCurrentState()));
                std::fclose(peer);
            }
            FILE* motion = std::fopen((mQADriveFile + ".peer.motion").c_str(), "wb");
            if(motion) {
                auto* body = gpBase->mpPlayer2->GetCharacterBody();
                std::fprintf(motion, "%.5f %.5f\n", body->GetMoveSpeed(eCharDir_Forward), body->GetMoveSpeed(eCharDir_Right));
                std::fclose(motion);
            }
        }
    }
    return true;
}
bool cLuxNetwork::PlaceRemotePlayer2() {
    gpBase->mpMapHandler->PlacePlayerBeside(mRemotePlayer2, gpBase->mpPlayer);
    return true;
}
// Esegue i comandi non ancora confermati con il corpo del personaggio del
// client in modalità di previsione (iCharacterBody::SetPredicting): stessa
// accelerazione, attrito, gradini, pendenze e collisioni dell'host, senza
// toccare telecamera, entità, oggetti spinti o callback. Lo stato del corpo
// viene salvato prima e ripristinato dopo.
struct NativeStepper {
    iCharacterBody* body;
    iCharacterBody::tPredictionState saved;
    online::PlayerState host;
    // Salto come in cLuxMoveState_Normal: spinta iniziale, poi per
    // MaxJumpCount secondi una parte della gravità viene tolta.
    float gravityY, maxJumpCount, jumpCount = 0;
    bool jumping = false, floorMissing = false, jumped = false;
    float startY = 0;
    uint8_t previousButtons = 0;
    iPhysicsWorld* world;
    // Moltiplicatori di velocità da accovacciato (avanti, indietro, lato) e
    // stato previsto: il tasto alterna come cLuxMoveState_Normal::OnCrouch.
    float crouchMul[3] = {1, 1, 1};
    bool crouched = false;
    NativeStepper(iCharacterBody* b, float gravity, float maxJump, iPhysicsWorld* w) : body(b), gravityY(gravity), maxJumpCount(maxJump), world(w) {}
    void Begin(const online::PlayerState& s, uint8_t ackedButtons) {
        host = s; previousButtons = ackedButtons; crouched = (s.flags & 1) != 0;
        saved = body->GetPredictionState();
        auto start = saved;
        start.mvPosition = start.mvLastPosition = cVector3f(s.x/1000.0f, s.y/1000.0f, s.z/1000.0f) + cVector3f(0, body->GetSize().y/2, 0);
        start.mvForce = cVector3f(0);
        start.mvVelocity = cVector3f(0, s.verticalSpeed/1000.0f, 0);
        // Salto già in corso sull'host: lo ricava dalla gravità ridotta.
        const float gravityMul = gravityY != 0 ? (s.verticalAcceleration/1000.0f) / gravityY : 1;
        // (nei primi tick del salto l'host risulta ancora «a terra»: conta solo la gravità ridotta)
        jumping = maxJumpCount > 0 && s.verticalAcceleration != 0 && gravityMul < 0.95f;
        jumpCount = jumping ? std::max(0.0f, std::min(maxJumpCount, maxJumpCount * (gravityMul - 0.1f) / 0.5f)) : 0;
        // Velocità e limiti di movimento dell'host per questo giocatore.
        start.mfMoveSpeed[eCharDir_Forward] = s.forwardSpeed/1000.0f; start.mfMoveSpeed[eCharDir_Right] = s.sideSpeed/1000.0f;
        start.mfMaxPosMoveSpeed[eCharDir_Forward] = s.forwardMax/1000.0f; start.mfMaxNegMoveSpeed[eCharDir_Forward] = -s.backwardMax/1000.0f;
        start.mfMaxPosMoveSpeed[eCharDir_Right] = s.sideMax/1000.0f; start.mfMaxNegMoveSpeed[eCharDir_Right] = -s.sideMax/1000.0f;
        for(int i = 0; i < 2; ++i) { start.mfMoveAcc[i] = s.acceleration/1000.0f; start.mfMoveDeacc[i] = s.deceleration/1000.0f; start.mbMoving[i] = false; }
        start.mfCheckStepClimbCount = 0; start.mbClimbing = false; start.mlOnGroundCount = s.grounded ? std::max(1, saved.mlOnGroundCount) : 0;
        start.mfMoveDelayCount = 0;
        start.mpGravityAttachedBody = start.mpGravityLastAttachedBody = NULL; start.mlGravityAttachmentContacts = 0;
        body->SetPredictionState(start); body->SetPredicting(true);
        // L'host è a terra ma qui sotto i piedi non c'è niente (un appoggio
        // che il client non ha uguale: oggetto spostato, piattaforma di uno
        // script): senza questo il corpo cadrebbe a ogni ricalcolo e il
        // client si vedrebbe affondato. Si tiene l'altezza dell'host.
        startY = start.mvPosition.y; jumped = false; floorMissing = false;
        if(s.grounded && !jumping && world) {
            cVector3f push;
            floorMissing = !world->CheckShapeWorldCollision(&push, body->GetCurrentShape(),
                cMath::MatrixTranslate(start.mvPosition - cVector3f(0, 0.06f, 0)), body->GetCurrentBody(), false, true, NULL, true, 0,
                eFlagBit_All, false, body->GetIgnoreBody(), body->GetIgnoreBodies());
        }
    }
    online::PredictedPosition Step(const online::PlayerInput& input, float dt) {
        body->SetYaw(input.yaw/1000.0f);
        // Corsa premuta o lasciata dopo l'ultima posa dell'host: la stessa
        // velocità massima che l'host userà con questo comando.
        // Accovacciarsi o rialzarsi dopo l'ultima posa dell'host cambia la
        // velocità subito, non un RTT dopo (da accovacciati la corsa non conta).
        const bool run = (input.buttons & 4) != 0, hostRun = (host.moveFlags & 1) != 0;
        if((input.buttons & 2) && !(previousButtons & 2)) crouched = !crouched;
        const bool hostCrouched = (host.flags & 1) != 0;
        auto speedMul = [&](bool crouch, bool running, int axis) {
            if(crouch) return std::max(0.01f, crouchMul[axis]);
            if(running) return (axis == 0 ? host.runForward : axis == 1 ? host.runBackward : host.runSide) / 1000.0f;
            return 1.0f;
        };
        const float forward = speedMul(crouched, run, 0) / speedMul(hostCrouched, hostRun, 0);
        const float backward = speedMul(crouched, run, 1) / speedMul(hostCrouched, hostRun, 1);
        const float side = speedMul(crouched, run, 2) / speedMul(hostCrouched, hostRun, 2);
        body->SetMaxPositiveMoveSpeed(eCharDir_Forward, host.forwardMax/1000.0f*forward);
        body->SetMaxNegativeMoveSpeed(eCharDir_Forward, -host.backwardMax/1000.0f*backward);
        body->SetMaxPositiveMoveSpeed(eCharDir_Right, host.sideMax/1000.0f*side);
        body->SetMaxNegativeMoveSpeed(eCharDir_Right, -host.sideMax/1000.0f*side);
        // Come sull'host: un asse fermo non riceve Move (Move(0) toglie l'attrito).
        if(input.forward) body->Move(eCharDir_Forward, input.forward/1000.0f);
        if(input.strafe) body->Move(eCharDir_Right, input.strafe/1000.0f);
        // Salto: sul fronte del tasto, da terra, come cLuxMoveState_Normal::OnJump.
        if((input.buttons & 1) && !(previousButtons & 1) && !jumping && body->IsOnGround() && host.jumpSpeed) {
            body->AddForceVelocity(cVector3f(0, host.jumpSpeed/1000.0f, 0));
            jumping = true; jumpCount = 0; jumped = true;
        }
        previousButtons = input.buttons;
        if(jumping) {
            jumpCount += dt;
            if(jumpCount >= maxJumpCount) { jumpCount = maxJumpCount; jumping = false; }
            else body->AddForceVelocity(cVector3f(0, -gravityY * (0.4f + 0.5f * (1 - jumpCount / maxJumpCount)) * dt, 0));
        }
        body->Update(dt);
        if(floorMissing && !jumped) {
            const cVector3f position = body->GetPosition();
            body->SetPosition(cVector3f(position.x, startY, position.z), true);
            const cVector3f velocity = body->GetForceVelocity();
            body->SetForceVelocity(cVector3f(velocity.x, 0, velocity.z));
        }
        const cVector3f feet = body->GetFeetPosition();
        return {feet.x, feet.z, feet.y};
    }
    void End() { body->SetPredicting(false); body->SetPredictionState(saved); }
};
void cLuxNetwork::Reset() {
    ForEachLink([&] {
    mRemotePlayer2 = NULL; mPreviousButtons = 0;
    mInputAccumulator = 0;
    mPendingLookYaw = mPendingLookPitch = 0; mHasLookSequence = false;
    mHasLastLocalFeet = false;
    mClientObjectLook = mClientScriptLook = mRemoteRotate = mClientSharedIntro = false;
    mHostLoadScreenPending = mClientLoadScreen = mClientLoadScreenReleased = false;
    mSnapshots.clear(); mReceivedSnapshot = false; mReceivedSequence = 0; mLastSnapshotAt = {};
    mPrediction.Clear(); mVerticalPrediction.Clear(); mLocalInputButtons=0; mDeferredActions.clear();
    mEntityBytes.clear(); mEntityStates.clear(); mReplicaIDs.clear(); mLoggedWorldReplica = false;
    mEntityMotionAt.clear(); mEntityMotionSettled.clear(); mEntitySentAt.clear(); mPropMotion.clear(); mEnemyMotion.clear();
    mFillRemoteStartingOil = false;
    mBaselineApplied = false; mBaselineSent = false; mClientMoved = false;
    mAppliedInventory = false; mInventoryBytes.clear();
    mAppliedJournal = false; mJournalBytes.clear();
    mPendingPresentation.clear(); mLightBytes.clear(); mLoggedLighting = false;
    for(auto& bytes : mFogBytes) bytes.clear();
    mMediaBytes.clear(); mMediaStates.clear(); mReplicaMediaIDs.clear(); mMusicFadeTimes.clear(); mMediaBaselineApplied = false;
    for(auto& bytes : mGlobalAudioBytes) bytes.clear();
    mClientDead = false; mHasClientLife = false; mHasHostLife = false;
    mSnapshotAccumulator = mSnapshotBackupAccumulator = mWorldReplicationAccumulator = 0;
    mSnapshotGapTotalMs = mSnapshotGapMaxMs = 0; mSnapshotGapSamples = 0;
    });

}
void cLuxNetwork::SendLocalInput(online::PlayerInput input, float timeStep) {
    if(!mSession->Connected()) { mPrediction.Clear(); mVerticalPrediction.Clear(); mLocalInputButtons=0; return; }
    if (IsClientReplica() && (!mEpoch || !mReceivedSnapshot || !mBaselineApplied)) return;
    // AMNESIA_NET_TEST_INPUT_GAP: a 2 s gap must not pause the host; a 4 s gap must.
    if(IsClientReplica() && mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_INPUT_GAP")) {
        const float elapsed = std::chrono::duration<float>(std::chrono::steady_clock::now() - mSmokeStart).count();
        if((elapsed >= 14 && elapsed < 16) || (elapsed >= 22 && elapsed < 26)) {
            if(!mTestInputGapLogged) { mTestInputGapLogged = true; NetLog("[NET/TEST] Client withholding input"); }
            return;
        }
        mTestInputGapLogged = false;
    }
    // AMNESIA_NET_TEST_LEAN: hold lean right; the host leans P2 and the roll
    // must come back to this camera through the snapshot.
    if(IsClientReplica() && mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_LEAN") && !mTestLeanLogged) {
        const float elapsed = std::chrono::duration<float>(std::chrono::steady_clock::now() - mSmokeStart).count();
        if(elapsed >= 12 && elapsed < 15) {
            input.buttons |= 32;
            gpBase->mpPlayer->SetLean(1); // come il tasto E (il test non passa dall'input handler)
            mTestLeanMaxRoll = std::max(mTestLeanMaxRoll, std::fabs(gpBase->mpPlayer->GetCamera()->GetRoll()));
            if(mTestLeanLatency < 0 && std::fabs(gpBase->mpPlayer->GetCamera()->GetRoll()) > 0.001f) mTestLeanLatency = elapsed - 12;
            if(elapsed < 12.3f && !mSnapshots.empty()) NetLog("[NET/TEST] Lean trace t=" + std::to_string(elapsed - 12) +
                " local_roll=" + std::to_string(gpBase->mpPlayer->GetLeanRoll()) + " camera_roll=" + std::to_string(gpBase->mpPlayer->GetCamera()->GetRoll()) +
                " host_lean_roll=" + std::to_string(mSnapshots.back().state.players[1].leanRoll) + " flags=" + std::to_string(mSnapshots.back().state.players[1].flags) +
                " state=" + std::to_string(int(gpBase->mpPlayer->GetCurrentState())));
        } else if(elapsed >= 15) {
            mTestLeanLogged = true;
            // Raccolta prevista: un oggetto che l'host non dà al client sparisce
            // subito e torna dopo 1,5 s.
            if(cLuxMap* map = gpBase->mpMapHandler->GetCurrentMap()) {
                cLuxEntityIterator it = map->GetEntityIterator();
                while(it.HasNext()) {
                    iLuxEntity* entity = it.Next();
                    if(entity->GetEntityType() == eLuxEntityType_Prop && static_cast<iLuxProp*>(entity)->GetPropType() == eLuxPropType_Item && entity->IsActive()) {
                        PredictItemPickup(entity); mTestPickupId = entity->GetID(); mTestPickupAt = std::chrono::steady_clock::now();
                        NetLog(std::string("[NET/TEST] Client predicted item pickup hidden=") + (entity->IsActive() ? "0" : "1"));
                        break;
                    }
                }
            }
            NetLog(std::string("[NET/TEST] ") + (mTestLeanMaxRoll > 0.05f ? "PASS" : "FAILED") +
                " client lean reached the camera max_roll=" + std::to_string(mTestLeanMaxRoll) +
                " latency_ms=" + std::to_string(int(mTestLeanLatency * 1000)));
        }
    }
    if(mTestPickupId && std::chrono::steady_clock::now() - mTestPickupAt > std::chrono::milliseconds(2000)) {
        cLuxMap* map = gpBase->mpMapHandler->GetCurrentMap();
        iLuxEntity* entity = map ? map->GetEntityByID(mTestPickupId) : NULL;
        NetLog(std::string("[NET/TEST] ") + (entity && entity->IsActive() ? "PASS" : "FAILED") + " client predicted pickup shown again when the host kept the item");
        mTestPickupId = 0;
    }
    if(IsClientReplica() && (mClientDead || mClientSharedIntro)) { input.forward = input.strafe = 0; input.buttons = 0; input.lookYaw = input.lookPitch = 0; }
    if(IsClientReplica() && !mTestMovement) { input.sequence = mInputSequence + 1; mPrediction.Push(input,timeStep); }
    const bool jumpEdge=((input.buttons^mLocalInputButtons)&1)!=0;
    if(jumpEdge) {
        if((input.buttons&1) && IsClientReplica() && !mSnapshots.empty()) {
            if(KinematicPrediction()) mVerticalPrediction.StartJump(mSnapshots.back().state.players[1],mInputSequence+1);
            mJumpPressSequence = mInputSequence + 1;
        }
        if(LegacyInput()) SendLocalAction(online::PlayerAction::Jump,(input.buttons&1)!=0);
    }
    mLocalInputButtons=input.buttons;
    ++mInputTick;
    if(LegacyInput()) {
        // Confronti A/B: invio della 0.5.1, un pacchetto ogni due tick con
        // l'ultimo input e i delta del mouse accumulati.
        mInputAccumulator += timeStep;
        mPendingLookYaw = std::max(-31420, std::min(31420, mPendingLookYaw + int(input.lookYaw)));
        mPendingLookPitch = std::max(-31420, std::min(31420, mPendingLookPitch + int(input.lookPitch)));
        if (!jumpEdge && mInputAccumulator < 1.0f / 30.0f) return;
        mInputAccumulator = std::fmod(mInputAccumulator, 1.0f / 30.0f);
        input.lookYaw = int16_t(mPendingLookYaw); input.lookPitch = int16_t(mPendingLookPitch);
        mPendingLookYaw = mPendingLookPitch = 0;
    }
    // Protocollo 17: un comando per tick logico, con i propri delta del mouse,
    // inviato subito; ogni pacchetto ripete gli ultimi comandi (InputBatch) e
    // l'host ne simula uno per tick. Prima un pacchetto ogni due tick portava
    // solo l'ultimo input, che l'host applicava finché non ne arrivava un
    // altro: con il jitter durava 1 o 3 tick invece dei 2 previsti qui.
    input.sequence = ++mInputSequence; input.tick = mInputTick;
    input.epoch = mEpoch;
    if (mTestMovement) {
        if(mAppliedInventory && !mTestPotionRequested && gpBase->mpInventory->GetItem("online_test_potion")) {
            SendInventoryAction(online::PlayerAction::UseInventory, "online_test_potion");
            mTestPotionRequested = true;
        }
        input.forward = 1000;
        const float seconds = std::chrono::duration<float>(std::chrono::steady_clock::now() - mSmokeStart).count();
        input.yaw = int16_t(std::sin(seconds * 1.5f) * 3000); input.pitch = 0;
        gpBase->mpPlayer->GetCamera()->SetYaw(input.yaw / 1000.0f);
        iLuxEntity* item = gpBase->mpMapHandler->GetCurrentMap()->GetEntityByName("online_party_item_" + std::to_string(mSession->GuestPlayerId()));
        if(!item) item = gpBase->mpMapHandler->GetCurrentMap()->GetEntityByName("online_test_tinderbox");
        if(item && item->GetEntityType() == eLuxEntityType_Prop) {
            iLuxProp* prop = static_cast<iLuxProp*>(item);
            if(prop->GetBodyNum()) {
                cVector3f aim = prop->GetBody(0)->GetLocalPosition() - gpBase->mpPlayer->GetCamera()->GetPosition();
                input.forward = 0;
                input.yaw = int16_t(std::atan2(-aim.x, -aim.z) * 1000);
                input.pitch = int16_t(std::atan2(aim.y, std::sqrt(aim.x*aim.x + aim.z*aim.z)) * 1000);
                gpBase->mpPlayer->GetCamera()->SetYaw(input.yaw / 1000.0f);
                gpBase->mpPlayer->GetCamera()->SetPitch(input.pitch / 1000.0f);
                mTestActionTimer += timeStep;
                if(mTestActionTimer > 0.5f) { SendLocalAction(online::PlayerAction::Interact, true); SendLocalAction(online::PlayerAction::Interact, false); mTestActionTimer = 0; }
            }
        }
    }
    if(IsClientReplica() && mTestMovement && TestFlag("AMNESIA_NET_TEST_PREDICTION")) mPrediction.Push(input,timeStep);
    mSession->SendInput(input);
}
void cLuxNetwork::OnExit() {
    if(IsClientReplica() && mSnapshotGapSamples)
        NetLog("[NET/STATS] Player state intervals average_ms=" + std::to_string(mSnapshotGapTotalMs/mSnapshotGapSamples) +
            " max_ms=" + std::to_string(mSnapshotGapMaxMs) + " samples=" + std::to_string(mSnapshotGapSamples) + " final_window=1");
    StopTransport();
    mSession->Stop();
    gpBase->mpEngine->SetWaitIfAppOutOfFocus(mOriginalFocusWait);
}
bool cLuxNetwork::ApplyRemotePlayerInput() {
    if (mSession->GetRole() != online::Role::Host) return false;
    // Host networking owns the P2 input slot, including before/after connection.
    cLuxPlayer* player = gpBase->mpPlayer2;
    if (!player || !player->GetCharacterBody()) { mPreviousButtons = 0; return true; }
    cLuxSoundOwnerScope soundOwner(player);
    // Un comando in coda per tick (protocollo 17); `repeated` ripete il
    // precedente mentre il buffer contro il jitter si riempie.
    online::PlayerInput input; bool repeated = false;
    const bool hasInput = !WaitingForMap() && !SharedIntroView() && (LegacyInput() ? mSession->ReadInput(input) : mSession->NextInput(input, repeated));
    const bool active = hasInput && player->IsActive() && !player->IsDead();
    ReportInputQueue(hasInput, repeated);
    // Tick senza il comando del client (rete in ritardo): il mouse non si è
    // fermato, quindi leve, ruote e cassetti non vanno frenati.
    player->SetNetworkLookGap(hasInput && repeated);
    if (mSmokeSeconds && hasInput && !mLoggedRemoteInput) {
        mLoggedRemoteInput = true;
        NetLog(std::string("[NET/TEST] Applying received input; player active=") + (active ? "yes" : "no"));
    }
    uint8_t buttons = active ? input.buttons : 0;
    mRemoteRotate = (buttons & 8) != 0;
    if (active) {
        cVector3f displacement = player->GetCharacterBody()->GetFeetPosition() - mRemoteSpawnFeet;
        if (mSmokeSeconds && OwnsRemotePlayer2() && !mObservedRemoteMovement &&
            (input.forward || input.strafe) && displacement.x * displacement.x + displacement.z * displacement.z > 0.01f) {
            mObservedRemoteMovement = true;
            NetLog("[NET/TEST] Remote Player 2 moved under network input");
        }
        auto apply = [&](const online::PlayerInput& command) {
            // Move(0) still marks the HPL body as moving and suppresses friction.
            // An idle axis must receive no Move call, as in the local input path.
            if(command.forward) player->Move(eCharDir_Forward, command.forward / 1000.0f);
            if(command.strafe) player->Move(eCharDir_Right, command.strafe / 1000.0f);
            const bool freshLook = !mHasLookSequence || command.sequence != mAppliedLookSequence;
            player->ApplyNetworkLookAngles(command.yaw / 1000.0f, command.pitch / 1000.0f,
                freshLook ? command.lookYaw / 10000.0f : 0, freshLook ? command.lookPitch / 10000.0f : 0);
            mAppliedLookSequence = command.sequence; mHasLookSequence = true;
            // Held keys, renewed every frame as in the local path. The lean's roll
            // and head offset reach the client's camera through the snapshot.
            if(command.buttons & 32) player->SetLean(1);
            if(command.buttons & 16) player->SetLean(-1);
        };
        // Dopo un blocco del client gli arretrati si recuperano: il comando più
        // vecchio viene integrato ora e il successivo dal passo fisico in
        // arrivo, così entrambi sono simulati e lo snapshot conferma il più
        // recente (come in Penumbra).
        online::PlayerInput extra;
        if(!LegacyInput() && !repeated && mSession->CatchUpInput(extra)) {
            apply(input);
            // Un tocco di Spazio lungo un solo comando non va perso.
            if ((input.buttons ^ mPreviousButtons) & 1) player->Jump((input.buttons & 1) != 0);
            if ((input.buttons ^ mPreviousButtons) & 2) player->Crouch((input.buttons & 2) != 0);
            mPreviousButtons = input.buttons;
            player->GetCharacterBody()->Update(gpBase->mpEngine->GetStepSize());
            input = extra; buttons = input.buttons; ++mInputCaughtUp;
        }
        apply(input);
    }
    if ((buttons ^ mPreviousButtons) & 1) player->Jump((buttons & 1) != 0);
    if ((buttons ^ mPreviousButtons) & 2) player->Crouch((buttons & 2) != 0);
    player->Run((buttons & 4) != 0);
    // Le azioni aspettano il comando di movimento in cui sono avvenute (vedi
    // ActionRequest::inputSequence), al più 0,5 s; nell'invio della 0.5.1
    // si applicano subito.
    { online::ActionRequest received; while(mSession->ReadAction(received)) mDeferredActions.push_back({received, std::chrono::steady_clock::now()}); }
    const auto actionNow = std::chrono::steady_clock::now();
    online::ActionRequest action;
    while(!mDeferredActions.empty()) {
        const auto& pending = mDeferredActions.front();
        const bool reached = LegacyInput() || !pending.request.inputSequence || !mHasLookSequence ||
            uint32_t(mAppliedLookSequence - pending.request.inputSequence) < 0x80000000u;
        if(!reached && actionNow - pending.received < std::chrono::milliseconds(500)) break;
        action = pending.request; mDeferredActions.pop_front();
        if(player->IsDead() || WaitingForMap() || SharedIntroView() || action.epoch != mEpoch) continue;
        // Inactive during a vision is intentional: accept only its page advance,
        // never ordinary interactions with the world while controls are locked.
        if(gpBase->mpEffectHandler->GetEmotionFlash()->IsActive() &&
            (action.action == online::PlayerAction::Interact || action.action == online::PlayerAction::Attack)) {
            gpBase->mpEffectHandler->GetEmotionFlash()->DoActionForPlayer(player,eLuxPlayerAction_Interact,action.pressed);
            if(action.pressed) {
                NetLog("[NET/EFFECT] Remote reader advanced authoritative emotion page");
                if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_EFFECTS")) mEffectsTestRemoteSkip = true;
            }
            continue;
        }
        if(!player->IsActive()) continue;
        // Con la coda dei comandi il salto arriva già, al tick giusto, dal bit
        // del comando; l'azione serve solo all'invio della 0.5.1.
        if(action.action==online::PlayerAction::Jump) { if(LegacyInput()) player->Jump(action.pressed); continue; }
        // Rotellina: distanza degli oggetti afferrati e simili.
        if(action.action==online::PlayerAction::Scroll) { player->Scroll(action.pressed ? 1.0f : -1.0f); continue; }
        if(action.action == online::PlayerAction::UseInventory || action.action == online::PlayerAction::CombineInventory) {
            gpBase->mpInventory->ApplyNetworkItemAction(player, action.item, action.secondItem, action.action == online::PlayerAction::CombineInventory);
            continue;
        }
        // The client supplies only an intent. Focus, reach, locks and object
        // ownership are checked by the host's existing player state.
        if(player->GetCurrentState() == eLuxPlayerState_Normal || player->GetCurrentState() == eLuxPlayerState_UseItem)
            player->GetCurrentStateData()->Update(0);
        if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_PICKUP") && action.action == online::PlayerAction::Interact && action.pressed) {
            cVector3f ray = player->GetInteractionForward();
            NetLog("[NET/TEST] Pickup ray=" + std::to_string(ray.x) + "," + std::to_string(ray.y) + "," + std::to_string(ray.z) +
                " focus=" + (player->GetEntityInFocus() ? player->GetEntityInFocus()->GetName() : "none"));
        }
        if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_LEVERS") && action.action == online::PlayerAction::Interact)
            NetLog("[NET/TEST] Host applies client interact pressed=" + std::to_string(action.pressed ? 1 : 0) +
                " focus=" + (player->GetEntityInFocus() ? player->GetEntityInFocus()->GetName() : "none") +
                " input=" + std::to_string(action.inputSequence) + " applied=" + std::to_string(mAppliedLookSequence) +
                " yaw=" + std::to_string(player->GetCamera()->GetYaw()) + " pitch=" + std::to_string(player->GetCamera()->GetPitch()));
        eLuxPlayerAction type = action.action == online::PlayerAction::Interact ? eLuxPlayerAction_Interact :
            action.action == online::PlayerAction::Lantern ? eLuxPlayerAction_Lantern :
            action.action == online::PlayerAction::Ignite ? eLuxPlayerAction_Ignite : eLuxPlayerAction_Attack;
        player->DoAction(type, action.pressed);
        // Tutti gli ospiti vedono subito l'effetto, non solo il primo servito.
        if(action.action == online::PlayerAction::Interact && action.pressed) EachLink([](cLuxNetLink& link, uint8_t) { link.mReplicateNow = true; });
        if(action.action == online::PlayerAction::Lantern && action.pressed)
            NetLog("[NET/LANTERN] Remote intent applied: active=" + std::to_string(player->GetHelperLantern()->IsActive()) +
                " oil=" + std::to_string(player->GetLampOil()) + " item=" +
                std::to_string(gpBase->mpInventory->PlayerHasItemOfType(player,eLuxItemType_Lantern)));
        if(action.action == online::PlayerAction::Interact) mRemoteInteractHeld = action.pressed;
    }
    if(!active && mRemoteInteractHeld) { player->DoAction(eLuxPlayerAction_Interact, false); mRemoteInteractHeld = false; }
    mPreviousButtons = buttons;
    return true;
}
// QA: AMNESIA_QA_GAME_SHOT=<file> salva un'immagine della visuale di gioco
// (host e client, stessa direzione) per confrontare la qualità del client.
void cLuxNetwork::UpdateGameShot() {
    const char* path = std::getenv("AMNESIA_QA_GAME_SHOT");
    if(!path || mGameShotDone || !gpBase->mpMapHandler->MapIsLoaded() || !mSession->Connected()) return;
    if(IsClientReplica() ? !mBaselineApplied : !mBaselineSent) return;
    const auto now = std::chrono::steady_clock::now();
    if(!mGameShotAt.time_since_epoch().count()) { mGameShotAt = now; return; }
    const float age = std::chrono::duration<float>(now - mGameShotAt).count();
    // Due immagini, a 8 e 16 s: distingue un effetto passeggero da un difetto.
    const int index = mGameShotCount;
    // L'host mette il giocatore 2 accanto a sé: stessa scena per il confronto.
    if(!IsClientReplica() && age > 2 && age < 3 && gpBase->mpPlayer2 && gpBase->mpPlayer2->GetCharacterBody())
        gpBase->mpPlayer2->GetCharacterBody()->SetFeetPosition(gpBase->mpPlayer->GetCharacterBody()->GetFeetPosition() + cVector3f(0.6f,0,0));
    if(age < 8 + 8 * index) { gpBase->mpPlayer->GetCamera()->SetYaw(0); gpBase->mpPlayer->GetCamera()->SetPitch(-0.15f); return; }
    std::string file = path;
    if(index) { const auto dot = file.rfind('.'); file = file.substr(0, dot) + "_2" + (dot == std::string::npos ? "" : file.substr(dot)); }
    cBitmap* bitmap = gpBase->mpEngine->GetGraphics()->GetLowLevel()->CopyFrameBufferToBitmap();
    if(bitmap) { gpBase->mpEngine->GetResources()->GetBitmapLoaderHandler()->SaveBitmap(bitmap, cString::To16Char(file), 0); hplDelete(bitmap); }
    const cVector2l size = gpBase->mpEngine->GetGraphics()->GetLowLevel()->GetScreenSizeInt();
    NetLog(std::string("[NET/TEST] Game screenshot saved role=") + (IsClientReplica() ? "client" : "host") +
        " size=" + std::to_string(size.x) + "x" + std::to_string(size.y) + " index=" + std::to_string(index));
    mGameShotDone = ++mGameShotCount >= 2;
}
// Client: un oggetto da inventario raccolto sparisce subito. L'host lo toglie
// davvero; se non lo fa entro 1,5 s (troppo lontano, inventario pieno...) torna.
void cLuxNetwork::PredictItemPickup(iLuxEntity* entity) {
    if(!IsClientReplica() || !entity || !entity->IsActive() || entity->GetEntityType() != eLuxEntityType_Prop ||
        static_cast<iLuxProp*>(entity)->GetPropType() != eLuxPropType_Item) return;
    entity->SetActive(false);
    gpBase->mpHelpFuncs->PlayGuiSoundData("ui/pick_" + static_cast<cLuxProp_Item*>(entity)->GetPickSound(), eSoundEntryType_World);
    mPredictedPickupSoundAt = std::chrono::steady_clock::now();
    mPendingPickups.push_back({entity->GetID(), std::chrono::steady_clock::now()});
}
// Un evento che non si potrebbe spedire non entra in coda (bloccherebbe gli altri).
static bool SendablePresentation(online::Presentation event) { event.epoch = 1; return !online::EncodePresentation(event).empty(); }
bool cLuxNetwork::RoutePlayerSound(const tString& sound, eSoundEntryType type, float volume) {
    static const bool disabled = std::getenv("AMNESIA_NET_NO_SOUND_ROUTING") != NULL; // solo per i confronti
    if(disabled) return false;
    if(mSession->GetRole() != online::Role::Host || !mSoundOwner || !HasNetworkPlayers() || !mSoundOwner->GetCharacterBody()) return false;
    const cVector3f feet = mSoundOwner->GetCharacterBody()->GetFeetPosition();
    online::Presentation gui; gui.kind = online::PresentationKind::GuiSound;
    gui.text[0] = sound; gui.values[0] = int32_t(std::max(0.0f, std::min(10.0f, volume)) * 1000);
    // Posizione come testo: i valori di GuiSound non possono essere negativi.
    online::Presentation world = gui; char position[96];
    std::snprintf(position, sizeof(position), "%.3f %.3f %.3f", feet.x, feet.y, feet.z);
    world.text[1] = position; world.values[4] = 1;
    const uint8_t owner = PlayerId(mSoundOwner);
    const bool guestSound = OwnsPlayerInput(mSoundOwner);
    // Il suono di un ospite lo sente lui (GUI); host e altri ospiti nel mondo.
    // Quello dell'host lo suona l'host; gli ospiti lo sentono nel mondo.
    EachLink([&](cLuxNetLink& link, uint8_t id) {
        if(!link.mSession || !link.mSession->IsWorldApplied(link.mEpoch)) return;
        if(guestSound && id == owner) { gui.target = id; if(SendablePresentation(gui)) link.mPendingPlayerSounds.push_back(gui); }
        else if(type == eSoundEntryType_World) { world.target = id; if(SendablePresentation(world)) link.mPendingPlayerSounds.push_back(world); }
    });
    if(guestSound) {
        if(type == eSoundEntryType_World) PlayWorldSound(sound, feet, volume);
        return true;
    }
    return false;
}
void cLuxNetwork::ShareMapChangeSounds(const tString& startSound, const tString& endSound) {
    if(mSession->GetRole() != online::Role::Host || !HasNetworkPlayers()) return;
    EachLink([&](cLuxNetLink& link, uint8_t id) {
        if(!link.mSession || !link.mSession->IsWorldApplied(link.mEpoch)) return;
        online::Presentation event; event.kind = online::PresentationKind::GuiSound; event.target = id; event.values[0] = 1000;
        if(!startSound.empty()) { event.text[0] = startSound; link.mPendingPlayerSounds.push_back(event); }
        if(!endSound.empty()) { event.text[0] = endSound; event.values[5] = 1; link.mPendingPlayerSounds.push_back(event); }
    });
}
void cLuxNetwork::PlayWorldSound(const tString& sound, const cVector3f& position, float volume) {
    cLuxMap* map = gpBase->mpMapHandler->GetCurrentMap();
    if(!map || sound.empty()) return;
    // Nome riservato: ReplicateMedia non lo manda al client (lo sente già).
    cSoundEntity* entity = map->GetWorld()->CreateSoundEntity("net_partner_sound", sound, true);
    if(!entity) return;
    entity->SetPosition(position + cVector3f(0, 0.1f, 0));
    if(volume < 0.999f) entity->SetVolume(entity->GetVolume() * volume);
    if(mSession->GetRole() == online::Role::Host && sound.compare(0, 5, "step_") == 0) ++mTestPartnerStepSounds;
}
bool cLuxNetwork::LegacyCamera() {
    static const bool legacy = [] { const char* v = std::getenv("AMNESIA_NET_CAMERA"); return v && std::string(v) == "legacy"; }();
    return legacy;
}
// Client: quanto la telecamera locale si scosta dalla media dei piedi mostrati
// mentre ci si muove (lean e oscillazione della testa compresi), ogni 5 s.
void cLuxNetwork::ReportCamera(const cVector3f& camera, const cVector3f& smoothed, const cVector3f& feet) {
    const auto now = std::chrono::steady_clock::now();
    if((feet - mCameraLastFeet).Length() > 0.001f) mCameraMovedAt = now;
    mCameraLastFeet = feet;
    if(!mCameraReportAt.time_since_epoch().count()) mCameraReportAt = now;
    if(mCameraMovedAt.time_since_epoch().count() && now - mCameraMovedAt < std::chrono::milliseconds(500)) {
        const float dx = camera.x - smoothed.x, dz = camera.z - smoothed.z, error = std::sqrt(dx*dx + dz*dz);
        ++mCameraFrames; mCameraSum += error; mCameraMax = std::max(mCameraMax, error);
        if(error > 0.05f) ++mCameraOver5cm;
        if(error > 0.10f) ++mCameraOver10cm;
    }
    if(now - mCameraReportAt < std::chrono::seconds(5)) return;
    if(mCameraFrames) NetLog(std::string("[NET/CAMERA] mode=") + (LegacyCamera() ? "legacy" : "local_smoothing") + " frames=" + std::to_string(mCameraFrames) +
        " over_5cm=" + std::to_string(mCameraOver5cm) + " over_10cm=" + std::to_string(mCameraOver10cm) +
        " mean_cm=" + std::to_string(100.0f * mCameraSum / mCameraFrames) + " max_cm=" + std::to_string(100.0f * mCameraMax));
    mCameraFrames = mCameraOver5cm = mCameraOver10cm = 0; mCameraSum = mCameraMax = 0; mCameraReportAt = now;
}
bool cLuxNetwork::KinematicPrediction() {
    static const bool kinematic = [] { const char* v = std::getenv("AMNESIA_NET_PREDICTION"); return v && std::string(v) == "kinematic"; }();
    return kinematic;
}
// AMNESIA_NET_LEGACY_INPUT=1 (su entrambi i PC): invio e consumo dei comandi
// come nella 0.5.1, solo per confronti A/B nella stessa build.
bool cLuxNetwork::LegacyInput() {
    static const bool legacy = [] { const char* v = std::getenv("AMNESIA_NET_LEGACY_INPUT"); return v && std::string(v) == "1"; }();
    return legacy;
}
// Client: correzioni della previsione per ogni nuova posa, ogni 5 s.
void cLuxNetwork::ReportPrediction(float error) {
    ++mCorrectionPoses; mCorrectionSum += error; mCorrectionMax = std::max(mCorrectionMax, error);
    if(error > 0.02f) ++mCorrectionsOver2cm;
    if(error > 0.10f) ++mCorrectionsOver10cm;
    const auto now = std::chrono::steady_clock::now();
    if(!mCorrectionReportAt.time_since_epoch().count()) mCorrectionReportAt = now;
    if(now - mCorrectionReportAt < std::chrono::seconds(5)) return;
    NetLog(std::string("[NET/PREDICTION] input=") + (LegacyInput() ? "legacy" : "queue") + " model=" + (KinematicPrediction() ? "kinematic" : "native") + " poses=" + std::to_string(mCorrectionPoses) +
        " over_2cm=" + std::to_string(mCorrectionsOver2cm) + " over_10cm=" + std::to_string(mCorrectionsOver10cm) +
        " mean_cm=" + std::to_string(mCorrectionPoses ? 100.0f * mCorrectionSum / mCorrectionPoses : 0.0f) +
        " max_cm=" + std::to_string(100.0f * mCorrectionMax) + " rtt_ms=" + std::to_string(mSession->Ping()));
    mCorrectionPoses = mCorrectionsOver2cm = mCorrectionsOver10cm = 0; mCorrectionSum = mCorrectionMax = 0; mCorrectionReportAt = now;
}
// Host: statistiche della coda dei comandi del client ogni 5 s.
void cLuxNetwork::ReportInputQueue(bool hasInput, bool repeated) {
    if(hasInput && !repeated) ++mInputNewTicks; else if(hasInput) ++mInputReusedTicks; else ++mInputIdleTicks;
    const auto now = std::chrono::steady_clock::now();
    if(!mInputQueueReportAt.time_since_epoch().count()) mInputQueueReportAt = now;
    if(now - mInputQueueReportAt < std::chrono::seconds(5)) return;
    const auto stats = mSession->TakeInputStats();
    if(mInputNewTicks || mInputReusedTicks)
        NetLog("[NET/INPUT] new_ticks=" + std::to_string(mInputNewTicks) + " reused_ticks=" + std::to_string(mInputReusedTicks) +
            " idle_ticks=" + std::to_string(mInputIdleTicks) + " starvations=" + std::to_string(stats.starvations) +
            " dropped=" + std::to_string(stats.dropped) + " lost=" + std::to_string(stats.lost) + " caught_up=" + std::to_string(mInputCaughtUp) +
            " queue_target=" + std::to_string(mSession->InputQueueTarget()) + " queue_depth=" + std::to_string(mSession->InputQueueDepth()) +
            " rtt_ms=" + std::to_string(mSession->Ping()));
    mInputNewTicks = mInputReusedTicks = mInputIdleTicks = mInputCaughtUp = 0; mInputQueueReportAt = now;
}
void cLuxNetwork::SendLocalAction(online::PlayerAction action, bool pressed) {
    if(!IsClientReplica() || !mReceivedSnapshot || !mEpoch || !mBaselineApplied || mClientSharedIntro) return;
    if(mClientDead && pressed) return;
    online::ActionRequest request; request.epoch = mEpoch; request.sequence = ++mActionSequence;
    // Le azioni partono dopo SendLocalInput: il comando di questo tick è già
    // mInputSequence (con +1 l'host aspettava un tick in più).
    request.inputSequence = mInputSequence;
    request.action = action; request.pressed = pressed; mSession->SendAction(request);
}
void cLuxNetwork::SendInventoryAction(online::PlayerAction action, const std::string& item, const std::string& secondItem) {
    if(!IsClientReplica() || !mReceivedSnapshot || !mBaselineApplied || mClientSharedIntro) return;
    if(mClientDead) return;
    online::ActionRequest request; request.epoch = mEpoch; request.sequence = ++mActionSequence;
    request.inputSequence = mInputSequence;
    request.action = action; request.pressed = true; request.item = item; request.secondItem = secondItem; mSession->SendAction(request);
}
void cLuxNetwork::OnGameStart() {
    if(mSession->GetRole() != online::Role::Host) return;
    // Runs after native OnStart/OnEnter, including Rainy Hall's SetLampOil(0).
    // Save load, reconnect and later map transitions do not invoke OnGameStart.
    gpBase->mpPlayer->SetLampOil(100);
    EachLink([&](cLuxNetLink& link, uint8_t) {
        cLuxPlayer* player = &link == static_cast<cLuxNetLink*>(this) ? gpBase->mpPlayer2 : link.mLinkPlayer;
        link.mFillRemoteStartingOil = player == NULL;
        if(player) player->SetLampOil(100);
    });
    NetLog("[NET/LANTERN] New campaign host starts with oil=100");
}
void cLuxNetwork::OnMapEnter(cLuxMap*) {
    if(mSession->GetRole() == online::Role::Host) EachLink([](cLuxNetLink& link, uint8_t) { link.mMapAnnounced = false; link.mPendingPresentation.clear(); });
}
void cLuxNetwork::QueuePresentation(online::Presentation event) {
    if(mSession->GetRole() != online::Role::Host || event.target == 1) return;
    // 2 = "il giocatore remoto" per il codice nato a due giocatori: quello
    // legato in questo momento (l'ospite che sta agendo).
    if(event.target == 2) event.target = BoundPlayerId();
    event.epoch = 1; // The current map epoch is assigned only when the event is sent.
    if(online::EncodePresentation(event).empty()) { NetLog("[NET/STATE] Unsupported story event; closing session"); mSession->Close(); return; }
    EachLink([&](cLuxNetLink& link, uint8_t id) {
        if(!link.mSession || (event.target && event.target != id)) return;
        if(link.mPendingPresentation.size() >= 512) { NetLog("[NET/STATE] Presentation queue exceeded; closing session player=" + std::to_string(id)); link.mSession->Close(); return; }
        link.mPendingPresentation.push_back(event);
    });
}
void cLuxNetwork::MusicChanged(int priority, float fadeTime) {
    if(mSession->GetRole() == online::Role::Host) mMusicFadeTimes[priority] = std::max(0.0f, fadeTime);
}
void cLuxNetwork::HostLoadScreenShown() {
    if(mSession->GetRole() != online::Role::Host || !mSession->Connected() || !HasNetworkPlayers()) return;
    online::LoadScreenInfo info; info.kind = 1;
    info.category = gpBase->mpLoadScreenHandler->GetLoadTextCat();
    info.entry = gpBase->mpLoadScreenHandler->GetCurrentGameScreenTextEntry();
    info.image = gpBase->mpLoadScreenHandler->GetCurrentGameScreenImage();
    EachLink([&](cLuxNetLink& link, uint8_t id) {
        link.mHostLoadScreenPending = link.mSession && link.mSession->Connected() && link.mSession->SendLoadScreen(info);
        NetLog("[NET/MAP] Load screen shared: " + std::to_string(link.mHostLoadScreenPending) + " player=" + std::to_string(id) + " entry=" + info.entry + " image=" + info.image);
    });
}
bool cLuxNetwork::HoldLoadScreen() const {
    // Host: finché il client non ha applicato il nuovo mondo (barriera di
    // caricamento); il tempo di lettura della citazione scorre intanto.
    if(mSession->GetRole() == online::Role::Host)
        return HasNetworkPlayers() && AnyLink([](const cLuxNetLink& link) { return link.mHostLoadScreenPending && link.mSession && link.mSession->Connected() && link.mSession->Loading(); }) ||
            (AnyLink([](const cLuxNetLink& link) { return link.mHostLoadScreenPending; }) && WaitingForMap());
    // Client: finché l'host non dà la chiusura (al più 2 minuti, o fino a una disconnessione).
    if(IsClientReplica() && mClientLoadScreen)
        return !mClientLoadScreenReleased && mSession->Connected() &&
            std::chrono::steady_clock::now() - mClientLoadScreenAt < std::chrono::seconds(120);
    return false;
}
void cLuxNetwork::LoadScreenFading() {
    if(mSession->GetRole() == online::Role::Host) EachLink([&](cLuxNetLink& link, uint8_t id) {
        if(!link.mHostLoadScreenPending) return;
        link.mHostLoadScreenPending = false;
        online::LoadScreenInfo info; info.kind = 2;
        const bool sent = link.mSession && link.mSession->Connected() && link.mSession->SendLoadScreen(info);
        NetLog("[NET/MAP] Load screen closed on both players sent=" + std::to_string(sent) + " player=" + std::to_string(id));
    });
    if(mClientLoadScreen) {
        NetLog("[NET/MAP] Shared load screen closed released=" + std::to_string(mClientLoadScreenReleased));
        mClientLoadScreen = mClientLoadScreenReleased = false;
    }
}
bool cLuxNetwork::WaitingForMap() const {
    const bool many = HostingMany();
    const auto now = std::chrono::steady_clock::now();
    return AnyLink([&](const cLuxNetLink& link) {
        // Con 3-4 giocatori chi è uscito, o è scollegato da più di
        // AbsentAfterSeconds, non ferma più gli altri: il suo giocatore resta
        // fermo nel mondo finché non rientra.
        const bool absent = many && link.mSession && !link.mSession->Connected() &&
            (link.mSession->PartnerLeftVoluntarily() || now - link.mRecoveryStart > std::chrono::seconds(AbsentAfterSeconds()));
        if((link.mRecovering && !absent) || link.mInputLeasePaused) return true;
        return link.mSession && link.mSession->GetRole() == online::Role::Host && link.mSession->Connected() &&
            link.mMapAnnounced && !link.mSession->IsWorldApplied(link.mEpoch);
    });
}
bool cLuxNetwork::Host(uint16_t port) {
    ++mCheckpointContext;
    mEverConnected = mRecovering = false; mConnectionGeneration = 0;
    mConnectPort = port;
    mLastRole = online::Role::Host; gpBase->mpMainConfig->SetString("Online","LastRole","host");
    gpBase->mpMainConfig->SetString("Online","Port",std::to_string(port));
    mRecoveryCheckpoint.bytes.clear(); mMigrationAttempted = mMigrationHost = false;
    const bool started = StartHostSessions(port, false);
    if(started) { gpBase->mpEngine->SetWaitIfAppOutOfFocus(false); StartSteamHost(port); }
    return started;
}
bool cLuxNetwork::SteamAvailable() const { return luxsteam::Available() && luxsteam::Transport(); }
bool cLuxNetwork::SteamLobbyOpen() const { return luxsteam::Lobby() != 0 && mSteamBridge.IsHost(); }
// L'host apre una lobby Steam riservata agli amici e inoltra alla sua porta
// ENet i messaggi che arrivano dalla rete di Steam.
bool cLuxNetwork::StartSteamHost(uint16_t port) {
    if(!SteamAvailable()) return false;
    mSteamJoining = false; mSteamHost = 0;
    if(!mSteamBridge.StartHost(luxsteam::Transport(), port)) { NetLog("[NET/STEAM] Cannot start the Steam bridge"); return false; }
    if(!luxsteam::Lobby() && !luxsteam::CreateLobby(mCapacity)) { NetLog("[NET/STEAM] Cannot create the Steam lobby"); return false; }
    NetLog("[NET/STEAM] Steam lobby and relay bridge started for port " + std::to_string(port));
    return true;
}
// Invito accettato: il ponte locale porta la sessione ENet all'host via Steam.
// Se è lo stesso host dell'ultima partita, si riprende la sessione (rientro in
// una partita già in corso: l'host la tiene in pausa e ricostruisce il mondo).
bool cLuxNetwork::JoinSteamHost(uint64_t owner) {
    uint16_t port = 0;
    mSteamBridge.Stop();
    if(!mSteamBridge.StartClient(luxsteam::Transport(), owner, port)) { NetLog("[NET/STEAM] Cannot start the Steam bridge"); return false; }
    const bool sameHost = gpBase->mpMainConfig->GetString("Online","LastSteamHost","") == std::to_string(owner);
    mSteamHost = owner;
    gpBase->mpMainConfig->SetString("Online","LastSteamHost",std::to_string(owner));
    bool ok = false;
    if(mSession->GetRole() == online::Role::Client || (sameHost && mLastRole == online::Role::Client && gpBase->mpMapHandler->MapIsLoaded())) {
        mConnectAddress = "127.0.0.1"; mConnectPort = port;
        if(mSession->GetRole() == online::Role::Offline) mLastRole = online::Role::Client;
        ok = Reconnect();
    } else ok = Join("127.0.0.1", port);
    gpBase->mpMainConfig->SetString("Online","LastConnection","steam");
    NetLog(std::string("[NET/STEAM] ") + (ok ? "Connecting to the host through Steam" : "Cannot connect to the host through Steam"));
    return ok;
}
void cLuxNetwork::UpdateSteam() {
    if(mSteamBridge.Running() && mSession->GetRole() == online::Role::Offline && !mSteamJoining) mSteamBridge.Stop();
    if(!SteamAvailable()) return;
    const bool it = ItalianText();
    uint64_t lobby = 0;
    while(luxsteam::TakeJoinRequest(lobby)) {
        if(mSession->GetRole() == online::Role::Host) { NetLog("[NET/STEAM] Join request ignored: this PC is hosting"); continue; }
        if(mSession->Connected()) { NetLog("[NET/STEAM] Join request ignored: already connected"); continue; }
        mSteamJoining = luxsteam::JoinLobby(lobby);
        mSteamNotice = mSteamJoining ? (it ? "Ingresso nella lobby Steam..." : "Joining the Steam lobby...") :
            (it ? "Impossibile entrare nella lobby Steam." : "Could not join the Steam lobby.");
        NetLog(mSteamJoining ? "[NET/STEAM] Joining a Steam lobby" : "[NET/STEAM] Cannot join the Steam lobby");
    }
    uint64_t owner = 0; bool ok = false;
    while(luxsteam::TakeLobbyEntered(lobby, owner, ok)) {
        if(!mSteamJoining) {
            if(!ok && mSession->GetRole() == online::Role::Host) mSteamNotice = it ? "Lobby Steam non creata: gli inviti non sono disponibili." : "Steam lobby not created: invites are unavailable.";
            continue; // l'host entra nella propria lobby
        }
        mSteamJoining = false;
        if(!ok || !owner || owner == luxsteam::LocalUser()) {
            mSteamNotice = it ? "Impossibile entrare nella lobby Steam (piena o chiusa)." : "Could not join the Steam lobby (full or closed).";
            continue;
        }
        const std::string name = luxsteam::UserName(owner);
        mSteamNotice = JoinSteamHost(owner) ? (it ? "Collegamento a " : "Connecting to ") + name + (it ? " tramite Steam..." : " through Steam...") :
            (it ? "Collegamento tramite Steam non riuscito." : "Could not connect through Steam.");
    }
}
bool cLuxNetwork::Join(const std::string& address, uint16_t port) {
    mSawManyPlayers = false;
    ++mCheckpointContext;
    mEverConnected = mRecovering = false; mConnectionGeneration = 0;
    mConnectAddress = address; mConnectPort = port;
    mLastRole = online::Role::Client; gpBase->mpMainConfig->SetString("Online","LastRole","client");
    gpBase->mpMainConfig->SetString("Online","LastAddress",address);
    gpBase->mpMainConfig->SetString("Online","Port",std::to_string(port));
    mRecoveryCheckpoint.bytes.clear(); mMigrationAttempted = mMigrationHost = false;
    gpBase->mpMainConfig->SetString("Online","LastConnection","ip");
    if(address != "127.0.0.1" || !mSteamBridge.Running() || mSteamBridge.IsHost()) { mSteamBridge.Stop(); mSteamHost = 0; }
    mSession->SetListenPort(port);
    const bool started = mSession->StartClient(address, port);
    if(started) gpBase->mpEngine->SetWaitIfAppOutOfFocus(false);
    return started;
}
void cLuxNetwork::SetClearImage(bool clear) {
    mClearImage = clear; gpBase->mpMainConfig->SetBool("Online","ClearImage",clear);
}
void cLuxNetwork::Disconnect(bool menuHandlesReset) {
    if(mSession->GetRole() != online::Role::Offline) {
        mLastRole = mSession->GetRole();
        gpBase->mpMainConfig->SetString("Online","LastRole",mLastRole == online::Role::Host ? "host" : "client");
        gpBase->mpMainConfig->SetString("Online","Port",std::to_string(mConnectPort));
        if(mLastRole == online::Role::Client && !mConnectAddress.empty())
            gpBase->mpMainConfig->SetString("Online","LastAddress",mConnectAddress);
    }
    ++mCheckpointContext;
    EachLink([](cLuxNetLink& link, uint8_t) { if(link.mSession) link.mSession->CloseVoluntarily(); link.mRecovering = link.mEverConnected = false; });
    mClientSharedIntro = false;
    // La lobby si lascia subito; il ponte si ferma quando la chiusura è
    // arrivata all'altro PC (sessione offline, vedi UpdateSteam).
    luxsteam::LeaveLobby(); mSteamJoining = false; mSteamNotice.clear();
    mInputLeaseSeen = mInputLeasePaused = false; mPrediction.Clear(); mVerticalPrediction.Clear(); mLocalInputButtons=0;
    if(menuHandlesReset) mWasClient = mHadClientConnection = false;
}
bool cLuxNetwork::Reconnect() {
    const auto role = mSession->GetRole() == online::Role::Offline ? mLastRole : mSession->GetRole();
    if(role == online::Role::Offline) return false;
    uint16_t port = mConnectPort;
    if(mSession->GetRole() == online::Role::Offline && !Port(gpBase->mpMainConfig->GetString("Online","Port","27020"),port)) return false;
    auto address = mSession->GetRole() == online::Role::Client ? mConnectAddress :
        gpBase->mpMainConfig->GetString("Online","LastAddress","127.0.0.1");
    // Ultima partita tramite Steam: ponte verso lo stesso host (o di nuovo la lobby).
    if(gpBase->mpMainConfig->GetString("Online","LastConnection","") == "steam" && SteamAvailable()) {
        if(role == online::Role::Client) {
            const uint64_t steamHost = std::strtoull(gpBase->mpMainConfig->GetString("Online","LastSteamHost","").c_str(), NULL, 10);
            if(!steamHost) return false;
            if(!mSteamBridge.Running() || mSteamBridge.IsHost() || mSteamBridge.Peer() != steamHost) {
                uint16_t bridgePort = 0;
                if(!mSteamBridge.StartClient(luxsteam::Transport(), steamHost, bridgePort)) return false;
                mSteamHost = steamHost; mConnectPort = bridgePort;
            }
            address = "127.0.0.1"; port = mSteamBridge.LocalPort();
        }
    }
    const bool inGame = gpBase->mpMapHandler->MapIsLoaded();
    ++mCheckpointContext; mConnectionGeneration = 0; mInputLeaseSeen = mInputLeasePaused = false;
    mPrediction.Clear(); mVerticalPrediction.Clear(); mLocalInputButtons=0; mMigrationAttempted = mMigrationHost = false;
    mRecovering = mEverConnected = inGame;
    mRecoveryStart = mRetryAt = std::chrono::steady_clock::now();
    mConnectAddress = address; mConnectPort = port;
    mSession->SetListenPort(port);
    const bool ok = role == online::Role::Host ? StartHostSessions(port, true) : mSession->StartClient(address,port,true);
    if(ok && role == online::Role::Host) StartSteamHost(port);
    if(ok) { gpBase->mpEngine->SetWaitIfAppOutOfFocus(false); NetLog("[NET/CONNECTION] Manual reconnect requested"); }
    else mRecovering = mEverConnected = false;
    return ok;
}
bool cLuxNetwork::ItalianText() {
    tString language = cString::ToLowerCase(gpBase->msCurrentLanguage);
    return language.find("italian") != tString::npos;
}
std::string cLuxNetwork::ConnectionStatus() const {
    const bool it = ItalianText();
    auto T = [it](const char* english, const char* italian) { return std::string(it ? italian : english); };
    if(mRecovering && mSession->GetRole() == online::Role::Host && mSession->PartnerLeftVoluntarily())
        return T("Your partner left. Campaign paused until they reconnect.", "Il partner e uscito. Campagna in pausa, in attesa che si ricolleghi.");
    if(mInputLeasePaused) return T("The network is not responding: campaign paused, waiting for your partner.", "La rete non risponde: campagna in pausa, attesa del partner.");
    if(mMigrationHost && mRecovering) return T("Host moved to this PC. Campaign recovered, waiting for your partner.", "Host trasferito a questo PC. Campagna recuperata, in attesa del partner.");
    if(mRecovering) return mSession->RetryAllowed() ? T("Connection lost: reconnecting automatically, campaign paused.", "Connessione persa: riconnessione automatica, campagna in pausa.") :
        T("Connection refused: check the game version and data.", "Connessione rifiutata: controlla versione e dati del gioco.");
    if(mSession->Kicked() && !mSession->Connected()) return T("The host removed you from the lobby.", "L'host ti ha tolto dalla lobby.");
    if(!mSteamNotice.empty() && !mSession->Connected()) return mSteamNotice;
    if(mSession->GetRole() == online::Role::Offline) return SteamAvailable() ?
        T("Choose Host and invite a Steam friend, or enter your friend's IP and press Connect.", "Scegli Ospita e invita un amico di Steam, oppure inserisci l'IP del tuo amico e premi Connetti.") :
        T("Choose Host, or enter your friend's IP and press Connect.", "Scegli Ospita oppure inserisci l'IP del tuo amico e premi Connetti.");
    if(!SessionConnected()) return mSession->GetRole() == online::Role::Host ?
        (SteamLobbyOpen() ? T("Steam lobby open: invite a friend, or wait on UDP port ", "Lobby Steam aperta: invita un amico, oppure attendi sulla porta UDP ") :
            T("Waiting for your friend on UDP port ", "In attesa del tuo amico sulla porta UDP ")) + std::to_string(mConnectPort) : T("Connecting...", "Connessione in corso...");
    const std::string players = std::to_string(ConnectedPlayers()) + "/" + std::to_string(IsClientReplica() ? std::max<int>(2, int(Roster().size())) : mCapacity);
    if(mSession->GetRole() == online::Role::Host ? !LobbyAllReady() : !mSession->LobbyReady())
        return T("Players connected: ", "Giocatori collegati: ") + players + T(". Everyone must press Ready.", ". Tutti devono premere Pronto.");
    if(mSession->GetRole() == online::Role::Host)
        return T("Everyone is ready (", "Tutti pronti (") + players + T("). Start the campaign when you want.", "). Avvia la campagna quando vuoi.");
    return T("Ready. Waiting for the host to start. Ping: ", "Pronto. In attesa che l'host avvii. Ping: ") + std::to_string(mSession->Ping()) + " ms";
}
void cLuxNetwork::LoadReplicaMap(const online::MapState& state) {
    mPropMotion.clear(); mEnemyMotion.clear(); mHasLastLocalFeet = false;
    if(MapFingerprint(state.file) != state.fingerprint) {
        NetLog("[NET/MAP] Map/script content mismatch; both PCs need identical game files");
        mSession->Close(); return;
    }
    gpBase->mpEffectHandler->GetPlayVoice()->StopVoices(1);
    // Never load from inside ENet's receive loop: map setup broadcasts Reset.
    if(gpBase->mpUserConfig == NULL) {
        gpBase->CreateProfile(gpBase->msDefaultProfileName);
        gpBase->SetProfile(gpBase->msDefaultProfileName);
        gpBase->InitUserConfig();
    }
    // Con la schermata condivisa la mappa si carica sotto di essa; la partita
    // riprende quando l'host la chiude (cLuxLoadScreenHandler::Exit).
    if(!mClientLoadScreen) {
        gpBase->mpEngine->GetUpdater()->SetContainer("Default");
        gpBase->mpInputHandler->ChangeState(eLuxInputState_Game);
    }
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_CAMPAIGN_START")) {
        NetLog("[NET/TEST] Simulating six-second synchronous client map load");
        std::this_thread::sleep_for(std::chrono::seconds(6));
    }
    const size_t slash = state.file.find_last_of('/');
    if(!gpBase->mpMapHandler->GetCurrentMap()) {
        gpBase->StartGame(state.file.substr(slash + 1), state.file.substr(0, slash + 1), "");
    } else {
        cLuxMap* old = gpBase->mpMapHandler->GetCurrentMap();
        gpBase->mpMapHandler->SetMapFolder(state.file.substr(0, slash + 1));
        cLuxMap* next = gpBase->mpMapHandler->LoadMap(state.file.substr(slash + 1), true);
        gpBase->mpMapHandler->DestroyMap(old, false);
        gpBase->mpMapHandler->SetCurrentMap(next, false, false, "");
        mReplicaIDs.clear(); mBaselineApplied = false; mAppliedInventory = false; mAppliedJournal = false;
        mLoggedWorldReplica = false; mLoggedLighting = false;
    }
    cLuxMap* map = gpBase->mpMapHandler->GetCurrentMap();
    if(!map || !gpBase->mpPlayer->GetCharacterBody()) {
        NetLog("[NET/MAP] Replica map load failed; closing session"); mSession->Close(); return;
    }
    mEpoch = state.epoch;
    mReplicaMediaIDs.clear(); mMediaStates.clear(); mMediaBaselineApplied = false;
    gpBase->mpMusicHandler->Reset();
    gpBase->mpEngine->GetSound()->GetMusicHandler()->Stop(1000);
    mSnapshots.clear(); mReceivedSnapshot = false; mLastSnapshotAt = {};
    mHasClientLife = false; mClientDead = mClientSharedIntro = false;
    mPendingLookYaw = mPendingLookPitch = 0; mClientObjectLook = false;
    map->GetWorld()->SetPhysicsSimulationEnabled(false);
    // Match the host's literal OnEnter preloads during the loading phase, before
    // announcing readiness, so first-use effects need less disk/decoder work.
    PreloadReplicaAssets(state.file);
    if(!mSession->SendMapReady(mEpoch)) { NetLog("[NET/MAP] Cannot send map readiness; closing session"); mSession->Close(); return; }
    NetLog("[NET/MAP] Replica loaded epoch=" + std::to_string(mEpoch) + " file=" + state.file);
}
void cLuxNetwork::ApplyReplica(cLuxPlayer* player, const online::PlayerState& state, bool localView) {
    if(!player || !player->GetCharacterBody()) return;
    iCharacterBody* body = player->GetCharacterBody();
    cVector3f position(state.x / 1000.0f, state.y / 1000.0f, state.z / 1000.0f);
    cVector3f displacement = position - body->GetFeetPosition();
    const float step = gpBase->mpEngine->GetStepSize();
    if(player->GetAvatar()) player->GetAvatar()->SetNetworkVelocity(step > 0 && displacement.Length() < 5 ? displacement / step : cVector3f(0));
    body->SetActiveSize((state.flags & 1) ? 1 : 0);
    body->SetFeetPosition(position);
    if(localView) { mClientObjectLook = (state.flags & 32) != 0; mClientScriptLook = (state.flags & 80) != 0; }
    const bool localLook = localView && (state.flags & 4) && !(state.flags & 48);
    body->SetYaw(localLook ? player->GetCamera()->GetYaw() : state.yaw / 1000.0f);
    if(!localLook) {
        player->GetCamera()->SetYaw(state.yaw / 1000.0f);
        player->GetCamera()->SetPitch(state.pitch / 1000.0f);
    }
    // Physics is disabled on replicas; position the camera without advancing a body.
    // La telecamera dell'host fa la media delle ultime posizioni della testa
    // (CameraSmoothPosNum, 10 tick): lo scostamento inviato non contiene più
    // quel ritardo e la media si rifà qui sui piedi mostrati, cioè previsti
    // per il giocatore locale. Prima il ritardo arrivava vecchio di un RTT e
    // tirava indietro la visuale quando si partiva, in avanti quando ci si
    // fermava. AMNESIA_NET_CAMERA=legacy (su entrambi i PC) per i confronti.
    const cVector3f feet = body->GetFeetPosition();
    cVector3f offset(state.cameraX / 1000.0f, state.eyeHeight / 1000.0f, state.cameraZ / 1000.0f);
    float roll = state.roll / 1000.0f;
    // Q/E: per la propria visuale l'inclinazione calcolata qui sostituisce
    // quella dell'host, che arriva un RTT dopo e a scatti di pacchetto.
    if(localView && localLook && !(state.flags & (8|128))) {
        const float yaw = body->GetYaw(), hostYaw = state.yaw / 1000.0f;
        offset += cVector3f(std::cos(yaw), 0, -std::sin(yaw)) * player->GetHeadPosAdd(eLuxHeadPosAdd_Lean).x -
                  cVector3f(std::cos(hostYaw), 0, -std::sin(hostYaw)) * (state.leanMove / 1000.0f);
        roll += player->GetLeanRoll() - state.leanRoll / 1000.0f;
    }
    auto& history = localView ? mCameraFeet[0] : player == gpBase->mpPlayer2 ? mCameraFeet[1] : mCameraFeetExtra[player];
    if(!history.empty() && (history.back() - feet).Length() > 1.0f) history.clear();
    history.push_back(feet);
    while(history.size() > size_t(std::max(1, body->GetCameraSmoothPosNum()))) history.pop_front();
    cVector3f smoothed(0);
    for(const auto& f : history) smoothed += f;
    smoothed = smoothed / float(history.size());
    const cVector3f camera = LegacyCamera() ? feet + offset : smoothed + offset;
    player->GetCamera()->SetPosition(camera);
    if(localView && IsClientReplica()) ReportCamera(camera, smoothed, feet);
    player->GetCamera()->SetRoll(roll);
    player->GetCamera()->SetFOV(state.fov / 1000.0f);
    // The client keeps its own display ratio; reproduce only the scripted multiplier.
    const float displayAspect = gpBase->mpEngine->GetGraphics()->GetLowLevel()->GetScreenSizeFloat().x /
        gpBase->mpEngine->GetGraphics()->GetLowLevel()->GetScreenSizeFloat().y;
    player->GetCamera()->SetAspect(displayAspect * state.aspect / 1000.0f);
    player->SetLookSpeedMul(state.lookSpeed / 1000.0f);
    player->ApplyNetworkVitals(state.health / 100.0f, state.sanity / 100.0f, state.oil / 100.0f);
    player->SetTinderboxes(state.tinderboxes);
    player->SetActive((state.flags & 4) != 0);
    player->GetHelperLantern()->SetActive((state.flags & 2) != 0, false, false, false);
}
void cLuxNetwork::UpdateReplication(float timeStep) {
    cLuxMap* map = gpBase->mpMapHandler->GetCurrentMap();
    const auto now = std::chrono::steady_clock::now();
    if(!mSession->Connected()) {
        mSendingCheckpoint.bytes.clear(); mLastCheckpointEpoch = 0;
        mMapAnnounced = false; mHostMapFile.clear();
        mSnapshots.clear(); mReceivedSnapshot = false; mLastSnapshotAt = {};
        mHasClientLife = mHasHostLife = false; mClientDead = false;
        // Con più ospiti un posto libero non deve riaccendere la fisica mentre
        // un altro ospite carica: vale la barriera di tutti (WaitingForMap).
        if(map) map->GetWorld()->SetPhysicsSimulationEnabled(!IsClientReplica() && !WaitingForMap());
        return;
    }
    if(IsClientReplica()) {
        // Schermata di caricamento dell'host: prima del caricamento della
        // mappa (la richiesta parte prima che l'host carichi).
        online::LoadScreenInfo screen;
        while(mSession->ReadLoadScreen(screen)) {
            if(screen.kind == 1 && map) {
                gpBase->mpLoadScreenHandler->ShowNetworkScreen(screen.category, screen.entry, screen.image);
                mClientLoadScreen = true; mClientLoadScreenReleased = false; mClientLoadScreenAt = now;
                NetLog("[NET/MAP] Shared load screen shown entry=" + screen.entry + " image=" + screen.image);
            } else if(screen.kind == 2 && mClientLoadScreen) {
                mClientLoadScreenReleased = true;
                NetLog("[NET/MAP] Host closed the shared load screen");
            }
        }
        online::MapState state;
        if(mSession->ReadMap(state) && (state.epoch != mEpoch || !map)) {
            LoadReplicaMap(state);
            map = gpBase->mpMapHandler->GetCurrentMap();
        }
        if(!map) return;
        map->GetWorld()->SetPhysicsSimulationEnabled(false);
        // Consume transitions separately from interpolation. Even if death and
        // revival arrive in the same ENet poll, show a complete death fade.
        online::Snapshot life;
        if((!mClientDead || now - mClientDeathStart >= std::chrono::milliseconds(400)) && mSession->ReadLife(life)) {
            if(life.epoch == mEpoch) {
                const bool dead = (life.players[1].flags & 8) != 0;
                if(dead != mClientDead) {
                    mClientDead = dead;
                    if(dead) { mClientDeathStart = now; gpBase->mpEffectHandler->GetFade()->FadeOut(0.35f); }
                    else gpBase->mpEffectHandler->GetFade()->FadeIn(0.5f);
                    if(mSmokeSeconds) NetLog(dead ? "[NET/TEST] Authoritative death applied on client" : "[NET/TEST] Authoritative checkpoint revival applied on client");
                }
                mClientLife = life; mHasClientLife = true;
                {
                    if(!mReceivedSnapshot) {
                        NetLog("[NET/STATE] First authoritative player snapshot applied");
                        const auto& p = life.players[1]; mReplicaInitialFeet = cVector3f(p.x / 1000.0f, p.y / 1000.0f, p.z / 1000.0f);
                    }
                    online::Snapshot pose = life, latest;
                    if(mSession->ReadSnapshot(latest) && latest.epoch == mEpoch &&
                        latest.sequence - life.sequence != 0 && latest.sequence - life.sequence < 0x80000000u) pose = latest;
                    // A checkpoint is a discontinuity even within five metres.
                    mSnapshots.clear(); mSnapshots.push_back({pose, now});
                    mPrediction.Clear(); mVerticalPrediction.Clear(); mLocalInputButtons=0;
                    mReceivedSequence = pose.sequence; mReceivedSnapshot = true;
                }
            }
        }
        online::MediaState media;
        bool mediaIDsReady = false;
        auto batchStart = std::chrono::steady_clock::now();
        for(int count = 0; count < 128 && mSession->ReadMedia(media); ++count) {
            if(!mediaIDsReady) { EnsureMediaIDs(map->GetWorld(),mNextMediaID); mediaIDsReady = true; }
            const auto start = std::chrono::steady_clock::now();
            if(media.epoch == mEpoch) ApplyMedia(map, media);
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-start).count();
            if(us >= 2000) NetLog("[NET/PERF] Replica media kind=" + std::to_string(unsigned(media.kind)) + " item_us=" + std::to_string(us) + " file=" + media.file);
            if(std::chrono::steady_clock::now()-batchStart >= std::chrono::microseconds(750)) break;
        }
        online::Presentation event;
        batchStart = std::chrono::steady_clock::now();
        for(int count = 0; count < 128 && mSession->ReadPresentation(event); ++count) {
            const auto start = std::chrono::steady_clock::now();
            if(event.epoch == mEpoch && event.target != 1) ApplyPresentation(map, event);
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-start).count();
            if(us >= 2000) NetLog("[NET/PERF] Replica presentation kind=" + std::to_string(unsigned(event.kind)) + " item_us=" + std::to_string(us) + " asset=" + event.text[0]);
            if(std::chrono::steady_clock::now()-batchStart >= std::chrono::microseconds(750)) break;
        }
        online::EntityState entity;
        batchStart = std::chrono::steady_clock::now();
        for(int count = 0; count < 128 && mSession->ReadEntity(entity); ++count) {
            const auto start = std::chrono::steady_clock::now();
            if(entity.epoch == mEpoch) ApplyWorldEntity(map, entity);
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-start).count();
            if(us >= 2000) NetLog("[NET/PERF] Replica entity item_us=" + std::to_string(us) + " name=" + entity.name);
            if(std::chrono::steady_clock::now()-batchStart >= std::chrono::microseconds(750)) break;
        }
        if(!mSession->Connected()) return;
        UpdatePropMotion(map,timeStep);
        UpdateEnemyMotion(map,timeStep);
        if(!mBaselineApplied && mSession->IsWorldReady(mEpoch)) {
            // Remove map-authored audio/particles absent from the host's roster.
            cWorld* world = map->GetWorld();
            std::map<int, bool> soundIDs, particleIDs;
            for(const auto& pair : mReplicaMediaIDs) {
                if(pair.first.first == uint8_t(online::MediaKind::Sound)) soundIDs[pair.second] = true;
                if(pair.first.first == uint8_t(online::MediaKind::Particle)) particleIDs[pair.second] = true;
            }
            std::vector<cSoundEntity*> sounds; std::vector<cParticleSystem*> particles;
            auto soundsIt = world->GetSoundEntityIterator();
            while(soundsIt.HasNext()) { auto* sound = soundsIt.Next(); if(!soundIDs.count(sound->GetUniqueID())) sounds.push_back(sound); }
            auto particlesIt = world->GetParticleSystemIterator();
            while(particlesIt.HasNext()) { auto* ps = particlesIt.Next(); if(!particleIDs.count(ps->GetUniqueID())) particles.push_back(ps); }
            for(auto* sound : sounds) world->DestroySoundEntity(sound);
            for(auto* ps : particles) world->DestroyParticleSystem(ps);
            mMediaBaselineApplied = true;
            // OnStart may remove original map entities on the host. The client
            // does not run that script, so reconcile the complete host roster.
            std::map<int, bool> roster;
            for(const auto& pair : mReplicaIDs) roster[pair.second] = true;
            cLuxEntityIterator it = map->GetEntityIterator();
            while(it.HasNext()) {
                iLuxEntity* original = it.Next();
                if(original->GetEntityType() <= eLuxEntityType_Enemy && roster.find(original->GetID()) == roster.end()) map->DestroyEntity(original);
            }
            mBaselineApplied = true;
            NetLog("[NET/WORLD] Complete host entity baseline applied");
        }
        map->FlushNetworkDestruction();
        online::InventoryState inventory;
        online::JournalState journal;
        if(mSession->ReadJournal(journal) && journal.epoch == mEpoch &&
            (!mAppliedJournal || journal.revision != mAppliedJournalRevision) && gpBase->mpJournal->ApplyNetworkJournal(journal)) {
            if(!mAppliedJournal) NetLog("[NET/JOURNAL] Complete journal history applied");
            mAppliedJournal = true; mAppliedJournalRevision = journal.revision;
        }
        if(mSession->ReadInventory(inventory) && inventory.epoch == mEpoch && (!mAppliedInventory || inventory.revision != mAppliedInventoryRevision)) {
            gpBase->mpInventory->ApplyNetworkInventory(inventory);
            if(!mAppliedInventory) NetLog("[NET/INVENTORY] Shared host inventory applied");
            mAppliedInventory = true; mAppliedInventoryRevision = inventory.revision;
        }
        online::Snapshot snapshot;
        if(mSession->ReadSnapshot(snapshot) && (!mReceivedSnapshot ||
            (snapshot.sequence - mReceivedSequence != 0 && snapshot.sequence - mReceivedSequence < 0x80000000u))) {
            if(mLastSnapshotAt.time_since_epoch().count()) {
                const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - mLastSnapshotAt).count();
                mSnapshotGapTotalMs += gap; mSnapshotGapMaxMs = std::max(mSnapshotGapMaxMs,int64_t(gap)); ++mSnapshotGapSamples;
                if(gap > 250) NetLog("[NET/DIAG] Authoritative snapshot gap=" + std::to_string(gap) +
                    " ms epoch=" + std::to_string(mEpoch) + " rtt_ms=" + std::to_string(mSession->Ping()));
            }
            mLastSnapshotAt = now;
            if(snapshot.playerCount > 2) mSawManyPlayers = true;
            if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_ENEMY") && !mTestEnemyDamage &&
                (snapshot.players[0].health < 9900 || snapshot.players[1].health < 9900)) {
                mTestEnemyDamage = true; NetLog("[NET/TEST] Host enemy damage applied on client");
            }
            if(!mReceivedSnapshot) {
                NetLog("[NET/STATE] First authoritative player snapshot applied");
                const auto& p = snapshot.players[1]; mReplicaInitialFeet = cVector3f(p.x / 1000.0f, p.y / 1000.0f, p.z / 1000.0f);
            }
            if(!mReceivedSnapshot) { mHasSnapshotTimeline = false; mSnapshots.clear(); }
            mReceivedSequence = snapshot.sequence; mReceivedSnapshot = true;
            // Ogni snapshot è un tick dell'host: l'orario di arrivo meno il suo
            // tick dà l'origine della linea temporale. Si tiene la più precoce
            // (risale lentamente per la deriva degli orologi), così il jitter e
            // i pacchetti arrivati a gruppi non cambiano la velocità del compagno.
            const auto tick = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<double>(double(snapshot.sequence) * gpBase->mpEngine->GetStepSize()));
            const auto origin = now - tick;
            if(!mHasSnapshotTimeline || origin < mSnapshotTimeline || origin - mSnapshotTimeline > std::chrono::seconds(1)) mSnapshotTimeline = origin;
            else mSnapshotTimeline += (origin - mSnapshotTimeline) / 100;
            mHasSnapshotTimeline = true;
            mSnapshots.push_back({snapshot, now, mSnapshotTimeline + tick});
            if(mSnapshots.size() > 32) mSnapshots.pop_front();
        }
        if(mSnapshots.empty()) return;
        const auto renderTime = now - std::chrono::milliseconds(100);
        while(mSnapshots.size() > 2 && mSnapshots[1].timeline <= renderTime) mSnapshots.pop_front();
        online::Snapshot interpolated = mSnapshots.front().state;
        if(mSnapshots.size() > 1) {
            const auto& a = mSnapshots[0]; const auto& b = mSnapshots[1];
            float duration = std::chrono::duration<float>(b.timeline - a.timeline).count();
            float alpha = duration > 0 ? std::chrono::duration<float>(renderTime - a.timeline).count() / duration : 1;
            alpha = std::max(0.0f, std::min(1.0f, alpha));
            for(int i = 0; i < int(interpolated.playerCount); ++i) {
                const int k = b.state.IndexOf(interpolated.players[i].id);
                if(k < 0) continue;
                auto& p = interpolated.players[i]; const auto& q = b.state.players[k];
                // Teleports/checkpoints snap rather than crossing walls.
                const double dx = double(q.x) - p.x, dy = double(q.y) - p.y, dz = double(q.z) - p.z;
                if(dx*dx + dy*dy + dz*dz > 25000000.0) { p = q; continue; }
                p.x += int32_t((q.x - p.x) * alpha); p.y += int32_t((q.y - p.y) * alpha); p.z += int32_t((q.z - p.z) * alpha);
                float delta = (q.yaw - p.yaw) / 1000.0f;
                float yaw = p.yaw / 1000.0f + std::atan2(std::sin(delta), std::cos(delta)) * alpha;
                p.yaw = int16_t(std::atan2(std::sin(yaw), std::cos(yaw)) * 1000);
                p.pitch += int16_t((q.pitch - p.pitch) * alpha);
                p.health = q.health; p.sanity = q.sanity; p.oil = q.oil;
                p.eyeHeight += int16_t((q.eyeHeight - p.eyeHeight) * alpha);
                p.flags = q.flags; p.tinderboxes = q.tinderboxes;
                { const float from = p.roll / 1000.0f, delta = (q.roll - p.roll) / 1000.0f;
                  p.roll = int16_t((from + std::atan2(std::sin(delta), std::cos(delta)) * alpha) * 1000); }
                p.leanMove += int16_t((q.leanMove - p.leanMove) * alpha); p.leanRoll += int16_t((q.leanRoll - p.leanRoll) * alpha);
                p.fov += int16_t((q.fov - p.fov) * alpha); p.aspect += int16_t((q.aspect - p.aspect) * alpha); p.lookSpeed = q.lookSpeed;
                p.cameraX += int16_t((q.cameraX - p.cameraX) * alpha);
                p.cameraZ += int16_t((q.cameraZ - p.cameraZ) * alpha);
            }
        }
        // The local viewport stays P1 internally; network ownership is explicit.
        if(mHasClientLife) for(int i = 0; i < int(interpolated.playerCount); ++i) {
            const int k = mClientLife.IndexOf(interpolated.players[i].id);
            if(k < 0) continue;
            interpolated.players[i].flags = (interpolated.players[i].flags & ~12) | (mClientLife.players[k].flags & 12);
            if(mClientLife.players[k].flags & 8) interpolated.players[i].health = 0;
        }
        if(mClientDead) interpolated.players[1] = mClientLife.players[1];
        online::PlayerState local = mSnapshots.back().state.players[1];
        if(mClientDead) local = mClientLife.players[1];
        auto* body = gpBase->mpPlayer->GetCharacterBody();
        if(mBaselineApplied && mReceivedSnapshot && mAppliedInventory && mAppliedJournal &&
            mSession->IsWorldReady(mEpoch) && !mSession->IsWorldApplied(mEpoch)) {
            if(!mSession->SendWorldApplied(mEpoch)) { NetLog("[NET/MAP] Cannot confirm applied world; closing session"); mSession->Close(); return; }
            NetLog("[NET/MAP] Full replica world acknowledged epoch=" + std::to_string(mEpoch));
            if(!mArrivalSound.empty()) {
                // Con la schermata condivisa il suono (la porta) arriva alla
                // sua chiusura, come sull'host, e una volta sola.
                if(mClientLoadScreen) {
                    gpBase->mpLoadScreenHandler->SetGameScreenEndSound(mArrivalSound);
                    NetLog("[NET/MAP] Arrival sound kept for the end of the load screen: " + mArrivalSound);
                } else {
                    gpBase->mpHelpFuncs->PlayGuiSoundData(mArrivalSound, eSoundEntryType_Gui);
                    NetLog("[NET/MAP] Arrival sound played: " + mArrivalSound);
                }
                mArrivalSound.clear();
            }
        }
        mClientSharedIntro = mSession->IsWorldApplied(mEpoch) && (local.flags & 64) != 0;
        if(mClientSharedIntro) { mPrediction.Clear(); mVerticalPrediction.Clear(); mLocalInputButtons=0; }
        // La capsula dell'ultimo snapshot (in piedi o accovacciata) prima della
        // previsione, non un fotogramma dopo in ApplyReplica.
        if(body) body->SetActiveSize((local.flags & 1) ? 1 : 0);
        if(body && mBaselineApplied && !mClientSharedIntro) {
            const auto predictionStart = std::chrono::steady_clock::now();
            online::PredictionCollisionCache collisionCache;
            auto collide = [&](online::PredictedPosition from, online::PredictedPosition to) {
                auto query = [&](float x,float z) {
                    return online::StepBlocked(local.y/1000.0f,body->GetMaxStepSize(),local.grounded && !mVerticalPrediction.Pending(),[&](float feet) {
                        cVector3f push;
                        map->GetPhysicsWorld()->CheckShapeWorldCollision(&push,body->GetCurrentShape(),cMath::MatrixTranslate(cVector3f(x,feet+body->GetCurrentShape()->GetSize().y/2,z)),body->GetCurrentBody(),false,true,NULL,true,0,eFlagBit_All,false,body->GetIgnoreBody(),body->GetIgnoreBodies());
                        return online::PredictionContact{push.x,push.y,push.z};
                    });
                };
                // Native-sized steps remain reachable; walls still slide.
                online::PredictedPosition result = from;
                if(to.x != from.x && !collisionCache.Blocked(to.x,from.z,query)) result.x = to.x;
                if(to.z != from.z && !collisionCache.Blocked(result.x,to.z,query)) result.z = to.z;
                return result;
            };
            // Previsione con il corpo del motore (come sull'host); il modello
            // cinematico resta per i confronti (AMNESIA_NET_PREDICTION=kinematic).
            auto* moveState = static_cast<cLuxMoveState_Normal*>(gpBase->mpPlayer->GetMoveStateData(eLuxMoveState_Normal));
            const float gravityY = body->GetCustomGravityActive() ? body->GetCustomGravity().y : map->GetPhysicsWorld()->GetGravity().y;
            NativeStepper stepper(body, gravityY, moveState ? moveState->GetMaxJumpCount() : 0, map->GetPhysicsWorld());
            if(moveState) moveState->GetCrouchSpeedMuls(stepper.crouchMul[0], stepper.crouchMul[1], stepper.crouchMul[2]);
            const auto predicted = KinematicPrediction() ?
                mPrediction.ReconcileSmoothed(local,mSnapshots.back().state.acknowledgedInput,mSnapshots.back().state.sequence,timeStep,collide) :
                mPrediction.ReconcileSmoothedWith(local,mSnapshots.back().state.acknowledgedInput,mSnapshots.back().state.sequence,timeStep,stepper,collide);
            { float error = 0; if(mPrediction.TakePoseCorrection(error)) ReportPrediction(error); }
            const auto predictionUs = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-predictionStart).count();
            if(predictionUs >= 5000) NetLog("[NET/PERF] Replica prediction item_us=" + std::to_string(predictionUs) +
                " collision_queries=" + std::to_string(collisionCache.Queries()) + " reused=" + std::to_string(collisionCache.Hits()));
            if(std::isfinite(predicted.y)) {
                // Altezza dal corpo del motore: salto, gradini, cadute e pendii
                // come sull'host, senza la stima separata (che in salto
                // tornava all'altezza dell'host, indietro di un RTT).
                local.x = int32_t(predicted.x*1000); local.z = int32_t(predicted.z*1000);
                local.y = int32_t(std::lround(predicted.y*1000));
                mVerticalPrediction.Clear();
            } else {
            float groundHeight=local.y/1000.0f;
            if(local.grounded && !mVerticalPrediction.Pending() &&
               (std::fabs(predicted.x-local.x/1000.0f)+std::fabs(predicted.z-local.z/1000.0f)>.001f)) {
                groundHeight=online::StepSupport(groundHeight,body->GetMaxStepSize(),[&](float feet) {
                    cVector3f push;
                    map->GetPhysicsWorld()->CheckShapeWorldCollision(&push,body->GetCurrentShape(),cMath::MatrixTranslate(cVector3f(predicted.x,feet+body->GetCurrentShape()->GetSize().y/2,predicted.z)),body->GetCurrentBody(),false,true,NULL,true,0,eFlagBit_All,false,body->GetIgnoreBody(),body->GetIgnoreBodies());
                    return online::PredictionContact{push.x,push.y,push.z};
                });
            }
            local.x = int32_t(predicted.x*1000); local.z = int32_t(predicted.z*1000);
            const float poseAge=std::chrono::duration<float>(now-mSnapshots.back().received).count();
            const float y=mVerticalPrediction.Update(local,mSnapshots.back().state.acknowledgedInput,mSnapshots.back().state.sequence,timeStep,poseAge,[&](float from,float to) {
                const float distance=std::fabs(to-from);
                if(distance<.00001f) return to;
                if(distance>1.28f) return from;
                // Sweep in small increments so a predicted rise cannot cross a
                // low ceiling and a predicted landing cannot cross the floor.
                const int steps=std::min(32,std::max(1,int(std::ceil(std::fabs(to-from)/.04f))));
                float safe=from;
                for(int i=1;i<=steps;++i) {
                    const float candidate=from+(to-from)*i/steps; cVector3f push;
                    const cVector3f center(local.x/1000.0f,candidate+body->GetCurrentShape()->GetSize().y/2,local.z/1000.0f);
                    const bool blocked=map->GetPhysicsWorld()->CheckShapeWorldCollision(&push,body->GetCurrentShape(),cMath::MatrixTranslate(center),body->GetCurrentBody(),false,true,NULL,true,0,eFlagBit_All,false,body->GetIgnoreBody(),body->GetIgnoreBodies());
                    if(blocked && ((to>from && push.y<-.001f) || (to<from && push.y>.001f && (!local.grounded || mVerticalPrediction.Pending())))) break;
                    safe=candidate;
                }
                return safe;
            },groundHeight);
            local.y=int32_t(y*1000);
            }
            if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_PREDICTION") && !mPredictionSmoothTestObserved && mPrediction.CorrectionDistance() > 0.002f) {
                mPredictionSmoothTestObserved = true; NetLog("[NET/TEST] Small authoritative movement correction smoothed with collision checks");
            }
            if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_PREDICTION") && !mPredictionTestObserved && mPrediction.Pending() &&
                (std::abs(local.x-mSnapshots.back().state.players[1].x) + std::abs(local.z-mSnapshots.back().state.players[1].z) > 5)) {
                mPredictionTestObserved = true; NetLog("[NET/TEST] Local movement prediction applied before host acknowledgement with world collision checks");
            }
        }
        // Visuale del giocatore locale: altezza degli occhi, scostamenti della
        // testa, rotazione, FOV e proporzioni dalla timeline interpolata, come
        // per il compagno. Dall'ultimo pacchetto arrivavano a scatti (un
        // fotogramma fermo, poi un salto doppio): accovacciarsi, oscillazione
        // dei passi, dissolvenze del FOV degli script. Il lean resta locale
        // (la sua parte dell'host si toglie con valori dello stesso istante).
        if(!mClientDead) {
            const auto& view = interpolated.players[1];
            local.eyeHeight = view.eyeHeight; local.cameraX = view.cameraX; local.cameraZ = view.cameraZ;
            local.roll = view.roll; local.leanMove = view.leanMove; local.leanRoll = view.leanRoll;
            local.fov = view.fov; local.aspect = view.aspect;
            // LookAt degli script, visuale bloccata o guidata da un oggetto:
            // anche gli angoli seguono la timeline invece del pacchetto grezzo.
            if(!(local.flags & 4) || (local.flags & 48)) { local.yaw = view.yaw; local.pitch = view.pitch; }
            // Durante un LookAt la previsione del movimento è spenta: la
            // posizione interpolata evita gli stessi scatti.
            if((local.flags & 16) && (local.flags & 4) && !(local.flags & (8|32|128))) { local.x = view.x; local.y = view.y; local.z = view.z; }
        }
        if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_MEDIA") && !mTestLanternDisabled) {
            // Reproduce stale local save permissions. Only the host may veto use.
            gpBase->mpPlayer->GetHelperLantern()->SetDisabled(true);
            gpBase->mpPlayer2->GetHelperLantern()->SetDisabled(true);
            mTestLanternDisabled = true;
            NetLog("[NET/TEST] Injected stale local lantern permissions on client");
        }
        ApplyReplica(gpBase->mpPlayer, local, true);
        DiagnoseLocalReplica(local, now);
        if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_SNAPSHOT_BLACKOUT") && !mTestSnapshotBackupLogged &&
            mSession->SnapshotBackupsReceived() >= 15) {
            mTestSnapshotBackupLogged = true;
            NetLog("[NET/TEST] Reliable snapshot backups applied without life reset");
        }
        ApplyReplica(gpBase->mpPlayer2, interpolated.players[0], false);
        UpdateExtraAvatars(map, interpolated);
        if(mClientSharedIntro) {
            // The original intro belongs to Daniel's camera. Keep the remote
            // player's body separate, but share the scripted view until wake-up.
            auto* camera = gpBase->mpPlayer->GetCamera();
            auto* original = gpBase->mpPlayer2->GetCamera();
            camera->SetPosition(original->GetPosition()); camera->SetYaw(original->GetYaw()); camera->SetPitch(original->GetPitch());
            camera->SetRoll(original->GetRoll()); camera->SetFOV(original->GetFOV()); camera->SetAspect(original->GetAspect());
            if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_CAMPAIGN_START") && !mIntroCameraTestObserved) {
                mIntroCameraTestObserved = true; NetLog("[NET/TEST] Client shares original intro camera with host; companion avatars suppressed");
            }
        }
        if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_MEDIA")) {
            const float elapsed = std::chrono::duration<float>(now - mSmokeStart).count();
            if(!mTestLanternRequested && elapsed > 5 && mBaselineApplied && mAppliedInventory &&
                gpBase->mpInventory->GetItem("online_lantern_fixture") && gpBase->mpPlayer->GetLampOil() > 20 &&
                gpBase->mpPlayer->GetLampOil() < 50) {
                SendLocalAction(online::PlayerAction::Lantern, true);
                SendLocalAction(online::PlayerAction::Lantern, false);
                mTestLanternRequested = true;
            }
            auto lit = [](cLuxPlayer* player) {
                auto* lantern = player->GetHelperLantern(); auto* light = lantern->GetLight();
                return lantern->IsActive() && light && light->GetDiffuseColor().r > 0.01f;
            };
            if(!mTestLanternRemoteLogged && lit(gpBase->mpPlayer2)) {
                mTestLanternRemoteLogged = true; NetLog("[NET/TEST] Remote host lantern emits light on client");
            }
            if(!mTestLanternLocalLogged && lit(gpBase->mpPlayer) && lit(gpBase->mpPlayer2) &&
                gpBase->mpPlayer2->GetLampOil() - gpBase->mpPlayer->GetLampOil() > 10) {
                mTestLanternLocalLogged = true; NetLog("[NET/TEST] Both lanterns emit light with independent oil on client");
            }
            auto* hands = gpBase->mpPlayer->GetHands();
            auto* held = hands ? hands->GetCurrentHandObject() : NULL;
            auto* handMesh = hands ? hands->GetHandsEntity() : NULL;
            if(!mTestLanternHandsLogged && mClientMoved && lit(gpBase->mpPlayer) && handMesh && held &&
                held->GetName() == "lantern" && held->GetMeshEntity() && held->GetMeshEntity()->IsActive() &&
                (handMesh->GetWorldPosition() - gpBase->mpPlayer->GetCamera()->GetPosition()).Length() < 0.25f) {
                mTestLanternHandsLogged = true;
                NetLog("[NET/TEST] Client held lantern follows moving camera with stale local permissions");
            }
            if(!mTestLanternIndependentLogged && mTestLanternLocalLogged && elapsed > 12 && elapsed < 18 &&
                !gpBase->mpPlayer2->GetHelperLantern()->IsActive() && lit(gpBase->mpPlayer)) {
                mTestLanternIndependentLogged = true; NetLog("[NET/TEST] Independent lantern toggles applied on client");
            }
            if(!mTestLanternAudioBaseline && mEpoch == 2 && mBaselineApplied && elapsed > 11 &&
                mTestLanternOnSounds == 1 && mTestLanternOffSounds == 0) {
                mTestLanternAudioBaseline = true;
                NetLog("[NET/TEST] Lantern save/load baseline and repeated snapshots stayed silent");
            }
            if(!mTestLanternOffRequested && mTestLanternAudioBaseline && mTestLanternIndependentLogged) {
                SendLocalAction(online::PlayerAction::Lantern, true); SendLocalAction(online::PlayerAction::Lantern, false);
                mTestLanternOffRequested = true;
            }
            if(mTestLanternOffRequested && !mTestLanternOnRequested && !lit(gpBase->mpPlayer) && mTestLanternOffSounds == 1) {
                SendLocalAction(online::PlayerAction::Lantern, true); SendLocalAction(online::PlayerAction::Lantern, false);
                mTestLanternOnRequested = true;
            }
            if(!mTestLanternAudioToggles && mTestLanternOnRequested && lit(gpBase->mpPlayer) &&
                mTestLanternOnSounds == 2 && mTestLanternOffSounds == 1) {
                mTestLanternAudioToggles = true;
                NetLog("[NET/TEST] Client lantern on/off/on produced exactly one audible event per toggle");
            }
            if(!mTestLanternEmptyRequested && mTestLanternAudioToggles && elapsed > 43 &&
                gpBase->mpPlayer->GetLampOil() == 0 && !lit(gpBase->mpPlayer) && mTestLanternOffSounds == 2) {
                SendLocalAction(online::PlayerAction::Lantern, true); SendLocalAction(online::PlayerAction::Lantern, false);
                mTestLanternEmptyRequested = true;
            }
            if(!mTestLanternAudioCounts && mTestLanternEmptyRequested && elapsed > 50 &&
                mTestLanternOnSounds == 2 && mTestLanternOffSounds == 3 && !lit(gpBase->mpPlayer)) {
                mTestLanternAudioCounts = true;
                NetLog("[NET/TEST] Lantern audio one-shot counts verified on=2 off=3 including depletion and empty attempt");
            }
        }
        if(mSmokeSeconds && !mClientMoved && gpBase->mpPlayer->GetCharacterBody()) {
            cVector3f delta = gpBase->mpPlayer->GetCharacterBody()->GetFeetPosition() - mReplicaInitialFeet;
            if(delta.x*delta.x + delta.z*delta.z > 0.01f) { mClientMoved = true; NetLog("[NET/TEST] Client camera/body moved from authoritative snapshots"); }
        }
        return;
    }
    if(!map || !gpBase->mpPlayer->GetCharacterBody()) return;
    if(!mMapAnnounced || mHostMapFile != map->GetFileName()) {
        online::MapState state; state.epoch = ++mEpoch; state.file = map->GetFileName();
        std::replace(state.file.begin(), state.file.end(), '\\', '/');
        state.fingerprint = MapFingerprint(state.file);
        if(!mSession->SendMap(state)) {
            NetLog("[NET/MAP] Cannot announce map file=" + state.file + " fingerprint=" + std::to_string(state.fingerprint) + "; closing session");
            mSession->Close(); return;
        }
        mHostMapFile = map->GetFileName(); mMapAnnounced = true; mMapWaitStart = now;
        // The client cannot send input for the new epoch until its baseline is
        // applied. Start the input lease again after the first new input.
        mInputLeaseSeen = mInputLeasePaused = false;
        mSendingCheckpoint.bytes.clear(); mLastCheckpointEpoch = 0;
        mEntityBytes.clear(); mEntityStates.clear(); mEntityMotionAt.clear(); mEntityMotionSettled.clear(); mEntitySentAt.clear();
        mBaselineSent = false;
        mHasHostLife = false; mSnapshotAccumulator = mSnapshotBackupAccumulator = mWorldReplicationAccumulator = 0;
        mHasLookSequence = false;
        mInventoryBytes.clear();
        mJournalBytes.clear();
        mLightBytes.clear();
        mMediaBytes.clear(); mMediaStates.clear();
        for(auto& bytes : mGlobalAudioBytes) bytes.clear();
        for(auto& bytes : mFogBytes) bytes.clear();
        NetLog("[NET/MAP] Announced epoch=" + std::to_string(mEpoch) + " file=" + state.file);
    }
    map->GetWorld()->SetPhysicsSimulationEnabled(!WaitingForMap());
    // Native scripts/physics wait for application of the full client world.
    // Replication must continue between MapReady and WorldApplied, otherwise
    // the baseline needed to release that barrier would never be sent.
    // Session owns the bounded loading timeout and retains its host listener on recovery.
    if(mRecovering || mInputLeasePaused || !mSession->IsMapReady(mEpoch)) return;
    if(!gpBase->mpPlayer2 || !gpBase->mpPlayer2->GetCharacterBody()) return;
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_MEDIA")) UpdateMediaTest(map, std::chrono::duration<float>(now - mSmokeStart).count());
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_ENEMY")) {
        if(!mTestEnemySpawned) {
            cLuxPlayer* player = gpBase->mpPlayer2;
            cVector3f position = player->GetCharacterBody()->GetFeetPosition() + player->GetCamera()->GetForward() * 3.0f;
            map->CreateEntity("online_test_grunt", "entities/enemy/servant_grunt/servant_grunt.ent", cMath::MatrixTranslate(position), cVector3f(1));
            iLuxEntity* entity = map->GetEntityByName("online_test_grunt");
            if(entity && entity->GetEntityType() == eLuxEntityType_Enemy) {
                iLuxEnemy* enemy = static_cast<iLuxEnemy*>(entity);
                enemy->SetActive(true); enemy->ChangeState(eLuxEnemyState_Wait); enemy->SetDisabled(true);
                if(!enemy->TestCoopVisibility()) { NetLog("[NET/TEST] Enemy visibility probe FAILED"); mSession->Close(); return; }
                NetLog("[NET/TEST] Enemy occlusion and switching between both players verified");
                mTestEnemyInitialPosition = enemy->GetCharacterBody()->GetPosition(); mTestEnemySpawned = true;
                NetLog("[NET/TEST] Spawned authoritative enemy fixture");
            } else { NetLog("[NET/TEST] Enemy fixture creation FAILED"); mSession->Close(); return; }
        }
        iLuxEntity* entity = map->GetEntityByName("online_test_grunt");
        if(entity && entity->GetEntityType() == eLuxEntityType_Enemy) {
            iLuxEnemy* enemy = static_cast<iLuxEnemy*>(entity);
            if(!mTestEnemyHunting && now - mSmokeStart > std::chrono::seconds(30)) {
                enemy->SetDisabled(false); enemy->ShowPlayerPosition(); enemy->ChangeState(eLuxEnemyState_Hunt); mTestEnemyHunting = true;
            }
            cVector3f delta = enemy->GetCharacterBody()->GetPosition() - mTestEnemyInitialPosition;
            if(!mTestEnemyMoved && delta.x*delta.x + delta.z*delta.z > 0.01f) {
                mTestEnemyMoved = true; NetLog("[NET/TEST] Host enemy moved under authoritative AI");
            }
            if(!mTestEnemyDamage && (gpBase->mpPlayer->GetHealth() < 99 || gpBase->mpPlayer2->GetHealth() < 99)) {
                mTestEnemyDamage = true; NetLog("[NET/TEST] Host enemy caused player damage");
            }
        }
    }
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_PICKUP") && !mTestPickupSpawned) {
        cLuxPlayer* player = gpBase->mpPlayer2;
        cVector3f position = player->GetCamera()->GetPosition() + player->GetCamera()->GetForward() * 1.2f;
        map->CreateEntity("online_test_tinderbox", "entities/item/tinderbox/tinderbox.ent", cMath::MatrixTranslate(position), cVector3f(1));
        iLuxEntity* fixture = map->GetEntityByName("online_test_tinderbox");
        if(fixture && fixture->GetEntityType() == eLuxEntityType_Prop) {
            iLuxProp* prop = static_cast<iLuxProp*>(fixture);
            for(int i = 0; i < prop->GetBodyNum(); ++i) { prop->GetBody(i)->SetMass(0); }
            mTestInitialTinderboxes = player->GetTinderboxes(); mTestPickupSpawned = true;
            player->SetHealth(50);
            gpBase->mpInventory->AddItem("online_test_potion", eLuxItemType_Health, "Health", "potion_health.tga", 25, "", "");
            gpBase->mpInventory->AddItem("online_test_potion", eLuxItemType_Health, "Health", "potion_health.tga", 25, "", "");
            NetLog("[NET/TEST] Spawned remote pickup fixture");
            gpBase->mpMessageHandler->SetMessage(L"Online story relay test", 0.5f, 0);
        }
    }
    if(mTestPickupSpawned && !mTestPickupFinished && !map->GetEntityByName("online_test_tinderbox")) {
        mTestPickupFinished = true;
        NetLog(gpBase->mpPlayer2->GetTinderboxes() == mTestInitialTinderboxes + 1 ?
            "[NET/TEST] Host validated remote pickup; exactly one tinderbox awarded" : "[NET/TEST] Remote pickup resource count FAILED");
    }
    if(mTestPickupSpawned && !mTestPotionUsed) {
        cLuxInventory_Item* potion = gpBase->mpInventory->GetItem("online_test_potion");
        if(potion && potion->GetCount() == 1 && gpBase->mpPlayer2->GetHealth() >= 74) {
            mTestPotionUsed = true; NetLog("[NET/TEST] Host validated remote inventory use; one potion consumed");
        }
    }
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_CAMPAIGN") && mTestPotionUsed && mTestPickupFinished && mObservedRemoteMovement) {
        float elapsed = std::chrono::duration<float>(now - mSmokeStart).count();
        if(!mTestSaveLoaded && elapsed > 8 &&
            (!TestFlag("AMNESIA_NET_TEST_MEDIA") || mTestLanternLocalLogged)) {
            mTestSaveLoaded = true;
            const int tinderboxes = gpBase->mpPlayer2->GetTinderboxes();
            const bool loaded = gpBase->mpSaveHandler->AutoSave() && gpBase->mpSaveHandler->AutoLoad(false);
            NetLog(loaded && gpBase->mpPlayer2 && gpBase->mpPlayer2->GetTinderboxes() == tinderboxes ?
                "[NET/TEST] Host save/load retained remote player state" : "[NET/TEST] Host save/load FAILED");
            return; // old world/players may have been destroyed
        }
        if(mTestSaveLoaded && !mTestTransitionStarted && mBaselineSent && elapsed > 18) {
            mTestTransitionStarted = true;
            gpBase->mpMapHandler->ChangeMap("01_old_archives.map", "PlayerStartArea_1", "", "");
            NetLog("[NET/TEST] Requested authoritative campaign level transition");
        }
        if(mTestTransitionStarted && mEpoch >= 3 && mBaselineSent && !mTestDeathStarted && elapsed > 25) {
            mTestDeathStarted = true;
            gpBase->mpPlayer2->SetHealth(0);
            NetLog("[NET/TEST] Triggered authoritative shared death");
            mTestDeathObserved = gpBase->mpPlayer->IsDead() && gpBase->mpPlayer2->IsDead();
            NetLog("[NET/TEST] Death health host=" + std::to_string(gpBase->mpPlayer->GetHealth()) + " remote=" + std::to_string(gpBase->mpPlayer2->GetHealth()));
        }
        if(mTestDeathObserved && !mTestRevived && !gpBase->mpPlayer->IsDead() && !gpBase->mpPlayer2->IsDead()) {
            mTestRevived = true;
            NetLog("[NET/TEST] Both players revived at host checkpoint");
        }
    }
    mSnapshotAccumulator += timeStep; mSnapshotBackupAccumulator += timeStep; mWorldReplicationAccumulator += timeStep;
    online::Snapshot snapshot; snapshot.epoch = mEpoch; snapshot.sequence = ++mSnapshotSequence;
    snapshot.acknowledgedInput = mHasLookSequence ? mAppliedLookSequence : 0;
    // players[0] l'host, players[1] questo ospite, poi gli altri ospiti con un
    // corpo nel mondo (anche durante la ripresa di un collegamento).
    cLuxPlayer* players[online::MaxPlayers] = {gpBase->mpPlayer, gpBase->mpPlayer2};
    snapshot.players[0].id = online::HostPlayerId; snapshot.players[1].id = BoundPlayerId(); snapshot.playerCount = 2;
    for(size_t j = 0; j < mLinks.size() && snapshot.playerCount < online::MaxPlayers; ++j) {
        if(j == mBound) continue;
        cLuxPlayer* other = mLinks[j].mLinkPlayer;
        if(!other || !other->GetCharacterBody() || !mLinks[j].mEverConnected) continue;
        players[snapshot.playerCount] = other; snapshot.players[snapshot.playerCount].id = uint8_t(online::HostPlayerId + 1 + j); ++snapshot.playerCount;
    }
    for(int i = 0; i < int(snapshot.playerCount); ++i) {
        auto& p = snapshot.players[i]; cLuxPlayer* player = players[i];
        cVector3f feet = player->GetCharacterBody()->GetFeetPosition();
        p.x = int32_t(feet.x * 1000); p.y = int32_t(feet.y * 1000); p.z = int32_t(feet.z * 1000);
        float yaw = player->GetCamera()->GetYaw(); p.yaw = int16_t(std::atan2(std::sin(yaw), std::cos(yaw)) * 1000);
        p.pitch = int16_t(std::max(-1.571f, std::min(1.571f, player->GetCamera()->GetPitch())) * 1000);
        p.health = uint16_t(std::max(0.0f, std::min(100.0f, player->GetHealth())) * 100);
        p.sanity = uint16_t(std::max(0.0f, std::min(100.0f, player->GetSanity())) * 100);
        p.oil = uint16_t(std::max(0.0f, std::min(100.0f, player->GetLampOil())) * 100);
        cCamera* camera = player->GetCamera();
        // Testa senza il ritardo della media della telecamera (vedi ApplyReplica).
        const cVector3f head = camera->GetPosition() - (LegacyCamera() ? cVector3f(0) : player->GetCharacterBody()->GetCameraSmoothLag());
        p.eyeHeight = int16_t(std::max(-5.0f, std::min(5.0f, head.y - feet.y)) * 1000);
        const float roll = camera->GetRoll();
        p.roll = int16_t(std::atan2(std::sin(roll), std::cos(roll)) * 1000);
        p.cameraX = int16_t(std::max(-5.0f, std::min(5.0f, head.x - feet.x)) * 1000);
        p.cameraZ = int16_t(std::max(-5.0f, std::min(5.0f, head.z - feet.z)) * 1000);
        p.fov = uint16_t(std::max(0.01f, std::min(3.142f, camera->GetFOV())) * 1000);
        const cVector2f screen = gpBase->mpEngine->GetGraphics()->GetLowLevel()->GetScreenSizeFloat();
        p.aspect = uint16_t(std::max(0.01f, std::min(20.0f, camera->GetAspect() / (screen.x / screen.y))) * 1000);
        p.lookSpeed = uint16_t(std::max(0.0f, std::min(10.0f, player->GetLookSpeedMul())) * 1000);
        p.tinderboxes = uint16_t(std::max(0, std::min(65535, player->GetTinderboxes())));
        auto* body = player->GetCharacterBody();
        auto fixedSpeed = [](float value) { return uint16_t(std::max(0.0f,std::min(65.0f,value))*1000); };
        p.forwardSpeed = int16_t(std::max(-32.0f,std::min(32.0f,body->GetMoveSpeed(eCharDir_Forward)))*1000);
        p.sideSpeed = int16_t(std::max(-32.0f,std::min(32.0f,body->GetMoveSpeed(eCharDir_Right)))*1000);
        p.forwardMax = fixedSpeed(body->GetMaxPositiveMoveSpeed(eCharDir_Forward)); p.sideMax = fixedSpeed(body->GetMaxPositiveMoveSpeed(eCharDir_Right));
        p.backwardMax = fixedSpeed(std::fabs(body->GetMaxNegativeMoveSpeed(eCharDir_Forward)));
        p.acceleration = fixedSpeed(body->GetMoveAcc(eCharDir_Forward)); p.deceleration = fixedSpeed(body->GetMoveDeacc(eCharDir_Forward));
        auto signedSpeed=[](float value){return int16_t(std::max(-32.0f,std::min(32.0f,value))*1000);};
        p.verticalSpeed=signedSpeed(body->GetForceVelocity().y);
        cVector3f gravity=body->GetCustomGravityActive()?body->GetCustomGravity():map->GetPhysicsWorld()->GetGravity();
        auto* move=static_cast<cLuxMoveState_Normal*>(player->GetMoveStateData(eLuxMoveState_Normal));
        p.verticalAcceleration=signedSpeed(body->GravityIsActive()?gravity.y*move->GetJumpGravityMultiplier():0);
        p.grounded=body->IsOnGround()?1:0;
        float runForward = 1, runBackward = 1, runSide = 1;
        move->GetRunMaxSpeedRatios(runForward, runBackward, runSide);
        auto ratio = [](float r) { return uint16_t(std::max(100.0f, std::min(10000.0f, r * 1000))); };
        p.runForward = ratio(runForward); p.runBackward = ratio(runBackward); p.runSide = ratio(runSide);
        p.moveFlags = move->IsRunning() ? 1 : 0;
        p.leanMove = int16_t(std::max(-2.0f, std::min(2.0f, player->GetHeadPosAdd(eLuxHeadPosAdd_Lean).x)) * 1000);
        p.leanRoll = int16_t(std::max(-3.142f, std::min(3.142f, player->GetLeanRoll())) * 1000);
        if(player->GetCurrentMoveState()==eLuxMoveState_Normal && player->GetCurrentState()==eLuxPlayerState_Normal &&
            !player->GetJumpDisabled() && !player->GetInsanityCollapse()->IsActive())
            p.jumpSpeed=fixedSpeed(move->GetJumpStartForce()*player->GetScriptJumpForceMul()*
                player->GetDefaultMass()/std::max(.001f,body->GetMass())*gpBase->mpEngine->GetStepSize());
        p.flags = (player->GetCharacterBody()->GetActiveSize() == 1 ? 1 : 0) |
            (player->GetHelperLantern()->IsActive() ? 2 : 0) | (player->IsActive() ? 4 : 0) | (player->IsDead() ? 8 : 0) |
            (player->GetHelperLookAt()->IsActive() || player->GetLookSpeedMul() <= 0 ? 16 : 0) |
            (player->NetworkObjectControlsLook() ? 32 : 0) |
            // Scala a pioli o arrampicata su un bordo: niente previsione.
            (player->GetCurrentState() == eLuxPlayerState_Ladder || player->GetCurrentMoveState() != eLuxMoveState_Normal ? 128 : 0);
    }
    if(map->GetName() == "00_rainy_hall") {
        const auto* intro = map->GetVar("IntroSequenceState");
        const auto* wake = map->GetVar("BlackoutStep");
        const bool sharedIntro = intro->msVal.empty() ? !gpBase->mpPlayer->IsActive() : cString::ToInt(wake->msVal.c_str(),0) < 18;
        if(sharedIntro) snapshot.players[1].flags |= 64;
    }
    // Vita, morte e lanterna di qualunque giocatore, o un giocatore entrato o uscito.
    auto flagsChanged = [&](uint8_t mask) {
        if(!mHasHostLife || snapshot.playerCount != mHostLife.playerCount) return true;
        for(int i = 0; i < int(snapshot.playerCount); ++i) {
            const int k = mHostLife.IndexOf(snapshot.players[i].id);
            if(k < 0 || ((snapshot.players[i].flags ^ mHostLife.players[k].flags) & mask)) return true;
        }
        return false;
    };
    if(flagsChanged(12)) {
        if(!mSession->SendLife(snapshot)) { NetLog("[NET/STATE] Cannot send life transition; closing session"); mSession->Close(); return; }
    }
    // Keep fallback intervals short without increasing world/media scan frequency.
    if(!mHasHostLife || mSnapshotBackupAccumulator >= 0.1f || flagsChanged(2)) {
        if(!mSession->SendSnapshotBackup(snapshot)) { NetLog("[NET/STATE] Cannot send pose backup; closing session"); mSession->Close(); return; }
        mSnapshotBackupAccumulator = 0;
    }
    mHostLife = snapshot; mHasHostLife = true;
    if(mSnapshotAccumulator >= 1.0f / 60.0f) {
        mSnapshotAccumulator = std::fmod(mSnapshotAccumulator, 1.0f / 60.0f);
        // QA fault injection suppresses only ordinary poses, retaining reliable data.
        const float testElapsed = mSmokeSeconds ? std::chrono::duration<float>(now - mSmokeStart).count() : 0;
        const bool blackout = mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_SNAPSHOT_BLACKOUT") && testElapsed >= 5 && testElapsed < 8;
        if(blackout && !mTestSnapshotBackupLogged) {
            mTestSnapshotBackupLogged = true; NetLog("[NET/TEST] Ordinary snapshots suppressed for three seconds");
        }
        const bool snapshotSent = !blackout && mSession->SendSnapshot(snapshot);
        const bool dead = (snapshot.players[1].flags & 8) != 0;
        if(mSmokeSeconds && snapshotSent && (!mTestHasLifeSnapshot || mTestLastSentDead != dead)) {
            mTestHasLifeSnapshot = true; mTestLastSentDead = dead;
            NetLog("[NET/TEST] Sent remote life snapshot dead=" + std::to_string(dead ? 1 : 0) + " sequence=" + std::to_string(snapshot.sequence));
        }
    }
    // I suoni dei giocatori partono a ogni tick, non al turno a 20 Hz.
    while(!mPendingPlayerSounds.empty() && mSession->IsWorldApplied(mEpoch)) {
        auto event = mPendingPlayerSounds.front(); event.epoch = mEpoch;
        if(!mSession->SendPresentation(event)) break;
        mPendingPlayerSounds.pop_front();
    }
    while(mPendingPlayerSounds.size() > 32) mPendingPlayerSounds.pop_front();
    if(mWorldReplicationAccumulator < 1.0f / 20.0f && !mReplicateNow) return;
    mReplicateNow = false;
    mWorldReplicationAccumulator = std::fmod(mWorldReplicationAccumulator, 1.0f / 20.0f);
    const bool mediaReady = ReplicateMedia(map);
    if(!mSession->Connected()) return;
    if(mediaReady) ReplicateWorld(map);
    ReplicateLights(map);
    for(unsigned count = 0; count < 64 && !mPendingPresentation.empty(); ++count) {
        auto event = mPendingPresentation.front(); event.epoch = mEpoch;
        if(!mSession->SendPresentation(event)) break;
        mPendingPresentation.pop_front();
    }
    online::InventoryState inventory = gpBase->mpInventory->CaptureNetworkInventory(mEpoch);
    auto journal = gpBase->mpJournal->CaptureNetworkJournal(mEpoch);
    auto journalBytes = online::EncodeJournal(journal);
    const bool journalUnsendable = journalBytes.empty();
    if(!journalBytes.empty() && journalBytes != mJournalBytes) {
        journal.revision = ++mJournalRevision;
        if(mSession->SendJournal(journal)) mJournalBytes = std::move(journalBytes);
    }
    auto inventoryBytes = online::EncodeInventory(inventory);
    const bool inventoryUnsendable = inventoryBytes.empty();
    if(!inventoryBytes.empty() && inventoryBytes != mInventoryBytes) {
        inventory.revision = ++mInventoryRevision;
        if(mSession->SendInventory(inventory)) mInventoryBytes = std::move(inventoryBytes);
    }
    // The client waits for both before confirming the world, so an unsendable one
    // froze the host in the loading barrier without a word (2026-11-10).
    if(journalUnsendable && mUnsendableLoggedEpoch[0] != mEpoch) {
        mUnsendableLoggedEpoch[0] = mEpoch;
        NetLog("[NET/JOURNAL] Cannot encode journal entries=" + std::to_string(journal.entries.size()) + "; the client cannot finish loading");
    }
    if(inventoryUnsendable && mUnsendableLoggedEpoch[1] != mEpoch) {
        mUnsendableLoggedEpoch[1] = mEpoch;
        std::string invalid;
        for(const auto& item : inventory.items) {
            online::InventoryState single; single.epoch = mEpoch; single.items.push_back(item);
            if(online::EncodeInventory(single).empty()) { invalid = item.name; break; }
        }
        NetLog("[NET/INVENTORY] Cannot encode inventory items=" + std::to_string(inventory.items.size()) +
            " first_invalid=" + invalid + "; the client cannot finish loading");
    }
}
void cLuxNetwork::ReplicateWorld(cLuxMap* map) {
    std::map<uint32_t, bool> present;
    std::vector<PendingEntity> pending;
    unsigned sent = 0;
    cLuxEntityIterator it = map->GetEntityIterator();
    while(it.HasNext()) {
        iLuxEntity* entity = it.Next();
        if(entity->GetEntityType() > eLuxEntityType_Enemy || entity->GetDestroyMe()) continue;
        online::EntityState state; state.epoch = mEpoch; state.id = uint32_t(entity->GetID());
        state.name = entity->GetName(); state.type = uint8_t(entity->GetEntityType());
        state.flags = (entity->IsActive() ? 1 : 0) | (entity->GetInteractionDisabled() ? 2 : 0);
        present[state.id] = true;
        cVector3f scale(1);
        cMeshEntity* mesh = entity->GetMeshEntity();
        state.transform = PackTransform(mesh ? mesh->GetWorldMatrix() : cMatrixf::Identity);
        if(state.type == eLuxEntityType_Prop) {
            iLuxProp* prop = static_cast<iLuxProp*>(entity); state.subtype = uint16_t(prop->GetPropType());
            state.file = prop->GetNetworkFile(); scale = prop->GetNetworkScale();
            if(prop->GetEffectsActive()) state.flags |= 64;
            if(prop->GetPropType() == eLuxPropType_Lamp && static_cast<cLuxProp_Lamp*>(prop)->GetLit()) state.flags |= 8;
            if(prop->GetPropType() == eLuxPropType_SwingDoor) {
                auto* door = static_cast<cLuxProp_SwingDoor*>(prop);
                if(door->GetLocked()) state.flags |= 16; if(door->GetClosed()) state.flags |= 32;
                // Broken by an enemy, a script or a thrown object: the leaf is gone on the host.
                if(door->IsBroken()) state.flags |= 128;
            }
            for(int i = 0; i < prop->GetBodyNum() && i < 32; ++i) state.bodies.push_back(PackTransform(prop->GetBody(i)->GetLocalMatrix()));
        } else if(state.type == eLuxEntityType_Enemy) {
            iLuxEnemy* enemy = static_cast<iLuxEnemy*>(entity);
            state.file = enemy->GetNetworkFile(); scale = enemy->GetNetworkScale();
            if(enemy->GetCharacterBody()) state.bodies.push_back(PackTransform(enemy->GetBody(0)->GetLocalMatrix()));
        }
        std::replace(state.file.begin(), state.file.end(), '\\', '/');
        // Scripts may root asset names, e.g. 07_archives_cellar creates its bait
        // from "/organic/...". The engine resolves both forms by name; the wire
        // format keeps rejecting rooted paths.
        state.file.erase(0, state.file.find_first_not_of('/'));
        // 15 original .ent files name their debris by authoring path, e.g. castle.ent's
        // "F:/Amnesia/redist/entities/door/castle/castle_broken.ent": breaking one closed
        // the session. Resources resolve by name, so send the bare file name.
        if(state.file.find(':') != std::string::npos) state.file = cString::GetFileName(state.file);
        state.scale = {{int32_t(scale.x * 1000), int32_t(scale.y * 1000), int32_t(scale.z * 1000)}};
        if(mesh) for(int i = 0; i < mesh->GetAnimationStateNum() && state.animations.size() < 32; ++i) {
            cAnimationState* animation = mesh->GetAnimationState(i);
            if(!animation->IsActive() || animation->GetWeight() <= 0.001f) continue;
            online::Animation a; a.index = uint16_t(i); a.weight = uint16_t(std::max(0.0f, std::min(1.0f, animation->GetWeight())) * 10000);
            a.time = uint32_t(std::max(0.0f, std::min(86400.0f, animation->GetTimePosition())) * 1000); state.animations.push_back(a);
        }
        auto bytes = online::EncodeEntity(state);
        if(bytes.empty()) {
            NetLog("[NET/WORLD] Unsupported entity state: " + state.name + "; closing session instead of accepting an incomplete baseline");
            mSession->Close(); return;
        }
        auto old = mEntityBytes.find(state.id);
        const auto previous = mEntityStates.find(state.id);
        const bool changed = old == mEntityBytes.end() || old->second != bytes;
        const bool propertiesChanged = previous == mEntityStates.end() ||
            previous->second.type != state.type || previous->second.flags != state.flags ||
            previous->second.subtype != state.subtype || previous->second.name != state.name ||
            previous->second.file != state.file || previous->second.scale != state.scale ||
            previous->second.bodies.size() != state.bodies.size();
        const auto now = std::chrono::steady_clock::now();
        // Props and enemies move every tick: stream their poses as replaceable
        // unreliable motion and confirm the resting pose reliably once settled.
        // Enemies used to send every pose reliably, in the bulk window shared
        // with checkpoint fragments, so a checkpoint froze the monster on the
        // client until the backlog drained and it "teleported" (2026-10-22).
        const bool liveMover = (state.type == eLuxEntityType_Prop || state.type == eLuxEntityType_Enemy) &&
            mSession->IsWorldApplied(mEpoch);
        const bool settling = liveMover && !changed && !mEntityMotionSettled[state.id] &&
            now - mEntityMotionAt[state.id] >= std::chrono::milliseconds(250);
        const bool repeat = liveMover && !changed && !mEntityMotionSettled[state.id] && !settling;
        if(!changed && !settling && !repeat) continue;
        pending.push_back({std::move(state), std::move(bytes), changed, settling, propertiesChanged, liveMover});
    }
    // At most 64 entity messages per tick. The scan order is fixed, so sending
    // in scan order let the first 64 constantly moving entities (chains, swinging
    // bodies, animated enemies) take every slot and starve the rest -- a door
    // late in the list stayed closed on the client. Serve the longest-unsent first.
    std::stable_sort(pending.begin(), pending.end(), [&](const PendingEntity& a, const PendingEntity& b) {
        const auto ia = mEntitySentAt.find(a.state.id), ib = mEntitySentAt.find(b.state.id);
        const auto ta = ia == mEntitySentAt.end() ? std::chrono::steady_clock::time_point() : ia->second;
        const auto tb = ib == mEntitySentAt.end() ? std::chrono::steady_clock::time_point() : ib->second;
        return ta < tb;
    });
    for(auto& candidate : pending) {
        if(sent >= 64) break;
        auto& state = candidate.state;
        const auto now = std::chrono::steady_clock::now();
        state.sequence = ++mEntitySequence; if(!state.sequence) state.sequence = ++mEntitySequence;
        const bool reliable = !candidate.liveMover || candidate.propertiesChanged || candidate.settling;
        if(!(reliable ? mSession->SendEntity(state) : mSession->SendEntityMotion(state))) continue;
        mEntitySentAt[state.id] = now;
        mEntityBytes[state.id] = std::move(candidate.bytes); mEntityStates[state.id] = state; ++sent;
        if(candidate.changed) mEntityMotionAt[state.id] = now;
        mEntityMotionSettled[state.id] = candidate.settling || (reliable && candidate.propertiesChanged);
    }
    for(auto it = mEntityStates.begin(); it != mEntityStates.end();) {
        if(present.find(it->first) != present.end() || sent >= 64) { ++it; continue; }
        online::EntityState removed = it->second; removed.flags |= 4; removed.bodies.clear(); removed.animations.clear();
        removed.sequence = ++mEntitySequence; if(!removed.sequence) removed.sequence = ++mEntitySequence;
        if(!mSession->SendEntity(removed)) { ++it; continue; }
        mEntityMotionAt.erase(removed.id); mEntityMotionSettled.erase(removed.id); mEntitySentAt.erase(removed.id);
        ++sent; mEntityBytes.erase(it->first); it = mEntityStates.erase(it);
    }
    if(!mBaselineSent) {
        bool complete = true;
        for(const auto& pair : present) if(mEntityStates.find(pair.first) == mEntityStates.end()) { complete = false; break; }
        if(complete && mSession->SendWorldReady(mEpoch)) { mBaselineSent = true; NetLog("[NET/WORLD] Complete host entity baseline sent"); }
    }
}
void cLuxNetwork::ApplyWorldEntity(cLuxMap* map, const online::EntityState& state) {
    iLuxEntity* entity = NULL;
    auto mapped = mReplicaIDs.find(state.id);
    if(mapped != mReplicaIDs.end()) entity = map->GetEntityByID(mapped->second);
    if(!entity) entity = map->GetEntityByID(int(state.id));
    if(!entity || entity->GetName() != state.name || uint8_t(entity->GetEntityType()) != state.type)
        entity = map->GetEntityByName(state.name, eLuxEntityType(state.type));
    if(state.flags & 4) {
        mPropMotion.erase(state.id); mEnemyMotion.erase(state.id);
        if(entity) map->DestroyEntity(entity); mReplicaIDs.erase(state.id);
        if(mSmokeSeconds && state.name == "online_test_tinderbox") NetLog("[NET/TEST] Host pickup destruction replicated to client");
        return;
    }
    if(entity && entity->GetDestroyMe()) entity = NULL;
    if(!entity && !state.file.empty()) {
        cVector3f scale(state.scale[0] / 1000.0f, state.scale[1] / 1000.0f, state.scale[2] / 1000.0f);
        map->CreateEntity(state.name, state.file, UnpackTransform(state.transform), scale);
        entity = map->GetLatestEntity();
    }
    if(!entity || entity->GetName() != state.name || uint8_t(entity->GetEntityType()) != state.type) {
        NetLog("[NET/WORLD] Cannot apply authoritative entity: " + state.name + "; closing incomplete replica");
        mSession->Close(); return;
    }
    const bool knownProp = mReplicaIDs.count(state.id) && state.type == eLuxEntityType_Prop && mBaselineApplied;
    bool interpolatedEnemy = false;
    const bool knownEnemyReplica = mReplicaIDs.count(state.id) && state.type == eLuxEntityType_Enemy && mBaselineApplied;
    mReplicaIDs[state.id] = entity->GetID();
    entity->SetActive((state.flags & 1) != 0); entity->SetInteractionDisabled((state.flags & 2) != 0);
    if(state.type == eLuxEntityType_Prop) {
        iLuxProp* prop = static_cast<iLuxProp*>(entity);
        if(uint16_t(prop->GetPropType()) != state.subtype) return;
        prop->UseReplicatedMedia();
        prop->SetEffectsActive((state.flags & 64) != 0, false);
        if(prop->GetPropType() == eLuxPropType_Lamp) static_cast<cLuxProp_Lamp*>(prop)->SetLit((state.flags & 8) != 0, false);
        if(prop->GetPropType() == eLuxPropType_SwingDoor) {
            auto* door = static_cast<cLuxProp_SwingDoor*>(prop);
            door->SetLocked((state.flags & 16) != 0, false); door->SetClosed((state.flags & 32) != 0, false);
            door->SetNetworkBroken((state.flags & 128) != 0);
        }
        PropMotion motion; motion.target = state; motion.fromMesh = prop->GetMeshEntity() ? prop->GetMeshEntity()->GetWorldMatrix() : cMatrixf::Identity;
        bool interpolate = knownProp && (state.flags & 1);
        for(size_t i = 0; i < state.bodies.size() && i < size_t(prop->GetBodyNum()); ++i) {
            const cMatrixf from = prop->GetBody(int(i))->GetLocalMatrix();
            const cMatrixf to = UnpackTransform(state.bodies[i]);
            cVector3f delta = to.GetTranslation() - from.GetTranslation();
            if(delta.Length() > 5) interpolate = false; // teleports never slide across walls
            motion.from.push_back(from);
        }
        if(interpolate && !motion.from.empty()) mPropMotion[state.id] = std::move(motion);
        else {
            mPropMotion.erase(state.id);
            for(size_t i = 0; i < state.bodies.size() && i < size_t(prop->GetBodyNum()); ++i)
                prop->GetBody(int(i))->SetMatrix(UnpackTransform(state.bodies[i]));
        }
    } else if(state.type == eLuxEntityType_Enemy && !state.bodies.empty()) {
        iLuxEnemy* enemy = static_cast<iLuxEnemy*>(entity);
        iCharacterBody* enemyBody = enemy->GetCharacterBody();
        cMeshEntity* enemyMesh = enemy->GetMeshEntity();
        const cVector3f to = UnpackTransform(state.bodies[0]).GetTranslation();
        // Nemico già noto e attivo: dalla posa mostrata a quella nuova in 50 ms
        // (l'intervallo di invio). Comparsa, baseline e salti di oltre 5 m
        // vengono applicati subito.
        const bool knownEnemy = knownEnemyReplica && (state.flags & 1);
        if(knownEnemy && enemyBody && enemyMesh && (to - enemyBody->GetPosition()).Length() <= 5) {
            EnemyMotion motion;
            motion.fromPosition = enemyBody->GetPosition(); motion.toPosition = to;
            motion.fromMesh = enemyMesh->GetWorldMatrix(); motion.toMesh = UnpackTransform(state.transform);
            mEnemyMotion[state.id] = motion; interpolatedEnemy = true;
        } else {
            mEnemyMotion.erase(state.id);
            if(enemyBody) enemyBody->SetPosition(to);
        }
        if(mSmokeSeconds && state.name == "online_test_grunt") {
            cVector3f position = UnpackTransform(state.bodies[0]).GetTranslation();
            if(!mTestHasEnemyReplica) { mTestHasEnemyReplica = true; mTestReplicaEnemyInitialPosition = position; NetLog("[NET/TEST] Authoritative enemy created on client"); }
            cVector3f delta = position - mTestReplicaEnemyInitialPosition;
            if(!mTestReplicaEnemyMoved && delta.x*delta.x + delta.z*delta.z > 0.01f) { mTestReplicaEnemyMoved = true; NetLog("[NET/TEST] Authoritative enemy movement applied on client"); }
        }
    }
    cMeshEntity* mesh = entity->GetMeshEntity();
    if(mesh) {
        if((state.type == eLuxEntityType_Enemy && !interpolatedEnemy) || state.bodies.empty()) mesh->SetMatrix(UnpackTransform(state.transform));
        for(int i = 0; i < mesh->GetAnimationStateNum(); ++i) mesh->GetAnimationState(i)->SetActive(false);
        for(const auto& a : state.animations) if(a.index < mesh->GetAnimationStateNum()) {
            cAnimationState* animation = mesh->GetAnimationState(a.index);
            animation->SetActive(true); animation->SetWeight(a.weight / 10000.0f); animation->SetTimePosition(a.time / 1000.0f);
        }
    }
    if(!mLoggedWorldReplica) { mLoggedWorldReplica = true; NetLog("[NET/WORLD] Authoritative entity state applied"); }
}
void cLuxNetwork::UpdateVisibilityPropsTest(cLuxMap* map) {
    if(!map || !mSession->IsWorldApplied(mEpoch) || !gpBase->mpPlayer->GetCharacterBody()) return;
    if(!mTestStartingOilObserved) {
        const float oil = gpBase->mpPlayer->GetLampOil();
        const bool full = oil > 99.99f && (IsClientReplica() || (gpBase->mpPlayer2 && gpBase->mpPlayer2->GetLampOil() > 99.99f));
        NetLog(full ? "[NET/TEST] Full starting oil verified on local and remote player" : "[NET/TEST] Starting oil FAILED");
        mTestStartingOilObserved = true;
    }
    if(!IsClientReplica() && !mTestDarknessStarted) {
        auto lights = map->GetWorld()->GetLightIterator();
        while(lights.HasNext()) {
            auto* light = lights.Next();
            if(light->GetName().find("Player") != 0) light->SetDiffuseColor(cColor(0,0));
        }
        gpBase->mpPlayer->GetHelperLantern()->SetActive(false,false,false,false);
        if(gpBase->mpPlayer2) gpBase->mpPlayer2->GetHelperLantern()->SetActive(false,false,false,false);
        mTestDarknessStarted = true;
        NetLog("[NET/TEST] Unlit map fixture enabled without changing installed assets");
    }
    auto* ambient = gpBase->mpPlayer->GetHelperInDarkness()->GetAmbientLight();
    if(!mTestDarknessDiagnostic && std::chrono::steady_clock::now()-mSmokeStart > std::chrono::seconds(20)) {
        mTestDarknessDiagnostic = true;
        NetLog("[NET/QA] Darkness local index=" + std::to_string(gpBase->mpPlayer->GetPlayerIndex()) +
            " level=" + std::to_string(gpBase->mpPlayer->GetHelperLightLevel()->GetNormalLightLevel()) +
            " ambient_r=" + std::to_string(ambient ? ambient->GetDiffuseColor().r : -1) +
            " active=" + std::to_string(ambient && ambient->IsActive()) + " lantern=" + std::to_string(gpBase->mpPlayer->GetHelperLantern()->IsActive()) +
            " container=" + gpBase->mpEngine->GetUpdater()->GetCurrentContainerName());
    }
    if(!mTestDarknessObserved && ambient && !gpBase->mpPlayer->GetHelperLantern()->IsActive() &&
        gpBase->mpPlayer->GetHelperLightLevel()->GetNormalLightLevel() <= gpBase->mpGameCfg->GetFloat("Player_Darkness","AmbientLightMinLightLevel",0) && ambient->GetDiffuseColor().r > 0.001f) {
        mTestDarknessObserved = true;
        NetLog("[NET/TEST] Original eye adaptation emits local ambient light in darkness oil=" + std::to_string(gpBase->mpPlayer->GetLampOil()));
    }
    if(IsClientReplica()) return;
    const float elapsed = std::chrono::duration<float>(std::chrono::steady_clock::now()-mSmokeStart).count();
    if(!mTestPropsStarted) {
        const cVector3f origin = gpBase->mpPlayer->GetCharacterBody()->GetFeetPosition() + cVector3f(3,1,0);
        const char* names[] = {"online_test_motion_box","online_test_motion_door"};
        const char* files[] = {"entities/container/wood_box01/wood_box01.ent","entities/door/mansion/mansion.ent"};
        for(int k=0;k<2;++k) {
            map->CreateEntity(names[k],files[k],cMath::MatrixTranslate(origin+cVector3f(float(k*2),0,0)),cVector3f(1));
            auto* entity = map->GetEntityByName(names[k]);
            if(!entity || entity->GetEntityType() != eLuxEntityType_Prop) { NetLog("[NET/TEST] Motion fixture FAILED"); return; }
            auto* prop = static_cast<iLuxProp*>(entity);
            if(k == 1) static_cast<cLuxProp_SwingDoor*>(prop)->SetClosed(false,false);
            for(int i=0;i<prop->GetBodyNum();++i) { prop->GetBody(i)->SetMass(0); mTestPropBase[names[k]].push_back(prop->GetBody(i)->GetLocalMatrix()); }
        }
        mTestPropsStarted = true; NetLog("[NET/TEST] Authoritative box and door motion fixtures created");
    }
    for(const auto& fixture : mTestPropBase) {
        auto* entity = map->GetEntityByName(fixture.first);
        if(!entity || entity->GetEntityType() != eLuxEntityType_Prop) continue;
        auto* prop = static_cast<iLuxProp*>(entity);
        const float t = std::min(40.0f,elapsed);
        for(size_t i=0;i<fixture.second.size();++i) {
            cMatrixf matrix = fixture.second[i];
            if(fixture.first == "online_test_motion_door") {
                cVector3f position = matrix.GetTranslation(); matrix.SetTranslation(cVector3f(0));
                matrix = cMath::MatrixMul(cMath::MatrixRotateY(std::sin(t)*0.5f),matrix); matrix.SetTranslation(position);
            } else matrix.SetTranslation(matrix.GetTranslation()+cVector3f(std::sin(t)*0.5f,0,0));
            prop->GetBody(int(i))->SetMatrix(matrix);
        }
    }
}
void cLuxNetwork::UpdateEnemyMotion(cLuxMap* map, float timeStep) {
    for(auto it = mEnemyMotion.begin(); it != mEnemyMotion.end();) {
        auto replica = mReplicaIDs.find(it->first);
        iLuxEntity* entity = replica == mReplicaIDs.end() ? NULL : map->GetEntityByID(replica->second);
        if(!entity || entity->GetDestroyMe() || entity->GetEntityType() != eLuxEntityType_Enemy) { it = mEnemyMotion.erase(it); continue; }
        auto* enemy = static_cast<iLuxEnemy*>(entity); auto& motion = it->second;
        motion.elapsed += std::max(0.0f,timeStep);
        const float alpha = std::min(1.0f,motion.elapsed / 0.05f);
        if(auto* body = enemy->GetCharacterBody()) body->SetPosition(motion.fromPosition + (motion.toPosition - motion.fromPosition) * alpha);
        if(auto* mesh = enemy->GetMeshEntity()) mesh->SetMatrix(cMath::MatrixSlerp(alpha,motion.fromMesh,motion.toMesh,true));
        if(mSmokeSeconds && !mTestEnemyInterpolated && alpha > 0 && alpha < 1 && entity->GetName() == "online_test_grunt" &&
           (motion.toPosition - motion.fromPosition).Length() > 0.001f) {
            mTestEnemyInterpolated = true; NetLog("[NET/TEST] Enemy rendered between authoritative poses");
        }
        if(alpha >= 1) it = mEnemyMotion.erase(it); else ++it;
    }
}
void cLuxNetwork::UpdatePropMotion(cLuxMap* map, float timeStep) {
    for(auto it = mPropMotion.begin(); it != mPropMotion.end();) {
        auto replica = mReplicaIDs.find(it->first);
        iLuxEntity* entity = replica == mReplicaIDs.end() ? NULL : map->GetEntityByID(replica->second);
        if(!entity || entity->GetDestroyMe() || entity->GetEntityType() != eLuxEntityType_Prop) { it = mPropMotion.erase(it); continue; }
        auto* prop = static_cast<iLuxProp*>(entity); auto& motion = it->second;
        motion.elapsed += std::max(0.0f,timeStep);
        const float alpha = std::min(1.0f,motion.elapsed / 0.05f);
        for(size_t i = 0; i < motion.from.size() && i < size_t(prop->GetBodyNum()); ++i)
            prop->GetBody(int(i))->SetMatrix(cMath::MatrixSlerp(alpha,motion.from[i],UnpackTransform(motion.target.bodies[i]),true));
        if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_VISIBILITY_PROPS") && motion.target.name.find("online_test_motion_") == 0) {
            const unsigned bit = motion.target.name == "online_test_motion_box" ? 1 : 2;
            const auto from = PackTransform(motion.from[0]);
            const auto shown = PackTransform(prop->GetBody(0)->GetLocalMatrix());
            if(alpha > 0 && alpha < 1 && !(mTestPropInterpolated & bit) && shown != from && shown != motion.target.bodies[0]) {
                mTestPropInterpolated |= bit;
                NetLog("[NET/TEST] Prop rendered between authoritative poses: " + motion.target.name);
            }
            if(alpha >= 1 && !motion.target.liveMotion && !(mTestPropSettled & bit) && std::chrono::steady_clock::now()-mSmokeStart > std::chrono::seconds(35)) {
                bool equal = true;
                for(size_t i=0;i<motion.from.size();++i) {
                    auto actual = PackTransform(prop->GetBody(int(i))->GetLocalMatrix());
                    for(size_t j=0;j<actual.size();++j) if(std::abs(int64_t(actual[j])-motion.target.bodies[i][j]) > 2) equal = false;
                }
                if(equal) { mTestPropSettled |= bit; NetLog("[NET/TEST] Settled authoritative prop pose verified: " + motion.target.name); }
            }
        }
        if(alpha >= 1) it = mPropMotion.erase(it); else ++it;
    }
}
bool cLuxNetwork::ReplicateMedia(cLuxMap* map) {
    cWorld* world = map->GetWorld();
    EnsureMediaIDs(world, mNextMediaID);
    std::map<MediaKey, online::MediaState> current;
    auto quantize = [](float v) { return int32_t(std::round(std::max(0.0f, std::min(100000.0f, v)) * 1000)); };
    auto sounds = world->GetSoundEntityIterator();
    while(sounds.HasNext()) {
        cSoundEntity* sound = sounds.Next();
        if(sound->GetName() == "net_partner_sound") continue;
        online::MediaState s; s.epoch = mEpoch; s.id = uint32_t(sound->GetUniqueID()) + 1; s.kind = online::MediaKind::Sound;
        s.name = sound->GetName(); s.file = MediaAssetName(sound->GetData()->GetName());
        s.transform = PackTransform(sound->GetWorldMatrix());
        s.flags = (!sound->IsStopped() ? 1 : 0) | (sound->GetForcePlayAsGUISound() ? 2 : 0) |
            (sound->GetRemoveWhenOver() ? 4 : 0) | (sound->IsSaved() ? 8 : 0) | (sound->IsActive() ? 16 : 0) |
            (sound->GetData()->GetLoop() ? 32 : 0) | (sound->IsFadingOut() ? 64 : 0);
        s.values[0] = quantize(sound->GetVolume()); s.values[1] = quantize(sound->GetMinDistance()); s.values[2] = quantize(sound->GetMaxDistance());
        s.values[3] = s.values[4] = s.values[6] = 1000;
        cSoundEntry* entry = sound->GetSoundEntry(eSoundEntityType_Main, true);
        if(entry) {
            s.values[3] = quantize(entry->GetVolumeMul()); s.values[4] = quantize(entry->GetVolumeFadeDest());
            // HPL stores the fade slope with its direction; the wire carries
            // its magnitude because the destination determines the sign.
            s.values[5] = quantize(std::fabs(entry->GetVolumeFadeSpeed())); s.values[6] = quantize(entry->GetSpeedMul());
        }
        current[{uint8_t(s.kind), s.id}] = std::move(s);
    }
    auto particles = world->GetParticleSystemIterator();
    while(particles.HasNext()) {
        cParticleSystem* ps = particles.Next();
        online::MediaState s; s.epoch = mEpoch; s.id = uint32_t(ps->GetUniqueID()) + 1; s.kind = online::MediaKind::Particle;
        s.name = ps->GetName(); s.file = MediaAssetName(ps->GetDataName());
        s.transform = PackTransform(ps->GetWorldMatrix());
        s.flags = (ps->IsActive() ? 1 : 0) | (ps->IsVisible() ? 2 : 0) | (ps->GetFadeAtDistance() ? 4 : 0) |
            (ps->IsSaved() ? 8 : 0) | (ps->IsDying() ? 16 : 0) | (ps->GetRemoveWhenDead() ? 32 : 0);
        const cColor color = ps->GetColor();
        s.values = {{quantize(color.r), quantize(color.g), quantize(color.b), quantize(color.a),
            quantize(ps->GetMinFadeDistanceEnd()), quantize(ps->GetMinFadeDistanceStart()),
            quantize(ps->GetMaxFadeDistanceStart()), quantize(ps->GetMaxFadeDistanceEnd()),
            std::max(1, quantize(ps->GetDataSize().x)), std::max(1, quantize(ps->GetDataSize().y)), std::max(1, quantize(ps->GetDataSize().z)), 0}};
        current[{uint8_t(s.kind), s.id}] = std::move(s);
    }
    for(int priority = 0; priority <= gpBase->mpMusicHandler->GetMaxPrio(); ++priority) {
        cLuxMusic* music = gpBase->mpMusicHandler->GetMusic(priority);
        online::MediaState s; s.epoch = mEpoch; s.id = priority + 1; s.kind = online::MediaKind::Music; s.file = MediaAssetName(music->msFile);
        s.values[1] = quantize(mMusicFadeTimes.count(priority) ? mMusicFadeTimes[priority] : 1.0f);
        std::replace(s.file.begin(), s.file.end(), '\\', '/');
        if(s.file.empty()) s.flags = 128;
        else {
            s.flags = (music->mbLoop ? 1 : 0) | (music->mbResume ? 2 : 0) | (music->mbSpecialEffect ? 4 : 0) |
                (gpBase->mpMusicHandler->GetCurrentMaxPrio() == priority ? 8 : 0);
            const float mul = gpBase->mpMusicHandler->GetVolumeMul();
            s.values[0] = quantize(mul > 0 ? music->mfVolume / mul : 0);
        }
        current[{uint8_t(s.kind), s.id}] = std::move(s);
    }
    if(current.size() > 2048) { NetLog("[NET/MEDIA] Media roster exceeded; closing session"); mSession->Close(); return false; }
    unsigned sent = 0; bool complete = true;
    for(auto& pair : current) {
        // Playback position is sent only when the music state changes, never
        // used as a delta key that would seek the stream on every logic tick.
        auto bytes = online::EncodeMedia(pair.second);
        if(bytes.empty()) { NetLog("[NET/MEDIA] Unsupported media: " + pair.second.name + " file=" + pair.second.file); mSession->Close(); return false; }
        auto old = mMediaBytes.find(pair.first);
        if(old != mMediaBytes.end() && old->second == bytes) continue;
        if(sent >= 64) { complete = false; continue; }
        auto wire = pair.second;
        if(wire.kind == online::MediaKind::Music && (wire.flags & 8)) {
            cMusicEntry* song = gpBase->mpEngine->GetSound()->GetMusicHandler()->GetCurrentSong();
            if(song && song->mpStream) wire.values[2] = int32_t(std::max(0.0, std::min(86400.0, song->mpStream->GetElapsedTime())) * 1000);
        }
        if(!mSession->SendMedia(wire)) { complete = false; continue; } // retry after transport backpressure drains
        mMediaBytes[pair.first] = std::move(bytes); mMediaStates[pair.first] = pair.second; ++sent;
    }
    for(auto it = mMediaStates.begin(); it != mMediaStates.end();) {
        if(current.count(it->first)) { ++it; continue; }
        if(sent >= 64) { complete = false; ++it; continue; }
        auto removed = it->second; removed.flags = 128;
        if(!mSession->SendMedia(removed)) { complete = false; ++it; continue; }
        mMediaBytes.erase(it->first); it = mMediaStates.erase(it); ++sent;
    }
    auto* handler = gpBase->mpEngine->GetSound()->GetSoundHandler();
    for(int i = 0; i < 2; ++i) {
        auto* settings = i == 0 ? handler->GetGlobalVolumeSettingsHandler() : handler->GetGlobalSpeedSettingsHandler();
        online::Presentation event; event.epoch = mEpoch;
        event.kind = i == 0 ? online::PresentationKind::GlobalVolume : online::PresentationKind::GlobalSpeed;
        event.values[0] = quantize(settings->GetEntry(eLuxGlobalVolumeType_Script, true)->GetVal());
        auto bytes = online::EncodePresentation(event);
        if(bytes != mGlobalAudioBytes[i] && mSession->SendPresentation(event)) mGlobalAudioBytes[i] = std::move(bytes);
    }
    return complete;
}
void cLuxNetwork::ApplyMedia(cLuxMap* map, const online::MediaState& s) {
    cWorld* world = map->GetWorld(); const MediaKey key(uint8_t(s.kind), s.id);
    auto previous = mMediaStates.find(key);
    if(s.kind == online::MediaKind::Music) {
        const int priority = int(s.id) - 1;
        if(priority > gpBase->mpMusicHandler->GetMaxPrio()) { NetLog("[NET/MEDIA] Unsupported music priority"); mSession->Close(); return; }
        if(s.flags & 128) gpBase->mpMusicHandler->Stop(s.values[1] / 1000.0f, priority);
        else {
            gpBase->mpMusicHandler->Play(s.file, (s.flags & 1) != 0, s.values[0] / 1000.0f,
                s.values[1] / 1000.0f, priority, (s.flags & 2) != 0, (s.flags & 4) != 0);
            if(s.flags & 8) {
                cMusicEntry* song = gpBase->mpEngine->GetSound()->GetMusicHandler()->GetCurrentSong();
                if(song && song->mpStream && song->msFileName == s.file) {
                    double position = (s.values[2] + mSession->Ping() * 0.5) / 1000.0;
                    const double length = song->mpStream->GetTotalTime();
                    if(length > 0) position = (s.flags & 1) ? std::fmod(position, length) : std::min(position, length);
                    song->mpStream->SetElapsedTime(position);
                }
            }
        }
        mMediaStates[key] = s;
        if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_MEDIA") && s.id == 8) NetLog((s.flags & 128) ? "[NET/TEST] Music stop applied on client" : "[NET/TEST] Music state applied on client");
        return;
    }
    auto mapped = mReplicaMediaIDs.find(key);
    cSoundEntity* sound = s.kind == online::MediaKind::Sound && mapped != mReplicaMediaIDs.end() ? world->GetSoundEntityFromUniqueID(mapped->second) : NULL;
    cParticleSystem* ps = s.kind == online::MediaKind::Particle && mapped != mReplicaMediaIDs.end() ? world->GetParticleSystemFromUniqueID(mapped->second) : NULL;
    if(s.flags & 128) {
        if(sound) world->DestroySoundEntity(sound);
        if(ps) world->DestroyParticleSystem(ps);
        mReplicaMediaIDs.erase(key); mMediaStates.erase(key);
        if(mSmokeSeconds && s.name.find("online_media_fixture") == 0) NetLog("[NET/TEST] Media removal applied on client kind=" + std::to_string(uint8_t(s.kind)));
        return;
    }
    // A finite emitter/one-shot may finish locally slightly earlier. Retain
    // its ID until the host removes it instead of replaying it every update.
    if(mapped != mReplicaMediaIDs.end() && !sound && !ps) return;
    if(mapped == mReplicaMediaIDs.end()) {
        auto claimed = [&](int id) { for(const auto& pair : mReplicaMediaIDs) if(pair.first.first == key.first && pair.second == id) return true; return false; };
        if(s.kind == online::MediaKind::Sound) {
            auto it = world->GetSoundEntityIterator();
            while(it.HasNext()) { auto* candidate = it.Next(); if(candidate->GetName() == s.name && MediaAssetName(candidate->GetData()->GetName()) == s.file && !claimed(candidate->GetUniqueID())) { sound = candidate; break; } }
            if(!sound) sound = world->CreateSoundEntity(s.name, s.file, (s.flags & 4) != 0);
            if(sound) { if(sound->GetUniqueID() < 0) sound->SetUniqueID(mNextMediaID++); mReplicaMediaIDs[key] = sound->GetUniqueID(); }
        } else {
            auto it = world->GetParticleSystemIterator();
            while(it.HasNext()) { auto* candidate = it.Next(); if(candidate->GetName() == s.name && MediaAssetName(candidate->GetDataName()) == s.file && !claimed(candidate->GetUniqueID())) { ps = candidate; break; } }
            if(!ps) ps = world->CreateParticleSystem(s.name, s.file, cVector3f(s.values[8] / 1000.0f, s.values[9] / 1000.0f, s.values[10] / 1000.0f), (s.flags & 32) != 0);
            if(ps) { if(ps->GetUniqueID() < 0) ps->SetUniqueID(mNextMediaID++); mReplicaMediaIDs[key] = ps->GetUniqueID(); }
        }
        if(!sound && !ps) { NetLog("[NET/MEDIA] Cannot create media: " + s.name + " file=" + s.file); mSession->Close(); return; }
        iEntity3D* object = sound ? static_cast<iEntity3D*>(sound) : static_cast<iEntity3D*>(ps);
        if(object->GetEntityParent()) object->GetEntityParent()->RemoveChild(object);
        if(object->GetParent()) object->GetParent()->RemoveEntity(object);
        if(mSmokeSeconds && s.name.find("online_media_fixture") == 0) NetLog("[NET/TEST] Media created on client kind=" + std::to_string(uint8_t(s.kind)));
    }
    if(sound) {
        sound->SetWorldMatrix(UnpackTransform(s.transform)); sound->SetActive((s.flags & 16) != 0);
        sound->SetIsSaved((s.flags & 8) != 0); sound->SetForcePlayAsGUISound((s.flags & 2) != 0);
        sound->SetVolume(s.values[0] / 1000.0f); sound->SetMinDistance(s.values[1] / 1000.0f); sound->SetMaxDistance(s.values[2] / 1000.0f);
        if(!(s.flags & 1)) { if(!sound->IsStopped()) sound->Stop(false); }
        else if(previous != mMediaStates.end() && !(previous->second.flags & 1)) sound->Play(false);
        cSoundEntry* entry = sound->GetSoundEntry(eSoundEntityType_Main, true);
        if(entry) {
            entry->SetVolumeMul(s.values[3] / 1000.0f); entry->SetSpeedMul(s.values[6] / 1000.0f);
            if(s.flags & 64) sound->FadeOut(std::max(0.001f, s.values[5] / 1000.0f));
            else if(s.values[3] != s.values[4] && s.values[5] > 0) entry->FadeVolumeMulTo(s.values[4] / 1000.0f, s.values[5] / 1000.0f);
        }
    }
    if(ps) {
        ps->SetWorldMatrix(UnpackTransform(s.transform)); ps->SetActive((s.flags & 1) != 0); ps->SetVisible((s.flags & 2) != 0);
        ps->SetIsSaved((s.flags & 8) != 0); ps->SetFadeAtDistance((s.flags & 4) != 0); ps->SetRemoveWhenDead((s.flags & 32) != 0);
        ps->SetColor(cColor(s.values[0] / 1000.0f, s.values[1] / 1000.0f, s.values[2] / 1000.0f, s.values[3] / 1000.0f));
        ps->SetMinFadeDistanceEnd(s.values[4] / 1000.0f); ps->SetMinFadeDistanceStart(s.values[5] / 1000.0f);
        ps->SetMaxFadeDistanceStart(s.values[6] / 1000.0f); ps->SetMaxFadeDistanceEnd(s.values[7] / 1000.0f);
        if((s.flags & 16) && !ps->IsDying()) ps->Kill();
    }
    mMediaStates[key] = s;
    if(mSmokeSeconds && s.name.find("online_media_fixture") == 0) {
        if(mEpoch >= 2) NetLog("[NET/TEST] Saved media baseline restored on client kind=" + std::to_string(uint8_t(s.kind)));
        if(s.values[0] == 150) NetLog("[NET/TEST] Media property delta applied on client kind=" + std::to_string(uint8_t(s.kind)));
    }
}
void cLuxNetwork::UpdateMediaTest(cLuxMap* map, float elapsed) {
    if(!mTestLanternDrainRequested && mTestRevived && elapsed > 40) {
        // Revival can reset lantern state. Prepare a silent authoritative
        // fixture, then let the normal oil-drain update turn it off.
        gpBase->mpPlayer2->GetHelperLantern()->SetActive(true, false, false, false);
        gpBase->mpPlayer2->SetLampOil(0.001f);
        mTestLanternDrainRequested = true;
        NetLog("[NET/TEST] Requested authoritative remote lantern oil depletion");
    }
    cWorld* world = map->GetWorld();
    if(!mTestMediaSpawned && mBaselineSent && elapsed > 3) {
        // Reset must clear even a non-finite fade speed before checkpoint capture.
        auto* effects = gpBase->mpEffectHandler;
        effects->GetImageTrail()->FadeTo(0, std::numeric_limits<float>::quiet_NaN());
        effects->GetSepiaColor()->FadeTo(0, std::numeric_limits<float>::quiet_NaN());
        effects->GetRadialBlur()->FadeTo(0, std::numeric_limits<float>::quiet_NaN());
        effects->GetImageTrail()->Reset(); effects->GetImageTrail()->SetActive(false);
        effects->GetSepiaColor()->Reset(); effects->GetSepiaColor()->SetActive(false);
        effects->GetRadialBlur()->Reset(); effects->GetRadialBlur()->SetActive(false);
        cLuxEffectHandler_SaveData savedEffects; savedEffects.FromEffectHandler(effects);
        if(savedEffects.mfImageTrail_FadeSpeed != 0 || savedEffects.mfSepiaColor_FadeSpeed != 0 || savedEffects.mfRadialBlur_FadeSpeed != 0) {
            NetLog("[NET/TEST] Effect reset left invalid checkpoint fade speeds FAILED"); mSession->Close(); return;
        }
        NetLog("[NET/TEST] Effect reset clears non-finite checkpoint fade speeds");
        auto* expired = world->CreateParticleSystem("online_media_expired_pointer", "ps_dust_falling.ps", cVector3f(1), false);
        if(!expired) { NetLog("[NET/TEST] FAIL: expired particle fixture could not load"); return; }
        world->DestroyParticleSystem(expired);
        world->DestroyParticleSystem(expired); // Deliberately stale owner cache; must not dereference or delete twice.
        NetLog("[NET/TEST] Repeated particle destruction safely ignores stale owner pointer");
        auto* sound = world->CreateSoundEntity("online_media_fixture_sound", "ambience_wind_eerie.snt", false);
        auto* ps = world->CreateParticleSystem("online_media_fixture_particle", "ps_dust_falling.ps", cVector3f(1), false);
        if(!sound || !ps) { NetLog("[NET/TEST] Media fixture creation FAILED"); mSession->Close(); return; }
        const cVector3f position = gpBase->mpPlayer2->GetCamera()->GetPosition() + cVector3f(0, 1, 0);
        sound->SetPosition(position); sound->SetIsSaved(true); sound->SetVolume(0.35f);
        ps->SetPosition(position); ps->SetIsSaved(true); ps->SetColor(cColor(0.8f, 0.5f, 0.7f, 1));
        gpBase->mpMusicHandler->Play("00_event_hallway.ogg", true, 0.2f, 0.25f, 7, true, false);
        gpBase->mpInventory->AddItem("online_lantern_fixture", eLuxItemType_Lantern, "Lantern", "lantern.tga", 0, "", "");
        gpBase->mpPlayer->SetLampOil(60); gpBase->mpPlayer2->SetLampOil(40);
        gpBase->mpPlayer->GetHelperLantern()->SetActive(true, false);
        mTestMediaSpawned = true; NetLog("[NET/TEST] Saved sound/particle and music fixtures created on host");
    }
    if(mTestMediaSpawned && !mTestMediaRestoreLogged && mEpoch >= 2) {
        if(world->GetSoundEntity("online_media_fixture_sound") && world->GetParticleSystem("online_media_fixture_particle")) {
            mTestMediaRestoreLogged = true; NetLog("[NET/TEST] Host save/load retained sound and particle");
        }
    }
    if(mTestMediaSpawned && !mTestLanternLocalLogged && gpBase->mpPlayer2->GetHelperLantern()->IsActive() &&
        gpBase->mpPlayer->GetHelperLantern()->IsActive() && gpBase->mpPlayer->GetLampOil() - gpBase->mpPlayer2->GetLampOil() > 10) {
        mTestLanternLocalLogged = true; NetLog("[NET/TEST] Host validated remote lantern with independent oil");
    }
    if(mTestMediaSpawned && !mTestMediaChanged && elapsed > 12 && mTestMediaRestoreLogged) {
        auto* sound = world->GetSoundEntity("online_media_fixture_sound"); auto* ps = world->GetParticleSystem("online_media_fixture_particle");
        if(!sound || !ps) { NetLog("[NET/TEST] Saved media missing after load FAILED"); mSession->Close(); return; }
        sound->SetVolume(0.15f); ps->SetColor(cColor(0.15f, 0.8f, 0.3f, 1)); ps->SetPosition(ps->GetWorldPosition() + cVector3f(0.5f, 0, 0));
        gpBase->mpEffectHandler->GetScreenShake()->Start(0.05f, 0.5f, 0.1f, 0.1f, 1);
        map->RunScript("PlayGuiSound(\"ui_use_health\", 0.2f); FadeGlobalSoundVolume(0.8f, 0.25f); FadeGlobalSoundSpeed(1.1f, 0.25f);");
        gpBase->mpPlayer->GetHelperLantern()->SetActive(false, false);
        mTestMediaChanged = true; NetLog("[NET/TEST] Media properties changed on host");
    }
    if(mTestMediaChanged && !mTestMediaRemoved && elapsed > 16) {
        auto* sound = world->GetSoundEntity("online_media_fixture_sound"); auto* ps = world->GetParticleSystem("online_media_fixture_particle");
        if(sound) world->DestroySoundEntity(sound); if(ps) world->DestroyParticleSystem(ps);
        gpBase->mpMusicHandler->Stop(0.5f, 7);
        map->RunScript("FadeGlobalSoundVolume(1.0f, 0.25f); FadeGlobalSoundSpeed(1.0f, 0.25f);");
        mTestMediaRemoved = true; NetLog("[NET/TEST] Media fixtures removed on host");
    }
}
void cLuxNetwork::ReplicateLights(cLuxMap* map) {
    cWorld* world = map->GetWorld();
    online::Presentation fog[2];
    fog[0].epoch = fog[1].epoch = mEpoch;
    fog[0].kind = online::PresentationKind::FogColor;
    const cColor color = world->GetFogColor();
    fog[0].values = {{int32_t(color.r * 1000), int32_t(color.g * 1000), int32_t(color.b * 1000), int32_t(color.a * 1000), 0, 0}};
    fog[1].kind = online::PresentationKind::FogProperties;
    fog[1].values = {{int32_t(world->GetFogStart() * 1000), int32_t(world->GetFogEnd() * 1000), int32_t(world->GetFogFalloffExp() * 1000),
        (world->GetFogActive() ? 1 : 0) | (world->GetFogCulling() ? 2 : 0), 0, 0}};
    for(int i = 0; i < 2; ++i) {
        auto bytes = online::EncodePresentation(fog[i]);
        if(!bytes.empty() && bytes != mFogBytes[i] && mSession->SendPresentation(fog[i])) mFogBytes[i] = std::move(bytes);
    }
    unsigned sent = 0;
    // Alcune mappe hanno più luci con lo stesso nome (29_orb_chamber: 22
    // nomi doppi). Le successive alla prima si identificano con "nome#n", in
    // ordine di caricamento, uguale su host e client; prima il client le
    // applicava tutte alla prima luce, che saltava fra i colori a ogni tick.
    std::map<tString, int> seen;
    cLightListIterator it = map->GetWorld()->GetLightIterator();
    while(it.HasNext()) {
        iLight* light = it.Next();
        if((light->GetName().find("PlayerLantern") == 0 || light->GetName().find("PlayerDarknessAmbient") == 0)) continue; // ownership is swapped on the client
        const int duplicate = seen[light->GetName()]++;
        online::Presentation event; event.epoch = mEpoch; event.kind = online::PresentationKind::Light;
        event.text[0] = duplicate ? light->GetName() + "#" + std::to_string(duplicate) : light->GetName();
        const cColor& color = light->GetDiffuseColor(); const float values[] = {color.r, color.g, color.b, color.a};
        for(int i = 0; i < 4; ++i) event.values[i] = int32_t(std::max(0.0f, std::min(65.0f, values[i])) * 1000);
        event.values[4] = int32_t(std::max(0.0f, std::min(100000.0f, light->GetRadius())) * 1000);
        event.values[5] = (light->IsVisible() ? 1 : 0) | (light->IsActive() ? 2 : 0);
        auto bytes = online::EncodePresentation(event);
        auto old = mLightBytes.find(event.text[0]);
        if(sent < 64 && !bytes.empty() && (old == mLightBytes.end() || old->second != bytes) && mSession->SendPresentation(event)) {
            mLightBytes[event.text[0]] = std::move(bytes); ++sent;
        }
    }
}
void cLuxNetwork::ApplyPresentation(cLuxMap* map, const online::Presentation& event) {
    if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_EFFECTS") && event.kind==online::PresentationKind::Message && event.text[0]=="AMNESIA_QA_JUMP_READY") {
        mEffectsTestJumpReady=true;
        mEffectsTestJumpSpawn=cVector3f(event.values[0]/1000.0f,event.values[1]/1000.0f,event.values[2]/1000.0f);
        return;
    }
    switch(event.kind) {
    case online::PresentationKind::GuiSound: {
        if(event.values[5] == 1) { mArrivalSound = event.text[0]; break; } // suono d'arrivo nella prossima mappa
        if(event.text[0].compare(0, 5, "step_") == 0) ++(event.values[4] == 1 ? mTestPartnerStepSounds : mTestOwnStepSounds);
        if(event.values[4] == 1) {
            float x = 0, y = 0, z = 0;
            if(std::sscanf(event.text[1].c_str(), "%f %f %f", &x, &y, &z) == 3)
                PlayWorldSound(event.text[0], cVector3f(x, y, z), event.values[0] / 1000.0f);
            break;
        }
        if(event.text[0].compare(0, 8, "ui/pick_") == 0 && std::chrono::steady_clock::now() - mPredictedPickupSoundAt < std::chrono::seconds(2)) {
            mPredictedPickupSoundAt = std::chrono::steady_clock::time_point(); // già suonato alla raccolta prevista
            break;
        }
        cLuxSoundExtraData sound = {};
        if(cString::GetFileExt(event.text[0]).empty() || cString::GetFileExt(event.text[0]) == "snt")
            gpBase->mpHelpFuncs->PlayGuiSoundData(event.text[0], eSoundEntryType_Gui, event.values[0] / 1000.0f,
                eSoundEntityType_Main, true, &sound);
        else sound.mpSoundEntry = gpBase->mpEngine->GetSound()->GetSoundHandler()->PlayGui(event.text[0], false, event.values[0] / 1000.0f);
        if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_MEDIA")) {
            NetLog("[NET/TEST] GUI sound event applied on client");
            if(event.text[0] == "ui_lantern_on" || event.text[0] == "ui_lantern_off") {
                if(event.target != 2 || !sound.mpSoundEntry) NetLog("[NET/TEST] Owner lantern audio channel FAILED");
                else mTestLanternSounds.push_back({sound.mpSoundEntry, sound.mpSoundEntry->GetId(), event.text[0], std::chrono::steady_clock::now()});
                if(event.text[0] == "ui_lantern_on") ++mTestLanternOnSounds; else ++mTestLanternOffSounds;
            }
        }
        break;
    }
    case online::PresentationKind::SoundFade: {
        auto it = map->GetWorld()->GetSoundEntityIterator();
        while(it.HasNext()) {
            auto* sound = it.Next(); if(sound->GetName() != event.text[0]) continue;
            const float time = event.values[0] / 1000.0f;
            if(event.values[1]) { if(time > 0) sound->FadeIn(1.0f / time); else sound->Play(event.values[2] != 0); }
            else { if(time > 0) sound->FadeOut(1.0f / time); else sound->Stop(true); }
        }
        break;
    }
    case online::PresentationKind::GlobalVolume:
    case online::PresentationKind::GlobalSpeed: {
        auto* handler = gpBase->mpEngine->GetSound()->GetSoundHandler();
        auto* settings = event.kind == online::PresentationKind::GlobalVolume ? handler->GetGlobalVolumeSettingsHandler() : handler->GetGlobalSpeedSettingsHandler();
        const float goal = event.values[0] / 1000.0f, time = event.values[1] / 1000.0f;
        if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_MEDIA") && event.values[1] > 0)
            NetLog(event.kind == online::PresentationKind::GlobalVolume ? "[NET/TEST] Global sound volume fade applied on client" : "[NET/TEST] Global sound speed fade applied on client");
        const float speed = time > 0 ? std::fabs(goal - settings->GetEntry(eLuxGlobalVolumeType_Script, true)->GetVal()) / time : 1000;
        if(event.kind == online::PresentationKind::GlobalVolume) handler->FadeGlobalVolume(goal, speed, eSoundEntryType_World, eLuxGlobalVolumeType_Script, goal == 1);
        else handler->FadeGlobalSpeed(goal, speed, eSoundEntryType_World, eLuxGlobalVolumeType_Script, goal == 1);
        break;
    }
    case online::PresentationKind::SanityGain:
        gpBase->mpEffectHandler->GetSanityGainFlash()->StartForPlayer(gpBase->mpPlayer);
        NetLog("[NET/EFFECT] Objective sanity gain flash applied on client");
        break;
    case online::PresentationKind::Emotion:
        if(event.values[0]) {
            gpBase->mpEffectHandler->GetEmotionFlash()->BeginFadeOut();
            if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_EFFECTS")) ++mEffectsTestEnds;
        } else {
            gpBase->mpEffectHandler->GetEmotionFlash()->Start(event.text[0], event.text[1], event.text[2]);
            if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_EFFECTS")) { ++mEffectsTestStarts; mEffectsTestAt = std::chrono::steady_clock::now(); }
        }
        break;
    case online::PresentationKind::Shake:
        if(mSmokeSeconds && TestFlag("AMNESIA_NET_TEST_MEDIA")) NetLog("[NET/TEST] Screen shake applied on client");
        gpBase->mpEffectHandler->GetScreenShake()->Start(event.values[0] / 1000.0f, event.values[1] / 1000.0f,
            event.values[2] / 1000.0f, event.values[3] / 1000.0f, 0); break;
    case online::PresentationKind::Hint:
        gpBase->mpHintHandler->Add(event.text[0], cString::UTF8ToWChar(event.text[1]), event.values[0] / 1000.0f);
        if(mSmokeSeconds) NetLog("[NET/TEST] Host hint applied on client: " + event.text[0]);
        break;
    case online::PresentationKind::Fade:
        if(event.values[0]) gpBase->mpEffectHandler->GetFade()->FadeOut(event.values[1] / 1000.0f);
        else gpBase->mpEffectHandler->GetFade()->FadeIn(event.values[1] / 1000.0f);
        break;
    case online::PresentationKind::ImageTrail:
        gpBase->mpEffectHandler->GetImageTrail()->FadeTo(event.values[0] / 1000.0f, event.values[1] / 1000.0f); break;
    case online::PresentationKind::Sepia:
        gpBase->mpEffectHandler->GetSepiaColor()->FadeTo(event.values[0] / 1000.0f, event.values[1] / 1000.0f); break;
    case online::PresentationKind::RadialBlur:
        gpBase->mpEffectHandler->GetRadialBlur()->FadeTo(event.values[0] / 1000.0f, event.values[1] / 1000.0f); break;
    case online::PresentationKind::BlurStart:
        gpBase->mpEffectHandler->GetRadialBlur()->SetBlurStartDist(event.values[0] / 1000.0f); break;
    case online::PresentationKind::Flash:
        gpBase->mpEffectHandler->GetFlash()->Start(event.values[0] / 1000.0f, event.values[1] / 1000.0f, event.values[2] / 1000.0f); break;
    case online::PresentationKind::FogColor:
        map->GetWorld()->SetFogColor(cColor(event.values[0] / 1000.0f, event.values[1] / 1000.0f, event.values[2] / 1000.0f, event.values[3] / 1000.0f)); break;
    case online::PresentationKind::FogProperties:
        map->GetWorld()->SetFogStart(event.values[0] / 1000.0f); map->GetWorld()->SetFogEnd(event.values[1] / 1000.0f);
        map->GetWorld()->SetFogFalloffExp(event.values[2] / 1000.0f); map->GetWorld()->SetFogActive((event.values[3] & 1) != 0);
        map->GetWorld()->SetFogCulling((event.values[3] & 2) != 0); break;
    case online::PresentationKind::Light: {
        iLight* light = map->GetWorld()->GetLight(event.text[0]);
        // "nome#n": la n-esima luce successiva con quel nome (vedi ReplicateLights).
        const size_t hash = event.text[0].find_last_of('#');
        if(!light && hash != tString::npos && hash + 1 < event.text[0].size() &&
           event.text[0].find_first_not_of("0123456789", hash + 1) == tString::npos && event.text[0].size() - hash <= 4) {
            const tString name = event.text[0].substr(0, hash); int wanted = std::atoi(event.text[0].c_str() + hash + 1);
            cLightListIterator lights = map->GetWorld()->GetLightIterator();
            while(lights.HasNext()) { iLight* candidate = lights.Next(); if(candidate->GetName() == name && wanted-- == 0) { light = candidate; break; } }
        }
        if(!light || (event.text[0].find("PlayerLantern") == 0 || event.text[0].find("PlayerDarknessAmbient") == 0)) break;
        light->SetFlickerActive(false); // replicate the host's actual flicker rather than a second random timer
        light->SetDiffuseColor(cColor(event.values[0] / 1000.0f, event.values[1] / 1000.0f, event.values[2] / 1000.0f, event.values[3] / 1000.0f));
        light->SetRadius(event.values[4] / 1000.0f); light->SetVisible((event.values[5] & 1) != 0); light->SetActive((event.values[5] & 2) != 0);
        if(!mLoggedLighting) { mLoggedLighting = true; NetLog("[NET/WORLD] Host scripted lighting applied"); }
        break;
    }
    case online::PresentationKind::Voice:
        gpBase->mpEffectHandler->GetPlayVoice()->AddVoice(event.text[0], event.text[1], event.text[2], event.text[3], event.values[5] != 0,
            cVector3f(event.values[0] / 1000.0f, event.values[1] / 1000.0f, event.values[2] / 1000.0f), event.values[3] / 1000.0f, event.values[4] / 1000.0f);
        break;
    case online::PresentationKind::StopVoice:
        gpBase->mpEffectHandler->GetPlayVoice()->StopVoices(event.values[0] / 1000.0f); break;
    case online::PresentationKind::Message:
        if(mSmokeSeconds && event.text[0] == "Online story relay test") NetLog("[NET/TEST] Host story message applied on client");
        gpBase->mpMessageHandler->SetMessage(cString::UTF8ToWChar(event.text[0]), event.values[0] / 1000.0f, 0); break;
    case online::PresentationKind::Note:
    case online::PresentationKind::Diary: {
        cLuxJournal* journal = gpBase->mpJournal;
        cLuxNote* note = NULL; cLuxDiary* diary = NULL; int index = 0;
        if(event.kind == online::PresentationKind::Note) note = journal->AddNote(event.text[0], event.text[1]);
        else diary = journal->AddDiary(event.text[0], event.text[1], index);
        if(event.values[0] > 0 && (note || diary)) {
            journal->SetActivePlayer(gpBase->mpPlayer); journal->SetShowOnBothPlayers(false); journal->SetPauseBothPlayers(false);
            gpBase->mpEngine->GetUpdater()->SetContainer("Journal"); journal->SetForceInstantExit(true);
            if(note) journal->OpenNote(note, event.values[0] >= 2); else journal->OpenDiary(diary, true);
        }
        break;
    }
    }
}
// 07_archives_cellar: reaching PastFirstGate slams the lever gate and locks the
// lever. The host moves one player through, back out, then the partner; the
// original callback (which also wakes waterlurker_2) must wait for both.
// AMNESIA_NET_TEST_LEVERS: il client afferra una leva e una ruota originali e
// le muove con il mouse, attraverso la rete (comandi e azione d'interazione
// come un giocatore vero). L'host misura lo stato reale della leva e l'angolo
// reale della ruota. Zona isolata, come la prova di comparsa.
namespace {
const cVector3f kLeverTestOrigin(100, 30, 100);
const cVector3f kLeverSpot = kLeverTestOrigin + cVector3f(0, .01f, 0);
const cVector3f kWheelSpot = kLeverTestOrigin + cVector3f(3, .01f, 0);
}
void cLuxNetwork::UpdateLeverTest(cLuxMap* map) {
    if(!map || IsClientReplica() || !mSession->Connected() || !mSession->IsWorldApplied(mEpoch) || !gpBase->mpPlayer2 || mLeverTestStage >= 4) return;
    const auto now = std::chrono::steady_clock::now();
    if(!mLeverTestAt.time_since_epoch().count()) { mLeverTestAt = now; return; }
    const float elapsed = std::chrono::duration<float>(now - mLeverTestAt).count();
    // AMNESIA_NET_TEST_LEVERS_LOCAL: riferimento senza rete, la stessa sequenza
    // eseguita dal giocatore dell'host in locale sulla stessa leva e ruota.
    const bool local = TestFlag("AMNESIA_NET_TEST_LEVERS_LOCAL");
    cLuxPlayer* partner = local ? gpBase->mpPlayer : gpBase->mpPlayer2;
    cLuxPlayer* bystander = local ? gpBase->mpPlayer2 : gpBase->mpPlayer;
    auto place = [&](cLuxPlayer* player, const cVector3f& feet) {
        player->GetCharacterBody()->SetFeetPosition(feet); player->GetCharacterBody()->SetForceVelocity(cVector3f(0,0,0));
    };
    if(mLeverTestStage == 0) {
        if(elapsed < 2) return;
        auto* world = map->GetPhysicsWorld();
        world->SetWorldSize(cVector3f(-200,-100,-200), cVector3f(200,100,200));
        auto* floor = world->CreateBody("online_qa_lever_floor", world->CreateBoxShape(cVector3f(10, .3f, 6), NULL));
        floor->SetMass(0); floor->SetPosition(kLeverTestOrigin + cVector3f(1.5f, -.15f, -1)); floor->SetCollideCharacter(true);
        // Come in 07_archives_cellar (lever_simple01_1): girata di 180° verso
        // il giocatore. Niente muro finto dietro: la maniglia lo attraversava
        // e la leva si incastrava anche per il giocatore locale.
        cMatrixf leverMatrix = cMath::MatrixRotateY(kPif); leverMatrix.SetTranslation(kLeverSpot + cVector3f(0, 1.1f, -.75f));
        map->CreateEntity("online_qa_lever", "entities/gameplay/lever_simple01/lever_simple01.ent", leverMatrix, cVector3f(1));
        map->CreateEntity("online_qa_wheel", "entities/gameplay/valve_iron/valve_iron.ent", cMath::MatrixTranslate(kWheelSpot + cVector3f(0, 1.1f, -.6f)), cVector3f(1));
        place(bystander, kLeverTestOrigin + cVector3f(-3, .01f, 3));
        place(partner, kLeverSpot);
        mLeverTestStage = 1; mLeverTestAt = now; mLeverMaxAngle = mWheelMaxAngle = 0; mLeverLimitSeconds = mLeverGrabSeconds = -1;
        NetLog("[NET/TEST] Lever fixture ready; partner placed at the lever");
        return;
    }
    auto* lever = static_cast<cLuxProp_Lever*>(map->GetEntityByName("online_qa_lever", eLuxEntityType_Prop));
    auto* wheel = static_cast<cLuxProp_Wheel*>(map->GetEntityByName("online_qa_wheel", eLuxEntityType_Prop));
    if(!lever || !wheel || !lever->GetBodyNum() || !wheel->GetBodyNum()) { NetLog("[NET/TEST] FAILED lever fixture missing"); mLeverTestStage = 4; return; }
    if(local && (mLeverTestStage == 1 || mLeverTestStage == 2)) DriveLeverLocally(map, partner, mLeverTestStage, gpBase->mpEngine->GetStepSize());
    if(mLeverTestStage == 1) {
        // Angolo percorso dalla leva: rotazione della maniglia (il corpo con
        // massa; il primo è la base fissa) rispetto all'inizio.
        iPhysicsBody* handle = lever->GetBody(0);
        for(int i = 0; i < lever->GetBodyNum(); ++i) if(lever->GetBody(i)->GetMass() > 0) { handle = lever->GetBody(i); break; }
        const cMatrixf current = handle->GetLocalMatrix();
        // Dalla presa in poi: appena creata la leva si assesta da sola.
        if(!mLeverHasStart && mLeverGrabSeconds >= 0) { mLeverStartUp = current.GetUp(); mLeverStartForward = current.GetForward(); mLeverHasStart = true; }
        if(!mLeverHasStart) { mLeverStartUp = current.GetUp(); mLeverStartForward = current.GetForward(); }
        const float dotUp = std::max(-1.0f, std::min(1.0f, cMath::Vector3Dot(mLeverStartUp, current.GetUp())));
        const float dotForward = std::max(-1.0f, std::min(1.0f, cMath::Vector3Dot(mLeverStartForward, current.GetForward())));
        mLeverMaxAngle = std::max(mLeverMaxAngle, cMath::ToDeg(std::max(std::acos(dotUp), std::acos(dotForward))));
        if(partner->GetCurrentState() == eLuxPlayerState_InteractLever && mLeverGrabSeconds < 0) {
            mLeverGrabSeconds = elapsed;
            NetLog("[NET/TEST] Partner grabbed the lever body=" + std::string(partner->GetBodyInFocus() ? partner->GetBodyInFocus()->GetName() : "none") +
                " mass=" + std::to_string(partner->GetBodyInFocus() ? partner->GetBodyInFocus()->GetMass() : -1.0f) + " stuck=" + std::to_string(lever->GetStuckState()));
        }
        if(int(elapsed * 2) != int(mLeverLastLog * 2)) {
            mLeverLastLog = elapsed;
            NetLog("[NET/TEST] Lever t=" + std::to_string(elapsed) + " state=" + std::to_string(lever->GetLeverState()) + " angle_deg=" + std::to_string(mLeverMaxAngle) +
                " handle_enabled=" + std::to_string(handle->GetEnabled() ? 1 : 0) + " partner_state=" + std::to_string(int(partner->GetCurrentState())) +
                " partner_look_mul=" + std::to_string(partner->GetLookSpeedMul()));
        }
        if(lever->GetLeverState() != 0 && mLeverGrabSeconds >= 0 && !(mLeverStatesSeen & (lever->GetLeverState() > 0 ? 2 : 1))) {
            mLeverStatesSeen |= lever->GetLeverState() > 0 ? 2 : 1;
            NetLog("[NET/TEST] Lever end reached state=" + std::to_string(lever->GetLeverState()) + " seconds_after_grab=" + std::to_string(elapsed - mLeverGrabSeconds));
        }
        if(lever->GetLeverState() != 0 && mLeverLimitSeconds < 0 && mLeverGrabSeconds >= 0) {
            mLeverLimitSeconds = elapsed - mLeverGrabSeconds;
            NetLog("[NET/TEST] Lever reached its limit state=" + std::to_string(lever->GetLeverState()) + " seconds_after_grab=" + std::to_string(mLeverLimitSeconds));
        }
        if(elapsed > 10) {
            const bool ok = mLeverGrabSeconds >= 0 && mLeverLimitSeconds >= 0;
            NetLog(std::string("[NET/TEST] ") + (ok ? "PASS" : "FAILED") + " client pulled the lever ends_reached=" + std::to_string((mLeverStatesSeen & 1) + ((mLeverStatesSeen >> 1) & 1)) + " grabbed=" + (mLeverGrabSeconds >= 0 ? "1" : "0") +
                " limit_seconds=" + std::to_string(mLeverLimitSeconds) + " max_angle_deg=" + std::to_string(mLeverMaxAngle));
            place(partner, kWheelSpot); mLeverTestStage = 2; mLeverTestAt = now; mWheelStartAngle = wheel->GetAngle(); mWheelGrabSeconds = -1;
            NetLog("[NET/TEST] Partner placed at the wheel");
        }
        return;
    }
    if(mLeverTestStage == 2) {
        mWheelMaxAngle = std::max(mWheelMaxAngle, std::fabs(cMath::ToDeg(wheel->GetAngle() - mWheelStartAngle)));
        if(partner->GetCurrentState() == eLuxPlayerState_InteractWheel && mWheelGrabSeconds < 0) {
            mWheelGrabSeconds = elapsed; NetLog("[NET/TEST] Partner grabbed the wheel");
        }
        if(elapsed > 10) {
            const bool ok = mWheelGrabSeconds >= 0 && mWheelMaxAngle >= 45;
            NetLog(std::string("[NET/TEST] ") + (ok ? "PASS" : "FAILED") + " client turned the wheel grabbed=" + (mWheelGrabSeconds >= 0 ? "1" : "0") +
                " max_angle_deg=" + std::to_string(mWheelMaxAngle));
            mLeverTestStage = 4;
        }
    }
}
// Host, riferimento locale: la stessa sequenza del client (mira, presa,
// movimento del mouse, rilascio) applicata direttamente al giocatore.
void cLuxNetwork::DriveLeverLocally(cLuxMap* map, cLuxPlayer* player, unsigned target, float timeStep) {
    if(target != unsigned(mLeverDriveTarget)) { mLeverDriveTarget = int(target); mLeverDriveTime = 0; mLeverDriveHeld = false; mLeverDriveDone = false; }
    if(mLeverDriveDone) return;
    auto* camera = player->GetCamera();
    iLuxEntity* entity = map->GetEntityByName(target == 1 ? "online_qa_lever" : "online_qa_wheel");
    auto* prop = entity && entity->GetEntityType() == eLuxEntityType_Prop ? static_cast<iLuxProp*>(entity) : NULL;
    if(!prop || !prop->GetBodyNum()) return;
    if(!mLeverDriveHeld) {
        iPhysicsBody* handle = prop->GetBody(prop->GetBodyNum()-1);
        const cVector3f aim = cMath::MatrixMul(handle->GetLocalMatrix(), handle->GetMassCentre()) - camera->GetPosition();
        camera->SetYaw(std::atan2(-aim.x, -aim.z)); camera->SetPitch(std::atan2(aim.y, std::sqrt(aim.x*aim.x + aim.z*aim.z)));
        player->GetCharacterBody()->SetYaw(camera->GetYaw());
        mLeverDriveTime += timeStep;
        if(mLeverDriveTime >= .5f) {
            if(player->GetCurrentState() == eLuxPlayerState_Normal) player->GetCurrentStateData()->Update(0);
            player->DoAction(eLuxPlayerAction_Interact, true); mLeverDriveHeld = true; mLeverDriveTime = 0;
            NetLog(std::string("[NET/TEST] Host (local reference) grabbing the ") + (target == 1 ? "lever" : "wheel") +
                " focus=" + (player->GetEntityInFocus() ? player->GetEntityInFocus()->GetName() : "none") +
                " body=" + (player->GetBodyInFocus() ? player->GetBodyInFocus()->GetName() : "none") +
                " camera_y=" + std::to_string(camera->GetPosition().y) + " pitch=" + std::to_string(camera->GetPitch()) + " state=" + std::to_string(int(player->GetCurrentState())));
        }
    } else if(mLeverDriveTime < 6.4f) {
        mLeverDriveTime += timeStep;
        const float t = mLeverDriveTime, amount = .02f;
        float dx = 0, dy = 0;
        if(target == 1) dy = t < 3.2f ? -amount : amount;
        else { dx = amount * std::cos(t * 4); dy = amount * std::sin(t * 4); }
        player->AddYaw(dx); player->AddPitch(dy);
    } else {
        player->DoAction(eLuxPlayerAction_Interact, false); mLeverDriveHeld = false; mLeverDriveDone = true;
    }
}
// Client: mira, afferra e muove il mouse come un giocatore, in base al punto
// in cui l'host lo ha messo (leva o ruota). Sostituisce l'input reale.
bool cLuxNetwork::UpdateLeverDrive(float timeStep) {
    cLuxPlayer* player = gpBase->mpPlayer;
    cLuxMap* map = gpBase->mpMapHandler->GetCurrentMap();
    if(!map || !player || !player->GetCharacterBody()) return true;
    const cVector3f feet = player->GetCharacterBody()->GetFeetPosition();
    auto near = [&](const cVector3f& spot) { cVector3f d = feet - spot; d.y = 0; return d.Length() < .5f; };
    const int target = near(kLeverSpot) ? 1 : near(kWheelSpot) ? 2 : 0;
    if(target != mLeverDriveTarget) {
        if(mLeverDriveHeld) { SendLocalAction(online::PlayerAction::Interact, false); mLeverDriveHeld = false; }
        mLeverDriveTarget = target; mLeverDriveTime = 0; mLeverDriveDone = false;
    }
    online::PlayerInput input; auto* camera = player->GetCamera();
    if(target && !mLeverDriveDone) {
        iLuxEntity* entity = map->GetEntityByName(target == 1 ? "online_qa_lever" : "online_qa_wheel");
        auto* prop = entity && entity->GetEntityType() == eLuxEntityType_Prop ? static_cast<iLuxProp*>(entity) : NULL;
        if(!mLeverDriveHeld) {
            // Mira alla maniglia (l'ultimo corpo) finché l'oggetto non è
            // arrivato e la mira è rimasta stabile per mezzo secondo.
            // Come un giocatore fermo davanti all'oggetto: dopo il
            // teletrasporto il corpo deve essere arrivato anche in altezza.
            const cVector3f spot = target == 1 ? kLeverSpot : kWheelSpot;
            if(!prop || !prop->GetBodyNum() || (feet - spot).Length() > .1f) {
                mLeverDriveTime = 0;
                mLeverDriveWait += timeStep;
                if(mLeverDriveWait > 1) { mLeverDriveWait = 0; NetLog("[NET/TEST] Lever drive waiting feet=" + std::to_string(feet.x) + "," + std::to_string(feet.y) + "," + std::to_string(feet.z) +
                    " spot=" + std::to_string(spot.x) + "," + std::to_string(spot.y) + "," + std::to_string(spot.z) + " prop=" + std::to_string(prop ? 1 : 0)); }
            }
            else {
                // Al centro della maniglia (l'ultimo corpo): l'origine del corpo
                // è sul perno, vicino alla base fissa.
                // Centro di massa dalla matrice del corpo: la posa che si vede a
                // schermo (il volume di una copia mossa dalla rete può essere vecchio).
                iPhysicsBody* handle = prop->GetBody(prop->GetBodyNum()-1);
                const cVector3f aim = cMath::MatrixMul(handle->GetLocalMatrix(), handle->GetMassCentre()) - camera->GetPosition();
                camera->SetYaw(std::atan2(-aim.x, -aim.z)); camera->SetPitch(std::atan2(aim.y, std::sqrt(aim.x*aim.x + aim.z*aim.z)));
                mLeverDriveTime += timeStep;
                if(mLeverDriveTime >= .5f) {
                    SendLocalAction(online::PlayerAction::Interact, true); mLeverDriveHeld = true; mLeverDriveTime = 0;
                    NetLog(std::string("[NET/TEST] Client grabbing the ") + (target == 1 ? "lever" : "wheel") + " camera_y=" + std::to_string(camera->GetPosition().y) +
                        " pitch=" + std::to_string(camera->GetPitch()));
                }
            }
        } else if(mLeverDriveTime < 6.4f) {
            // Quello che il giocatore vede: rotazione della copia locale.
            // La rotazione massima fra tutti i corpi della copia (la parte
            // mobile non è sempre l'ultimo corpo: nella ruota c'è il supporto).
            if(prop && prop->GetBodyNum()) {
                if(!mLeverSeenStartValid) {
                    mLeverSeenStarts.clear();
                    for(int i = 0; i < prop->GetBodyNum(); ++i) mLeverSeenStarts.push_back(prop->GetBody(i)->GetLocalMatrix());
                    mLeverSeenStartValid = true; mLeverSeenMax = 0;
                }
                for(int i = 0; i < prop->GetBodyNum() && size_t(i) < mLeverSeenStarts.size(); ++i) {
                    const cMatrixf seen = prop->GetBody(i)->GetLocalMatrix();
                    const float up = std::max(-1.0f, std::min(1.0f, cMath::Vector3Dot(mLeverSeenStarts[i].GetUp(), seen.GetUp())));
                    const float right = std::max(-1.0f, std::min(1.0f, cMath::Vector3Dot(mLeverSeenStarts[i].GetRight(), seen.GetRight())));
                    mLeverSeenMax = std::max(mLeverSeenMax, cMath::ToDeg(std::max(std::acos(up), std::acos(right))));
                }
            }
            // Movimento del mouse di un giocatore: 0,02 rad per tick (circa
            // 1,2 rad/s). Leva: giù per 3,2 s, poi su; ruota: cerchi.
            mLeverDriveTime += timeStep;
            const float t = mLeverDriveTime, amount = .02f;
            float dx = 0, dy = 0;
            if(target == 1) dy = t < 3.2f ? -amount : amount; // tira giù fino in fondo, poi su
            else { dx = amount * std::cos(t * 4); dy = amount * std::sin(t * 4); }
            input.lookYaw = int16_t(dx * 10000); input.lookPitch = int16_t(dy * 10000);
        } else {
            SendLocalAction(online::PlayerAction::Interact, false); mLeverDriveHeld = false; mLeverDriveDone = true;
            NetLog(std::string("[NET/TEST] Client released the ") + (target == 1 ? "lever" : "wheel"));
            // Leva: almeno 20° visti sul client; ruota: almeno 45°.
            const bool seenOk = mLeverSeenMax >= (target == 1 ? 20.0f : 45.0f);
            NetLog(std::string("[NET/TEST] ") + (seenOk ? "PASS" : "FAILED") + " client sees the " + (target == 1 ? "lever" : "wheel") +
                " move max_angle_deg=" + std::to_string(mLeverSeenMax));
            mLeverSeenStartValid = false;
        }
    }
    const float yaw = camera->GetYaw();
    input.yaw = int16_t(std::atan2(std::sin(yaw), std::cos(yaw)) * 1000);
    input.pitch = int16_t(std::max(-1.571f, std::min(1.571f, camera->GetPitch())) * 1000);
    SendLocalInput(input, timeStep);
    return true;
}
void cLuxNetwork::UpdateGateTest(cLuxMap* map) {
    if(!map || IsClientReplica() || !mSession->Connected() || !mSession->IsWorldApplied(mEpoch) || !gpBase->mpPlayer2 || mGateTestStage >= 4) return;
    auto* area = static_cast<iLuxArea*>(map->GetEntityByName("PastFirstGate", eLuxEntityType_Area));
    iLuxEntity* lurker = map->GetEntityByName("waterlurker_2");
    if(!area || !lurker) { NetLog("[NET/TEST] FAILED gate fixture missing on " + map->GetName()); mGateTestStage = 4; return; }
    const auto now = std::chrono::steady_clock::now();
    auto place = [&](cLuxPlayer* player, const cVector3f& feet) {
        player->GetCharacterBody()->SetFeetPosition(feet); player->GetCharacterBody()->SetForceVelocity(cVector3f(0,0,0));
    };
    auto elapsed = [&](int ms) { return now - mGateTestAt >= std::chrono::milliseconds(ms); };
    if(mGateTestStage == 0) {
        if(!mGateTestAt.time_since_epoch().count()) { mGateTestAt = now; return; }
        if(!elapsed(2000)) return;
        if(lurker->IsActive()) { NetLog("[NET/TEST] FAILED gate fixture already triggered"); mGateTestStage = 4; return; }
        mGateTestHostStart = gpBase->mpPlayer->GetCharacterBody()->GetFeetPosition();
        place(gpBase->mpPlayer, area->GetPosition());
        NetLog("[NET/TEST] Host player moved past the lever gate; partner still outside");
        mGateTestStage = 1; mGateTestAt = now;
    } else if(mGateTestStage == 1 && elapsed(1500)) {
        if(lurker->IsActive()) { NetLog("[NET/TEST] FAILED gate closed while the partner was outside"); mGateTestStage = 4; return; }
        NetLog("[NET/TEST] PASS gate stays open while one player is past it");
        place(gpBase->mpPlayer, mGateTestHostStart); // leaving again must not reset the latch
        mGateTestStage = 2; mGateTestAt = now;
    } else if(mGateTestStage == 2 && elapsed(500)) {
        place(gpBase->mpPlayer2, area->GetPosition());
        NetLog("[NET/TEST] Partner moved past the lever gate");
        mGateTestStage = 3; mGateTestAt = now;
    } else if(mGateTestStage == 3 && elapsed(1500)) {
        NetLog(lurker->IsActive() ? "[NET/TEST] PASS gate closes once both players passed" : "[NET/TEST] FAILED gate did not close after both players passed");
        mGateTestStage = 4;
    }
}
// 80 props move every tick, more than the 64 entity messages a tick may carry,
// and one late-created target moves once. Before fair scheduling the target sat
// behind the movers forever (the "door still closed on the client" report).
void cLuxNetwork::UpdateFairnessTest(cLuxMap* map) {
    if(!map || !mSession->Connected() || !mSession->IsWorldApplied(mEpoch) || mFairnessTestStage >= 3) return;
    const auto now = std::chrono::steady_clock::now();
    if(!mFairnessTestAt.time_since_epoch().count()) { mFairnessTestAt = now; return; }
    const cVector3f origin(100, 30, 100);
    if(IsClientReplica()) {
        iLuxEntity* target = map->GetEntityByName("online_qa_fair_target");
        if(!target || target->GetEntityType() != eLuxEntityType_Prop || !static_cast<iLuxProp*>(target)->GetBodyNum()) return;
        const float x = static_cast<iLuxProp*>(target)->GetBody(0)->GetLocalPosition().x;
        if(mFairnessTestStage == 0) { mFairnessTestStage = 1; return; }
        if(x > origin.x + 1.5f) { NetLog("[NET/TEST] PASS late entity update reached client despite 80 moving props"); mFairnessTestStage = 3; }
        return;
    }
    const float elapsed = std::chrono::duration<float>(now - mFairnessTestAt).count();
    if(mFairnessTestStage == 0 && elapsed > 2) {
        map->GetPhysicsWorld()->SetWorldSize(cVector3f(-200,-100,-200), cVector3f(200,100,200));
        for(int i = 0; i < 80; ++i)
            map->CreateEntity("online_qa_fair_mover_" + std::to_string(i), "entities/item/tinderbox/tinderbox.ent",
                cMath::MatrixTranslate(origin + cVector3f(float(i % 10) * 0.5f, 2, float(i / 10) * 0.5f)), cVector3f(1));
        map->CreateEntity("online_qa_fair_target", "entities/item/tinderbox/tinderbox.ent", cMath::MatrixTranslate(origin), cVector3f(1));
        mFairnessTestStage = 1;
        NetLog("[NET/TEST] Host spawned 80 movers and a late target");
    }
    if(mFairnessTestStage >= 1) {
        for(int i = 0; i < 80; ++i) {
            auto* mover = static_cast<iLuxProp*>(map->GetEntityByName("online_qa_fair_mover_" + std::to_string(i), eLuxEntityType_Prop));
            if(mover && mover->GetBodyNum())
                mover->GetBody(0)->SetPosition(origin + cVector3f(float(i % 10) * 0.5f, 2 + 0.3f * std::sin(elapsed * 6 + i), float(i / 10) * 0.5f));
        }
    }
    if(mFairnessTestStage == 1 && elapsed > 6) {
        auto* target = static_cast<iLuxProp*>(map->GetEntityByName("online_qa_fair_target", eLuxEntityType_Prop));
        if(target && target->GetBodyNum()) {
            target->GetBody(0)->SetMass(0); target->GetBody(0)->SetPosition(origin + cVector3f(2, 0, 0));
            NetLog("[NET/TEST] Host moved the late target once");
        }
        mFairnessTestStage = 2;
    }
}
// A late-campaign save had item images like graphics/item/graphics/item/.../lantern.tga,
// one prefix per save/load, and bucket_of_tar_1 kept an authoring drive path; either
// made the inventory unsendable and the client never finished loading 22_torture_chancel.
void cLuxNetwork::UpdateItemPathTest() {
    if(!mSession->Connected() || !mSession->IsWorldApplied(mEpoch) || mItemPathTestDone) return;
    const tString expected = "graphics/item/lantern.tga";
    if(IsClientReplica()) {
        cLuxInventory_Item* item = gpBase->mpInventory->GetItem("online_qa_inflated_item");
        cLuxInventory_Item* tar = gpBase->mpInventory->GetItem("online_qa_bucket_of_tar");
        if(!item || !tar) return;
        mItemPathTestDone = true;
        NetLog(std::string("[NET/TEST] ") + (item->GetImageName() == expected ? "PASS" : "FAILED") +
            " client received item restored from an inflated save path; image=" + item->GetImageName());
        NetLog(std::string("[NET/TEST] ") + (tar->GetImageName() == "graphics/item/bucket_of_tar.tga" ? "PASS" : "FAILED") +
            " client received the original bucket_of_tar.ent item; image=" + tar->GetImageName());
        return;
    }
    // The original entity, given as 22_torture_chancel's GiveItemFromFile does.
    cLuxMap* map = gpBase->mpMapHandler->GetCurrentMap();
    if(!map) return;
    map->ResetLatestEntity();
    map->CreateEntity("online_qa_bucket_of_tar", "bucket_of_tar.ent", cMatrixf::Identity, 1);
    iLuxEntity* tar = map->GetLatestEntity();
    if(tar && tar->GetEntityType() == eLuxEntityType_Prop && static_cast<iLuxProp*>(tar)->GetPropType() == eLuxPropType_Item) {
        auto* prop = static_cast<cLuxProp_Item*>(tar);
        gpBase->mpInventory->AddItem("online_qa_bucket_of_tar", prop->GetItemType(), prop->GetSubItemTypeName(), prop->GetImageFile(), prop->GetAmount(), "", "");
        NetLog("[NET/TEST] Host gave bucket_of_tar.ent with ImageFile=" + prop->GetImageFile());
    }
    if(tar) map->DestroyEntity(tar);
    tString inflated;
    for(int i = 0; i < 80; ++i) inflated += "graphics/item/";
    // As saved for bucket_of_tar_1, whose .ent carries Frictional's authoring path.
    cLuxInventory_Item* item = gpBase->mpInventory->AddItem("online_qa_inflated_item", eLuxItemType_Puzzle, "online_qa_inflated_item",
        inflated + "F:/Amnesia/redist/graphics/item/lantern.tga", 0, "", "");
    mItemPathTestDone = true;
    NetLog(std::string("[NET/TEST] Host restored item from an inflated save path; image=") + (item ? item->GetImageName() : tString("none")));
}
// A real door swung by physics, as scripts open doors with an impulse. It sits
// outside the map so only its hinge touches it; both roles extend the physics
// world to it because the client simulates replicated props too.
void cLuxNetwork::UpdateBreakHeldTest(cLuxMap* map) {
    if(!map || IsClientReplica() || !mSession->Connected() || !mSession->IsWorldApplied(mEpoch) || mBreakHeldStage == 3) return;
    const std::string name = std::getenv("AMNESIA_NET_TEST_BREAK_HELD");
    const float elapsed = std::chrono::duration<float>(std::chrono::steady_clock::now() - mSmokeStart).count();
    cLuxPlayer* players[4]; const int count = CoopPlayers(players, 4);
    cLuxPlayer* guest = count > 1 ? players[1] : NULL;
    auto* prop = static_cast<iLuxProp*>(map->GetEntityByName(name, eLuxEntityType_Prop));
    if(!guest || elapsed < 20) return;
    if(mBreakHeldStage == 0) {
        iPhysicsBody* body = prop ? prop->GetMainBody() : NULL;
        if(!body || prop->GetPropType() != eLuxPropType_Object) { NetLog("[NET/TEST] FAILED held break: missing prop " + name); mBreakHeldStage = 3; return; }
        // Come cLuxProp_Object::OnInteract, che agisce sul giocatore corrente.
        // Un oggetto in mano segue il giocatore: l'urna esce così dalla sua area ed
        // è lo script della mappa a romperla.
        if(!body->GetJointNum()) body->SetPosition(guest->GetCamera()->GetPosition() + guest->GetCamera()->GetForward());
        cLuxPlayerStateVars::SetupInteraction(body, body->GetLocalPosition());
        mBreakHeldState = body->GetJointNum() ? eLuxPlayerState_InteractSlide : eLuxPlayerState_InteractGrab;
        guest->ChangeState(eLuxPlayerState(mBreakHeldState));
        mBreakHeldAt = elapsed; mBreakHeldStage = 1;
    } else if(mBreakHeldStage == 1 && elapsed - mBreakHeldAt >= 1) {
        if(!prop) { NetLog("[NET/TEST] The map script broke " + name + " while the guest held it"); mBreakHeldAt = elapsed; mBreakHeldStage = 2; return; }
        const bool held = guest->GetCurrentState() == mBreakHeldState;
        NetLog(std::string("[NET/TEST] ") + (held && prop ? "Guest holds " + name + "; breaking it" : "FAILED held break: guest let go too early"));
        if(prop) prop->SetHealth(0); // SetPropHealth(asParent, 0) nella mappa
        mBreakHeldAt = elapsed; mBreakHeldStage = 2;
    } else if(mBreakHeldStage == 2 && elapsed - mBreakHeldAt >= 3) {
        const bool freed = guest->GetCurrentState() == eLuxPlayerState_Normal;
        NetLog(std::string("[NET/TEST] ") + (freed && !prop ? "PASS held break: prop gone, guest back to normal" : "FAILED held break: guest still holds a destroyed prop"));
        mBreakHeldStage = 3;
    }
}
void cLuxNetwork::UpdateDoorTest(cLuxMap* map) {
    if(!map || !mSession->Connected() || !mSession->IsWorldApplied(mEpoch) || mDoorTestStage == 5) return;
    iPhysicsWorld* physics = map->GetPhysicsWorld();
    if(mDoorTestStage == 0) {
        const cVector3f min = physics->GetWorldSizeMin(), max = physics->GetWorldSizeMax();
        mDoorTestOrigin = cVector3f(max.x + 20, (min.y + max.y) / 2, max.z + 20);
        physics->SetWorldSize(min, max + cVector3f(40, 0, 40));
        mDoorTestStage = 1;
    }
    const float elapsed = std::chrono::duration<float>(std::chrono::steady_clock::now() - mSmokeStart).count();
    auto* door = static_cast<cLuxProp_SwingDoor*>(map->GetEntityByName("online_qa_physics_door", eLuxEntityType_Prop));
    if(door && door->GetPropType() != eLuxPropType_SwingDoor) door = NULL;
    // Body 0 is the static frame; the leaf is the body with mass.
    iPhysicsBody* leaf = NULL;
    for(int i = 0; door && i < door->GetBodyNum(); ++i) if(door->GetBody(i)->GetMass() > 0) leaf = door->GetBody(i);
    if(!leaf) door = NULL;
    auto yaw = [&]() { const cVector3f r = leaf->GetLocalMatrix().GetRight(); return cMath::ToDeg(std::atan2(r.z, r.x)); };
    auto push = [&](float direction) { leaf->AddImpulse(leaf->GetLocalMatrix().GetForward() * leaf->GetMass() * 0.3f * direction); };
    if(IsClientReplica()) {
        // The resting pose is read before the host breaks the door at 30 s.
        if(door && elapsed >= 26 && elapsed < 27) mDoorTestYaw = yaw();
        // The debris has LifeLength 4: the host removes it again after four seconds.
        if(map->GetEntityByName("online_qa_physics_door_broken")) mDoorTestDebrisSeen = true;
        if(elapsed < 45) return;
        if(door) NetLog("[NET/TEST] Door pose role=client yaw=" + std::to_string(mDoorTestYaw) + " closed=" + std::to_string(door->GetClosed() ? 1 : 0));
        else NetLog("[NET/TEST] FAILED door: replica missing");
        if(door) NetLog("[NET/TEST] Door broken role=client broken=" + std::to_string(door->IsBroken() ? 1 : 0) + " leaf_active=" + std::to_string(leaf->IsActive() ? 1 : 0) +
            " debris=" + std::to_string(mDoorTestDebrisSeen ? 1 : 0));
        mDoorTestStage = 5;
        return;
    }
    if(mDoorTestStage == 1 && elapsed >= 15) {
        map->CreateEntity("online_qa_physics_door", "entities/door/castle/castle.ent", cMath::MatrixTranslate(mDoorTestOrigin), cVector3f(1));
        mDoorTestStage = 2;
    } else if(mDoorTestStage == 2 && elapsed >= 17 && door) {
        // As the maps' scripts do: unlatch and disable auto-close, then push
        // for a moment (the sticky hinge stops a single impulse at the frame).
        mDoorTestYaw = yaw(); mDoorTestPushAt = elapsed;
        door->SetDisableAutoClose(true); door->SetClosed(false, false);
        NetLog("[NET/TEST] Host pushing physics door closed_yaw=" + std::to_string(mDoorTestYaw));
        mDoorTestStage = 3;
    } else if(mDoorTestStage == 3 && door) {
        if(elapsed - mDoorTestPushAt < 0.6f) push(mDoorTestDirection);
        else if(elapsed - mDoorTestPushAt >= 4) {
            // The hinge opens one way only; if the push hit the stop, push back.
            if(std::fabs(yaw() - mDoorTestYaw) < 15 && mDoorTestDirection > 0) {
                mDoorTestDirection = -1; mDoorTestPushAt = elapsed;
                NetLog("[NET/TEST] Host pushing physics door the other way");
            } else mDoorTestStage = 4;
        }
    } else if(mDoorTestStage == 4 && elapsed >= 26 && door) {
        NetLog("[NET/TEST] Door pose role=host yaw=" + std::to_string(yaw()) + " closed=" + std::to_string(door->GetClosed() ? 1 : 0) +
            " opened_deg=" + std::to_string(std::fabs(yaw() - mDoorTestYaw)));
        mDoorTestStage = 6;
    } else if(mDoorTestStage == 6 && elapsed >= 30 && door) {
        // As a grunt bashing it or SetPropHealth(door, 0) in a map script.
        door->SetHealth(0);
        NetLog("[NET/TEST] Door broken role=host broken=" + std::to_string(door->IsBroken() ? 1 : 0) + " leaf_active=" + std::to_string(leaf->IsActive() ? 1 : 0) +
            " debris=" + std::to_string(map->GetEntityByName("online_qa_physics_door_broken") ? 1 : 0));
        mDoorTestStage = 5;
    }
}
// Field diagnostics for client reports that the local tests do not reproduce
// (2026-10-22: rubber banding at 40-50 ms, own lantern on but not lighting).
// Both are rate-limited and describe the state, so the next hpl.log shows why.
void cLuxNetwork::DiagnoseLocalReplica(const online::PlayerState& local, std::chrono::steady_clock::time_point now) {
    const cVector3f feet(local.x / 1000.0f, local.y / 1000.0f, local.z / 1000.0f);
    const bool movable = (local.flags & 4) && !(local.flags & (8 | 16 | 32));
    if(mHasLastLocalFeet && movable) {
        const float dx = feet.x - mLastLocalFeet.x, dz = feet.z - mLastLocalFeet.z;
        const float jump = std::sqrt(dx * dx + dz * dz);
        // Running covers ~0.08 m per frame; over 0.35 m in a frame is a visible
        // snap. Teleports beyond 5 m are intended and snap by design.
        if(jump > 0.35f && jump < 5.0f && now - mLastSnapLogAt >= std::chrono::seconds(2)) {
            mLastSnapLogAt = now;
            const auto poseAge = mSnapshots.empty() ? 0 : std::chrono::duration_cast<std::chrono::milliseconds>(now - mSnapshots.back().received).count();
            NetLog("[NET/DIAG] Local position snapped " + std::to_string(int(jump * 1000)) + " mm; pending_inputs=" +
                std::to_string(mPrediction.Pending()) + " rtt_ms=" + std::to_string(mSession->Ping()) +
                " pose_age_ms=" + std::to_string(poseAge) + " vertical_pending=" + std::to_string(mVerticalPrediction.Pending() ? 1 : 0));
        }
    }
    mLastLocalFeet = feet; mHasLastLocalFeet = true;

    auto* lantern = gpBase->mpPlayer->GetHelperLantern();
    if(!lantern->IsActive()) { mLanternDarkSince = {}; return; }
    auto* light = lantern->GetLight();
    auto* hands = gpBase->mpPlayer->GetHands();
    auto* held = hands ? hands->GetCurrentHandObject() : NULL;
    const bool lit = light && light->GetDiffuseColor().r > 0.01f;
    const bool inHand = held && held->GetName() == "lantern";
    if(lit && inHand) { mLanternDarkSince = {}; return; }
    if(!mLanternDarkSince.time_since_epoch().count()) { mLanternDarkSince = now; return; }
    if(now - mLanternDarkSince < std::chrono::milliseconds(1500) || now - mLanternDiagAt < std::chrono::seconds(10)) return;
    mLanternDiagAt = now;
    NetLog("[NET/DIAG] Own lantern active but lit=" + std::to_string(lit) + " in_hand=" + std::to_string(inHand) +
        " held=" + (held ? held->GetName() : std::string("none")) + " light_r=" + std::to_string(light ? light->GetDiffuseColor().r : -1) +
        " oil=" + std::to_string(gpBase->mpPlayer->GetLampOil()) + " state=" + std::to_string(int(gpBase->mpPlayer->GetCurrentState())) +
        " player_active=" + std::to_string(gpBase->mpPlayer->IsActive()));
}
// The host's map load freezes the client's world; say so instead of leaving a
// still picture that looks like a crash. Also covers a host that stopped
// sending without a load notice. The client's own load has its load screen.
void cLuxNetwork::OnDraw(float afFrameTime) {
    mFrameTimeAvg = mFrameTimeAvg <= 0 ? afFrameTime : mFrameTimeAvg * 0.95f + afFrameTime * 0.05f;
    if(mSession->GetRole() != online::Role::Offline && gpBase->mpGameHudSet && gpBase->mpDefaultFont && gpBase->mpMapHandler->GetCurrentMap() &&
        gpBase->mpEngine->GetUpdater()->GetCurrentContainerName() == "Default") {
        DrawCompanions();
        if(mOverlayOn) DrawNetOverlay();
    }
    if(!IsClientReplica() || mClientLoadScreen || !mSession->Connected() || !gpBase->mpGameHudSet || !gpBase->mpDefaultFont ||
        !gpBase->mpMapHandler->GetCurrentMap()) return;
    const wchar_t* text = NULL;
    const bool italian = ItalianText();
    if(mSession->Loading()) text = italian ? _W("L'host sta caricando la mappa...") : _W("The host is loading the map...");
    else if(mSession->ApplicationAgeMs() > 1500) text = italian ? _W("In attesa dell'host...") : _W("Waiting for the host...");
    if(!text) return;
    gpBase->mpGameHudSet->DrawFont(gpBase->mpDefaultFont, cVector3f(400, 540, 30), cVector2f(18, 18), cColor(0.9f, 0.9f),
        eFontAlign_Center, eGuiMaterial_FontNormal, text);
    if(mSmokeSeconds && !mTestNoticeLogged[mSession->Loading() ? 0 : 1]) {
        mTestNoticeLogged[mSession->Loading() ? 0 : 1] = true;
        NetLog(mSession->Loading() ? "[NET/TEST] Client showed host loading notice" : "[NET/TEST] Client showed waiting for host notice");
    }
}
// Regressions for the 2026-10-21 report. The host starts a real flashback (the
// client must show its sepia) and exercises the GUI use-after-free paths that
// used to crash in cGuiSet::RenderClipRegion; the PowerShell side also requires
// the GuiSet warnings that prove the dead elements were skipped.
void cLuxNetwork::UpdateFlashbackTest(cLuxMap* map) {
    if(!IsClientReplica() && mFlashbackTestStage >= 1 && !mFlashbackSlowLogged && gpBase->mpPlayer2) {
        if(gpBase->mpPlayer2->GetEventMoveSpeedMul() < 0.99f) { mFlashbackSlowLogged = true; NetLog("[NET/TEST] PASS flashback slows the remote player too"); }
        else if(std::chrono::steady_clock::now() - mFlashbackTestAt > std::chrono::seconds(25)) { mFlashbackSlowLogged = true; NetLog("[NET/TEST] FAILED flashback did not slow the remote player"); }
    }
    if(!map || !mSession->Connected() || !mSession->IsWorldApplied(mEpoch) || !gpBase->mpPlayer2 || mFlashbackTestStage >= 3) return;
    const auto now = std::chrono::steady_clock::now();
    if(!mFlashbackTestAt.time_since_epoch().count()) { mFlashbackTestAt = now; return; }
    if(IsClientReplica()) {
        if(gpBase->mpEffectHandler->GetSepiaColor()->GetAmount() > 0.5f) {
            NetLog("[NET/TEST] PASS flashback sepia applied on client");
            mFlashbackTestStage = 3;
        }
        return;
    }
    cGui* gui = gpBase->mpEngine->GetGui();
    cGuiSet* hud = gpBase->mpGameHudSet;
    if(mFlashbackTestStage == 0) {
        if(now - mFlashbackTestAt < std::chrono::seconds(2)) return;
        // 1. A caller that keeps drawing after DestroyGfx (drawn below for 30 frames).
        mTestDeadGfx = gui->CreateGfxFilledRect(cColor(1,1), eGuiMaterial_Alpha);
        hud->DrawGfx(mTestDeadGfx, cVector3f(10,10,5), cVector2f(4,4), cColor(1,1));
        gui->DestroyGfx(mTestDeadGfx);
        // 2. A font destroyed after its text was queued: glyphs die before Render.
        auto* fonts = gpBase->mpEngine->GetResources()->GetFontManager();
        if(iFontData* font = fonts->CreateFontData("viewer.fnt")) {
            hud->DrawFont(font, cVector3f(10,30,5), cVector2f(12,12), cColor(1,1), _W("online font regression"));
            fonts->Destroy(font);
        }
        // 3. The held item is removed under the use-item state (partner consumed it).
        cLuxPlayer* holder = gpBase->mpPlayer;
        cLuxInventory_Item* item = gpBase->mpInventory->AddItem("online_test_held_item", eLuxItemType_Puzzle, "", "potion_health.tga", 0, "", "");
        if(item) {
            cLuxPlayerStateVars::SetupUseItem(item);
            holder->ChangeState(eLuxPlayerState_UseItem);
            gpBase->mpInventory->RemoveItem(item);
            NetLog(holder->GetCurrentState() == eLuxPlayerState_UseItem ? "[NET/TEST] FAILED held item removed while still in use" :
                "[NET/TEST] PASS removing a held item returns its holder to normal");
        } else NetLog("[NET/TEST] FAILED held item fixture");
        // 4. A real flashback from the campaign data.
        holder->GetHelperFlashback()->Start("CH01L02_JourneyToSanctum01.flash", "");
        NetLog("[NET/TEST] Host flashback started");
        mFlashbackTestStage = 1; mTestDeadGfxFrames = 0;
    } else if(mFlashbackTestStage == 1) {
        // The deferred delete has run after the first frame: these draws reach a
        // freed element unless DrawGfx rejects it.
        hud->DrawGfx(mTestDeadGfx, cVector3f(10,10,5), cVector2f(4,4), cColor(1,1));
        if(++mTestDeadGfxFrames >= 30) {
            NetLog("[NET/TEST] PASS destroyed GUI element drawn for 30 frames without crashing");
            mTestDeadGfx = NULL; mFlashbackTestStage = 3;
        }
    }
}
void cLuxNetwork::UpdateStairsTest(cLuxMap* map,float dt) {
    if(!map || !mSession->Connected() || !mSession->IsWorldApplied(mEpoch) || !gpBase->mpPlayer2) return;
    if(!mStairsBuilt) {
        auto* world=map->GetPhysicsWorld();
        world->SetWorldSize(cVector3f(-200,-100,-200),cVector3f(200,100,200));
        auto box=[&](const char* name,cVector3f size,cVector3f position) {
            auto* shape=world->CreateBoxShape(size,NULL);
            auto* body=world->CreateBody(name,shape);
            body->SetMass(0); body->SetPosition(position); body->SetCollideCharacter(true);
            if(auto* material=world->GetMaterialFromName("Glass")) body->SetMaterial(material);
        };
        box("online_qa_stair_floor",cVector3f(10,.3f,20),mStairsOrigin+cVector3f(0,-.15f,-3));
        for(int i=1;i<=8;++i) {
            const std::string name="online_qa_stair_"+std::to_string(i);
            box(name.c_str(),cVector3f(2,i*.15f,.5f),mStairsOrigin+cVector3f(0,i*.075f,-.75f-i*.5f));
        }
        box("online_qa_stair_landing",cVector3f(2,1.2f,2),mStairsOrigin+cVector3f(0,.6f,-6));
        mStairsBuilt=true;
        if(!IsClientReplica()) {
            auto* host=gpBase->mpPlayer; auto* peer=gpBase->mpPlayer2;
            host->GetCharacterBody()->SetFeetPosition(mStairsOrigin+cVector3f(3,0,0));
            peer->GetCharacterBody()->SetFeetPosition(mStairsOrigin);
            peer->GetCharacterBody()->SetForceVelocity(cVector3f(0,0,0));
            peer->GetCharacterBody()->SetYaw(0); peer->GetCamera()->SetYaw(0);
            cLuxSoundExtraData data; data.mfVolume=99; data.mfMaxDistance=99;
            const bool played=gpBase->mpHelpFuncs->PlayGuiSoundData("online_qa_missing_step",eSoundEntryType_World,1,eSoundEntityType_Main,true,&data);
            const bool safe=!played && data.mfVolume==0 && data.mfMaxDistance==0 && data.mpSoundEntry==NULL;
            NetLog(std::string("[NET/TEST] ")+(safe?"PASS missing footstep data safely initialized":"FAILED stairs missing sound safety"));
        }
    }
    if(!IsClientReplica()) {
        const auto feet=gpBase->mpPlayer2->GetCharacterBody()->GetFeetPosition();
        mStairsApex=std::max(mStairsApex,feet.y-mStairsOrigin.y);
        if(!mStairsHostPassed && mStairsApex>1 && feet.z>mStairsOrigin.z-.15f && std::fabs(feet.y-mStairsOrigin.y)<.06f) {
            mStairsHostPassed=true; NetLog("[NET/TEST] PASS host authoritative stair ascent and descent apex="+std::to_string(mStairsApex));
        }
        return;
    }
    auto* player=gpBase->mpPlayer; auto* body=player->GetCharacterBody();
    const auto feet=body->GetFeetPosition();
    online::PlayerInput input; input.yaw=0;
    const float yaw=player->GetCamera()->GetYaw();
    const float add=std::atan2(std::sin(-yaw),std::cos(-yaw));
    player->AddYaw(add); input.lookYaw=int16_t(add*10000);
    if(mStairsStage==0 && (feet-mStairsOrigin).Length()<.05f) {
        mStairsStage=1; mStairsAge=0; mStairsPrevious=feet;
    }
    if(mStairsStage>0 && mStairsStage<5) {
        mStairsAge+=dt;
        mStairsApex=std::max(mStairsApex,feet.y-mStairsOrigin.y);
        mStairsMaxStep=std::max(mStairsMaxStep,std::fabs(feet.y-mStairsPrevious.y));
        const float reverse=mStairsStage==1?feet.z-mStairsPrevious.z:mStairsStage==3?mStairsPrevious.z-feet.z:0;
        mStairsMaxReverse=std::max(mStairsMaxReverse,reverse);
        mStairsPrevious=feet;
        if(mStairsStage==1) {
            input.forward=1000;
            if(feet.z<mStairsOrigin.z-5.6f) {mStairsStage=2;mStairsAge=0;input.forward=0;}
        } else if(mStairsStage==2 && mStairsAge>1) {mStairsStage=3;mStairsAge=0;}
        else if(mStairsStage==3) {
            input.forward=-1000;
            if(feet.z>mStairsOrigin.z) {mStairsStage=4;mStairsAge=0;input.forward=0;}
        } else if(mStairsStage==4 && mStairsAge>1) {
            const bool ok=mStairsApex>1 && std::fabs(feet.y-mStairsOrigin.y)<.06f && mStairsMaxStep<.12f && mStairsMaxReverse<.12f;
            NetLog(std::string("[NET/TEST] ")+(ok?"PASS client stair ascent and descent":"FAILED stairs client motion")+
                " apex="+std::to_string(mStairsApex)+" final_height="+std::to_string(feet.y-mStairsOrigin.y)+" max_vertical_step="+std::to_string(mStairsMaxStep)+" max_reverse="+std::to_string(mStairsMaxReverse));
            mStairsStage=5;
        }
        if(mStairsAge>15) {NetLog("[NET/TEST] FAILED stairs traversal timeout stage="+std::to_string(mStairsStage));mStairsStage=5;input.forward=0;}
    }
    SendLocalInput(input,dt);
}
void cLuxNetwork::UpdateEffectsTest(cLuxMap* map) {
    if(!map || !mSession->Connected() || !mSession->IsWorldApplied(mEpoch) || !gpBase->mpPlayer2) return;
    const auto now=std::chrono::steady_clock::now();
    auto* effects=gpBase->mpEffectHandler;
    auto* vision=effects->GetEmotionFlash();
    auto* local=gpBase->mpPlayer;
    if(!mEffectsTestBaseFov) mEffectsTestBaseFov=local->GetBaseFOV();
    if(IsClientReplica()) {
        if(effects->GetSanityGainFlash()->VisibleForPlayer(local)) mEffectsTestProgressSeen=true;
        const float age=std::chrono::duration<float>(now-mEffectsTestAt).count();
        if(mEffectsTestStarts==1 && mEffectsTestStage==0 && age>3) {
            vision->DoActionForPlayer(local,eLuxPlayerAction_Interact,true);
            mEffectsTestStage=1;
            NetLog("[NET/TEST] Client continued original emotion stone while inactive");
        }
        if(mEffectsTestEnds>=3 && !vision->IsActive() && local->IsActive() && mEffectsTestStage==1) {
            mEffectsTestFeet=local->GetCharacterBody()->GetFeetPosition();
            mEffectsTestAt=now; mEffectsTestStage=2;
        }
        online::PlayerInput input;
        if(mEffectsTestStage==2) {
            const float moving=std::chrono::duration<float>(now-mEffectsTestAt).count();
            input.strafe=moving<2?500:0;
            // Native FOV restoration is exponential and can outlast the white
            // overlay. Verify it after settling, while idle input stays alive.
            if(moving>3 && std::fabs(local->GetCamera()->GetFOV()-mEffectsTestBaseFov)<.01f) {
                const float distance=(local->GetCharacterBody()->GetFeetPosition()-mEffectsTestFeet).Length();
                const bool ok=mEffectsTestProgressSeen && local->IsActive() && !effects->GetPlayerIsPaused() && distance>.05f;
                NetLog(std::string("[NET/TEST] ")+(ok?"PASS objective flash and emotion page recovery":"FAILED effects client movement or flash")+" displacement="+std::to_string(distance));
                mEffectsTestStage=3;
            }
        }
        if(mEffectsTestStage==3 && mEffectsTestJumpReady &&
            (local->GetCharacterBody()->GetFeetPosition()-mEffectsTestJumpSpawn).Length()<.01f) {
            mEffectsTestJumpBase=local->GetCharacterBody()->GetFeetPosition().y;
            mEffectsTestAt=now; mEffectsTestStage=4;
        }
        if(mEffectsTestStage==4) {
            const float age=std::chrono::duration<float>(now-mEffectsTestAt).count();
            input.strafe=age<2?500:0; input.buttons=age>1 && age<1.2f?1:0;
            const float height=local->GetCharacterBody()->GetFeetPosition().y-mEffectsTestJumpBase;
            static float previousHeight=0,maxStep=0;
            const float step=std::fabs(height-previousHeight);
            if(step>.15f) NetLog("[NET/TEST] Vertical jump discontinuity age="+std::to_string(age)+" step="+std::to_string(step)+" pending="+std::to_string(mVerticalPrediction.Pending()));
            maxStep=std::max(maxStep,step); previousHeight=height;
            mEffectsTestJumpApex=std::max(mEffectsTestJumpApex,height);
            if(age>.95f && age<2.4f && !mSnapshots.empty()) {
                const auto& h=mSnapshots.back().state;
                NetLog("[NET/TEST] Jump trace age="+std::to_string(age)+" shown="+std::to_string(height)+
                    " host="+std::to_string(h.players[1].y/1000.0f-mEffectsTestJumpBase)+" grounded="+std::to_string(h.players[1].grounded)+
                    " vspeed="+std::to_string(h.players[1].verticalSpeed)+" vacc="+std::to_string(h.players[1].verticalAcceleration)+
                    " ack="+std::to_string(h.acknowledgedInput)+" jump_seq="+std::to_string(mJumpPressSequence)+" pending="+std::to_string(mPrediction.Pending()));
            }
            // Doppio salto: la visuale sale, riscende di oltre 3 cm e risale prima di atterrare.
            static float riseMax=0, dipMin=0; static bool dipping=false;
            if(height>.02f) {
                if(!dipping) { riseMax=std::max(riseMax,height); if(height<riseMax-.03f) { dipping=true; dipMin=height; } }
                else { dipMin=std::min(dipMin,height); if(height>dipMin+.03f && !mEffectsTestDoubleJump) {
                    mEffectsTestDoubleJump=true; NetLog("[NET/TEST] Client jump rose again after falling (double jump) age="+std::to_string(age)); } }
            } else { riseMax=0; dipping=false; }
            const bool jumpUnacknowledged=!mSnapshots.empty() && mJumpPressSequence &&
                uint32_t(mSnapshots.back().state.acknowledgedInput - mJumpPressSequence) >= 0x80000000u;
            if(jumpUnacknowledged && local->GetCharacterBody()->GetFeetPosition().y>mSnapshots.back().state.players[1].y/1000.0f+.01f) {
                if(!mEffectsTestJumpImmediate) NetLog("[NET/TEST] Client jump visible before host acknowledgement");
                mEffectsTestJumpImmediate=true;
            }
            if(age>5) {
                const bool grounded=!mSnapshots.empty() && mSnapshots.back().state.players[1].grounded;
                const bool ok=mEffectsTestJumpImmediate && mEffectsTestJumpApex>.2f && grounded && std::fabs(height)<.08f && maxStep<.2f && !mEffectsTestDoubleJump;
                NetLog(std::string("[NET/TEST] ")+(ok?"PASS client jump prediction and landing":"FAILED effects client jump")+
                    " apex="+std::to_string(mEffectsTestJumpApex)+" landed_delta="+std::to_string(height)+" max_step="+std::to_string(maxStep)+
                    " double_jump="+std::to_string(mEffectsTestDoubleJump?1:0)+" model="+(KinematicPrediction()?"kinematic":"native"));
                mEffectsTestStage=5;
            }
        }
        if(mEffectsTestStage==5 && !mSnapshots.empty() && !mSnapshots.back().state.players[1].jumpSpeed && mSnapshots.back().state.players[1].grounded) {
            mEffectsTestJumpBase=local->GetCharacterBody()->GetFeetPosition().y;
            mEffectsTestJumpApex=0; mEffectsTestAt=now; mEffectsTestStage=6;
        }
        if(mEffectsTestStage==6) {
            const float age=std::chrono::duration<float>(now-mEffectsTestAt).count();
            input.buttons=age<.2f?1:0;
            mEffectsTestJumpApex=std::max(mEffectsTestJumpApex,std::fabs(local->GetCharacterBody()->GetFeetPosition().y-mEffectsTestJumpBase));
            if(age>2) {
                const bool ok=!mVerticalPrediction.Pending() && mEffectsTestJumpApex<.05f;
                NetLog(ok?"[NET/TEST] PASS client respects scripted jump disable":"[NET/TEST] FAILED effects disabled client jump");
                mEffectsTestStage=7;
            }
        }
        // Native idle input continues during and after reading. Keep the same
        // heartbeat here so the fixture never triggers the missing-input lease.
        input.yaw=int16_t(local->GetCamera()->GetYaw()*1000); input.pitch=int16_t(local->GetCamera()->GetPitch()*1000);
        SendLocalInput(input,1.0f/60);
        return;
    }
    auto* partner=gpBase->mpPlayer2;
    const float age=std::chrono::duration<float>(now-mEffectsTestAt).count();
    auto stone=[&](cLuxPlayer* actor) {
        auto* entity=map->GetEntityByName("emotion_stone_1",eLuxEntityType_Prop,eLuxPropType_EmotionStone);
        if(!entity) { NetLog("[NET/TEST] FAILED effects original emotion stone missing"); mEffectsTestStage=99; return; }
        cLuxPlayer* previous=cLuxPlayer::CoopBeginActAs(actor);
        static_cast<cLuxProp_EmotionStone*>(entity)->OnInteract(NULL,cVector3f(0));
        cLuxPlayer::CoopEndActAs(previous);
        mEffectsTestAt=now;
    };
    if(mEffectsTestStage==0 && std::chrono::duration<float>(now-mSmokeStart).count()>5) {
        local->ApplyNetworkVitals(local->GetHealth(),40,local->GetLampOil());
        partner->ApplyNetworkVitals(partner->GetHealth(),40,partner->GetLampOil());
        map->RunScript("GiveSanityBoost();");
        NetLog("[NET/TEST] Original script objective sanity reward requested for both players");
        mEffectsTestAt=now; mEffectsTestStage=1;
    } else if(mEffectsTestStage==1 && age>3) {
        stone(partner); if(mEffectsTestStage!=99) mEffectsTestStage=2;
    } else if(mEffectsTestStage==2 && age>9 && !vision->IsActive()) {
        if(!mEffectsTestRemoteSkip || !partner->IsActive()) { NetLog("[NET/TEST] FAILED effects client advance did not unlock authoritative partner"); mEffectsTestStage=99; return; }
        NetLog("[NET/TEST] Remote emotion reader restored authoritative controls");
        stone(local); if(mEffectsTestStage!=99) mEffectsTestStage=3;
    } else if(mEffectsTestStage==3 && age>3) {
        vision->DoActionForPlayer(local,eLuxPlayerAction_Interact,true);
        mEffectsTestStage=4;
    } else if(mEffectsTestStage==4 && age>9 && !vision->IsActive()) {
        // A short original translation exercises natural expiry without a skip.
        vision->Start("Journal","Notes","");
        mEffectsTestAt=now; mEffectsTestStage=5;
    } else if(mEffectsTestStage==5 && age>22 && !vision->IsActive()) {
        const bool ok=local->IsActive() && partner->IsActive() && !effects->GetPlayerIsPaused() && std::fabs(local->GetCamera()->GetFOV()-mEffectsTestBaseFov)<.01f;
        NetLog(std::string("[NET/TEST] ")+(ok?"PASS objective flash and emotion page recovery":"FAILED effects host controls")+
            " original stone client/host advance and natural expiry host_active="+std::to_string(local->IsActive())+
            " partner_active="+std::to_string(partner->IsActive())+" paused="+std::to_string(effects->GetPlayerIsPaused())+
            " fov_delta="+std::to_string(std::fabs(local->GetCamera()->GetFOV()-mEffectsTestBaseFov)));
        mEffectsTestHostFeet=local->GetCharacterBody()->GetFeetPosition();
        partner->GetCharacterBody()->SetFeetPosition(mEffectsTestHostFeet);
        partner->GetCharacterBody()->SetForceVelocity(cVector3f(0));
        online::Presentation ready; ready.kind=online::PresentationKind::Message; ready.target=2; ready.text[0]="AMNESIA_QA_JUMP_READY";
        ready.values[0]=int32_t(mEffectsTestHostFeet.x*1000); ready.values[1]=int32_t(mEffectsTestHostFeet.y*1000); ready.values[2]=int32_t(mEffectsTestHostFeet.z*1000);
        QueuePresentation(ready);
        mEffectsTestJumpBase=mEffectsTestHostFeet.y; mEffectsTestAt=now; mEffectsTestStage=6;
        NetLog("[NET/TEST] Overlapped players for online collision and jump regression");
    } else if(mEffectsTestStage==6) {
        mEffectsTestJumpApex=std::max(mEffectsTestJumpApex,partner->GetCharacterBody()->GetFeetPosition().y-mEffectsTestJumpBase);
        if(age>10) {
            auto* a=local->GetCharacterBody(); auto* b=partner->GetCharacterBody();
            const float hostMoved=(a->GetFeetPosition()-mEffectsTestHostFeet).Length();
            const bool ok=a->GetIgnoreBody()==b->GetCurrentBody() && b->GetIgnoreBody()==a->GetCurrentBody() &&
                hostMoved<.08f && mEffectsTestJumpApex>.2f && b->IsOnGround();
            NetLog(std::string("[NET/TEST] ")+(ok?"PASS authoritative jump and players pass through":"FAILED effects host jump or player collision")+
                " apex="+std::to_string(mEffectsTestJumpApex)+" host_displacement="+std::to_string(hostMoved));
            partner->SetJumpDisabled(true);
            mEffectsTestJumpBase=b->GetFeetPosition().y; mEffectsTestAt=now; mEffectsTestStage=7;
        }
    } else if(mEffectsTestStage==7 && age>4) {
        const bool ok=partner->GetJumpDisabled() && std::fabs(partner->GetCharacterBody()->GetFeetPosition().y-mEffectsTestJumpBase)<.05f;
        NetLog(ok?"[NET/TEST] PASS host respects scripted jump disable":"[NET/TEST] FAILED effects disabled host jump");
        partner->SetJumpDisabled(false); mEffectsTestStage=8;
    }
}
#include "LuxNetwork_Serialize.inl"
#include "LuxNetwork_Checkpoint.inl"
