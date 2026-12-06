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

#include <np/signaling.h>

#include <rpcn/client.h>
#include <util/log.h>

#include <cstring>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_t = SOCKET;
static constexpr socket_t BAD_SOCKET = INVALID_SOCKET;
static void close_socket(socket_t s) { closesocket(s); }
static int poll_socket(pollfd *fds, unsigned long n, int timeout) { return WSAPoll(fds, n, timeout); }
static void set_nonblocking(socket_t s) {
    u_long on = 1;
    ioctlsocket(s, FIONBIO, &on);
}
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
using socket_t = int;
static constexpr socket_t BAD_SOCKET = -1;
static void close_socket(socket_t s) { close(s); }
static int poll_socket(pollfd *fds, nfds_t n, int timeout) { return poll(fds, n, timeout); }
static void set_nonblocking(socket_t s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
#endif

namespace np::signaling {

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// Packet between Vita3K instances: magic, version, command, sender NPID, sender time, echoed time, session
constexpr uint8_t MAGIC[4] = { 'V', '3', 'K', 'S' };
constexpr uint8_t VERSION = 3;
constexpr size_t NPID_SIZE = 16;
constexpr size_t PACKET_SIZE = 4 + 1 + 1 + NPID_SIZE + 8 + 8 + 4;
// Every packet on the port starts with a little-endian u16 destination vport, as in RPCS3. vport 0 carries
// signaling (subset 1) and the answers of RPCN's UDP helper (subset 0); the others are P2P socket traffic.
constexpr size_t VPORT_0_HEADER_SIZE = 3;
constexpr uint8_t SUBSET_RPCN = 0;
constexpr uint8_t SUBSET_SIGNALING = 1;

enum Command : uint8_t {
    CMD_CONNECT = 1,
    CMD_CONNECT_ACK = 2,
    CMD_PING = 3,
    CMD_PONG = 4,
    CMD_FINISHED = 5,
    CMD_PUNCH = 6, // only opens the NAT mapping towards a peer
};

constexpr auto CONNECT_REPEAT = 200ms;
constexpr auto PING_REPEAT = 500ms;
constexpr auto ADDRESS_RETRY = 2s;
constexpr auto CONNECT_TIMEOUT = 15s;
constexpr auto ACTIVE_TIMEOUT = 10s;
constexpr auto HELPER_REPEAT = 20s;
constexpr uint16_t RPCN_HELPER_PORT = 3657;

uint64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

void put_u64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++)
        p[i] = static_cast<uint8_t>(v >> (8 * i));
}

uint64_t get_u64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= static_cast<uint64_t>(p[i]) << (8 * i);
    return v;
}

sockaddr_in make_addr(uint32_t ip, uint16_t port) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = ip;
    addr.sin_port = htons(port);
    return addr;
}

} // namespace

Manager::Manager(std::shared_ptr<rpcn::Client> client_, std::string self_npid_)
    : client(std::move(client_))
    , self_npid(std::move(self_npid_)) {
    // Sessions start at a value that differs between runs, so a restarted instance is never mistaken
    // for the session it had before
    next_session = static_cast<uint32_t>(now_us()) | 1;
    socket_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == BAD_SOCKET) {
        LOG_ERROR("Signaling: cannot create the UDP socket");
        return;
    }
    const int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&one), sizeof(one));
    const sockaddr_in bind_addr = make_addr(INADDR_ANY, SIGNALING_PORT);
    if (bind(s, reinterpret_cast<const sockaddr *>(&bind_addr), sizeof(bind_addr)) != 0) {
        LOG_ERROR("Signaling: cannot bind UDP port {} (is another emulator using it?)", SIGNALING_PORT);
        close_socket(s);
        return;
    }
    set_nonblocking(s);
    sock = static_cast<intptr_t>(s);
    thread = std::thread([this] { run(); });
    LOG_INFO("Signaling: listening on UDP port {}", SIGNALING_PORT);
}

