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

#include <np/common.h>
#include <np/signaling.h>
#include <np/state.h>

#include <cstring>

// Only CONN_NOT_FOUND is known: LittleBigPlanet PS Vita treats 0x8055270E from DeactivateConnection as harmless.
// The others are guessed in the same range; games only check for a negative result.
enum SceNpSignalingErrorCode : uint32_t {
    SCE_NP_SIGNALING_ERROR_NOT_INITIALIZED = 0x80552702,
    SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT = 0x80552704,
    SCE_NP_SIGNALING_ERROR_CTX_NOT_FOUND = 0x8055270C,
    SCE_NP_SIGNALING_ERROR_CONN_NOT_FOUND = 0x8055270E,
};

// Codes of sceNpSignalingGetConnectionInfo, as on the PS3
enum SceNpSignalingConnectionInfoCode : int32_t {
    SCE_NP_SIGNALING_CONN_INFO_RTT = 1,
    SCE_NP_SIGNALING_CONN_INFO_BANDWIDTH = 2,
    SCE_NP_SIGNALING_CONN_INFO_PEER_NPID = 3,
    SCE_NP_SIGNALING_CONN_INFO_PEER_ADDRESS = 4,
    SCE_NP_SIGNALING_CONN_INFO_MAPPED_ADDRESS = 5,
    SCE_NP_SIGNALING_CONN_INFO_PACKET_LOSS = 6,
};

static std::shared_ptr<np::signaling::Manager> signaling(EmuEnvState &emuenv) {
    return emuenv.np.rpcn.signaling;
}

static uint16_t to_network_order(uint16_t port) {
    return static_cast<uint16_t>((port >> 8) | (port << 8));
}

static std::string npid_handle(const np::SceNpId *npid) {
    return std::string(npid->handle.data, strnlen(npid->handle.data, SCE_NP_ONLINEID_MAX_LENGTH));
}

EXPORT(int, sceNpSignalingActivateConnection, SceInt32 ctx_id, const np::SceNpId *npid, SceInt32 *conn_id) {
    const auto manager = signaling(emuenv);
    if (!manager)
        return UNIMPLEMENTED();
    if (!npid || !conn_id)
        return SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    const auto id = manager->activate(ctx_id, npid_handle(npid));
    if (!id)
        return SCE_NP_SIGNALING_ERROR_CTX_NOT_FOUND;
    *conn_id = static_cast<SceInt32>(*id);
    return 0;
}

EXPORT(int, sceNpSignalingCancelPeerNetInfo) {
    return UNIMPLEMENTED();
}

// Signed in to RPCN, contexts and connections are real; offline the old stub stays
EXPORT(int, sceNpSignalingCreateCtx, const np::SceNpId *npid, Address handler, Address arg, SceInt32 *ctx_id) {
    const auto manager = signaling(emuenv);
    if (!manager)
        return UNIMPLEMENTED();
    if (!ctx_id)
        return SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    *ctx_id = manager->create_ctx(handler, arg);
    return 0;
}

EXPORT(int, sceNpSignalingDeactivateConnection, SceInt32 ctx_id, SceInt32 conn_id) {
    const auto manager = signaling(emuenv);
    if (!manager)
        return UNIMPLEMENTED();
    return manager->deactivate(ctx_id, conn_id) ? 0 : SCE_NP_SIGNALING_ERROR_CONN_NOT_FOUND;
}

EXPORT(int, sceNpSignalingDestroyCtx, SceInt32 ctx_id) {
    const auto manager = signaling(emuenv);
    if (!manager)
        return UNIMPLEMENTED();
    return manager->destroy_ctx(ctx_id) ? 0 : SCE_NP_SIGNALING_ERROR_CTX_NOT_FOUND;
}

