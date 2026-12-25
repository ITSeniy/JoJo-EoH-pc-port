// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/libraries/network/steamworks_hle.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fmt/format.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "common/logging/log.h"
#include "core/libraries/np/np_handler/np_handler.h"
#include "core/libraries/system/userservice.h"
#include "launcher/jojo_patches.h"

namespace Libraries::Network {

namespace {

constexpr int32_t kEResultOK = 1;
constexpr int32_t kELobbyTypePublic = 2;
constexpr int32_t kELobbyComparisonEqual = 0;
constexpr int32_t kELobbyDistanceFilterWorldwide = 3;
constexpr uint32_t kEChatRoomEnterResponseSuccess = 1;
constexpr uint32_t kEChatMemberStateChangeEntered = 0x0001;
constexpr int32_t kSteamNetworkingSendUnreliableNoDelay = 0 | 4;
constexpr int32_t kSteamNetworkingSendAutoRestartBrokenSession = 32;

constexpr int32_t kCallbackGameLobbyJoinRequested = 333;
constexpr int32_t kCallbackLobbyEnter = 504;
constexpr int32_t kCallbackLobbyChatUpdate = 506;
constexpr int32_t kCallbackLobbyChatMsg = 507;
constexpr int32_t kCallbackLobbyMatchList = 510;
constexpr int32_t kCallbackLobbyCreated = 513;
constexpr int32_t kCallbackSteamAPICallCompleted = 703;
constexpr int32_t kCallbackNetworkingMessagesSessionRequest = 1251;

#pragma pack(push, 1)
struct FlatSteamNetworkingIdentity {
    int32_t m_eType = 0;
    int32_t m_cbSize = 0;
    uint64_t m_steamID64 = 0;
    uint8_t m_reserved[120]{};
};
#pragma pack(pop)
static_assert(sizeof(FlatSteamNetworkingIdentity) == 136);

#pragma pack(push, 8)
struct FlatCallbackMsg {
    int32_t m_hSteamUser = 0;
    int32_t m_iCallback = 0;
    uint8_t* m_pubParam = nullptr;
    int32_t m_cubParam = 0;
};

struct FlatSteamAPICallCompleted {
    uint64_t m_hAsyncCall = 0;
    int32_t m_iCallback = 0;
    uint32_t m_cubParam = 0;
};

struct FlatLobbyCreated {
    int32_t m_eResult = 0;
    uint64_t m_ulSteamIDLobby = 0;
};

struct FlatLobbyEnter {
    uint64_t m_ulSteamIDLobby = 0;
    uint32_t m_rgfChatPermissions = 0;
    bool m_bLocked = false;
    uint32_t m_EChatRoomEnterResponse = 0;
};

struct FlatLobbyMatchList {
    uint32_t m_nLobbiesMatching = 0;
};

struct FlatGameLobbyJoinRequested {
    uint64_t m_steamIDLobby = 0;
    uint64_t m_steamIDFriend = 0;
};

struct FlatLobbyChatUpdate {
    uint64_t m_ulSteamIDLobby = 0;
    uint64_t m_ulSteamIDUserChanged = 0;
    uint64_t m_ulSteamIDMakingChange = 0;
    uint32_t m_rgfChatMemberStateChange = 0;
};

struct FlatLobbyChatMsg {
    uint64_t m_ulSteamIDLobby = 0;
    uint64_t m_ulSteamIDUser = 0;
    uint8_t m_eChatEntryType = 0;
    uint32_t m_iChatID = 0;
};

struct FlatSteamNetworkingMessage {
    void* m_pData = nullptr;
    int32_t m_cbSize = 0;
    uint32_t m_conn = 0;
    FlatSteamNetworkingIdentity m_identityPeer{};
    int64_t m_nConnUserData = 0;
    int64_t m_usecTimeReceived = 0;
    int64_t m_nMessageNumber = 0;
    void (*m_pfnFreeData)(FlatSteamNetworkingMessage*) = nullptr;
    void (*m_pfnRelease)(FlatSteamNetworkingMessage*) = nullptr;
    int32_t m_nChannel = 0;
    int32_t m_nFlags = 0;
    int64_t m_nUserData = 0;
    uint16_t m_idxLane = 0;
    uint16_t m_pad1 = 0;
};
#pragma pack(pop)

struct SteamFlatApi {
    int (*InitFlat)(char (*pOutErrMsg)[1024]) = nullptr;
    bool (*InitLegacy)() = nullptr;
    void (*Shutdown)() = nullptr;
    int32_t (*GetHSteamPipe)() = nullptr;

    void (*ManualDispatch_Init)() = nullptr;
    void (*ManualDispatch_RunFrame)(int32_t hSteamPipe) = nullptr;
    bool (*ManualDispatch_GetNextCallback)(int32_t hSteamPipe, FlatCallbackMsg* pCallbackMsg) =
        nullptr;
    void (*ManualDispatch_FreeLastCallback)(int32_t hSteamPipe) = nullptr;
    bool (*ManualDispatch_GetAPICallResult)(int32_t hSteamPipe, uint64_t hSteamAPICall,
                                            void* pCallback, int cubCallback,
                                            int iCallbackExpected, bool* pbFailed) = nullptr;

    void* (*SteamUser)() = nullptr;
    uint64_t (*ISteamUser_GetSteamID)(void* self) = nullptr;

    void* (*SteamFriends)() = nullptr;
    const char* (*ISteamFriends_GetPersonaName)(void* self) = nullptr;
    const char* (*ISteamFriends_GetFriendPersonaName)(void* self, uint64_t steamIDFriend) = nullptr;
    void (*ISteamFriends_ActivateGameOverlay)(void* self, const char* pchDialog) = nullptr;
    void (*ISteamFriends_ActivateGameOverlayInviteDialog)(void* self, uint64_t steamIDLobby) =
        nullptr;

    void* (*SteamMatchmaking)() = nullptr;
    uint64_t (*ISteamMatchmaking_CreateLobby)(void* self, int eLobbyType, int cMaxMembers) =
        nullptr;
    uint64_t (*ISteamMatchmaking_JoinLobby)(void* self, uint64_t steamIDLobby) = nullptr;
    void (*ISteamMatchmaking_LeaveLobby)(void* self, uint64_t steamIDLobby) = nullptr;
    bool (*ISteamMatchmaking_SetLobbyData)(void* self, uint64_t steamIDLobby, const char* pchKey,
                                           const char* pchValue) = nullptr;
    const char* (*ISteamMatchmaking_GetLobbyData)(void* self, uint64_t steamIDLobby,
                                                  const char* pchKey) = nullptr;
    uint64_t (*ISteamMatchmaking_GetLobbyOwner)(void* self, uint64_t steamIDLobby) = nullptr;
    int (*ISteamMatchmaking_GetNumLobbyMembers)(void* self, uint64_t steamIDLobby) = nullptr;
    uint64_t (*ISteamMatchmaking_GetLobbyMemberByIndex)(void* self, uint64_t steamIDLobby,
                                                        int iMember) = nullptr;
    int (*ISteamMatchmaking_GetLobbyMemberLimit)(void* self, uint64_t steamIDLobby) = nullptr;
    bool (*ISteamMatchmaking_SendLobbyChatMsg)(void* self, uint64_t steamIDLobby,
                                               const void* pvMsgBody, int cubMsgBody) = nullptr;
    int (*ISteamMatchmaking_GetLobbyChatEntry)(void* self, uint64_t steamIDLobby, int iChatID,
                                               uint64_t* pSteamIDUser, void* pvData, int cubData,
                                               int* peChatEntryType) = nullptr;
    void (*ISteamMatchmaking_AddRequestLobbyListStringFilter)(void* self, const char* pchKeyToMatch,
                                                              const char* pchValueToMatch,
                                                              int eComparisonType) = nullptr;
    void (*ISteamMatchmaking_AddRequestLobbyListDistanceFilter)(void* self,
                                                                int eLobbyDistanceFilter) = nullptr;
    uint64_t (*ISteamMatchmaking_RequestLobbyList)(void* self) = nullptr;
    uint64_t (*ISteamMatchmaking_GetLobbyByIndex)(void* self, int iLobby) = nullptr;

    void* (*SteamNetworkingMessages)() = nullptr;
    int (*ISteamNetworkingMessages_SendMessageToUser)(
        void* self, const FlatSteamNetworkingIdentity* identityRemote, const void* pubData,
        uint32_t cubData, int nSendFlags, int nRemoteChannel) = nullptr;
    int (*ISteamNetworkingMessages_ReceiveMessagesOnChannel)(
        void* self, int nLocalChannel, FlatSteamNetworkingMessage** ppOutMessages,
        int nMaxMessages) = nullptr;
    bool (*ISteamNetworkingMessages_AcceptSessionWithUser)(
        void* self, const FlatSteamNetworkingIdentity* identityRemote) = nullptr;

    void* (*SteamNetworkingUtils)() = nullptr;
    void (*ISteamNetworkingUtils_InitRelayNetworkAccess)(void* self) = nullptr;

