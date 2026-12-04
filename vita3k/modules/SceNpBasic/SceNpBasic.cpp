// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include <module/module.h>

#include <kernel/state.h>
#include <mem/functions.h>
#include <np/basic.h>
#include <np/common.h>
#include <np/functions.h>
#include <np/state.h>
#include <util/log.h>

#include <algorithm>
#include <cstring>

enum SceNpBasicError : uint32_t {
    SCE_NP_BASIC_ERROR_INVALID_ARGUMENT = 0x80551d02,
    SCE_NP_BASIC_ERROR_NOT_REGISTERED = 0x80551d08, // value not confirmed
};

// Layouts as LittleBigPlanet PS Vita (SDK 0x01800071) passes and reads them. In that SDK the online status
// and game presence handlers take no event type, unlike older ones.
struct SceNpBasicEventHandlers {
    SceUInt32 sdkVersion;
    Address friendListEventHandler;
    Address friendOnlineStatusEventHandler;
    Address blockListEventHandler;
    Address friendGamePresenceEventHandler;
    Address inGameDataMessageEventHandler;
    Address friendContextEventHandler; // NULL in LittleBigPlanet, signature not known
};

struct SceNpCommunicationId {
    char data[9];
    char term;
    SceUChar8 num;
    char dummy;
};
static_assert(sizeof(SceNpCommunicationId) == 12);

struct SceNpBasicInGamePresence {
    SceUInt32 sdkVersion;
    SceInt32 type; // 0 none, 1 default, 2 joinable
    char status[192];
    SceUChar8 data[128];
    SceUInt32 dataSize;
};
static_assert(sizeof(SceNpBasicInGamePresence) == 332);

struct SceNpBasicGamePresence {
    SceUInt32 size;
    char title[128];
    SceNpBasicInGamePresence inGamePresence;
};
static_assert(sizeof(SceNpBasicGamePresence) == 0x1D0);

struct SceNpBasicInGameDataMessage {
    SceUChar8 data[128];
    SceUInt32 dataSize;
};
static_assert(sizeof(SceNpBasicInGameDataMessage) == 132);

static std::shared_ptr<np::basic::Friends> rpcn_friends(EmuEnvState &emuenv) {
    if (!emuenv.np.rpcn.active)
        return nullptr;
    return emuenv.np.rpcn.friends;
}

static std::string npid_of(const np::SceNpId *id) {
    return std::string(id->handle.data, strnlen(id->handle.data, sizeof(id->handle.data)));
}

static void fill_npid(np::SceNpId *id, const std::string &npid) {
    std::memset(id, 0, sizeof(*id));
    std::memcpy(id->handle.data, npid.data(), std::min(npid.size(), sizeof(id->handle.data)));
}

// RPCN carries no presence type; it travels in the comment field
static void fill_game_presence(SceNpBasicGamePresence *out, const rpcn::Presence &p) {
    std::memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    std::memcpy(out->title, p.title.data(), std::min(p.title.size(), sizeof(out->title) - 1));
    auto &in = out->inGamePresence;
    in.sdkVersion = 0x01800071;
    in.type = p.comment.empty() ? 1 : std::atoi(p.comment.c_str());
    std::memcpy(in.status, p.status.data(), std::min(p.status.size(), sizeof(in.status) - 1));
    in.dataSize = static_cast<SceUInt32>(std::min(p.data.size(), sizeof(in.data)));
    std::memcpy(in.data, p.data.data(), in.dataSize);
}

EXPORT(int, sceNpBasicCheckCallback) {
    const auto friends = rpcn_friends(emuenv);
    auto &h = emuenv.np.basic_handlers;
    if (!friends)
        return UNIMPLEMENTED();
    if (!h.registered)
        return 0;
    const auto events = friends->take_events();
    if (events.empty())
        return 0;
    if (!h.npid_buffer) {
        h.npid_buffer = alloc(emuenv.mem, sizeof(np::SceNpId), "SceNpBasic npid");
        h.presence_buffer = alloc(emuenv.mem, sizeof(SceNpBasicGamePresence), "SceNpBasic presence");
        h.message_buffer = alloc(emuenv.mem, sizeof(SceNpBasicInGameDataMessage), "SceNpBasic message");
    }
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    for (const auto &e : events) {
        fill_npid(Ptr<np::SceNpId>(h.npid_buffer).get(emuenv.mem), e.npid);
        switch (e.kind) {
        case np::basic::Event::FriendList:
            if (h.friend_list)
                thread->call_guest(h.friend_list, { static_cast<uint32_t>(e.value), h.npid_buffer, h.userdata });
            break;
        case np::basic::Event::OnlineStatus:
            if (h.online_status)
                thread->call_guest(h.online_status, { h.npid_buffer, static_cast<uint32_t>(e.value), h.userdata });
            break;
        case np::basic::Event::InGameData: {
            auto *msg = Ptr<SceNpBasicInGameDataMessage>(h.message_buffer).get(emuenv.mem);
            std::memset(msg, 0, sizeof(*msg));
            msg->dataSize = static_cast<SceUInt32>(std::min(e.data.size(), sizeof(msg->data)));
            std::memcpy(msg->data, e.data.data(), msg->dataSize);
            if (h.in_game_data)
                thread->call_guest(h.in_game_data, { h.npid_buffer, h.message_buffer, h.userdata });
            break;
        }
        case np::basic::Event::GamePresence:
            fill_game_presence(Ptr<SceNpBasicGamePresence>(h.presence_buffer).get(emuenv.mem), e.presence);
            if (h.game_presence)
                thread->call_guest(h.game_presence, { h.npid_buffer, h.presence_buffer, h.userdata });
            break;
        }
    }
    return 0;
}

