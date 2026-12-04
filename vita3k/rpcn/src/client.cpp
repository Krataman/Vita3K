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

// RPCN client. The protocol follows RPCS3's rpcn_client (GPL-2.0), rewritten on top of OpenSSL.
// All socket and TLS work happens on one thread: OpenSSL does not allow SSL_read and SSL_write
// on the same connection from two threads, so outgoing packets are queued for that thread.

#include <rpcn/client.h>

#include <util/log.h>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>

#include <cstring>
#include <deque>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_t = SOCKET;
static constexpr socket_t INVALID_SOCK = INVALID_SOCKET;
static int poll_socket(pollfd *fds, unsigned long count, int timeout) { return WSAPoll(fds, count, timeout); }
static void close_socket(socket_t s) { closesocket(s); }
static bool set_nonblocking(socket_t s) {
    u_long on = 1;
    return ioctlsocket(s, FIONBIO, &on) == 0;
}
static bool connect_in_progress() { return WSAGetLastError() == WSAEWOULDBLOCK; }
#else
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
using socket_t = int;
static constexpr socket_t INVALID_SOCK = -1;
static int poll_socket(pollfd *fds, nfds_t count, int timeout) { return poll(fds, count, timeout); }
static void close_socket(socket_t s) { close(s); }
static bool set_nonblocking(socket_t s) {
    const int flags = fcntl(s, F_GETFL, 0);
    return flags != -1 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
}
static bool connect_in_progress() { return errno == EINPROGRESS; }
#endif