    void (*Identity_Clear)(FlatSteamNetworkingIdentity* self) = nullptr;
    void (*Identity_SetSteamID64)(FlatSteamNetworkingIdentity* self, uint64_t steamID) = nullptr;
    uint64_t (*Identity_GetSteamID64)(const FlatSteamNetworkingIdentity* self) = nullptr;
    void (*Message_Release)(FlatSteamNetworkingMessage* self) = nullptr;

    void* (*SteamApps)() = nullptr;
    int (*ISteamApps_GetLaunchCommandLine)(void* self, char* pszCommandLine, int cubCommandLine) =
        nullptr;
};

SteamFlatApi g_api{};

#ifdef _WIN32
std::vector<std::filesystem::path> CandidateDllPaths() {
    std::vector<std::filesystem::path> paths;
    wchar_t exeBuf[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exeBuf, MAX_PATH) > 0) {
        const auto exeDir = std::filesystem::path(exeBuf).parent_path();
        paths.push_back(exeDir / L"steam_api64.dll");
        paths.push_back(exeDir.parent_path() / L"steam_api64.dll");
    }
    paths.push_back(std::filesystem::current_path() / L"steam_api64.dll");
    return paths;
}

template <typename Fn>
bool ResolveSym(HMODULE mod, Fn& out, std::initializer_list<const char*> names) {
    for (const char* name : names) {
        if (auto* proc = GetProcAddress(mod, name)) {
            out = reinterpret_cast<Fn>(proc);
            return true;
        }
    }
    out = nullptr;
    return false;
}
#endif

uint64_t ExtractConnectLobbyArg(const char* cmdLine) {
    if (!cmdLine || cmdLine[0] == '\0') {
        return 0;
    }
    const char* tag = std::strstr(cmdLine, "+connect_lobby");
    if (!tag) {
        return 0;
    }
    tag += std::strlen("+connect_lobby");
    while (*tag == ' ' || *tag == '\t' || *tag == '"') {
        ++tag;
    }
    char* endPtr = nullptr;
    const unsigned long long val = std::strtoull(tag, &endPtr, 10);
    return (endPtr != tag && val != 0) ? static_cast<uint64_t>(val) : 0;
}

} // namespace

SteamworksHLE& SteamworksHLE::Instance() {
    static SteamworksHLE instance;
    return instance;
}

bool SteamworksHLE::IsRuntimeDllPresent() {
#ifdef _WIN32
    for (const auto& p : CandidateDllPaths()) {
        std::error_code ec;
        if (std::filesystem::exists(p, ec)) {
            return true;
        }
    }
    HMODULE probe = LoadLibraryExW(L"steam_api64.dll", nullptr, LOAD_LIBRARY_AS_DATAFILE);
    if (probe) {
        FreeLibrary(probe);
        return true;
    }
#endif
    return false;
}

SteamworksHLE::SteamworksHLE() {
    m_localVirtualIp.store(10u | (244u << 8) | (0u << 16) | (1u << 24)); // 10.244.0.1
}

SteamworksHLE::~SteamworksHLE() {
    Shutdown();
}

uint32_t SteamworksHLE::ComputeDeterministicVirtualIp(uint64_t steamId) {
    if (steamId == 0) {
        steamId = 0x1000000000000001ULL;
    }
    uint64_t h = steamId;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    const uint32_t x = 1u + static_cast<uint32_t>(h % 254ULL);
    const uint32_t y = 1u + static_cast<uint32_t>((h >> 16) % 254ULL);
    return 10u | (244u << 8) | (x << 16) | (y << 24);
}

bool SteamworksHLE::LoadSteamApiLibrary() {
#ifdef _WIN32
    if (m_dllHandle != nullptr) {
        return true;
    }
    HMODULE mod = nullptr;
    for (const auto& candidate : CandidateDllPaths()) {
        std::error_code ec;
        if (std::filesystem::exists(candidate, ec)) {
            mod = LoadLibraryW(candidate.c_str());
            if (mod) {
                break;
            }
        }
    }
    if (!mod) {
        mod = LoadLibraryW(L"steam_api64.dll");
    }
    if (!mod) {
        LOG_INFO(Lib_Net, "steam_api64.dll not found; running in offline mode.");
        return false;
    }

    g_api = {};
    ResolveSym(mod, g_api.InitFlat, {"SteamAPI_InitFlat"});
    ResolveSym(mod, g_api.InitLegacy, {"SteamAPI_InitSafe", "SteamAPI_Init"});
    const bool ok =
        (g_api.InitFlat != nullptr || g_api.InitLegacy != nullptr) &&
        ResolveSym(mod, g_api.Shutdown, {"SteamAPI_Shutdown"}) &&
        ResolveSym(mod, g_api.GetHSteamPipe, {"SteamAPI_GetHSteamPipe"}) &&
        ResolveSym(mod, g_api.ManualDispatch_Init, {"SteamAPI_ManualDispatch_Init"}) &&
        ResolveSym(mod, g_api.ManualDispatch_RunFrame, {"SteamAPI_ManualDispatch_RunFrame"}) &&
        ResolveSym(mod, g_api.ManualDispatch_GetNextCallback,
                   {"SteamAPI_ManualDispatch_GetNextCallback"}) &&
        ResolveSym(mod, g_api.ManualDispatch_FreeLastCallback,
                   {"SteamAPI_ManualDispatch_FreeLastCallback"}) &&
        ResolveSym(mod, g_api.ManualDispatch_GetAPICallResult,
                   {"SteamAPI_ManualDispatch_GetAPICallResult"}) &&
        ResolveSym(mod, g_api.SteamUser,
                   {"SteamAPI_SteamUser_v023", "SteamAPI_SteamUser_v022",
                    "SteamAPI_SteamUser_v021"}) &&
        ResolveSym(mod, g_api.ISteamUser_GetSteamID, {"SteamAPI_ISteamUser_GetSteamID"}) &&
        ResolveSym(mod, g_api.SteamFriends,
                   {"SteamAPI_SteamFriends_v018", "SteamAPI_SteamFriends_v017"}) &&
        ResolveSym(mod, g_api.ISteamFriends_GetPersonaName,
                   {"SteamAPI_ISteamFriends_GetPersonaName"}) &&
        ResolveSym(mod, g_api.ISteamFriends_GetFriendPersonaName,
                   {"SteamAPI_ISteamFriends_GetFriendPersonaName"}) &&
        ResolveSym(mod, g_api.ISteamFriends_ActivateGameOverlay,
                   {"SteamAPI_ISteamFriends_ActivateGameOverlay"}) &&
        ResolveSym(mod, g_api.ISteamFriends_ActivateGameOverlayInviteDialog,
                   {"SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialog"}) &&
        ResolveSym(mod, g_api.SteamMatchmaking, {"SteamAPI_SteamMatchmaking_v009"}) &&
        ResolveSym(mod, g_api.ISteamMatchmaking_CreateLobby,
                   {"SteamAPI_ISteamMatchmaking_CreateLobby"}) &&
        ResolveSym(mod, g_api.ISteamMatchmaking_JoinLobby,
                   {"SteamAPI_ISteamMatchmaking_JoinLobby"}) &&
        ResolveSym(mod, g_api.ISteamMatchmaking_LeaveLobby,
                   {"SteamAPI_ISteamMatchmaking_LeaveLobby"}) &&
        ResolveSym(mod, g_api.ISteamMatchmaking_SetLobbyData,
                   {"SteamAPI_ISteamMatchmaking_SetLobbyData"}) &&
        ResolveSym(mod, g_api.ISteamMatchmaking_GetLobbyData,
                   {"SteamAPI_ISteamMatchmaking_GetLobbyData"}) &&
        ResolveSym(mod, g_api.ISteamMatchmaking_GetLobbyOwner,
                   {"SteamAPI_ISteamMatchmaking_GetLobbyOwner"}) &&
        ResolveSym(mod, g_api.ISteamMatchmaking_GetNumLobbyMembers,
                   {"SteamAPI_ISteamMatchmaking_GetNumLobbyMembers"}) &&
        ResolveSym(mod, g_api.ISteamMatchmaking_GetLobbyMemberByIndex,
                   {"SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex"}) &&
        ResolveSym(mod, g_api.ISteamMatchmaking_GetLobbyMemberLimit,
                   {"SteamAPI_ISteamMatchmaking_GetLobbyMemberLimit"}) &&
        ResolveSym(mod, g_api.ISteamMatchmaking_SendLobbyChatMsg,
                   {"SteamAPI_ISteamMatchmaking_SendLobbyChatMsg"}) &&
        ResolveSym(mod, g_api.ISteamMatchmaking_GetLobbyChatEntry,
                   {"SteamAPI_ISteamMatchmaking_GetLobbyChatEntry"}) &&
        ResolveSym(mod, g_api.ISteamMatchmaking_AddRequestLobbyListStringFilter,
                   {"SteamAPI_ISteamMatchmaking_AddRequestLobbyListStringFilter"}) &&
        ResolveSym(mod, g_api.ISteamMatchmaking_AddRequestLobbyListDistanceFilter,
                   {"SteamAPI_ISteamMatchmaking_AddRequestLobbyListDistanceFilter"}) &&
        ResolveSym(mod, g_api.ISteamMatchmaking_RequestLobbyList,
                   {"SteamAPI_ISteamMatchmaking_RequestLobbyList"}) &&
        ResolveSym(mod, g_api.ISteamMatchmaking_GetLobbyByIndex,
                   {"SteamAPI_ISteamMatchmaking_GetLobbyByIndex"}) &&
        ResolveSym(mod, g_api.SteamNetworkingMessages,
                   {"SteamAPI_SteamNetworkingMessages_SteamAPI_v002",
                    "SteamAPI_SteamNetworkingMessages_v002"}) &&
        ResolveSym(mod, g_api.ISteamNetworkingMessages_SendMessageToUser,
                   {"SteamAPI_ISteamNetworkingMessages_SendMessageToUser"}) &&
        ResolveSym(mod, g_api.ISteamNetworkingMessages_ReceiveMessagesOnChannel,
                   {"SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel"}) &&
        ResolveSym(mod, g_api.ISteamNetworkingMessages_AcceptSessionWithUser,
                   {"SteamAPI_ISteamNetworkingMessages_AcceptSessionWithUser"});

    ResolveSym(mod, g_api.SteamNetworkingUtils,
               {"SteamAPI_SteamNetworkingUtils_SteamAPI_v004",
                "SteamAPI_SteamNetworkingUtils_SteamAPI_v003",
                "SteamAPI_SteamNetworkingUtils_v004"});
    ResolveSym(mod, g_api.ISteamNetworkingUtils_InitRelayNetworkAccess,
               {"SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess"});
    ResolveSym(mod, g_api.Identity_Clear, {"SteamAPI_SteamNetworkingIdentity_Clear"});
    ResolveSym(mod, g_api.Identity_SetSteamID64,
               {"SteamAPI_SteamNetworkingIdentity_SetSteamID64"});
    ResolveSym(mod, g_api.Identity_GetSteamID64,
               {"SteamAPI_SteamNetworkingIdentity_GetSteamID64"});
    ResolveSym(mod, g_api.Message_Release, {"SteamAPI_SteamNetworkingMessage_t_Release"});
    ResolveSym(mod, g_api.SteamApps, {"SteamAPI_SteamApps_v008"});
    ResolveSym(mod, g_api.ISteamApps_GetLaunchCommandLine,
               {"SteamAPI_ISteamApps_GetLaunchCommandLine"});

    if (!ok) {
        LOG_WARNING(Lib_Net, "steam_api64.dll is missing required flat API exports; offline mode.");
        FreeLibrary(mod);
        g_api = {};
        return false;
    }

    m_dllHandle = mod;
    return true;
#else
    return false;
#endif
}

