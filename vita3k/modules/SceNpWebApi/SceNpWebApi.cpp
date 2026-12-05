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

#include <emuenv/state.h>
#include <io/state.h>
#include <mem/ptr.h>
#include <np/basic.h>
#include <np/functions.h>
#include <np/state.h>
#include <rpcn/client.h>
#include <util/log.h>

#include <algorithm>
#include <atomic>
#include <random>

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

std::string base64_encode(const uint8_t *data, size_t size) {
    static constexpr char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < size; i += 3) {
        const uint32_t n = (data[i] << 16) | (i + 1 < size ? data[i + 1] << 8 : 0) | (i + 2 < size ? data[i + 2] : 0);
        out += table[(n >> 18) & 63];
        out += table[(n >> 12) & 63];
        out += i + 1 < size ? table[(n >> 6) & 63] : '=';
        out += i + 2 < size ? table[n & 63] : '=';
    }
    return out;
}

std::vector<uint8_t> base64_decode(std::string_view text) {
    std::vector<uint8_t> out;
    uint32_t acc = 0;
    int bits = 0;
    for (const char c : text) {
        int v;
        if (c >= 'A' && c <= 'Z')
            v = c - 'A';
        else if (c >= 'a' && c <= 'z')
            v = c - 'a' + 26;
        else if (c >= '0' && c <= '9')
            v = c - '0' + 52;
        else if (c == '+' || c == '-')
            v = 62;
        else if (c == '/' || c == '_')
            v = 63;
        else
            continue;
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>(acc >> bits));
        }
    }
    return out;
}

std::string json_escape(std::string_view s) {
    std::string out;
    for (const char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20)
                out += fmt::format("\\u{:04x}", c);
            else
                out += c;
        }
    }
    return out;
}

// The string value of a key in a flat JSON object, as the bodies games send here are
std::string json_string(std::string_view json, std::string_view key) {
    const std::string quoted = fmt::format("\"{}\"", key);
    size_t pos = json.find(quoted);
    if (pos == std::string_view::npos)
        return {};
    pos = json.find(':', pos + quoted.size());
    if (pos == std::string_view::npos)
        return {};
    pos = json.find('"', pos);
    if (pos == std::string_view::npos)
        return {};
    std::string out;
    for (size_t i = pos + 1; i < json.size() && json[i] != '"'; i++) {
        if (json[i] == '\\' && i + 1 < json.size())
            i++;
        out += json[i];
    }
    return out;
}

// What the player shows in RPCN's presence: the game status and data the game puts, kept so each put can send
// both. RPCN keeps one presence per player, with the communication id of the game.
struct OwnPresence {
    std::string status;
    std::vector<uint8_t> data;
};

OwnPresence &own_presence() {
    static OwnPresence p;
    return p;
}

np::basic::ComId title_com_id(EmuEnvState &emuenv) {
    const auto &c = emuenv.np.comm_id;
    return np::basic::com_id_from_guest(c.data, c.num);
}

std::string com_id_string(const np::basic::ComId &id) {
    return std::string(reinterpret_cast<const char *>(id.data()), strnlen(reinterpret_cast<const char *>(id.data()), id.size()));
}

void send_presence(EmuEnvState &emuenv) {
    const auto &own = own_presence();
    rpcn::Presence p;
    p.com_id = title_com_id(emuenv);
    p.title = emuenv.current_app_title;
    p.status = own.status;
    p.data = own.data;
    rpcn_set_presence(emuenv.np.rpcn, p);
}

// The PSN npId of a player as WebAPI shows it: base64 of "<online id>@<domain>"
std::string web_npid(const std::string &online_id) {
    const std::string s = online_id + "@a1.vita3k";
    return base64_encode(reinterpret_cast<const uint8_t *>(s.data()), s.size());
}

// userProfile friendList: the friends from RPCN; with filter=incontext only those in this game
std::string friend_list(EmuEnvState &emuenv, const std::string &path) {
    const bool in_context = path.find("filter=incontext") != std::string::npos;
    const bool online_only = path.find("filter=online") != std::string::npos;
    const auto friends = emuenv.np.rpcn.active && emuenv.np.rpcn.friends ? emuenv.np.rpcn.friends->list() : std::vector<np::basic::FriendSnapshot>{};
    const auto com_id = title_com_id(emuenv);
    std::string items;
    size_t count = 0;
    for (const auto &f : friends) {
        const bool here = f.online && f.presence.com_id == com_id;
        if ((in_context && !here) || (online_only && !f.online))
            continue;
        // Minecraft reads the game status and data of a friend in this game from incontextInfoList only
        const std::string status = fmt::format(R"json("onlineStatus":"{}")json", f.online ? "online" : "offline");
        std::string primary = status;
        std::string in_context;
        if (here) {
            const std::string game = fmt::format(R"json(,"platform":"PSVITA","gameTitleInfo":{{"npTitleId":"{}","titleName":"{}"}},"gameStatus":"{}")json",
                emuenv.io.title_id + "_00", json_escape(f.presence.title), json_escape(f.presence.status));
            primary += game;
            std::string entry = status + game;
            if (!f.presence.data.empty())
                entry += fmt::format(R"json(,"gameData":"{}")json", base64_encode(f.presence.data.data(), f.presence.data.size()));
            in_context = fmt::format(R"json(,"incontextInfoList":[{{{}}}])json", entry);
        }
        if (!items.empty())
            items += ',';
        // Like PSN: presenceType=incontext answers with incontextInfoList only, the others with primaryInfo. Minecraft
        // parses both into the same structure, and primaryInfo (without game data) clears the game data again.
        const bool want_in_context = path.find("presenceType=incontext") != std::string::npos;
        const std::string presence_body = want_in_context ? in_context : fmt::format(R"json(,"primaryInfo":{{{}}})json", primary);
        items += fmt::format(R"json({{"onlineId":"{}","npId":"{}","region":"cz","avatarUrl":"","presence":{{"onlineStatus":"{}"{}}}}})json",
            json_escape(f.npid), web_npid(f.npid), f.online ? "online" : "offline", presence_body);
        count++;
    }
    return fmt::format(R"json({{"friendList":[{}],"start":0,"size":{},"totalResults":{}}})json", items, count, count);
}