namespace rpcn {

namespace {

constexpr auto CONNECT_TIMEOUT = std::chrono::seconds(5);
constexpr auto HANDSHAKE_TIMEOUT = std::chrono::seconds(10);
constexpr auto SERVER_INFO_TIMEOUT = std::chrono::seconds(10);
constexpr int IDLE_POLL_MS = 10;

std::string ssl_error_string() {
    const unsigned long err = ERR_get_error();
    if (err == 0)
        return "unknown error";
    char buf[256];
    ERR_error_string_n(err, buf, sizeof(buf));
    return buf;
}

uint32_t read_le32(const uint8_t *p) {
    return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t read_le64(const uint8_t *p) {
    return read_le32(p) | (static_cast<uint64_t>(read_le32(p + 4)) << 32);
}

Bytes forge_packet(CommandType command, uint64_t packet_id, const Bytes &payload) {
    Writer w;
    w.put<uint8_t>(static_cast<uint8_t>(PacketType::Request));
    w.put<uint16_t>(static_cast<uint16_t>(command));
    w.put<uint32_t>(static_cast<uint32_t>(HEADER_SIZE + payload.size()));
    w.put<uint64_t>(packet_id);
    w.data.insert(w.data.end(), payload.begin(), payload.end());
    return std::move(w.data);
}

} // namespace

std::string Reader::get_string(bool allow_empty) {
    std::string result;
    while (pos < data.size() && data[pos] != 0)
        result.push_back(static_cast<char>(data[pos++]));
    if (pos >= data.size()) {
        error = true;
        return {};
    }
    pos++; // terminating 0
    if (!allow_empty && result.empty())
        error = true;
    return result;
}

Bytes Reader::get_bytes(size_t size) {
    if (error || pos + size > data.size()) {
        error = true;
        return {};
    }
    Bytes result(data.begin() + pos, data.begin() + pos + size);
    pos += size;
    return result;
}

Bytes Reader::get_rawdata() {
    const uint32_t size = get<uint32_t>();
    return get_bytes(size);
}

void Writer::put_string(std::string_view str) {
    data.insert(data.end(), str.begin(), str.end());
    data.push_back(0);
}

void Writer::put_rawdata(const Bytes &raw) {
    put<uint32_t>(static_cast<uint32_t>(raw.size()));
    data.insert(data.end(), raw.begin(), raw.end());
}

std::string derive_password(std::string_view password) {
    // Salt, iteration count and digest are the ones RPCS3 uses (rpcn_settings_dialog.cpp)
    static constexpr std::string_view salt = "No matter where you go, everybody's connected.";
    uint8_t digest[32];
    if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
            reinterpret_cast<const unsigned char *>(salt.data()), static_cast<int>(salt.size()),
            200'000, EVP_sha3_256(), sizeof(digest), digest)
        != 1) {
        LOG_ERROR("RPCN: password derivation failed: {}", ssl_error_string());
        return {};
    }
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    for (const uint8_t b : digest) {
        result.push_back(hex[b >> 4]);
        result.push_back(hex[b & 15]);
    }
    return result;
}

std::optional<std::pair<std::string, uint16_t>> parse_host(std::string_view host) {
    if (host.empty())
        return std::nullopt;
    const size_t colon = host.rfind(':');
    if (colon == std::string_view::npos)
        return std::make_pair(std::string(host), DEFAULT_PORT);
    const std::string_view port_str = host.substr(colon + 1);
    if (colon == 0 || port_str.empty() || port_str.size() > 5)
        return std::nullopt;
    uint32_t port = 0;
    for (const char c : port_str) {
        if (c < '0' || c > '9')
            return std::nullopt;
        port = port * 10 + (c - '0');
    }
    if (port == 0 || port > 65535)
        return std::nullopt;
    return std::make_pair(std::string(host.substr(0, colon)), static_cast<uint16_t>(port));
}

const char *to_string(State state) {
    switch (state) {
    case State::Ok: return "OK";
    case State::InvalidInput: return "invalid server address";
    case State::TlsError: return "TLS error";
    case State::ResolveFailed: return "could not resolve the server address";
    case State::ConnectFailed: return "could not connect to the server";
    case State::Disconnected: return "disconnected";
    case State::ProtocolMismatch: return "server protocol version does not match";
    case State::Timeout: return "server did not answer in time";
    case State::LoginFailed: return "login failed";
    case State::AlreadyLoggedIn: return "account is already logged in elsewhere";
    case State::InvalidUsername: return "unknown username";
    case State::InvalidPassword: return "wrong password";
    case State::InvalidToken: return "wrong or missing token";
    }
    return "unknown";
}

const char *to_string(ErrorType error) {
    switch (error) {
    case ErrorType::NoError: return "no error";
    case ErrorType::Malformed: return "malformed request";
    case ErrorType::Invalid: return "invalid request";
    case ErrorType::InvalidInput: return "invalid input";
    case ErrorType::TooSoon: return "too soon";
    case ErrorType::LoginError: return "login error";
    case ErrorType::LoginAlreadyLoggedIn: return "already logged in";
    case ErrorType::LoginInvalidUsername: return "invalid username";
    case ErrorType::LoginInvalidPassword: return "invalid password";
    case ErrorType::LoginInvalidToken: return "invalid token";
    case ErrorType::CreationError: return "account creation error";
    case ErrorType::CreationExistingUsername: return "username already exists";
    case ErrorType::CreationBannedEmailProvider: return "email provider is banned";
    case ErrorType::CreationExistingEmail: return "email already registered";
    case ErrorType::Unauthorized: return "unauthorized";
    case ErrorType::DbFail: return "server database error";
    case ErrorType::EmailFail: return "server email error";
    case ErrorType::NotFound: return "not found";
    case ErrorType::Blocked: return "blocked";
    case ErrorType::AlreadyFriend: return "already friends";
    case ErrorType::Unsupported: return "unsupported";
    default: return "error";
    }
}

struct Client::Impl {
    socket_t sock = INVALID_SOCK;
    SSL_CTX *ctx = nullptr;
    SSL *ssl = nullptr;

    std::mutex out_mutex;
    std::deque<Bytes> outgoing;
    size_t out_offset = 0;

    Bytes incoming;