void SteamworksHLE::UnloadSteamApiLibrary() {
#ifdef _WIN32
    if (m_dllHandle) {
        FreeLibrary(static_cast<HMODULE>(m_dllHandle));
        m_dllHandle = nullptr;
    }
#endif
    g_api = {};
}

bool SteamworksHLE::Initialize() {
    if (m_initialized.load()) {
        return true;
    }
    if (!LoadSteamApiLibrary()) {
        return false;
    }

#ifdef _WIN32
    char appIdBuf[32]{};
    if (GetEnvironmentVariableA("SteamAppId", appIdBuf, sizeof(appIdBuf)) == 0) {
        std::error_code ec;
        if (!std::filesystem::exists("steam_appid.txt", ec)) {
            SetEnvironmentVariableA("SteamAppId", "480");
            SetEnvironmentVariableA("SteamGameId", "480");
        }
    }
#endif

    LOG_INFO(Lib_Net, "Initializing Steamworks HLE runtime...");

    uint64_t bootInviteLobby = 0;
    {
        std::lock_guard apiLock(m_apiMutex);
        bool initOk = false;
        if (g_api.InitFlat) {
            char errMsg[1024]{};
            const int rc = g_api.InitFlat(&errMsg);
            initOk = (rc == 0);
            if (!initOk) {
                LOG_WARNING(Lib_Net, "SteamAPI_InitFlat returned {}: '{}'. Running offline.", rc,
                            errMsg);
            }
        } else if (g_api.InitLegacy) {
            initOk = g_api.InitLegacy();
            if (!initOk) {
                LOG_WARNING(Lib_Net, "SteamAPI_Init failed (Steam closed?). Running offline.");
            }
        }
        if (!initOk) {
            return false;
        }

        g_api.ManualDispatch_Init();

        if (g_api.SteamNetworkingUtils && g_api.ISteamNetworkingUtils_InitRelayNetworkAccess) {
            if (void* utils = g_api.SteamNetworkingUtils()) {
                g_api.ISteamNetworkingUtils_InitRelayNetworkAccess(utils);
            }
        }

        if (g_api.SteamApps && g_api.ISteamApps_GetLaunchCommandLine) {
            if (void* apps = g_api.SteamApps()) {
                char cmdBuf[1024]{};
                if (g_api.ISteamApps_GetLaunchCommandLine(apps, cmdBuf, sizeof(cmdBuf)) > 0) {
                    bootInviteLobby = ExtractConnectLobbyArg(cmdBuf);
                }
            }
        }
    }

#ifdef _WIN32
    if (bootInviteLobby == 0) {
        bootInviteLobby = ExtractConnectLobbyArg(GetCommandLineA());
    }
#endif

    m_initialized.store(true);
    m_running.store(true);

    const uint64_t myId = GetMySteamId();
    const uint32_t myIp = ComputeDeterministicVirtualIp(myId);
    m_localVirtualIp.store(myIp);

    const std::string myName = GetMyPersonaName();
    {
        std::lock_guard peerLock(m_peerMutex);
        m_steamIdToIp[myId] = myIp;
        m_ipToSteamId[myIp] = myId;
        m_steamIdToName[myId] = myName;
        m_nameToSteamId[myName] = myId;
    }

    LOG_INFO(Lib_Net, "Steamworks active: Persona='{}', SteamID={}, VirtualIP={}", myName, myId,
             GetLocalVirtualIpString());

    static std::once_flag s_quickExitOnce;
    std::call_once(s_quickExitOnce, [] {
        std::at_quick_exit([] { SteamworksHLE::Instance().Shutdown(); });
    });

    m_callbackThread = std::thread(&SteamworksHLE::CallbackThread, this);

    if (bootInviteLobby != 0) {
        LOG_INFO(Lib_NpMatching2, "Detected +connect_lobby {} on launch; joining lobby...",
                 bootInviteLobby);
        JoinLobby(bootInviteLobby, true);
    }

    return true;
}

void SteamworksHLE::Shutdown() {
    if (!m_initialized.load()) {
        return;
    }
    m_running.store(false);
    m_lobbyCv.notify_all();
    if (m_callbackThread.joinable()) {
        m_callbackThread.join();
    }

    LeaveLobby();

    {
        std::lock_guard apiLock(m_apiMutex);
        if (g_api.Shutdown) {
            g_api.Shutdown();
        }
    }
    m_initialized.store(false);
    UnloadSteamApiLibrary();
    LOG_INFO(Lib_Net, "Steamworks shutdown completed.");
}

void SteamworksHLE::NotifyNpReady() {
    const bool wasReady = m_npReady.exchange(true);
    if (wasReady) {
        return;
    }
    uint64_t inviteLobby = 0;
    uint64_t inviteOwner = 0;
    {
        std::lock_guard lock(m_lobbyMutex);
        inviteLobby = m_pendingInviteLobbyId;
        inviteOwner = m_pendingInviteOwnerId;
        m_pendingInviteLobbyId = 0;
        m_pendingInviteOwnerId = 0;
    }
    if (inviteLobby != 0 && inviteOwner != 0) {
        DeliverSessionInvite(inviteLobby, inviteOwner);
    }
}

