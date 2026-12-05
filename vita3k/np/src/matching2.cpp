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

#include <np/matching2.h>

#include <rpcn/client.h>
#include <rpcn/pb.h>

#include <util/log.h>

namespace np::matching2 {

using rpcn::pb::Reader;
using rpcn::pb::Writer;

namespace {

// Field numbers are the ones of np2_structs.proto in RPCN

Writer bin_attr(const BinAttr &attr) {
    Writer w;
    w.wrapped(1, attr.id);
    w.bytes(2, attr.data);
    return w;
}

Writer int_attr(const IntAttr &attr) {
    Writer w;
    w.wrapped(1, attr.id);
    w.u(2, attr.num);
    return w;
}

void put_bin_attrs(Writer &w, uint32_t field, const std::vector<BinAttr> &attrs) {
    for (const auto &a : attrs)
        w.msg(field, bin_attr(a));
}

void put_int_attrs(Writer &w, uint32_t field, const std::vector<IntAttr> &attrs) {
    for (const auto &a : attrs)
        w.msg(field, int_attr(a));
}

void put_opt_data(Writer &w, uint32_t field, const Bytes &opt_data) {
    // PresenceOptionData { bytes data = 1; uint32 len = 2; }, always 16 bytes of data on the console
    Bytes data = opt_data;
    data.resize(16);
    Writer o;
    o.bytes(1, data);
    o.u(2, opt_data.size());
    w.msg(field, o);
}

BinAttr read_bin_attr(const Reader &r) {
    return { static_cast<uint16_t>(r.wrapped(1)), r.bytes(2) };
}

IntAttr read_int_attr(const Reader &r) {
    return { static_cast<uint16_t>(r.wrapped(1)), static_cast<uint32_t>(r.u(2)) };
}

RoomGroup read_group(const Reader &r) {
    RoomGroup g;
    g.group_id = static_cast<uint8_t>(r.wrapped(1));
    g.with_password = r.boolean(2);
    g.label = r.bytes(3);
    g.slot_num = static_cast<uint32_t>(r.u(4));
    g.cur_group_member_num = static_cast<uint32_t>(r.u(5));
    return g;
}

Bytes read_opt_data(const Reader &r) {
    Bytes data = r.bytes(1);
    data.resize(std::min<size_t>(data.size(), std::min<uint64_t>(r.u(2), 16)));
    return data;
}

Member read_member(const Reader &r) {
    Member m;
    const Reader user = r.msg(1); // UserInfo { npId, onlineName, avatarUrl }
    m.npid = user.str(1);
    m.online_name = user.str(2);
    m.join_date = r.u(2);
    m.member_id = static_cast<uint16_t>(r.u(3));
    m.team_id = static_cast<uint8_t>(r.wrapped(4));
    if (r.has(5))
        m.group_id = static_cast<uint8_t>(r.msg(5).wrapped(1));
    m.nat_type = static_cast<uint8_t>(r.wrapped(6));
    m.flag_attr = static_cast<uint32_t>(r.u(7));
    for (const auto &a : r.msgs(8))
        m.bin_attrs.push_back({ a.u(1), read_bin_attr(a.msg(2)) });
    return m;
}

RoomDataInternal read_room_internal(const Reader &r) {
    RoomDataInternal room;
    room.server_id = static_cast<uint16_t>(r.wrapped(1));
    room.world_id = static_cast<uint32_t>(r.u(2));
    room.lobby_id = r.u(3);
    room.room_id = r.u(4);
    room.password_slot_mask = r.u(5);
    room.max_slot = static_cast<uint32_t>(r.u(6));
    for (const auto &m : r.msgs(7))
        room.members.push_back(read_member(m));
    room.owner_id = static_cast<uint16_t>(r.wrapped(8));
    for (const auto &g : r.msgs(9))
        room.groups.push_back(read_group(g));
    room.flag_attr = static_cast<uint32_t>(r.u(10));
    for (const auto &a : r.msgs(11))
        room.bin_attrs.push_back({ a.u(1), static_cast<uint16_t>(a.wrapped(2)), read_bin_attr(a.msg(3)) });
    return room;
}

RoomDataExternal read_room_external(const Reader &r) {
    RoomDataExternal room;
    room.server_id = static_cast<uint16_t>(r.wrapped(1));
    room.world_id = static_cast<uint32_t>(r.u(2));
    room.public_slot_num = static_cast<uint16_t>(r.wrapped(3));
    room.private_slot_num = static_cast<uint16_t>(r.wrapped(4));
    room.lobby_id = r.u(5);
    room.room_id = r.u(6);
    room.open_public_slot_num = static_cast<uint16_t>(r.wrapped(7));
    room.max_slot = static_cast<uint16_t>(r.wrapped(8));
    room.open_private_slot_num = static_cast<uint16_t>(r.wrapped(9));
    room.cur_member_num = static_cast<uint16_t>(r.wrapped(10));
    room.password_slot_mask = r.u(11);
    room.owner_npid = r.msg(12).str(1);
    for (const auto &g : r.msgs(13))
        room.groups.push_back(read_group(g));
    room.flag_attr = static_cast<uint32_t>(r.u(14));
    for (const auto &a : r.msgs(15))
        room.searchable_int_attrs.push_back(read_int_attr(a));
    for (const auto &a : r.msgs(16))
        room.searchable_bin_attrs.push_back(read_bin_attr(a));
    for (const auto &a : r.msgs(17))
        room.bin_attrs.push_back(read_bin_attr(a));
    return room;
}

std::vector<uint16_t> read_u16_list(const Reader &r, uint32_t field) {
    std::vector<uint16_t> out;
    for (const auto &m : r.msgs(field))
        out.push_back(static_cast<uint16_t>(m.u(1)));
    return out;
}

// Splits a reply into its error and the rest
struct Reply {
    rpcn::ErrorType error = rpcn::ErrorType::NoError;
    bool no_reply = true;
    rpcn::Bytes body;
};

Reply send(const std::shared_ptr<rpcn::Client> &client, rpcn::CommandType command, const ComId &com_id, const Bytes &extra) {
    Reply out;
    if (!client)
        return out;
    Bytes payload(com_id.begin(), com_id.end());
    payload.insert(payload.end(), extra.begin(), extra.end());
    const auto reply = client->request(command, payload);
    if (!reply || reply->empty())
        return out;
    out.no_reply = false;
    out.error = static_cast<rpcn::ErrorType>((*reply)[0]);
    out.body.assign(reply->begin() + 1, reply->end());
    if (out.error != rpcn::ErrorType::NoError)
        LOG_WARN("RPCN: Matching2 command {} failed with error {}", static_cast<int>(command), static_cast<int>(out.error));
    return out;
}

Reply send_pb(const std::shared_ptr<rpcn::Client> &client, rpcn::CommandType command, const ComId &com_id, const Writer &message) {
    rpcn::Writer w;
    w.put_rawdata(message.data);
    return send(client, command, com_id, w.data);
}

// The protobuf after the error: u32 size and the message
std::optional<rpcn::Bytes> reply_message(const Reply &reply) {
    rpcn::Reader r(reply.body);
    rpcn::Bytes data = r.get_rawdata();
    if (r.is_error() || !Reader(data).ok())
        return std::nullopt;
    return data;
}

template <typename T>
Result<T> result_of(const Reply &reply) {
    Result<T> r;
    r.no_reply = reply.no_reply;
    r.error = reply.error;
    return r;
}

// Notifications: u64 room id, then the protobuf as u32 size and data
std::optional<std::pair<uint64_t, rpcn::Bytes>> room_notification(const Bytes &notification) {
    rpcn::Reader r(notification);
    const uint64_t room_id = r.get<uint64_t>();
    rpcn::Bytes data = r.get_rawdata();
    if (r.is_error())
        return std::nullopt;
    return std::make_pair(room_id, std::move(data));
}

} // namespace

Client::Client(std::shared_ptr<rpcn::Client> rpcn)
    : rpcn_client(std::move(rpcn)) {}

void Client::set_notification_handler(NotificationHandler h) {
    std::lock_guard lock(handler_mutex);
    handler = std::move(h);
}

bool Client::on_notification(rpcn::NotificationType type, const Bytes &data) {
    switch (type) {
    case rpcn::NotificationType::UserJoinedRoom:
    case rpcn::NotificationType::UserLeftRoom:
    case rpcn::NotificationType::RoomDestroyed:
    case rpcn::NotificationType::UpdatedRoomDataInternal:
    case rpcn::NotificationType::UpdatedRoomMemberDataInternal:
    case rpcn::NotificationType::RoomMessageReceived:
        break;
    default:
        return false;
    }
    std::lock_guard lock(handler_mutex);
    if (handler)
        handler(type, data);
    else
        LOG_DEBUG("RPCN: room notification {} without a Matching2 context", static_cast<int>(type));
    return true;
}

Result<std::vector<uint16_t>> Client::get_server_list(const ComId &com_id) {
    const Reply reply = send(rpcn_client, rpcn::CommandType::GetServerList, com_id, {});
    auto result = result_of<std::vector<uint16_t>>(reply);
    if (!result.ok())
        return result;
    rpcn::Reader r(reply.body);
    const uint16_t count = r.get<uint16_t>();
    for (uint16_t i = 0; i < count && !r.is_error(); i++)
        result.value.push_back(r.get<uint16_t>());
    return result;
}

Result<std::vector<uint32_t>> Client::get_world_list(const ComId &com_id, uint16_t server_id) {
    rpcn::Writer w;
    w.put<uint16_t>(server_id);
    const Reply reply = send(rpcn_client, rpcn::CommandType::GetWorldList, com_id, w.data);
    auto result = result_of<std::vector<uint32_t>>(reply);
    if (!result.ok())
        return result;
    rpcn::Reader r(reply.body);
    const uint32_t count = r.get<uint32_t>();
    for (uint32_t i = 0; i < count && !r.is_error(); i++)
        result.value.push_back(r.get<uint32_t>());
    return result;
}

Result<RoomDataInternal> Client::create_join_room(const ComId &com_id, const CreateJoinRoomRequest &req) {
    Writer w;
    w.u(1, req.world_id);
    w.u(2, req.lobby_id);
    w.u(3, req.max_slot);
    w.u(4, req.flag_attr);
    put_bin_attrs(w, 5, req.room_bin_attrs_internal);
    put_int_attrs(w, 6, req.searchable_int_attrs);
    put_bin_attrs(w, 7, req.searchable_bin_attrs);
    put_bin_attrs(w, 8, req.room_bin_attrs_external);
    if (!req.password.empty())
        w.bytes(9, req.password);
    for (const auto &g : req.groups) {
        Writer gw;
        gw.u(1, g.slot_num);
        if (!g.label.empty())
            gw.bytes(2, g.label);
        gw.boolean(3, g.with_password);
        w.msg(10, gw);
    }
    w.u(11, req.password_slot_mask);
    for (const auto &u : req.allowed_users)
        w.str(12, u);
    for (const auto &u : req.blocked_users)
        w.str(13, u);
    if (!req.join_group_label.empty())
        w.bytes(14, req.join_group_label);
    put_bin_attrs(w, 15, req.member_bin_attrs);
    w.wrapped(16, req.team_id);
    if (req.signaling) {
        Writer o;
        o.wrapped(1, req.signaling->type);
        o.wrapped(2, req.signaling->flag);
        o.wrapped(3, req.signaling->hub_member_id);
        w.msg(17, o);
    }
    const Reply reply = send_pb(rpcn_client, rpcn::CommandType::CreateRoom, com_id, w);
    auto result = result_of<RoomDataInternal>(reply);
    if (!result.ok())
        return result;
    const auto data = reply_message(reply); // CreateRoomResponse { RoomDataInternal internal = 1; ... }
    if (!data) {
        result.no_reply = true;
        return result;
    }
    const Reader message(*data);
    result.value = read_room_internal(message.msg(1));
    return result;
}

Result<JoinRoomResult> Client::join_room(const ComId &com_id, const JoinRoomRequest &req) {
    Writer w;
    w.u(1, req.room_id);
    if (!req.password.empty())
        w.bytes(2, req.password);
    if (!req.join_group_label.empty())
        w.bytes(3, req.join_group_label);
    put_bin_attrs(w, 4, req.member_bin_attrs);
    put_opt_data(w, 5, req.opt_data);
    w.wrapped(6, req.team_id);
    const Reply reply = send_pb(rpcn_client, rpcn::CommandType::JoinRoom, com_id, w);
    auto result = result_of<JoinRoomResult>(reply);
    if (!result.ok())
        return result;
    const auto data = reply_message(reply); // JoinRoomResponse { room_data = 1; signaling_data = 2; opt_param = 3 }
    if (!data) {
        result.no_reply = true;
        return result;
    }
    const Reader message(*data);
    result.value.room = read_room_internal(message.msg(1));
    for (const auto &s : message.msgs(2))
        result.value.signaling_members.push_back(static_cast<uint16_t>(s.wrapped(1)));
    return result;
}

Result<uint64_t> Client::leave_room(const ComId &com_id, uint64_t room_id, const Bytes &opt_data) {
    Writer w;
    w.u(1, room_id);
    put_opt_data(w, 2, opt_data);
    const Reply reply = send_pb(rpcn_client, rpcn::CommandType::LeaveRoom, com_id, w);
    auto result = result_of<uint64_t>(reply);
    if (result.ok()) {
        rpcn::Reader r(reply.body);
        result.value = r.get<uint64_t>();
    }
    return result;
}

Result<SearchRoomResult> Client::search_room(const ComId &com_id, const SearchRoomRequest &req) {
    Writer w;
    w.i32(1, req.option);
    w.u(2, req.world_id);
    w.u(3, req.lobby_id);
    w.u(4, req.start_index);
    w.u(5, req.max);
    w.u(6, req.flag_filter);
    w.u(7, req.flag_attr);
    for (const auto &f : req.int_filters) {
        Writer fw;
        fw.wrapped(1, f.op);
        fw.msg(2, int_attr(f.attr));
        w.msg(8, fw);
    }
    for (const auto &f : req.bin_filters) {
        Writer fw;
        fw.wrapped(1, f.op);
        fw.msg(2, bin_attr(f.attr));
        w.msg(9, fw);
    }
    for (const uint16_t id : req.attr_ids)
        w.wrapped(10, id);
    const Reply reply = send_pb(rpcn_client, rpcn::CommandType::SearchRoom, com_id, w);
    auto result = result_of<SearchRoomResult>(reply);
    if (!result.ok())
        return result;
    const auto data = reply_message(reply); // SearchRoomResponse { startIndex = 1; total = 2; rooms = 3 }
    if (!data) {
        result.no_reply = true;
        return result;
    }
    const Reader message(*data);
    result.value.start_index = static_cast<uint32_t>(message.u(1));
    result.value.total = static_cast<uint32_t>(message.u(2));
    for (const auto &room : message.msgs(3))
        result.value.rooms.push_back(read_room_external(room));
    return result;
}

Result<std::vector<RoomDataExternal>> Client::get_room_data_external_list(const ComId &com_id, const std::vector<uint64_t> &room_ids, const std::vector<uint16_t> &attr_ids) {
    Writer w;
    for (const uint64_t id : room_ids) {
        // repeated uint64, sent unpacked (decoders take both)
        w.tag(1, rpcn::pb::VARINT);
        w.varint(id);
    }
    for (const uint16_t id : attr_ids)
        w.wrapped(2, id);
    const Reply reply = send_pb(rpcn_client, rpcn::CommandType::GetRoomDataExternalList, com_id, w);
    auto result = result_of<std::vector<RoomDataExternal>>(reply);
    if (!result.ok())
        return result;
    const auto data = reply_message(reply);
    if (!data) {
        result.no_reply = true;
        return result;
    }
    const Reader message(*data);
    for (const auto &room : message.msgs(1))
        result.value.push_back(read_room_external(room));
    return result;
}

Result<Empty> Client::set_room_data_external(const ComId &com_id, const SetRoomDataExternalRequest &req) {
    Writer w;
    w.u(1, req.room_id);
    put_int_attrs(w, 2, req.searchable_int_attrs);
    put_bin_attrs(w, 3, req.searchable_bin_attrs);
    put_bin_attrs(w, 4, req.bin_attrs);
    return result_of<Empty>(send_pb(rpcn_client, rpcn::CommandType::SetRoomDataExternal, com_id, w));
}

Result<RoomDataInternal> Client::get_room_data_internal(const ComId &com_id, uint64_t room_id, const std::vector<uint16_t> &attr_ids) {
    Writer w;
    w.u(1, room_id);
    for (const uint16_t id : attr_ids)
        w.wrapped(2, id);
    const Reply reply = send_pb(rpcn_client, rpcn::CommandType::GetRoomDataInternal, com_id, w);
    auto result = result_of<RoomDataInternal>(reply);
    if (!result.ok())
        return result;
    const auto data = reply_message(reply);
    if (!data) {
        result.no_reply = true;
        return result;
    }
    const Reader message(*data);
    result.value = read_room_internal(message);
    return result;
}

Result<Empty> Client::set_room_data_internal(const ComId &com_id, const SetRoomDataInternalRequest &req) {
    Writer w;
    w.u(1, req.room_id);
    w.u(2, req.flag_filter);
    w.u(3, req.flag_attr);
    put_bin_attrs(w, 4, req.bin_attrs);
    for (const auto &[group, with_password] : req.password_config) {
        Writer pw;
        pw.wrapped(1, group);
        pw.boolean(2, with_password);
        w.msg(5, pw);
    }
    if (req.password_slot_mask) {
        w.tag(6, rpcn::pb::VARINT);
        w.varint(*req.password_slot_mask);
    }
    for (const uint16_t rank : req.owner_privilege_rank)
        w.wrapped(7, rank);
    return result_of<Empty>(send_pb(rpcn_client, rpcn::CommandType::SetRoomDataInternal, com_id, w));
}

Result<Member> Client::get_room_member_data_internal(const ComId &com_id, uint64_t room_id, uint16_t member_id, const std::vector<uint16_t> &attr_ids) {
    Writer w;
    w.u(1, room_id);
    w.wrapped(2, member_id);
    for (const uint16_t id : attr_ids)
        w.wrapped(3, id);
    const Reply reply = send_pb(rpcn_client, rpcn::CommandType::GetRoomMemberDataInternal, com_id, w);
    auto result = result_of<Member>(reply);
    if (!result.ok())
        return result;
    const auto data = reply_message(reply);
    if (!data) {
        result.no_reply = true;
        return result;
    }
    const Reader message(*data);
    result.value = read_member(message);
    return result;
}

Result<Empty> Client::set_room_member_data_internal(const ComId &com_id, const SetRoomMemberDataInternalRequest &req) {
    Writer w;
    w.u(1, req.room_id);
    w.wrapped(2, req.member_id);
    w.wrapped(3, req.team_id);
    put_bin_attrs(w, 4, req.bin_attrs);
    return result_of<Empty>(send_pb(rpcn_client, rpcn::CommandType::SetRoomMemberDataInternal, com_id, w));
}

Result<Empty> Client::send_room_message(const ComId &com_id, const SendRoomMessageRequest &req) {
    Writer w;
    w.u(1, req.room_id);
    w.wrapped(2, req.cast_type);
    for (const uint16_t dst : req.destinations)
        w.wrapped(3, dst);
    w.bytes(4, req.message);
    w.wrapped(5, req.option);
    return result_of<Empty>(send_pb(rpcn_client, rpcn::CommandType::SendRoomMessage, com_id, w));
}

Result<Empty> Client::set_user_info(const ComId &com_id, uint16_t server_id, const std::vector<BinAttr> &bin_attrs) {
    Writer w;
    w.wrapped(1, server_id);
    put_bin_attrs(w, 2, bin_attrs);
    return result_of<Empty>(send_pb(rpcn_client, rpcn::CommandType::SetUserInfo, com_id, w));
}

bool parse_member_joined(const Bytes &notification, MemberUpdate &out) {
    // NotificationUserJoinedRoom { room_id = 1; RoomMemberUpdateInfo update_info = 2; SignalingAddr signaling = 3 }
    rpcn::Reader r(notification);
    const rpcn::Bytes data = r.get_rawdata();
    if (r.is_error())
        return false;
    const Reader message(data);
    if (!message.ok())
        return false;
    out.room_id = message.u(1);
    const Reader info = message.msg(2);
    out.member = read_member(info.msg(1));
    out.event_cause = static_cast<uint8_t>(info.wrapped(2));
    out.opt_data = read_opt_data(info.msg(3));
    return true;
}

bool parse_member_left(const Bytes &notification, MemberUpdate &out) {
    const auto n = room_notification(notification);
    if (!n)
        return false;
    const Reader info(n->second); // RoomMemberUpdateInfo
    if (!info.ok())
        return false;
    out.room_id = n->first;
    out.member = read_member(info.msg(1));
    out.event_cause = static_cast<uint8_t>(info.wrapped(2));
    out.opt_data = read_opt_data(info.msg(3));
    return true;
}

bool parse_room_destroyed(const Bytes &notification, RoomUpdate &out) {
    const auto n = room_notification(notification);
    if (!n)
        return false;
    const Reader info(n->second); // RoomUpdateInfo { eventCause = 1; errorCode = 2; optData = 3 }
    if (!info.ok())
        return false;
    out.room_id = n->first;
    out.event_cause = static_cast<uint8_t>(info.wrapped(1));
    out.error_code = static_cast<int32_t>(info.u(2));
    out.opt_data = read_opt_data(info.msg(3));
    return true;
}

bool parse_room_data_internal_updated(const Bytes &notification, RoomDataInternalUpdate &out) {
    const auto n = room_notification(notification);
    if (!n)
        return false;
    const Reader info(n->second);
    if (!info.ok())
        return false;
    out.room_id = n->first;
    out.room = read_room_internal(info.msg(1));
    out.prev_flag_attr = static_cast<uint32_t>(info.u(2));
    out.prev_password_slot_mask = info.u(3);
    out.new_groups = info.bytes(4);
    out.new_bin_attr_ids = read_u16_list(info, 5);
    return true;
}

bool parse_member_data_internal_updated(const Bytes &notification, MemberDataInternalUpdate &out) {
    const auto n = room_notification(notification);
    if (!n)
        return false;
    const Reader info(n->second);
    if (!info.ok())
        return false;
    out.room_id = n->first;
    out.member = read_member(info.msg(1));
    out.prev_flag_attr = static_cast<uint32_t>(info.u(2));
    out.prev_team_id = static_cast<uint8_t>(info.wrapped(3));
    out.new_bin_attr_ids = read_u16_list(info, 4);
    return true;
}

bool parse_room_message(const Bytes &notification, RoomMessage &out) {
    // u64 room id, u16 member id, then RoomMessageInfo { filtered = 1; castType = 2; dst = 3; srcMember = 4; msg = 5 }
    rpcn::Reader r(notification);
    out.room_id = r.get<uint64_t>();
    out.src_member_id = r.get<uint16_t>();
    const rpcn::Bytes data = r.get_rawdata();
    if (r.is_error())
        return false;
    const Reader info(data);
    if (!info.ok())
        return false;
    out.filtered = info.boolean(1);
    out.cast_type = static_cast<uint8_t>(info.wrapped(2));
    out.destinations = read_u16_list(info, 3);
    const Reader src = info.msg(4);
    out.src_npid = src.str(1);
    out.src_online_name = src.str(2);
    out.message = info.bytes(5);
    return true;
}

} // namespace np::matching2