Manager::~Manager() {
    {
        // Let peers know right away instead of waiting for their timeout
        const std::lock_guard lock(mutex);
        for (const auto &[id, conn] : connections)
            if (conn.ip && (conn.we_activated || conn.peer_activated))
                send_packet(CMD_FINISHED, conn.ip, conn.port);
    }
    stop = true;
    if (thread.joinable())
        thread.join();
    if (sock != -1)
        close_socket(static_cast<socket_t>(sock));
}

void Manager::set_user_id(int64_t id) {
    user_id = id;
}

int32_t Manager::create_ctx(Address handler, Address arg) {
    const std::lock_guard lock(mutex);
    const int32_t id = next_ctx_id++;
    contexts[id] = Context{ handler, arg };
    return id;
}

bool Manager::destroy_ctx(int32_t ctx_id) {
    const std::lock_guard lock(mutex);
    if (!contexts.erase(ctx_id))
        return false;
    for (auto it = connections.begin(); it != connections.end();) {
        if (it->second.ctx_id == ctx_id) {
            if (it->second.ip)
                send_packet(CMD_FINISHED, it->second.ip, it->second.port);
            it = connections.erase(it);
        } else {
            ++it;
        }
    }
    return true;
}

Manager::Connection *Manager::find_by_npid(const std::string &npid) {
    for (auto &[id, conn] : connections)
        if (conn.npid == npid)
            return &conn;
    return nullptr;
}

std::optional<uint32_t> Manager::activate(int32_t ctx_id, const std::string &npid) {
    const std::lock_guard lock(mutex);
    if (!contexts.contains(ctx_id))
        return std::nullopt;
    Connection *conn = find_by_npid(npid);
    if (!conn) {
        Connection fresh;
        fresh.id = next_conn_id++;
        fresh.ctx_id = ctx_id;
        fresh.npid = npid;
        conn = &connections.emplace(fresh.id, fresh).first->second;
    }
    // The context that asks last owns it, e.g. Matching2 after an NpSignaling context of the same game
    conn->ctx_id = ctx_id;
    conn->we_activated = true;
    conn->local_session = next_session++;
    if (conn->status != CONN_STATUS_ACTIVE) {
        conn->status = CONN_STATUS_PENDING;
        conn->started = Clock::now();
        conn->last_sent = {};
    } else if (conn->peer_activated && !conn->mutual_reported) {
        conn->mutual_reported = true;
        queue_event(*conn, EVENT_EXT_MUTUAL_ACTIVATED);
    }
    LOG_INFO("Signaling: activating connection {} to {}", conn->id, npid);
    return conn->id;
}

bool Manager::deactivate(int32_t ctx_id, uint32_t conn_id) {
    const std::lock_guard lock(mutex);
    const auto it = connections.find(conn_id);
    if (it == connections.end() || it->second.ctx_id != ctx_id)
        return false;
    Connection &conn = it->second;
    if (conn.ip)
        send_packet(CMD_FINISHED, conn.ip, conn.port);
    conn.we_activated = false;
    conn.mutual_reported = false;
    conn.status = CONN_STATUS_INACTIVE;
    if (!conn.peer_activated)
        connections.erase(it);
    return true;
}

std::optional<ConnectionInfo> Manager::get_connection(int32_t ctx_id, uint32_t conn_id) {
    const std::lock_guard lock(mutex);
    const auto it = connections.find(conn_id);
    if (it == connections.end() || it->second.ctx_id != ctx_id)
        return std::nullopt;
    return ConnectionInfo{ it->second.status, it->second.npid, it->second.ip, it->second.port, it->second.rtt_us };
}

std::optional<uint32_t> Manager::find_connection(int32_t ctx_id, const std::string &npid) {
    const std::lock_guard lock(mutex);
    const Connection *conn = find_by_npid(npid);
    if (!conn || conn->ctx_id != ctx_id)
        return std::nullopt;
    return conn->id;
}