void SteamworksHLE::CallbackThread() {
    while (m_running.load()) {
        PumpCallbacksOnce();
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
}

void SteamworksHLE::PumpCallbacksOnce() {
    struct DispatchedEvent {
        int32_t callbackId = 0;
        bool isCallResult = false;
        bool ioFailure = false;
        uint64_t asyncCall = 0;
        std::vector<uint8_t> data;
    };

    std::vector<DispatchedEvent> events;
    {
        std::lock_guard apiLock(m_apiMutex);
        if (!m_initialized.load() || !g_api.GetHSteamPipe || !g_api.ManualDispatch_RunFrame) {
            return;
        }
        const int32_t pipe = g_api.GetHSteamPipe();
        if (pipe == 0) {
            return;
        }
        g_api.ManualDispatch_RunFrame(pipe);

        FlatCallbackMsg msg{};
        while (g_api.ManualDispatch_GetNextCallback(pipe, &msg)) {
            if (msg.m_iCallback == kCallbackSteamAPICallCompleted && msg.m_pubParam &&
                msg.m_cubParam >= static_cast<int32_t>(sizeof(FlatSteamAPICallCompleted))) {
                FlatSteamAPICallCompleted completed{};
                std::memcpy(&completed, msg.m_pubParam, sizeof(completed));
                const uint32_t resultSize = std::min<uint32_t>(completed.m_cubParam, 8192u);
                if (resultSize > 0) {
                    DispatchedEvent ev{};
                    ev.callbackId = completed.m_iCallback;
                    ev.isCallResult = true;
                    ev.asyncCall = completed.m_hAsyncCall;
                    ev.data.resize(resultSize);
                    bool failed = false;
                    if (g_api.ManualDispatch_GetAPICallResult(
                            pipe, completed.m_hAsyncCall, ev.data.data(),
                            static_cast<int>(resultSize), completed.m_iCallback, &failed)) {
                        ev.ioFailure = failed;
                        events.push_back(std::move(ev));
                    }
                }
            } else if (msg.m_pubParam && msg.m_cubParam > 0 && msg.m_cubParam <= 8192) {
                DispatchedEvent ev{};
                ev.callbackId = msg.m_iCallback;
                ev.data.assign(msg.m_pubParam, msg.m_pubParam + msg.m_cubParam);
                events.push_back(std::move(ev));
            }
            g_api.ManualDispatch_FreeLastCallback(pipe);
        }
    }

    for (const auto& ev : events) {
        switch (ev.callbackId) {
        case kCallbackLobbyCreated:
            if (ev.data.size() >= sizeof(FlatLobbyCreated)) {
                FlatLobbyCreated r{};
                std::memcpy(&r, ev.data.data(), sizeof(r));
                HandleLobbyCreated(r.m_eResult, r.m_ulSteamIDLobby, ev.ioFailure);
            }
            break;
        case kCallbackLobbyEnter:
            if (ev.data.size() >= sizeof(FlatLobbyEnter)) {
                FlatLobbyEnter r{};
                std::memcpy(&r, ev.data.data(), sizeof(r));
                HandleLobbyEntered(r.m_ulSteamIDLobby, r.m_EChatRoomEnterResponse, ev.ioFailure);
            }
            break;
        case kCallbackLobbyMatchList:
            if (ev.data.size() >= sizeof(FlatLobbyMatchList)) {
                FlatLobbyMatchList r{};
                std::memcpy(&r, ev.data.data(), sizeof(r));
                HandleLobbyMatchList(r.m_nLobbiesMatching, ev.ioFailure);
            }
            break;
        case kCallbackGameLobbyJoinRequested:
            if (ev.data.size() >= sizeof(FlatGameLobbyJoinRequested)) {
                FlatGameLobbyJoinRequested r{};
                std::memcpy(&r, ev.data.data(), sizeof(r));
                HandleGameLobbyJoinRequested(r.m_steamIDLobby);
            }
            break;
        case kCallbackLobbyChatUpdate:
            if (ev.data.size() >= sizeof(FlatLobbyChatUpdate)) {
                FlatLobbyChatUpdate r{};
                std::memcpy(&r, ev.data.data(), sizeof(r));
                HandleLobbyChatUpdate(r.m_ulSteamIDLobby, r.m_ulSteamIDUserChanged,
                                      r.m_rgfChatMemberStateChange);
            }
            break;
        case kCallbackLobbyChatMsg:
            if (ev.data.size() >= sizeof(FlatLobbyChatMsg)) {
                FlatLobbyChatMsg r{};
                std::memcpy(&r, ev.data.data(), sizeof(r));
                HandleLobbyChatMsg(r.m_ulSteamIDLobby, r.m_iChatID);
            }
            break;
        case kCallbackNetworkingMessagesSessionRequest:
            if (ev.data.size() >= sizeof(FlatSteamNetworkingIdentity)) {
                HandleSessionRequest(ev.data.data());
            }
            break;
        default:
            break;
        }
    }
}

uint64_t SteamworksHLE::GetMySteamId() const {
    if (!m_initialized.load()) {
        return 0x1000000000000001ULL;
    }
    std::lock_guard apiLock(m_apiMutex);
    if (!g_api.SteamUser || !g_api.ISteamUser_GetSteamID) {
        return 0x1000000000000001ULL;
    }
    void* user = g_api.SteamUser();
    return user ? g_api.ISteamUser_GetSteamID(user) : 0x1000000000000001ULL;
}

std::string SteamworksHLE::SanitizePersonaName(const char* persona, uint64_t fallbackSeed) {
    if (persona && persona[0] != '\0' && std::strcmp(persona, "[unknown]") != 0) {
        std::string sanitized;
        sanitized.reserve(16);
        for (const char* p = persona; *p != '\0' && sanitized.size() < 16; ++p) {
            const char c = *p;
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                c == '_' || c == '-') {
                sanitized.push_back(c);
            } else if (c == ' ') {
                sanitized.push_back('_');
            }
        }
        if (!sanitized.empty()) {
            return sanitized;
        }
    }
    return fmt::format("P_{:012x}", fallbackSeed & 0xFFFFFFFFFFFFULL);
}

std::string SteamworksHLE::GetMyPersonaName() const {
    if (!m_initialized.load()) {
        return "Player_1000";
    }
    const char* raw = nullptr;
    uint64_t myId = 0x1000000000000001ULL;
    {
        std::lock_guard apiLock(m_apiMutex);
        if (g_api.SteamUser && g_api.ISteamUser_GetSteamID) {
            if (void* u = g_api.SteamUser()) {
                myId = g_api.ISteamUser_GetSteamID(u);
            }
        }
        if (g_api.SteamFriends && g_api.ISteamFriends_GetPersonaName) {
            if (void* f = g_api.SteamFriends()) {
                raw = g_api.ISteamFriends_GetPersonaName(f);
            }
        }
    }
    return SanitizePersonaName(raw, myId);
}

std::string SteamworksHLE::GetPeerPersonaName(uint64_t steamId) const {
    if (steamId == 0) {
        return "Player_1000";
    }
    const uint64_t myId = GetMySteamId();
    if (steamId == myId) {
        return GetMyPersonaName();
    }

    {
        std::lock_guard peerLock(m_peerMutex);
        auto cached = m_steamIdToName.find(steamId);
        if (cached != m_steamIdToName.end() && !cached->second.empty()) {
            return cached->second;
        }
    }

    std::string candidate;
    if (m_initialized.load()) {
        std::lock_guard apiLock(m_apiMutex);
        if (g_api.SteamFriends && g_api.ISteamFriends_GetFriendPersonaName) {
            if (void* f = g_api.SteamFriends()) {
                const char* raw = g_api.ISteamFriends_GetFriendPersonaName(f, steamId);
                if (raw && raw[0] != '\0' && std::strcmp(raw, "[unknown]") != 0) {
                    candidate = SanitizePersonaName(raw, steamId);
                }
            }
        }
        const uint64_t lobbyId = m_currentLobbyId.load();
        if (candidate.empty() && lobbyId != 0 && g_api.SteamMatchmaking) {
            if (void* mm = g_api.SteamMatchmaking()) {
                if (g_api.ISteamMatchmaking_GetLobbyOwner(mm, lobbyId) == steamId) {
                    const char* host = g_api.ISteamMatchmaking_GetLobbyData(mm, lobbyId, "host");
                    if (host && host[0] != '\0') {
                        candidate = SanitizePersonaName(host, steamId);
                    }
                }
            }
        }
    }
    if (candidate.empty()) {
        candidate = SanitizePersonaName(nullptr, steamId);
    }

    // Disambiguate if two distinct Steam users in a 2v2 lobby share the same PSN handle.
    const std::string myName = GetMyPersonaName();
    std::lock_guard peerLock(m_peerMutex);
    auto existing = m_nameToSteamId.find(candidate);
    if (candidate == myName || (existing != m_nameToSteamId.end() && existing->second != steamId)) {
        const std::string suffix = fmt::format("_{:03x}", steamId & 0xFFFULL);
        if (candidate.size() + suffix.size() > 16) {
            candidate.resize(16 - suffix.size());
        }
        candidate += suffix;
    }
    return candidate;
}

void SteamworksHLE::FillOnlineId(char* outOnlineId, size_t maxLen) {
    if (!outOnlineId || maxLen == 0) {
        return;
    }
    const std::string name = GetMyPersonaName();
    std::memset(outOnlineId, 0, maxLen);
    std::strncpy(outOnlineId, name.c_str(), maxLen - 1);
}

void SteamworksHLE::FillNpId(uint8_t* outHandleData, size_t len) {
    if (!outHandleData || len == 0) {
        return;
    }
    const std::string name = GetMyPersonaName();
    std::memset(outHandleData, 0, len);
    std::strncpy(reinterpret_cast<char*>(outHandleData), name.c_str(), len - 1);
}