std::atomic<uint32_t> next_session = 1;

// The answer to a request: the status and the body
void answer(EmuEnvState &emuenv, Request &req, const std::string &body) {
    LOG_INFO("WebApi: {} {} {}{}{}", method_name(req.method), req.api_group, req.path,
        req.content_type.empty() ? "" : " (" + req.content_type + ")",
        body.empty() || req.content_type.starts_with("multipart") ? "" : "\n    body: " + body);
    const std::string &path = req.path;
    req.status = 200;
    req.response.clear();
    if (req.api_group == "userProfile" && path.find("/presence/gameStatus") != std::string::npos && req.method == 2) {
        own_presence().status = json_string(body, "gameStatus");
        send_presence(emuenv);
        req.status = 204;
    } else if (req.api_group == "userProfile" && path.find("/presence/gameData") != std::string::npos && req.method == 2) {
        own_presence().data = base64_decode(json_string(body, "gameData"));
        LOG_INFO("WebApi: game data of {} bytes in the presence", own_presence().data.size());
        send_presence(emuenv);
        req.status = 204;
    } else if (req.api_group == "userProfile" && path.find("/presence/gameData") != std::string::npos && req.method == 3) {
        own_presence().data.clear();
        send_presence(emuenv);
        req.status = 204;
    } else if (req.api_group == "userProfile" && path.find("/friendList") != std::string::npos && req.method == 0) {
        req.response = friend_list(emuenv, path);
        LOG_INFO("WebApi: friend list {}", req.response);
    } else if (req.api_group == "sessionInvitation" && path == "/v1/sessions/" && req.method == 1) {
        // Sessions are not stored anywhere yet; the game gets an id so hosting goes on
        // PSN session ids are UUIDs, and Minecraft keeps one in its game data, so the id looks like one
        const uint32_t n = next_session++;
        const uint64_t r = (static_cast<uint64_t>(std::random_device{}()) << 32) ^ std::random_device{}();
        req.response = fmt::format(R"json({{"sessionId":"{:08X}-{:04X}-4{:03X}-8{:03X}-{:012X}"}})json",
            static_cast<uint32_t>(r), n & 0xFFFF, static_cast<uint32_t>(r >> 32) & 0xFFF, static_cast<uint32_t>(r >> 44) & 0xFFF, r & 0xFFFFFFFFFFFFull);
        LOG_INFO("WebApi: session created: {}", req.response);
    } else if (req.api_group == "sessionInvitation" && path.starts_with("/v1/sessions/") && path.ends_with("/members") && (req.method == 1 || req.method == 3)) {
        // Joining or leaving a session; nothing is stored, the room does the work
        req.status = 204;
    } else {
        req.status = 404;
        req.response = R"json({"error":{"code":2105356,"message":"Not found (Vita3K)"}})json";
        LOG_WARN("WebApi: no answer for {} {} {}", method_name(req.method), req.api_group, path);
    }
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
    answer(emuenv, req, body);
    if (req.status < 400) {
        if (info) {
            info.get(emuenv.mem)->httpStatus = req.status;
            info.get(emuenv.mem)->responseDataSize = static_cast<uint32_t>(req.response.size());
        }
        return 0;
    }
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

// (const char *jsonNpId, SceNpId *npId): the npId of a WebAPI answer, base64 of "<online id>@<domain>"
EXPORT(int, sceNpWebApiUtilityParseNpId, Address jsonNpId, Ptr<np::SceNpId> npId) {
    if (!jsonNpId || !npId)
        return RET_ERROR(SCE_NP_WEBAPI_ERROR_INVALID_ARGUMENT);
    const auto decoded = base64_decode(guest_string(emuenv, jsonNpId, 256));
    std::string online_id(decoded.begin(), decoded.end());
    online_id = online_id.substr(0, online_id.find('@'));
    auto &id = *npId.get(emuenv.mem);
    std::memset(&id, 0, sizeof(id));
    std::memcpy(id.handle.data, online_id.data(), std::min(online_id.size(), sizeof(id.handle.data)));
    LOG_INFO("WebApi: parsed npId {}", online_id);
    return 0;
}
