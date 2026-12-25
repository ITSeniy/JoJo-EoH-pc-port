// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <fmt/format.h>

#include "common/logging/log.h"
#include "core/libraries/net/net.h"
#include "core/libraries/net/net_p2p.h"
#include "core/libraries/net/net_upnp.h"
#include "core/libraries/np/np_error.h"
#include "core/libraries/np/np_handler/np_handler.h"
#include "core/libraries/np/np_matching2/np_matching2_internal.h"
#include "core/libraries/network/steamworks_hle.h"
#include "core/libraries/np/np_matching2/np_matching2_mm.h"
#include "core/libraries/np/np_matching2/np_matching2_signaling.h"
#include "core/libraries/np/np_signaling/np_signaling_transport.h"
#include "core/libraries/np/signaling_handler.h"
#include "shadnet.pb.h"
#include "shadnet/client.h"

namespace Libraries::Np::NpMatching2 {

namespace {

struct PendingRequest {
    OrbisNpMatching2ContextId ctx_id = 0;
    OrbisNpMatching2RequestId req_id = 0;
    OrbisNpMatching2Event req_event{};
    bool a_variant = false;
    OrbisNpMatching2RequestCallback request_cb = nullptr;
    void* request_cb_arg = nullptr;
};

struct MmClientState {
    std::shared_ptr<ShadNet::ShadNetClient> client;
    std::mutex mutex;
    u32 server_addr = 0;
    u16 server_udp_port = 0;
    bool matching2_enabled = false;

    std::mutex pending_mutex;
    std::map<u64, PendingRequest> pending;