bool SteamworksHLE::CreateLobby(int maxMembers, bool openInviteOverlay) {
    if (!m_initialized.load()) {
        return false;
    }
    const int effectiveMax = std::clamp(maxMembers > 0 ? maxMembers : 4, 2, 8);
    {
        std::lock_guard lock(m_lobbyMutex);
        const uint64_t activeLobby = m_currentLobbyId.load();
        if (activeLobby != 0) {
            if (IsLobbyOwner() && effectiveMax <= m_lastRequestedMaxMembers) {
                if (openInviteOverlay) {
                    OpenInviteOverlay();
                }
                return true;
            }
        }
        if (m_lobbyCreationPending) {
            m_openOverlayOnCreate = m_openOverlayOnCreate || openInviteOverlay;
            return true;
        }
        m_lobbyCreationPending = true;
        m_openOverlayOnCreate = openInviteOverlay;
        m_lastRequestedMaxMembers = effectiveMax;
    }

    if (m_currentLobbyId.load() != 0) {
        uint64_t stale = m_currentLobbyId.exchange(0);
        std::lock_guard apiLock(m_apiMutex);
        if (stale != 0 && g_api.SteamMatchmaking) {
            if (void* mm = g_api.SteamMatchmaking()) {
                g_api.ISteamMatchmaking_LeaveLobby(mm, stale);
            }
        }
    }

    uint64_t hCall = 0;
    {
        std::lock_guard apiLock(m_apiMutex);
        if (g_api.SteamMatchmaking) {
            if (void* mm = g_api.SteamMatchmaking()) {
                hCall =
                    g_api.ISteamMatchmaking_CreateLobby(mm, kELobbyTypePublic, effectiveMax);
            }
        }
    }
    if (hCall == 0) {
        std::lock_guard lock(m_lobbyMutex);
        m_lobbyCreationPending = false;
        m_lobbyCv.notify_all();
        return false;
    }

    {
        std::lock_guard lock(m_lobbyMutex);
        m_pendingCreateCall = hCall;
    }
    LOG_INFO(Lib_NpMatching2, "Creating Steam public lobby (maxMembers={})...", effectiveMax);
    return true;
}

uint64_t SteamworksHLE::EnsureLobbyCreated(int maxMembers, int timeoutMs) {
    if (!m_initialized.load()) {
        return 0;
    }
    const int effectiveMax = std::clamp(maxMembers > 0 ? maxMembers : 4, 2, 8);
    if (m_currentLobbyId.load() != 0 && IsLobbyOwner() &&
        effectiveMax <= GetLobbyMemberLimit()) {
        return m_currentLobbyId.load();
    }
    if (!CreateLobby(effectiveMax, false)) {
        return 0;
    }
    std::unique_lock lock(m_lobbyMutex);
    m_lobbyCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this] {
        return (m_currentLobbyId.load() != 0 && !m_lobbyCreationPending) ||
               !m_lobbyCreationPending || !m_running.load();
    });
    return m_currentLobbyId.load();
}

void SteamworksHLE::SetLobbyData(const std::string& key, const std::string& value) {
    if (!m_initialized.load()) {
        return;
    }
    uint64_t lobbyId = 0;
    {
        std::lock_guard lock(m_lobbyMutex);
        lobbyId = m_currentLobbyId.load();
        if (lobbyId == 0 || m_lobbyCreationPending) {
            m_pendingLobbyData[key] = value;
            if (lobbyId == 0) {
                return;
            }
        }
    }
    std::lock_guard apiLock(m_apiMutex);
    if (g_api.SteamMatchmaking) {
        if (void* mm = g_api.SteamMatchmaking()) {
            g_api.ISteamMatchmaking_SetLobbyData(mm, lobbyId, key.c_str(), value.c_str());
        }
    }
}

std::string SteamworksHLE::GetLobbyDataFor(uint64_t lobbyId, const std::string& key) {
    if (!m_initialized.load() || lobbyId == 0) {
        return {};
    }
    std::lock_guard apiLock(m_apiMutex);
    if (g_api.SteamMatchmaking) {
        if (void* mm = g_api.SteamMatchmaking()) {
            const char* val = g_api.ISteamMatchmaking_GetLobbyData(mm, lobbyId, key.c_str());
            return val ? std::string(val) : std::string{};
        }
    }
    return {};
}

std::string SteamworksHLE::GetLobbyData(const std::string& key) {
    const uint64_t lobbyId = m_currentLobbyId.load();
    if (m_initialized.load() && lobbyId != 0) {
        std::string val = GetLobbyDataFor(lobbyId, key);
        if (!val.empty()) {
            return val;
        }
    }
    std::lock_guard lock(m_lobbyMutex);
    auto it = m_pendingLobbyData.find(key);
    return it != m_pendingLobbyData.end() ? it->second : std::string{};
}

bool SteamworksHLE::SendLobbyChatMsg(const void* data, size_t len) {
    const uint64_t lobbyId = m_currentLobbyId.load();
    if (!m_initialized.load() || lobbyId == 0 || !data || len == 0 || len > 4096) {
        return false;
    }
    std::lock_guard apiLock(m_apiMutex);
    if (g_api.SteamMatchmaking) {
        if (void* mm = g_api.SteamMatchmaking()) {
            return g_api.ISteamMatchmaking_SendLobbyChatMsg(mm, lobbyId, data,
                                                            static_cast<int>(len));
        }
    }
    return false;
}

uint64_t SteamworksHLE::GetLobbyOwnerSteamId() const {
    const uint64_t lobbyId = m_currentLobbyId.load();
    if (!m_initialized.load() || lobbyId == 0) {
        return 0;
    }
    std::lock_guard apiLock(m_apiMutex);
    if (g_api.SteamMatchmaking) {
        if (void* mm = g_api.SteamMatchmaking()) {
            return g_api.ISteamMatchmaking_GetLobbyOwner(mm, lobbyId);
        }
    }
    return 0;
}

bool SteamworksHLE::IsLobbyOwner() const {
    const uint64_t owner = GetLobbyOwnerSteamId();
    return owner != 0 && owner == GetMySteamId();
}

int SteamworksHLE::GetLobbyMemberLimit() const {
    const uint64_t lobbyId = m_currentLobbyId.load();
    if (!m_initialized.load() || lobbyId == 0) {
        return 4;
    }
    std::lock_guard apiLock(m_apiMutex);
    if (g_api.SteamMatchmaking && g_api.ISteamMatchmaking_GetLobbyMemberLimit) {
        if (void* mm = g_api.SteamMatchmaking()) {
            const int lim = g_api.ISteamMatchmaking_GetLobbyMemberLimit(mm, lobbyId);
            return lim > 0 ? lim : 4;
        }
    }
    return 4;
}

int SteamworksHLE::GetLobbyMemberCount() const {
    const uint64_t lobbyId = m_currentLobbyId.load();
    if (!m_initialized.load() || lobbyId == 0) {
        return 0;
    }
    std::lock_guard apiLock(m_apiMutex);
    if (g_api.SteamMatchmaking) {
        if (void* mm = g_api.SteamMatchmaking()) {
            return std::max(0, g_api.ISteamMatchmaking_GetNumLobbyMembers(mm, lobbyId));
        }
    }
    return 0;
}

std::vector<std::pair<uint64_t, std::string>> SteamworksHLE::GetLobbyMembers() const {
    std::vector<uint64_t> memberIds;
    const uint64_t lobbyId = m_currentLobbyId.load();
    if (m_initialized.load() && lobbyId != 0) {
        std::lock_guard apiLock(m_apiMutex);
        if (g_api.SteamMatchmaking) {
            if (void* mm = g_api.SteamMatchmaking()) {
                const int count = g_api.ISteamMatchmaking_GetNumLobbyMembers(mm, lobbyId);
                for (int i = 0; i < count; ++i) {
                    const uint64_t sid =
                        g_api.ISteamMatchmaking_GetLobbyMemberByIndex(mm, lobbyId, i);
                    if (sid != 0) {
                        memberIds.push_back(sid);
                    }
                }
            }
        }
    }

    std::vector<std::pair<uint64_t, std::string>> result;
    for (uint64_t sid : memberIds) {
        result.emplace_back(sid, GetPeerPersonaName(sid));
    }
    if (result.empty()) {
        result.emplace_back(GetMySteamId(), GetMyPersonaName());
    }
    return result;
}

void SteamworksHLE::SearchLobbies() {
    if (!m_initialized.load()) {
        return;
    }
    uint64_t hCall = 0;
    {
        std::lock_guard apiLock(m_apiMutex);
        if (g_api.SteamMatchmaking) {
            if (void* mm = g_api.SteamMatchmaking()) {
                if (g_api.ISteamMatchmaking_AddRequestLobbyListDistanceFilter) {
                    g_api.ISteamMatchmaking_AddRequestLobbyListDistanceFilter(
                        mm, kELobbyDistanceFilterWorldwide);
                }
                g_api.ISteamMatchmaking_AddRequestLobbyListStringFilter(
                    mm, "game", "JoJo_EoH", kELobbyComparisonEqual);
                hCall = g_api.ISteamMatchmaking_RequestLobbyList(mm);
            }
        }
    }
    if (hCall != 0) {
        std::lock_guard lock(m_lobbyMutex);
        m_lobbySearchPending = true;
        m_pendingSearchCall = hCall;
    }
}

