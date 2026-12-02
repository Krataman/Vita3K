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

#include <rpcn/client.h>
#include <util/log.h>

void rpcn_start(NpRpcnState &state, const std::string &host, const std::string &npid, const std::string &password, const std::string &token) {
    rpcn_stop(state);

    state.active = true;
    state.npid = npid;
    state.notified_state = SCE_NP_SERVICE_STATE_UNKNOWN;
    state.service_state = SCE_NP_SERVICE_STATE_SIGNED_IN;
    state.client = std::make_shared<rpcn::Client>();

    // Connecting can take seconds; the game keeps running and sees ONLINE once the login is done
    state.login_thread = std::thread([&state, client = state.client, host, npid, password, token] {
        LOG_INFO("RPCN: signing in to {} as {}", host, npid);
        rpcn::State result = client->connect(host);
        if (result == rpcn::State::Ok) {
            rpcn::LoginInfo info;
            result = client->login(npid, password, token, &info);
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