    std::mutex sig_mutex;
    std::condition_variable sig_cv;
    std::map<u64, std::pair<ShadNet::ErrorType, std::vector<u8>>> sig_replies;
};

MmClientState g_mm;

u32 IpStringToAddr(std::string_view ip) {
    u32 a, b, c, d;
    if (std::sscanf(std::string(ip).c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) != 4) {
        return 0;
    }
    return a | (b << 8) | (c << 16) | (d << 24);
}

bool IsMatching2BackendDisabled() {
    std::lock_guard lock(g_mm.mutex);
    return !g_mm.matching2_enabled;
}

bool IsContextLifecycleEvent(OrbisNpMatching2Event event) {
    return event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STARTED ||
           event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STOPPED;
}

template <typename T>
std::vector<u8> MakeProtoPayload(const T& msg) {
    std::string bytes;
    (void)msg.SerializeToString(&bytes);
    const u32 len = static_cast<u32>(bytes.size());
    std::vector<u8> out;
    out.reserve(4 + bytes.size());
    out.push_back(static_cast<u8>(len));
    out.push_back(static_cast<u8>(len >> 8));
    out.push_back(static_cast<u8>(len >> 16));
    out.push_back(static_cast<u8>(len >> 24));
    out.insert(out.end(), bytes.begin(), bytes.end());
    return out;
}

std::string OnlineIdToString(const Libraries::Np::OrbisNpOnlineId& online_id) {
    char buf[ORBIS_NP_ONLINEID_MAX_LENGTH + 1]{};
    std::memcpy(buf, online_id.data, ORBIS_NP_ONLINEID_MAX_LENGTH);
    return std::string(buf);
}

std::string HexPreview(const void* data, u32 size, u32 max_bytes = 96) {
    if (!data || size == 0) {
        return {};
    }

    const auto* bytes = static_cast<const u8*>(data);
    const u32 count = std::min(size, max_bytes);
    std::string out;
    out.reserve(count * 3 + 16);
    char byte_text[4]{};
    for (u32 i = 0; i < count; ++i) {
        std::snprintf(byte_text, sizeof(byte_text), "%02x", bytes[i]);
        if (!out.empty()) {
            out.push_back(' ');
        }
        out += byte_text;
    }
    if (count < size) {
        out += " ...";
    }
    return out;
}

void LogBinAttr(std::string_view prefix, u64 index, const OrbisNpMatching2BinAttr& attr) {
    LOG_INFO(Lib_NpMatching2, "{}[{}]: id={:#x} size={} data={}", prefix, index, attr.id,
             attr.dataSize, HexPreview(attr.data, attr.dataSize));
}

void LogIntAttr(std::string_view prefix, u64 index, const OrbisNpMatching2IntAttr& attr) {
    LOG_INFO(Lib_NpMatching2, "{}[{}]: id={:#x} value={}", prefix, index, attr.id, attr.num);
}

void AppendBinAttr(shadnet::MatchingBinAttr* dst, const OrbisNpMatching2BinAttr& src) {
    dst->set_attr_id(src.id);
    if (src.data && src.dataSize > 0) {
        dst->set_data(src.data, src.dataSize);
    }
}

void AppendCreateRoomBinAttrById(shadnet::CreateRoomRequest& req,
                                 const OrbisNpMatching2BinAttr& src, std::string_view source) {
    switch (src.id) {
    case ORBIS_NP_MATCHING2_ROOM_BIN_ATTR_INTERNAL_1_ID:
    case ORBIS_NP_MATCHING2_ROOM_BIN_ATTR_INTERNAL_2_ID:
        AppendBinAttr(req.add_internal_bin_attrs(), src);
        LOG_INFO(Lib_NpMatching2,
                 "CreateJoinRoom: routed bin attr id={:#x} from {} to internal size={}", src.id,
                 source, src.dataSize);
        break;
    case ORBIS_NP_MATCHING2_ROOM_BIN_ATTR_EXTERNAL_1_ID:
    case ORBIS_NP_MATCHING2_ROOM_BIN_ATTR_EXTERNAL_2_ID:
        AppendBinAttr(req.add_external_bin_attrs(), src);
        LOG_INFO(Lib_NpMatching2,
                 "CreateJoinRoom: routed bin attr id={:#x} from {} to external size={}", src.id,
                 source, src.dataSize);
        break;
    case ORBIS_NP_MATCHING2_ROOM_SEARCHABLE_BIN_ATTR_EXTERNAL_1_ID:
        AppendBinAttr(req.add_external_search_bin_attrs(), src);
        LOG_INFO(Lib_NpMatching2,
                 "CreateJoinRoom: routed bin attr id={:#x} from {} to search external size={}",
                 src.id, source, src.dataSize);
        break;
    default:
        LOG_WARNING(Lib_NpMatching2, "CreateJoinRoom: unexpected bin attr id={:#x} from {} size={}",
                    src.id, source, src.dataSize);
        break;
    }
}

void AppendIntAttr(shadnet::MatchingIntAttr* dst, const OrbisNpMatching2IntAttr& src) {
    dst->set_attr_id(src.id);
    dst->set_attr_value(src.num);
}

void AppendRoomGroupConfig(shadnet::MatchingRoomGroupConfig* dst,
                           const OrbisNpMatching2RoomGroupConfig& src) {
    dst->set_slot_count(src.slots);
    dst->set_has_label(src.hasLabel);
    dst->set_has_passwd(src.hasPassword);
    if (src.hasLabel) {
        dst->set_label(src.label.data, sizeof(src.label.data));
    }
}

void AppendCreateJoinRoomCommon(shadnet::CreateRoomRequest& req, const void* room_passwd,
                                const OrbisNpMatching2RoomPasswordSlotMask* passwd_slot_mask,
                                const void* group_config, u64 group_configs,
                                const void* join_group_label) {
    if (room_passwd) {
        const auto* password = static_cast<const OrbisNpMatching2SessionPassword*>(room_passwd);
        req.set_room_password(password->data, sizeof(password->data));
    }
    if (passwd_slot_mask) {
        req.set_has_passwd_slot_mask(true);
        req.set_passwd_slot_mask(*passwd_slot_mask);
    }
    if (group_config) {
        const auto* groups = static_cast<const OrbisNpMatching2RoomGroupConfig*>(group_config);
        for (u64 i = 0; i < group_configs; ++i) {
            AppendRoomGroupConfig(req.add_group_configs(), groups[i]);
        }
    }
    if (join_group_label) {
        const auto* label = static_cast<const OrbisNpMatching2GroupLabel*>(join_group_label);
        req.set_join_group_label(label->data, sizeof(label->data));
    }
}

std::string ExtractProtoBytes(const std::vector<u8>& payload, size_t offset = 0) {
    if (payload.size() < offset + 4) {
        return {};
    }
    const u32 len = static_cast<u32>(payload[offset]) |
                    (static_cast<u32>(payload[offset + 1]) << 8) |
                    (static_cast<u32>(payload[offset + 2]) << 16) |
                    (static_cast<u32>(payload[offset + 3]) << 24);
    if (payload.size() < offset + 4 + len) {
        return {};
    }
    return std::string(reinterpret_cast<const char*>(payload.data() + offset + 4), len);
}

void DispatchRequestComplete(const PendingRequest& pr, ShadNet::ErrorType error,
                             const std::vector<u8>& body) {
    auto ctx = NpHandler::GetInstance().GetMatching2ContextManager().Get(pr.ctx_id);
    if (!ctx) {
        return;
    }

    const s32 error_code = (error == ShadNet::ErrorType::NoError) ? 0 : static_cast<s32>(error);

    if (pr.req_event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STARTED ||
        pr.req_event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STOPPED) {
        PendingEvent ev{};
        ev.type = PendingEvent::CONTEXT_CB;
        ev.ctx_id = pr.ctx_id;
        ev.context_owner = ctx;
        ev.fire_at = std::chrono::steady_clock::now();
        ev.ctx_event = pr.req_event;
        ev.ctx_event_cause = ORBIS_NP_MATCHING2_EVENT_CAUSE_CONTEXT_ACTION;
        ev.error_code = error_code;
        ScheduleEvent(std::move(ev));
        return;
    }

    void* request_data = nullptr;
    std::shared_ptr<CallbackPayload> request_payload_owner;

    if (error_code == 0) {
        request_payload_owner = std::make_shared<CallbackPayload>();
        auto& payload = *request_payload_owner;
        const std::string proto = ExtractProtoBytes(body);
        if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM ||
            pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A) {
            shadnet::CreateRoomReply reply;
            if (reply.ParseFromString(proto) && reply.has_details()) {
                request_data = pr.a_variant
                                   ? BuildCreateJoinRoomPayloadA(*ctx, payload, reply.details())
                                   : BuildCreateJoinRoomPayload(*ctx, payload, reply.details());
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM ||
                   pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM_A) {
            shadnet::JoinRoomReply reply;
            if (reply.ParseFromString(proto) && reply.has_details()) {
                request_data = pr.a_variant
                                   ? BuildCreateJoinRoomPayloadA(*ctx, payload, reply.details())
                                   : BuildCreateJoinRoomPayload(*ctx, payload, reply.details());
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_LEAVE_ROOM) {
            shadnet::LeaveRoomReply reply;
            if (reply.ParseFromString(proto)) {
                QueueMatching2DeadForRoomPeers(
                    *ctx, static_cast<OrbisNpMatching2RoomId>(reply.room_id()),
                    ORBIS_NP_MATCHING2_SIGNALING_ERROR_TERMINATED_BY_MYSELF);
                request_data = BuildLeaveRoomPayload(*ctx, payload, reply);
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_WORLD_INFO_LIST) {
            shadnet::GetWorldInfoListReply reply;
            if (reply.ParseFromString(proto)) {
                request_data = BuildGetWorldInfoListPayload(*ctx, payload, reply);
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM ||
                   pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM_A) {
            shadnet::SearchRoomReply reply;
            if (reply.ParseFromString(proto)) {
                request_data = pr.a_variant ? BuildSearchRoomPayloadA(*ctx, payload, reply)
                                            : BuildSearchRoomPayload(*ctx, payload, reply);
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST ||
                   pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST_A) {
            shadnet::GetRoomDataExternalListReply reply;
            if (reply.ParseFromString(proto)) {
                request_data = pr.a_variant
                                   ? BuildGetRoomDataExternalListPayloadA(*ctx, payload, reply)
                                   : BuildGetRoomDataExternalListPayload(*ctx, payload, reply);
            }
        } else if (pr.req_event ==
                       ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_MEMBER_DATA_EXTERNAL_LIST ||
                   pr.req_event ==
                       ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_MEMBER_DATA_EXTERNAL_LIST_A) {
            shadnet::GetRoomMemberDataExternalListReply reply;
            if (reply.ParseFromString(proto)) {
                request_data =
                    pr.a_variant ? BuildGetRoomMemberDataExternalListPayloadA(*ctx, payload, reply)
                                 : BuildGetRoomMemberDataExternalListPayload(*ctx, payload, reply);
            }
        } else if (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_USER_INFO_LIST) {
            shadnet::GetUserInfoListReply reply;
            if (reply.ParseFromString(proto)) {
                request_data = pr.a_variant ? BuildGetUserInfoListPayloadA(*ctx, payload, reply)
                                            : BuildGetUserInfoListPayload(*ctx, payload, reply);
            }
        }
    }

    PendingEvent ev{};
    ev.type = PendingEvent::REQUEST_CB;
    ev.ctx_id = pr.ctx_id;
    ev.context_owner = ctx;
    ev.fire_at = std::chrono::steady_clock::now();
    ev.req_id = pr.req_id;
    ev.req_event = pr.req_event;
    ev.error_code = error_code;
    ev.request_cb = pr.request_cb;
    ev.request_cb_arg = pr.request_cb_arg;
    ev.request_data = request_data;
    ev.payload_owner = std::move(request_payload_owner);
    ScheduleEvent(std::move(ev));

    if (error_code == 0 && (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM ||
                            pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM_A)) {
        SignalingHandler::StartMatching2(*ctx);
    } else if (error_code == 0 &&
               (pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM ||
                pr.req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A)) {
        SignalingHandler::StartMatching2(*ctx);
    }
}

void AppendEventMemberBinAttrs(CallbackPayload& p, const MemberCache& mc) {
    p.member_bin_attrs.resize(mc.bins.size());
    p.bin_buffers.reserve(mc.bins.size());
    size_t i = 0;
    for (const auto& [attr_id, bin] : mc.bins) {
        p.bin_buffers.emplace_back(bin.data.begin(), bin.data.end());
        auto& buf = p.bin_buffers.back();
        auto& dst = p.member_bin_attrs[i++];
        dst = OrbisNpMatching2RoomMemberBinAttrInternal{};
        dst.lastUpdate.tick = bin.update_date;
        dst.binAttr.id = bin.id;
        dst.binAttr.data = buf.empty() ? nullptr : buf.data();
        dst.binAttr.dataSize = buf.size();
    }
}

void BuildMemberData(CallbackPayload& p, const RoomCache& rc, const MemberCache& mc,
                     bool a_variant) {
    if (mc.group_id != 0) {
        auto grp_it = rc.groups.find(mc.group_id);
        if (grp_it != rc.groups.end()) {
            p.room_groups.resize(1);
            p.room_groups[0] = grp_it->second;
        }
    }

    AppendEventMemberBinAttrs(p, mc);

    if (a_variant) {
        p.event_member_a = std::make_unique<OrbisNpMatching2RoomMemberDataInternalA>();
        OrbisNpMatching2RoomMemberDataInternalA& m = *p.event_member_a;
        m = OrbisNpMatching2RoomMemberDataInternalA{};
        m.memberId = mc.member_id;
        m.teamId = mc.team_id;
        m.natType = mc.nat_type;
        m.flags = mc.flag_attr;
        m.joinDateTicks.tick = mc.join_date;
        m.user.accountId = mc.account_id;
        m.user.platform = mc.platform;
        m.onlineId = mc.np_id.handle;
        m.roomGroup = p.room_groups.empty() ? nullptr : p.room_groups.data();
        m.roomMemberInternalBinAttr =
            p.member_bin_attrs.empty() ? nullptr : p.member_bin_attrs.data();
        m.roomMemberInternalBinAttrs = p.member_bin_attrs.size();

        return;
    }

    p.event_member = std::make_unique<OrbisNpMatching2RoomMemberDataInternal>();
    OrbisNpMatching2RoomMemberDataInternal& m = *p.event_member;
    m = OrbisNpMatching2RoomMemberDataInternal{};
    m.memberId = mc.member_id;
    m.teamId = mc.team_id;
    m.natType = mc.nat_type;
    m.flagAttr = mc.flag_attr;
    m.joinDate = mc.join_date;
    m.npId = mc.np_id;
    m.roomGroup = p.room_groups.empty() ? nullptr : p.room_groups.data();
    m.roomMemberBinAttrInternal = p.member_bin_attrs.empty() ? nullptr : p.member_bin_attrs.data();
    m.roomMemberBinAttrInternalNum = p.member_bin_attrs.size();
}

void BuildMemberUpdate(CallbackPayload& p, const RoomCache& rc, const MemberCache& mc,
                       OrbisNpMatching2EventCause cause, bool a_variant) {
    BuildMemberData(p, rc, mc, a_variant);

    OrbisNpMatching2RoomGroup* g_group = nullptr;
    if (!p.room_groups.empty()) {
        g_group = GuestMemoryPool::Allocate<OrbisNpMatching2RoomGroup>();
        *g_group = p.room_groups[0];
    }

    OrbisNpMatching2RoomMemberBinAttrInternal* g_attrs = nullptr;
    if (!p.member_bin_attrs.empty()) {
        g_attrs = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberBinAttrInternal>(
            p.member_bin_attrs.size());
        for (size_t i = 0; i < p.member_bin_attrs.size(); ++i) {
            g_attrs[i] = p.member_bin_attrs[i];
            if (p.member_bin_attrs[i].binAttr.data && p.member_bin_attrs[i].binAttr.dataSize > 0) {
                void* g_buf = GuestMemoryPool::Allocate(p.member_bin_attrs[i].binAttr.dataSize);
                std::memcpy(g_buf, p.member_bin_attrs[i].binAttr.data,
                            p.member_bin_attrs[i].binAttr.dataSize);
                g_attrs[i].binAttr.data = static_cast<u8*>(g_buf);
            }
        }
    }

    if (a_variant) {
        auto* g_mem = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberDataInternalA>();
        *g_mem = *p.event_member_a;
        g_mem->roomGroup = g_group;
        g_mem->roomMemberInternalBinAttr = g_attrs;
        auto* g_upd = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberUpdateA>();
        g_upd->roomMemberDataInternal = g_mem;
        g_upd->eventCause = cause;
        p.room_event_data = g_upd;
        return;
    }

    auto* g_mem = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberDataInternal>();
    *g_mem = *p.event_member;
    g_mem->roomGroup = g_group;
    g_mem->roomMemberBinAttrInternal = g_attrs;
    auto* g_upd = GuestMemoryPool::Allocate<OrbisNpMatching2RoomMemberUpdate>();
    g_upd->roomMemberDataInternal = g_mem;
    g_upd->eventCause = cause;
    p.room_event_data = g_upd;
}

void BuildMemberDataInternalUpdate(CallbackPayload& p, const RoomCache& rc, const MemberCache& mc,
                                   OrbisNpMatching2FlagAttr prev_flag_attr,
                                   const std::vector<OrbisNpMatching2AttributeId>& attr_ids,
                                   bool a_variant) {
    BuildMemberData(p, rc, mc, a_variant);

    p.event_chg_flag_attr = std::make_unique<OrbisNpMatching2FlagAttr>(
        static_cast<OrbisNpMatching2FlagAttr>(mc.flag_attr));
    p.event_prev_flag_attr = std::make_unique<OrbisNpMatching2FlagAttr>(prev_flag_attr);
    p.event_chg_team_id = std::make_unique<OrbisNpMatching2TeamId>(mc.team_id);

    p.member_bin_attr_ptrs.reserve(attr_ids.size());
    for (const auto attr_id : attr_ids) {
        const auto attr =
            std::ranges::find_if(p.member_bin_attrs, [attr_id](const auto& candidate) {
                return candidate.binAttr.id == attr_id;
            });
        if (attr != p.member_bin_attrs.end()) {
            p.member_bin_attr_ptrs.push_back(&*attr);
        }
    }

    if (a_variant) {
        p.room_member_data_internal_update_a =
            std::make_unique<OrbisNpMatching2RoomMemberDataInternalUpdateA>();
        auto& u = *p.room_member_data_internal_update_a;
        u = {};
        u.chgRoomMemberDataInternal = p.event_member_a.get();
        u.chgFlagAttr = p.event_chg_flag_attr.get();
        u.prevFlagAttr = p.event_prev_flag_attr.get();
        u.chgTeamId = p.event_chg_team_id.get();
        u.chgRoomMemberBinAttrInternal =
            p.member_bin_attr_ptrs.empty() ? nullptr : p.member_bin_attr_ptrs.data();
        u.chgRoomMemberBinAttrInternalNum = p.member_bin_attr_ptrs.size();
        p.room_event_data = p.room_member_data_internal_update_a.get();
        return;
    }

    p.room_member_data_internal_update =
        std::make_unique<OrbisNpMatching2RoomMemberDataInternalUpdate>();
    auto& u = *p.room_member_data_internal_update;
    u = {};
    u.chgRoomMemberDataInternal = p.event_member.get();
    u.chgFlagAttr = p.event_chg_flag_attr.get();
    u.prevFlagAttr = p.event_prev_flag_attr.get();
    u.chgTeamId = p.event_chg_team_id.get();
    u.chgRoomMemberBinAttrInternal =
        p.member_bin_attr_ptrs.empty() ? nullptr : p.member_bin_attr_ptrs.data();
    u.chgRoomMemberBinAttrInternalNum = p.member_bin_attr_ptrs.size();
    p.room_event_data = p.room_member_data_internal_update.get();
}

void HandleRoomEvent(const ShadNet::NotifyRoomEvent& n) {
    auto ctx = NpHandler::GetInstance().GetMatching2ContextManager().Get(
        static_cast<OrbisNpMatching2ContextId>(n.ctx_id));
    if (!ctx) {
        return;
    }
    const auto event = static_cast<OrbisNpMatching2Event>(n.event);
    const auto cause = static_cast<OrbisNpMatching2EventCause>(n.event_cause);
    const auto room_id = static_cast<OrbisNpMatching2RoomId>(n.room_id);
    const auto member_id = static_cast<OrbisNpMatching2RoomMemberId>(n.member_id);

    auto payload_owner = std::make_shared<CallbackPayload>();
    CallbackPayload& p = *payload_owner;

    {
        auto cache = NpHandler::GetInstance().LockMatching2Cache(ctx->ctx_id);
        switch (event) {
        case ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED: {
            auto room_it = cache->rooms.find(room_id);
            if (room_it == cache->rooms.end()) {
                return;
            }
            MemberCache& mc = room_it->second.members[member_id];
            mc = MemberCache{};
            mc.member_id = member_id;
            mc.team_id = static_cast<OrbisNpMatching2TeamId>(n.member_team_id);
            mc.nat_type = static_cast<OrbisNpMatching2NatType>(n.member_nat_type);
            mc.flag_attr = n.member_flag_attr;
            mc.group_id = static_cast<OrbisNpMatching2RoomGroupId>(n.member_group_id);
            mc.join_date = n.member_join_date;
            mc.addr = IpStringToAddr(n.member_addr);
            mc.port = Libraries::Net::sceNetHtons(static_cast<u16>(n.member_port));
            SetNpId(mc.np_id, n.member_npid);
            mc.account_id = static_cast<Libraries::Np::OrbisNpAccountId>(n.member_account_id);
            mc.platform = static_cast<Libraries::Np::OrbisNpPlatformType>(n.member_platform);
            for (const auto& a : n.member_bin_attrs) {
                MemberBinCache& b = mc.bins[a.attr_id];
                b.id = static_cast<OrbisNpMatching2AttributeId>(a.attr_id);
                b.data = a.data;
            }

            PeerInfo pi{};
            pi.member_id = member_id;
            pi.addr = mc.addr;
            pi.port = mc.port;
            SetNpOnlineId(pi.online_id, n.member_npid);
            cache->peers[member_id] = pi;

            BuildMemberUpdate(p, room_it->second, mc, cause, ctx->a_variant);
            break;
        }
        case ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_LEFT: {
            auto room_it = cache->rooms.find(room_id);
            if (room_it == cache->rooms.end()) {
                return;
            }
            auto mem_it = room_it->second.members.find(member_id);
            if (mem_it == room_it->second.members.end()) {
                return;
            }
            BuildMemberUpdate(p, room_it->second, mem_it->second, cause, ctx->a_variant);
            QueueMatching2SignalingEvent(*ctx, room_id, member_id,
                                         ORBIS_NP_MATCHING2_SIGNALING_EVENT_DEAD,
                                         ORBIS_NP_MATCHING2_SIGNALING_ERROR_TERMINATED_BY_PEER);
            room_it->second.members.erase(mem_it);
            cache->peers.erase(member_id);
            break;
        }
        case ORBIS_NP_MATCHING2_ROOM_EVENT_KICKEDOUT: {
            p.room_update = std::make_unique<OrbisNpMatching2RoomUpdate>();
            OrbisNpMatching2RoomUpdate& u = *p.room_update;
            u = OrbisNpMatching2RoomUpdate{};
            u.eventCause = cause;
            u.errorCode = n.error_code;
            p.room_event_data = p.room_update.get();
            break;
        }
        case ORBIS_NP_MATCHING2_ROOM_EVENT_UPDATED_ROOM_DATA_INTERNAL: {
            auto room_it = cache->rooms.find(room_id);
            if (room_it == cache->rooms.end()) {
                return;
            }
            RoomCache& rc = room_it->second;
            const auto prev_flags = static_cast<OrbisNpMatching2FlagAttr>(rc.flags);
            const auto prev_passwd_slot_mask = rc.passwd_slot_mask;
            rc.flags = n.flags;
            if (n.has_passwd_mask) {
                rc.passwd_slot_mask = n.passwd_slot_mask;
            }

            std::vector<OrbisNpMatching2RoomBinAttrInternal> changed_attrs;
            changed_attrs.reserve(n.bin_attrs.size());
            for (const auto& a : n.bin_attrs) {
                rc.bin_buffers.emplace_back(a.data.begin(), a.data.end());
                auto& buf = rc.bin_buffers.back();

                OrbisNpMatching2RoomBinAttrInternal updated{};
                updated.binAttr.id = static_cast<OrbisNpMatching2AttributeId>(a.attr_id);
                updated.binAttr.data = buf.empty() ? nullptr : buf.data();
                updated.binAttr.dataSize = buf.size();
                updated.lastUpdate.tick = a.update_date;
                updated.memberId = static_cast<OrbisNpMatching2RoomMemberId>(a.update_member_id);

                bool replaced = false;
                for (auto& existing : rc.bin_attrs_internal) {
                    if (existing.binAttr.id == updated.binAttr.id) {
                        existing = updated;
                        replaced = true;
                        break;
                    }
                }
                if (!replaced) {
                    rc.bin_attrs_internal.push_back(updated);
                }
                changed_attrs.push_back(updated);
            }

            p.room_groups.reserve(rc.groups.size());
            for (const auto& [gid, group] : rc.groups) {
                p.room_groups.push_back(group);
            }
            p.room_group_ptrs.reserve(p.room_groups.size());
            for (auto& group : p.room_groups) {
                p.room_group_ptrs.push_back(&group);
            }

            p.room_bin_attrs.resize(changed_attrs.size());
            p.bin_buffers.clear();
            p.bin_buffers.reserve(changed_attrs.size());
            for (size_t i = 0; i < changed_attrs.size(); ++i) {
                const auto& src = changed_attrs[i];
                const auto* data = static_cast<const u8*>(src.binAttr.data);
                if (data && src.binAttr.dataSize > 0) {
                    p.bin_buffers.emplace_back(data, data + src.binAttr.dataSize);
                } else {
                    p.bin_buffers.emplace_back();
                }
                auto& buf = p.bin_buffers.back();
                auto& dst = p.room_bin_attrs[i];
                dst = OrbisNpMatching2RoomBinAttrInternal{};
                dst.lastUpdate = src.lastUpdate;
                dst.memberId = src.memberId;
                dst.binAttr.id = src.binAttr.id;
                dst.binAttr.data = buf.empty() ? nullptr : buf.data();
                dst.binAttr.dataSize = buf.size();
            }
            p.room_bin_attr_ptrs.reserve(p.room_bin_attrs.size());
            for (auto& attr : p.room_bin_attrs) {
                p.room_bin_attr_ptrs.push_back(&attr);
            }

            p.room_data = std::make_unique<OrbisNpMatching2RoomDataInternal>();
            auto& room = *p.room_data;
            room = {};
            room.publicSlots = rc.public_slots;
            room.privateSlots = rc.private_slots;
            room.openPublicSlots = rc.open_public_slots;
            room.openPrivateSlots = rc.open_private_slots;
            room.maxSlot = rc.max_slot;
            room.serverId = rc.server_id;
            room.worldId = rc.world_id;
            room.lobbyId = rc.lobby_id;
            room.roomId = rc.room_id;
            room.passwdSlotMask = rc.passwd_slot_mask;
            room.joinedSlotMask = rc.joined_slot_mask;
            room.roomGroup = p.room_groups.empty() ? nullptr : p.room_groups.data();
            room.roomGroups = p.room_groups.size();
            room.flags = rc.flags;
            room.internalBinAttr = p.room_bin_attrs.empty() ? nullptr : p.room_bin_attrs.data();
            room.internalBinAttrs = p.room_bin_attrs.size();

            p.event_chg_flag_attr = std::make_unique<OrbisNpMatching2FlagAttr>(
                static_cast<OrbisNpMatching2FlagAttr>(rc.flags));
            p.event_prev_flag_attr = std::make_unique<OrbisNpMatching2FlagAttr>(prev_flags);
            p.event_chg_passwd_slot_mask =
                std::make_unique<OrbisNpMatching2RoomPasswordSlotMask>(rc.passwd_slot_mask);
            p.event_prev_passwd_slot_mask =
                std::make_unique<OrbisNpMatching2RoomPasswordSlotMask>(prev_passwd_slot_mask);

            p.room_data_internal_update =
                std::make_unique<OrbisNpMatching2RoomDataInternalUpdate>();
            auto& u = *p.room_data_internal_update;
            u = {};
            u.chgRoomDataInternal = p.room_data.get();
            u.chgFlagAttr = p.event_chg_flag_attr.get();
            u.prevFlagAttr = p.event_prev_flag_attr.get();
            u.chgRoomPasswordSlotMask = p.event_chg_passwd_slot_mask.get();
            u.prevRoomPasswordSlotMask = p.event_prev_passwd_slot_mask.get();
            u.chgRoomGroup = p.room_group_ptrs.empty() ? nullptr : p.room_group_ptrs.data();
            u.chgRoomGroupNum = p.room_group_ptrs.size();
            u.chgRoomBinAttrInternal =
                p.room_bin_attr_ptrs.empty() ? nullptr : p.room_bin_attr_ptrs.data();
            u.chgRoomBinAttrInternalNum = p.room_bin_attr_ptrs.size();
            p.room_event_data = p.room_data_internal_update.get();
            break;
        }
        case ORBIS_NP_MATCHING2_ROOM_EVENT_UPDATED_ROOM_MEMBER_DATA_INTERNAL: {
            auto room_it = cache->rooms.find(room_id);
            if (room_it == cache->rooms.end()) {
                return;
            }
            auto member_it = room_it->second.members.find(member_id);
            if (member_it == room_it->second.members.end()) {
                return;
            }
            MemberCache& member = member_it->second;
            const auto prev_flag_attr = static_cast<OrbisNpMatching2FlagAttr>(member.flag_attr);
            member.team_id = static_cast<OrbisNpMatching2TeamId>(n.member_team_id);
            member.flag_attr = n.member_flag_attr;
            member.group_id = static_cast<OrbisNpMatching2RoomGroupId>(n.member_group_id);
            std::vector<OrbisNpMatching2AttributeId> attr_ids;
            attr_ids.reserve(n.member_bin_attrs.size());
            for (const auto& attr : n.member_bin_attrs) {
                MemberBinCache& bin = member.bins[attr.attr_id];
                bin.id = static_cast<OrbisNpMatching2AttributeId>(attr.attr_id);
                bin.update_date = attr.update_date;
                bin.data = attr.data;
                attr_ids.push_back(bin.id);
            }
            BuildMemberDataInternalUpdate(p, room_it->second, member, prev_flag_attr, attr_ids,
                                          ctx->a_variant);
            break;
        }
        default:
            LOG_WARNING(Lib_NpMatching2, "unhandled room event {:#x}", n.event);
            return;
        }
    }

    LOG_DEBUG(Lib_NpMatching2, "RoomEvent ctx={} room={} event={:#x} cause={}", n.ctx_id, n.room_id,
              n.event, n.event_cause);

    OrbisNpMatching2Event fired_event = event;
    if (ctx->a_variant) {
        switch (event) {
        case ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED:
            fired_event = ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED_A;
            break;
        case ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_LEFT:
            fired_event = ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_LEFT_A;
            break;
        case ORBIS_NP_MATCHING2_ROOM_EVENT_UPDATED_ROOM_MEMBER_DATA_INTERNAL:
            fired_event = ORBIS_NP_MATCHING2_ROOM_EVENT_UPDATED_ROOM_MEMBER_DATA_INTERNAL_A;
            break;
        default:
            break;
        }
    }

    PendingEvent ev{};
    ev.type = PendingEvent::ROOM_EVENT_CB;
    ev.ctx_id = ctx->ctx_id;
    ev.context_owner = ctx;
    ev.fire_at = std::chrono::steady_clock::now();
    ev.room_id = room_id;
    ev.room_event = fired_event;
    ev.room_event_data = p.room_event_data;
    ev.payload_owner = std::move(payload_owner);
    ScheduleEvent(std::move(ev));

    if (event == ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED) {
        SignalingHandler::StartMatching2(*ctx);
    }
}

void HandleRoomMessage(const ShadNet::NotifyRoomMessage& n) {
    auto ctx = NpHandler::GetInstance().GetMatching2ContextManager().Get(
        static_cast<OrbisNpMatching2ContextId>(n.ctx_id));
    if (!ctx) {
        return;
    }

    const auto room_id = static_cast<OrbisNpMatching2RoomId>(n.room_id);
    const auto src_member_id = static_cast<OrbisNpMatching2RoomMemberId>(n.src_member_id);
    MemberCache src_member_copy{};
    bool have_src_member = false;
    {
        auto cache = NpHandler::GetInstance().LockMatching2Cache(ctx->ctx_id);
        const auto room_it = cache->rooms.find(room_id);
        if (room_it != cache->rooms.end()) {
            const auto member_it = room_it->second.members.find(src_member_id);
            if (member_it != room_it->second.members.end()) {
                src_member_copy = member_it->second;
                have_src_member = true;
            }
        }
    }

    MemberCache notification_src{};
    const MemberCache* src_member = &src_member_copy;
    if (!have_src_member) {
        notification_src.member_id = src_member_id;
        SetNpId(notification_src.np_id, n.src_npid);
        notification_src.account_id =
            static_cast<Libraries::Np::OrbisNpAccountId>(n.src_account_id);
        notification_src.platform = static_cast<Libraries::Np::OrbisNpPlatformType>(n.src_platform);
        src_member = &notification_src;
    }

    std::vector<OrbisNpMatching2RoomMemberId> dst_members;
    dst_members.reserve(n.dst_member_ids.size());
    for (const u32 member_id : n.dst_member_ids) {
        dst_members.push_back(static_cast<OrbisNpMatching2RoomMemberId>(member_id));
    }

    auto payload_owner = std::make_shared<CallbackPayload>();
    void* data = BuildRoomMessagePayload(*payload_owner, ctx->a_variant,
                                         static_cast<OrbisNpMatching2CastType>(n.cast_type),
                                         dst_members, src_member, n.msg);

    PendingEvent ev{};
    ev.type = PendingEvent::ROOM_MESSAGE_CB;
    ev.ctx_id = ctx->ctx_id;
    ev.context_owner = ctx;
    ev.fire_at = std::chrono::steady_clock::now();
    ev.room_id = room_id;
    ev.src_member_id = src_member_id;
    ev.msg_event = ctx->a_variant ? ORBIS_NP_MATCHING2_ROOM_MSG_EVENT_MESSAGE_A
                                  : ORBIS_NP_MATCHING2_ROOM_MSG_EVENT_MESSAGE;
    ev.message_data = data;
    ev.payload_owner = std::move(payload_owner);
    ScheduleEvent(std::move(ev));
}

} // namespace

void OnMatchingReply(ShadNet::CommandType cmd, u64 pkt_id, ShadNet::ErrorType error,
                     const std::vector<u8>& body) {
    if (cmd == ShadNet::CommandType::RequestSignalingInfos) {
        std::lock_guard lock(g_mm.sig_mutex);
        g_mm.sig_replies[pkt_id] = {error, body};
        g_mm.sig_cv.notify_all();
        return;
    }

    PendingRequest pr;
    {
        std::lock_guard lock(g_mm.pending_mutex);
        auto it = g_mm.pending.find(pkt_id);
        if (it == g_mm.pending.end()) {
            LOG_WARNING(Lib_NpMatching2, "reply pkt_id={} cmd={} has no pending entry (have {})",
                        pkt_id, static_cast<u16>(cmd), g_mm.pending.size());
            return;
        }
        pr = it->second;
        g_mm.pending.erase(it);
    }
    LOG_DEBUG(Lib_NpMatching2, "reply pkt_id={} cmd={} -> ctx={} reqId={} event={:#x}", pkt_id,
              static_cast<u16>(cmd), pr.ctx_id, pr.req_id, static_cast<u16>(pr.req_event));
    DispatchRequestComplete(pr, error, body);
}

void SetMmShadNetClient(std::shared_ptr<ShadNet::ShadNetClient> client,
                        std::string_view server_host, u16 tcp_port) {
    u32 server_addr = 0;
    u16 server_udp_port = 0;
    bool matching2_enabled = false;
    {
        std::lock_guard lock(g_mm.mutex);
        g_mm.client = client;
        g_mm.matching2_enabled = client ? client->IsMatching2Enabled() : false;
        matching2_enabled = g_mm.matching2_enabled;
        g_mm.server_addr = client ? client->GetAddrServer() : 0;
        if (g_mm.server_addr == 0) {
            g_mm.server_addr = IpStringToAddr(server_host);
        }
        g_mm.server_udp_port =
            matching2_enabled ? Libraries::Net::sceNetHtons(static_cast<u16>(tcp_port + 1)) : 0;
        server_addr = g_mm.server_addr;
        server_udp_port = g_mm.server_udp_port;
    }
    LOG_INFO(Lib_NpMatching2, "ShadNet features: matching2_enabled={}", matching2_enabled);
    Net::UPnPClient::Instance().SetP2PFeaturesEnabled(matching2_enabled);

    if (!client) {
        NpSignaling::Transport::SetTransportHooks({});
        NpSignaling::Transport::SetPeerResolver(nullptr);
        NpSignaling::Transport::SetMatching2Enabled(false);
        NpSignaling::Transport::SetMmServerEndpoint(0, 0);
        StopMatching2SignalingRuntime();
        return;
    }

    NpSignaling::Transport::SetTransportHooks({
        .signaling_send = Net::P2PSignalingSendTo,
        .signaling_recv = Net::P2PSignalingRecvFrom,
        .control_send = Net::P2PControlSendTo,
        .control_recv = Net::P2PControlRecvFrom,
        .transport_ready = Net::P2PTransportIsReady,
        .configured_port = Net::GetP2PAdvertisedPort, // the bound port once running
        .advertised_addr = Net::GetP2PAdvertisedAddr,
        .ensure_transport = Net::EnsureP2PTransport,
    });
    NpSignaling::Transport::SetPeerResolver(matching2_enabled ? RequestSignalingInfos : nullptr);
    NpSignaling::Transport::SetMatching2Enabled(matching2_enabled);
    NpSignaling::Transport::SetMmServerEndpoint(server_addr, server_udp_port);
    if (!matching2_enabled) {
        StopMatching2SignalingRuntime();
    }
    client->onRoomEvent = [](const ShadNet::NotifyRoomEvent& n) { HandleRoomEvent(n); };
    client->onRoomMessage = [](const ShadNet::NotifyRoomMessage& n) { HandleRoomMessage(n); };
}

void ClearMmShadNetClient() {
    std::shared_ptr<ShadNet::ShadNetClient> old_client;
    {
        std::lock_guard lock(g_mm.mutex);
        old_client = std::move(g_mm.client);
        g_mm.server_addr = 0;
        g_mm.server_udp_port = 0;
        g_mm.matching2_enabled = false;
    }
    Net::UPnPClient::Instance().SetP2PFeaturesEnabled(false);
    if (old_client) {
        old_client->onRoomEvent = nullptr;
        old_client->onRoomMessage = nullptr;
    }
    NpSignaling::Transport::SetTransportHooks({});
    NpSignaling::Transport::SetPeerResolver(nullptr);
    NpSignaling::Transport::SetMatching2Enabled(false);
    NpSignaling::Transport::SetMmServerEndpoint(0, 0);
    StopMatching2SignalingRuntime();
    {
        std::lock_guard lock(g_mm.pending_mutex);
        g_mm.pending.clear();
    }
    g_mm.sig_cv.notify_all();
}

bool IsMmClientRunning() {
    std::lock_guard lock(g_mm.mutex);
    return g_mm.client && g_mm.client->IsAuthenticated();
}

void MmContextStart(OrbisNpMatching2ContextId ctx_id) {
    shadnet::ContextStartRequest req;
    req.set_ctx_id(ctx_id);
    MmSubmitRequest(ctx_id, 0, ORBIS_NP_MATCHING2_CONTEXT_EVENT_STARTED, MmCommand::ContextStart,
                    MakeProtoPayload(req));
    if (auto ctx = NpHandler::GetInstance().GetMatching2ContextManager().Get(ctx_id)) {
        SendMatching2StunPing(*ctx);
    }
}

s32 MmContextStop(OrbisNpMatching2ContextId ctx_id) {
    shadnet::ContextStopRequest req;
    req.set_ctx_id(ctx_id);
    return MmSubmitRequest(ctx_id, 0, ORBIS_NP_MATCHING2_CONTEXT_EVENT_STOPPED,
                           MmCommand::ContextStop, MakeProtoPayload(req));
}

s32 MmSubmitRequest(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                    OrbisNpMatching2Event req_event, MmCommand cmd, const std::vector<u8>& payload,
                    bool a_variant) {
    auto ctx = NpHandler::GetInstance().GetMatching2ContextManager().Get(ctx_id);
    if (!ctx) {
        LOG_ERROR(Lib_NpMatching2, "cmd={} invalid ctx={}", static_cast<u16>(cmd), ctx_id);
        return ORBIS_NP_MATCHING2_ERROR_INVALID_CONTEXT_ID;
    }
    const RequestCallbackInfo request_cb = ConsumeRequestCallback(ctx);

    std::shared_ptr<ShadNet::ShadNetClient> client;
    {
        std::lock_guard lock(g_mm.mutex);
        client = g_mm.client;
    }

    if (!client || !client->IsAuthenticated() || IsMatching2BackendDisabled()) {
        enum class SteamMmMsgType : u8 {
            JoinReq = 1,
            JoinAck = 2,
            MemberJoined = 3,
            RoomMsg = 4,
            RoomDataIntUpdate = 5,
            MemberDataIntUpdate = 6,
        };

        struct SteamMmState {
            std::mutex mutex;
            bool hooks_installed = false;
            OrbisNpMatching2ContextId active_ctx_id = 0;
            OrbisNpMatching2RoomMemberId next_member_id = 2;
            std::map<u64, OrbisNpMatching2RoomMemberId> steam_to_member;
            std::map<OrbisNpMatching2RoomMemberId, u64> member_to_steam;
            bool has_pending_join = false;
            u64 pending_join_token = 0;
            PendingRequest pending_join{};
            shadnet::GetRoomDataExternalListReply cached_room_ext;
            std::map<u64, shadnet::MatchingRoomDataExternal> discovered_rooms_ext;
        };
        static SteamMmState g_steam_mm;

        auto ip_nbo_to_str = [](u32 ip) -> std::string {
            return fmt::format("{}.{}.{}.{}", ip & 0xFFu, (ip >> 8) & 0xFFu, (ip >> 16) & 0xFFu,
                               (ip >> 24) & 0xFFu);
        };
        auto to_hex = [](std::string_view bin) -> std::string {
            static constexpr char kHex[] = "0123456789abcdef";
            std::string out;
            out.reserve(bin.size() * 2);
            for (unsigned char c : bin) {
                out.push_back(kHex[(c >> 4) & 0xF]);
                out.push_back(kHex[c & 0xF]);
            }
            return out;
        };
        auto from_hex = [](std::string_view hex) -> std::string {
            auto nib = [](char c) -> int {
                if (c >= '0' && c <= '9')
                    return c - '0';
                if (c >= 'a' && c <= 'f')
                    return c - 'a' + 10;
                if (c >= 'A' && c <= 'F')
                    return c - 'A' + 10;
                return -1;
            };
            std::string out;
            out.reserve(hex.size() / 2);
            for (size_t i = 0; i + 1 < hex.size(); i += 2) {
                const int hi = nib(hex[i]);
                const int lo = nib(hex[i + 1]);
                if (hi < 0 || lo < 0) {
                    break;
                }
                out.push_back(static_cast<char>((hi << 4) | lo));
            }
            return out;
        };
        auto append_u16 = [](std::vector<u8>& v, u16 val) {
            v.push_back(static_cast<u8>(val & 0xFF));
            v.push_back(static_cast<u8>((val >> 8) & 0xFF));
        };
        auto append_u32 = [](std::vector<u8>& v, u32 val) {
            for (int i = 0; i < 4; ++i) {
                v.push_back(static_cast<u8>((val >> (i * 8)) & 0xFF));
            }
        };
        auto append_u64 = [](std::vector<u8>& v, u64 val) {
            for (int i = 0; i < 8; ++i) {
                v.push_back(static_cast<u8>((val >> (i * 8)) & 0xFF));
            }
        };
        auto read_u16 = [](const u8* d, size_t n, size_t& off, u16& out) -> bool {
            if (off + 2 > n) {
                return false;
            }
            out = static_cast<u16>(d[off]) | (static_cast<u16>(d[off + 1]) << 8);
            off += 2;
            return true;
        };
        auto read_u32 = [](const u8* d, size_t n, size_t& off, u32& out) -> bool {
            if (off + 4 > n) {
                return false;
            }
            out = static_cast<u32>(d[off]) | (static_cast<u32>(d[off + 1]) << 8) |
                  (static_cast<u32>(d[off + 2]) << 16) | (static_cast<u32>(d[off + 3]) << 24);
            off += 4;
            return true;
        };
        auto read_u64 = [](const u8* d, size_t n, size_t& off, u64& out) -> bool {
            if (off + 8 > n) {
                return false;
            }
            out = 0;
            for (int i = 0; i < 8; ++i) {
                out |= static_cast<u64>(d[off + i]) << (i * 8);
            }
            off += 8;
            return true;
        };

        auto publish_room_ext_to_steam = [to_hex]() {
            std::string bytes;
            {
                std::lock_guard lk(g_steam_mm.mutex);
                (void)g_steam_mm.cached_room_ext.SerializeToString(&bytes);
            }
            if (!bytes.empty() && bytes.size() <= 3800) {
                Libraries::Network::SteamworksHLE::Instance().SetLobbyData("ps4_room_ext",
                                                                           to_hex(bytes));
            }
        };

        auto build_fallback_ext_room = [](shadnet::MatchingRoomDataExternal* er, u64 roomId,
                                          u64 ownerSid, const std::string& hostName, int curMembers,
                                          int maxMembers) {
            const u32 maxSlot = static_cast<u32>(std::clamp(maxMembers, 2, 8));
            const u32 curMem = static_cast<u32>(std::clamp(curMembers, 1, static_cast<int>(maxSlot)));
            er->set_server_id(1);
            er->set_world_id(65537);
            er->set_lobby_id(0);
            er->set_room_id(roomId);
            er->set_max_slot(maxSlot);
            er->set_cur_members(curMem);
            er->set_public_slots(maxSlot);
            er->set_open_public_slots(maxSlot > curMem ? maxSlot - curMem : 0);
            er->set_private_slots(0);
            er->set_open_private_slots(0);
            er->set_flags(0);
            er->set_passwd_slot_mask(0);
            er->set_joined_slot_mask((1ULL << curMem) - 1ULL);
            er->set_owner_npid(hostName);
            er->set_owner_account_id(ownerSid);
            er->set_owner_platform(1);
        };

        bool need_hook_init = false;
        {
            std::lock_guard lk(g_steam_mm.mutex);
            g_steam_mm.active_ctx_id = ctx_id;
            if (!g_steam_mm.hooks_installed &&
                Libraries::Network::SteamworksHLE::Instance().IsActive()) {
                g_steam_mm.hooks_installed = true;
                need_hook_init = true;
            }
        }

        if (need_hook_init) {
            NpSignaling::Transport::SetTransportHooks({
                .signaling_send = Net::P2PSignalingSendTo,
                .signaling_recv = Net::P2PSignalingRecvFrom,
                .control_send = Net::P2PControlSendTo,
                .control_recv = Net::P2PControlRecvFrom,
                .transport_ready = Net::P2PTransportIsReady,
                .configured_port = Net::GetP2PAdvertisedPort,
                .advertised_addr = Net::GetP2PAdvertisedAddr,
                .ensure_transport = Net::EnsureP2PTransport,
            });
            NpSignaling::Transport::SetPeerResolver(RequestSignalingInfos);
            NpSignaling::Transport::SetMatching2Enabled(false);

            Libraries::Network::SteamworksHLE::Instance().SetLobbyChatMsgCallback(
                [ip_nbo_to_str, append_u16, append_u32, append_u64, read_u16, read_u32, read_u64,
                 publish_room_ext_to_steam](u64 /*lobbyId*/, u64 senderSteamId, const u8* data,
                                            size_t size) {
                    auto& steam = Libraries::Network::SteamworksHLE::Instance();
                    const u64 mySid = steam.GetMySteamId();
                    if (senderSteamId == mySid || size < 5 || std::memcmp(data, "JEOH", 4) != 0) {
                        return;
                    }
                    const auto msgType = static_cast<SteamMmMsgType>(data[4]);
                    size_t off = 5;

                    if (msgType == SteamMmMsgType::JoinReq) {
                        if (!steam.IsLobbyOwner()) {
                            return;
                        }
                        u32 protoLen = 0;
                        if (!read_u32(data, size, off, protoLen) || off + protoLen > size) {
                            return;
                        }
                        shadnet::JoinRoomRequest joinReq;
                        if (!joinReq.ParseFromArray(data + off, static_cast<int>(protoLen))) {
                            return;
                        }

                        OrbisNpMatching2ContextId hostCtxId = 0;
                        {
                            std::lock_guard lk(g_steam_mm.mutex);
                            hostCtxId = g_steam_mm.active_ctx_id;
                        }
                        auto hostCtx =
                            NpHandler::GetInstance().GetMatching2ContextManager().Get(hostCtxId);
                        if (!hostCtx || hostCtx->room_id == 0) {
                            return;
                        }

                        const u32 peerIp = steam.RegisterPeer(senderSteamId);
                        const std::string peerName = steam.GetPeerPersonaName(senderSteamId);
                        OrbisNpMatching2RoomMemberId assignedMid = 0;
                        {
                            std::lock_guard lk(g_steam_mm.mutex);
                            auto it = g_steam_mm.steam_to_member.find(senderSteamId);
                            if (it != g_steam_mm.steam_to_member.end()) {
                                assignedMid = it->second;
                            } else {
                                // Reuse lowest free slot ID (2..max_slot) across 2v2 joins/leaves
                                for (OrbisNpMatching2RoomMemberId cand = 2; cand <= 16; ++cand) {
                                    if (!g_steam_mm.member_to_steam.contains(cand)) {
                                        assignedMid = cand;
                                        break;
                                    }
                                }
                                if (assignedMid == 0) {
                                    assignedMid = g_steam_mm.next_member_id++;
                                }
                                g_steam_mm.steam_to_member[senderSteamId] = assignedMid;
                                g_steam_mm.member_to_steam[assignedMid] = senderSteamId;
                            }
                        }

                        shadnet::CreateJoinRoomResponse snapshot;
                        shadnet::MatchingRoomMemberData joinedMemberProto;
                        auto payload_owner = std::make_shared<CallbackPayload>();
                        const OrbisNpMatching2RoomId roomId = hostCtx->room_id;
                        u32 updatedMemberCount = 1;
                        u32 updatedOpenSlots = 0;
                        u64 updatedJoinedMask = 1;

                        {
                            auto cache =
                                NpHandler::GetInstance().LockMatching2Cache(hostCtx->ctx_id);
                            auto roomIt = cache->rooms.find(roomId);
                            if (roomIt == cache->rooms.end()) {
                                return;
                            }
                            RoomCache& rc = roomIt->second;
                            if (rc.members.size() >= rc.max_slot &&
                                !rc.members.contains(assignedMid)) {
                                return;
                            }
                            MemberCache& mc = rc.members[assignedMid];
                            mc = MemberCache{};
                            mc.member_id = assignedMid;
                            mc.team_id = static_cast<OrbisNpMatching2TeamId>(joinReq.team_id());
                            mc.nat_type = 1;
                            mc.flag_attr = 0;
                            mc.group_id = 0;
                            mc.join_date = 2000;
                            mc.addr = peerIp;
                            mc.port = Libraries::Net::sceNetHtons(3658);
                            SetNpId(mc.np_id, peerName);
                            mc.account_id = senderSteamId;
                            mc.platform = Libraries::Np::OrbisNpPlatformType::PS4;
                            for (const auto& a : joinReq.member_bin_attrs()) {
                                MemberBinCache& b = mc.bins[a.attr_id()];
                                b.id = static_cast<OrbisNpMatching2AttributeId>(a.attr_id());
                                b.update_date = 2000;
                                b.data.assign(a.data().begin(), a.data().end());
                            }

                            rc.open_public_slots =
                                rc.public_slots > rc.members.size()
                                    ? static_cast<u16>(rc.public_slots - rc.members.size())
                                    : 0;
                            rc.joined_slot_mask = 0;
                            for (const auto& [mid, _] : rc.members) {
                                if (mid >= 1 && mid <= 64) {
                                    rc.joined_slot_mask |= (1ULL << (mid - 1));
                                }
                            }
                            updatedMemberCount = static_cast<u32>(rc.members.size());
                            updatedOpenSlots = rc.open_public_slots;
                            updatedJoinedMask = rc.joined_slot_mask;

                            PeerInfo pi{};
                            pi.member_id = assignedMid;
                            pi.addr = peerIp;
                            pi.port = Libraries::Net::sceNetHtons(3658);
                            SetNpOnlineId(pi.online_id, peerName);
                            cache->peers[assignedMid] = pi;

                            auto* rd = snapshot.mutable_room_data();
                            rd->set_server_id(rc.server_id);
                            rd->set_world_id(rc.world_id);
                            rd->set_lobby_id(rc.lobby_id);
                            rd->set_room_id(rc.room_id);
                            rd->set_max_slot(rc.max_slot);
                            rd->set_public_slots(rc.public_slots);
                            rd->set_open_public_slots(rc.open_public_slots);
                            rd->set_private_slots(rc.private_slots);
                            rd->set_open_private_slots(rc.open_private_slots);
                            rd->set_flags(rc.flags);
                            rd->set_passwd_slot_mask(rc.passwd_slot_mask);
                            rd->set_joined_slot_mask(rc.joined_slot_mask);
                            for (const auto& a : rc.bin_attrs_internal) {
                                auto* out_a = rd->add_bin_attrs_internal();
                                out_a->set_attr_id(a.binAttr.id);
                                if (a.binAttr.data && a.binAttr.dataSize > 0) {
                                    out_a->set_data(a.binAttr.data, a.binAttr.dataSize);
                                }
                                out_a->set_update_member_id(a.memberId);
                                out_a->set_update_date(a.lastUpdate.tick);
                            }
                            for (const auto& [gid, grp] : rc.groups) {
                                auto* out_g = rd->add_groups();
                                out_g->set_group_id(gid);
                                out_g->set_slot_count(grp.slots);
                                out_g->set_has_passwd(grp.hasPasswd);
                                out_g->set_has_label(grp.hasLabel);
                                out_g->set_label(grp.label.data, sizeof(grp.label.data));
                                out_g->set_num_members(grp.groupMembers);
                            }
                            snapshot.set_me_member_id(assignedMid);
                            snapshot.set_owner_member_id(1);
                            for (const auto& [mid, m] : rc.members) {
                                auto* pm = snapshot.add_members();
                                pm->set_member_id(m.member_id);
                                pm->set_npid(OnlineIdToString(m.np_id.handle));
                                pm->set_account_id(m.account_id);
                                pm->set_platform(static_cast<u32>(m.platform));
                                pm->set_team_id(m.team_id);
                                pm->set_nat_type(m.nat_type);
                                pm->set_flag_attr(m.flag_attr);
                                pm->set_is_owner(m.member_id == 1);
                                pm->set_join_date(m.join_date);
                                pm->set_group_id(m.group_id);
                                for (const auto& [aid, bin] : m.bins) {
                                    auto* pb = pm->add_bin_attrs_internal();
                                    pb->set_attr_id(aid);
                                    pb->set_update_date(bin.update_date);
                                    pb->set_data(bin.data.data(), bin.data.size());
                                }
                                if (mid == assignedMid) {
                                    joinedMemberProto = *pm;
                                }
                            }

                            BuildMemberUpdate(*payload_owner, rc, mc,
                                              static_cast<OrbisNpMatching2EventCause>(0),
                                              hostCtx->a_variant);
                        }

                        {
                            std::lock_guard lk(g_steam_mm.mutex);
                            if (g_steam_mm.cached_room_ext.rooms_size() > 0) {
                                auto* er = g_steam_mm.cached_room_ext.mutable_rooms(0);
                                er->set_cur_members(updatedMemberCount);
                                er->set_open_public_slots(updatedOpenSlots);
                                er->set_joined_slot_mask(updatedJoinedMask);
                            }
                        }
                        publish_room_ext_to_steam();

                        std::string snapBytes;
                        (void)snapshot.SerializeToString(&snapBytes);
                        std::vector<u8> ackPkt = {'J', 'E', 'O', 'H',
                                                  static_cast<u8>(SteamMmMsgType::JoinAck)};
                        append_u64(ackPkt, senderSteamId);
                        append_u16(ackPkt, assignedMid);
                        append_u32(ackPkt, static_cast<u32>(snapBytes.size()));
                        ackPkt.insert(ackPkt.end(), snapBytes.begin(), snapBytes.end());
                        steam.SendLobbyChatMsg(ackPkt.data(), ackPkt.size());

                        std::string memBytes;
                        (void)joinedMemberProto.SerializeToString(&memBytes);
                        std::vector<u8> mjPkt = {'J', 'E', 'O', 'H',
                                                 static_cast<u8>(SteamMmMsgType::MemberJoined)};
                        append_u64(mjPkt, roomId);
                        append_u64(mjPkt, senderSteamId);
                        append_u32(mjPkt, static_cast<u32>(memBytes.size()));
                        mjPkt.insert(mjPkt.end(), memBytes.begin(), memBytes.end());
                        steam.SendLobbyChatMsg(mjPkt.data(), mjPkt.size());

                        PendingEvent ev{};
                        ev.type = PendingEvent::ROOM_EVENT_CB;
                        ev.ctx_id = hostCtx->ctx_id;
                        ev.context_owner = hostCtx;
                        ev.fire_at = std::chrono::steady_clock::now();
                        ev.room_id = roomId;
                        ev.room_event = hostCtx->a_variant
                                            ? ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED_A
                                            : ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED;
                        ev.room_event_data = payload_owner->room_event_data;
                        ev.payload_owner = std::move(payload_owner);
                        ScheduleEvent(std::move(ev));

                        LOG_INFO(Lib_NpMatching2,
                                 "Steam HLE Host: member {} ('{}', steam={}) joined room={}",
                                 assignedMid, peerName, senderSteamId, roomId);
                        SignalingHandler::StartMatching2(*hostCtx);
                        return;
                    }

                    if (msgType == SteamMmMsgType::JoinAck) {
                        u64 targetSteamId = 0;
                        u16 assignedMid = 0;
                        u32 protoLen = 0;
                        if (!read_u64(data, size, off, targetSteamId) ||
                            !read_u16(data, size, off, assignedMid) ||
                            !read_u32(data, size, off, protoLen) || off + protoLen > size) {
                            return;
                        }
                        if (targetSteamId != mySid) {
                            return;
                        }

                        PendingRequest pr{};
                        {
                            std::lock_guard lk(g_steam_mm.mutex);
                            if (!g_steam_mm.has_pending_join) {
                                return;
                            }
                            pr = g_steam_mm.pending_join;
                            g_steam_mm.has_pending_join = false;
                            ++g_steam_mm.pending_join_token;
                        }

                        auto joinCtx =
                            NpHandler::GetInstance().GetMatching2ContextManager().Get(pr.ctx_id);
                        if (!joinCtx) {
                            return;
                        }

                        shadnet::CreateJoinRoomResponse details;
                        if (!details.ParseFromArray(data + off, static_cast<int>(protoLen))) {
                            return;
                        }
                        details.set_me_member_id(assignedMid);

                        for (int i = 0; i < details.members_size(); ++i) {
                            auto* pm = details.mutable_members(i);
                            const u64 mSid = pm->account_id();
                            {
                                std::lock_guard lk(g_steam_mm.mutex);
                                g_steam_mm.steam_to_member[mSid] =
                                    static_cast<OrbisNpMatching2RoomMemberId>(pm->member_id());
                                g_steam_mm.member_to_steam[static_cast<OrbisNpMatching2RoomMemberId>(
                                    pm->member_id())] = mSid;
                            }
                            if (mSid != 0 && mSid != mySid) {
                                const u32 vIp = steam.RegisterPeer(mSid);
                                pm->set_addr(ip_nbo_to_str(vIp));
                                pm->set_port(3658);
                            }
                        }

                        auto payload_owner = std::make_shared<CallbackPayload>();
                        void* req_data =
                            pr.a_variant
                                ? BuildCreateJoinRoomPayloadA(*joinCtx, *payload_owner, details)
                                : BuildCreateJoinRoomPayload(*joinCtx, *payload_owner, details);

                        PendingEvent ev{};
                        ev.type = PendingEvent::REQUEST_CB;
                        ev.ctx_id = pr.ctx_id;
                        ev.context_owner = joinCtx;
                        ev.fire_at = std::chrono::steady_clock::now();
                        ev.req_id = pr.req_id;
                        ev.req_event = pr.req_event;
                        ev.error_code = ORBIS_OK;
                        ev.request_cb = pr.request_cb;
                        ev.request_cb_arg = pr.request_cb_arg;
                        ev.request_data = req_data;
                        ev.payload_owner = std::move(payload_owner);
                        ScheduleEvent(std::move(ev));

                        LOG_INFO(Lib_NpMatching2,
                                 "Steam HLE Client: joined room={} as member={} (members={})",
                                 details.room_data().room_id(), assignedMid, details.members_size());
                        SignalingHandler::StartMatching2(*joinCtx);
                        return;
                    }

                    if (msgType == SteamMmMsgType::MemberJoined) {
                        u64 roomId = 0;
                        u64 joinedSid = 0;
                        u32 protoLen = 0;
                        if (!read_u64(data, size, off, roomId) ||
                            !read_u64(data, size, off, joinedSid) ||
                            !read_u32(data, size, off, protoLen) || off + protoLen > size) {
                            return;
                        }
                        if (joinedSid == mySid || steam.IsLobbyOwner()) {
                            return;
                        }
                        OrbisNpMatching2ContextId cid = 0;
                        {
                            std::lock_guard lk(g_steam_mm.mutex);
                            cid = g_steam_mm.active_ctx_id;
                        }
                        auto c = NpHandler::GetInstance().GetMatching2ContextManager().Get(cid);
                        if (!c || c->room_id != roomId) {
                            return;
                        }

                        shadnet::MatchingRoomMemberData pm;
                        if (!pm.ParseFromArray(data + off, static_cast<int>(protoLen))) {
                            return;
                        }

                        const auto mid = static_cast<OrbisNpMatching2RoomMemberId>(pm.member_id());
                        const u32 peerIp = steam.RegisterPeer(joinedSid);
                        {
                            std::lock_guard lk(g_steam_mm.mutex);
                            g_steam_mm.steam_to_member[joinedSid] = mid;
                            g_steam_mm.member_to_steam[mid] = joinedSid;
                        }

                        auto payload_owner = std::make_shared<CallbackPayload>();
                        {
                            auto cache = NpHandler::GetInstance().LockMatching2Cache(c->ctx_id);
                            auto roomIt = cache->rooms.find(roomId);
                            if (roomIt == cache->rooms.end()) {
                                return;
                            }
                            MemberCache& mc = roomIt->second.members[mid];
                            mc = MemberCache{};
                            mc.member_id = mid;
                            mc.team_id = static_cast<OrbisNpMatching2TeamId>(pm.team_id());
                            mc.nat_type = static_cast<OrbisNpMatching2NatType>(pm.nat_type());
                            mc.flag_attr = pm.flag_attr();
                            mc.group_id = static_cast<OrbisNpMatching2RoomGroupId>(pm.group_id());
                            mc.join_date = pm.join_date();
                            mc.addr = peerIp;
                            mc.port = Libraries::Net::sceNetHtons(3658);
                            SetNpId(mc.np_id, pm.npid());
                            mc.account_id = pm.account_id();
                            mc.platform =
                                static_cast<Libraries::Np::OrbisNpPlatformType>(pm.platform());
                            for (const auto& a : pm.bin_attrs_internal()) {
                                MemberBinCache& b = mc.bins[a.attr_id()];
                                b.id = static_cast<OrbisNpMatching2AttributeId>(a.attr_id());
                                b.update_date = a.update_date();
                                b.data.assign(a.data().begin(), a.data().end());
                            }
                            PeerInfo pi{};
                            pi.member_id = mid;
                            pi.addr = peerIp;
                            pi.port = Libraries::Net::sceNetHtons(3658);
                            SetNpOnlineId(pi.online_id, pm.npid());
                            cache->peers[mid] = pi;
                            BuildMemberUpdate(*payload_owner, roomIt->second, mc,
                                              static_cast<OrbisNpMatching2EventCause>(0),
                                              c->a_variant);
                        }
                        PendingEvent ev{};
                        ev.type = PendingEvent::ROOM_EVENT_CB;
                        ev.ctx_id = c->ctx_id;
                        ev.context_owner = c;
                        ev.fire_at = std::chrono::steady_clock::now();
                        ev.room_id = roomId;
                        ev.room_event = c->a_variant
                                            ? ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED_A
                                            : ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_JOINED;
                        ev.room_event_data = payload_owner->room_event_data;
                        ev.payload_owner = std::move(payload_owner);
                        ScheduleEvent(std::move(ev));
                        SignalingHandler::StartMatching2(*c);
                        return;
                    }

                    if (msgType == SteamMmMsgType::RoomMsg) {
                        u64 roomId = 0;
                        u16 srcMid = 0;
                        u16 castTypeU16 = 0;
                        u16 dstCount = 0;
                        if (!read_u64(data, size, off, roomId) ||
                            !read_u16(data, size, off, srcMid) ||
                            !read_u16(data, size, off, castTypeU16) ||
                            !read_u16(data, size, off, dstCount)) {
                            return;
                        }
                        std::vector<OrbisNpMatching2RoomMemberId> dstMembers;
                        dstMembers.reserve(dstCount);
                        for (u16 i = 0; i < dstCount; ++i) {
                            u16 d = 0;
                            if (!read_u16(data, size, off, d)) {
                                return;
                            }
                            dstMembers.push_back(d);
                        }
                        u32 msgLen = 0;
                        if (!read_u32(data, size, off, msgLen) || off + msgLen > size) {
                            return;
                        }
                        std::vector<u8> msg(data + off, data + off + msgLen);

                        OrbisNpMatching2ContextId cid = 0;
                        {
                            std::lock_guard lk(g_steam_mm.mutex);
                            cid = g_steam_mm.active_ctx_id;
                        }
                        auto c = NpHandler::GetInstance().GetMatching2ContextManager().Get(cid);
                        if (!c || c->room_id != roomId) {
                            return;
                        }
                        const auto castType = static_cast<OrbisNpMatching2CastType>(castTypeU16);
                        if (castType == ORBIS_NP_MATCHING2_CASTTYPE_UNICAST &&
                            (dstMembers.empty() || dstMembers[0] != c->my_member_id)) {
                            return;
                        }
                        if (castType == ORBIS_NP_MATCHING2_CASTTYPE_MULTICAST &&
                            std::find(dstMembers.begin(), dstMembers.end(), c->my_member_id) ==
                                dstMembers.end()) {
                            return;
                        }

                        MemberCache srcMemberCopy{};
                        bool found = false;
                        {
                            auto cache = NpHandler::GetInstance().LockMatching2Cache(c->ctx_id);
                            auto rIt = cache->rooms.find(roomId);
                            if (rIt != cache->rooms.end()) {
                                auto mIt = rIt->second.members.find(srcMid);
                                if (mIt != rIt->second.members.end()) {
                                    srcMemberCopy = mIt->second;
                                    found = true;
                                }
                            }
                        }
                        if (!found) {
                            srcMemberCopy.member_id = srcMid;
                            SetNpId(srcMemberCopy.np_id, steam.GetPeerPersonaName(senderSteamId));
                            srcMemberCopy.account_id = senderSteamId;
                            srcMemberCopy.platform = Libraries::Np::OrbisNpPlatformType::PS4;
                        }

                        auto payload_owner = std::make_shared<CallbackPayload>();
                        void* msgData = BuildRoomMessagePayload(*payload_owner, c->a_variant,
                                                                castType, dstMembers,
                                                                &srcMemberCopy, msg);
                        PendingEvent ev{};
                        ev.type = PendingEvent::ROOM_MESSAGE_CB;
                        ev.ctx_id = c->ctx_id;
                        ev.context_owner = c;
                        ev.fire_at = std::chrono::steady_clock::now();
                        ev.room_id = roomId;
                        ev.src_member_id = srcMid;
                        ev.msg_event = c->a_variant ? ORBIS_NP_MATCHING2_ROOM_MSG_EVENT_MESSAGE_A
                                                    : ORBIS_NP_MATCHING2_ROOM_MSG_EVENT_MESSAGE;
                        ev.message_data = msgData;
                        ev.payload_owner = std::move(payload_owner);
                        ScheduleEvent(std::move(ev));
                        return;
                    }

                    if (msgType == SteamMmMsgType::RoomDataIntUpdate) {
                        u64 roomId = 0;
                        u16 senderMid = 0;
                        u32 protoLen = 0;
                        if (!read_u64(data, size, off, roomId) ||
                            !read_u16(data, size, off, senderMid) ||
                            !read_u32(data, size, off, protoLen) || off + protoLen > size) {
                            return;
                        }
                        shadnet::SetRoomDataInternalRequest req;
                        if (!req.ParseFromArray(data + off, static_cast<int>(protoLen))) {
                            return;
                        }
                        OrbisNpMatching2ContextId cid = 0;
                        {
                            std::lock_guard lk(g_steam_mm.mutex);
                            cid = g_steam_mm.active_ctx_id;
                        }
                        auto c = NpHandler::GetInstance().GetMatching2ContextManager().Get(cid);
                        if (!c || c->room_id != roomId) {
                            return;
                        }

                        auto payload_owner = std::make_shared<CallbackPayload>();
                        void* g_upd_ptr = nullptr;
                        {
                            auto cache = NpHandler::GetInstance().LockMatching2Cache(c->ctx_id);
                            auto rIt = cache->rooms.find(roomId);
                            if (rIt == cache->rooms.end()) {
                                return;
                            }
                            RoomCache& rc = rIt->second;
                            const auto prevFlags = static_cast<OrbisNpMatching2FlagAttr>(rc.flags);
                            const auto prevPasswd = rc.passwd_slot_mask;
                            rc.flags = (rc.flags & ~req.flag_filter()) |
                                       (req.flag_attr() & req.flag_filter());
                            if (req.has_passwd_mask()) {
                                rc.passwd_slot_mask = req.passwd_slot_mask();
                            }

                            std::vector<OrbisNpMatching2RoomBinAttrInternal> changed;
                            for (const auto& a : req.bin_attrs()) {
                                rc.bin_buffers.emplace_back(a.data().begin(), a.data().end());
                                auto& buf = rc.bin_buffers.back();
                                OrbisNpMatching2RoomBinAttrInternal upd{};
                                upd.binAttr.id =
                                    static_cast<OrbisNpMatching2AttributeId>(a.attr_id());
                                upd.binAttr.data = buf.empty() ? nullptr : buf.data();
                                upd.binAttr.dataSize = buf.size();
                                upd.lastUpdate.tick = 2000;
                                upd.memberId = senderMid;
                                bool replaced = false;
                                for (auto& ex : rc.bin_attrs_internal) {
                                    if (ex.binAttr.id == upd.binAttr.id) {
                                        ex = upd;
                                        replaced = true;
                                        break;
                                    }
                                }
                                if (!replaced) {
                                    rc.bin_attrs_internal.push_back(upd);
                                }
                                changed.push_back(upd);
                            }

                            auto* g_room =
                                GuestMemoryPool::Allocate<OrbisNpMatching2RoomDataInternal>();
                            g_room->publicSlots = rc.public_slots;
                            g_room->privateSlots = rc.private_slots;
                            g_room->openPublicSlots = rc.open_public_slots;
                            g_room->openPrivateSlots = rc.open_private_slots;
                            g_room->maxSlot = rc.max_slot;
                            g_room->serverId = rc.server_id;
                            g_room->worldId = rc.world_id;
                            g_room->lobbyId = rc.lobby_id;
                            g_room->roomId = rc.room_id;
                            g_room->passwdSlotMask = rc.passwd_slot_mask;
                            g_room->joinedSlotMask = rc.joined_slot_mask;
                            g_room->flags = rc.flags;

                            OrbisNpMatching2RoomBinAttrInternal* g_attrs = nullptr;
                            OrbisNpMatching2RoomBinAttrInternal** g_attr_ptrs = nullptr;
                            if (!changed.empty()) {
                                g_attrs =
                                    GuestMemoryPool::Allocate<OrbisNpMatching2RoomBinAttrInternal>(
                                        changed.size());
                                g_attr_ptrs =
                                    GuestMemoryPool::Allocate<OrbisNpMatching2RoomBinAttrInternal*>(
                                        changed.size());
                                for (size_t i = 0; i < changed.size(); ++i) {
                                    g_attrs[i] = changed[i];
                                    if (changed[i].binAttr.data &&
                                        changed[i].binAttr.dataSize > 0) {
                                        void* g_buf =
                                            GuestMemoryPool::Allocate(changed[i].binAttr.dataSize);
                                        std::memcpy(g_buf, changed[i].binAttr.data,
                                                    changed[i].binAttr.dataSize);
                                        g_attrs[i].binAttr.data = static_cast<u8*>(g_buf);
                                    }
                                    g_attr_ptrs[i] = &g_attrs[i];
                                }
                            }
                            g_room->internalBinAttr = g_attrs;
                            g_room->internalBinAttrs = changed.size();

                            auto* g_chg_flag =
                                GuestMemoryPool::Allocate<OrbisNpMatching2FlagAttr>();
                            *g_chg_flag = static_cast<OrbisNpMatching2FlagAttr>(rc.flags);
                            auto* g_prev_flag =
                                GuestMemoryPool::Allocate<OrbisNpMatching2FlagAttr>();
                            *g_prev_flag = prevFlags;
                            auto* g_chg_pw = GuestMemoryPool::Allocate<
                                OrbisNpMatching2RoomPasswordSlotMask>();
                            *g_chg_pw = rc.passwd_slot_mask;
                            auto* g_prev_pw = GuestMemoryPool::Allocate<
                                OrbisNpMatching2RoomPasswordSlotMask>();
                            *g_prev_pw = prevPasswd;

                            auto* g_u = GuestMemoryPool::Allocate<
                                OrbisNpMatching2RoomDataInternalUpdate>();
                            g_u->chgRoomDataInternal = g_room;
                            g_u->chgFlagAttr = g_chg_flag;
                            g_u->prevFlagAttr = g_prev_flag;
                            g_u->chgRoomPasswordSlotMask = g_chg_pw;
                            g_u->prevRoomPasswordSlotMask = g_prev_pw;
                            g_u->chgRoomBinAttrInternal = g_attr_ptrs;
                            g_u->chgRoomBinAttrInternalNum = changed.size();
                            g_upd_ptr = g_u;
                        }

                        PendingEvent ev{};
                        ev.type = PendingEvent::ROOM_EVENT_CB;
                        ev.ctx_id = c->ctx_id;
                        ev.context_owner = c;
                        ev.fire_at = std::chrono::steady_clock::now();
                        ev.room_id = roomId;
                        ev.room_event = ORBIS_NP_MATCHING2_ROOM_EVENT_UPDATED_ROOM_DATA_INTERNAL;
                        ev.room_event_data = g_upd_ptr;
                        ev.payload_owner = std::move(payload_owner);
                        ScheduleEvent(std::move(ev));
                        return;
                    }

                    if (msgType == SteamMmMsgType::MemberDataIntUpdate) {
                        u64 roomId = 0;
                        u16 senderMid = 0;
                        u32 protoLen = 0;
                        if (!read_u64(data, size, off, roomId) ||
                            !read_u16(data, size, off, senderMid) ||
                            !read_u32(data, size, off, protoLen) || off + protoLen > size) {
                            return;
                        }
                        shadnet::SetRoomMemberDataInternalRequest req;
                        if (!req.ParseFromArray(data + off, static_cast<int>(protoLen))) {
                            return;
                        }
                        OrbisNpMatching2ContextId cid = 0;
                        {
                            std::lock_guard lk(g_steam_mm.mutex);
                            cid = g_steam_mm.active_ctx_id;
                        }
                        auto c = NpHandler::GetInstance().GetMatching2ContextManager().Get(cid);
                        if (!c || c->room_id != roomId) {
                            return;
                        }

                        auto payload_owner = std::make_shared<CallbackPayload>();
                        void* g_upd_ptr = nullptr;
                        {
                            auto cache = NpHandler::GetInstance().LockMatching2Cache(c->ctx_id);
                            auto rIt = cache->rooms.find(roomId);
                            if (rIt == cache->rooms.end()) {
                                return;
                            }
                            auto mIt = rIt->second.members.find(senderMid);
                            if (mIt == rIt->second.members.end()) {
                                return;
                            }
                            MemberCache& member = mIt->second;
                            const auto prevFlags =
                                static_cast<OrbisNpMatching2FlagAttr>(member.flag_attr);
                            member.team_id = static_cast<OrbisNpMatching2TeamId>(req.team_id());
                            member.flag_attr = (member.flag_attr & ~req.flag_filter()) |
                                               (req.flag_attr() & req.flag_filter());
                            std::vector<OrbisNpMatching2AttributeId> attr_ids;
                            for (const auto& a : req.bin_attrs()) {
                                MemberBinCache& bin = member.bins[a.attr_id()];
                                bin.id = static_cast<OrbisNpMatching2AttributeId>(a.attr_id());
                                bin.update_date = 2000;
                                bin.data.assign(a.data().begin(), a.data().end());
                                attr_ids.push_back(bin.id);
                            }

                            OrbisNpMatching2RoomMemberBinAttrInternal* g_attrs = nullptr;
                            OrbisNpMatching2RoomMemberBinAttrInternal** g_ptrs = nullptr;
                            if (!member.bins.empty()) {
                                g_attrs = GuestMemoryPool::Allocate<
                                    OrbisNpMatching2RoomMemberBinAttrInternal>(member.bins.size());
                                std::vector<OrbisNpMatching2RoomMemberBinAttrInternal*> matched;
                                size_t idx = 0;
                                for (const auto& [aid, bin] : member.bins) {
                                    g_attrs[idx].lastUpdate.tick = bin.update_date;
                                    g_attrs[idx].binAttr.id = bin.id;
                                    if (!bin.data.empty()) {
                                        void* g_buf = GuestMemoryPool::Allocate(bin.data.size());
                                        std::memcpy(g_buf, bin.data.data(), bin.data.size());
                                        g_attrs[idx].binAttr.data = static_cast<u8*>(g_buf);
                                        g_attrs[idx].binAttr.dataSize = bin.data.size();
                                    }
                                    if (std::find(attr_ids.begin(), attr_ids.end(), aid) !=
                                        attr_ids.end()) {
                                        matched.push_back(&g_attrs[idx]);
                                    }
                                    ++idx;
                                }
                                if (!matched.empty()) {
                                    g_ptrs = GuestMemoryPool::Allocate<
                                        OrbisNpMatching2RoomMemberBinAttrInternal*>(matched.size());
                                    for (size_t i = 0; i < matched.size(); ++i) {
                                        g_ptrs[i] = matched[i];
                                    }
                                }
                            }

                            auto* g_chg_flag =
                                GuestMemoryPool::Allocate<OrbisNpMatching2FlagAttr>();
                            *g_chg_flag = static_cast<OrbisNpMatching2FlagAttr>(member.flag_attr);
                            auto* g_prev_flag =
                                GuestMemoryPool::Allocate<OrbisNpMatching2FlagAttr>();
                            *g_prev_flag = prevFlags;
                            auto* g_team = GuestMemoryPool::Allocate<OrbisNpMatching2TeamId>();
                            *g_team = member.team_id;

                            if (c->a_variant) {
                                auto* g_mem = GuestMemoryPool::Allocate<
                                    OrbisNpMatching2RoomMemberDataInternalA>();
                                g_mem->memberId = member.member_id;
                                g_mem->teamId = member.team_id;
                                g_mem->natType = member.nat_type;
                                g_mem->flags = member.flag_attr;
                                g_mem->joinDateTicks.tick = member.join_date;
                                g_mem->user.accountId = member.account_id;
                                g_mem->user.platform = member.platform;
                                g_mem->onlineId = member.np_id.handle;
                                g_mem->roomMemberInternalBinAttr = g_attrs;
                                g_mem->roomMemberInternalBinAttrs = member.bins.size();

                                auto* g_u = GuestMemoryPool::Allocate<
                                    OrbisNpMatching2RoomMemberDataInternalUpdateA>();
                                g_u->chgRoomMemberDataInternal = g_mem;
                                g_u->chgFlagAttr = g_chg_flag;
                                g_u->prevFlagAttr = g_prev_flag;
                                g_u->chgTeamId = g_team;
                                g_u->chgRoomMemberBinAttrInternal = g_ptrs;
                                g_u->chgRoomMemberBinAttrInternalNum = attr_ids.size();
                                g_upd_ptr = g_u;
                            } else {
                                auto* g_mem = GuestMemoryPool::Allocate<
                                    OrbisNpMatching2RoomMemberDataInternal>();
                                g_mem->memberId = member.member_id;
                                g_mem->teamId = member.team_id;
                                g_mem->natType = member.nat_type;
                                g_mem->flagAttr = member.flag_attr;
                                g_mem->joinDate = member.join_date;
                                g_mem->npId = member.np_id;
                                g_mem->roomMemberBinAttrInternal = g_attrs;
                                g_mem->roomMemberBinAttrInternalNum = member.bins.size();

                                auto* g_u = GuestMemoryPool::Allocate<
                                    OrbisNpMatching2RoomMemberDataInternalUpdate>();
                                g_u->chgRoomMemberDataInternal = g_mem;
                                g_u->chgFlagAttr = g_chg_flag;
                                g_u->prevFlagAttr = g_prev_flag;
                                g_u->chgTeamId = g_team;
                                g_u->chgRoomMemberBinAttrInternal = g_ptrs;
                                g_u->chgRoomMemberBinAttrInternalNum = attr_ids.size();
                                g_upd_ptr = g_u;
                            }
                        }

                        PendingEvent ev{};
                        ev.type = PendingEvent::ROOM_EVENT_CB;
                        ev.ctx_id = c->ctx_id;
                        ev.context_owner = c;
                        ev.fire_at = std::chrono::steady_clock::now();
                        ev.room_id = roomId;
                        ev.room_event =
                            c->a_variant
                                ? ORBIS_NP_MATCHING2_ROOM_EVENT_UPDATED_ROOM_MEMBER_DATA_INTERNAL_A
                                : ORBIS_NP_MATCHING2_ROOM_EVENT_UPDATED_ROOM_MEMBER_DATA_INTERNAL;
                        ev.room_event_data = g_upd_ptr;
                        ev.payload_owner = std::move(payload_owner);
                        ScheduleEvent(std::move(ev));
                        return;
                    }
                });

            Libraries::Network::SteamworksHLE::Instance().SetLobbyMemberChangedCallback(
                [publish_room_ext_to_steam](u64 /*lobbyId*/, u64 userSteamId, u32 stateChange) {
                    constexpr u32 kLeaveMask = 0x0002u | 0x0004u | 0x0008u | 0x0010u;
                    if ((stateChange & kLeaveMask) == 0) {
                        return;
                    }
                    OrbisNpMatching2ContextId cid = 0;
                    OrbisNpMatching2RoomMemberId leftMid = 0;
                    {
                        std::lock_guard lk(g_steam_mm.mutex);
                        cid = g_steam_mm.active_ctx_id;
                        auto it = g_steam_mm.steam_to_member.find(userSteamId);
                        if (it != g_steam_mm.steam_to_member.end()) {
                            leftMid = it->second;
                            g_steam_mm.steam_to_member.erase(it);
                            g_steam_mm.member_to_steam.erase(leftMid);
                        }
                    }
                    if (cid == 0 || leftMid == 0) {
                        return;
                    }
                    auto c = NpHandler::GetInstance().GetMatching2ContextManager().Get(cid);
                    if (!c || c->room_id == 0) {
                        return;
                    }
                    const auto roomId = c->room_id;
                    auto payload_owner = std::make_shared<CallbackPayload>();
                    u32 remMembers = 1;
                    u32 remOpen = 0;
                    u64 remMask = 1;
                    bool wasHost = Libraries::Network::SteamworksHLE::Instance().IsLobbyOwner();
                    {
                        auto cache = NpHandler::GetInstance().LockMatching2Cache(c->ctx_id);
                        auto rIt = cache->rooms.find(roomId);
                        if (rIt == cache->rooms.end()) {
                            return;
                        }
                        auto mIt = rIt->second.members.find(leftMid);
                        if (mIt == rIt->second.members.end()) {
                            return;
                        }
                        BuildMemberUpdate(*payload_owner, rIt->second, mIt->second,
                                          ORBIS_NP_MATCHING2_EVENT_CAUSE_LEAVE_ACTION,
                                          c->a_variant);
                        QueueMatching2SignalingEvent(
                            *c, roomId, leftMid, ORBIS_NP_MATCHING2_SIGNALING_EVENT_DEAD,
                            ORBIS_NP_MATCHING2_SIGNALING_ERROR_TERMINATED_BY_PEER);
                        rIt->second.members.erase(mIt);
                        cache->peers.erase(leftMid);

                        RoomCache& rc = rIt->second;
                        rc.open_public_slots =
                            rc.public_slots > rc.members.size()
                                ? static_cast<u16>(rc.public_slots - rc.members.size())
                                : 0;
                        rc.joined_slot_mask = 0;
                        for (const auto& [mid, _] : rc.members) {
                            if (mid >= 1 && mid <= 64) {
                                rc.joined_slot_mask |= (1ULL << (mid - 1));
                            }
                        }
                        remMembers = static_cast<u32>(rc.members.size());
                        remOpen = rc.open_public_slots;
                        remMask = rc.joined_slot_mask;
                    }
                    if (wasHost) {
                        {
                            std::lock_guard lk(g_steam_mm.mutex);
                            if (g_steam_mm.cached_room_ext.rooms_size() > 0) {
                                auto* er = g_steam_mm.cached_room_ext.mutable_rooms(0);
                                er->set_cur_members(remMembers);
                                er->set_open_public_slots(remOpen);
                                er->set_joined_slot_mask(remMask);
                            }
                        }
                        publish_room_ext_to_steam();
                    }

                    PendingEvent ev{};
                    ev.type = PendingEvent::ROOM_EVENT_CB;
                    ev.ctx_id = c->ctx_id;
                    ev.context_owner = c;
                    ev.fire_at = std::chrono::steady_clock::now();
                    ev.room_id = roomId;
                    ev.room_event = c->a_variant ? ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_LEFT_A
                                                 : ORBIS_NP_MATCHING2_ROOM_EVENT_MEMBER_LEFT;
                    ev.room_event_data = payload_owner->room_event_data;
                    ev.payload_owner = std::move(payload_owner);
                    ScheduleEvent(std::move(ev));
                });
        }

        LOG_INFO(Lib_NpMatching2, "HLE Matching2 cmd={} req_event={:#x} req_id={}",
                 static_cast<u16>(cmd), static_cast<u16>(req_event), req_id);
        s32 error_code = ORBIS_OK;
        void* request_data = nullptr;
        std::shared_ptr<CallbackPayload> request_payload_owner;
        const std::string protoBytes = ExtractProtoBytes(payload);

        if (req_event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STARTED ||
            req_event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STOPPED) {
            if (req_event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_STARTED) {
                Libraries::Network::SteamworksHLE::Instance().NotifyNpReady();
            }
            PendingEvent ev{};
            ev.type = PendingEvent::CONTEXT_CB;
            ev.ctx_id = ctx_id;
            ev.context_owner = ctx;
            ev.fire_at = std::chrono::steady_clock::now();
            ev.ctx_event = req_event;
            ev.ctx_event_cause = ORBIS_NP_MATCHING2_EVENT_CAUSE_CONTEXT_ACTION;
            ev.error_code = error_code;
            ScheduleEvent(std::move(ev));
            return ORBIS_OK;
        }

        if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_WORLD_INFO_LIST) {
            shadnet::GetWorldInfoListReply reply;
            auto* world = reply.add_worlds();
            world->set_world_id(1);
            world->set_lobbies_num(1);
            world->set_max_lobby_members(16);
            world->set_lobby_members_num(1);
            world->set_rooms_num(1);
            world->set_room_members_num(1);

            auto* world2 = reply.add_worlds();
            world2->set_world_id(65537);
            world2->set_lobbies_num(1);
            world2->set_max_lobby_members(16);
            world2->set_lobby_members_num(1);
            world2->set_rooms_num(1);
            world2->set_room_members_num(1);

            request_payload_owner = std::make_shared<CallbackPayload>();
            request_data = BuildGetWorldInfoListPayload(*ctx, *request_payload_owner, reply);
        } else if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM ||
                   req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A) {
            shadnet::CreateRoomRequest create_req;
            if (!protoBytes.empty()) {
                (void)create_req.ParseFromString(protoBytes);
            }

            const u32 server_id = 1;
            const u32 world_id = create_req.world_id() != 0 ? create_req.world_id() : 65537;
            const u32 lobby_id = create_req.lobby_id();
            const u32 max_slots = create_req.max_slots() != 0 ? create_req.max_slots() : 4;
            const u32 flags = create_req.flags();

            auto& steam = Libraries::Network::SteamworksHLE::Instance();
            u64 steam_lobby_id = 0;
            if (steam.IsActive()) {
                steam_lobby_id = steam.EnsureLobbyCreated(static_cast<int>(max_slots), 3500);
            }
            const u64 room_id = steam_lobby_id != 0 ? steam_lobby_id : 1ULL;
            const std::string my_pname = steam.GetMyPersonaName();
            const u64 my_sid = steam.GetMySteamId();

            {
                std::lock_guard lk(g_steam_mm.mutex);
                g_steam_mm.next_member_id = 2;
                g_steam_mm.steam_to_member.clear();
                g_steam_mm.member_to_steam.clear();
                g_steam_mm.steam_to_member[my_sid] = 1;
                g_steam_mm.member_to_steam[1] = my_sid;
                g_steam_mm.has_pending_join = false;

                g_steam_mm.cached_room_ext.Clear();
                auto* er = g_steam_mm.cached_room_ext.add_rooms();
                er->set_server_id(server_id);
                er->set_world_id(world_id);
                er->set_lobby_id(lobby_id);
                er->set_room_id(room_id);
                er->set_max_slot(max_slots);
                er->set_cur_members(1);
                er->set_public_slots(max_slots);
                er->set_open_public_slots(max_slots > 1 ? max_slots - 1 : 0);
                er->set_private_slots(0);
                er->set_open_private_slots(0);
                er->set_flags(flags);
                er->set_passwd_slot_mask(create_req.has_passwd_slot_mask()
                                             ? create_req.passwd_slot_mask()
                                             : 0);
                er->set_joined_slot_mask(1);
                er->set_owner_npid(my_pname);
                er->set_owner_account_id(my_sid);
                er->set_owner_platform(1);
                for (const auto& a : create_req.external_search_int_attrs()) {
                    *er->add_external_search_int_attrs() = a;
                }
                for (const auto& a : create_req.external_search_bin_attrs()) {
                    *er->add_external_search_bin_attrs() = a;
                }
                for (const auto& a : create_req.external_bin_attrs()) {
                    *er->add_external_bin_attrs() = a;
                }
                g_steam_mm.discovered_rooms_ext[room_id] = *er;
            }
            publish_room_ext_to_steam();

            shadnet::CreateJoinRoomResponse details;
            auto* rd = details.mutable_room_data();
            rd->set_server_id(server_id);
            rd->set_world_id(world_id);
            rd->set_lobby_id(lobby_id);
            rd->set_room_id(room_id);
            rd->set_max_slot(max_slots);
            rd->set_public_slots(max_slots);
            rd->set_open_public_slots(max_slots > 1 ? max_slots - 1 : 0);
            rd->set_private_slots(0);
            rd->set_open_private_slots(0);
            rd->set_flags(flags);
            rd->set_passwd_slot_mask(
                create_req.has_passwd_slot_mask() ? create_req.passwd_slot_mask() : 0);
            rd->set_joined_slot_mask(1);
            details.set_me_member_id(1);
            details.set_owner_member_id(1);

            for (const auto& in_bin : create_req.internal_bin_attrs()) {
                auto* out_bin = rd->add_bin_attrs_internal();
                out_bin->set_attr_id(in_bin.attr_id());
                out_bin->set_data(in_bin.data());
                out_bin->set_update_member_id(1);
                out_bin->set_update_date(1000);
            }

            for (int i = 0; i < create_req.group_configs_size(); ++i) {
                const auto& grp = create_req.group_configs(i);
                auto* out_grp = rd->add_groups();
                out_grp->set_group_id(static_cast<uint32_t>(i));
                out_grp->set_slot_count(grp.slot_count());
                out_grp->set_has_passwd(grp.has_passwd());
                out_grp->set_has_label(grp.has_label());
                out_grp->set_label(grp.label());
                out_grp->set_num_members(1);
            }

            auto* mem = details.add_members();
            mem->set_member_id(1);
            mem->set_npid(my_pname.empty() ? "Player_1000" : my_pname);
            mem->set_account_id(my_sid != 0 ? my_sid : 0x1000000000000001ULL);
            mem->set_platform(1);
            mem->set_team_id(create_req.team_id() != 0 ? create_req.team_id() : 1);
            mem->set_nat_type(1);
            mem->set_flag_attr(ORBIS_NP_MATCHING2_ROOMMEMBER_FLAG_ATTR_OWNER);
            mem->set_is_owner(true);
            mem->set_join_date(1000);
            mem->set_group_id(0);
            for (const auto& m_bin : create_req.member_bin_attrs()) {
                auto* out_mb = mem->add_bin_attrs_internal();
                out_mb->set_attr_id(m_bin.attr_id());
                out_mb->set_data(m_bin.data());
                out_mb->set_update_date(1000);
            }

            request_payload_owner = std::make_shared<CallbackPayload>();
            request_data = a_variant
                               ? BuildCreateJoinRoomPayloadA(*ctx, *request_payload_owner, details)
                               : BuildCreateJoinRoomPayload(*ctx, *request_payload_owner, details);
            SignalingHandler::StartMatching2(*ctx);
        } else if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM ||
                   req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM_A) {
            shadnet::JoinRoomRequest join_req;
            if (!protoBytes.empty()) {
                (void)join_req.ParseFromString(protoBytes);
            }

            auto& steam = Libraries::Network::SteamworksHLE::Instance();
            u64 target_lobby_id = join_req.room_id();
            if (target_lobby_id <= 1) {
                target_lobby_id = steam.GetCurrentLobbyId();
            }
            if (steam.IsActive() && target_lobby_id > 1 &&
                steam.GetCurrentLobbyId() != target_lobby_id) {
                steam.JoinLobbySync(target_lobby_id, 4000, false);
            }

            if (steam.IsActive() && steam.GetCurrentLobbyId() != 0 && !steam.IsLobbyOwner()) {
                u64 join_token = 0;
                {
                    std::lock_guard lk(g_steam_mm.mutex);
                    g_steam_mm.has_pending_join = true;
                    join_token = ++g_steam_mm.pending_join_token;
                    g_steam_mm.pending_join = {ctx_id,        req_id, req_event, a_variant,
                                               request_cb.callback, request_cb.arg};
                }
                std::vector<u8> pkt = {'J', 'E', 'O', 'H',
                                       static_cast<u8>(SteamMmMsgType::JoinReq)};
                append_u32(pkt, static_cast<u32>(protoBytes.size()));
                pkt.insert(pkt.end(), protoBytes.begin(), protoBytes.end());
                steam.SendLobbyChatMsg(pkt.data(), pkt.size());

                // Timeout safeguard so stale/closed lobbies never softlock the client UI
                std::thread([join_token]() {
                    std::this_thread::sleep_for(std::chrono::seconds(6));
                    PendingRequest timed_out{};
                    bool fire_timeout = false;
                    {
                        std::lock_guard lk(g_steam_mm.mutex);
                        if (g_steam_mm.has_pending_join &&
                            g_steam_mm.pending_join_token == join_token) {
                            timed_out = g_steam_mm.pending_join;
                            g_steam_mm.has_pending_join = false;
                            fire_timeout = true;
                        }
                    }
                    if (fire_timeout) {
                        if (auto timeout_ctx = NpHandler::GetInstance()
                                                   .GetMatching2ContextManager()
                                                   .Get(timed_out.ctx_id)) {
                            LOG_WARNING(Lib_NpMatching2,
                                        "Steam HLE JoinRoom timed out awaiting host JOIN_ACK");
                            PendingEvent ev{};
                            ev.type = PendingEvent::REQUEST_CB;
                            ev.ctx_id = timed_out.ctx_id;
                            ev.context_owner = timeout_ctx;
                            ev.fire_at = std::chrono::steady_clock::now();
                            ev.req_id = timed_out.req_id;
                            ev.req_event = timed_out.req_event;
                            ev.error_code = ORBIS_NP_MATCHING2_SERVER_ERROR_NO_SUCH_ROOM;
                            ev.request_cb = timed_out.request_cb;
                            ev.request_cb_arg = timed_out.request_cb_arg;
                            ScheduleEvent(std::move(ev));
                        }
                    }
                }).detach();

                return ORBIS_OK;
            }
            error_code = ORBIS_NP_MATCHING2_SERVER_ERROR_NO_SUCH_ROOM;
        } else if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST ||
                   req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST_A) {
            shadnet::GetRoomDataExternalListRequest req;
            if (!protoBytes.empty()) {
                (void)req.ParseFromString(protoBytes);
            }
            auto& steam = Libraries::Network::SteamworksHLE::Instance();
            shadnet::GetRoomDataExternalListReply reply;

            for (int i = 0; i < req.room_ids_size(); ++i) {
                const u64 rid = req.room_ids(i);
                bool found_cached = false;
                {
                    std::lock_guard lk(g_steam_mm.mutex);
                    auto it = g_steam_mm.discovered_rooms_ext.find(rid);
                    if (it != g_steam_mm.discovered_rooms_ext.end()) {
                        *reply.add_rooms() = it->second;
                        found_cached = true;
                    }
                }
                if (!found_cached && steam.IsActive()) {
                    const u64 lid = (rid > 1) ? rid : steam.GetCurrentLobbyId();
                    if (lid != 0) {
                        const std::string extHex = steam.GetLobbyDataFor(lid, "ps4_room_ext");
                        shadnet::GetRoomDataExternalListReply parsed;
                        if (!extHex.empty() && parsed.ParseFromString(from_hex(extHex)) &&
                            parsed.rooms_size() > 0) {
                            auto* added = reply.add_rooms();
                            *added = parsed.rooms(0);
                            added->set_room_id(rid != 0 ? rid : lid);
                        }
                    }
                }
            }

            if (reply.rooms_size() == 0 && steam.IsActive() && steam.GetCurrentLobbyId() != 0) {
                const u64 lid = steam.GetCurrentLobbyId();
                const std::string extHex = steam.GetLobbyData("ps4_room_ext");
                if (!extHex.empty()) {
                    (void)reply.ParseFromString(from_hex(extHex));
                }
                if (reply.rooms_size() == 0) {
                    const u64 ownerSid = steam.GetLobbyOwnerSteamId();
                    const std::string hostName =
                        !steam.GetLobbyData("host").empty()
                            ? steam.GetLobbyData("host")
                            : steam.GetPeerPersonaName(ownerSid != 0 ? ownerSid
                                                                     : steam.GetMySteamId());
                    build_fallback_ext_room(
                        reply.add_rooms(), lid, ownerSid != 0 ? ownerSid : steam.GetMySteamId(),
                        hostName, std::max(1, steam.GetLobbyMemberCount()),
                        steam.GetLobbyMemberLimit());
                }
            }
            request_payload_owner = std::make_shared<CallbackPayload>();
            request_data = a_variant
                               ? BuildGetRoomDataExternalListPayloadA(*ctx, *request_payload_owner,
                                                                      reply)
                               : BuildGetRoomDataExternalListPayload(*ctx, *request_payload_owner,
                                                                     reply);
        } else if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM ||
                   req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM_A) {
            shadnet::SearchRoomRequest search_req;
            if (!protoBytes.empty()) {
                (void)search_req.ParseFromString(protoBytes);
            }
            auto& steam = Libraries::Network::SteamworksHLE::Instance();
            shadnet::SearchRoomReply reply;
            reply.set_range_start(search_req.range_filter_start() > 0
                                      ? search_req.range_filter_start()
                                      : 1);

            auto append_lobby_to_search = [&](u64 lid, u64 ownerSid, const std::string& hostName,
                                              const std::string& extHex, int numMembers,
                                              int maxMembers) {
                shadnet::MatchingRoomDataExternal roomExt;
                bool decoded = false;
                if (!extHex.empty()) {
                    shadnet::GetRoomDataExternalListReply ext;
                    if (ext.ParseFromString(from_hex(extHex)) && ext.rooms_size() > 0) {
                        roomExt = ext.rooms(0);
                        decoded = true;
                    }
                }
                if (!decoded) {
                    build_fallback_ext_room(&roomExt, lid, ownerSid, hostName, numMembers,
                                            maxMembers);
                } else {
                    roomExt.set_room_id(lid);
                    roomExt.set_cur_members(static_cast<u32>(
                        std::clamp(numMembers, 1, static_cast<int>(roomExt.max_slot()))));
                    roomExt.set_open_public_slots(
                        roomExt.public_slots() > roomExt.cur_members()
                            ? roomExt.public_slots() - roomExt.cur_members()
                            : 0);
                }
                if (search_req.world_id() != 0) {
                    roomExt.set_world_id(search_req.world_id());
                }
                // Match integer search filters if the room doesn't already carry opposite values
                for (const auto& f : search_req.int_filters()) {
                    if (f.op() == 0) { // EQ filter
                        bool matched = false;
                        bool has_attr = false;
                        for (const auto& ia : roomExt.external_search_int_attrs()) {
                            if (ia.attr_id() == f.attr_id()) {
                                has_attr = true;
                                matched = (ia.attr_value() == f.attr_value());
                                break;
                            }
                        }
                        if (has_attr && !matched) {
                            return;
                        }
                    }
                }
                {
                    std::lock_guard lk(g_steam_mm.mutex);
                    g_steam_mm.discovered_rooms_ext[lid] = roomExt;
                }
                *reply.add_rooms() = std::move(roomExt);
            };

            if (steam.IsActive()) {
                const u64 activeLid = steam.GetCurrentLobbyId();
                if (activeLid != 0 && !steam.IsLobbyOwner()) {
                    const u64 ownerSid = steam.GetLobbyOwnerSteamId();
                    const std::string hostName =
                        !steam.GetLobbyData("host").empty()
                            ? steam.GetLobbyData("host")
                            : steam.GetPeerPersonaName(ownerSid);
                    append_lobby_to_search(activeLid, ownerSid, hostName,
                                           steam.GetLobbyData("ps4_room_ext"),
                                           std::max(1, steam.GetLobbyMemberCount()),
                                           steam.GetLobbyMemberLimit());
                }
                const auto lobbies = steam.SearchLobbiesSync(2500);
                for (const auto& lob : lobbies) {
                    if (lob.lobbyId == 0 || lob.lobbyId == activeLid) {
                        continue;
                    }
                    if (lob.numMembers >= lob.maxMembers) {
                        continue;
                    }
                    append_lobby_to_search(lob.lobbyId, lob.ownerSteamId, lob.hostName,
                                           lob.roomExtHex, lob.numMembers, lob.maxMembers);
                }
            }

            reply.set_range_total(reply.rooms_size());
            reply.set_range_result(reply.rooms_size());
            request_payload_owner = std::make_shared<CallbackPayload>();
            request_data = a_variant ? BuildSearchRoomPayloadA(*ctx, *request_payload_owner, reply)
                                     : BuildSearchRoomPayload(*ctx, *request_payload_owner, reply);
        } else if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SEND_ROOM_MESSAGE) {
            shadnet::SendRoomMessageRequest req;
            if (!protoBytes.empty() && req.ParseFromString(protoBytes)) {
                std::vector<u8> pkt = {'J', 'E', 'O', 'H',
                                       static_cast<u8>(SteamMmMsgType::RoomMsg)};
                append_u64(pkt, req.room_id());
                append_u16(pkt, ctx->my_member_id);
                append_u16(pkt, static_cast<u16>(req.cast_type()));
                append_u16(pkt, static_cast<u16>(req.dst_member_ids_size()));
                for (int i = 0; i < req.dst_member_ids_size(); ++i) {
                    append_u16(pkt, static_cast<u16>(req.dst_member_ids(i)));
                }
                append_u32(pkt, static_cast<u32>(req.msg().size()));
                pkt.insert(pkt.end(), req.msg().begin(), req.msg().end());
                Libraries::Network::SteamworksHLE::Instance().SendLobbyChatMsg(pkt.data(),
                                                                               pkt.size());
            }
        } else if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_DATA_INTERNAL) {
            shadnet::SetRoomDataInternalRequest req;
            if (!protoBytes.empty() && req.ParseFromString(protoBytes)) {
                {
                    auto cache = NpHandler::GetInstance().LockMatching2Cache(ctx->ctx_id);
                    auto rIt =
                        cache->rooms.find(static_cast<OrbisNpMatching2RoomId>(req.room_id()));
                    if (rIt != cache->rooms.end()) {
                        RoomCache& rc = rIt->second;
                        rc.flags = (rc.flags & ~req.flag_filter()) |
                                   (req.flag_attr() & req.flag_filter());
                        if (req.has_passwd_mask()) {
                            rc.passwd_slot_mask = req.passwd_slot_mask();
                        }
                        for (const auto& a : req.bin_attrs()) {
                            rc.bin_buffers.emplace_back(a.data().begin(), a.data().end());
                            auto& buf = rc.bin_buffers.back();
                            OrbisNpMatching2RoomBinAttrInternal upd{};
                            upd.binAttr.id =
                                static_cast<OrbisNpMatching2AttributeId>(a.attr_id());
                            upd.binAttr.data = buf.empty() ? nullptr : buf.data();
                            upd.binAttr.dataSize = buf.size();
                            upd.lastUpdate.tick = 1500;
                            upd.memberId = ctx->my_member_id;
                            bool replaced = false;
                            for (auto& ex : rc.bin_attrs_internal) {
                                if (ex.binAttr.id == upd.binAttr.id) {
                                    ex = upd;
                                    replaced = true;
                                    break;
                                }
                            }
                            if (!replaced) {
                                rc.bin_attrs_internal.push_back(upd);
                            }
                        }
                    }
                }
                std::vector<u8> pkt = {'J', 'E', 'O', 'H',
                                       static_cast<u8>(SteamMmMsgType::RoomDataIntUpdate)};
                append_u64(pkt, req.room_id());
                append_u16(pkt, ctx->my_member_id);
                append_u32(pkt, static_cast<u32>(protoBytes.size()));
                pkt.insert(pkt.end(), protoBytes.begin(), protoBytes.end());
                Libraries::Network::SteamworksHLE::Instance().SendLobbyChatMsg(pkt.data(),
                                                                               pkt.size());
            }
        } else if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_MEMBER_DATA_INTERNAL) {
            shadnet::SetRoomMemberDataInternalRequest req;
            if (!protoBytes.empty() && req.ParseFromString(protoBytes)) {
                {
                    auto cache = NpHandler::GetInstance().LockMatching2Cache(ctx->ctx_id);
                    auto rIt =
                        cache->rooms.find(static_cast<OrbisNpMatching2RoomId>(req.room_id()));
                    if (rIt != cache->rooms.end()) {
                        const auto mid =
                            req.member_id() != 0
                                ? static_cast<OrbisNpMatching2RoomMemberId>(req.member_id())
                                : ctx->my_member_id;
                        auto mIt = rIt->second.members.find(mid);
                        if (mIt != rIt->second.members.end()) {
                            MemberCache& member = mIt->second;
                            member.team_id = static_cast<OrbisNpMatching2TeamId>(req.team_id());
                            member.flag_attr = (member.flag_attr & ~req.flag_filter()) |
                                               (req.flag_attr() & req.flag_filter());
                            for (const auto& a : req.bin_attrs()) {
                                MemberBinCache& bin = member.bins[a.attr_id()];
                                bin.id = static_cast<OrbisNpMatching2AttributeId>(a.attr_id());
                                bin.update_date = 1500;
                                bin.data.assign(a.data().begin(), a.data().end());
                            }
                        }
                    }
                }
                std::vector<u8> pkt = {'J', 'E', 'O', 'H',
                                       static_cast<u8>(SteamMmMsgType::MemberDataIntUpdate)};
                append_u64(pkt, req.room_id());
                append_u16(pkt, ctx->my_member_id);
                append_u32(pkt, static_cast<u32>(protoBytes.size()));
                pkt.insert(pkt.end(), protoBytes.begin(), protoBytes.end());
                Libraries::Network::SteamworksHLE::Instance().SendLobbyChatMsg(pkt.data(),
                                                                               pkt.size());
            }
        } else if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_DATA_EXTERNAL) {
            shadnet::SetRoomDataExternalRequest req;
            if (!protoBytes.empty() && req.ParseFromString(protoBytes)) {
                {
                    std::lock_guard lk(g_steam_mm.mutex);
                    if (g_steam_mm.cached_room_ext.rooms_size() > 0) {
                        auto* er = g_steam_mm.cached_room_ext.mutable_rooms(0);
                        if (req.search_int_attrs_size() > 0) {
                            er->clear_external_search_int_attrs();
                            for (const auto& a : req.search_int_attrs()) {
                                *er->add_external_search_int_attrs() = a;
                            }
                        }
                        if (req.search_bin_attrs_size() > 0) {
                            er->clear_external_search_bin_attrs();
                            for (const auto& a : req.search_bin_attrs()) {
                                *er->add_external_search_bin_attrs() = a;
                            }
                        }
                        if (req.ext_bin_attrs_size() > 0) {
                            er->clear_external_bin_attrs();
                            for (const auto& a : req.ext_bin_attrs()) {
                                *er->add_external_bin_attrs() = a;
                            }
                        }
                        g_steam_mm.discovered_rooms_ext[er->room_id()] = *er;
                    }
                }
                publish_room_ext_to_steam();
            }
        } else if (req_event == ORBIS_NP_MATCHING2_REQUEST_EVENT_LEAVE_ROOM) {
            shadnet::LeaveRoomRequest req;
            if (!protoBytes.empty()) {
                (void)req.ParseFromString(protoBytes);
            }
            const OrbisNpMatching2RoomId leave_rid =
                req.room_id() != 0 ? static_cast<OrbisNpMatching2RoomId>(req.room_id())
                                   : (ctx->room_id != 0 ? ctx->room_id : 1);
            QueueMatching2DeadForRoomPeers(
                *ctx, leave_rid, ORBIS_NP_MATCHING2_SIGNALING_ERROR_TERMINATED_BY_MYSELF);
            {
                std::lock_guard lk(g_steam_mm.mutex);
                g_steam_mm.has_pending_join = false;
                ++g_steam_mm.pending_join_token;
                g_steam_mm.steam_to_member.clear();
                g_steam_mm.member_to_steam.clear();
                g_steam_mm.cached_room_ext.Clear();
            }
            Libraries::Network::SteamworksHLE::Instance().LeaveLobby();
            shadnet::LeaveRoomReply reply;
            reply.set_room_id(leave_rid);
            request_payload_owner = std::make_shared<CallbackPayload>();
            request_data = BuildLeaveRoomPayload(*ctx, *request_payload_owner, reply);
        }

        PendingEvent ev{};
        ev.type = PendingEvent::REQUEST_CB;
        ev.ctx_id = ctx_id;
        ev.context_owner = ctx;
        ev.fire_at = std::chrono::steady_clock::now();
        ev.req_id = req_id;
        ev.req_event = req_event;
        ev.error_code = error_code;
        ev.request_cb = request_cb.callback;
        ev.request_cb_arg = request_cb.arg;
        ev.request_data = request_data;
        ev.payload_owner = std::move(request_payload_owner);
        ScheduleEvent(std::move(ev));
        return ORBIS_OK;
    }


    LOG_INFO(Lib_NpMatching2,
             "ctx={} reqId={} event={:#x} cmd={} aVariant={} callback={:#x} "
             "arg={}",
             ctx_id, req_id, static_cast<u16>(req_event), static_cast<u16>(cmd), a_variant,
             reinterpret_cast<std::uintptr_t>(request_cb.callback), fmt::ptr(request_cb.arg));

    const u64 pkt_id = client->SubmitRequest(static_cast<ShadNet::CommandType>(cmd), payload);
    {
        std::lock_guard lock(g_mm.pending_mutex);
        g_mm.pending[pkt_id] = {ctx_id,        req_id, req_event, a_variant, request_cb.callback,
                                request_cb.arg};
    }
    LOG_DEBUG(Lib_NpMatching2, "submit cmd={} pkt_id={} ctx={} reqId={}", static_cast<u16>(cmd),
              pkt_id, ctx_id, req_id);
    return ORBIS_OK;
}

