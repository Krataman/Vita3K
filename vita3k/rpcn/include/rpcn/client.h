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

#include <rpcn/types.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace rpcn {

using Bytes = std::vector<uint8_t>;

// Turns the password typed by the user into the one sent to the server.
// Same derivation as RPCS3, so one RPCN account works in both emulators.
std::string derive_password(std::string_view password);

// "host" or "host:port"
std::optional<std::pair<std::string, uint16_t>> parse_host(std::string_view host);

// Little endian reader for reply payloads
class Reader {
public:
    explicit Reader(const Bytes &data, size_t offset = 0)
        : data(data)
        , pos(offset) {}

    template <typename T>
    T get() {
        if (error || pos + sizeof(T) > data.size()) {
            error = true;
            return T{};
        }
        T value{};
        for (size_t i = 0; i < sizeof(T); i++)
            value |= static_cast<T>(static_cast<uint64_t>(data[pos + i]) << (8 * i));
        pos += sizeof(T);
        return value;
    }

    std::string get_string(bool allow_empty);
    Bytes get_rawdata();
    Bytes get_bytes(size_t size);
    bool is_error() const { return error; }

private:
    const Bytes &data;
    size_t pos;
    bool error = false;
};

class Writer {
public:
    template <typename T>
    void put(T value) {
        for (size_t i = 0; i < sizeof(T); i++)
            data.push_back(static_cast<uint8_t>(static_cast<uint64_t>(value) >> (8 * i)));
    }
    void put_string(std::string_view str);
    void put_rawdata(const Bytes &raw);
    Bytes data;
};

// Address of a player for P2P, as RPCN reports it (IPv4 only for now)
struct SignalingAddr {
    uint32_t ip = 0; // network byte order
    uint16_t port = 0; // host byte order
};

// Parses RPCN's protobuf SignalingAddr { bytes ip = 1; uint16 { uint32 value = 1 } port = 2; }
std::optional<SignalingAddr> parse_signaling_addr(const uint8_t *data, size_t size);

// Parses the SignalingHelper notification: rawdata of MatchingSignalingInfo { string npid = 1; SignalingAddr addr = 2; }
bool parse_signaling_helper(const Bytes &notification, std::string &npid, SignalingAddr &addr);

// What a player shows to friends: the game (communication id and title) and its own status and data
struct Presence {
    std::array<uint8_t, 12> com_id{}; // e.g. "NPWR02031_00", all zero when not in a game
    std::string title;
    std::string status;
    std::string comment;
    Bytes data;
};

struct FriendInfo {
    std::string npid;
    bool online = false;
    Presence presence;
};

// Friend notifications. FriendNew and FriendStatus carry the online flag, FriendLost and FriendQuery only the NPID.
bool parse_friend_new(const Bytes &notification, std::string &npid, bool &online);
bool parse_friend_status(const Bytes &notification, std::string &npid, bool &online);
bool parse_friend_npid(const Bytes &notification, std::string &npid);
bool parse_friend_presence(const Bytes &notification, std::string &npid, Presence &presence);

// A message between players (RPCN SendMessage / MessageReceived, protobuf MessageDetails)
struct Message {
    std::string com_id; // "NPWR02031_00"
    std::string subject;
    std::string body;
    Bytes data;
};
bool parse_message_received(const Bytes &notification, std::string &from, Message &message);

struct LoginInfo {
    std::string online_name;
    std::string avatar_url;
    int64_t user_id = 0;
    std::vector<FriendInfo> friends;
    std::vector<std::string> requests_sent;
    std::vector<std::string> requests_received;
    std::vector<std::string> blocked;
};

class Client {
public:
    using NotificationHandler = std::function<void(NotificationType, const Bytes &)>;

    Client();
    ~Client();
    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;

    // Opens the TLS connection and checks the protocol version announced by the server
    State connect(std::string_view host);
    // password must already be derived with derive_password()
    State login(std::string_view npid, std::string_view password, std::string_view token, LoginInfo *info = nullptr);
    ErrorType create_account(std::string_view npid, std::string_view password, std::string_view online_name, std::string_view avatar_url, std::string_view email);
    void disconnect();

    // Asks RPCN where another signed in player can be reached for P2P
    std::optional<SignalingAddr> request_signaling_infos(std::string_view npid);
    // Shows a presence to the friends of the signed in player. Waits for the reply.
    bool set_presence(const Presence &presence);
    // Sends a message to friends. Waits for the reply.
    bool send_message(const Message &message, const std::vector<std::string> &npids);
    // IPv4 address of the server (network byte order), for the UDP signaling helper on port 3657
    uint32_t server_ipv4() const { return server_ip; }

    bool is_connected() const { return connected; }
    bool is_logged_in() const { return logged_in; }
    uint32_t server_protocol_version() const { return server_version; }

    // Sends a request and waits for the matching reply. The reply starts with the ErrorType byte.
    std::optional<Bytes> request(CommandType command, const Bytes &payload, std::chrono::milliseconds timeout = std::chrono::seconds(10));

    // Called from the network thread, must not block
    void set_notification_handler(NotificationHandler handler);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;

    std::atomic<bool> connected = false;
    std::atomic<bool> logged_in = false;
    std::atomic<uint32_t> server_version = 0;
    std::atomic<uint32_t> server_ip = 0;
    std::atomic<uint64_t> next_packet_id = 1;

    std::mutex replies_mutex;
    std::condition_variable replies_cv;
    std::map<uint64_t, Bytes> replies;
    std::set<uint64_t> pending_requests; // replies to anything else (timed out requests) are dropped
    bool server_info_received = false;

    std::mutex handler_mutex;
    NotificationHandler notification_handler;

    std::thread io_thread;
    std::atomic<bool> stop_io = false;

    void io_loop();
    bool handle_packet(const uint8_t *header, Bytes &&body);
    void shutdown_connection();
};

} // namespace rpcn