std::vector<DiscoveredLobby> SteamworksHLE::SearchLobbiesSync(int timeoutMs) {
    if (!m_initialized.load()) {
        return {};
    }
    {
        std::lock_guard lock(m_lobbyMutex);
        m_lastSearchResults.clear();
        m_lobbySearchPending = true;
    }
    SearchLobbies();
    std::unique_lock lock(m_lobbyMutex);
    m_lobbyCv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                       [this] { return !m_lobbySearchPending || !m_running.load(); });
    return m_lastSearchResults;
}

bool SteamworksHLE::JoinLobby(uint64_t steamIdLobby, bool fromInvite) {
    if (!m_initialized.load() || steamIdLobby == 0) {
        return false;
    }
    const uint64_t cur = m_currentLobbyId.load();
    if (cur != 0 && cur != steamIdLobby) {
        LeaveLobby();
    }
    uint64_t hCall = 0;
    {
        std::lock_guard apiLock(m_apiMutex);
        if (g_api.SteamMatchmaking) {
            if (void* mm = g_api.SteamMatchmaking()) {
                hCall = g_api.ISteamMatchmaking_JoinLobby(mm, steamIdLobby);
            }
        }
    }
    if (hCall == 0) {
        return false;
    }
    {
        std::lock_guard lock(m_lobbyMutex);
        m_lobbyJoinPending = true;
        m_pendingEnterCall = hCall;
        m_pendingJoinIsInvite = fromInvite;
    }
    LOG_INFO(Lib_NpMatching2, "Joining Steam lobby {} (fromInvite={})...", steamIdLobby,
             fromInvite);
    return true;
}

bool SteamworksHLE::JoinLobbySync(uint64_t steamIdLobby, int timeoutMs, bool fromInvite) {
    if (!m_initialized.load() || steamIdLobby == 0) {
        return false;
    }
    if (m_currentLobbyId.load() == steamIdLobby) {
        return true;
    }
    if (!JoinLobby(steamIdLobby, fromInvite)) {
        return false;
    }
    std::unique_lock lock(m_lobbyMutex);
    m_lobbyCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this, steamIdLobby] {
        return m_currentLobbyId.load() == steamIdLobby || !m_lobbyJoinPending ||
               !m_running.load();
    });
    return m_currentLobbyId.load() == steamIdLobby;
}

void SteamworksHLE::LeaveLobby() {
    uint64_t lobbyId = 0;
    {
        std::lock_guard lock(m_lobbyMutex);
        lobbyId = m_currentLobbyId.exchange(0);
        m_lobbyCreationPending = false;
        m_lobbyJoinPending = false;
        m_pendingJoinIsInvite = false;
        m_pendingLobbyData.clear();
    }
    JoJoPatches::ClearSessionFpsOverride();
    if (m_initialized.load() && lobbyId != 0) {
        LOG_INFO(Lib_NpMatching2, "Leaving Steam lobby {}", lobbyId);
        std::lock_guard apiLock(m_apiMutex);
        if (g_api.SteamMatchmaking) {
            if (void* mm = g_api.SteamMatchmaking()) {
                g_api.ISteamMatchmaking_LeaveLobby(mm, lobbyId);
            }
        }
    }
    m_lobbyCv.notify_all();
}

void SteamworksHLE::OpenInviteOverlay() {
    if (!m_initialized.load()) {
        return;
    }
    const uint64_t lobbyId = m_currentLobbyId.load();
    std::lock_guard apiLock(m_apiMutex);
    if (!g_api.SteamFriends) {
        return;
    }
    if (void* f = g_api.SteamFriends()) {
        if (lobbyId != 0 && g_api.ISteamFriends_ActivateGameOverlayInviteDialog) {
            g_api.ISteamFriends_ActivateGameOverlayInviteDialog(f, lobbyId);
        } else if (g_api.ISteamFriends_ActivateGameOverlay) {
            g_api.ISteamFriends_ActivateGameOverlay(f, "Friends");
        }
    }
}

void SteamworksHLE::SetLobbyChatMsgCallback(LobbyChatMsgCallback cb) {
    std::lock_guard lock(m_cbMutex);
    m_lobbyChatMsgCb = std::move(cb);
}

void SteamworksHLE::SetLobbyMemberChangedCallback(LobbyMemberChangedCallback cb) {
    std::lock_guard lock(m_cbMutex);
    m_lobbyMemberChangedCb = std::move(cb);
}

bool SteamworksHLE::IsVirtualPeerIp(uint32_t ip) const {
    return (ip & 0x0000FFFFu) == (10u | (244u << 8)); // 10.244.0.0/16
}

std::string SteamworksHLE::GetLocalVirtualIpString() const {
    const uint32_t ip = m_localVirtualIp.load();
    return fmt::format("{}.{}.{}.{}", ip & 0xFFu, (ip >> 8) & 0xFFu, (ip >> 16) & 0xFFu,
                       (ip >> 24) & 0xFFu);
}

bool SteamworksHLE::HasActivePeer() const {
    std::lock_guard lock(m_peerMutex);
    return m_lastPeerSteamId != 0;
}

uint32_t SteamworksHLE::GetActivePeerIp() const {
    std::lock_guard lock(m_peerMutex);
    if (m_lastPeerSteamId != 0) {
        auto it = m_steamIdToIp.find(m_lastPeerSteamId);
        if (it != m_steamIdToIp.end()) {
            return it->second;
        }
    }
    return 10u | (244u << 8) | (0u << 16) | (2u << 24);
}

uint32_t SteamworksHLE::RegisterPeer(uint64_t steamId) {
    if (steamId == 0) {
        return 0;
    }
    if (steamId == GetMySteamId()) {
        return m_localVirtualIp.load();
    }

    const std::string peerName = GetPeerPersonaName(steamId);
    std::lock_guard lock(m_peerMutex);
    m_steamIdToName[steamId] = peerName;
    if (!peerName.empty()) {
        m_nameToSteamId[peerName] = steamId;
    }

    auto it = m_steamIdToIp.find(steamId);
    if (it != m_steamIdToIp.end()) {
        m_lastPeerSteamId = steamId;
        return it->second;
    }

    uint32_t ip = ComputeDeterministicVirtualIp(steamId);
    for (uint32_t probe = 0; probe < 254; ++probe) {
        auto used = m_ipToSteamId.find(ip);
        if (ip != m_localVirtualIp.load() &&
            (used == m_ipToSteamId.end() || used->second == steamId)) {
            break;
        }
        const uint32_t x = (ip >> 16) & 0xFFu;
        const uint32_t y = 1u + (((ip >> 24) & 0xFFu) % 254u);
        ip = 10u | (244u << 8) | (x << 16) | (y << 24);
    }

    m_steamIdToIp[steamId] = ip;
    m_ipToSteamId[ip] = steamId;
    m_lastPeerSteamId = steamId;
    LOG_INFO(Lib_Net, "Registered virtual peer IP {}.{}.{}.{} for SteamID={} ('{}')", ip & 0xFFu,
             (ip >> 8) & 0xFFu, (ip >> 16) & 0xFFu, (ip >> 24) & 0xFFu, steamId, peerName);
    return ip;
}

void SteamworksHLE::RegisterLobbyMembers(uint64_t lobbyId) {
    if (!m_initialized.load() || lobbyId == 0) {
        return;
    }
    std::vector<uint64_t> members;
    {
        std::lock_guard apiLock(m_apiMutex);
        if (g_api.SteamMatchmaking) {
            if (void* mm = g_api.SteamMatchmaking()) {
                const int count = g_api.ISteamMatchmaking_GetNumLobbyMembers(mm, lobbyId);
                for (int i = 0; i < count; ++i) {
                    const uint64_t sid =
                        g_api.ISteamMatchmaking_GetLobbyMemberByIndex(mm, lobbyId, i);
                    if (sid != 0) {
                        members.push_back(sid);
                    }
                }
            }
        }
    }
    const uint64_t myId = GetMySteamId();
    for (uint64_t sid : members) {
        if (sid != myId) {
            RegisterPeer(sid);
        }
    }
}

uint64_t SteamworksHLE::GetSteamIdFromIp(uint32_t ip) const {
    std::lock_guard lock(m_peerMutex);
    auto it = m_ipToSteamId.find(ip);
    return it != m_ipToSteamId.end() ? it->second : 0;
}

uint32_t SteamworksHLE::GetIpFromSteamId(uint64_t steamId) const {
    if (steamId == 0) {
        return 0;
    }
    if (steamId == GetMySteamId()) {
        return m_localVirtualIp.load();
    }
    std::lock_guard lock(m_peerMutex);
    auto it = m_steamIdToIp.find(steamId);
    return it != m_steamIdToIp.end() ? it->second : 0;
}