s32 MmCreateJoinRoom(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                     const OrbisNpMatching2CreateJoinRoomRequest& request) {
    shadnet::CreateRoomRequest req;
    req.set_req_id(req_id);
    req.set_max_slots(request.maxSlot);
    req.set_team_id(request.teamId);
    req.set_world_id(request.worldId);
    req.set_lobby_id(static_cast<u32>(request.lobbyId));
    req.set_flags(request.flags);
    req.set_group_config_count(static_cast<u32>(request.groupConfigs));
    req.set_allowed_user_count(static_cast<u32>(request.allowedUsers));
    req.set_blocked_user_count(static_cast<u32>(request.blockedUsers));
    req.set_internal_bin_attr_count(static_cast<u32>(request.internalBinAttrs));
    LOG_INFO(Lib_NpMatching2,
             "ctx={} reqId={} maxSlot={} world={} lobby={} flags={:#x} "
             "internalBin={} searchInt={} searchBin={} extBin={} memberBin={}",
             ctx_id, req_id, request.maxSlot, request.worldId, request.lobbyId, request.flags,
             request.internalBinAttrs, request.externalSearchIntAttrs,
             request.externalSearchBinAttrs, request.externalBinAttrs,
             request.memberInternalBinAttrs);
    AppendCreateJoinRoomCommon(req, request.roomPasswd, request.passwdSlotMask, request.groupConfig,
                               request.groupConfigs, request.joinGroupLabel);
    req.set_user_id_kind(shadnet::MATCHING_USER_ID_ONLINE_ID);
    if (request.allowedUser) {
        for (u64 i = 0; i < request.allowedUsers; ++i) {
            req.add_allowed_online_ids(OnlineIdToString(request.allowedUser[i]));
        }
    }
    if (request.blockedUser) {
        for (u64 i = 0; i < request.blockedUsers; ++i) {
            req.add_blocked_online_ids(OnlineIdToString(request.blockedUser[i]));
        }
    }
    for (u64 i = 0; i < request.internalBinAttrs; ++i) {
        LogBinAttr("  createInternalBin", i, request.internalBinAttr[i]);
        AppendCreateRoomBinAttrById(req, request.internalBinAttr[i], "internalBinAttr");
    }
    for (u64 i = 0; i < request.externalSearchIntAttrs; ++i) {
        LogIntAttr("  createExternalSearchInt", i, request.externalSearchIntAttr[i]);
        AppendIntAttr(req.add_external_search_int_attrs(), request.externalSearchIntAttr[i]);
    }
    for (u64 i = 0; i < request.externalSearchBinAttrs; ++i) {
        LogBinAttr("  createExternalSearchBin", i, request.externalSearchBinAttr[i]);
        AppendCreateRoomBinAttrById(req, request.externalSearchBinAttr[i], "externalSearchBinAttr");
    }
    for (u64 i = 0; i < request.externalBinAttrs; ++i) {
        LogBinAttr("  createExternalBin", i, request.externalBinAttr[i]);
        AppendCreateRoomBinAttrById(req, request.externalBinAttr[i], "externalBinAttr");
    }
    for (u64 i = 0; i < request.memberInternalBinAttrs; ++i) {
        LogBinAttr("  createMemberInternalBin", i, request.memberInternalBinAttr[i]);
        AppendBinAttr(req.add_member_bin_attrs(), request.memberInternalBinAttr[i]);
    }
    req.set_join_group_label_present(request.joinGroupLabel != nullptr);
    req.set_room_password_present(request.roomPasswd != nullptr);
    if (request.signalingParam) {
        req.set_sig_type(request.signalingParam->type);
        req.set_sig_flag(request.signalingParam->flag);
        req.set_sig_main_member(request.signalingParam->memberId);
    }
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM,
                           MmCommand::CreateRoom, MakeProtoPayload(req));
}

