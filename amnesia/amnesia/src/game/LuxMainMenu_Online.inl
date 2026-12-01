// SPDX-License-Identifier: GPL-3.0-or-later
// Included by LuxMainMenu.cpp, using the existing native HPL GUI.
// Testi in inglese; in italiano se il gioco è in italiano.
inline const wchar_t* OnlineText(const wchar_t* english, const wchar_t* italian) { return cLuxNetwork::ItalianText() ? italian : english; }
inline const char* OnlineText(const char* english, const char* italian) { return cLuxNetwork::ItalianText() ? italian : english; }
// Lobby prepartita (protocollo 20): da 2 a 4 giocatori. Gli slot mostrano
// ruolo, nickname, Pronto e ping nel colore del giocatore; solo l'host può
// avviare, scegliere la capienza e togliere un giocatore (lo verifica anche
// cLuxNetwork, non solo i pulsanti disattivati).
class cLuxMainMenu_Online : public iLuxMainMenuWindow {
public:
    cLuxMainMenu_Online(cGuiSet* set, cGuiSkin* skin) : iLuxMainMenuWindow(set, skin) {
        savedAddress = gpBase->mpMainConfig->GetString("Online","LastAddress","127.0.0.1");
        savedPort = gpBase->mpMainConfig->GetString("Online","Port","27020");
    }
    void ExitPressed() { gpBase->mpMainMenu->SetWindowActive(eLuxMainMenuWindow_LastEnum); }
    void CreateGui() {
        mpWindow = mpGuiSet->CreateWidgetWindow(eWidgetWindowButtonFlag_None, cVector3f(0,0,5), cVector2f(640,560), OnlineText(L"Online co-op campaign", L"Campagna cooperativa online"));
        mpWindow->AddCallback(eGuiMessage_OnUpdate, this, kGuiCallback(UpdateWindow));
        mpGuiSet->CreateWidgetLabel(cVector3f(20,38,0.1f), cVector2f(600,24), OnlineText(L"LAN / Hamachi / Radmin: use the IP of the PC that hosts. 2 to 4 players.", L"LAN / Hamachi / Radmin: usa l'IP del PC che ospita. Da 2 a 4 giocatori."), mpWindow);
        mpGuiSet->CreateWidgetLabel(cVector3f(20,72,0.1f), cVector2f(170,24), OnlineText(L"Host IP", L"IP dell'host"), mpWindow);
        address = mpGuiSet->CreateWidgetTextBox(cVector3f(190,68,0.1f), cVector2f(250,30), cString::To16Char(savedAddress), mpWindow);
        mpGuiSet->CreateWidgetLabel(cVector3f(455,72,0.1f), cVector2f(60,24), OnlineText(L"Port", L"Porta"), mpWindow);
        port = mpGuiSet->CreateWidgetTextBox(cVector3f(520,68,0.1f), cVector2f(100,30), cString::To16Char(savedPort), mpWindow);
        mpGuiSet->CreateWidgetLabel(cVector3f(20,110,0.1f), cVector2f(170,24), OnlineText(L"Nickname", L"Nickname"), mpWindow);
        nickname = mpGuiSet->CreateWidgetTextBox(cVector3f(190,106,0.1f), cVector2f(250,30), cString::To16Char(gpBase->mpNetwork->Nickname()), mpWindow);
        nickname->SetName("OnlineNickname"); nickname->SetMaxTextLength(int(online::MaxNameBytes));
        mpGuiSet->CreateWidgetLabel(cVector3f(455,110,0.1f), cVector2f(70,24), OnlineText(L"Players", L"Giocatori"), mpWindow);
        capacity = mpGuiSet->CreateWidgetComboBox(cVector3f(540,106,0.1f), cVector2f(80,28), L"", mpWindow);
        capacity->SetName("OnlineCapacity");
        for(int players = 2; players <= int(online::MaxPlayers); ++players) capacity->AddItem(cString::To16Char(std::to_string(players)));
        capacity->SetSelectedItem(gpBase->mpNetwork->Capacity() - 2, false, false);
        const wchar_t* labels[] = {OnlineText(L"Host", L"Ospita"), OnlineText(L"Connect", L"Connetti"), OnlineText(L"Reconnect", L"Riconnettiti"),
            OnlineText(L"Ready", L"Pronto"), OnlineText(L"New campaign", L"Nuova campagna"), OnlineText(L"Continue saved game", L"Continua salvataggio"),
            OnlineText(L"Leave / close session", L"Esci / chiudi sessione"), OnlineText(L"Back", L"Indietro")};
        for(int i = 0; i < 8; ++i) {
            float x = i < 4 ? 20.0f + i*150 : 20.0f + ((i-4)%2)*305;
            float y = i < 4 ? 148.0f : i < 6 ? 188.0f : 516.0f;
            buttons[i] = mpGuiSet->CreateWidgetButton(cVector3f(x,y,0.1f), cVector2f(i < 4 ? 145.0f : 295.0f,32), labels[i], mpWindow);
            buttons[i]->SetUserValue(i); buttons[i]->AddCallback(eGuiMessage_ButtonPressed, this, kGuiCallback(Press));
            if(i == 2) buttons[i]->SetName("OnlineReconnect");
            if(i == 3) buttons[i]->SetName("OnlineReady");
            if(i == 4) buttons[i]->SetName("OnlineNewCampaign");
        }
        mpGuiSet->CreateWidgetLabel(cVector3f(20,230,0.1f), cVector2f(600,24), OnlineText(L"Lobby", L"Lobby"), mpWindow);
        for(int i = 0; i < int(online::MaxPlayers); ++i) {
            slots[i] = mpGuiSet->CreateWidgetLabel(cVector3f(30,256.0f+i*30,0.1f), cVector2f(460,26), L"", mpWindow);
            slots[i]->SetName("OnlineSlot" + std::to_string(i + 1));
            slots[i]->SetDefaultFontColor(cLuxNetwork::PlayerColor(uint8_t(i + 1)));
            kick[i] = mpGuiSet->CreateWidgetButton(cVector3f(500,254.0f+i*30,0.1f), cVector2f(120,26), OnlineText(L"Remove", L"Rimuovi"), mpWindow);
            kick[i]->SetUserValue(i + 1); kick[i]->AddCallback(eGuiMessage_ButtonPressed, this, kGuiCallback(PressKick));
            kick[i]->SetVisible(false);
        }
        clearImage = mpGuiSet->CreateWidgetCheckBox(cVector3f(20,382,0.1f), cVector2f(600,24), OnlineText(L"Clear image (less motion trails and blur)", L"Immagine nitida (riduci scie e blur)"), mpWindow);
        clearImage->SetName("OnlineClearImage");
        clearImage->SetChecked(gpBase->mpNetwork->ClearImagePreference(),false);
        clearImage->AddCallback(eGuiMessage_CheckChange,this,kGuiCallback(ChangeImage));
        status = mpGuiSet->CreateWidgetLabel(cVector3f(20,410,0.1f), cVector2f(600,56), L"", mpWindow);
        status->SetWordWrap(true);
        // Inviti Steam: amici online (prima chi gioca ad Amnesia) e, se c'è,
        // la finestra di invito dell'overlay di Steam.
        friends = mpGuiSet->CreateWidgetComboBox(cVector3f(20,474,0.1f), cVector2f(420,28), L"", mpWindow);
        friends->SetName("OnlineSteamFriends");
        invite = mpGuiSet->CreateWidgetButton(cVector3f(450,472,0.1f), cVector2f(170,32), OnlineText(L"Invite", L"Invita"), mpWindow);
        invite->SetName("OnlineSteamInvite");
        invite->AddCallback(eGuiMessage_ButtonPressed, this, kGuiCallback(PressInvite));
        RefreshFriends();
    }
private:
    cWidgetTextBox *address = NULL, *port = NULL, *nickname = NULL;
    cWidgetComboBox* capacity = NULL;
    cWidgetLabel* status = NULL;
    cWidgetLabel* slots[online::MaxPlayers] = {};
    cWidgetButton* kick[online::MaxPlayers] = {};
    cWidgetButton* buttons[8] = {};
    cWidgetCheckBox* clearImage = NULL;
    cWidgetComboBox* friends = NULL;
    cWidgetButton* invite = NULL;
    std::vector<uint64_t> friendIds; // 0 = overlay di Steam
    bool lobbyWasOpen = false;
    // Il menu nasce prima che la rete legga nickname e capienza salvati: si
    // riempiono al primo aggiornamento in cui ci sono.
    bool nicknameFilled = false;
    void RefreshFriends() {
        friends->ClearItems(); friendIds.clear();
        if(!gpBase->mpNetwork->SteamAvailable()) {
            friends->AddItem(OnlineText(L"Steam invites: start with \"Show Amnesia on Steam\"", L"Inviti Steam: avvia con \"Mostra Amnesia su Steam\""));
            friendIds.push_back(0); friends->SetSelectedItem(0, false, false); return;
        }
        if(luxsteam::OverlayEnabled()) { friends->AddItem(OnlineText(L"Steam overlay: choose friends...", L"Overlay di Steam: scegli gli amici...")); friendIds.push_back(0); }
        for(const auto& person : luxsteam::OnlineFriends()) {
            tWString name = cString::UTF8ToWChar(person.name);
            if(person.playing) name += OnlineText(L"  (in Amnesia)", L"  (in Amnesia)");
            friends->AddItem(name); friendIds.push_back(person.id);
        }
        if(friendIds.empty()) { friends->AddItem(OnlineText(L"No Steam friends online", L"Nessun amico Steam online")); friendIds.push_back(0); }
        friends->SetSelectedItem(0, false, false);
    }
    bool PressInvite(iWidget*, const cGuiMessageData&) {
        error.clear();
        if(!gpBase->mpNetwork->SteamLobbyOpen()) { error = OnlineText("Press Host first: the Steam lobby opens with the session.", "Premi prima Ospita: la lobby Steam si apre con la sessione."); return true; }
        const int selected = friends->GetSelectedItem();
        if(selected < 0 || selected >= int(friendIds.size())) return true;
        const uint64_t id = friendIds[selected];
        if(!id) {
            if(!luxsteam::OpenInviteOverlay()) { RefreshFriends(); error = OnlineText("Steam overlay unavailable: choose a friend from the list.", "Overlay di Steam non disponibile: scegli un amico dalla lista."); }
            return true;
        }
        const std::string name = luxsteam::UserName(id);
        gpBase->mpNetwork->SetSteamNotice(luxsteam::Invite(id) ?
            std::string(OnlineText("Invite sent to ", "Invito inviato a ")) + name + OnlineText(". They accept it from Steam with AmnesiaCoop open.", ". Lo accetta da Steam con AmnesiaCoop aperto.") :
            std::string(OnlineText("Steam did not send the invite.", "Steam non ha inviato l'invito.")));
        return true;
    }
    kGuiCallbackDeclarationEnd(PressInvite);
    tString savedAddress = "127.0.0.1", savedPort = "27020", error;
    // Una riga dello slot: "HOST — Michael — PRONTO — 35 ms".
    static tWString SlotText(int slot, const cLuxNetwork::RosterEntry* entry, int capacity) {
        tWString role = slot == 0 ? OnlineText(L"HOST", L"HOST") : tWString(OnlineText(L"PLAYER ", L"GIOCATORE ")) + cString::To16Char(std::to_string(slot + 1));
        if(slot >= capacity) return L"";
        if(!entry || (!entry->connected && entry->name.empty())) return role + L"  -  " + OnlineText(L"Empty slot", L"Posto libero");
        tWString text = role + L"  -  " + cString::UTF8ToWChar(entry->name.empty() ? std::string("?") : entry->name);
        if(entry->self) text += OnlineText(L" (you)", L" (tu)");
        if(!entry->connected) return text + L"  -  " + OnlineText(L"DISCONNECTED", L"DISCONNESSO");
        text += tWString(L"  -  ") + (entry->ready ? OnlineText(L"READY", L"PRONTO") : OnlineText(L"NOT READY", L"NON PRONTO"));
        if(!entry->self && entry->ping) text += L"  -  " + cString::To16Char(std::to_string(entry->ping)) + L" ms";
        return text;
    }
    bool UpdateWindow(iWidget*, const cGuiMessageData&) {
        auto& session = gpBase->mpNetwork->GetSession();
        const bool offline = session.GetRole() == online::Role::Offline;
        const bool host = session.GetRole() == online::Role::Host;
        if(!nicknameFilled && !gpBase->mpNetwork->Nickname().empty()) {
            nicknameFilled = true;
            if(nickname->GetText().empty()) nickname->SetText(cString::To16Char(gpBase->mpNetwork->Nickname()));
            capacity->SetSelectedItem(gpBase->mpNetwork->Capacity() - 2, false, false);
        }
        // In sessione i campi mostrano quella in corso (sono disattivati).
        if(!offline) {
            if(capacity->GetSelectedItem() != gpBase->mpNetwork->SessionCapacity() - 2) capacity->SetSelectedItem(gpBase->mpNetwork->SessionCapacity() - 2, false, false);
            if(cString::To8Char(nickname->GetText()) != gpBase->mpNetwork->Nickname()) nickname->SetText(cString::To16Char(gpBase->mpNetwork->Nickname()));
        }
        buttons[0]->SetEnabled(offline); buttons[1]->SetEnabled(offline);
        address->SetEnabled(offline); port->SetEnabled(offline); nickname->SetEnabled(offline); capacity->SetEnabled(offline);
        buttons[2]->SetEnabled(gpBase->mpNetwork->CanReconnect());
        const bool connected = gpBase->mpNetwork->SessionConnected();
        buttons[3]->SetEnabled(connected);
        buttons[3]->SetText(connected && gpBase->mpNetwork->LocalReady() ? OnlineText(L"Not ready", L"Non pronto") : OnlineText(L"Ready", L"Pronto"));
        std::string why;
        const bool canStart = gpBase->mpNetwork->StartAllowed(false, why);
        buttons[4]->SetEnabled(canStart);
        buttons[5]->SetEnabled(canStart && gpBase->mpSaveHandler->SaveFileExists());
        buttons[6]->SetEnabled(!offline);
        // Slot: l'host vede i propri posti, il client il roster dell'host.
        const auto roster = offline ? std::vector<cLuxNetwork::RosterEntry>() : gpBase->mpNetwork->Roster();
        int shownCapacity = offline ? capacity->GetSelectedItem() + 2 : gpBase->mpNetwork->SessionCapacity();
        for(int i = 0; i < int(online::MaxPlayers); ++i) {
            const cLuxNetwork::RosterEntry* entry = NULL;
            for(const auto& candidate : roster) if(candidate.id == i + 1) entry = &candidate;
            slots[i]->SetText(SlotText(i, entry, shownCapacity));
            const bool removable = host && i > 0 && entry && (entry->connected || !entry->name.empty()) && !gpBase->mpMapHandler->MapIsLoaded();
            kick[i]->SetVisible(removable); kick[i]->SetEnabled(removable);
        }
        const bool lobbyOpen = gpBase->mpNetwork->SteamLobbyOpen();
        if(lobbyOpen && !lobbyWasOpen) RefreshFriends();
        lobbyWasOpen = lobbyOpen;
        friends->SetEnabled(gpBase->mpNetwork->SteamAvailable());
        invite->SetEnabled(lobbyOpen);
        std::string text = error.empty() ? gpBase->mpNetwork->ConnectionStatus() : error;
        if(error.empty() && lobbyOpen && !gpBase->mpNetwork->SteamNotice().empty() && host && !connected)
            text = gpBase->mpNetwork->SteamNotice();
        status->SetText(cString::UTF8ToWChar(text));
        return true;
    }
    kGuiCallbackDeclarationEnd(UpdateWindow);
    bool ChangeImage(iWidget*,const cGuiMessageData&) {
        gpBase->mpNetwork->SetClearImage(clearImage->IsChecked()); return true;
    }
    kGuiCallbackDeclarationEnd(ChangeImage);
    bool PressKick(iWidget* widget, const cGuiMessageData&) {
        gpBase->mpNetwork->Kick(uint8_t(widget->GetUserValue())); return true;
    }
    kGuiCallbackDeclarationEnd(PressKick);
    bool Press(iWidget* widget, const cGuiMessageData&) {
        const int action = widget->GetUserValue(); error.clear();
        savedAddress = cString::To8Char(address->GetText()); savedPort = cString::To8Char(port->GetText());
        char* end = NULL; const unsigned long value = std::strtoul(savedPort.c_str(), &end, 10);
        if(action < 2 && (savedPort.empty() || !end || *end || value < 1 || value > 65535 || savedAddress.empty())) { error = OnlineText("Enter a valid IP and port (1-65535).", "Inserisci un IP e una porta valida (1-65535)."); return true; }
        auto& session = gpBase->mpNetwork->GetSession();
        if(action == 0 || action == 1) {
            const std::string name = cString::To8Char(nickname->GetText());
            if(!online::ValidName(name)) { error = OnlineText("Enter a nickname: 1-24 letters, digits or symbols, no accents.", "Inserisci un nickname: da 1 a 24 lettere, cifre o simboli, senza accenti."); return true; }
            gpBase->mpNetwork->SetNickname(name);
            if(action == 0) {
                const int players = capacity->GetSelectedItem() + 2;
                gpBase->mpMainConfig->SetInt("Online","Players",players);
                gpBase->mpNetwork->SetCapacity(players);
            }
            gpBase->mpNetwork->SetLocalReady(false);
            bool ok = action == 0 ? gpBase->mpNetwork->Host(uint16_t(value)) : gpBase->mpNetwork->Join(savedAddress, uint16_t(value));
            if(!ok) error = OnlineText("Could not start the session. Check the IP and that the port is free.", "Impossibile avviare la sessione. Controlla IP e porta libera.");
        } else if(action == 2) {
            if(!gpBase->mpNetwork->Reconnect()) error = OnlineText("Reconnect failed. Check the last session and the port.", "Riconnessione non riuscita. Controlla l'ultima sessione e la porta.");
        } else if(action == 3) gpBase->mpNetwork->SetLocalReady(!gpBase->mpNetwork->LocalReady());
        else if(action == 4 || action == 5) {
            // Controllo lato host, non solo il pulsante: ruolo, tutti pronti, salvataggio.
            std::string why;
            if(!gpBase->mpNetwork->StartAllowed(action == 5, why)) { error = why; return true; }
            gpBase->mbCoopWanted = false; gpBase->mbHardMode = false; gpBase->SetCustomStory(NULL);
            gpBase->mpMainMenu->ExitMenu(action == 4 ? eLuxMainMenuExit_StartGame : eLuxMainMenuExit_ContinueGame);
        } else if(action == 6) gpBase->mpNetwork->Disconnect();
        else ExitPressed();
        return true;
    }
    kGuiCallbackDeclarationEnd(Press);
};
kGuiCallbackDeclaredFuncEnd(cLuxMainMenu_Online, UpdateWindow);
kGuiCallbackDeclaredFuncEnd(cLuxMainMenu_Online, ChangeImage);
kGuiCallbackDeclaredFuncEnd(cLuxMainMenu_Online, Press);
kGuiCallbackDeclaredFuncEnd(cLuxMainMenu_Online, PressKick);
kGuiCallbackDeclaredFuncEnd(cLuxMainMenu_Online, PressInvite);
