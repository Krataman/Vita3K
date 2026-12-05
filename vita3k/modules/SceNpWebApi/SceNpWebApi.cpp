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

// NP WebAPI: games send HTTP requests to PSN's web services (userProfile, sessionInvitation, ...) through it.
// There is no such server for RPCN, so the requests are answered here. For now every request is logged in full
// and answered with 404, to learn which ones games need.
//
// Signatures as Minecraft: PlayStation Vita Edition 1.84 calls them (no user context, unlike the PS4):
// Initialize(poolSize) -> lib context, CreateHandle() -> handle, CreateRequest(apiGroup, path, method,
// contentParameter, s64 *requestId), SendRequest2(s64 requestId, data, size, responseInformation),
// ReadData(s64 requestId, buffer, size) -> bytes, 0 at the end. Error codes as on the PS4 (shadPS4):
// a status of 400 or more makes SendRequest2 fail with 0x82000000 | the error code of the body, or
// 0x82f00000 | the status.

#include <module/module.h>

#include <mem/ptr.h>
#include <util/log.h>

#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

enum SceNpWebApiError : uint32_t {
    SCE_NP_WEBAPI_ERROR_INVALID_ARGUMENT = 0x80552902,
    SCE_NP_WEBAPI_ERROR_REQUEST_NOT_FOUND = 0x80552906,
};

struct SceNpWebApiContentParameter {
    uint32_t contentLength;
    Address contentType; // const char *
    uint8_t reserved[16];
};

struct SceNpWebApiResponseInformationOption {
    int32_t httpStatus;
    Address errorObject; // char *
    uint32_t errorObjectSize;
    uint32_t responseDataSize;
};

namespace {

const char *method_name(int32_t method) {
    switch (method) {
    case 0: return "GET";
    case 1: return "POST";
    case 2: return "PUT";
    case 3: return "DELETE";
    default: return "?";
    }
}

struct Request {
    std::string api_group;
    std::string path;
    int32_t method = 0;
    std::string content_type;
    std::vector<std::pair<std::string, std::string>> headers;
    int32_t status = 0;
    std::string response;
    size_t read_pos = 0;
};

struct WebApiState {
    std::mutex mutex;
    int32_t next_ctx = 1;
    int32_t next_handle = 1;
    int32_t next_filter = 1;
    int32_t next_callback = 1;
    int64_t next_request = 1;
    std::map<int64_t, Request> requests;
};

WebApiState &state() {
    static WebApiState s;
    return s;
}

std::string guest_string(EmuEnvState &emuenv, Address addr, size_t max = 4096) {
    if (!addr)
        return {};
    const char *p = Ptr<const char>(addr).get(emuenv.mem);
    return std::string(p, strnlen(p, max));
}

// The answer to a request. Nothing is known yet; everything gets 404.
void answer(Request &req, const std::string &body) {
    LOG_INFO("WebApi: {} {} {}{}{}", method_name(req.method), req.api_group, req.path,
        req.content_type.empty() ? "" : " (" + req.content_type + ")", body.empty() ? "" : "\n    body: " + body);
    for (const auto &[name, value] : req.headers)
        LOG_INFO("WebApi:     header {}: {}", name, value);
    req.status = 404;
    req.response = R"json({"error":{"code":2105356,"message":"Not found (Vita3K)"}})json";
}

} // namespace

EXPORT(int, sceNpWebApiInitialize, uint32_t poolSize) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    LOG_INFO("WebApi: initialized (pool {} bytes)", poolSize);
    return s.next_ctx++;
}

EXPORT(int, sceNpWebApiTerminate, int32_t libCtxId) {
    return 0;
}

EXPORT(int, sceNpWebApiCreateHandle) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    return s.next_handle++;
}

EXPORT(int, sceNpWebApiDeleteHandle, int32_t handleId) {
    return 0;
}

EXPORT(int, sceNpWebApiAbortHandle, int32_t handleId) {
    return 0;
}

// The filter parameters are entries of 65 bytes, each a data type such as "np:service:invitation"
static int create_filter(EmuEnvState &emuenv, Address params, uint32_t count, const char *kind) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    const int id = s.next_filter++;
    for (uint32_t i = 0; params && i < count && i < 16; i++)
        LOG_INFO("WebApi: {} push event filter {}: {}", kind, id, guest_string(emuenv, params + i * 65, 64));
    return id;
}

EXPORT(int, sceNpWebApiCreatePushEventFilter, Address params, uint32_t count) {
    return create_filter(emuenv, params, count, "user");
}

EXPORT(int, sceNpWebApiCreateServicePushEventFilter, int32_t handleId, Address serviceName, uint32_t serviceLabel, Address params, uint32_t count) {
    LOG_INFO("WebApi: service push event filter for {} label {}", guest_string(emuenv, serviceName), serviceLabel);
    return create_filter(emuenv, params, count, "service");
}

EXPORT(int, sceNpWebApiCreateExtdPushEventFilter) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWebApiDeletePushEventFilter, int32_t filterId) {
    return 0;
}

EXPORT(int, sceNpWebApiDeleteServicePushEventFilter, int32_t filterId) {
    return 0;
}

EXPORT(int, sceNpWebApiDeleteExtdPushEventFilter) {
    return UNIMPLEMENTED();
}

// Push events are never sent yet, the callbacks are only counted
EXPORT(int, sceNpWebApiRegisterPushEventCallback, int32_t filterId, Address cbFunc, Address userArg) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    LOG_INFO("WebApi: push event callback for filter {}", filterId);
    return s.next_callback++;
}

