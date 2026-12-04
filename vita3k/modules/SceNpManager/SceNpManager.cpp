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

#include "SceNpManager.h"

#include "util/types.h"

#include <io/state.h>
#include <kernel/state.h>
#include <np/state.h>
#include <util/log.h>

#include <np/functions.h>
#include <np/signaling.h>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceNpManager);

enum SceNpErrorCode : uint32_t {
    SCE_NP_ERROR_ALREADY_INITIALIZED = 0x80550001,
    SCE_NP_ERROR_NOT_INITIALIZED = 0x80550002,
    SCE_NP_ERROR_INVALID_ARGUMENT = 0x80550003,
    SCE_NP_ERROR_UNKNOWN_PLATFORM_TYPE = 0x80550004
};

enum SceNpManagerErrorCode : uint32_t {
    SCE_NP_MANAGER_ERROR_ABORTED = 0x80550507,
    SCE_NP_MANAGER_ERROR_ALREADY_INITIALIZED = 0x80550501,
    SCE_NP_MANAGER_ERROR_OUT_OF_MEMORY = 0x80550504,
    SCE_NP_MANAGER_ERROR_NOT_INITIALIZED = 0x80550502,
    SCE_NP_MANAGER_ERROR_INVALID_ARGUMENT = 0x80550503,
    SCE_NP_MANAGER_ERROR_INVALID_STATE = 0x80550506,
    SCE_NP_MANAGER_ERROR_ID_NOT_AVAIL = 0x80550509
};

static SceNpServiceState get_service_state(EmuEnvState &emuenv) {
    if (!emuenv.cfg.current_config.psn_signed_in)
        return SCE_NP_SERVICE_STATE_SIGNED_OUT;
    if (!emuenv.np.rpcn.active)
        return SCE_NP_SERVICE_STATE_SIGNED_IN; // signed in, but offline
    return rpcn_service_state(emuenv.np.rpcn);
}

EXPORT(int, sceNpAuthAbortOAuthRequest) {
    TRACY_FUNC(sceNpAuthAbortOAuthRequest);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpAuthCreateOAuthRequest) {
    TRACY_FUNC(sceNpAuthCreateOAuthRequest);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpAuthDeleteOAuthRequest) {
    TRACY_FUNC(sceNpAuthDeleteOAuthRequest);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpAuthGetAuthorizationCode) {
    TRACY_FUNC(sceNpAuthGetAuthorizationCode);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCheckCallback) {
    TRACY_FUNC(sceNpCheckCallback);

    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    const SceNpServiceState state = get_service_state(emuenv);
    // With RPCN the state changes while the game runs, so callbacks fire on changes only.
    // The offline mode keeps calling them on every check as before.
    auto &rpcn = emuenv.np.rpcn;
    if (!rpcn.active || state != rpcn.notified_state) {
        if (rpcn.active)
            rpcn.notified_state = state;
        for (auto &[_, np_callback] : emuenv.np.cbs) {
            thread->call_guest(np_callback.pc, { static_cast<uint32_t>(state), 0, np_callback.data });
        }
    }

    auto &auth = emuenv.np.auth_state;
    std::vector<std::pair<SceInt32, int>> auth_ready; // request id, callback result
    {
        const std::lock_guard<std::mutex> lock(auth.access_mutex);
        for (auto &[id, request] : auth.requests) {
            if (!request.pending)
                continue;
            if (request.rpcn) {
                // Ticket from RPCN: report its size (or the error) once it has arrived
                const std::lock_guard<std::mutex> result_lock(request.rpcn->mutex);
                if (!request.rpcn->done)
                    continue;
                auth_ready.emplace_back(id, request.rpcn->result);
            } else {
                // Offline: no real ticket is issued; report a 1-byte ticket as success.
                auth_ready.emplace_back(id, 1);
            }
            request.pending = false;
        }
    }
    // Signaling events go to the handlers games gave to sceNpSignalingCreateCtx
    if (const auto signaling = emuenv.np.rpcn.signaling) {
        for (const auto &e : signaling->take_events())
            thread->call_guest(e.handler, { static_cast<uint32_t>(e.ctx_id), e.conn_id, static_cast<uint32_t>(e.event), static_cast<uint32_t>(e.error), e.arg });
    }

    for (const auto &[id, result] : auth_ready) {
        NpAuthRequest request;
        {
            // An earlier callback may have destroyed this request.
            const std::lock_guard<std::mutex> lock(auth.access_mutex);
            const auto it = auth.requests.find(id);
            if (it == auth.requests.end())
                continue;
            request = it->second;
        }
        thread->call_guest(request.ticket_cb, { static_cast<uint32_t>(id), static_cast<uint32_t>(result), request.cb_arg });
    }

    return STUBBED("Stub");
}