s32 MmCreateJoinRoomA(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                      const OrbisNpMatching2CreateJoinRoomRequestA& request) {
    shadnet::CreateRoomRequest req;
    req.set_req_id(req_id);
    req.set_max_slots(request.maxSlot);
    req.set_team_id(request.teamId);
    req.set_world_id(request.worldId);
    req.set_lobby_id(static_cast<u32>(request.lobbyId));
    req.set_flags(request.flags);
    req.set_group_config_count(static_cast<u32>(request.groupConfigs));
    req.set_allowed_user_count(static_cast<u32>(request.allowedUsers));
    req.set_blocked_user_count(static_cast<u32>(request.blockedUsers));
    req.set_internal_bin_attr_count(static_cast<u32>(request.internalBinAttrs));
    LOG_INFO(Lib_NpMatching2,
             "ctx={} reqId={} maxSlot={} world={} lobby={} flags={:#x} "
             "internalBin={} searchInt={} searchBin={} extBin={} memberBin={}",
             ctx_id, req_id, request.maxSlot, request.worldId, request.lobbyId, request.flags,
             request.internalBinAttrs, request.externalSearchIntAttrs,
             request.externalSearchBinAttrs, request.externalBinAttrs,
             request.memberInternalBinAttrs);
    AppendCreateJoinRoomCommon(req, request.roomPasswd, request.passwdSlotMask, request.groupConfig,
                               request.groupConfigs, request.joinGroupLabel);
    req.set_user_id_kind(shadnet::MATCHING_USER_ID_ACCOUNT_ID);
    if (request.allowedUser) {
        for (u64 i = 0; i < request.allowedUsers; ++i) {
            req.add_allowed_account_ids(request.allowedUser[i]);
        }
    }
    if (request.blockedUser) {
        for (u64 i = 0; i < request.blockedUsers; ++i) {
            req.add_blocked_account_ids(request.blockedUser[i]);
        }
    }
    for (u64 i = 0; i < request.internalBinAttrs; ++i) {
        LogBinAttr("  createInternalBinA", i, request.internalBinAttr[i]);
        AppendCreateRoomBinAttrById(req, request.internalBinAttr[i], "internalBinAttrA");
    }
    for (u64 i = 0; i < request.externalSearchIntAttrs; ++i) {
        LogIntAttr("  createExternalSearchIntA", i, request.externalSearchIntAttr[i]);
        AppendIntAttr(req.add_external_search_int_attrs(), request.externalSearchIntAttr[i]);
    }
    for (u64 i = 0; i < request.externalSearchBinAttrs; ++i) {
        LogBinAttr("  createExternalSearchBinA", i, request.externalSearchBinAttr[i]);
        AppendCreateRoomBinAttrById(req, request.externalSearchBinAttr[i],
                                    "externalSearchBinAttrA");
    }
    for (u64 i = 0; i < request.externalBinAttrs; ++i) {
        LogBinAttr("  createExternalBinA", i, request.externalBinAttr[i]);
        AppendCreateRoomBinAttrById(req, request.externalBinAttr[i], "externalBinAttrA");
    }
    for (u64 i = 0; i < request.memberInternalBinAttrs; ++i) {
        LogBinAttr("  createMemberInternalBinA", i, request.memberInternalBinAttr[i]);
        AppendBinAttr(req.add_member_bin_attrs(), request.memberInternalBinAttr[i]);
    }
    req.set_join_group_label_present(request.joinGroupLabel != nullptr);
    req.set_room_password_present(request.roomPasswd != nullptr);
    if (request.signalingParam) {
        req.set_sig_type(request.signalingParam->type);
        req.set_sig_flag(request.signalingParam->flag);
        req.set_sig_main_member(request.signalingParam->memberId);
    }
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A,
                           MmCommand::CreateRoom, MakeProtoPayload(req), true);
}