EXPORT(int, sceNpWebApiRegisterServicePushEventCallback, int32_t filterId, Address cbFunc, Address userArg) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    LOG_INFO("WebApi: service push event callback for filter {}", filterId);
    return s.next_callback++;
}

EXPORT(int, sceNpWebApiRegisterExtdPushEventCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWebApiUnregisterPushEventCallback, int32_t callbackId) {
    return 0;
}

EXPORT(int, sceNpWebApiUnregisterServicePushEventCallback, int32_t callbackId) {
    return 0;
}

EXPORT(int, sceNpWebApiUnregisterExtdPushEventCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWebApiCheckCallback) {
    return 0;
}

EXPORT(int, sceNpWebApiCreateRequest, Address apiGroup, Address path, int32_t method, Ptr<SceNpWebApiContentParameter> contentParameter, Ptr<int64_t> requestId) {
    if (!apiGroup || !path || !requestId)
        return RET_ERROR(SCE_NP_WEBAPI_ERROR_INVALID_ARGUMENT);
    Request req;
    req.api_group = guest_string(emuenv, apiGroup);
    req.path = guest_string(emuenv, path);
    req.method = method;
    if (contentParameter)
        req.content_type = guest_string(emuenv, contentParameter.get(emuenv.mem)->contentType);
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    const int64_t id = s.next_request++;
    s.requests.emplace(id, std::move(req));
    *requestId.get(emuenv.mem) = id;
    return 0;
}

EXPORT(int, sceNpWebApiCreateMultipartRequest) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWebApiAddHttpRequestHeader, int64_t requestId, Address name, Address value) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    const auto it = s.requests.find(requestId);
    if (it == s.requests.end())
        return RET_ERROR(SCE_NP_WEBAPI_ERROR_REQUEST_NOT_FOUND);
    it->second.headers.emplace_back(guest_string(emuenv, name), guest_string(emuenv, value));
    return 0;
}

static int send_request(EmuEnvState &emuenv, int64_t requestId, Address data, uint32_t size, Ptr<SceNpWebApiResponseInformationOption> info) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    const auto it = s.requests.find(requestId);
    if (it == s.requests.end())
        return SCE_NP_WEBAPI_ERROR_REQUEST_NOT_FOUND;
    auto &req = it->second;
    const std::string body = data && size ? std::string(Ptr<const char>(data).get(emuenv.mem), size) : std::string{};
    answer(req, body);
    if (req.status < 400)
        return 0;
    if (info) {
        auto &i = *info.get(emuenv.mem);
        i.httpStatus = req.status;
        i.responseDataSize = static_cast<uint32_t>(req.response.size());
        if (i.errorObject && i.errorObjectSize) {
            const size_t n = std::min<size_t>(req.response.size(), i.errorObjectSize - 1);
            char *out = Ptr<char>(i.errorObject).get(emuenv.mem);
            std::memcpy(out, req.response.data(), n);
            out[n] = 0;
        }
    }
    return static_cast<int>(0x82f00000u | static_cast<uint32_t>(req.status));
}

EXPORT(int, sceNpWebApiSendRequest2, int64_t requestId, Address data, uint32_t size, Ptr<SceNpWebApiResponseInformationOption> info) {
    return send_request(emuenv, requestId, data, size, info);
}

EXPORT(int, sceNpWebApiSendRequest, int64_t requestId, Address data, uint32_t size) {
    return send_request(emuenv, requestId, data, size, Ptr<SceNpWebApiResponseInformationOption>());
}

EXPORT(int, sceNpWebApiSendMultipartRequest) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWebApiSendMultipartRequest2) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWebApiReadData, int64_t requestId, Address buffer, uint32_t size) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    const auto it = s.requests.find(requestId);
    if (it == s.requests.end())
        return RET_ERROR(SCE_NP_WEBAPI_ERROR_REQUEST_NOT_FOUND);
    auto &req = it->second;
    const size_t n = std::min<size_t>(size, req.response.size() - req.read_pos);
    if (n && buffer)
        std::memcpy(Ptr<char>(buffer).get(emuenv.mem), req.response.data() + req.read_pos, n);
    req.read_pos += n;
    return static_cast<int>(n);
}

EXPORT(int, sceNpWebApiGetHttpStatusCode, int64_t requestId, Ptr<int32_t> status) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    const auto it = s.requests.find(requestId);
    if (it == s.requests.end())
        return RET_ERROR(SCE_NP_WEBAPI_ERROR_REQUEST_NOT_FOUND);
    if (status)
        *status.get(emuenv.mem) = it->second.status;
    return 0;
}

EXPORT(int, sceNpWebApiGetHttpResponseHeaderValueLength, int64_t requestId, Address fieldName, Ptr<uint32_t> valueLength) {
    LOG_INFO("WebApi: response header {} asked for", guest_string(emuenv, fieldName));
    if (valueLength)
        *valueLength.get(emuenv.mem) = 0;
    return 0;
}

EXPORT(int, sceNpWebApiGetHttpResponseHeaderValue, int64_t requestId, Address fieldName, Address value, uint32_t valueSize) {
    if (value && valueSize)
        *Ptr<char>(value).get(emuenv.mem) = 0;
    return 0;
}

EXPORT(int, sceNpWebApiDeleteRequest, int64_t requestId) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    s.requests.erase(requestId);
    return 0;
}

EXPORT(int, sceNpWebApiAbortRequest, int64_t requestId) {
    return 0;
}

EXPORT(int, sceNpWebApiAddMultipartPart) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWebApiGetErrorCode) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWebApiGetMemoryPoolStats) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWebApiGetNpTitleId) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWebApiSetMultipartContentType) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWebApiSetNpTitleId) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpWebApiUtilityParseNpId) {
    return UNIMPLEMENTED();
}
