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

#include <np/common.h>
#include <np/trophy/context.h>

#include <mem/util.h> // Address.

#include <array>
#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

struct SceNpServiceStateCallback {
    Address pc;
    Address data;
};

using np_callbacks = std::map<int, SceNpServiceStateCallback>;

struct NpTrophyUnlockCallbackData {
    std::string np_com_id;
    std::string trophy_id;
    std::string trophy_name;
    std::string trophy_detail;
    np::trophy::SceNpTrophyGrade trophy_kind{};
    std::vector<std::uint8_t> icon_buf;
};

using NpTrophyUnlockCallback = std::function<void(NpTrophyUnlockCallbackData &)>;

struct NpTrophyState {
    bool inited = false;
    std::mutex access_mutex;

    std::vector<np::trophy::Context> contexts;
    std::mutex callback_mutex;
    std::vector<NpTrophyUnlockCallback> trophy_unlock_callbacks;

    void add_trophy_unlock_callback(NpTrophyUnlockCallback cb) {
        std::lock_guard lock(callback_mutex);
        trophy_unlock_callbacks.push_back(std::move(cb));
    }

    void clear_trophy_unlock_callbacks() {
        std::lock_guard lock(callback_mutex);
        trophy_unlock_callbacks.clear();
    }
};

enum SceNpServiceState : uint32_t {
    SCE_NP_SERVICE_STATE_UNKNOWN = 0,
    SCE_NP_SERVICE_STATE_SIGNED_OUT = 1,
    SCE_NP_SERVICE_STATE_SIGNED_IN = 2,
    SCE_NP_SERVICE_STATE_ONLINE = 3
};

struct NpTusRequest {
    SceInt32 title_context_id = 0;
    std::optional<SceInt32> result;
};

struct NpTusState {
    bool inited = false;
    std::mutex access_mutex;
    // Simulated handles and immediate TSS failures; no PSN authentication or storage.
    std::unordered_map<SceUID, bool> title_contexts;
    std::unordered_map<SceUID, NpTusRequest> requests;
};

// Filled by the thread that asks RPCN for a ticket
struct NpAuthTicketResult {
    std::mutex mutex;
    bool done = false;
    int result = 0; // ticket size, or a negative error code
    std::vector<uint8_t> ticket;
};

struct NpAuthRequest {
    Address ticket_cb = 0;
    Address cb_arg = 0;
    bool pending = true;
    // Set when the ticket comes from RPCN; without it the old fake 1-byte ticket is reported
    std::shared_ptr<NpAuthTicketResult> rpcn;
};

struct NpAuthState {
    std::mutex access_mutex;
    SceInt32 next_request_id = 1;
    std::map<SceInt32, NpAuthRequest> requests;
};

namespace rpcn {
class Client;
} // namespace rpcn

namespace np::signaling {
class Manager;
} // namespace np::signaling

namespace np::basic {
class Friends;
} // namespace np::basic

namespace np::matching2 {
class Client;
} // namespace np::matching2

// What sceNpBasicRegisterHandler gave: the handler table (sdkVersion + function pointers) and its argument
struct NpBasicHandlers {
    bool registered = false;
    Address friend_list = 0; // (int event, const SceNpId *npid, void *userdata)
    Address online_status = 0; // (const SceNpId *npid, int status, void *userdata)
    Address game_presence = 0; // (const SceNpId *npid, const SceNpBasicGamePresence *presence, void *userdata)
    Address in_game_data = 0; // (const SceNpId *from, const SceNpBasicInGameDataMessage *message, void *userdata)
    Address userdata = 0;
    // Guest memory for the arguments, allocated on first use
    Address npid_buffer = 0;
    Address presence_buffer = 0;
    Address message_buffer = 0;
};

// Connection to an RPCN server, used when "PSN Signed In" and "Use this account in games" are both on
struct NpRpcnState {
    bool active = false;
    std::string npid;
    std::shared_ptr<rpcn::Client> client;
    // P2P connection setup, available while signed in to RPCN
    std::shared_ptr<np::signaling::Manager> signaling;
    // Friends and their presence, available while signed in to RPCN
    std::shared_ptr<np::basic::Friends> friends;
    // Rooms, available while signed in to RPCN
    std::shared_ptr<np::matching2::Client> matching2;
    std::thread login_thread;
    std::atomic<SceNpServiceState> service_state = SCE_NP_SERVICE_STATE_SIGNED_OUT;
    // Last state reported to the game's service state callbacks
    SceNpServiceState notified_state = SCE_NP_SERVICE_STATE_UNKNOWN;

    NpRpcnState() = default;
    NpRpcnState(const NpRpcnState &) = delete;
    NpRpcnState &operator=(const NpRpcnState &) = delete;
    ~NpRpcnState();
};

// An event the system hands to the game through sceAppMgrReceiveSystemEvent / sceAppUtilReceiveAppEvent,
// e.g. the player picked "Join" on a friend in the emulator's menu
struct NpAppEvent {
    uint32_t type = 0; // SceAppUtilAppEventType as games read it: 1 invite, 2 app data, 3 joinable presence
    std::string npid; // the other player
    std::array<uint8_t, 12> com_id{};
};

struct NpSystemEvents {
    std::mutex mutex;
    // ON_NP_MESSAGE_ARRIVED system events not yet received by the game; each one makes it ask for an app event
    uint32_t pending_np_messages = 0;
    std::deque<NpAppEvent> app_events;
};

struct NpState {
    bool inited = false;
    np_callbacks cbs;
    SceUID state_cb_id;

    NpTrophyState trophy_state;
    NpTusState tus_state;
    NpAuthState auth_state;
    NpRpcnState rpcn;
    NpBasicHandlers basic_handlers;
    NpSystemEvents system_events;
    np::CommunicationID comm_id;
};