s32 MmJoinRoom(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
               const OrbisNpMatching2JoinRoomRequest& request) {
    shadnet::JoinRoomRequest req;
    req.set_room_id(request.roomId);
    req.set_req_id(req_id);
    req.set_team_id(request.teamId);
    req.set_join_flags(request.flags);
    req.set_blocked_user_count(static_cast<u32>(request.blockedUsers));
    req.set_user_id_kind(shadnet::MATCHING_USER_ID_ONLINE_ID);
    if (request.blockedUser) {
        for (u64 i = 0; i < request.blockedUsers; ++i) {
            req.add_blocked_online_ids(OnlineIdToString(request.blockedUser[i]));
        }
    }
    for (u64 i = 0; i < request.roomMemberBinInternalAttrNum; ++i) {
        AppendBinAttr(req.add_member_bin_attrs(), request.roomMemberBinInternalAttr[i]);
    }
    req.set_room_password_present(request.roomPasswd != nullptr);
    req.set_join_group_label_present(request.joinGroupLabel != nullptr);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM,
                           MmCommand::JoinRoom, MakeProtoPayload(req));
}

s32 MmJoinRoomA(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                const OrbisNpMatching2JoinRoomRequestA& request) {
    shadnet::JoinRoomRequest req;
    req.set_room_id(request.roomId);
    req.set_req_id(req_id);
    req.set_team_id(request.teamId);
    req.set_join_flags(request.flags);
    req.set_blocked_user_count(static_cast<u32>(request.blockedUsers));
    req.set_user_id_kind(shadnet::MATCHING_USER_ID_ACCOUNT_ID);
    if (request.blockedUser) {
        for (u64 i = 0; i < request.blockedUsers; ++i) {
            req.add_blocked_account_ids(request.blockedUser[i]);
        }
    }
    for (u64 i = 0; i < request.roomMemberBinInternalAttrNum; ++i) {
        AppendBinAttr(req.add_member_bin_attrs(), request.roomMemberBinInternalAttr[i]);
    }
    req.set_room_password_present(request.roomPasswd != nullptr);
    req.set_join_group_label_present(request.joinGroupLabel != nullptr);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_JOIN_ROOM_A,
                           MmCommand::JoinRoom, MakeProtoPayload(req), true);
}

