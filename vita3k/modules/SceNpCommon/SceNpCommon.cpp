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

#include <io/state.h>
#include <kernel/state.h>
#include <np/common.h>
#include <np/functions.h>
#include <np/state.h>

#include <cstring>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceNpCommon);

// Guessed values: the real NpAuth error codes are not known. Games only check for a negative result.
enum SceNpAuthErrorCode : uint32_t {
    SCE_NP_AUTH_ERROR_INVALID_ARGUMENT = 0x80550302,
    SCE_NP_AUTH_ERROR_INVALID_STATE = 0x80550304,
    SCE_NP_AUTH_ERROR_REQUEST_NOT_FOUND = 0x80550305,
};

enum SceNpUtilErrorCode {
    SCE_NP_UTIL_Ok = 0x0,
    SCE_NP_UTIL_ERROR_INVALID_ARGUMENT = 0x80550601,
    SCE_NP_UTIL_ERROR_INVALID_NP_ID = 0x80550605,
    SCE_NP_UTIL_ERROR_NOT_MATCH = 0x80550609,
};

EXPORT(int, sceNpAuthAbortRequest) {
    TRACY_FUNC(sceNpAuthAbortRequest);
    return UNIMPLEMENTED();
}

struct SceNpAuthRequestParameter {
    SceSize size;
    uint32_t version;
    Ptr<const char> serviceId;
    Ptr<const void> cookie;
    SceSize cookieSize;
    Ptr<const char> entitlementId;
    SceUInt32 consumedCount;
    Ptr<void> ticketCb; // int (*ticketCb)(SceNpAuthRequestId, int, void *);
    Ptr<void> cbArg;
};

EXPORT(int, sceNpAuthCreateStartRequest, const SceNpAuthRequestParameter *param) {
    TRACY_FUNC(sceNpAuthCreateStartRequest, param);
    NpAuthRequest request{ param->ticketCb.address(), param->cbArg.address() };

    // Signed in to RPCN: ask it for a real ticket, the callback fires once it arrives
    if (param->serviceId) {
        const std::string service_id = param->serviceId.get(emuenv.mem);
        std::vector<uint8_t> cookie;
        if (param->cookie && param->cookieSize > 0) {
            const auto *data = static_cast<const uint8_t *>(param->cookie.get(emuenv.mem));
            cookie.assign(data, data + param->cookieSize);
        }
        request.rpcn = rpcn_request_ticket(emuenv.np.rpcn, service_id, std::move(cookie));
        LOG_INFO("NpAuth: ticket requested for {}{}", service_id, request.rpcn ? " from RPCN" : " (offline, fake ticket)");
    }

    auto &auth = emuenv.np.auth_state;
    const std::lock_guard<std::mutex> lock(auth.access_mutex);
    const SceInt32 id = auth.next_request_id++;
    auth.requests.emplace(id, std::move(request));
    return id;
}

EXPORT(int, sceNpAuthDestroyRequest, SceInt32 id) {
    TRACY_FUNC(sceNpAuthDestroyRequest, id);
    auto &auth = emuenv.np.auth_state;
    const std::lock_guard<std::mutex> lock(auth.access_mutex);
    auth.requests.erase(id);
    return 0;
}

EXPORT(int, sceNpAuthGetEntitlementById) {
    TRACY_FUNC(sceNpAuthGetEntitlementById);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpAuthGetEntitlementByIdPrefix) {
    TRACY_FUNC(sceNpAuthGetEntitlementByIdPrefix);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpAuthGetEntitlementIdList) {
    TRACY_FUNC(sceNpAuthGetEntitlementIdList);
    return UNIMPLEMENTED();
}