uint32_t SteamworksHLE::GetPeerIpByName(const std::string& onlineId) const {
    {
        std::lock_guard lock(m_peerMutex);
        auto nameIt = m_nameToSteamId.find(onlineId);
        if (nameIt != m_nameToSteamId.end()) {
            auto ipIt = m_steamIdToIp.find(nameIt->second);
            if (ipIt != m_steamIdToIp.end()) {
                return ipIt->second;
            }
        }
    }
    const uint64_t lobbyId = m_currentLobbyId.load();
    if (lobbyId != 0) {
        const_cast<SteamworksHLE*>(this)->RegisterLobbyMembers(lobbyId);
        std::lock_guard lock(m_peerMutex);
        auto nameIt = m_nameToSteamId.find(onlineId);
        if (nameIt != m_nameToSteamId.end()) {
            auto ipIt = m_steamIdToIp.find(nameIt->second);
            if (ipIt != m_steamIdToIp.end()) {
                return ipIt->second;
            }
        }
    }
    return 0;
}

int SteamworksHLE::SendTo(const void* buf, size_t len, uint32_t destIp, uint16_t destPort,
                          int channel, uint16_t srcPort) {
    constexpr size_t kMaxSafePacketSize = 65500;
    constexpr size_t kHeaderSize = 8;
    if (!m_initialized.load() || buf == nullptr || len == 0 || len > kMaxSafePacketSize) {
        return -1;
    }

    uint64_t targetSteamId = GetSteamIdFromIp(destIp);
    if (targetSteamId == 0 && IsVirtualPeerIp(destIp)) {
        const uint64_t lobbyId = m_currentLobbyId.load();
        if (lobbyId != 0) {
            RegisterLobbyMembers(lobbyId);
            targetSteamId = GetSteamIdFromIp(destIp);
        }
    }
    if (targetSteamId == 0 || targetSteamId == GetMySteamId()) {
        return -1;
    }

    std::array<uint8_t, 2048 + kHeaderSize> stackPacket;
    std::vector<uint8_t> heapPacket;
    uint8_t* wirePtr = nullptr;
    const size_t wireLen = kHeaderSize + len;
    if (wireLen <= stackPacket.size()) {
        wirePtr = stackPacket.data();
    } else {
        heapPacket.resize(wireLen);
        wirePtr = heapPacket.data();
    }

    wirePtr[0] = 'J';
    wirePtr[1] = 'U';
    wirePtr[2] = 'D';
    wirePtr[3] = 'P';
    wirePtr[4] = static_cast<uint8_t>(srcPort & 0xFFu);
    wirePtr[5] = static_cast<uint8_t>((srcPort >> 8) & 0xFFu);
    wirePtr[6] = static_cast<uint8_t>(destPort & 0xFFu);
    wirePtr[7] = static_cast<uint8_t>((destPort >> 8) & 0xFFu);
    std::memcpy(wirePtr + kHeaderSize, buf, len);

    int res = -1;
    {
        std::lock_guard apiLock(m_apiMutex);
        if (!g_api.SteamNetworkingMessages ||
            !g_api.ISteamNetworkingMessages_SendMessageToUser) {
            return -1;
        }
        void* nm = g_api.SteamNetworkingMessages();
        if (!nm) {
            return -1;
        }
        FlatSteamNetworkingIdentity identity{};
        if (g_api.Identity_SetSteamID64) {
            if (g_api.Identity_Clear) {
                g_api.Identity_Clear(&identity);
            }
            g_api.Identity_SetSteamID64(&identity, targetSteamId);
        } else {
            identity.m_eType = 16;
            identity.m_cbSize = 8;
            identity.m_steamID64 = targetSteamId;
        }
        res = g_api.ISteamNetworkingMessages_SendMessageToUser(
            nm, &identity, wirePtr, static_cast<uint32_t>(wireLen),
            kSteamNetworkingSendUnreliableNoDelay |
                kSteamNetworkingSendAutoRestartBrokenSession,
            channel);
    }

    return res == kEResultOK ? static_cast<int>(len) : -1;
}

int SteamworksHLE::RecvFrom(void* buf, size_t len, uint32_t* srcIp, uint16_t* srcPort,
                            int channel, uint16_t* dstPort) {
    constexpr int32_t kMaxSafePacketSize = 65535;
    if (!m_initialized.load() || buf == nullptr || len == 0) {
        return 0;
    }

    FlatSteamNetworkingMessage* pMsg = nullptr;
    uint64_t senderSteamId = 0;
    {
        std::lock_guard apiLock(m_apiMutex);
        if (!g_api.SteamNetworkingMessages ||
            !g_api.ISteamNetworkingMessages_ReceiveMessagesOnChannel) {
            return 0;
        }
        void* nm = g_api.SteamNetworkingMessages();
        if (!nm) {
            return 0;
        }
        const int count =
            g_api.ISteamNetworkingMessages_ReceiveMessagesOnChannel(nm, channel, &pMsg, 1);
        if (count <= 0 || pMsg == nullptr) {
            return 0;
        }
        if (g_api.Identity_GetSteamID64) {
            senderSteamId = g_api.Identity_GetSteamID64(&pMsg->m_identityPeer);
        } else if (pMsg->m_identityPeer.m_eType == 16) {
            senderSteamId = pMsg->m_identityPeer.m_steamID64;
        }
    }

    auto releaseMsg = [&](FlatSteamNetworkingMessage* m) {
        std::lock_guard apiLock(m_apiMutex);
        if (g_api.Message_Release) {
            g_api.Message_Release(m);
        } else if (m->m_pfnRelease) {
            m->m_pfnRelease(m);
        }
    };

    if (pMsg->m_cbSize <= 0 || pMsg->m_cbSize > kMaxSafePacketSize || pMsg->m_pData == nullptr) {
        releaseMsg(pMsg);
        return 0;
    }

    const auto* raw = static_cast<const uint8_t*>(pMsg->m_pData);
    const size_t rawSize = static_cast<size_t>(pMsg->m_cbSize);
    uint16_t parsedSrcPort = 3658;
    uint16_t parsedDstPort = 3658;
    size_t payloadOffset = 0;

    if (rawSize >= 8 && raw[0] == 'J' && raw[1] == 'U' && raw[2] == 'D' && raw[3] == 'P') {
        parsedSrcPort = static_cast<uint16_t>(raw[4]) | (static_cast<uint16_t>(raw[5]) << 8);
        parsedDstPort = static_cast<uint16_t>(raw[6]) | (static_cast<uint16_t>(raw[7]) << 8);
        payloadOffset = 8;
    }

    const size_t payloadLen = rawSize - payloadOffset;
    const size_t copySize = std::min(len, payloadLen);
    if (copySize > 0) {
        std::memcpy(buf, raw + payloadOffset, copySize);
    }
    releaseMsg(pMsg);

    const uint32_t peerIp = senderSteamId != 0 ? RegisterPeer(senderSteamId) : 0;
    if (srcIp) {
        *srcIp = peerIp;
    }
    if (srcPort) {
        *srcPort = parsedSrcPort != 0 ? parsedSrcPort : 3658;
    }
    if (dstPort) {
        *dstPort = parsedDstPort;
    }
    return static_cast<int>(copySize);
}

void SteamworksHLE::DeliverSessionInvite(uint64_t lobbyId, uint64_t ownerSteamId) {
    const std::string ownerName = GetPeerPersonaName(ownerSteamId);
    const std::string myName = GetMyPersonaName();
    Libraries::UserService::OrbisUserServiceUserId userId = 1000;
    if (Libraries::UserService::sceUserServiceGetInitialUser(&userId) < 0 || userId <= 0) {
        userId = 1000;
    }
    LOG_INFO(Lib_NpMatching2,
             "Delivering Steam lobby invite as PS4 SessionInvitation: lobby={} host='{}' ({})",
             lobbyId, ownerName, ownerSteamId);
    Libraries::Np::NpHandler::GetInstance().PostSessionInvitationEvent(
        userId, std::to_string(lobbyId), "1", myName, ownerName, ownerSteamId);
}

void SteamworksHLE::HandleLobbyCreated(int32_t eResult, uint64_t lobbyId, bool ioFailure) {
    if (ioFailure || eResult != kEResultOK || lobbyId == 0) {
        LOG_ERROR(Lib_NpMatching2, "Steam lobby creation failed, result={} ioFailure={}", eResult,
                  ioFailure);
        {
            std::lock_guard lock(m_lobbyMutex);
            m_lobbyCreationPending = false;
        }
        m_lobbyCv.notify_all();
        return;
    }

    std::unordered_map<std::string, std::string> pendingData;
    bool openOverlay = false;
    {
        std::lock_guard lock(m_lobbyMutex);
        m_currentLobbyId.store(lobbyId);
        m_lobbyCreationPending = false;
        pendingData.swap(m_pendingLobbyData);
        openOverlay = m_openOverlayOnCreate;
        m_openOverlayOnCreate = false;
    }

    JoJoPatches::ClearSessionFpsOverride();
    const std::string myName = GetMyPersonaName();
    const std::string fpsStr = std::to_string(JoJoPatches::GetEffectiveFps());

    {
        std::lock_guard apiLock(m_apiMutex);
        if (g_api.SteamMatchmaking) {
            if (void* mm = g_api.SteamMatchmaking()) {
                g_api.ISteamMatchmaking_SetLobbyData(mm, lobbyId, "game", "JoJo_EoH");
                g_api.ISteamMatchmaking_SetLobbyData(mm, lobbyId, "title", "Eyes of Heaven");
                g_api.ISteamMatchmaking_SetLobbyData(mm, lobbyId, "host", myName.c_str());
                g_api.ISteamMatchmaking_SetLobbyData(mm, lobbyId, "fps_mode", fpsStr.c_str());
                for (const auto& [k, v] : pendingData) {
                    g_api.ISteamMatchmaking_SetLobbyData(mm, lobbyId, k.c_str(), v.c_str());
                }
            }
        }
    }

    LOG_INFO(Lib_NpMatching2, "Steam lobby created: lobbyId={} fps_mode={}", lobbyId, fpsStr);
    m_lobbyCv.notify_all();

    if (openOverlay) {
        OpenInviteOverlay();
    }
}