EXPORT(int, sceNpSignalingGetConnectionFromNpId, SceInt32 ctx_id, const np::SceNpId *npid, SceInt32 *conn_id) {
    const auto manager = signaling(emuenv);
    if (!manager)
        return UNIMPLEMENTED();
    if (!npid || !conn_id)
        return SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    const auto id = manager->find_connection(ctx_id, npid_handle(npid));
    if (!id)
        return SCE_NP_SIGNALING_ERROR_CONN_NOT_FOUND;
    *conn_id = static_cast<SceInt32>(*id);
    return 0;
}

EXPORT(int, sceNpSignalingGetConnectionFromPeerAddress) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpSignalingGetConnectionInfo, SceInt32 ctx_id, SceInt32 conn_id, SceInt32 code, uint8_t *info) {
    const auto manager = signaling(emuenv);
    if (!manager)
        return UNIMPLEMENTED();
    if (!info)
        return SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    const auto conn = manager->get_connection(ctx_id, conn_id);
    if (!conn)
        return SCE_NP_SIGNALING_ERROR_CONN_NOT_FOUND;
    switch (code) {
    case SCE_NP_SIGNALING_CONN_INFO_RTT: {
        const uint32_t rtt = conn->rtt_us;
        std::memcpy(info, &rtt, 4);
        return 0;
    }
    case SCE_NP_SIGNALING_CONN_INFO_BANDWIDTH: {
        const uint32_t bandwidth = 100'000'000; // not measured; LittleBigPlanet divides it by 8
        std::memcpy(info, &bandwidth, 4);
        return 0;
    }
    case SCE_NP_SIGNALING_CONN_INFO_PEER_NPID: {
        np::SceNpId id{};
        std::strncpy(id.handle.data, conn->npid.c_str(), SCE_NP_ONLINEID_MAX_LENGTH);
        id.isIdValid = true;
        std::memcpy(id.opt.platformType, "psp2", 4);
        std::memcpy(info, &id, sizeof(id));
        return 0;
    }
    case SCE_NP_SIGNALING_CONN_INFO_PEER_ADDRESS:
    case SCE_NP_SIGNALING_CONN_INFO_MAPPED_ADDRESS: {
        const uint16_t port = to_network_order(conn->port ? conn->port : np::signaling::P2P_PORT);
        std::memcpy(info, &conn->ip, 4);
        std::memcpy(info + 4, &port, 2);
        return 0;
    }
    case SCE_NP_SIGNALING_CONN_INFO_PACKET_LOSS:
        std::memset(info, 0, 4);
        return 0;
    default:
        return SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    }
}

// The peer's port is its P2P port as seen from here, in network byte order: games send their P2P traffic there
EXPORT(int, sceNpSignalingGetConnectionStatus, SceInt32 ctx_id, SceInt32 conn_id, SceInt32 *status, SceUInt32 *peer_addr, SceUInt16 *peer_port) {
    const auto manager = signaling(emuenv);
    if (!manager)
        return UNIMPLEMENTED();
    const auto conn = manager->get_connection(ctx_id, conn_id);
    if (!conn)
        return SCE_NP_SIGNALING_ERROR_CONN_NOT_FOUND;
    if (status)
        *status = conn->status;
    if (peer_addr)
        *peer_addr = conn->ip;
    if (peer_port)
        *peer_port = to_network_order(conn->port ? conn->port : np::signaling::P2P_PORT);
    return 0;
}

EXPORT(int, sceNpSignalingGetCtxOpt) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpSignalingGetLocalNetInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpSignalingGetMemoryInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpSignalingGetPeerNetInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpSignalingGetPeerNetInfoResult) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpSignalingInit) {
    return 0;
}

EXPORT(int, sceNpSignalingSetCtxOpt) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpSignalingTerm) {
    return 0;
}

EXPORT(int, sceNpSignalingTerminateConnection, SceInt32 ctx_id, SceInt32 conn_id) {
    const auto manager = signaling(emuenv);
    if (!manager)
        return UNIMPLEMENTED();
    return manager->deactivate(ctx_id, conn_id) ? 0 : SCE_NP_SIGNALING_ERROR_CONN_NOT_FOUND;
}
