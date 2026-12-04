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
#include <util/fs.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace np {
struct CommunicationID;
} // namespace np

namespace np::trophy {
using ContextHandle = std::int32_t;
struct Context;
} // namespace np::trophy

struct NpState;
struct NpTrophyState;
struct IOState;

bool init(NpState &state, const np::CommunicationID *comm_id);
bool deinit(NpState &state);

struct NpRpcnState;
enum SceNpServiceState : uint32_t;

/**
 * \brief Signs in to RPCN in the background. The service state is SIGNED_IN while connecting,
 * ONLINE once logged in and SIGNED_OUT if the login fails.
 */
void rpcn_start(NpRpcnState &state, const std::string &host, const std::string &npid, const std::string &password, const std::string &token);
void rpcn_stop(NpRpcnState &state);
// Current state, SIGNED_OUT once the server connection is lost
SceNpServiceState rpcn_service_state(NpRpcnState &state);

struct NpAuthTicketResult;
/**
 * \brief Asks RPCN for a ticket in the background. Returns nullptr when not signed in to RPCN.
 */
std::shared_ptr<NpAuthTicketResult> rpcn_request_ticket(NpRpcnState &state, const std::string &service_id, std::vector<uint8_t> cookie);

namespace rpcn {
struct Presence;
struct Message;
} // namespace rpcn
// Shows the game's presence to the player's friends in the background, when signed in to RPCN
void rpcn_set_presence(NpRpcnState &state, const rpcn::Presence &presence);
// Sends a message to other players in the background, when signed in to RPCN
void rpcn_send_message(NpRpcnState &state, const rpcn::Message &message, const std::vector<std::string> &npids);

/**
 * \brief Reads one field of a NP ticket (version 2.1/3.0 layout) into a SceNpTicketParam buffer of 256 bytes.
 * Numbers are written in the guest's little endian order.
 * \return false if the ticket is malformed or has no such field.
 */
bool np_ticket_get_param(const uint8_t *ticket, size_t size, int param_id, uint8_t *out);

bool init(NpTrophyState &state);
bool deinit(NpTrophyState &state);

/**
 * \brief Create a new trophy context.
 *
 * Only one context per 1 communication ID.
 *
 * \param np           NP state.
 * \param io           IO state.
 * \param custom_comm  Custom communication ID. If this is null, the one passed in NP initialization will be used.
 *
 * \returns uint32_t(-1) on failure, else the handle to the context.
 */
np::trophy::ContextHandle create_trophy_context(NpState &np, IOState *io, const fs::path &vita_fs_path,
    const np::CommunicationID *custom_comm, const std::uint32_t lang, np::NpTrophyError *error);

np::trophy::Context *get_trophy_context(NpTrophyState &state, const np::trophy::ContextHandle handle);
bool destroy_trophy_context(NpTrophyState &state, const np::trophy::ContextHandle handle);
