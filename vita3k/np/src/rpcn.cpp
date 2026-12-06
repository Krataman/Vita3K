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

#include <np/functions.h>
#include <np/state.h>

#include <np/basic.h>
#include <np/matching2.h>
#include <np/signaling.h>
#include <rpcn/client.h>
#include <util/log.h>

// The console's error for a failed ticket request is not known. SCE_NP_MANAGER_ERROR_ABORTED is negative and in the
// NP range, which is what games check.
static constexpr uint32_t SCE_NP_AUTH_ERROR_RPCN_FAILED = 0x80550507;

void rpcn_start(NpRpcnState &state, const std::string &host, const std::string &npid, const std::string &password, const std::string &token) {
    rpcn_stop(state);

    state.active = true;
    state.npid = npid;
    state.notified_state = SCE_NP_SERVICE_STATE_UNKNOWN;
    state.service_state = SCE_NP_SERVICE_STATE_SIGNED_IN;
    state.client = std::make_shared<rpcn::Client>();
    state.signaling = std::make_shared<np::signaling::Manager>(state.client, npid);
    // The games' P2P sockets go through the signaling port
    if (state.signaling->ok())
        rpcn::VportHub::get().attach(state.signaling);
    state.friends = std::make_shared<np::basic::Friends>();
    state.matching2 = std::make_shared<np::matching2::Client>(state.client);
    // RPCN tells us when another player looks for our address, so the signaling can reach out too, and about friends
    state.client->set_notification_handler([signaling = std::weak_ptr(state.signaling), friends = std::weak_ptr(state.friends), matching2 = std::weak_ptr(state.matching2)](rpcn::NotificationType type, const rpcn::Bytes &data) {
        if (const auto f = friends.lock(); f && f->on_notification(type, data))
            return;
        if (const auto m = matching2.lock(); m && m->on_notification(type, data))
            return;
        if (type != rpcn::NotificationType::SignalingHelper)
            return;
        std::string peer;
        rpcn::SignalingAddr addr;
        if (const auto manager = signaling.lock(); manager && rpcn::parse_signaling_helper(data, peer, addr))
            manager->on_signaling_helper(peer, addr);
    });

    // Connecting can take seconds; the game keeps running and sees ONLINE once the login is done
    state.login_thread = std::thread([&state, client = state.client, signaling = state.signaling, friends = state.friends, host, npid, password, token] {
        LOG_INFO("RPCN: signing in to {} as {}", host, npid);
        rpcn::State result = client->connect(host);
        if (result == rpcn::State::Ok) {
            rpcn::LoginInfo info;
            result = client->login(npid, password, token, &info);
            if (result == rpcn::State::Ok) {
                signaling->set_user_id(info.user_id);
                friends->set_friends(info.friends);
            }
        }
        if (result == rpcn::State::Ok) {
            state.service_state = SCE_NP_SERVICE_STATE_ONLINE;
        } else {
            LOG_ERROR("RPCN: sign in failed: {}", rpcn::to_string(result));
            client->disconnect();
            state.service_state = SCE_NP_SERVICE_STATE_SIGNED_OUT;
        }
    });
}

void rpcn_stop(NpRpcnState &state) {
    if (state.login_thread.joinable())
        state.login_thread.join();
    // Before the client goes, so peers are told the connections end
    if (state.signaling)
        rpcn::VportHub::get().attach(nullptr);
    state.signaling.reset();
    state.friends.reset();
    state.matching2.reset();
    if (state.client) {
        state.client->disconnect();
        state.client.reset();
    }
    state.active = false;
    state.npid.clear();
    state.service_state = SCE_NP_SERVICE_STATE_SIGNED_OUT;
    state.notified_state = SCE_NP_SERVICE_STATE_UNKNOWN;
}

SceNpServiceState rpcn_service_state(NpRpcnState &state) {
    if (state.service_state == SCE_NP_SERVICE_STATE_ONLINE && !(state.client && state.client->is_connected())) {
        LOG_ERROR("RPCN: connection to the server lost");
        state.service_state = SCE_NP_SERVICE_STATE_SIGNED_OUT;
    }
    return state.service_state;
}

NpRpcnState::~NpRpcnState() {
    rpcn_stop(*this);
}

std::shared_ptr<NpAuthTicketResult> rpcn_request_ticket(NpRpcnState &state, const std::string &service_id, std::vector<uint8_t> cookie) {
    if (!state.active || !state.client || state.service_state != SCE_NP_SERVICE_STATE_ONLINE)
        return nullptr;

    auto result = std::make_shared<NpAuthTicketResult>();
    // The thread owns shared pointers only, so it can outlive the request and the sign in
    std::thread([client = state.client, result, service_id, cookie = std::move(cookie)] {
        rpcn::Writer w;
        w.put_string(service_id);
        w.put_rawdata(cookie);
        const auto reply = client->request(rpcn::CommandType::RequestTicket, w.data);

        std::vector<uint8_t> ticket;
        bool ok = false;
        if (reply) {
            rpcn::Reader r(*reply);
            const auto error = static_cast<rpcn::ErrorType>(r.get<uint8_t>());
            ticket = r.get_rawdata();
            ok = error == rpcn::ErrorType::NoError && !r.is_error() && !ticket.empty();
            if (!ok)
                LOG_ERROR("RPCN: ticket request for {} failed: {}", service_id, rpcn::to_string(error));
        } else {
            LOG_ERROR("RPCN: no reply to the ticket request for {}", service_id);
        }

        const std::lock_guard lock(result->mutex);
        if (ok) {
            LOG_INFO("RPCN: got a ticket for {} ({} bytes)", service_id, ticket.size());
            result->result = static_cast<int>(ticket.size());
            result->ticket = std::move(ticket);
        } else {
            result->result = static_cast<int>(SCE_NP_AUTH_ERROR_RPCN_FAILED);
        }
        result->done = true;
    }).detach();
    return result;
}

void rpcn_set_presence(NpRpcnState &state, const rpcn::Presence &presence) {
    if (!state.active || !state.client || state.service_state != SCE_NP_SERVICE_STATE_ONLINE)
        return;
    // The thread owns the client, so it can outlive the sign in
    std::thread([client = state.client, presence] { client->set_presence(presence); }).detach();
}

void rpcn_send_message(NpRpcnState &state, const rpcn::Message &message, const std::vector<std::string> &npids) {
    if (!state.active || !state.client || state.service_state != SCE_NP_SERVICE_STATE_ONLINE)
        return;
    std::thread([client = state.client, message, npids] { client->send_message(message, npids); }).detach();
}
