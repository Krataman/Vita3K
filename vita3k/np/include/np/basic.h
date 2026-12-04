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

#pragma once

// NP Basic: friends, their online state and the game they are in (presence), from RPCN. Games get these
// through the handlers they give to sceNpBasicRegisterHandler, called from sceNpBasicCheckCallback.

#include <rpcn/client.h>

#include <array>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace np::basic {

// Values passed to the games' handlers (as in the console's SDK)
enum FriendListEvent : int32_t {
    FRIEND_LIST_SYNC = 1,
    FRIEND_LIST_SYNC_DONE = 2,
    FRIEND_LIST_ADDED = 3,
    FRIEND_LIST_DELETED = 4,
};

enum OnlineStatus : int32_t {
    ONLINE_STATUS_UNKNOWN = 0,
    ONLINE_STATUS_OFFLINE = 1,
    ONLINE_STATUS_STANDBY = 2,
    ONLINE_STATUS_ONLINE_OUT_OF_CONTEXT = 3, // online, in another game or none
    ONLINE_STATUS_ONLINE_IN_CONTEXT = 4, // online in a game with the same communication id
};

using ComId = std::array<uint8_t, 12>;

// Subject that marks an RPCN message as an NpBasic in-game data message between Vita3K instances
constexpr const char *IN_GAME_DATA_SUBJECT = "vita3k:in-game-data";

struct Event {
    enum Kind {
        FriendList,
        OnlineStatus,
        GamePresence,
        InGameData,
    } kind;
    std::string npid;
    int32_t value = 0; // FriendListEvent or OnlineStatus
    rpcn::Presence presence;
    rpcn::Bytes data; // InGameData
};

struct FriendSnapshot {
    std::string npid;
    bool online = false;
    rpcn::Presence presence;
};

class Friends {
public:
    // Current list for the emulator's own UI
    std::vector<FriendSnapshot> list();
    // Friends from the RPCN login reply
    void set_friends(const std::vector<rpcn::FriendInfo> &friends);
    // RPCN friend notifications; returns false for other notification types
    bool on_notification(rpcn::NotificationType type, const rpcn::Bytes &data);

    // The game registered its handlers: it gets the whole list once, then changes as they happen
    void start_events(const ComId &com_id);
    void stop_events();
    std::vector<Event> take_events();

    int32_t online_status(const std::string &npid);
    ComId current_com_id();
    bool presence(const std::string &npid, rpcn::Presence &out);

private:
    struct Friend {
        bool online = false;
        rpcn::Presence presence;
    };

    std::mutex mutex;
    std::map<std::string, Friend> friends;
    std::vector<Event> events;
    bool sending = false;
    ComId com_id{};

    int32_t status_of(const Friend &f) const;
    bool in_game(const Friend &f) const;
    void queue_friend(const std::string &npid, const Friend &f, int32_t list_event);
};

// "NPWR02031" + num 0 -> "NPWR02031_00", the form RPCN uses
ComId com_id_from_guest(const char *data, uint8_t num);

} // namespace np::basic