    void close() {
        if (ssl) {
            SSL_shutdown(ssl);
            SSL_free(ssl);
            ssl = nullptr;
        }
        if (ctx) {
            SSL_CTX_free(ctx);
            ctx = nullptr;
        }
        if (sock != INVALID_SOCK) {
            close_socket(sock);
            sock = INVALID_SOCK;
        }
        std::lock_guard lock(out_mutex);
        outgoing.clear();
        out_offset = 0;
        incoming.clear();
    }
};

Client::Client()
    : impl(std::make_unique<Impl>()) {
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
}

Client::~Client() {
    disconnect();
#ifdef _WIN32
    WSACleanup();
#endif
}

void Client::set_notification_handler(NotificationHandler handler) {
    std::lock_guard lock(handler_mutex);
    notification_handler = std::move(handler);
}

State Client::connect(std::string_view host) {
    disconnect();

    const auto host_port = parse_host(host);
    if (!host_port)
        return State::InvalidInput;
    const auto &[hostname, port] = *host_port;

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *res = nullptr;
    if (getaddrinfo(hostname.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) {
        LOG_ERROR("RPCN: could not resolve {}", hostname);
        return State::ResolveFailed;
    }
    sockaddr_in addr{};
    std::memcpy(&addr, res->ai_addr, sizeof(addr));
    freeaddrinfo(res);
    server_ip = addr.sin_addr.s_addr;

    impl->sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (impl->sock == INVALID_SOCK || !set_nonblocking(impl->sock)) {
        impl->close();
        return State::ConnectFailed;
    }
    const int one = 1;
    setsockopt(impl->sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&one), sizeof(one));

    if (::connect(impl->sock, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0) {
        if (!connect_in_progress()) {
            impl->close();
            return State::ConnectFailed;
        }
        pollfd pfd{ impl->sock, POLLOUT, 0 };
        const int ready = poll_socket(&pfd, 1, static_cast<int>(std::chrono::milliseconds(CONNECT_TIMEOUT).count()));
        int so_error = 0;
        socklen_t len = sizeof(so_error);
        getsockopt(impl->sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&so_error), &len);
        if (ready <= 0 || so_error != 0) {
            LOG_ERROR("RPCN: could not connect to {}:{}", hostname, port);
            impl->close();
            return ready == 0 ? State::Timeout : State::ConnectFailed;
        }
    }

    impl->ctx = SSL_CTX_new(TLS_client_method());
    if (!impl->ctx) {
        LOG_ERROR("RPCN: SSL_CTX_new failed: {}", ssl_error_string());
        impl->close();
        return State::TlsError;
    }
    // RPCN servers use self-signed certificates, RPCS3 does not verify them either
    SSL_CTX_set_verify(impl->ctx, SSL_VERIFY_NONE, nullptr);
    impl->ssl = SSL_new(impl->ctx);
    if (!impl->ssl || SSL_set_fd(impl->ssl, static_cast<int>(impl->sock)) != 1) {
        LOG_ERROR("RPCN: SSL setup failed: {}", ssl_error_string());
        impl->close();
        return State::TlsError;
    }
    SSL_set_mode(impl->ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    SSL_set_tlsext_host_name(impl->ssl, hostname.c_str());

    const auto handshake_deadline = std::chrono::steady_clock::now() + HANDSHAKE_TIMEOUT;
    for (;;) {
        const int ret = SSL_connect(impl->ssl);
        if (ret == 1)
            break;
        const int err = SSL_get_error(impl->ssl, ret);
        const auto now = std::chrono::steady_clock::now();
        if ((err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) || now >= handshake_deadline) {
            LOG_ERROR("RPCN: TLS handshake with {}:{} failed: {}", hostname, port, ssl_error_string());
            impl->close();
            return State::TlsError;
        }
        pollfd pfd{ impl->sock, static_cast<short>(err == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT), 0 };
        poll_socket(&pfd, 1, 100);
    }

    {
        std::lock_guard lock(replies_mutex);
        server_info_received = false;
        replies.clear();
        pending_requests.clear();
    }
    server_version = 0;
    stop_io = false;
    connected = true;
    io_thread = std::thread([this] { io_loop(); });

    {
        std::unique_lock lock(replies_mutex);
        if (!replies_cv.wait_for(lock, SERVER_INFO_TIMEOUT, [this] { return server_info_received || !connected; })) {
            lock.unlock();
            disconnect();
            return State::Timeout;
        }
        if (!server_info_received) {
            lock.unlock();
            disconnect();
            return State::Disconnected;
        }
    }

    if (server_version != PROTOCOL_VERSION) {
        LOG_ERROR("RPCN: server protocol version is {}, expected {}", server_version.load(), PROTOCOL_VERSION);
        disconnect();
        return State::ProtocolMismatch;
    }

    LOG_INFO("RPCN: connected to {}:{}", hostname, port);
    return State::Ok;
}

void Client::shutdown_connection() {
    stop_io = true;
    if (io_thread.joinable())
        io_thread.join();
    impl->close();
    connected = false;
    logged_in = false;
    replies_cv.notify_all();
}

void Client::disconnect() {
    if (connected && logged_in)
        request(CommandType::Terminate, {}, std::chrono::seconds(1));
    shutdown_connection();
}

std::optional<Bytes> Client::request(CommandType command, const Bytes &payload, std::chrono::milliseconds timeout) {
    if (!connected)
        return std::nullopt;

    const uint64_t packet_id = next_packet_id++;
    {
        std::lock_guard lock(replies_mutex);
        pending_requests.insert(packet_id);
    }
    {
        std::lock_guard lock(impl->out_mutex);
        impl->outgoing.push_back(forge_packet(command, packet_id, payload));
    }

    std::unique_lock lock(replies_mutex);
    replies_cv.wait_for(lock, timeout, [&] { return replies.contains(packet_id) || !connected; });
    pending_requests.erase(packet_id);
    const auto it = replies.find(packet_id);
    if (it == replies.end()) {
        LOG_WARN("RPCN: no reply to command {}", static_cast<int>(command));
        return std::nullopt;
    }
    Bytes reply = std::move(it->second);
    replies.erase(it);
    return reply;
}

bool Client::handle_packet(const uint8_t *header, Bytes &&body) {
    const auto type = static_cast<PacketType>(header[0]);
    const auto command = static_cast<uint16_t>(header[1] | (header[2] << 8));
    const uint64_t packet_id = read_le64(header + 7);

    switch (type) {
    case PacketType::Reply: {
        if (body.empty()) {
            LOG_ERROR("RPCN: reply to command {} has no result", command);
            return false;
        }
        std::lock_guard lock(replies_mutex);
        if (!pending_requests.contains(packet_id)) {
            LOG_DEBUG("RPCN: dropping late reply to command {}", command);
            return true;
        }
        replies[packet_id] = std::move(body);
        replies_cv.notify_all();
        return true;
    }
    case PacketType::Notification: {
        std::lock_guard lock(handler_mutex);
        if (notification_handler)
            notification_handler(static_cast<NotificationType>(command), body);
        else
            LOG_DEBUG("RPCN: unhandled notification {}", command);
        return true;
    }
    case PacketType::ServerInfo: {
        if (body.size() < 4) {
            LOG_ERROR("RPCN: malformed server info");
            return false;
        }
        server_version = read_le32(body.data());
        std::lock_guard lock(replies_mutex);
        server_info_received = true;
        replies_cv.notify_all();
        return true;
    }
    default:
        LOG_ERROR("RPCN: unexpected packet type {}", header[0]);
        return false;
    }
}

void Client::io_loop() {
    Impl &io = *impl;
    uint8_t buf[16384];

    while (!stop_io) {
        bool progress = false;
        bool want_write = false;

        {
            std::lock_guard lock(io.out_mutex);
            while (!io.outgoing.empty()) {
                const Bytes &front = io.outgoing.front();
                const int n = SSL_write(io.ssl, front.data() + io.out_offset, static_cast<int>(front.size() - io.out_offset));
                if (n > 0) {
                    progress = true;
                    io.out_offset += n;
                    if (io.out_offset == front.size()) {
                        io.outgoing.pop_front();
                        io.out_offset = 0;
                    }
                    continue;
                }
                const int err = SSL_get_error(io.ssl, n);
                if (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ) {
                    want_write = err == SSL_ERROR_WANT_WRITE;
                    break;
                }
                LOG_ERROR("RPCN: write failed: {}", ssl_error_string());
                goto fail;
            }
        }

        // The server often sends an error reply and closes right after it, so packets already
        // received are processed before the connection is torn down.
        bool closed = false;
        for (;;) {
            const int n = SSL_read(io.ssl, buf, sizeof(buf));
            if (n > 0) {
                progress = true;
                io.incoming.insert(io.incoming.end(), buf, buf + n);
                continue;
            }
            const int err = SSL_get_error(io.ssl, n);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
                break;
            if (err == SSL_ERROR_ZERO_RETURN || err == SSL_ERROR_SYSCALL)
                LOG_INFO("RPCN: server closed the connection");
            else
                LOG_ERROR("RPCN: read failed: {}", ssl_error_string());
            closed = true;
            break;
        }

        while (io.incoming.size() >= HEADER_SIZE) {
            const uint32_t size = read_le32(io.incoming.data() + 3);
            if (size < HEADER_SIZE || size > MAX_PACKET_SIZE) {
                LOG_ERROR("RPCN: invalid packet size {}", size);
                goto fail;
            }
            if (io.incoming.size() < size)
                break;
            uint8_t header[HEADER_SIZE];
            std::memcpy(header, io.incoming.data(), HEADER_SIZE);
            Bytes body(io.incoming.begin() + HEADER_SIZE, io.incoming.begin() + size);
            io.incoming.erase(io.incoming.begin(), io.incoming.begin() + size);
            if (!handle_packet(header, std::move(body)))
                goto fail;
        }

        if (closed)
            goto fail;

        if (!progress) {
            pollfd pfd{ io.sock, static_cast<short>(POLLIN | (want_write ? POLLOUT : 0)), 0 };
            poll_socket(&pfd, 1, IDLE_POLL_MS);
        }
    }
    return;

fail:
    connected = false;
    logged_in = false;
    replies_cv.notify_all();
}

State Client::login(std::string_view npid, std::string_view password, std::string_view token, LoginInfo *info) {
    if (npid.empty())
        return State::InvalidUsername;
    if (password.empty())
        return State::InvalidPassword;

    Writer w;
    w.put_string(npid);
    w.put_string(password);
    w.put_string(token);

    const auto reply = request(CommandType::Login, w.data);
    if (!reply)
        return connected ? State::Timeout : State::Disconnected;

    Reader r(*reply);
    const auto error = static_cast<ErrorType>(r.get<uint8_t>());
    switch (error) {
    case ErrorType::NoError: break;
    case ErrorType::LoginAlreadyLoggedIn: return State::AlreadyLoggedIn;
    case ErrorType::LoginInvalidUsername: return State::InvalidUsername;
    case ErrorType::LoginInvalidPassword: return State::InvalidPassword;
    case ErrorType::LoginInvalidToken: return State::InvalidToken;
    default:
        LOG_ERROR("RPCN: login failed: {}", to_string(error));
        return State::LoginFailed;
    }

    LoginInfo parsed;
    parsed.online_name = r.get_string(false);
    parsed.avatar_url = r.get_string(false);
    parsed.user_id = r.get<int64_t>();

    const uint32_t friend_count = r.get<uint32_t>();
    for (uint32_t i = 0; i < friend_count && !r.is_error(); i++) {
        FriendInfo f;
        f.npid = r.get_string(false);
        f.online = r.get<uint8_t>() != 0;
        const Bytes com_id = r.get_bytes(f.presence.com_id.size());
        std::copy_n(com_id.begin(), std::min(com_id.size(), f.presence.com_id.size()), f.presence.com_id.begin());
        f.presence.title = r.get_string(true);
        f.presence.status = r.get_string(true);
        f.presence.comment = r.get_string(true);
        f.presence.data = r.get_rawdata();
        parsed.friends.push_back(std::move(f));
    }
    for (auto *list : { &parsed.requests_sent, &parsed.requests_received, &parsed.blocked }) {
        const uint32_t count = r.get<uint32_t>();
        for (uint32_t i = 0; i < count && !r.is_error(); i++)
            list->push_back(r.get_string(false));
    }

    if (r.is_error()) {
        LOG_ERROR("RPCN: malformed login reply");
        disconnect();
        return State::Disconnected;
    }

    logged_in = true;
    LOG_INFO("RPCN: logged in as {} ({}), {} friends", npid, parsed.online_name, parsed.friends.size());
    if (info)
        *info = std::move(parsed);
    return State::Ok;
}

ErrorType Client::create_account(std::string_view npid, std::string_view password, std::string_view online_name, std::string_view avatar_url, std::string_view email) {
    Writer w;
    w.put_string(npid);
    w.put_string(password);
    w.put_string(online_name);
    w.put_string(avatar_url);
    w.put_string(email);

    const auto reply = request(CommandType::Create, w.data);
    if (!reply)
        return ErrorType::CreationError;
    const auto error = static_cast<ErrorType>((*reply)[0]);
    if (error == ErrorType::NoError)
        LOG_INFO("RPCN: account {} created", npid);
    else
        LOG_ERROR("RPCN: account creation failed: {}", to_string(error));
    return error;
}

namespace {

// Minimal protobuf reading: varints and length-delimited fields are all RPCN's signaling messages use
bool read_varint(const uint8_t *&p, const uint8_t *end, uint64_t &value) {
    value = 0;
    for (int shift = 0; shift < 64 && p < end; shift += 7) {
        const uint8_t b = *p++;
        value |= static_cast<uint64_t>(b & 0x7F) << shift;
        if (!(b & 0x80))
            return true;
    }
    return false;
}

// Calls on_field(field number, wire type, data, size or varint value) for every field
template <typename F>
bool for_each_field(const uint8_t *p, size_t size, F on_field) {
    const uint8_t *end = p + size;
    while (p < end) {
        uint64_t key;
        if (!read_varint(p, end, key))
            return false;
        const uint32_t field = static_cast<uint32_t>(key >> 3);
        const uint32_t wire = static_cast<uint32_t>(key & 7);
        if (wire == 0) {
            uint64_t value;
            if (!read_varint(p, end, value))
                return false;
            on_field(field, wire, nullptr, value);
        } else if (wire == 2) {
            uint64_t len;
            if (!read_varint(p, end, len) || len > static_cast<uint64_t>(end - p))
                return false;
            on_field(field, wire, p, len);
            p += len;
        } else {
            return false; // not used by these messages
        }
    }
    return true;
}

} // namespace

std::optional<SignalingAddr> parse_signaling_addr(const uint8_t *data, size_t size) {
    SignalingAddr addr;
    bool has_ip = false;
    const bool ok = for_each_field(data, size, [&](uint32_t field, uint32_t wire, const uint8_t *value, uint64_t len) {
        if (field == 1 && wire == 2 && len == 4) {
            std::memcpy(&addr.ip, value, 4);
            has_ip = true;
        } else if (field == 2 && wire == 2) {
            for_each_field(value, len, [&](uint32_t inner, uint32_t inner_wire, const uint8_t *, uint64_t v) {
                if (inner == 1 && inner_wire == 0)
                    addr.port = static_cast<uint16_t>(v);
            });
        }
    });
    if (!ok || !has_ip)
        return std::nullopt;
    return addr;
}

bool parse_signaling_helper(const Bytes &notification, std::string &npid, SignalingAddr &addr) {
    Reader r(notification);
    const Bytes info = r.get_rawdata();
    if (r.is_error())
        return false;
    bool has_addr = false;
    const bool ok = for_each_field(info.data(), info.size(), [&](uint32_t field, uint32_t wire, const uint8_t *value, uint64_t len) {
        if (field == 1 && wire == 2) {
            npid.assign(reinterpret_cast<const char *>(value), len);
        } else if (field == 2 && wire == 2) {
            if (const auto parsed = parse_signaling_addr(value, len)) {
                addr = *parsed;
                has_addr = true;
            }
        }
    });
    return ok && has_addr && !npid.empty();
}

std::optional<SignalingAddr> Client::request_signaling_infos(std::string_view npid) {
    Writer w;
    w.put_string(npid);
    const auto reply = request(CommandType::RequestSignalingInfos, w.data);
    if (!reply)
        return std::nullopt;
    Reader r(*reply);
    const auto error = static_cast<ErrorType>(r.get<uint8_t>());
    if (error != ErrorType::NoError) {
        LOG_WARN("RPCN: no signaling infos for {}: {}", npid, to_string(error));
        return std::nullopt;
    }
    const Bytes data = r.get_rawdata();
    if (r.is_error())
        return std::nullopt;
    return parse_signaling_addr(data.data(), data.size());
}

bool parse_friend_new(const Bytes &notification, std::string &npid, bool &online) {
    Reader r(notification);
    online = r.get<uint8_t>() != 0;
    npid = r.get_string(false);
    return !r.is_error();
}

bool parse_friend_status(const Bytes &notification, std::string &npid, bool &online) {
    Reader r(notification);
    online = r.get<uint8_t>() != 0;
    r.get<uint64_t>(); // timestamp
    npid = r.get_string(false);
    return !r.is_error();
}

bool parse_friend_npid(const Bytes &notification, std::string &npid) {
    Reader r(notification);
    npid = r.get_string(false);
    return !r.is_error();
}

bool parse_friend_presence(const Bytes &notification, std::string &npid, Presence &presence) {
    Reader r(notification);
    npid = r.get_string(false);
    const Bytes com_id = r.get_bytes(presence.com_id.size());
    std::copy_n(com_id.begin(), std::min(com_id.size(), presence.com_id.size()), presence.com_id.begin());
    presence.title = r.get_string(true);
    presence.status = r.get_string(true);
    presence.comment = r.get_string(true);
    presence.data = r.get_rawdata();
    return !r.is_error();
}

namespace {

void put_varint(Bytes &out, uint64_t value) {
    while (value >= 0x80) {
        out.push_back(static_cast<uint8_t>(value | 0x80));
        value >>= 7;
    }
    out.push_back(static_cast<uint8_t>(value));
}

void put_pb_bytes(Bytes &out, uint32_t field, const uint8_t *data, size_t size) {
    put_varint(out, (field << 3) | 2);
    put_varint(out, size);
    out.insert(out.end(), data, data + size);
}

} // namespace

bool Client::set_presence(const Presence &presence) {
    // SetPresenceRequest { string title = 1; string status = 2; string comment = 3; bytes data = 4; }
    Bytes pb;
    put_pb_bytes(pb, 1, reinterpret_cast<const uint8_t *>(presence.title.data()), presence.title.size());
    put_pb_bytes(pb, 2, reinterpret_cast<const uint8_t *>(presence.status.data()), presence.status.size());
    put_pb_bytes(pb, 3, reinterpret_cast<const uint8_t *>(presence.comment.data()), presence.comment.size());
    put_pb_bytes(pb, 4, presence.data.data(), presence.data.size());
    Writer w;
    w.data.insert(w.data.end(), presence.com_id.begin(), presence.com_id.end());
    w.put_rawdata(pb);
    const auto reply = request(CommandType::SetPresence, w.data);
    if (!reply || reply->empty() || (*reply)[0] != static_cast<uint8_t>(ErrorType::NoError)) {
        LOG_WARN("RPCN: setting the presence failed");
        return false;
    }
    return true;
}

bool parse_message_received(const Bytes &notification, std::string &from, Message &message) {
    Reader r(notification);
    from = r.get_string(false);
    const Bytes details = r.get_rawdata();
    if (r.is_error())
        return false;
    // MessageDetails { string communicationId = 1; ... string subject = 6; string body = 7; bytes data = 8; }
    return for_each_field(details.data(), details.size(), [&](uint32_t field, uint32_t wire, const uint8_t *value, uint64_t len) {
        if (wire != 2)
            return;
        const std::string text(reinterpret_cast<const char *>(value), len);
        switch (field) {
        case 1: message.com_id = text; break;
        case 6: message.subject = text; break;
        case 7: message.body = text; break;
        case 8: message.data.assign(value, value + len); break;
        default: break;
        }
    });
}

bool Client::send_message(const Message &message, const std::vector<std::string> &npids) {
    // MessageDetails, main type 0 (data attachment) by leaving it out
    Bytes details;
    put_pb_bytes(details, 1, reinterpret_cast<const uint8_t *>(message.com_id.data()), message.com_id.size());
    put_pb_bytes(details, 6, reinterpret_cast<const uint8_t *>(message.subject.data()), message.subject.size());
    put_pb_bytes(details, 7, reinterpret_cast<const uint8_t *>(message.body.data()), message.body.size());
    put_pb_bytes(details, 8, message.data.data(), message.data.size());
    // SendMessageRequest { bytes message = 1; repeated string npids = 2; }
    Bytes pb;
    put_pb_bytes(pb, 1, details.data(), details.size());
    for (const auto &npid : npids)
        put_pb_bytes(pb, 2, reinterpret_cast<const uint8_t *>(npid.data()), npid.size());
    Writer w;
    w.put_rawdata(pb);
    const auto reply = request(CommandType::SendMessage, w.data);
    if (!reply || reply->empty() || (*reply)[0] != static_cast<uint8_t>(ErrorType::NoError)) {
        LOG_WARN("RPCN: sending a message failed");
        return false;
    }
    return true;
}

} // namespace rpcn
