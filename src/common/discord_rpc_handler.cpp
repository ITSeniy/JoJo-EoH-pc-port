// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "discord_rpc_handler.h"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <fmt/format.h>

#include "core/libraries/network/steamworks_hle.h"
#include "launcher/jojo_patches.h"

namespace DiscordRPCHandler {

void RPC::init() {
    DiscordEventHandlers handlers{};
    Discord_Initialize("1139939140494971051", &handlers, 1, nullptr);
    startTimestamp = time(nullptr);
    rpcEnabled = true;
}

void RPC::setStatusIdling() {
    if (!rpcEnabled) {
        return;
    }
    DiscordRichPresence rpc{};
    rpc.largeImageKey = "https://cdn.jsdelivr.net/gh/shadps4-emu/shadPS4@main/.github/shadps4.png";
    rpc.largeImageText = "JoJo's Bizarre Adventure: Eyes of Heaven";
    rpc.startTimestamp = startTimestamp;
    rpc.details = "In Launcher";

    status = RPCStatus::Idling;
    Discord_UpdatePresence(&rpc);
    Discord_RunCallbacks();
}

void RPC::setStatusPlaying(const std::string& game_name, const std::string& game_id) {
    currentGameName = game_name.empty() ? "JoJo's Bizarre Adventure: Eyes of Heaven" : game_name;
    currentGameId = game_id.empty() ? "CUSA04909" : game_id;
    status = RPCStatus::Playing;
    refreshPlayingPresence();
}

void RPC::refreshPlayingPresence() {
    if (!rpcEnabled || status != RPCStatus::Playing) {
        return;
    }

    const auto& cfg = JoJoPatches::GetConfig();
    const u32 fps = JoJoPatches::GetEffectiveFps();
    const std::string detailsStr = fmt::format("Eyes of Heaven ({}p • {} FPS)", cfg.render_height, fps);

    auto& steam = Libraries::Network::SteamworksHLE::Instance();
    const uint64_t lobbyId = steam.GetCurrentLobbyId();

    std::string stateStr;
    std::string partyIdStr;
    int partySize = 0;
    int partyMax = 0;

    if (steam.IsActive() && lobbyId != 0) {
        partySize = std::max(1, steam.GetLobbyMemberCount());
        partyMax = std::max(partySize, steam.GetLobbyMemberLimit());
        stateStr = (partyMax >= 4) ? "Online P2P Lobby (2v2)" : "Online P2P Lobby (1v1)";
        partyIdStr = fmt::format("jeoh_{}", lobbyId);
    } else if (steam.IsActive()) {
        stateStr = "In Game • Online Ready";
    } else {
        stateStr = "In Game • Offline Mode";
    }

    const std::string largeImageUrl =
        "https://store.playstation.com/store/api/chihiro/00_09_000/titlecontainer/US/en/999/" +
        currentGameId + "_00/image";
    const std::string largeText = fmt::format("{} [{}]", currentGameName, currentGameId);

    DiscordRichPresence rpc{};
    rpc.details = detailsStr.c_str();
    rpc.state = stateStr.c_str();
    rpc.largeImageKey = largeImageUrl.c_str();
    rpc.largeImageText = largeText.c_str();
    rpc.startTimestamp = startTimestamp;
    if (!partyIdStr.empty()) {
        rpc.partyId = partyIdStr.c_str();
        rpc.partySize = partySize;
        rpc.partyMax = partyMax;
    }

    Discord_UpdatePresence(&rpc);
    Discord_RunCallbacks();
}

void RPC::shutdown() {
    if (rpcEnabled) {
        rpcEnabled = false;
        Discord_ClearPresence();
        Discord_Shutdown();
    }
}

bool RPC::getRPCEnabled() {
    return rpcEnabled;
}

} // namespace DiscordRPCHandler