EXPORT(int, sceNpGetServiceState, SceNpServiceState *state) {
    TRACY_FUNC(sceNpGetServiceState, state);
    *state = get_service_state(emuenv);

    return STUBBED("Stub");
}

EXPORT(int, sceNpInit, np::CommunicationConfig *comm_config, void *dontcare) {
    TRACY_FUNC(sceNpInit, comm_config, dontcare);
    if (emuenv.np.inited) {
        return SCE_NP_ERROR_ALREADY_INITIALIZED;
    }

    const np::CommunicationID *comm_id = (comm_config) ? comm_config->comm_id.get(emuenv.mem) : nullptr;

    if (!init(emuenv.np, comm_id)) {
        return SCE_NP_ERROR_NOT_INITIALIZED;
    }

    const auto &cfg = emuenv.cfg;
    if (cfg.current_config.psn_signed_in && cfg.rpcn_enabled) {
        if (cfg.rpcn_npid.empty() || cfg.rpcn_password.empty())
            LOG_ERROR("RPCN is enabled but no account is set up, staying offline");
        else
            rpcn_start(emuenv.np.rpcn, cfg.rpcn_host, cfg.rpcn_npid, cfg.rpcn_password, cfg.rpcn_token);
    }

    return 0;
}

EXPORT(int, sceNpManagerGetAccountRegion) {
    TRACY_FUNC(sceNpManagerGetAccountRegion);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpManagerGetCachedParam) {
    TRACY_FUNC(sceNpManagerGetCachedParam);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpManagerGetChatRestrictionFlag, SceInt *isRestricted) {
    TRACY_FUNC(sceNpManagerGetChatRestrictionFlag, isRestricted);
    *isRestricted = 0; // User is never restricted
    return 0;
}

EXPORT(int, sceNpManagerGetContentRatingFlag, SceInt *isRestricted, SceInt *age) {
    TRACY_FUNC(sceNpManagerGetContentRatingFlag, isRestricted, age);
    *isRestricted = 0; // User is never restricted
    *age = 21; // Assume user is 21 years old
    return STUBBED("isRestricted = 0; age = 21; return 0;");
}

EXPORT(int, sceNpManagerGetNpId, np::SceNpId *id) {
    TRACY_FUNC(sceNpManagerGetNpId, id);
    // With an RPCN account in use, the online ID is the RPCN ID. Otherwise the Vita3K user name.
    // On the console the account belongs to the system, so games ask for it before sceNpInit
    // (LittleBigPlanet does at boot) and the configured account is used even before signing in.
    const auto &cfg = emuenv.cfg;
    const bool rpcn_account = cfg.current_config.psn_signed_in && cfg.rpcn_enabled && !cfg.rpcn_npid.empty();
    const std::string &online_id = emuenv.np.rpcn.active ? emuenv.np.rpcn.npid : rpcn_account ? cfg.rpcn_npid
                                                                                              : emuenv.io.user_name;
    if (online_id.length() > SCE_NP_ONLINEID_MAX_LENGTH) {
        LOG_ERROR("Your online ID has over 16 characters, try again with shorter name");
        return SCE_NP_MANAGER_ERROR_ID_NOT_AVAIL;
    }
    // Fill the unused stuffs to 0 (prevent some weird things happen)
    memset(id, 0, sizeof(np::SceNpId));
    strcpy(id->handle.data, online_id.c_str());
    id->isIdValid = true;
    id->opt.platformType[0] = 'p';
    id->opt.platformType[1] = 's';
    id->opt.platformType[2] = 'p';
    id->opt.platformType[3] = '2';
    return 0;
}

EXPORT(int, sceNpRegisterServiceStateCallback, Ptr<void> callback, Ptr<void> data) {
    TRACY_FUNC(sceNpRegisterServiceStateCallback, callback, data);
    const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
    SceUID cid = emuenv.kernel.get_next_uid();
    SceNpServiceStateCallback sceNpServiceStateCallback{
        .pc = callback.address(),
        .data = data.address()
    };
    emuenv.np.cbs.emplace(cid, sceNpServiceStateCallback);
    emuenv.np.state_cb_id = cid;
    return 0;
}

EXPORT(void, sceNpTerm) {
    TRACY_FUNC(sceNpTerm);
    if (!emuenv.np.inited) {
        LOG_WARN("NP library not initialized but termination got called");
        return;
    }
    deinit(emuenv.np);
}

EXPORT(int, sceNpUnregisterServiceStateCallback) {
    TRACY_FUNC(sceNpUnregisterServiceStateCallback);
    if (emuenv.np.state_cb_id) {
        emuenv.np.cbs.erase(emuenv.np.state_cb_id);
    }
    return 0;
}
