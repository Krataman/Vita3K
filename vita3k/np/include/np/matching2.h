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

// NP Matching2 (rooms) on RPCN: the requests and notifications of the server, as plain host structures.
// The module turns these into the game's structures. RPCN's room commands were made for RPCS3, whose
// np_requests.cpp shows how the PS3 library maps onto them; the Vita library is close to the PS3 one.

#include <rpcn/types.h>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace rpcn {
class Client;
} // namespace rpcn

namespace np::matching2 {

using Bytes = std::vector<uint8_t>;
using ComId = std::array<uint8_t, 12>;

struct BinAttr {
    uint16_t id = 0;
    Bytes data;
};

struct IntAttr {
    uint16_t id = 0;
    uint32_t num = 0;
};

struct RoomGroup {
    uint8_t group_id = 0;
    bool with_password = false;
    Bytes label;
    uint32_t slot_num = 0;
    uint32_t cur_group_member_num = 0;
};

struct MemberBinAttr {
    uint64_t update_date = 0;
    BinAttr data;
};

struct Member {
    std::string npid;
    std::string online_name;
    uint64_t join_date = 0;
    uint16_t member_id = 0;
    uint8_t team_id = 0;
    uint8_t group_id = 0; // 0 when not in a group
    uint8_t nat_type = 0;
    uint32_t flag_attr = 0;
    std::vector<MemberBinAttr> bin_attrs;
};

struct RoomBinAttr {
    uint64_t update_date = 0;
    uint16_t update_member_id = 0;
    BinAttr data;
};

struct RoomDataInternal {
    uint16_t server_id = 0;
    uint32_t world_id = 0;
    uint64_t lobby_id = 0;
    uint64_t room_id = 0;
    uint64_t password_slot_mask = 0;
    uint32_t max_slot = 0;
    std::vector<Member> members;
    uint16_t owner_id = 0;
    std::vector<RoomGroup> groups;
    uint32_t flag_attr = 0;
    std::vector<RoomBinAttr> bin_attrs;
};

struct RoomDataExternal {
    uint16_t server_id = 0;
    uint32_t world_id = 0;
    uint16_t public_slot_num = 0;
    uint16_t private_slot_num = 0;
    uint64_t lobby_id = 0;
    uint64_t room_id = 0;
    uint16_t open_public_slot_num = 0;
    uint16_t max_slot = 0;
    uint16_t open_private_slot_num = 0;
    uint16_t cur_member_num = 0;
    uint64_t password_slot_mask = 0;
    std::string owner_npid;
    std::vector<RoomGroup> groups;
    uint32_t flag_attr = 0;
    std::vector<IntAttr> searchable_int_attrs;
    std::vector<BinAttr> searchable_bin_attrs;
    std::vector<BinAttr> bin_attrs;
};

struct SignalingOpt {
    uint8_t type = 0;
    uint8_t flag = 0;
    uint16_t hub_member_id = 0;
};

struct GroupConfig {
    uint32_t slot_num = 0;
    Bytes label; // empty without one
    bool with_password = false;
};

struct CreateJoinRoomRequest {
    uint32_t world_id = 0;
    uint64_t lobby_id = 0;
    uint32_t max_slot = 0;
    uint32_t flag_attr = 0;
    std::vector<BinAttr> room_bin_attrs_internal;
    std::vector<IntAttr> searchable_int_attrs;
    std::vector<BinAttr> searchable_bin_attrs;
    std::vector<BinAttr> room_bin_attrs_external;
    Bytes password; // empty without one
    std::vector<GroupConfig> groups;
    uint64_t password_slot_mask = 0;
    std::vector<std::string> allowed_users;
    std::vector<std::string> blocked_users;
    Bytes join_group_label;
    std::vector<BinAttr> member_bin_attrs;
    uint8_t team_id = 0;
    std::optional<SignalingOpt> signaling;
};

struct JoinRoomRequest {
    uint64_t room_id = 0;
    Bytes password;
    Bytes join_group_label;
    std::vector<BinAttr> member_bin_attrs;
    Bytes opt_data;
    uint8_t team_id = 0;
};

struct IntFilter {
    uint8_t op = 0;
    IntAttr attr;
};

struct BinFilter {
    uint8_t op = 0;
    BinAttr attr;
};

struct SearchRoomRequest {
    int32_t option = 0;
    uint32_t world_id = 0;
    uint64_t lobby_id = 0;
    uint32_t start_index = 0;
    uint32_t max = 0;
    uint32_t flag_filter = 0;
    uint32_t flag_attr = 0;
    std::vector<IntFilter> int_filters;
    std::vector<BinFilter> bin_filters;
    std::vector<uint16_t> attr_ids;
};

struct SearchRoomResult {
    uint32_t start_index = 0;
    uint32_t total = 0;
    std::vector<RoomDataExternal> rooms;
};

struct SetRoomDataExternalRequest {
    uint64_t room_id = 0;
    std::vector<IntAttr> searchable_int_attrs;
    std::vector<BinAttr> searchable_bin_attrs;
    std::vector<BinAttr> bin_attrs;
};

struct SetRoomDataInternalRequest {
    uint64_t room_id = 0;
    uint32_t flag_filter = 0;
    uint32_t flag_attr = 0;
    std::vector<BinAttr> bin_attrs;
    std::vector<std::pair<uint8_t, bool>> password_config; // group id, with password
    std::optional<uint64_t> password_slot_mask;
    std::vector<uint16_t> owner_privilege_rank;
};

struct SetRoomMemberDataInternalRequest {
    uint64_t room_id = 0;
    uint16_t member_id = 0;
    uint8_t team_id = 0;
    std::vector<BinAttr> bin_attrs;
};

struct SendRoomMessageRequest {
    uint64_t room_id = 0;
    uint8_t cast_type = 0;
    std::vector<uint16_t> destinations;
    Bytes message;
    uint8_t option = 0;
};

// The result of a request: the server's error, then what it sent back
template <typename T>
struct Result {
    rpcn::ErrorType error = rpcn::ErrorType::NoError;
    bool no_reply = false; // the request timed out or the connection is gone
    T value{};

