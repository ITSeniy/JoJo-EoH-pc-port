// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Libraries::Network {

struct DiscoveredLobby {
    uint64_t lobbyId = 0;
    uint64_t ownerSteamId = 0;
    std::string hostName;
    std::string roomExtHex;
    int numMembers = 1;
    int maxMembers = 4;
    uint32_t fpsMode = 60;
};

class SteamworksHLE {
public:
    using LobbyChatMsgCallback = std::function<void(uint64_t lobbyId, uint64_t senderSteamId,
                                                    const uint8_t* data, size_t size)>;
    using LobbyMemberChangedCallback =
        std::function<void(uint64_t lobbyId, uint64_t userSteamId, uint32_t stateChange)>;

    static SteamworksHLE& Instance();
    static bool IsRuntimeDllPresent();

    bool Initialize();
    void Shutdown();

    bool IsActive() const {
        return m_initialized.load();
    }
    void NotifyNpReady();

    uint64_t GetMySteamId() const;
    std::string GetMyPersonaName() const;
    std::string GetPeerPersonaName(uint64_t steamId) const;
    static std::string SanitizePersonaName(const char* persona, uint64_t fallbackSeed = 1000);

    void FillOnlineId(char* outOnlineId, size_t maxLen);
    void FillNpId(uint8_t* outHandleData, size_t len);

    bool CreateLobby(int maxMembers, bool openInviteOverlay = true);
    uint64_t EnsureLobbyCreated(int maxMembers = 4, int timeoutMs = 3500);
    void SetLobbyData(const std::string& key, const std::string& value);
    std::string GetLobbyData(const std::string& key);
    std::string GetLobbyDataFor(uint64_t lobbyId, const std::string& key);
    bool SendLobbyChatMsg(const void* data, size_t len);
    uint64_t GetLobbyOwnerSteamId() const;
    bool IsLobbyOwner() const;
    int GetLobbyMemberLimit() const;
    int GetLobbyMemberCount() const;
    std::vector<std::pair<uint64_t, std::string>> GetLobbyMembers() const;

    void SearchLobbies();
    std::vector<DiscoveredLobby> SearchLobbiesSync(int timeoutMs = 3000);
    bool JoinLobby(uint64_t steamIdLobby, bool fromInvite = false);
    bool JoinLobbySync(uint64_t steamIdLobby, int timeoutMs = 4000, bool fromInvite = false);
    void LeaveLobby();
    uint64_t GetCurrentLobbyId() const {
        return m_currentLobbyId.load();
    }
    void OpenInviteOverlay();

    void SetLobbyChatMsgCallback(LobbyChatMsgCallback cb);
    void SetLobbyMemberChangedCallback(LobbyMemberChangedCallback cb);

    // Deterministic 10.244.0.0/16 virtual subnet (network byte order)
    static uint32_t ComputeDeterministicVirtualIp(uint64_t steamId);
    bool IsVirtualPeerIp(uint32_t ip) const;
    bool HasActivePeer() const;
    uint32_t GetLocalVirtualIp() const {
        return m_localVirtualIp.load();
    }
    std::string GetLocalVirtualIpString() const;
    uint32_t GetActivePeerIp() const;
    uint32_t RegisterPeer(uint64_t steamId);
    uint64_t GetSteamIdFromIp(uint32_t ip) const;
    uint32_t GetIpFromSteamId(uint64_t steamId) const;
    uint32_t GetPeerIpByName(const std::string& onlineId) const;

    // Channel 0: P2P::Transport (signaling + P2P streams/datagrams)
    // Channel 1: Raw SOCK_DGRAM fallback
    int SendTo(const void* buf, size_t len, uint32_t destIp, uint16_t destPort, int channel = 0,
               uint16_t srcPort = 3658);
    int RecvFrom(void* buf, size_t len, uint32_t* srcIp, uint16_t* srcPort, int channel = 0,
                 uint16_t* dstPort = nullptr);

private:
    SteamworksHLE();
    ~SteamworksHLE();

    SteamworksHLE(const SteamworksHLE&) = delete;
    SteamworksHLE& operator=(const SteamworksHLE&) = delete;

    bool LoadSteamApiLibrary();
    void UnloadSteamApiLibrary();
    void CallbackThread();
    void PumpCallbacksOnce();
    void RegisterLobbyMembers(uint64_t lobbyId);
    void DeliverSessionInvite(uint64_t lobbyId, uint64_t ownerSteamId);

    void HandleLobbyCreated(int32_t eResult, uint64_t lobbyId, bool ioFailure);
    void HandleLobbyEntered(uint64_t lobbyId, uint32_t enterResponse, bool ioFailure);
    void HandleLobbyMatchList(uint32_t lobbiesMatching, bool ioFailure);
    void HandleGameLobbyJoinRequested(uint64_t lobbyId);
    void HandleLobbyChatUpdate(uint64_t lobbyId, uint64_t userChanged, uint32_t stateChange);
    void HandleLobbyChatMsg(uint64_t lobbyId, uint32_t chatId);
    void HandleSessionRequest(const void* remoteIdentityPtr);

    void* m_dllHandle = nullptr;
    mutable std::mutex m_apiMutex;

    std::atomic<bool> m_initialized{false};
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_npReady{false};
    std::thread m_callbackThread;

    std::atomic<uint64_t> m_currentLobbyId{0};
    bool m_openOverlayOnCreate{false};
    bool m_lobbyCreationPending{false};
    bool m_lobbyJoinPending{false};
    bool m_lobbySearchPending{false};
    bool m_pendingJoinIsInvite{false};
    uint64_t m_pendingCreateCall{0};
    uint64_t m_pendingEnterCall{0};
    uint64_t m_pendingSearchCall{0};
    uint64_t m_pendingInviteLobbyId{0};
    uint64_t m_pendingInviteOwnerId{0};
    int m_lastRequestedMaxMembers{4};

    mutable std::mutex m_lobbyMutex;
    std::condition_variable m_lobbyCv;
    std::unordered_map<std::string, std::string> m_pendingLobbyData;
    std::vector<DiscoveredLobby> m_lastSearchResults;

    mutable std::mutex m_cbMutex;
    LobbyChatMsgCallback m_lobbyChatMsgCb;
    LobbyMemberChangedCallback m_lobbyMemberChangedCb;

    std::atomic<uint32_t> m_localVirtualIp{0};
    mutable std::mutex m_peerMutex;
    std::unordered_map<uint32_t, uint64_t> m_ipToSteamId;
    std::unordered_map<uint64_t, uint32_t> m_steamIdToIp;
    std::unordered_map<std::string, uint64_t> m_nameToSteamId;
    std::unordered_map<uint64_t, std::string> m_steamIdToName;
    uint64_t m_lastPeerSteamId{0};
};

} // namespace Libraries::Network