std::vector<PendingEvent> Manager::take_events(std::optional<int32_t> ctx_id) {
    const std::lock_guard lock(mutex);
    std::vector<PendingEvent> taken;
    std::erase_if(events, [&](const PendingEvent &e) {
        // Contexts without a handler belong to Matching2, which asks for its own
        const bool take = ctx_id ? e.ctx_id == *ctx_id : e.handler != 0;
        if (take)
            taken.push_back(e);
        return take;
    });
    return taken;
}

void Manager::queue_event(const Connection &conn, int32_t event, int32_t error) {
    const auto ctx = contexts.find(conn.ctx_id);
    if (ctx == contexts.end())
        return;
    LOG_INFO("Signaling: event {} for connection {} ({})", event, conn.id, conn.npid);
    events.push_back(PendingEvent{ conn.ctx_id, conn.id, event, error, ctx->second.handler, ctx->second.arg });
}

void Manager::on_signaling_helper(const std::string &npid, const rpcn::SignalingAddr &addr) {
    LOG_INFO("Signaling: {} is looking for us, reaching out", npid);
    const std::lock_guard lock(mutex);
    if (Connection *conn = find_by_npid(npid); conn && !conn->ip) {
        conn->ip = addr.ip;
        conn->port = addr.port;
    }
    send_packet(CMD_PUNCH, addr.ip, addr.port);
}

void Manager::send_packet(uint8_t command, uint32_t ip, uint16_t port, uint64_t echo, uint32_t session) {
    if (sock == -1 || !ip)
        return;
    uint8_t raw[VPORT_0_HEADER_SIZE + PACKET_SIZE] = { 0, 0, SUBSET_SIGNALING };
    uint8_t *packet = raw + VPORT_0_HEADER_SIZE;
    std::memcpy(packet, MAGIC, 4);
    packet[4] = VERSION;
    packet[5] = command;
    std::memcpy(packet + 6, self_npid.data(), std::min(self_npid.size(), NPID_SIZE));
    put_u64(packet + 6 + NPID_SIZE, now_us());
    put_u64(packet + 6 + NPID_SIZE + 8, echo);
    for (int i = 0; i < 4; i++)
        packet[6 + NPID_SIZE + 16 + i] = static_cast<uint8_t>(session >> (8 * i));
    send_to(raw, sizeof(raw), ip, port);
}

uint16_t Manager::port() const {
    return SIGNALING_PORT;
}

bool Manager::send_to(const uint8_t *data, size_t size, uint32_t addr, uint16_t port) {
    if (sock == -1 || !addr)
        return false;
    const sockaddr_in to = make_addr(addr, port);
    return sendto(static_cast<socket_t>(sock), reinterpret_cast<const char *>(data), static_cast<int>(size), 0, reinterpret_cast<const sockaddr *>(&to), sizeof(to)) >= 0;
}

void Manager::set_data_handler(DataHandler handler) {
    const std::lock_guard lock(handler_mutex);
    data_handler = std::move(handler);
}