s32 MmLeaveRoom(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                const OrbisNpMatching2LeaveRoomRequest& request) {
    shadnet::LeaveRoomRequest req;
    req.set_room_id(request.roomId);
    req.set_req_id(req_id);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_LEAVE_ROOM,
                           MmCommand::LeaveRoom, MakeProtoPayload(req));
}

s32 MmGetWorldInfoList(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                       const OrbisNpMatching2GetWorldInfoListRequest& request) {
    shadnet::GetWorldInfoListRequest req;
    req.set_server_id(request.serverId);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_WORLD_INFO_LIST,
                           MmCommand::GetWorldInfoList, MakeProtoPayload(req));
}

s32 MmSearchRoom(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                 const OrbisNpMatching2SearchRoomRequest& request, bool a_variant) {
    shadnet::SearchRoomRequest req;
    req.set_world_id(request.worldId);
    req.set_lobby_id(request.lobbyId);
    req.set_range_filter_start(request.rangeFilter.start);
    req.set_range_filter_max(request.rangeFilter.max);
    req.set_flag_filter(request.flags1);
    req.set_flag_attr(request.flags2);
    LOG_DEBUG(Lib_NpMatching2,
              "search world={} lobby={} range={}+{} flags={:#x}/{:#x} intN={} binN={} attrN={}",
              request.worldId, request.lobbyId, request.rangeFilter.start, request.rangeFilter.max,
              request.flags1, request.flags2, request.intFilters, request.binFilters,
              request.attrs);
    for (u64 i = 0; i < request.intFilters; ++i) {
        const auto& f = request.intFilter[i];
        LOG_DEBUG(Lib_NpMatching2, "  intFilter[{}] op={} id={:#x} num={}", i, f.searchOperator,
                  f.attr.id, f.attr.num);
        auto* dst = req.add_int_filters();
        dst->set_op(f.searchOperator);
        dst->set_attr_id(f.attr.id);
        dst->set_attr_value(f.attr.num);
    }
    for (u64 i = 0; i < request.binFilters; ++i) {
        const auto& f = request.binFilter[i];
        auto* dst = req.add_bin_filters();
        dst->set_op(f.searchOperator);
        dst->set_attr_id(f.attr.id);
        if (f.attr.data && f.attr.dataSize > 0) {
            dst->set_data(f.attr.data, f.attr.dataSize);
        }
    }
    for (u64 i = 0; i < request.attrs; ++i) {
        req.add_attr_ids(request.attr[i]);
    }
    return MmSubmitRequest(ctx_id, req_id,
                           a_variant ? ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM_A
                                     : ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM,
                           MmCommand::SearchRoom, MakeProtoPayload(req), a_variant);
}