void SteamworksHLE::HandleLobbyEntered(uint64_t lobbyId, uint32_t enterResponse, bool ioFailure) {
    bool wasInvite = false;
    if (ioFailure || enterResponse != kEChatRoomEnterResponseSuccess || lobbyId == 0) {
        LOG_ERROR(Lib_NpMatching2, "Steam lobby join failed: lobbyId={} response={} ioFailure={}",
                  lobbyId, enterResponse, ioFailure);
        {
            std::lock_guard lock(m_lobbyMutex);
            m_lobbyJoinPending = false;
            m_pendingJoinIsInvite = false;
        }
        m_lobbyCv.notify_all();
        return;
    }

    {
        std::lock_guard lock(m_lobbyMutex);
        m_currentLobbyId.store(lobbyId);
        m_lobbyCreationPending = false;
        m_lobbyJoinPending = false;
        wasInvite = m_pendingJoinIsInvite;
        m_pendingJoinIsInvite = false;
    }

    RegisterLobbyMembers(lobbyId);

    const uint64_t ownerSteamId = GetLobbyOwnerSteamId();
    const uint64_t mySteamId = GetMySteamId();
    if (ownerSteamId != 0 && ownerSteamId != mySteamId) {
        RegisterPeer(ownerSteamId);
        const std::string fpsStr = GetLobbyDataFor(lobbyId, "fps_mode");
        if (!fpsStr.empty()) {
            const uint32_t hostFps = static_cast<uint32_t>(std::strtoul(fpsStr.c_str(), nullptr, 10));
            if (hostFps == 30 || hostFps == 60) {
                JoJoPatches::EnforceSessionFpsMode(hostFps);
            }
        }
    }

    m_lobbyCv.notify_all();
    LOG_INFO(Lib_NpMatching2, "Entered Steam lobby {} (owner={}, wasInvite={})", lobbyId,
             ownerSteamId, wasInvite);

    if (wasInvite && ownerSteamId != 0 && ownerSteamId != mySteamId) {
        if (m_npReady.load()) {
            DeliverSessionInvite(lobbyId, ownerSteamId);
        } else {
            std::lock_guard lock(m_lobbyMutex);
            m_pendingInviteLobbyId = lobbyId;
            m_pendingInviteOwnerId = ownerSteamId;
            LOG_INFO(Lib_NpMatching2,
                     "Buffered boot-time Steam invite (lobby={}) until guest NP stack initializes.",
                     lobbyId);
        }
    }
}

void SteamworksHLE::HandleLobbyMatchList(uint32_t lobbiesMatching, bool ioFailure) {
    std::vector<DiscoveredLobby> discovered;
    if (!ioFailure && lobbiesMatching > 0) {
        const uint64_t myId = GetMySteamId();
        std::lock_guard apiLock(m_apiMutex);
        if (g_api.SteamMatchmaking) {
            if (void* mm = g_api.SteamMatchmaking()) {
                const uint32_t cap = std::min<uint32_t>(lobbiesMatching, 64u);
                for (uint32_t i = 0; i < cap; ++i) {
                    const uint64_t lid =
                        g_api.ISteamMatchmaking_GetLobbyByIndex(mm, static_cast<int>(i));
                    if (lid == 0) {
                        continue;
                    }
                    const uint64_t owner = g_api.ISteamMatchmaking_GetLobbyOwner(mm, lid);
                    if (owner == myId) {
                        continue;
                    }
                    DiscoveredLobby info{};
                    info.lobbyId = lid;
                    info.ownerSteamId = owner;
                    const char* host = g_api.ISteamMatchmaking_GetLobbyData(mm, lid, "host");
                    info.hostName = (host && host[0] != '\0') ? SanitizePersonaName(host, owner)
                                                              : SanitizePersonaName(nullptr, owner);
                    const char* ext = g_api.ISteamMatchmaking_GetLobbyData(mm, lid, "ps4_room_ext");
                    if (ext) {
                        info.roomExtHex = ext;
                    }
                    const char* fps = g_api.ISteamMatchmaking_GetLobbyData(mm, lid, "fps_mode");
                    if (fps && fps[0] != '\0') {
                        const uint32_t parsed =
                            static_cast<uint32_t>(std::strtoul(fps, nullptr, 10));
                        if (parsed == 30 || parsed == 60) {
                            info.fpsMode = parsed;
                        }
                    }
                    info.numMembers =
                        std::max(1, g_api.ISteamMatchmaking_GetNumLobbyMembers(mm, lid));
                    info.maxMembers =
                        g_api.ISteamMatchmaking_GetLobbyMemberLimit
                            ? std::max(info.numMembers,
                                       g_api.ISteamMatchmaking_GetLobbyMemberLimit(mm, lid))
                            : 4;
                    if (info.maxMembers <= 0) {
                        info.maxMembers = 4;
                    }
                    discovered.push_back(std::move(info));
                }
            }
        }
    }

    LOG_INFO(Lib_NpMatching2, "Steam worldwide lobby search found {} joinable JoJo_EoH lobbies",
             discovered.size());
    {
        std::lock_guard lock(m_lobbyMutex);
        m_lastSearchResults = std::move(discovered);
        m_lobbySearchPending = false;
    }
    m_lobbyCv.notify_all();
}

void SteamworksHLE::HandleGameLobbyJoinRequested(uint64_t lobbyId) {
    LOG_INFO(Lib_NpMatching2, "Steam friend lobby invite accepted: joining lobbyId={}", lobbyId);
    JoinLobby(lobbyId, true);
}

void SteamworksHLE::HandleLobbyChatUpdate(uint64_t lobbyId, uint64_t userChanged,
                                          uint32_t stateChange) {
    LOG_INFO(Lib_NpMatching2, "Steam lobby member update: lobby={} user={} state={:#x}", lobbyId,
             userChanged, stateChange);
    if (stateChange & kEChatMemberStateChangeEntered) {
        RegisterPeer(userChanged);
    }

    LobbyMemberChangedCallback cb;
    {
        std::lock_guard lock(m_cbMutex);
        cb = m_lobbyMemberChangedCb;
    }
    if (cb) {
        cb(lobbyId, userChanged, stateChange);
    }
}

void SteamworksHLE::HandleLobbyChatMsg(uint64_t lobbyId, uint32_t chatId) {
    uint8_t buf[4096];
    uint64_t sender = 0;
    int entryType = 0;
    int len = 0;
    {
        std::lock_guard apiLock(m_apiMutex);
        if (g_api.SteamMatchmaking && g_api.ISteamMatchmaking_GetLobbyChatEntry) {
            if (void* mm = g_api.SteamMatchmaking()) {
                len = g_api.ISteamMatchmaking_GetLobbyChatEntry(
                    mm, lobbyId, static_cast<int>(chatId), &sender, buf, sizeof(buf), &entryType);
            }
        }
    }
    if (len <= 0 || sender == 0) {
        return;
    }

    LobbyChatMsgCallback cb;
    {
        std::lock_guard lock(m_cbMutex);
        cb = m_lobbyChatMsgCb;
    }
    if (cb) {
        cb(lobbyId, sender, buf, static_cast<size_t>(len));
    }
}

void SteamworksHLE::HandleSessionRequest(const void* remoteIdentityPtr) {
    const auto* remote = static_cast<const FlatSteamNetworkingIdentity*>(remoteIdentityPtr);
    uint64_t peerSteamId = 0;
    {
        std::lock_guard apiLock(m_apiMutex);
        if (g_api.Identity_GetSteamID64) {
            peerSteamId = g_api.Identity_GetSteamID64(remote);
        } else if (remote->m_eType == 16) {
            peerSteamId = remote->m_steamID64;
        }
        if (g_api.SteamNetworkingMessages &&
            g_api.ISteamNetworkingMessages_AcceptSessionWithUser) {
            if (void* nm = g_api.SteamNetworkingMessages()) {
                g_api.ISteamNetworkingMessages_AcceptSessionWithUser(nm, remote);
            }
        }
    }
    if (peerSteamId != 0) {
        LOG_INFO(Lib_Net, "Accepted Steam Networking session from SteamID={}", peerSteamId);
        RegisterPeer(peerSteamId);
    }
}

} // namespace Libraries::Network