void Manager::handle_packet(const uint8_t *raw, size_t raw_size, uint32_t ip, uint16_t port) {
    if (raw_size < 2)
        return;
    if (raw[0] || raw[1]) {
        // P2P socket traffic
        const std::lock_guard lock(handler_mutex);
        if (data_handler)
            data_handler(ip, port, raw, raw_size);
        return;
    }
    // The helper's answers (our address as RPCN sees it) are not needed here
    if (raw_size < VPORT_0_HEADER_SIZE || raw[2] != SUBSET_SIGNALING)
        return;
    const uint8_t *data = raw + VPORT_0_HEADER_SIZE;
    const size_t size = raw_size - VPORT_0_HEADER_SIZE;
    if (size < PACKET_SIZE || std::memcmp(data, MAGIC, 4) != 0 || data[4] != VERSION)
        return; // also drops the answers of RPCN's UDP helper, which carry nothing needed here
    const uint8_t command = data[5];
    const std::string npid(reinterpret_cast<const char *>(data + 6), strnlen(reinterpret_cast<const char *>(data + 6), NPID_SIZE));
    const uint64_t sent = get_u64(data + 6 + NPID_SIZE);
    const uint64_t echo = get_u64(data + 6 + NPID_SIZE + 8);
    uint32_t session = 0;
    for (int i = 0; i < 4; i++)
        session |= static_cast<uint32_t>(data[6 + NPID_SIZE + 16 + i]) << (8 * i);
    if (npid.empty() || npid == self_npid)
        return;

    const std::lock_guard lock(mutex);
    Connection *conn = find_by_npid(npid);
    const auto now = Clock::now();

    switch (command) {
    case CMD_CONNECT: {
        if (!conn) {
            if (contexts.empty())
                return;
            Connection fresh;
            fresh.id = next_conn_id++;
            fresh.ctx_id = contexts.begin()->first;
            fresh.npid = npid;
            conn = &connections.emplace(fresh.id, fresh).first->second;
        }
        conn->ip = ip;
        conn->port = port;
        conn->last_received = now;
        send_packet(CMD_CONNECT_ACK, ip, port);
        if (!conn->peer_activated || session != conn->peer_session) {
            conn->peer_activated = true;
            conn->peer_session = session;
            conn->mutual_reported = false;
            queue_event(*conn, EVENT_EXT_PEER_ACTIVATED);
        }
        if (conn->we_activated && conn->status == CONN_STATUS_PENDING) {
            conn->status = CONN_STATUS_ACTIVE;
            queue_event(*conn, EVENT_ESTABLISHED);
        }
        break;
    }
    case CMD_CONNECT_ACK:
        if (!conn)
            return;
        conn->ip = ip;
        conn->port = port;
        conn->last_received = now;
        if (conn->we_activated && conn->status == CONN_STATUS_PENDING) {
            conn->status = CONN_STATUS_ACTIVE;
            queue_event(*conn, EVENT_ESTABLISHED);
        }
        break;
    case CMD_PING:
        if (conn)
            conn->last_received = now;
        send_packet(CMD_PONG, ip, port, sent);
        return;
    case CMD_PONG:
        if (!conn)
            return;
        conn->last_received = now;
        if (echo && echo <= now_us())
            conn->rtt_us = static_cast<uint32_t>(now_us() - echo);
        return;
    case CMD_FINISHED:
        if (!conn)
            return;
        LOG_INFO("Signaling: {} closed the connection", npid);
        if (conn->peer_activated) {
            conn->peer_activated = false;
            conn->peer_session = 0;
            conn->mutual_reported = false;
            queue_event(*conn, EVENT_EXT_PEER_DEACTIVATED);
        }
        if (conn->we_activated && conn->status != CONN_STATUS_INACTIVE) {
            conn->status = CONN_STATUS_INACTIVE;
            queue_event(*conn, EVENT_DEAD);
        }
        if (!conn->we_activated)
            connections.erase(conn->id);
        return;
    default:
        return;
    }

    if (conn->we_activated && conn->peer_activated && conn->status == CONN_STATUS_ACTIVE && !conn->mutual_reported) {
        conn->mutual_reported = true;
        queue_event(*conn, EVENT_EXT_MUTUAL_ACTIVATED);
    }
}

uint32_t Manager::local_ipv4() const {
    // The address the system would use to reach RPCN, which RPCN hands out to players on the same network
    socket_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == BAD_SOCKET)
        return 0;
    const sockaddr_in to = make_addr(client->server_ipv4(), RPCN_HELPER_PORT);
    uint32_t ip = 0;
    if (connect(s, reinterpret_cast<const sockaddr *>(&to), sizeof(to)) == 0) {
        sockaddr_in local{};
        socklen_t len = sizeof(local);
        if (getsockname(s, reinterpret_cast<sockaddr *>(&local), &len) == 0)
            ip = local.sin_addr.s_addr;
    }
    close_socket(s);
    return ip;
}