s32 MmGetRoomDataExternalList(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                              const OrbisNpMatching2GetRoomDataExternalListRequest& request,
                              bool a_variant) {
    shadnet::GetRoomDataExternalListRequest req;
    for (u64 i = 0; i < request.roomIdNum; ++i) {
        req.add_room_ids(request.roomId[i]);
    }
    for (u64 i = 0; i < request.attrIdNum; ++i) {
        req.add_attr_ids(request.attrId[i]);
    }
    LOG_INFO(Lib_NpMatching2, "getRoomDataExternalList roomN={} attrN={}", request.roomIdNum,
             request.attrIdNum);
    for (u64 i = 0; i < request.roomIdNum; ++i) {
        LOG_INFO(Lib_NpMatching2, "  getRoomDataExternalList roomId[{}]={}", i, request.roomId[i]);
    }
    for (u64 i = 0; i < request.attrIdNum; ++i) {
        LOG_INFO(Lib_NpMatching2, "  getRoomDataExternalList attrId[{}]={:#x}", i,
                 request.attrId[i]);
    }
    return MmSubmitRequest(ctx_id, req_id,
                           a_variant
                               ? ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST_A
                               : ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST,
                           MmCommand::GetRoomDataExternalList, MakeProtoPayload(req), a_variant);
}