    bool ok() const { return !no_reply && error == rpcn::ErrorType::NoError; }
};

struct Empty {};

struct JoinRoomResult {
    RoomDataInternal room;
    // Members with a known P2P address, unused for now: the signaling asks RPCN by npid
    std::vector<uint16_t> signaling_members;
};

// Notifications about the rooms the player is in
struct MemberUpdate {
    uint64_t room_id = 0;
    Member member;
    uint8_t event_cause = 0;
    Bytes opt_data;
};

struct RoomUpdate {
    uint64_t room_id = 0;
    uint8_t event_cause = 0;
    int32_t error_code = 0;
    Bytes opt_data;
};

struct RoomDataInternalUpdate {
    uint64_t room_id = 0;
    RoomDataInternal room;
    uint32_t prev_flag_attr = 0;
    uint64_t prev_password_slot_mask = 0;
    std::vector<uint8_t> new_groups;
    std::vector<uint16_t> new_bin_attr_ids;
};

struct MemberDataInternalUpdate {
    uint64_t room_id = 0;
    Member member;
    uint32_t prev_flag_attr = 0;
    uint8_t prev_team_id = 0;
    std::vector<uint16_t> new_bin_attr_ids;
};

struct RoomMessage {
    uint64_t room_id = 0;
    uint16_t src_member_id = 0;
    bool filtered = false;
    uint8_t cast_type = 0;
    std::vector<uint16_t> destinations;
    std::string src_npid;
    std::string src_online_name;
    Bytes message;
};

class Client {
public:
    explicit Client(std::shared_ptr<rpcn::Client> rpcn);

    Result<std::vector<uint16_t>> get_server_list(const ComId &com_id);
    Result<std::vector<uint32_t>> get_world_list(const ComId &com_id, uint16_t server_id);
    Result<RoomDataInternal> create_join_room(const ComId &com_id, const CreateJoinRoomRequest &request);
    Result<JoinRoomResult> join_room(const ComId &com_id, const JoinRoomRequest &request);
    Result<uint64_t> leave_room(const ComId &com_id, uint64_t room_id, const Bytes &opt_data);
    Result<SearchRoomResult> search_room(const ComId &com_id, const SearchRoomRequest &request);
    Result<std::vector<RoomDataExternal>> get_room_data_external_list(const ComId &com_id, const std::vector<uint64_t> &room_ids, const std::vector<uint16_t> &attr_ids);
    Result<Empty> set_room_data_external(const ComId &com_id, const SetRoomDataExternalRequest &request);
    Result<RoomDataInternal> get_room_data_internal(const ComId &com_id, uint64_t room_id, const std::vector<uint16_t> &attr_ids);
    Result<Empty> set_room_data_internal(const ComId &com_id, const SetRoomDataInternalRequest &request);
    Result<Member> get_room_member_data_internal(const ComId &com_id, uint64_t room_id, uint16_t member_id, const std::vector<uint16_t> &attr_ids);
    Result<Empty> set_room_member_data_internal(const ComId &com_id, const SetRoomMemberDataInternalRequest &request);
    Result<Empty> send_room_message(const ComId &com_id, const SendRoomMessageRequest &request);
    Result<Empty> set_user_info(const ComId &com_id, uint16_t server_id, const std::vector<BinAttr> &bin_attrs);

    std::shared_ptr<rpcn::Client> rpcn() const { return rpcn_client; }

    // Room notifications go to the handler the module sets; returns false for other notifications
    using NotificationHandler = std::function<void(rpcn::NotificationType, const Bytes &)>;
    void set_notification_handler(NotificationHandler handler);
    bool on_notification(rpcn::NotificationType type, const Bytes &data);

private:
    std::shared_ptr<rpcn::Client> rpcn_client;
    std::mutex handler_mutex;
    NotificationHandler handler;
};

// Parse RPCN's room notifications; false when malformed
bool parse_member_joined(const Bytes &notification, MemberUpdate &out);
bool parse_member_left(const Bytes &notification, MemberUpdate &out);
bool parse_room_destroyed(const Bytes &notification, RoomUpdate &out);
bool parse_room_data_internal_updated(const Bytes &notification, RoomDataInternalUpdate &out);
bool parse_member_data_internal_updated(const Bytes &notification, MemberDataInternalUpdate &out);
bool parse_room_message(const Bytes &notification, RoomMessage &out);

} // namespace np::matching2
