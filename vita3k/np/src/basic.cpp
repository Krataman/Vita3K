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

#include <np/basic.h>

#include <util/log.h>

#include <algorithm>
#include <cstring>
#include <utility>

namespace np::basic {

ComId com_id_from_guest(const char *data, uint8_t num) {
    ComId id{};
    std::memcpy(id.data(), data, 9);
    id[9] = '_';
    id[10] = static_cast<uint8_t>('0' + (num / 10) % 10);
    id[11] = static_cast<uint8_t>('0' + num % 10);
    return id;
}

void Friends::set_friends(const std::vector<rpcn::FriendInfo> &list) {
    const std::lock_guard lock(mutex);
    friends.clear();
    for (const auto &f : list)
        friends[f.npid] = Friend{ f.online, f.presence };
    if (sending) {
        // Signed in after the game registered its handlers
        for (const auto &[npid, f] : friends)
            queue_friend(npid, f, FRIEND_LIST_ADDED);
    }
}

bool Friends::on_notification(rpcn::NotificationType type, const rpcn::Bytes &data) {
    std::string npid;
    bool online = false;
    const std::lock_guard lock(mutex);
    switch (type) {
    case rpcn::NotificationType::FriendNew: {
        if (!rpcn::parse_friend_new(data, npid, online))
            break;
        auto &f = friends[npid];
        f.online = online;
        LOG_INFO("NP Basic: new friend {} ({})", npid, online ? "online" : "offline");
        if (sending)
            queue_friend(npid, f, FRIEND_LIST_ADDED);
        break;
    }
    case rpcn::NotificationType::FriendLost:
        if (!rpcn::parse_friend_npid(data, npid))
            break;
        friends.erase(npid);
        LOG_INFO("NP Basic: {} is no longer a friend", npid);
        if (sending)
            events.push_back(Event{ Event::FriendList, npid, FRIEND_LIST_DELETED, {} });
        break;
    case rpcn::NotificationType::FriendStatus: {
        if (!rpcn::parse_friend_status(data, npid, online))
            break;
        auto &f = friends[npid];
        f.online = online;
        if (!online)
            f.presence = {};
        if (sending)
            events.push_back(Event{ Event::OnlineStatus, npid, status_of(f), {} });
        break;
    }
    case rpcn::NotificationType::FriendPresenceChanged: {
        rpcn::Presence p;
        if (!rpcn::parse_friend_presence(data, npid, p))
            break;
        auto &f = friends[npid];
        const int32_t old_status = status_of(f);
        f.presence = std::move(p);
        if (sending) {
            if (status_of(f) != old_status)
                events.push_back(Event{ Event::OnlineStatus, npid, status_of(f), {} });
            if (in_game(f))
                events.push_back(Event{ Event::GamePresence, npid, 0, f.presence });
        }
        break;
    }
    case rpcn::NotificationType::MessageReceived: {
        rpcn::Message m;
        if (!rpcn::parse_message_received(data, npid, m) || m.subject != IN_GAME_DATA_SUBJECT)
            return false;
        if (sending && m.com_id == std::string(com_id.begin(), com_id.end())) {
            LOG_INFO("NP Basic: in-game data message from {} ({} bytes)", npid, m.data.size());
            events.push_back(Event{ Event::InGameData, npid, 0, {}, std::move(m.data) });
        }
        break;
    }
    case rpcn::NotificationType::FriendQuery:
        if (rpcn::parse_friend_npid(data, npid))
            LOG_INFO("NP Basic: {} sent a friend request", npid);
        break;
    default:
        return false;
    }
    return true;
}

void Friends::start_events(const ComId &id) {
    const std::lock_guard lock(mutex);
    com_id = id;
    sending = true;
    events.clear();
    for (const auto &[npid, f] : friends)
        queue_friend(npid, f, FRIEND_LIST_SYNC);
    events.push_back(Event{ Event::FriendList, {}, FRIEND_LIST_SYNC_DONE, {} });
}

void Friends::stop_events() {
    const std::lock_guard lock(mutex);
    sending = false;
    events.clear();
}

std::vector<Event> Friends::take_events() {
    const std::lock_guard lock(mutex);
    return std::exchange(events, {});
}

int32_t Friends::online_status(const std::string &npid) {
    const std::lock_guard lock(mutex);
    const auto it = friends.find(npid);
    return it == friends.end() ? ONLINE_STATUS_UNKNOWN : status_of(it->second);
}

std::vector<FriendSnapshot> Friends::list() {
    const std::lock_guard lock(mutex);
    std::vector<FriendSnapshot> out;
    for (const auto &[npid, f] : friends)
        out.push_back(FriendSnapshot{ npid, f.online, f.presence });
    return out;
}

ComId Friends::current_com_id() {
    const std::lock_guard lock(mutex);
    return com_id;
}

bool Friends::presence(const std::string &npid, rpcn::Presence &out) {
    const std::lock_guard lock(mutex);
    const auto it = friends.find(npid);
    if (it == friends.end() || !in_game(it->second))
        return false;
    out = it->second.presence;
    return true;
}

bool Friends::in_game(const Friend &f) const {
    return f.online && f.presence.com_id[0] != 0;
}

int32_t Friends::status_of(const Friend &f) const {
    if (!f.online)
        return ONLINE_STATUS_OFFLINE;
    return f.presence.com_id == com_id ? ONLINE_STATUS_ONLINE_IN_CONTEXT : ONLINE_STATUS_ONLINE_OUT_OF_CONTEXT;
}

void Friends::queue_friend(const std::string &npid, const Friend &f, int32_t list_event) {
    events.push_back(Event{ Event::FriendList, npid, list_event, {} });
    events.push_back(Event{ Event::OnlineStatus, npid, status_of(f), {} });
    if (in_game(f))
        events.push_back(Event{ Event::GamePresence, npid, 0, f.presence });
}

} // namespace np::basic