EXPORT(int, sceNpBasicCheckIfPlayerIsBlocked) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicGetBlockListEntries) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicGetBlockListEntryCount, SceUInt32 *count) {
    if (!rpcn_friends(emuenv))
        return UNIMPLEMENTED();
    if (!count)
        return RET_ERROR(SCE_NP_BASIC_ERROR_INVALID_ARGUMENT);
    *count = 0;
    return 0;
}

EXPORT(int, sceNpBasicGetFriendContextState) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicGetFriendListEntries) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicGetFriendListEntryCount, int *nb_friends) {
    if (!nb_friends)
        return RET_ERROR(SCE_NP_BASIC_ERROR_INVALID_ARGUMENT);

    STUBBED("No friends");
    *nb_friends = 0;
    return 0;
}

EXPORT(int, sceNpBasicGetFriendOnlineStatus, const np::SceNpId *friend_id, SceInt32 *status) {
    const auto friends = rpcn_friends(emuenv);
    if (!friends)
        return UNIMPLEMENTED();
    if (!friend_id || !status)
        return RET_ERROR(SCE_NP_BASIC_ERROR_INVALID_ARGUMENT);
    *status = friends->online_status(npid_of(friend_id));
    return 0;
}

EXPORT(int, sceNpBasicGetFriendRequestEntries) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicGetFriendRequestEntryCount) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicGetGameJoiningPresence) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicGetGamePresenceOfFriend, const np::SceNpId *friend_id, SceNpBasicGamePresence *presence) {
    const auto friends = rpcn_friends(emuenv);
    if (!friends)
        return UNIMPLEMENTED();
    if (!friend_id || !presence)
        return RET_ERROR(SCE_NP_BASIC_ERROR_INVALID_ARGUMENT);
    rpcn::Presence p;
    if (!friends->presence(npid_of(friend_id), p))
        p = {};
    fill_game_presence(presence, p);
    return 0;
}

EXPORT(int, sceNpBasicGetPlaySessionLog) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicGetPlaySessionLogSize) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicGetRequestedFriendRequestEntries) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicGetRequestedFriendRequestEntryCount) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicInit) {
    if (!rpcn_friends(emuenv))
        return UNIMPLEMENTED();
    return 0;
}

EXPORT(int, sceNpBasicJoinGameAckResponseSend) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicRecordPlaySessionLog) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicRegisterHandler, const SceNpBasicEventHandlers *handlers, const SceNpCommunicationId *comm_id, Address userdata) {
    const auto friends = rpcn_friends(emuenv);
    if (!friends)
        return UNIMPLEMENTED();
    if (!handlers || !comm_id)
        return RET_ERROR(SCE_NP_BASIC_ERROR_INVALID_ARGUMENT);
    auto &h = emuenv.np.basic_handlers;
    h.registered = true;
    h.friend_list = handlers->friendListEventHandler;
    h.online_status = handlers->friendOnlineStatusEventHandler;
    h.game_presence = handlers->friendGamePresenceEventHandler;
    h.in_game_data = handlers->inGameDataMessageEventHandler;
    h.userdata = userdata;
    const auto id = np::basic::com_id_from_guest(comm_id->data, comm_id->num);
    LOG_INFO("NP Basic: handlers registered for {}", std::string(id.begin(), id.end()));
    friends->start_events(id);
    return 0;
}

EXPORT(int, sceNpBasicRegisterInGameDataMessageHandler) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicRegisterJoinGameAckHandler) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicSendInGameDataMessage, const np::SceNpId *to, const SceNpBasicInGameDataMessage *message) {
    const auto friends = rpcn_friends(emuenv);
    if (!friends)
        return UNIMPLEMENTED();
    if (!to || !message || message->dataSize > sizeof(message->data))
        return RET_ERROR(SCE_NP_BASIC_ERROR_INVALID_ARGUMENT);
    const auto id = friends->current_com_id();
    rpcn::Message m;
    m.com_id.assign(id.begin(), id.end());
    m.subject = np::basic::IN_GAME_DATA_SUBJECT;
    m.data.assign(message->data, message->data + message->dataSize);
    const std::string npid = npid_of(to);
    LOG_INFO("NP Basic: in-game data message to {} ({} bytes)", npid, message->dataSize);
    rpcn_send_message(emuenv.np.rpcn, m, { npid });
    return 0;
}

EXPORT(int, sceNpBasicSetInGamePresence, const SceNpBasicInGamePresence *presence) {
    auto &h = emuenv.np.basic_handlers;
    if (!rpcn_friends(emuenv))
        return UNIMPLEMENTED();
    if (!presence)
        return RET_ERROR(SCE_NP_BASIC_ERROR_INVALID_ARGUMENT);
    if (!h.registered)
        return 0;
    rpcn::Presence p;
    // The communication id the game registered with
    const auto friends = rpcn_friends(emuenv);
    p.com_id = friends->current_com_id();
    p.title = emuenv.current_app_title;
    p.status = std::string(presence->status, strnlen(presence->status, sizeof(presence->status)));
    p.comment = std::to_string(presence->type);
    p.data.assign(presence->data, presence->data + std::min<SceUInt32>(presence->dataSize, sizeof(presence->data)));
    rpcn_set_presence(emuenv.np.rpcn, p);
    return 0;
}

EXPORT(int, sceNpBasicTerm) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicUnregisterHandler) {
    if (const auto friends = rpcn_friends(emuenv))
        friends->stop_events();
    emuenv.np.basic_handlers.registered = false;
    return 0;
}

EXPORT(int, sceNpBasicUnregisterInGameDataMessageHandler) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicUnregisterJoinGameAckHandler) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpBasicUnsetInGamePresence) {
    return UNIMPLEMENTED();
}