// Returns the number of bytes copied; LittleBigPlanet keeps a positive result as the ticket length
EXPORT(int, sceNpAuthGetTicket, SceInt32 id, void *buf, SceSize len) {
    TRACY_FUNC(sceNpAuthGetTicket, id, buf, len);
    if (!buf)
        return SCE_NP_AUTH_ERROR_INVALID_ARGUMENT;

    auto &auth = emuenv.np.auth_state;
    std::shared_ptr<NpAuthTicketResult> result;
    {
        const std::lock_guard<std::mutex> lock(auth.access_mutex);
        const auto it = auth.requests.find(id);
        if (it == auth.requests.end())
            return SCE_NP_AUTH_ERROR_REQUEST_NOT_FOUND;
        result = it->second.rpcn;
    }
    if (!result)
        return UNIMPLEMENTED(); // offline mode has no ticket to give

    const std::lock_guard<std::mutex> lock(result->mutex);
    if (!result->done || result->ticket.empty())
        return SCE_NP_AUTH_ERROR_INVALID_STATE;
    const SceSize size = std::min<SceSize>(len, static_cast<SceSize>(result->ticket.size()));
    std::memcpy(buf, result->ticket.data(), size);
    return static_cast<int>(size);
}

EXPORT(int, sceNpAuthGetTicketParam, const uint8_t *ticket, SceSize ticket_size, SceInt32 param_id, uint8_t *param) {
    TRACY_FUNC(sceNpAuthGetTicketParam, ticket, ticket_size, param_id, param);
    if (!ticket || !param)
        return SCE_NP_AUTH_ERROR_INVALID_ARGUMENT;
    if (!np_ticket_get_param(ticket, ticket_size, param_id, param)) {
        LOG_WARN("NpAuth: ticket has no parameter {}", param_id);
        return SCE_NP_AUTH_ERROR_INVALID_ARGUMENT;
    }
    return 0;
}

EXPORT(int, sceNpAuthInit) {
    TRACY_FUNC(sceNpAuthInit);
    return 0;
}

EXPORT(int, sceNpAuthTerm) {
    TRACY_FUNC(sceNpAuthTerm);
    auto &auth = emuenv.np.auth_state;
    const std::lock_guard<std::mutex> lock(auth.access_mutex);
    auth.requests.clear();
    return 0;
}

EXPORT(int, sceNpCmpNpId, np::SceNpId *npid1, np::SceNpId *npid2) {
    TRACY_FUNC(sceNpCmpNpId, npid1, npid2);

    if (npid1 == nullptr || npid2 == nullptr)
        return SCE_NP_UTIL_ERROR_INVALID_ARGUMENT;
    if (!npid1->isIdValid || !npid2->isIdValid)
        return SCE_NP_UTIL_ERROR_INVALID_NP_ID;
    if (std::strncmp(npid1->handle.data, npid2->handle.data, SCE_NP_ONLINEID_MAX_LENGTH) != 0)
        return SCE_NP_UTIL_ERROR_NOT_MATCH;

    if (std::memcmp(npid1->opt.unknown, npid2->opt.unknown, 4) != 0)
        return SCE_NP_UTIL_ERROR_NOT_MATCH;

    if (npid1->opt.platformType[0] == 0 && npid2->opt.platformType[0] == 0)
        return SCE_NP_UTIL_Ok;
    if (std::memcmp(&npid1->opt.platformType, &npid2->opt.platformType, 4) != 0)
        return SCE_NP_UTIL_ERROR_NOT_MATCH;

    return SCE_NP_UTIL_Ok;
}

EXPORT(int, sceNpCmpNpIdInOrder) {
    TRACY_FUNC(sceNpCmpNpIdInOrder);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCmpOnlineId) {
    TRACY_FUNC(sceNpCmpOnlineId);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommonBase64Encode) {
    TRACY_FUNC(sceNpCommonBase64Encode);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommonFreeNpServerName) {
    TRACY_FUNC(sceNpCommonFreeNpServerName);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommonGetNpEnviroment) {
    TRACY_FUNC(sceNpCommonGetNpEnviroment);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommonGetSystemSwVersion) {
    TRACY_FUNC(sceNpCommonGetSystemSwVersion);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommonMallocNpServerName) {
    TRACY_FUNC(sceNpCommonMallocNpServerName);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpGetPlatformType) {
    TRACY_FUNC(sceNpGetPlatformType);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpSetPlatformType) {
    TRACY_FUNC(sceNpSetPlatformType);
    return UNIMPLEMENTED();
}