void Manager::send_helper_packet() {
    // RPCN's UDP helper learns from this packet where we can be reached: [1][user id u64 LE][local IPv4]
    const int64_t id = user_id;
    if (!id || !client->server_ipv4())
        return;
    uint8_t packet[13] = { 1 };
    put_u64(packet + 1, static_cast<uint64_t>(id));
    const uint32_t local = local_ipv4();
    std::memcpy(packet + 9, &local, 4);
    const sockaddr_in to = make_addr(client->server_ipv4(), RPCN_HELPER_PORT);
    sendto(static_cast<socket_t>(sock), reinterpret_cast<const char *>(packet), sizeof(packet), 0, reinterpret_cast<const sockaddr *>(&to), sizeof(to));
}

void Manager::run() {
    std::vector<uint8_t> storage(65536);
    uint8_t *buf = storage.data();
    while (!stop) {
        pollfd pfd{ static_cast<socket_t>(sock), POLLIN, 0 };
        poll_socket(&pfd, 1, 20);

        for (;;) {
            sockaddr_in from{};
            socklen_t from_len = sizeof(from);
            const auto n = recvfrom(static_cast<socket_t>(sock), reinterpret_cast<char *>(buf), static_cast<int>(storage.size()), 0, reinterpret_cast<sockaddr *>(&from), &from_len);
            if (n <= 0)
                break;
            handle_packet(buf, static_cast<size_t>(n), from.sin_addr.s_addr, ntohs(from.sin_port));
        }

        const auto now = Clock::now();
        if (now - last_helper >= HELPER_REPEAT && user_id) {
            last_helper = now;
            send_helper_packet();
        }

        // Peers whose address is still unknown: ask RPCN, outside the lock (it waits for the server)
        std::vector<std::string> lookups;
        {
            const std::lock_guard lock(mutex);
            for (auto &[id, conn] : connections) {
                if (conn.we_activated && !conn.ip && conn.status == CONN_STATUS_PENDING && now - conn.last_sent >= ADDRESS_RETRY) {
                    conn.last_sent = now;
                    lookups.push_back(conn.npid);
                }
            }
        }
        for (const std::string &npid : lookups) {
            const auto addr = client->request_signaling_infos(npid);
            const std::lock_guard lock(mutex);
            if (Connection *conn = find_by_npid(npid); conn && addr) {
                conn->ip = addr->ip;
                conn->port = addr->port;
                conn->last_sent = {};
                char text[INET_ADDRSTRLEN] = {};
                inet_ntop(AF_INET, &addr->ip, text, sizeof(text));
                LOG_INFO("Signaling: {} is at {}:{}", npid, text, addr->port);
            }
        }

        const std::lock_guard lock(mutex);
        for (auto &[id, conn] : connections) {
            if (conn.status == CONN_STATUS_PENDING && conn.we_activated) {
                if (now - conn.started >= CONNECT_TIMEOUT) {
                    LOG_WARN("Signaling: could not connect to {}", conn.npid);
                    conn.status = CONN_STATUS_INACTIVE;
                    conn.we_activated = false;
                    queue_event(conn, EVENT_DEAD);
                } else if (conn.ip && now - conn.last_sent >= CONNECT_REPEAT) {
                    conn.last_sent = now;
                    send_packet(CMD_CONNECT, conn.ip, conn.port, 0, conn.local_session);
                }
            } else if (conn.status == CONN_STATUS_ACTIVE) {
                if (now - conn.last_received >= ACTIVE_TIMEOUT) {
                    LOG_WARN("Signaling: lost the connection to {}", conn.npid);
                    conn.status = CONN_STATUS_INACTIVE;
                    conn.we_activated = false;
                    queue_event(conn, EVENT_DEAD);
                } else if (now - conn.last_sent >= PING_REPEAT) {
                    conn.last_sent = now;
                    send_packet(CMD_PING, conn.ip, conn.port);
                }
            }
        }
    }
}

} // namespace np::signaling