s32 MmGetRoomMemberDataExternalList(
    OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
    const OrbisNpMatching2GetRoomMemberDataExternalListRequest& request, bool a_variant) {
    shadnet::GetRoomMemberDataExternalListRequest req;
    req.set_room_id(request.roomId);
    LOG_DEBUG(Lib_NpMatching2, "getRoomMemberDataExternalList room={}", request.roomId);
    return MmSubmitRequest(
        ctx_id, req_id,
        a_variant ? ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_MEMBER_DATA_EXTERNAL_LIST_A
                  : ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_ROOM_MEMBER_DATA_EXTERNAL_LIST,
        MmCommand::GetRoomMemberDataExternalList, MakeProtoPayload(req), a_variant);
}

s32 MmGetUserInfoList(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                      const OrbisNpMatching2GetUserInfoListRequest& request, bool a_variant) {
    shadnet::GetUserInfoListRequest req;
    for (u64 i = 0; i < request.npIdNum; ++i) {
        req.add_npids(request.npId[i].handle.data);
    }
    for (u64 i = 0; i < request.attrIdNum; ++i) {
        req.add_attr_ids(request.attrId[i]);
    }
    req.set_option(request.option);
    LOG_DEBUG(Lib_NpMatching2, "getUserInfoList npN={} attrN={}", request.npIdNum,
              request.attrIdNum);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_USER_INFO_LIST,
                           MmCommand::GetUserInfoList, MakeProtoPayload(req), a_variant);
}

s32 MmSetUserInfo(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                  const OrbisNpMatching2SetUserInfoRequest& request) {
    shadnet::SetUserInfoRequest req;
    req.set_server_id(request.serverId);
    for (u64 i = 0; request.userBinAttr && i < request.userBinAttrs; ++i) {
        AppendBinAttr(req.add_user_bin_attrs(), request.userBinAttr[i]);
    }
    LOG_DEBUG(Lib_NpMatching2, "setUserInfo server={} binAttrs={}", request.serverId,
              request.userBinAttrs);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_USER_INFO,
                           MmCommand::SetUserInfo, MakeProtoPayload(req));
}

s32 MmSendRoomMessage(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                      const OrbisNpMatching2SendRoomMessageRequest& request) {
    shadnet::SendRoomMessageRequest req;
    req.set_room_id(request.roomId);
    req.set_cast_type(request.castType);
    req.set_option(request.option);

    if (request.castType == ORBIS_NP_MATCHING2_CASTTYPE_UNICAST) {
        req.add_dst_member_ids(request.dst.unicastTarget);
    } else if (request.castType == ORBIS_NP_MATCHING2_CASTTYPE_MULTICAST &&
               request.dst.multicastTarget.memberId) {
        for (u64 i = 0; i < request.dst.multicastTarget.memberIdNum; ++i) {
            req.add_dst_member_ids(request.dst.multicastTarget.memberId[i]);
        }
    }

    if (request.msg && request.msgLen > 0) {
        req.set_msg(request.msg, request.msgLen);
    }

    LOG_DEBUG(Lib_NpMatching2, "sendRoomMessage room={} cast={} dstN={} bytes={}", request.roomId,
              request.castType, req.dst_member_ids_size(), request.msgLen);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_SEND_ROOM_MESSAGE,
                           MmCommand::SendRoomMessage, MakeProtoPayload(req));
}

s32 MmSetRoomDataInternal(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                          const OrbisNpMatching2SetRoomDataInternalRequest& request) {
    shadnet::SetRoomDataInternalRequest req;
    req.set_req_id(req_id);
    req.set_room_id(request.roomId);
    req.set_flag_filter(request.flagFilter);
    req.set_flag_attr(request.flagAttr);
    LOG_INFO(Lib_NpMatching2,
             "ctx={} reqId={} room={} flags={:#x}/{:#x} binAttrs={} "
             "passwdMask={}",
             ctx_id, req_id, request.roomId, request.flagFilter, request.flagAttr,
             request.roomBinAttrInternalNum, fmt::ptr(request.passwordSlotMask));
    for (u64 i = 0; i < request.roomBinAttrInternalNum; ++i) {
        LogBinAttr("  internalBin", i, request.roomBinAttrInternal[i]);
        AppendBinAttr(req.add_bin_attrs(), request.roomBinAttrInternal[i]);
    }
    if (request.passwordSlotMask) {
        req.set_has_passwd_mask(true);
        req.set_passwd_slot_mask(*request.passwordSlotMask);
    }
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_DATA_INTERNAL,
                           MmCommand::SetRoomDataInternal, MakeProtoPayload(req));
}

s32 MmSetRoomMemberDataInternal(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                                const OrbisNpMatching2SetRoomMemberDataInternalRequest& request) {
    shadnet::SetRoomMemberDataInternalRequest req;
    req.set_req_id(req_id);
    req.set_room_id(request.roomId);
    req.set_member_id(request.memberId);
    req.set_team_id(request.teamId);
    req.set_flag_filter(request.flagFilter);
    req.set_flag_attr(request.flagAttr);
    LOG_INFO(Lib_NpMatching2,
             "ctx={} reqId={} room={} member={} team={} "
             "flags={:#x}/{:#x} binAttrs={}",
             ctx_id, req_id, request.roomId, request.memberId, request.teamId, request.flagFilter,
             request.flagAttr, request.roomMemberBinAttrInternalNum);
    for (u64 i = 0; i < request.roomMemberBinAttrInternalNum; ++i) {
        LogBinAttr("  memberInternalBin", i, request.roomMemberBinAttrInternal[i]);
        AppendBinAttr(req.add_bin_attrs(), request.roomMemberBinAttrInternal[i]);
    }
    return MmSubmitRequest(ctx_id, req_id,
                           ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_MEMBER_DATA_INTERNAL,
                           MmCommand::SetRoomMemberDataInternal, MakeProtoPayload(req));
}

s32 MmSetRoomDataExternal(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                          const OrbisNpMatching2SetRoomDataExternalRequest& request) {
    shadnet::SetRoomDataExternalRequest req;
    req.set_req_id(req_id);
    req.set_room_id(request.roomId);
    LOG_INFO(Lib_NpMatching2,
             "ctx={} reqId={} room={} searchInt={} searchBin={} "
             "extBin={}",
             ctx_id, req_id, request.roomId, request.roomSearchableIntAttrExternalNum,
             request.roomSearchableBinAttrExternalNum, request.roomBinAttrExternalNum);
    for (u64 i = 0; i < request.roomSearchableIntAttrExternalNum; ++i) {
        LogIntAttr("  externalSearchInt", i, request.roomSearchableIntAttrExternal[i]);
        AppendIntAttr(req.add_search_int_attrs(), request.roomSearchableIntAttrExternal[i]);
    }
    for (u64 i = 0; i < request.roomSearchableBinAttrExternalNum; ++i) {
        LogBinAttr("  externalSearchBin", i, request.roomSearchableBinAttrExternal[i]);
        AppendBinAttr(req.add_search_bin_attrs(), request.roomSearchableBinAttrExternal[i]);
    }
    for (u64 i = 0; i < request.roomBinAttrExternalNum; ++i) {
        LogBinAttr("  externalBin", i, request.roomBinAttrExternal[i]);
        AppendBinAttr(req.add_ext_bin_attrs(), request.roomBinAttrExternal[i]);
    }
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_DATA_EXTERNAL,
                           MmCommand::SetRoomDataExternal, MakeProtoPayload(req));
}

s32 MmKickoutRoomMember(OrbisNpMatching2ContextId ctx_id, OrbisNpMatching2RequestId req_id,
                        const OrbisNpMatching2KickoutRoomMemberRequest& request) {
    shadnet::KickoutRoomMemberRequest req;
    req.set_req_id(req_id);
    req.set_room_id(request.roomId);
    req.set_target_member_id(request.memberId);
    req.set_block_kick_flag(request.blockKickFlag);
    return MmSubmitRequest(ctx_id, req_id, ORBIS_NP_MATCHING2_REQUEST_EVENT_KICKOUT_ROOM_MEMBER,
                           MmCommand::KickoutRoomMember, MakeProtoPayload(req));
}

u32 GetMmServerAddr() {
    std::lock_guard lock(g_mm.mutex);
    return g_mm.server_addr;
}

u16 GetMmServerUdpPort() {
    std::lock_guard lock(g_mm.mutex);
    return g_mm.server_udp_port;
}

bool RequestSignalingInfos(std::string_view target_online_id, u32* out_addr, u16* out_port) {
    if (!out_addr || !out_port) {
        return false;
    }
    std::shared_ptr<ShadNet::ShadNetClient> client;
    {
        std::lock_guard lock(g_mm.mutex);
        client = g_mm.client;
    }
    if (!client || !client->IsAuthenticated() || IsMatching2BackendDisabled()) {
        auto& steam = Libraries::Network::SteamworksHLE::Instance();
        uint32_t peer_ip_nbo = Libraries::Net::sceNetHtonl(0x7F000001);
        if (steam.IsActive()) {
            const uint32_t by_name = steam.GetPeerIpByName(std::string(target_online_id));
            if (by_name != 0) {
                peer_ip_nbo = by_name;
            } else if (steam.HasActivePeer()) {
                peer_ip_nbo = steam.GetActivePeerIp();
            }
        }
        *out_addr = peer_ip_nbo;
        *out_port = Libraries::Net::sceNetHtons(3658);
        return true;
    }
    // Room events and replies are handled on the reader thread, which is the one that would
    // read this reply. Waiting there always times out, so leave it to the handshake thread.
    if (ShadNet::ShadNetClient::OnReaderThread()) {
        LOG_DEBUG(Lib_NpMatching2, "'{}': deferred to the handshake thread", target_online_id);
        return false;
    }

    shadnet::RequestSignalingInfosRequest req;
    req.set_target_npid(std::string(target_online_id));
    const u64 pkt_id =
        client->SubmitRequest(ShadNet::CommandType::RequestSignalingInfos, MakeProtoPayload(req));

    std::pair<ShadNet::ErrorType, std::vector<u8>> reply;
    {
        std::unique_lock lock(g_mm.sig_mutex);
        if (!g_mm.sig_cv.wait_for(lock, std::chrono::seconds(5),
                                  [&] { return g_mm.sig_replies.count(pkt_id) > 0; })) {
            LOG_WARNING(Lib_NpMatching2, "timed out for '{}'", target_online_id);
            return false;
        }
        reply = std::move(g_mm.sig_replies[pkt_id]);
        g_mm.sig_replies.erase(pkt_id);
    }
    if (reply.first != ShadNet::ErrorType::NoError) {
        return false;
    }

    shadnet::RequestSignalingInfosReply rep;
    const std::string proto = ExtractProtoBytes(reply.second);
    if (proto.empty() || !rep.ParseFromString(proto)) {
        return false;
    }
    const std::string addr_str = rep.target_ip();
    const u16 port_host = static_cast<u16>(rep.target_port());
    if (addr_str.empty() || port_host == 0) {
        return false;
    }

    u32 addr_nbo = 0;
    if (Libraries::Net::sceNetInetPton(Net::ORBIS_NET_AF_INET, addr_str.c_str(), &addr_nbo) <= 0) {
        return false;
    }
    *out_addr = addr_nbo;
    *out_port = Libraries::Net::sceNetHtons(port_host);
    LOG_INFO(Lib_NpMatching2, "received peer='{}' ip={} port={} addr_nbo={:#x} port_nbo={:#x}",
             target_online_id, addr_str, port_host, addr_nbo, *out_port);
    return true;
}

} // namespace Libraries::Np::NpMatching2
