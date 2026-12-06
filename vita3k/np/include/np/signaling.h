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

// NP signaling: sets up the connections games use for P2P traffic, with the addresses of the other
// players coming from RPCN. Modelled on RPCS3's signaling_handler, with a protocol of its own between
// Vita3K instances. The emulator owns UDP port 3658 for it; games' P2P sockets end up on other host
// ports (Vita3K maps a P2P socket to port + vport), so the two do not collide.

#include <mem/util.h>
#include <rpcn/vport.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace rpcn {
class Client;
struct SignalingAddr;
} // namespace rpcn

namespace np::signaling {

constexpr uint16_t SIGNALING_PORT = 3658; // host port of the emulator's signaling socket
constexpr uint16_t P2P_PORT = 3658; // the console's P2P port, reported to games as the peer's port

enum ConnectionStatus : int32_t {
    CONN_STATUS_INACTIVE = 0,
    CONN_STATUS_PENDING = 1,
    CONN_STATUS_ACTIVE = 2,
};

// Events passed to the games' signaling handlers (same values as on the PS3; checked against
// the event switch of LittleBigPlanet PS Vita at 0x812EDAB6)
enum Event : int32_t {
    EVENT_DEAD = 0,
    EVENT_ESTABLISHED = 1,
    EVENT_EXT_PEER_ACTIVATED = 10,
    EVENT_EXT_PEER_DEACTIVATED = 11,
    EVENT_EXT_MUTUAL_ACTIVATED = 12,
};

struct PendingEvent {
    int32_t ctx_id;
    uint32_t conn_id;
    int32_t event;
    int32_t error;
    Address handler;
    Address arg;
};

struct ConnectionInfo {
    int32_t status = CONN_STATUS_INACTIVE;
    std::string npid;
    uint32_t ip = 0; // network byte order
    uint16_t port = 0; // host byte order, the peer's P2P (signaling) port
    uint32_t rtt_us = 0;
};

// Also the transport of the RPCN P2P sockets (rpcn::VportHub): one UDP port carries signaling (vport 0) and the
// games' P2P traffic, as in RPCS3, so a NAT only has to map that one port
class Manager : public rpcn::P2PTransport {
public:
    Manager(std::shared_ptr<rpcn::Client> client, std::string self_npid);
    ~Manager();
    Manager(const Manager &) = delete;
    Manager &operator=(const Manager &) = delete;

    // Called once the RPCN login has given the user id the UDP helper needs
    void set_user_id(int64_t user_id);
    // RPCN's SignalingHelper notification: the other player asked for our address, so reach out too
    void on_signaling_helper(const std::string &npid, const rpcn::SignalingAddr &addr);

    int32_t create_ctx(Address handler, Address arg);
    bool destroy_ctx(int32_t ctx_id);
    std::optional<uint32_t> activate(int32_t ctx_id, const std::string &npid);
    bool deactivate(int32_t ctx_id, uint32_t conn_id);
    std::optional<ConnectionInfo> get_connection(int32_t ctx_id, uint32_t conn_id);
    std::optional<uint32_t> find_connection(int32_t ctx_id, const std::string &npid);

    // Events to deliver to the game, from its own thread: those of the contexts with a handler, or those of one
    // context (Matching2 contexts have no handler and deliver their events themselves)
    std::vector<PendingEvent> take_events(std::optional<int32_t> ctx_id = std::nullopt);
    // The host's address on the network it reaches RPCN through, network byte order
    uint32_t local_ipv4() const;
    // The UDP socket is open
    bool ok() const { return sock != -1; }

    // rpcn::P2PTransport
    uint16_t port() const override;
    bool send_to(const uint8_t *data, size_t size, uint32_t addr, uint16_t port) override;
    void set_data_handler(DataHandler handler) override;

private:
    struct Context {
        Address handler = 0;
        Address arg = 0;
    };

    struct Connection {
        uint32_t id = 0;
        int32_t ctx_id = 0;
        std::string npid;
        uint32_t ip = 0;
        uint16_t port = 0; // host byte order, the peer's signaling port
        int32_t status = CONN_STATUS_INACTIVE;
        bool we_activated = false;
        bool peer_activated = false;
        bool mutual_reported = false;
        bool addr_requested = false;
        // Every activation gets a new session, so a peer that connects again after an earlier session
        // ended is seen as a new activation even if the end of the old one was never noticed here
        uint32_t local_session = 0;
        uint32_t peer_session = 0;
        std::chrono::steady_clock::time_point started;
        std::chrono::steady_clock::time_point last_sent;
        std::chrono::steady_clock::time_point last_received;
        uint32_t rtt_us = 0;
    };

    std::shared_ptr<rpcn::Client> client;
    std::string self_npid;
    std::atomic<int64_t> user_id = 0;

    std::mutex mutex;
    std::map<int32_t, Context> contexts;
    std::map<uint32_t, Connection> connections;
    std::vector<PendingEvent> events;
    int32_t next_ctx_id = 1;
    uint32_t next_conn_id = 1;
    uint32_t next_session = 1;

    intptr_t sock = -1;
    std::mutex handler_mutex;
    DataHandler data_handler;
    std::thread thread;
    std::atomic<bool> stop = false;
    std::chrono::steady_clock::time_point last_helper;

    void run();
    void send_packet(uint8_t command, uint32_t ip, uint16_t port, uint64_t echo = 0, uint32_t session = 0);
    void handle_packet(const uint8_t *data, size_t size, uint32_t ip, uint16_t port);
    void send_helper_packet();
    void queue_event(const Connection &conn, int32_t event, int32_t error = 0);
    Connection *find_by_npid(const std::string &npid);
};

} // namespace np::signaling
