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

// NP Matching2: rooms on RPCN, with the P2P connections between the members set up by the NP signaling.
//
// The Vita library is close to the PS3 one (RPCS3's sceNp2), with these differences, all seen in Minecraft:
// PlayStation Vita Edition 1.84 (PCSE00491), which reads them, and in the firmware's np_matching2.suprx:
// - request results come as a pointer in the request callback, there is no GetEventData;
// - the context callback is registered for all contexts, without a context id;
// - room members carry a SceNpId where the PS3 has SceNpUserInfo2;
// - room data (internal and external) has a joined slot mask after the password slot mask;
// - u64 room ids are passed in r2:r3, so the arguments after them go on the stack.
// The requests are laid out like on the PS3 (checked against the firmware's CreateJoinRoom checks).
// Error codes are the PS3 ones moved to the Vita's NP range: 0x800223xx -> 0x80550cxx, 0x80022bxx -> 0x80550dxx.

#include <module/module.h>

#include <kernel/state.h>
#include <mem/functions.h>
#include <np/common.h>
#include <np/functions.h>
#include <np/matching2.h>
#include <np/signaling.h>
#include <np/state.h>
#include <util/log.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <deque>
#include <functional>
#include <map>

namespace m2 = np::matching2;

enum SceNpMatching2Error : uint32_t {
    SCE_NP_MATCHING2_ERROR_ALREADY_INITIALIZED = 0x80550c02,
    SCE_NP_MATCHING2_ERROR_NOT_INITIALIZED = 0x80550c03,
    SCE_NP_MATCHING2_ERROR_CONTEXT_MAX = 0x80550c04,
    SCE_NP_MATCHING2_ERROR_CONTEXT_NOT_FOUND = 0x80550c06,
    SCE_NP_MATCHING2_ERROR_CONTEXT_ALREADY_STARTED = 0x80550c07,
    SCE_NP_MATCHING2_ERROR_CONTEXT_NOT_STARTED = 0x80550c08,
    SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT = 0x80550c0a,
    SCE_NP_MATCHING2_ERROR_INVALID_SERVER_ID = 0x80550c0c,
    SCE_NP_MATCHING2_ERROR_ROOM_NOT_FOUND = 0x80550c35,
    SCE_NP_MATCHING2_ERROR_ROOM_MEMBER_NOT_FOUND = 0x80550c36,
    SCE_NP_MATCHING2_ERROR_TIMEDOUT = 0x80550c3c,

    SCE_NP_MATCHING2_SERVER_ERROR_BAD_REQUEST = 0x80550d01,
    SCE_NP_MATCHING2_SERVER_ERROR_SERVICE_UNAVAILABLE = 0x80550d02,
    SCE_NP_MATCHING2_SERVER_ERROR_FORBIDDEN = 0x80550d07,
    SCE_NP_MATCHING2_SERVER_ERROR_NO_SUCH_ROOM = 0x80550d13,
    SCE_NP_MATCHING2_SERVER_ERROR_PASSWORD_MISMATCH = 0x80550d17,
    SCE_NP_MATCHING2_SERVER_ERROR_ROOM_FULL = 0x80550d19,
    SCE_NP_MATCHING2_SERVER_ERROR_GROUP_FULL = 0x80550d1b,
    SCE_NP_MATCHING2_SERVER_ERROR_NO_JOIN_GROUP_LABEL = 0x80550d29,
    SCE_NP_MATCHING2_SERVER_ERROR_NO_PASSWORD = 0x80550d2b,
    SCE_NP_MATCHING2_SERVER_ERROR_MAX_OVER_SLOT_GROUP = 0x80550d2c,
    SCE_NP_MATCHING2_SERVER_ERROR_ALREADY_JOINED = 0x80550d30,
};

enum SceNpMatching2Event : uint16_t {
    REQUEST_EVENT_GET_SERVER_INFO = 0x0001,
    REQUEST_EVENT_GET_WORLD_INFO_LIST = 0x0002,
    REQUEST_EVENT_GET_ROOM_MEMBER_DATA_EXTERNAL_LIST = 0x0003,
    REQUEST_EVENT_SET_ROOM_DATA_EXTERNAL = 0x0004,
    REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST = 0x0005,
    REQUEST_EVENT_SET_USER_INFO = 0x0007,
    REQUEST_EVENT_GET_USER_INFO_LIST = 0x0008,
    REQUEST_EVENT_CREATE_JOIN_ROOM = 0x0101,
    REQUEST_EVENT_JOIN_ROOM = 0x0102,
    REQUEST_EVENT_LEAVE_ROOM = 0x0103,
    REQUEST_EVENT_GRANT_ROOM_OWNER = 0x0104,
    REQUEST_EVENT_KICKOUT_ROOM_MEMBER = 0x0105,
    REQUEST_EVENT_SEARCH_ROOM = 0x0106,
    REQUEST_EVENT_SEND_ROOM_CHAT_MESSAGE = 0x0107,
    REQUEST_EVENT_SEND_ROOM_MESSAGE = 0x0108,
    REQUEST_EVENT_SET_ROOM_DATA_INTERNAL = 0x0109,
    REQUEST_EVENT_GET_ROOM_DATA_INTERNAL = 0x010a,
    REQUEST_EVENT_SET_ROOM_MEMBER_DATA_INTERNAL = 0x010b,
    REQUEST_EVENT_GET_ROOM_MEMBER_DATA_INTERNAL = 0x010c,

    ROOM_EVENT_MEMBER_JOINED = 0x1101,
    ROOM_EVENT_MEMBER_LEFT = 0x1102,
    ROOM_EVENT_KICKEDOUT = 0x1103,
    ROOM_EVENT_ROOM_DESTROYED = 0x1104,
    ROOM_EVENT_ROOM_OWNER_CHANGED = 0x1105,
    ROOM_EVENT_UPDATED_ROOM_DATA_INTERNAL = 0x1106,
    ROOM_EVENT_UPDATED_ROOM_MEMBER_DATA_INTERNAL = 0x1107,

    ROOM_MSG_EVENT_CHAT_MESSAGE = 0x2101,
    ROOM_MSG_EVENT_MESSAGE = 0x2102,

    SIGNALING_EVENT_DEAD = 0x5101,
    SIGNALING_EVENT_ESTABLISHED = 0x5102,

    CONTEXT_EVENT_START_OVER = 0x6f01,
    CONTEXT_EVENT_START = 0x6f02,
    CONTEXT_EVENT_STOP = 0x6f03,
};

enum : uint8_t {
    EVENT_CAUSE_CONTEXT_ACTION = 11,
    EVENT_CAUSE_CONNECTION_ERROR = 7,
};

enum : uint8_t {
    CAST_TYPE_UNICAST = 1,
    CAST_TYPE_MULTICAST = 2,
    CAST_TYPE_MULTICAST_TEAM = 3,
    CAST_TYPE_BROADCAST = 4,
};

// Guest structures; pointers are guest addresses

struct SceNpMatching2BinAttr {
    uint16_t id;
    uint8_t padding[2];
    Address ptr;
    uint32_t size;
};
static_assert(sizeof(SceNpMatching2BinAttr) == 12);

struct SceNpMatching2IntAttr {
    uint16_t id;
    uint8_t padding[2];
    uint32_t num;
};
static_assert(sizeof(SceNpMatching2IntAttr) == 8);

struct SceNpMatching2PresenceOptionData {
    uint8_t data[16];
    uint32_t length;
};
static_assert(sizeof(SceNpMatching2PresenceOptionData) == 20);

struct SceNpMatching2RequestOptParam {
    Address cbFunc;
    Address cbFuncArg;
    uint32_t timeout;
    uint16_t appReqId;
    uint8_t padding[2];
};
static_assert(sizeof(SceNpMatching2RequestOptParam) == 16);

struct SceNpMatching2SignalingOptParam {
    uint8_t type;
    uint8_t flag;
    uint16_t hubMemberId;
    uint8_t reserved[4];
};
static_assert(sizeof(SceNpMatching2SignalingOptParam) == 8);

struct SceNpMatching2RoomGroupConfig {
    uint32_t slotNum;
    uint8_t withLabel;
    uint8_t label[8];
    uint8_t withPassword;
    uint8_t padding[2];
};
static_assert(sizeof(SceNpMatching2RoomGroupConfig) == 16);

struct SceNpMatching2RoomGroup {
    uint8_t groupId;
    uint8_t withPassword;
    uint8_t withLabel;
    uint8_t padding;
    uint8_t label[8];
    uint32_t slotNum;
    uint32_t curGroupMemberNum;
};
static_assert(sizeof(SceNpMatching2RoomGroup) == 20);

struct SceNpMatching2RoomMemberBinAttrInternal {
    uint64_t updateDate;
    SceNpMatching2BinAttr data;
    uint8_t padding[4];
};
static_assert(sizeof(SceNpMatching2RoomMemberBinAttrInternal) == 24);

struct SceNpMatching2RoomMemberDataInternal {
    Address next;
    np::SceNpId npId;
    uint64_t joinDate;
    uint16_t memberId;
    uint8_t teamId;
    uint8_t padding1;
    Address roomGroup;
    uint8_t natType;
    uint8_t padding2[3];
    uint32_t flagAttr;
    Address roomMemberBinAttrInternal;
    uint32_t roomMemberBinAttrInternalNum;
};
static_assert(offsetof(SceNpMatching2RoomMemberDataInternal, memberId) == 0x30);
static_assert(offsetof(SceNpMatching2RoomMemberDataInternal, roomMemberBinAttrInternal) == 0x40);
static_assert(sizeof(SceNpMatching2RoomMemberDataInternal) == 0x48);

struct SceNpMatching2RoomBinAttrInternal {
    uint64_t updateDate;
    uint16_t updateMemberId;
    uint8_t padding[2];
    SceNpMatching2BinAttr data;
};
static_assert(sizeof(SceNpMatching2RoomBinAttrInternal) == 24);

struct SceNpMatching2RoomDataInternal {
    uint16_t serverId;
    uint8_t padding1[2];
    uint32_t worldId;
    uint64_t lobbyId;
    uint64_t roomId;
    uint64_t passwordSlotMask;
    uint64_t joinedSlotMask;
    uint32_t maxSlot;
    uint8_t padding2[4];
    // SceNpMatching2RoomMemberDataInternalList
    Address members;
    uint32_t membersNum;
    Address me;
    Address owner;
    Address roomGroup;
    uint32_t roomGroupNum;
    uint32_t flagAttr;
    uint32_t unknown; // not read by Minecraft, zero
    Address roomBinAttrInternal;
    uint32_t roomBinAttrInternalNum;
};
static_assert(offsetof(SceNpMatching2RoomDataInternal, roomId) == 0x10);
// me at 0x38: read by Minecraft (own member id) and SFxT, see Ninetime's np2_types.h
static_assert(offsetof(SceNpMatching2RoomDataInternal, me) == 0x38);
static_assert(offsetof(SceNpMatching2RoomDataInternal, owner) == 0x3C);
static_assert(offsetof(SceNpMatching2RoomDataInternal, roomBinAttrInternal) == 0x50);
static_assert(sizeof(SceNpMatching2RoomDataInternal) == 0x58);

struct SceNpMatching2RoomDataExternal {
    Address next;
    uint16_t serverId;
    uint8_t padding1[2];
    uint32_t worldId;
    uint16_t publicSlotNum;
    uint16_t privateSlotNum;
    uint64_t lobbyId;
    uint64_t roomId;
    uint16_t openPublicSlotNum;
    uint16_t maxSlot;
    uint16_t openPrivateSlotNum;
    uint16_t curMemberNum;
    uint64_t passwordSlotMask;
    uint64_t joinedSlotMask;
    Address owner; // SceNpId
    Address roomGroup;
    uint32_t roomGroupNum;
    uint32_t flagAttr;
    Address roomSearchableIntAttrExternal;
    uint32_t roomSearchableIntAttrExternalNum;
    Address roomSearchableBinAttrExternal;
    uint32_t roomSearchableBinAttrExternalNum;
    Address roomBinAttrExternal;
    uint32_t roomBinAttrExternalNum;
};
static_assert(offsetof(SceNpMatching2RoomDataExternal, roomId) == 0x18);
static_assert(offsetof(SceNpMatching2RoomDataExternal, roomBinAttrExternal) == 0x58);
static_assert(sizeof(SceNpMatching2RoomDataExternal) == 0x60);

struct SceNpMatching2World {
    Address next;
    uint32_t worldId;
    uint32_t numOfLobby;
    uint32_t maxNumOfTotalLobbyMember;
    uint32_t curNumOfTotalLobbyMember;
    uint32_t curNumOfRoom;
    uint32_t curNumOfTotalRoomMember;
    uint8_t rest[0x24]; // entitlement, unused
};
static_assert(offsetof(SceNpMatching2World, worldId) == 4);

// Requests

struct SceNpMatching2GetWorldInfoListRequest {
    uint16_t serverId;
};

struct SceNpMatching2CreateJoinRoomRequest {
    uint32_t worldId;
    uint8_t padding1[4];
    uint64_t lobbyId;
    uint32_t maxSlot;
    uint32_t flagAttr;
    Address roomBinAttrInternal;
    uint32_t roomBinAttrInternalNum;
    Address roomSearchableIntAttrExternal;
    uint32_t roomSearchableIntAttrExternalNum;
    Address roomSearchableBinAttrExternal;
    uint32_t roomSearchableBinAttrExternalNum;
    Address roomBinAttrExternal;
    uint32_t roomBinAttrExternalNum;
    Address roomPassword; // 8 bytes
    Address groupConfig;
    uint32_t groupConfigNum;
    Address passwordSlotMask;
    Address allowedUser;
    uint32_t allowedUserNum;
    Address blockedUser;
    uint32_t blockedUserNum;
    Address joinRoomGroupLabel; // 8 bytes
    Address roomMemberBinAttrInternal;
    uint32_t roomMemberBinAttrInternalNum;
    uint8_t teamId;
    uint8_t padding2[3];
    Address sigOptParam;
    uint8_t padding3[4];
};
static_assert(offsetof(SceNpMatching2CreateJoinRoomRequest, roomMemberBinAttrInternal) == 0x5c);
static_assert(sizeof(SceNpMatching2CreateJoinRoomRequest) == 0x70);

struct SceNpMatching2JoinRoomRequest {
    uint64_t roomId;
    Address roomPassword;
    Address joinRoomGroupLabel;
    Address roomMemberBinAttrInternal;
    uint32_t roomMemberBinAttrInternalNum;
    SceNpMatching2PresenceOptionData optData;
    uint8_t teamId;
    uint8_t padding[3];
};
static_assert(offsetof(SceNpMatching2JoinRoomRequest, roomMemberBinAttrInternal) == 0x10);
static_assert(sizeof(SceNpMatching2JoinRoomRequest) == 0x30);

struct SceNpMatching2LeaveRoomRequest {
    uint64_t roomId;
    SceNpMatching2PresenceOptionData optData;
    uint8_t padding[4];
};
static_assert(sizeof(SceNpMatching2LeaveRoomRequest) == 0x20);

struct SceNpMatching2IntSearchFilter {
    uint8_t searchOperator;
    uint8_t padding[3];
    SceNpMatching2IntAttr attr;
};

struct SceNpMatching2BinSearchFilter {
    uint8_t searchOperator;
    uint8_t padding[3];
    SceNpMatching2BinAttr attr;
};

struct SceNpMatching2SearchRoomRequest {
    int32_t option;
    uint32_t worldId;
    uint64_t lobbyId;
    uint32_t rangeStartIndex;
    uint32_t rangeMax;
    uint32_t flagFilter;
    uint32_t flagAttr;
    Address intFilter;
    uint32_t intFilterNum;
    Address binFilter;
    uint32_t binFilterNum;
    Address attrId;
    uint32_t attrIdNum;
};
static_assert(sizeof(SceNpMatching2SearchRoomRequest) == 0x38);

struct SceNpMatching2SearchRoomResponse {
    uint32_t startIndex;
    uint32_t total;
    uint32_t size;
    Address roomDataExternal;
};

struct SceNpMatching2GetRoomDataExternalListRequest {
    Address roomId;
    uint32_t roomIdNum;
    Address attrId;
    uint32_t attrIdNum;
};

struct SceNpMatching2SetRoomDataExternalRequest {
    uint64_t roomId;
    Address roomSearchableIntAttrExternal;
    uint32_t roomSearchableIntAttrExternalNum;
    Address roomSearchableBinAttrExternal;
    uint32_t roomSearchableBinAttrExternalNum;
    Address roomBinAttrExternal;
    uint32_t roomBinAttrExternalNum;
};
static_assert(sizeof(SceNpMatching2SetRoomDataExternalRequest) == 0x20);

struct SceNpMatching2SetRoomDataInternalRequest {
    uint64_t roomId;
    uint32_t flagFilter;
    uint32_t flagAttr;
    Address roomBinAttrInternal;
    uint32_t roomBinAttrInternalNum;
    Address passwordConfig; // {u8 groupId, u8 withPassword, u8 padding}
    uint32_t passwordConfigNum;
    Address passwordSlotMask;
    Address ownerPrivilegeRank;
    uint32_t ownerPrivilegeRankNum;
    uint8_t padding[4];
};
static_assert(sizeof(SceNpMatching2SetRoomDataInternalRequest) == 0x30);

struct SceNpMatching2GetRoomDataInternalRequest {
    uint64_t roomId;
    Address attrId;
    uint32_t attrIdNum;
};

struct SceNpMatching2SetRoomMemberDataInternalRequest {
    uint64_t roomId;
    uint16_t memberId;
    uint8_t teamId;
    uint8_t padding[5];
    uint32_t flagFilter;
    uint32_t flagAttr;
    Address roomMemberBinAttrInternal;
    uint32_t roomMemberBinAttrInternalNum;
};
static_assert(offsetof(SceNpMatching2SetRoomMemberDataInternalRequest, roomMemberBinAttrInternal) == 0x18);

struct SceNpMatching2GetRoomMemberDataInternalRequest {
    uint64_t roomId;
    uint16_t memberId;
    uint8_t padding[6];
    Address attrId;
    uint32_t attrIdNum;
};

struct SceNpMatching2SendRoomMessageRequest {
    uint64_t roomId;
    uint8_t castType;
    uint8_t padding[3];
    union {
        uint16_t unicastTarget;
        struct {
            Address memberId;
            uint32_t memberIdNum;
        } multicastTarget;
    } dst;
    Address msg;
    uint32_t msgLen;
    int32_t option;
};
static_assert(offsetof(SceNpMatching2SendRoomMessageRequest, msg) == 0x14);

struct SceNpMatching2SetUserInfoRequest {
    uint16_t serverId;
    uint8_t padding[2];
    Address userBinAttr;
    uint32_t userBinAttrNum;
};

// Event data

struct SceNpMatching2RoomMemberUpdateInfo {
    Address roomMemberDataInternal;
    uint8_t eventCause;
    uint8_t padding[3];
    SceNpMatching2PresenceOptionData optData;
};

struct SceNpMatching2RoomUpdateInfo {
    uint8_t eventCause;
    uint8_t padding[3];
    int32_t errorCode;
    SceNpMatching2PresenceOptionData optData;
};
static_assert(offsetof(SceNpMatching2RoomUpdateInfo, optData) == 8);

struct SceNpMatching2RoomDataInternalUpdateInfo {
    Address newRoomDataInternal;
    Address newFlagAttr;
    Address prevFlagAttr;
    Address newRoomPasswordSlotMask;
    Address prevRoomPasswordSlotMask;
    Address newRoomGroup;
    uint32_t newRoomGroupNum;
    Address newRoomBinAttrInternal;
    uint32_t newRoomBinAttrInternalNum;
};
static_assert(offsetof(SceNpMatching2RoomDataInternalUpdateInfo, newRoomBinAttrInternal) == 0x1c);

struct SceNpMatching2RoomMemberDataInternalUpdateInfo {
    Address newRoomMemberDataInternal;
    Address newFlagAttr;
    Address prevFlagAttr;
    Address newTeamId;
    Address newRoomMemberBinAttrInternal;
    uint32_t newRoomMemberBinAttrInternalNum;
};
static_assert(offsetof(SceNpMatching2RoomMemberDataInternalUpdateInfo, newRoomMemberBinAttrInternal) == 0x10);

struct SceNpMatching2RoomMessageInfo {
    uint8_t filtered;
    uint8_t castType;
    uint8_t padding[2];
    Address dst;
    Address srcMember;
    Address msg;
    uint32_t msgLen;
};

struct SceNpMatching2SignalingNetInfo {
    uint32_t size;
    uint32_t localAddr;
    uint32_t mappedAddr;
    uint32_t natStatus;
};

// Builds the data of an event in host memory, with pointers as offsets, then copies it to the guest in one block
class GuestData {
public:
    static constexpr uint32_t NONE = UINT32_MAX;

    uint32_t reserve(size_t size, size_t align = 8) {
        const size_t off = (buf.size() + align - 1) & ~(align - 1);
        buf.resize(off + std::max<size_t>(size, 1));
        return static_cast<uint32_t>(off);
    }
    template <typename T>
    void write(uint32_t off, const T &value) { std::memcpy(buf.data() + off, &value, sizeof(T)); }
    template <typename T>
    uint32_t add(const T &value) {
        const uint32_t off = reserve(sizeof(T));
        write(off, value);
        return off;
    }
    // NONE (a NULL pointer) for no data: games tell an attribute without data by its NULL pointer, e.g. Minecraft
    // only connects a slot when the host's member attribute 0x59 has none
    uint32_t bytes(const uint8_t *data, size_t size) {
        if (!size)
            return NONE;
        const uint32_t off = reserve(size, 4);
        if (size)
            std::memcpy(buf.data() + off, data, size);
        return off;
    }
    // Points the pointer at field to target, or leaves it NULL
    void ptr(uint32_t field, uint32_t target) {
        if (target == NONE) {
            write<uint32_t>(field, 0);
            return;
        }
        write<uint32_t>(field, target);
        fixups.push_back(field);
    }
    // What a pointer field set with ptr() points to, NONE when NULL
    uint32_t read_ptr(uint32_t field) const {
        if (std::find(fixups.begin(), fixups.end(), field) == fixups.end())
            return NONE;
        uint32_t v;
        std::memcpy(&v, buf.data() + field, 4);
        return v;
    }
    Address commit(MemState &mem, const char *name) {
        if (buf.empty())
            return 0;
        const Address base = alloc(mem, static_cast<uint32_t>(buf.size()), name);
        if (!base)
            return 0;
        for (const uint32_t f : fixups) {
            uint32_t v;
            std::memcpy(&v, buf.data() + f, 4);
            v += base;
            std::memcpy(buf.data() + f, &v, 4);
        }
        std::memcpy(Ptr<uint8_t>(base).get(mem), buf.data(), buf.size());
        return base;
    }

private:
    std::vector<uint8_t> buf;
    std::vector<uint32_t> fixups;
};

static void fill_npid(np::SceNpId &id, const std::string &npid) {
    std::memset(&id, 0, sizeof(id));
    std::memcpy(id.handle.data, npid.data(), std::min(npid.size(), sizeof(id.handle.data)));
}

static std::string npid_of(const np::SceNpId &id) {
    return std::string(id.handle.data, strnlen(id.handle.data, sizeof(id.handle.data)));
}

static uint32_t put_bin_attrs(GuestData &g, const std::vector<m2::BinAttr> &attrs) {
    if (attrs.empty())
        return GuestData::NONE;
    const uint32_t arr = g.reserve(sizeof(SceNpMatching2BinAttr) * attrs.size());
    for (size_t i = 0; i < attrs.size(); i++) {
        const uint32_t at = arr + static_cast<uint32_t>(i * sizeof(SceNpMatching2BinAttr));
        SceNpMatching2BinAttr a{};
        a.id = attrs[i].id;
        a.size = static_cast<uint32_t>(attrs[i].data.size());
        g.write(at, a);
        g.ptr(at + offsetof(SceNpMatching2BinAttr, ptr), g.bytes(attrs[i].data.data(), attrs[i].data.size()));
    }
    return arr;
}

static uint32_t put_int_attrs(GuestData &g, const std::vector<m2::IntAttr> &attrs) {
    if (attrs.empty())
        return GuestData::NONE;
    const uint32_t arr = g.reserve(sizeof(SceNpMatching2IntAttr) * attrs.size());
    for (size_t i = 0; i < attrs.size(); i++) {
        SceNpMatching2IntAttr a{};
        a.id = attrs[i].id;
        a.num = attrs[i].num;
        g.write(arr + static_cast<uint32_t>(i * sizeof(a)), a);
    }
    return arr;
}

static uint32_t put_groups(GuestData &g, const std::vector<m2::RoomGroup> &groups) {
    if (groups.empty())
        return GuestData::NONE;
    const uint32_t arr = g.reserve(sizeof(SceNpMatching2RoomGroup) * groups.size());
    for (size_t i = 0; i < groups.size(); i++) {
        SceNpMatching2RoomGroup r{};
        r.groupId = groups[i].group_id;
        r.withPassword = groups[i].with_password;
        r.withLabel = !groups[i].label.empty();
        std::memcpy(r.label, groups[i].label.data(), std::min<size_t>(groups[i].label.size(), sizeof(r.label)));
        r.slotNum = groups[i].slot_num;
        r.curGroupMemberNum = groups[i].cur_group_member_num;
        g.write(arr + static_cast<uint32_t>(i * sizeof(r)), r);
    }
    return arr;
}

// One member, at a given place (members of a room are an array that is also a linked list)
static void put_member_at(GuestData &g, uint32_t at, const m2::Member &m, uint32_t groups, const std::vector<m2::RoomGroup> &room_groups) {
    SceNpMatching2RoomMemberDataInternal d{};
    fill_npid(d.npId, m.npid);
    d.joinDate = m.join_date;
    d.memberId = m.member_id;
    d.teamId = m.team_id;
    d.natType = m.nat_type;
    d.flagAttr = m.flag_attr;
    d.roomMemberBinAttrInternalNum = static_cast<uint32_t>(m.bin_attrs.size());
    g.write(at, d);
    g.ptr(at + offsetof(SceNpMatching2RoomMemberDataInternal, next), GuestData::NONE);
    uint32_t group = GuestData::NONE;
    for (size_t i = 0; i < room_groups.size() && groups != GuestData::NONE; i++)
        if (room_groups[i].group_id == m.group_id && m.group_id)
            group = groups + static_cast<uint32_t>(i * sizeof(SceNpMatching2RoomGroup));
    g.ptr(at + offsetof(SceNpMatching2RoomMemberDataInternal, roomGroup), group);
    uint32_t attrs = GuestData::NONE;
    if (!m.bin_attrs.empty()) {
        attrs = g.reserve(sizeof(SceNpMatching2RoomMemberBinAttrInternal) * m.bin_attrs.size());
        for (size_t i = 0; i < m.bin_attrs.size(); i++) {
            const uint32_t a = attrs + static_cast<uint32_t>(i * sizeof(SceNpMatching2RoomMemberBinAttrInternal));
            SceNpMatching2RoomMemberBinAttrInternal b{};
            b.updateDate = m.bin_attrs[i].update_date;
            b.data.id = m.bin_attrs[i].data.id;
            b.data.size = static_cast<uint32_t>(m.bin_attrs[i].data.data.size());
            g.write(a, b);
            g.ptr(a + offsetof(SceNpMatching2RoomMemberBinAttrInternal, data) + offsetof(SceNpMatching2BinAttr, ptr),
                g.bytes(m.bin_attrs[i].data.data.data(), m.bin_attrs[i].data.data.size()));
        }
    }
    g.ptr(at + offsetof(SceNpMatching2RoomMemberDataInternal, roomMemberBinAttrInternal), attrs);
}

static uint32_t put_member(GuestData &g, const m2::Member &m) {
    const uint32_t at = g.reserve(sizeof(SceNpMatching2RoomMemberDataInternal));
    put_member_at(g, at, m, GuestData::NONE, {});
    return at;
}

static uint64_t joined_slot_mask(const m2::RoomDataInternal &room) {
    uint64_t mask = 0;
    for (const auto &m : room.members)
        if (m.member_id >= 1 && m.member_id <= 64)
            mask |= 1ull << ((m.member_id - 1) & 63);
    return mask;
}

static uint32_t put_room_internal(GuestData &g, const m2::RoomDataInternal &room, const std::string &self_npid) {
    const uint32_t at = g.reserve(sizeof(SceNpMatching2RoomDataInternal));
    SceNpMatching2RoomDataInternal r{};
    r.serverId = room.server_id;
    r.worldId = room.world_id;
    r.lobbyId = room.lobby_id;
    r.roomId = room.room_id;
    r.passwordSlotMask = room.password_slot_mask;
    r.joinedSlotMask = joined_slot_mask(room);
    r.maxSlot = room.max_slot;
    r.membersNum = static_cast<uint32_t>(room.members.size());
    r.roomGroupNum = static_cast<uint32_t>(room.groups.size());
    r.flagAttr = room.flag_attr;
    r.roomBinAttrInternalNum = static_cast<uint32_t>(room.bin_attrs.size());
    g.write(at, r);

    const uint32_t groups = put_groups(g, room.groups);
    g.ptr(at + offsetof(SceNpMatching2RoomDataInternal, roomGroup), groups);

    uint32_t members = GuestData::NONE, me = GuestData::NONE, owner = GuestData::NONE;
    if (!room.members.empty()) {
        members = g.reserve(sizeof(SceNpMatching2RoomMemberDataInternal) * room.members.size());
        for (size_t i = 0; i < room.members.size(); i++) {
            const uint32_t m = members + static_cast<uint32_t>(i * sizeof(SceNpMatching2RoomMemberDataInternal));
            put_member_at(g, m, room.members[i], groups, room.groups);
            if (i + 1 < room.members.size())
                g.ptr(m + offsetof(SceNpMatching2RoomMemberDataInternal, next), m + sizeof(SceNpMatching2RoomMemberDataInternal));
            if (room.members[i].npid == self_npid)
                me = m;
            if (room.members[i].member_id == room.owner_id)
                owner = m;
        }
    }
    g.ptr(at + offsetof(SceNpMatching2RoomDataInternal, members), members);
    g.ptr(at + offsetof(SceNpMatching2RoomDataInternal, me), me);
    g.ptr(at + offsetof(SceNpMatching2RoomDataInternal, owner), owner);

    uint32_t attrs = GuestData::NONE;
    if (!room.bin_attrs.empty()) {
        attrs = g.reserve(sizeof(SceNpMatching2RoomBinAttrInternal) * room.bin_attrs.size());
        for (size_t i = 0; i < room.bin_attrs.size(); i++) {
            const uint32_t a = attrs + static_cast<uint32_t>(i * sizeof(SceNpMatching2RoomBinAttrInternal));
            SceNpMatching2RoomBinAttrInternal b{};
            b.updateDate = room.bin_attrs[i].update_date;
            b.updateMemberId = room.bin_attrs[i].update_member_id;
            b.data.id = room.bin_attrs[i].data.id;
            b.data.size = static_cast<uint32_t>(room.bin_attrs[i].data.data.size());
            g.write(a, b);
            g.ptr(a + offsetof(SceNpMatching2RoomBinAttrInternal, data) + offsetof(SceNpMatching2BinAttr, ptr),
                g.bytes(room.bin_attrs[i].data.data.data(), room.bin_attrs[i].data.data.size()));
        }
    }
    g.ptr(at + offsetof(SceNpMatching2RoomDataInternal, roomBinAttrInternal), attrs);
    return at;
}

static uint32_t put_rooms_external(GuestData &g, const std::vector<m2::RoomDataExternal> &rooms) {
    if (rooms.empty())
        return GuestData::NONE;
    const uint32_t arr = g.reserve(sizeof(SceNpMatching2RoomDataExternal) * rooms.size());
    for (size_t i = 0; i < rooms.size(); i++) {
        const auto &room = rooms[i];
        const uint32_t at = arr + static_cast<uint32_t>(i * sizeof(SceNpMatching2RoomDataExternal));
        SceNpMatching2RoomDataExternal r{};
        r.serverId = room.server_id;
        r.worldId = room.world_id;
        r.publicSlotNum = room.public_slot_num;
        r.privateSlotNum = room.private_slot_num;
        r.lobbyId = room.lobby_id;
        r.roomId = room.room_id;
        r.openPublicSlotNum = room.open_public_slot_num;
        r.maxSlot = room.max_slot;
        r.openPrivateSlotNum = room.open_private_slot_num;
        r.curMemberNum = room.cur_member_num;
        r.passwordSlotMask = room.password_slot_mask;
        r.roomGroupNum = static_cast<uint32_t>(room.groups.size());
        r.flagAttr = room.flag_attr;
        r.roomSearchableIntAttrExternalNum = static_cast<uint32_t>(room.searchable_int_attrs.size());
        r.roomSearchableBinAttrExternalNum = static_cast<uint32_t>(room.searchable_bin_attrs.size());
        r.roomBinAttrExternalNum = static_cast<uint32_t>(room.bin_attrs.size());
        g.write(at, r);
        g.ptr(at + offsetof(SceNpMatching2RoomDataExternal, next), i + 1 < rooms.size() ? at + sizeof(SceNpMatching2RoomDataExternal) : GuestData::NONE);
        np::SceNpId owner{};
        fill_npid(owner, room.owner_npid);
        g.ptr(at + offsetof(SceNpMatching2RoomDataExternal, owner), g.add(owner));
        g.ptr(at + offsetof(SceNpMatching2RoomDataExternal, roomGroup), put_groups(g, room.groups));
        g.ptr(at + offsetof(SceNpMatching2RoomDataExternal, roomSearchableIntAttrExternal), put_int_attrs(g, room.searchable_int_attrs));
        g.ptr(at + offsetof(SceNpMatching2RoomDataExternal, roomSearchableBinAttrExternal), put_bin_attrs(g, room.searchable_bin_attrs));
        g.ptr(at + offsetof(SceNpMatching2RoomDataExternal, roomBinAttrExternal), put_bin_attrs(g, room.bin_attrs));
    }
    return arr;
}

static void put_opt_data(SceNpMatching2PresenceOptionData &out, const m2::Bytes &data) {
    std::memset(&out, 0, sizeof(out));
    out.length = static_cast<uint32_t>(std::min<size_t>(data.size(), sizeof(out.data)));
    std::memcpy(out.data, data.data(), out.length);
}

// Reading the game's requests

static std::vector<m2::BinAttr> read_bin_attrs(MemState &mem, Address arr, uint32_t num) {
    std::vector<m2::BinAttr> out;
    if (!arr)
        return out;
    for (uint32_t i = 0; i < num; i++) {
        const auto &a = *Ptr<SceNpMatching2BinAttr>(arr + i * sizeof(SceNpMatching2BinAttr)).get(mem);
        m2::BinAttr attr{ a.id, {} };
        if (a.ptr && a.size)
            attr.data.assign(Ptr<uint8_t>(a.ptr).get(mem), Ptr<uint8_t>(a.ptr).get(mem) + a.size);
        out.push_back(std::move(attr));
    }
    return out;
}

static std::vector<m2::IntAttr> read_int_attrs(MemState &mem, Address arr, uint32_t num) {
    std::vector<m2::IntAttr> out;
    if (!arr)
        return out;
    for (uint32_t i = 0; i < num; i++) {
        const auto &a = *Ptr<SceNpMatching2IntAttr>(arr + i * sizeof(SceNpMatching2IntAttr)).get(mem);
        out.push_back({ a.id, a.num });
    }
    return out;
}

static std::vector<uint16_t> read_u16s(MemState &mem, Address arr, uint32_t num) {
    std::vector<uint16_t> out;
    if (!arr)
        return out;
    for (uint32_t i = 0; i < num; i++)
        out.push_back(*Ptr<uint16_t>(arr + i * 2).get(mem));
    return out;
}

static m2::Bytes read_bytes(MemState &mem, Address ptr, size_t size) {
    if (!ptr)
        return {};
    const uint8_t *p = Ptr<uint8_t>(ptr).get(mem);
    return m2::Bytes(p, p + size);
}

static m2::Bytes read_opt_data(const SceNpMatching2PresenceOptionData &opt) {
    return m2::Bytes(opt.data, opt.data + std::min<uint32_t>(opt.length, sizeof(opt.data)));
}

static uint32_t server_error(const m2::Result<m2::Empty> &r) {
    if (r.no_reply)
        return SCE_NP_MATCHING2_ERROR_TIMEDOUT;
    switch (r.error) {
    case rpcn::ErrorType::NoError: return 0;
    case rpcn::ErrorType::Malformed:
    case rpcn::ErrorType::Invalid:
    case rpcn::ErrorType::InvalidInput: return SCE_NP_MATCHING2_SERVER_ERROR_BAD_REQUEST;
    case rpcn::ErrorType::RoomMissing: return SCE_NP_MATCHING2_SERVER_ERROR_NO_SUCH_ROOM;
    case rpcn::ErrorType::RoomAlreadyJoined: return SCE_NP_MATCHING2_SERVER_ERROR_ALREADY_JOINED;
    case rpcn::ErrorType::RoomFull: return SCE_NP_MATCHING2_SERVER_ERROR_ROOM_FULL;
    case rpcn::ErrorType::RoomPasswordMismatch: return SCE_NP_MATCHING2_SERVER_ERROR_PASSWORD_MISMATCH;
    case rpcn::ErrorType::RoomPasswordMissing: return SCE_NP_MATCHING2_SERVER_ERROR_NO_PASSWORD;
    case rpcn::ErrorType::RoomGroupNoJoinLabel: return SCE_NP_MATCHING2_SERVER_ERROR_NO_JOIN_GROUP_LABEL;
    case rpcn::ErrorType::RoomGroupFull: return SCE_NP_MATCHING2_SERVER_ERROR_GROUP_FULL;
    case rpcn::ErrorType::RoomGroupJoinLabelNotFound: return SCE_NP_MATCHING2_SERVER_ERROR_NO_JOIN_GROUP_LABEL;
    case rpcn::ErrorType::RoomGroupMaxSlotMismatch: return SCE_NP_MATCHING2_SERVER_ERROR_MAX_OVER_SLOT_GROUP;
    case rpcn::ErrorType::Unauthorized: return SCE_NP_MATCHING2_SERVER_ERROR_FORBIDDEN;
    default: return SCE_NP_MATCHING2_SERVER_ERROR_SERVICE_UNAVAILABLE;
    }
}

template <typename T>
static uint32_t server_error(const m2::Result<T> &r) {
    m2::Result<m2::Empty> e;
    e.error = r.error;
    e.no_reply = r.no_reply;
    return server_error(e);
}

// State

struct Matching2Room {
    m2::RoomDataInternal data;
    uint16_t my_member_id = 0;
};

struct Matching2Context {
    uint16_t id = 0;
    std::string npid;
    m2::ComId com_id{};
    bool started = false;
    uint16_t server_id = 0;
    SceNpMatching2RequestOptParam default_opt{};
    Address room_cb = 0, room_arg = 0;
    Address msg_cb = 0, msg_arg = 0;
    Address sig_cb = 0, sig_arg = 0;
    int32_t signaling_ctx = 0;
    std::optional<Matching2Room> room;
    // Members whose connection the game has been told about, by member id
    std::map<uint16_t, bool> established;
};

struct Matching2State {
    std::mutex mutex;
    bool inited = false;
    std::map<uint16_t, Matching2Context> contexts;
    uint16_t next_ctx_id = 1;
    uint32_t next_req_id = 1;
    Address context_cb = 0, context_arg = 0;

    // The library's thread: runs the queued tasks and polls signaling, and calls the game's callbacks.
    // Created by the first Init, it runs until the app ends.
    ThreadStateRef cb_thread;
    std::deque<std::function<void()>> tasks;
};

static Matching2State &state() {
    // Never destroyed: the library's thread may still use it while the app ends
    static Matching2State *s = new Matching2State;
    return *s;
}

// A guest call from a task, on the library's thread; frees the event data once the callback returns
static void call_guest(EmuEnvState &emuenv, Address fn, std::initializer_list<uint32_t> args, Address data = 0) {
    auto &s = state();
    if (fn && s.cb_thread)
        s.cb_thread->call_guest(fn, args);
    if (data)
        free(emuenv.mem, data);
}

static uint32_t lo(uint64_t v) { return static_cast<uint32_t>(v); }
static uint32_t hi(uint64_t v) { return static_cast<uint32_t>(v >> 32); }

static void queue_task(std::function<void()> task) {
    auto &s = state();
    {
        const std::lock_guard lock(s.mutex);
        s.tasks.push_back(std::move(task));
    }
}

static std::shared_ptr<m2::Client> rpcn_matching2(EmuEnvState &emuenv) {
    if (!emuenv.np.rpcn.active)
        return nullptr;
    return emuenv.np.rpcn.matching2;
}

static std::shared_ptr<np::signaling::Manager> rpcn_signaling(EmuEnvState &emuenv) {
    if (!emuenv.np.rpcn.active)
        return nullptr;
    return emuenv.np.rpcn.signaling;
}

// Signaling to the room's members: every member connects to every other, like RPCS3 does
static void connect_member(EmuEnvState &emuenv, Matching2Context &ctx, const m2::Member &m) {
    if (m.npid == ctx.npid)
        return;
    if (const auto sig = rpcn_signaling(emuenv); sig && ctx.signaling_ctx) {
        LOG_INFO("Matching2: connecting to room member {} ({})", m.member_id, m.npid);
        sig->activate(ctx.signaling_ctx, m.npid);
    }
}

static void disconnect_member(EmuEnvState &emuenv, Matching2Context &ctx, const std::string &npid) {
    if (const auto sig = rpcn_signaling(emuenv); sig && ctx.signaling_ctx)
        if (const auto conn = sig->find_connection(ctx.signaling_ctx, npid))
            sig->deactivate(ctx.signaling_ctx, *conn);
}

static const m2::Member *member_by_npid(const Matching2Context &ctx, const std::string &npid) {
    if (!ctx.room)
        return nullptr;
    for (const auto &m : ctx.room->data.members)
        if (m.npid == npid)
            return &m;
    return nullptr;
}

static const m2::Member *member_by_id(const Matching2Context &ctx, uint16_t id) {
    if (!ctx.room)
        return nullptr;
    for (const auto &m : ctx.room->data.members)
        if (m.member_id == id)
            return &m;
    return nullptr;
}

// Turns the signaling's events into the game's Matching2 signaling events. Called on the worker.
static void poll_signaling(EmuEnvState &emuenv) {
    auto &s = state();
    const auto sig = rpcn_signaling(emuenv);
    if (!sig)
        return;
    struct Delivery {
        Address fn, arg;
        uint16_t ctx;
        uint64_t room_id;
        uint16_t member;
        uint16_t event;
    };
    std::vector<Delivery> out;
    {
        const std::lock_guard lock(s.mutex);
        for (auto &[id, ctx] : s.contexts) {
            if (!ctx.signaling_ctx)
                continue;
            for (const auto &e : sig->take_events(ctx.signaling_ctx)) {
                if (e.event != np::signaling::EVENT_ESTABLISHED && e.event != np::signaling::EVENT_DEAD)
                    continue;
                const auto info = sig->get_connection(ctx.signaling_ctx, e.conn_id);
                if (!info)
                    continue;
                const m2::Member *m = member_by_npid(ctx, info->npid);
                if (!m || !ctx.room)
                    continue;
                const bool established = e.event == np::signaling::EVENT_ESTABLISHED;
                auto &known = ctx.established[m->member_id];
                if (known == established)
                    continue;
                known = established;
                LOG_INFO("Matching2: connection to member {} ({}) {}", m->member_id, m->npid, established ? "established" : "dead");
                out.push_back({ ctx.sig_cb, ctx.sig_arg, id, ctx.room->data.room_id, m->member_id,
                    static_cast<uint16_t>(established ? SIGNALING_EVENT_ESTABLISHED : SIGNALING_EVENT_DEAD) });
            }
        }
    }
    for (const auto &d : out)
        call_guest(emuenv, d.fn, { d.ctx, 0, lo(d.room_id), hi(d.room_id), d.member, d.event, 0, d.arg });
}

static void handle_notification(EmuEnvState &emuenv, rpcn::NotificationType type, const m2::Bytes &data);

// The entry of the library's thread SceNpMatching2Callback
static uint32_t worker_thread(EmuEnvState &emuenv, ThreadState &thread) {
    auto &s = state();
    while (true) {
        std::function<void()> task;
        {
            const std::lock_guard lock(s.mutex);
            if (!s.tasks.empty()) {
                task = std::move(s.tasks.front());
                s.tasks.pop_front();
            }
        }
        if (task)
            task();
        else if (thread.delay_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(20), false) != SCE_KERNEL_OK)
            return 0;
        if (s.inited)
            poll_signaling(emuenv);
    }
}

// Requests

struct RequestTarget {
    uint16_t ctx_id = 0;
    uint32_t req_id = 0;
    Address cb = 0;
    Address arg = 0;
};

// Checks the context and picks the callback; writes the request id
static int begin_request(EmuEnvState &emuenv, uint16_t ctx_id, Ptr<SceNpMatching2RequestOptParam> opt, Ptr<uint32_t> req_id, RequestTarget &target, const char *export_name) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    if (!s.inited)
        return SCE_NP_MATCHING2_ERROR_NOT_INITIALIZED;
    const auto it = s.contexts.find(ctx_id);
    if (it == s.contexts.end())
        return SCE_NP_MATCHING2_ERROR_CONTEXT_NOT_FOUND;
    if (!it->second.started)
        return SCE_NP_MATCHING2_ERROR_CONTEXT_NOT_STARTED;
    const SceNpMatching2RequestOptParam p = opt ? *opt.get(emuenv.mem) : it->second.default_opt;
    target.ctx_id = ctx_id;
    target.req_id = s.next_req_id++;
    target.cb = p.cbFunc;
    target.arg = p.cbFuncArg;
    if (req_id)
        *req_id.get(emuenv.mem) = target.req_id;
    LOG_DEBUG("Matching2: {} request {}", export_name, target.req_id);
    return 0;
}

static void finish_request(EmuEnvState &emuenv, const RequestTarget &t, uint16_t event, uint32_t error, GuestData *data) {
    const Address guest = data && !error ? data->commit(emuenv.mem, "SceNpMatching2 event") : 0;
    if (error)
        LOG_WARN("Matching2: request {} (event {:#x}) failed with {:#x}", t.req_id, event, error);
    else
        LOG_INFO("Matching2: request {} (event {:#x}) done", t.req_id, event);
    call_guest(emuenv, t.cb, { t.ctx_id, t.req_id, event, error, guest, t.arg }, guest);
}

static m2::ComId com_id_of(uint16_t ctx_id) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    const auto it = s.contexts.find(ctx_id);
    return it == s.contexts.end() ? m2::ComId{} : it->second.com_id;
}

static std::string self_npid(uint16_t ctx_id) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    const auto it = s.contexts.find(ctx_id);
    return it == s.contexts.end() ? std::string{} : it->second.npid;
}

// Remembers the room the player is now in and connects to its members
static void enter_room(EmuEnvState &emuenv, uint16_t ctx_id, const m2::RoomDataInternal &room) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    const auto it = s.contexts.find(ctx_id);
    if (it == s.contexts.end())
        return;
    auto &ctx = it->second;
    ctx.room = Matching2Room{ room, 0 };
    ctx.established.clear();
    for (const auto &m : room.members) {
        if (m.npid == ctx.npid)
            ctx.room->my_member_id = m.member_id;
        else
            connect_member(emuenv, ctx, m);
    }
    LOG_INFO("Matching2: in room {} as member {}, {} member(s)", room.room_id, ctx.room->my_member_id, room.members.size());
}

// Called with the state's mutex held. With notify, the game gets a Dead signaling event for each member it was
// connected to, as leaving a room ends those connections (Minecraft waits for them before it leaves the world).
static void leave_room_state(EmuEnvState &emuenv, Matching2Context &ctx, uint16_t ctx_id = 0, bool notify = false) {
    if (!ctx.room)
        return;
    for (const auto &m : ctx.room->data.members)
        if (m.npid != ctx.npid)
            disconnect_member(emuenv, ctx, m.npid);
    if (notify && ctx.sig_cb) {
        const uint64_t room_id = ctx.room->data.room_id;
        for (const auto &[member, established] : ctx.established) {
            if (!established)
                continue;
            LOG_INFO("Matching2: connection to member {} dead (left the room)", member);
            state().tasks.push_back([&emuenv, fn = ctx.sig_cb, arg = ctx.sig_arg, ctx_id, room_id, member] {
                call_guest(emuenv, fn, { ctx_id, 0, lo(room_id), hi(room_id), member, SIGNALING_EVENT_DEAD, 0, arg });
            });
        }
    }
    ctx.room.reset();
    ctx.established.clear();
}

static void handle_notification(EmuEnvState &emuenv, rpcn::NotificationType type, const m2::Bytes &data) {
    auto &s = state();
    // Rooms are per context; RPCN knows one player, so the notification goes to the context in that room
    auto find_ctx = [&](uint64_t room_id) -> Matching2Context * {
        for (auto &[id, ctx] : s.contexts)
            if (ctx.room && ctx.room->data.room_id == room_id)
                return &ctx;
        return nullptr;
    };

    switch (type) {
    case rpcn::NotificationType::UserJoinedRoom:
    case rpcn::NotificationType::UserLeftRoom: {
        m2::MemberUpdate u;
        const bool joined = type == rpcn::NotificationType::UserJoinedRoom;
        if (!(joined ? m2::parse_member_joined(data, u) : m2::parse_member_left(data, u)))
            return;
        Address fn = 0, arg = 0;
        uint16_t ctx_id = 0;
        {
            const std::lock_guard lock(s.mutex);
            Matching2Context *ctx = find_ctx(u.room_id);
            if (!ctx)
                return;
            auto &members = ctx->room->data.members;
            std::erase_if(members, [&](const m2::Member &m) { return m.member_id == u.member.member_id; });
            if (joined) {
                members.push_back(u.member);
                connect_member(emuenv, *ctx, u.member);
            } else {
                disconnect_member(emuenv, *ctx, u.member.npid);
                ctx->established.erase(u.member.member_id);
            }
            fn = ctx->room_cb;
            arg = ctx->room_arg;
            ctx_id = ctx->id;
        }
        LOG_INFO("Matching2: {} ({}) {} room {}", u.member.member_id, u.member.npid, joined ? "joined" : "left", u.room_id);
        GuestData g;
        const uint32_t info = g.reserve(sizeof(SceNpMatching2RoomMemberUpdateInfo));
        SceNpMatching2RoomMemberUpdateInfo i{};
        i.eventCause = u.event_cause;
        put_opt_data(i.optData, u.opt_data);
        g.write(info, i);
        g.ptr(info + offsetof(SceNpMatching2RoomMemberUpdateInfo, roomMemberDataInternal), put_member(g, u.member));
        const Address guest = g.commit(emuenv.mem, "SceNpMatching2 room event");
        call_guest(emuenv, fn, { ctx_id, 0, lo(u.room_id), hi(u.room_id), static_cast<uint32_t>(joined ? ROOM_EVENT_MEMBER_JOINED : ROOM_EVENT_MEMBER_LEFT), guest, arg }, guest);
        break;
    }
    case rpcn::NotificationType::RoomDestroyed: {
        m2::RoomUpdate u;
        if (!m2::parse_room_destroyed(data, u))
            return;
        Address fn = 0, arg = 0;
        uint16_t ctx_id = 0;
        {
            const std::lock_guard lock(s.mutex);
            Matching2Context *ctx = find_ctx(u.room_id);
            if (!ctx)
                return;
            leave_room_state(emuenv, *ctx, ctx->id, true);
            fn = ctx->room_cb;
            arg = ctx->room_arg;
            ctx_id = ctx->id;
        }
        LOG_INFO("Matching2: room {} destroyed", u.room_id);
        GuestData g;
        SceNpMatching2RoomUpdateInfo i{};
        i.eventCause = u.event_cause;
        i.errorCode = u.error_code;
        put_opt_data(i.optData, u.opt_data);
        g.add(i);
        const Address guest = g.commit(emuenv.mem, "SceNpMatching2 room event");
        call_guest(emuenv, fn, { ctx_id, 0, lo(u.room_id), hi(u.room_id), ROOM_EVENT_ROOM_DESTROYED, guest, arg }, guest);
        break;
    }
    case rpcn::NotificationType::UpdatedRoomDataInternal: {
        m2::RoomDataInternalUpdate u;
        if (!m2::parse_room_data_internal_updated(data, u))
            return;
        Address fn = 0, arg = 0;
        uint16_t ctx_id = 0;
        std::string self;
        {
            const std::lock_guard lock(s.mutex);
            Matching2Context *ctx = find_ctx(u.room_id);
            if (!ctx)
                return;
            ctx->room->data = u.room;
            fn = ctx->room_cb;
            arg = ctx->room_arg;
            ctx_id = ctx->id;
            self = ctx->npid;
        }
        GuestData g;
        const uint32_t info = g.reserve(sizeof(SceNpMatching2RoomDataInternalUpdateInfo));
        SceNpMatching2RoomDataInternalUpdateInfo i{};
        g.write(info, i);
        const uint32_t room = put_room_internal(g, u.room, self);
        g.ptr(info + offsetof(SceNpMatching2RoomDataInternalUpdateInfo, newRoomDataInternal), room);
        g.ptr(info + offsetof(SceNpMatching2RoomDataInternalUpdateInfo, newFlagAttr), room + offsetof(SceNpMatching2RoomDataInternal, flagAttr));
        g.ptr(info + offsetof(SceNpMatching2RoomDataInternalUpdateInfo, prevFlagAttr), g.add(u.prev_flag_attr));
        g.ptr(info + offsetof(SceNpMatching2RoomDataInternalUpdateInfo, newRoomPasswordSlotMask), room + offsetof(SceNpMatching2RoomDataInternal, passwordSlotMask));
        g.ptr(info + offsetof(SceNpMatching2RoomDataInternalUpdateInfo, prevRoomPasswordSlotMask), g.add(u.prev_password_slot_mask));
        // Pointers to the changed attributes of the new room data
        std::vector<uint32_t> changed;
        for (const uint16_t id : u.new_bin_attr_ids)
            for (size_t k = 0; k < u.room.bin_attrs.size(); k++)
                if (u.room.bin_attrs[k].data.id == id)
                    changed.push_back(static_cast<uint32_t>(k));
        uint32_t list = GuestData::NONE;
        if (!changed.empty()) {
            const uint32_t attrs = g.read_ptr(room + offsetof(SceNpMatching2RoomDataInternal, roomBinAttrInternal));
            list = g.reserve(4 * changed.size(), 4);
            for (size_t k = 0; k < changed.size(); k++)
                g.ptr(list + static_cast<uint32_t>(4 * k), attrs + changed[k] * static_cast<uint32_t>(sizeof(SceNpMatching2RoomBinAttrInternal)));
        }
        g.ptr(info + offsetof(SceNpMatching2RoomDataInternalUpdateInfo, newRoomBinAttrInternal), list);
        g.write<uint32_t>(info + offsetof(SceNpMatching2RoomDataInternalUpdateInfo, newRoomBinAttrInternalNum), static_cast<uint32_t>(changed.size()));
        LOG_INFO("Matching2: room {} data updated, {} changed attribute(s) of {} ids from RPCN", u.room_id, changed.size(), u.new_bin_attr_ids.size());
        const Address guest = g.commit(emuenv.mem, "SceNpMatching2 room event");
        call_guest(emuenv, fn, { ctx_id, 0, lo(u.room_id), hi(u.room_id), ROOM_EVENT_UPDATED_ROOM_DATA_INTERNAL, guest, arg }, guest);
        break;
    }
    case rpcn::NotificationType::UpdatedRoomMemberDataInternal: {
        m2::MemberDataInternalUpdate u;
        if (!m2::parse_member_data_internal_updated(data, u))
            return;
        Address fn = 0, arg = 0;
        uint16_t ctx_id = 0;
        {
            const std::lock_guard lock(s.mutex);
            Matching2Context *ctx = find_ctx(u.room_id);
            if (!ctx)
                return;
            for (auto &m : ctx->room->data.members)
                if (m.member_id == u.member.member_id)
                    m = u.member;
            fn = ctx->room_cb;
            arg = ctx->room_arg;
            ctx_id = ctx->id;
        }
        GuestData g;
        const uint32_t info = g.reserve(sizeof(SceNpMatching2RoomMemberDataInternalUpdateInfo));
        g.write(info, SceNpMatching2RoomMemberDataInternalUpdateInfo{});
        const uint32_t member = put_member(g, u.member);
        g.ptr(info + offsetof(SceNpMatching2RoomMemberDataInternalUpdateInfo, newRoomMemberDataInternal), member);
        g.ptr(info + offsetof(SceNpMatching2RoomMemberDataInternalUpdateInfo, newFlagAttr), member + offsetof(SceNpMatching2RoomMemberDataInternal, flagAttr));
        g.ptr(info + offsetof(SceNpMatching2RoomMemberDataInternalUpdateInfo, prevFlagAttr), g.add(u.prev_flag_attr));
        g.ptr(info + offsetof(SceNpMatching2RoomMemberDataInternalUpdateInfo, newTeamId), member + offsetof(SceNpMatching2RoomMemberDataInternal, teamId));
        // Pointers to the changed attributes, inside the member's attribute array (laid out right after the member)
        std::vector<uint32_t> changed;
        for (const uint16_t id : u.new_bin_attr_ids)
            for (size_t k = 0; k < u.member.bin_attrs.size(); k++)
                if (u.member.bin_attrs[k].data.id == id)
                    changed.push_back(static_cast<uint32_t>(k));
        uint32_t list = GuestData::NONE;
        if (!changed.empty()) {
            const uint32_t attrs = g.read_ptr(member + offsetof(SceNpMatching2RoomMemberDataInternal, roomMemberBinAttrInternal));
            list = g.reserve(4 * changed.size(), 4);
            for (size_t k = 0; k < changed.size(); k++)
                g.ptr(list + static_cast<uint32_t>(4 * k), attrs + changed[k] * static_cast<uint32_t>(sizeof(SceNpMatching2RoomMemberBinAttrInternal)));
        }
        g.ptr(info + offsetof(SceNpMatching2RoomMemberDataInternalUpdateInfo, newRoomMemberBinAttrInternal), list);
        g.write<uint32_t>(info + offsetof(SceNpMatching2RoomMemberDataInternalUpdateInfo, newRoomMemberBinAttrInternalNum), static_cast<uint32_t>(changed.size()));
        LOG_INFO("Matching2: member {} data updated in room {}, {} changed attribute(s)", u.member.member_id, u.room_id, changed.size());
        const Address guest = g.commit(emuenv.mem, "SceNpMatching2 room event");
        call_guest(emuenv, fn, { ctx_id, 0, lo(u.room_id), hi(u.room_id), ROOM_EVENT_UPDATED_ROOM_MEMBER_DATA_INTERNAL, guest, arg }, guest);
        break;
    }
    case rpcn::NotificationType::RoomMessageReceived: {
        m2::RoomMessage msg;
        if (!m2::parse_room_message(data, msg))
            return;
        Address fn = 0, arg = 0;
        uint16_t ctx_id = 0;
        {
            const std::lock_guard lock(s.mutex);
            Matching2Context *ctx = find_ctx(msg.room_id);
            if (!ctx)
                return;
            fn = ctx->msg_cb;
            arg = ctx->msg_arg;
            ctx_id = ctx->id;
        }
        GuestData g;
        const uint32_t info = g.reserve(sizeof(SceNpMatching2RoomMessageInfo));
        SceNpMatching2RoomMessageInfo i{};
        i.filtered = msg.filtered;
        i.castType = msg.cast_type;
        i.msgLen = static_cast<uint32_t>(msg.message.size());
        g.write(info, i);
        // The destination as the sender gave it: a member id, or a list of them
        uint32_t dst = GuestData::NONE;
        if (msg.cast_type == CAST_TYPE_UNICAST && !msg.destinations.empty()) {
            dst = g.reserve(8);
            g.write<uint16_t>(dst, msg.destinations[0]);
        } else if (msg.cast_type == CAST_TYPE_MULTICAST || msg.cast_type == CAST_TYPE_MULTICAST_TEAM) {
            dst = g.reserve(8);
            const uint32_t ids = g.reserve(2 * std::max<size_t>(msg.destinations.size(), 1), 2);
            for (size_t k = 0; k < msg.destinations.size(); k++)
                g.write<uint16_t>(ids + static_cast<uint32_t>(2 * k), msg.destinations[k]);
            g.ptr(dst, ids);
            g.write<uint32_t>(dst + 4, static_cast<uint32_t>(msg.destinations.size()));
        }
        g.ptr(info + offsetof(SceNpMatching2RoomMessageInfo, dst), dst);
        // SceNpId, with room for the PS3's SceNpUserInfo2 pointers after it
        const uint32_t src = g.reserve(sizeof(np::SceNpId) + 8);
        np::SceNpId id{};
        fill_npid(id, msg.src_npid);
        g.write(src, id);
        g.ptr(info + offsetof(SceNpMatching2RoomMessageInfo, srcMember), src);
        g.ptr(info + offsetof(SceNpMatching2RoomMessageInfo, msg), g.bytes(msg.message.data(), msg.message.size()));
        const Address guest = g.commit(emuenv.mem, "SceNpMatching2 room message");
        call_guest(emuenv, fn, { ctx_id, 0, lo(msg.room_id), hi(msg.room_id), msg.src_member_id, ROOM_MSG_EVENT_MESSAGE, guest, arg }, guest);
        break;
    }
    default:
        break;
    }
}

// Exports

EXPORT(int, sceNpMatching2Init, uint32_t poolSize, int32_t threadPriority, int32_t cpuAffinityMask, uint32_t threadStackSize) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    // The state outlives the app: after a relaunch its thread is not one of this kernel's, and the app that
    // initialized the library is gone
    if (s.cb_thread && emuenv.kernel.get_thread(s.cb_thread->id) != s.cb_thread) {
        s.cb_thread = {};
        s.inited = false;
        s.tasks.clear();
        s.contexts.clear();
        s.context_cb = 0;
        s.context_arg = 0;
    }
    if (s.inited)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_ALREADY_INITIALIZED);
    if (!s.cb_thread) {
        const int priority = threadPriority ? threadPriority : SCE_KERNEL_DEFAULT_PRIORITY_USER;
        const int stack = threadStackSize ? static_cast<int>(threadStackSize) : 0x4000;
        const HostEntry entry = [&emuenv](ThreadState &thread) { return worker_thread(emuenv, thread); };
        s.cb_thread = emuenv.kernel.create_thread(emuenv.mem, "SceNpMatching2Callback", entry, priority, cpuAffinityMask, stack, 0);
        if (!s.cb_thread)
            return RET_ERROR(SCE_NP_MATCHING2_ERROR_ALREADY_INITIALIZED);
        if (const int err = s.cb_thread->start(0, Ptr<void>()))
            return err;
    }
    s.tasks.clear();
    s.inited = true;
    if (const auto m = rpcn_matching2(emuenv))
        m->set_notification_handler([&emuenv](rpcn::NotificationType type, const m2::Bytes &data) {
            queue_task([&emuenv, type, data] { handle_notification(emuenv, type, data); });
        });
    else
        LOG_WARN("Matching2: not signed in to RPCN, rooms will not work");
    return 0;
}

EXPORT(int, sceNpMatching2Term) {
    auto &s = state();
    {
        const std::lock_guard lock(s.mutex);
        if (!s.inited)
            return RET_ERROR(SCE_NP_MATCHING2_ERROR_NOT_INITIALIZED);
        s.inited = false;
        s.tasks.clear();
        if (const auto sig = rpcn_signaling(emuenv))
            for (auto &[id, ctx] : s.contexts) {
                leave_room_state(emuenv, ctx);
                if (ctx.signaling_ctx)
                    sig->destroy_ctx(ctx.signaling_ctx);
            }
        s.contexts.clear();
    }
    if (const auto m = rpcn_matching2(emuenv))
        m->set_notification_handler(nullptr);
    return 0;
}

EXPORT(int, sceNpMatching2CreateContext, Ptr<np::SceNpId> npId, Ptr<np::CommunicationID> commId, Address passPhrase, Ptr<uint16_t> ctxId) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    if (!s.inited)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_NOT_INITIALIZED);
    if (!commId || !ctxId)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    if (s.contexts.size() >= 8)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_CONTEXT_MAX);
    Matching2Context ctx;
    ctx.id = s.next_ctx_id++;
    ctx.npid = npId ? npid_of(*npId.get(emuenv.mem)) : emuenv.np.rpcn.npid;
    if (ctx.npid.empty())
        ctx.npid = emuenv.np.rpcn.npid;
    const auto &c = *commId.get(emuenv.mem);
    const std::string com = fmt::format("{:.9s}_{:02}", std::string(c.data, strnlen(c.data, sizeof(c.data))), c.num);
    std::memcpy(ctx.com_id.data(), com.data(), std::min(com.size(), ctx.com_id.size()));
    *ctxId.get(emuenv.mem) = ctx.id;
    LOG_INFO("Matching2: context {} for {} as {}", ctx.id, com, ctx.npid);
    s.contexts.emplace(ctx.id, std::move(ctx));
    return 0;
}

EXPORT(int, sceNpMatching2DestroyContext, uint16_t ctxId) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    const auto it = s.contexts.find(ctxId);
    if (it == s.contexts.end())
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_CONTEXT_NOT_FOUND);
    leave_room_state(emuenv, it->second);
    if (const auto sig = rpcn_signaling(emuenv); sig && it->second.signaling_ctx)
        sig->destroy_ctx(it->second.signaling_ctx);
    s.contexts.erase(it);
    return 0;
}

EXPORT(int, sceNpMatching2RegisterContextCallback, Address cbFunc, Address cbFuncArg) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    if (!s.inited)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_NOT_INITIALIZED);
    s.context_cb = cbFunc;
    s.context_arg = cbFuncArg;
    return 0;
}

template <typename F>
static int with_context(uint16_t ctx_id, F &&f) {
    auto &s = state();
    const std::lock_guard lock(s.mutex);
    if (!s.inited)
        return SCE_NP_MATCHING2_ERROR_NOT_INITIALIZED;
    const auto it = s.contexts.find(ctx_id);
    if (it == s.contexts.end())
        return SCE_NP_MATCHING2_ERROR_CONTEXT_NOT_FOUND;
    return f(it->second);
}

EXPORT(int, sceNpMatching2RegisterRoomEventCallback, uint16_t ctxId, Address cbFunc, Address cbFuncArg) {
    const int r = with_context(ctxId, [&](Matching2Context &ctx) {
        ctx.room_cb = cbFunc;
        ctx.room_arg = cbFuncArg;
        return 0;
    });
    return r ? RET_ERROR(r) : 0;
}

EXPORT(int, sceNpMatching2RegisterRoomMessageCallback, uint16_t ctxId, Address cbFunc, Address cbFuncArg) {
    const int r = with_context(ctxId, [&](Matching2Context &ctx) {
        ctx.msg_cb = cbFunc;
        ctx.msg_arg = cbFuncArg;
        return 0;
    });
    return r ? RET_ERROR(r) : 0;
}

EXPORT(int, sceNpMatching2RegisterSignalingCallback, uint16_t ctxId, Address cbFunc, Address cbFuncArg) {
    const int r = with_context(ctxId, [&](Matching2Context &ctx) {
        ctx.sig_cb = cbFunc;
        ctx.sig_arg = cbFuncArg;
        return 0;
    });
    return r ? RET_ERROR(r) : 0;
}

EXPORT(int, sceNpMatching2SetDefaultRequestOptParam, uint16_t ctxId, Ptr<SceNpMatching2RequestOptParam> optParam) {
    if (!optParam)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    const int r = with_context(ctxId, [&](Matching2Context &ctx) {
        ctx.default_opt = *optParam.get(emuenv.mem);
        return 0;
    });
    return r ? RET_ERROR(r) : 0;
}

EXPORT(int, sceNpMatching2ContextStart, uint16_t ctxId, uint64_t timeout) {
    const int r = with_context(ctxId, [&](Matching2Context &ctx) -> int {
        if (ctx.started)
            return SCE_NP_MATCHING2_ERROR_CONTEXT_ALREADY_STARTED;
        return 0;
    });
    if (r)
        return RET_ERROR(r);
    queue_task([&emuenv, ctxId] {
        // The game may start the context before the RPCN login is done
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (emuenv.np.rpcn.active && emuenv.np.rpcn.service_state != SCE_NP_SERVICE_STATE_ONLINE && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const auto client = rpcn_matching2(emuenv);
        uint32_t error = 0;
        uint16_t server = 0;
        if (!client || emuenv.np.rpcn.service_state != SCE_NP_SERVICE_STATE_ONLINE) {
            error = SCE_NP_MATCHING2_ERROR_TIMEDOUT;
        } else {
            const auto servers = client->get_server_list(com_id_of(ctxId));
            if (!servers.ok() || servers.value.empty())
                error = servers.ok() ? SCE_NP_MATCHING2_SERVER_ERROR_SERVICE_UNAVAILABLE : server_error(servers);
            else
                server = servers.value.front();
        }
        auto &s = state();
        Address fn, arg;
        {
            const std::lock_guard lock(s.mutex);
            const auto it = s.contexts.find(ctxId);
            if (it == s.contexts.end())
                return;
            if (!error) {
                it->second.started = true;
                it->second.server_id = server;
                if (const auto sig = rpcn_signaling(emuenv); sig && !it->second.signaling_ctx)
                    it->second.signaling_ctx = sig->create_ctx(0, 0);
            }
            fn = s.context_cb;
            arg = s.context_arg;
        }
        LOG_INFO("Matching2: context {} {} (server {})", ctxId, error ? "failed to start" : "started", server);
        call_guest(emuenv, fn, { ctxId, static_cast<uint32_t>(error ? CONTEXT_EVENT_START_OVER : CONTEXT_EVENT_START), EVENT_CAUSE_CONTEXT_ACTION, error, arg });
    });
    return 0;
}

EXPORT(int, sceNpMatching2ContextStop, uint16_t ctxId) {
    const int r = with_context(ctxId, [&](Matching2Context &ctx) -> int {
        if (!ctx.started)
            return SCE_NP_MATCHING2_ERROR_CONTEXT_NOT_STARTED;
        ctx.started = false;
        leave_room_state(emuenv, ctx);
        return 0;
    });
    if (r)
        return RET_ERROR(r);
    queue_task([&emuenv, ctxId] {
        auto &s = state();
        Address fn, arg;
        {
            const std::lock_guard lock(s.mutex);
            fn = s.context_cb;
            arg = s.context_arg;
        }
        call_guest(emuenv, fn, { ctxId, CONTEXT_EVENT_STOP, EVENT_CAUSE_CONTEXT_ACTION, 0, arg });
    });
    return 0;
}

EXPORT(int, sceNpMatching2AbortContextStart, uint16_t ctxId) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMatching2GetServerLocal, uint16_t ctxId, Ptr<uint16_t> serverId) {
    if (!serverId)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    const int r = with_context(ctxId, [&](Matching2Context &ctx) -> int {
        if (!ctx.started)
            return SCE_NP_MATCHING2_ERROR_CONTEXT_NOT_STARTED;
        *serverId.get(emuenv.mem) = ctx.server_id;
        return 0;
    });
    return r ? RET_ERROR(r) : 0;
}

#define BEGIN_REQUEST(target)                                                                                     \
    RequestTarget target;                                                                                         \
    if (const int begin_error = begin_request(emuenv, ctxId, optParam, assignedReqId, target, export_name)) \
        return RET_ERROR(begin_error);

EXPORT(int, sceNpMatching2GetWorldInfoList, uint16_t ctxId, Ptr<SceNpMatching2GetWorldInfoListRequest> reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId) {
    if (!reqParam)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    const uint16_t server_id = reqParam.get(emuenv.mem)->serverId;
    BEGIN_REQUEST(t);
    queue_task([&emuenv, t, server_id] {
        const auto client = rpcn_matching2(emuenv);
        const auto result = client ? client->get_world_list(com_id_of(t.ctx_id), server_id) : m2::Result<std::vector<uint32_t>>{ {}, true };
        GuestData g;
        const uint32_t resp = g.reserve(8);
        uint32_t worlds = GuestData::NONE;
        if (result.ok() && !result.value.empty()) {
            worlds = g.reserve(sizeof(SceNpMatching2World) * result.value.size());
            for (size_t i = 0; i < result.value.size(); i++) {
                const uint32_t at = worlds + static_cast<uint32_t>(i * sizeof(SceNpMatching2World));
                SceNpMatching2World w{};
                w.worldId = result.value[i];
                g.write(at, w);
                g.ptr(at, i + 1 < result.value.size() ? at + sizeof(SceNpMatching2World) : GuestData::NONE);
            }
        }
        g.ptr(resp, worlds);
        g.write<uint32_t>(resp + 4, static_cast<uint32_t>(result.value.size()));
        finish_request(emuenv, t, REQUEST_EVENT_GET_WORLD_INFO_LIST, server_error(result), &g);
    });
    return 0;
}

EXPORT(int, sceNpMatching2CreateJoinRoom, uint16_t ctxId, Ptr<SceNpMatching2CreateJoinRoomRequest> reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId) {
    if (!reqParam)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    auto &mem = emuenv.mem;
    const auto &r = *reqParam.get(mem);
    m2::CreateJoinRoomRequest req;
    req.world_id = r.worldId;
    req.lobby_id = r.lobbyId;
    req.max_slot = r.maxSlot;
    req.flag_attr = r.flagAttr;
    req.room_bin_attrs_internal = read_bin_attrs(mem, r.roomBinAttrInternal, r.roomBinAttrInternalNum);
    req.searchable_int_attrs = read_int_attrs(mem, r.roomSearchableIntAttrExternal, r.roomSearchableIntAttrExternalNum);
    req.searchable_bin_attrs = read_bin_attrs(mem, r.roomSearchableBinAttrExternal, r.roomSearchableBinAttrExternalNum);
    req.room_bin_attrs_external = read_bin_attrs(mem, r.roomBinAttrExternal, r.roomBinAttrExternalNum);
    req.password = read_bytes(mem, r.roomPassword, 8);
    for (uint32_t i = 0; r.groupConfig && i < r.groupConfigNum; i++) {
        const auto &c = *Ptr<SceNpMatching2RoomGroupConfig>(r.groupConfig + i * sizeof(SceNpMatching2RoomGroupConfig)).get(mem);
        req.groups.push_back({ c.slotNum, c.withLabel ? m2::Bytes(c.label, c.label + 8) : m2::Bytes{}, c.withPassword != 0 });
    }
    if (r.passwordSlotMask)
        req.password_slot_mask = *Ptr<uint64_t>(r.passwordSlotMask).get(mem);
    for (uint32_t i = 0; r.allowedUser && i < r.allowedUserNum; i++)
        req.allowed_users.push_back(npid_of(*Ptr<np::SceNpId>(r.allowedUser + i * sizeof(np::SceNpId)).get(mem)));
    for (uint32_t i = 0; r.blockedUser && i < r.blockedUserNum; i++)
        req.blocked_users.push_back(npid_of(*Ptr<np::SceNpId>(r.blockedUser + i * sizeof(np::SceNpId)).get(mem)));
    req.join_group_label = read_bytes(mem, r.joinRoomGroupLabel, 8);
    req.member_bin_attrs = read_bin_attrs(mem, r.roomMemberBinAttrInternal, r.roomMemberBinAttrInternalNum);
    req.team_id = r.teamId;
    if (r.sigOptParam) {
        const auto &o = *Ptr<SceNpMatching2SignalingOptParam>(r.sigOptParam).get(mem);
        req.signaling = m2::SignalingOpt{ o.type, o.flag, o.hubMemberId };
    }
    BEGIN_REQUEST(t);
    LOG_INFO("Matching2: creating a room in world {} with {} slots", req.world_id, req.max_slot);
    queue_task([&emuenv, t, req = std::move(req)] {
        const auto client = rpcn_matching2(emuenv);
        const auto result = client ? client->create_join_room(com_id_of(t.ctx_id), req) : m2::Result<m2::RoomDataInternal>{ {}, true };
        GuestData g;
        if (result.ok()) {
            enter_room(emuenv, t.ctx_id, result.value);
            const uint32_t resp = g.reserve(8);
            g.ptr(resp, put_room_internal(g, result.value, self_npid(t.ctx_id)));
        }
        finish_request(emuenv, t, REQUEST_EVENT_CREATE_JOIN_ROOM, server_error(result), &g);
    });
    return 0;
}

EXPORT(int, sceNpMatching2JoinRoom, uint16_t ctxId, Ptr<SceNpMatching2JoinRoomRequest> reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId) {
    if (!reqParam)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    auto &mem = emuenv.mem;
    const auto &r = *reqParam.get(mem);
    m2::JoinRoomRequest req;
    req.room_id = r.roomId;
    req.password = read_bytes(mem, r.roomPassword, 8);
    req.join_group_label = read_bytes(mem, r.joinRoomGroupLabel, 8);
    req.member_bin_attrs = read_bin_attrs(mem, r.roomMemberBinAttrInternal, r.roomMemberBinAttrInternalNum);
    req.opt_data = read_opt_data(r.optData);
    req.team_id = r.teamId;
    BEGIN_REQUEST(t);
    LOG_INFO("Matching2: joining room {}", req.room_id);
    queue_task([&emuenv, t, req = std::move(req)] {
        const auto client = rpcn_matching2(emuenv);
        const auto result = client ? client->join_room(com_id_of(t.ctx_id), req) : m2::Result<m2::JoinRoomResult>{ {}, true };
        GuestData g;
        if (result.ok()) {
            enter_room(emuenv, t.ctx_id, result.value.room);
            const uint32_t resp = g.reserve(8);
            g.ptr(resp, put_room_internal(g, result.value.room, self_npid(t.ctx_id)));
        }
        finish_request(emuenv, t, REQUEST_EVENT_JOIN_ROOM, server_error(result), &g);
    });
    return 0;
}

EXPORT(int, sceNpMatching2LeaveRoom, uint16_t ctxId, Ptr<SceNpMatching2LeaveRoomRequest> reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId) {
    if (!reqParam)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    const uint64_t room_id = reqParam.get(emuenv.mem)->roomId;
    const m2::Bytes opt = read_opt_data(reqParam.get(emuenv.mem)->optData);
    BEGIN_REQUEST(t);
    LOG_INFO("Matching2: leaving room {}", room_id);
    queue_task([&emuenv, t, room_id, opt] {
        const auto client = rpcn_matching2(emuenv);
        const auto result = client ? client->leave_room(com_id_of(t.ctx_id), room_id, opt) : m2::Result<uint64_t>{ {}, true };
        {
            auto &s = state();
            const std::lock_guard lock(s.mutex);
            if (const auto it = s.contexts.find(t.ctx_id); it != s.contexts.end() && it->second.room && it->second.room->data.room_id == room_id)
                leave_room_state(emuenv, it->second, t.ctx_id, true);
        }
        // The response is the room id
        GuestData g;
        g.add(room_id);
        finish_request(emuenv, t, REQUEST_EVENT_LEAVE_ROOM, server_error(result), &g);
    });
    return 0;
}

EXPORT(int, sceNpMatching2SearchRoom, uint16_t ctxId, Ptr<SceNpMatching2SearchRoomRequest> reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId) {
    if (!reqParam)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    auto &mem = emuenv.mem;
    const auto &r = *reqParam.get(mem);
    m2::SearchRoomRequest req;
    req.option = r.option;
    req.world_id = r.worldId;
    req.lobby_id = r.lobbyId;
    req.start_index = r.rangeStartIndex;
    req.max = r.rangeMax;
    req.flag_filter = r.flagFilter;
    req.flag_attr = r.flagAttr;
    for (uint32_t i = 0; r.intFilter && i < r.intFilterNum; i++) {
        const auto &f = *Ptr<SceNpMatching2IntSearchFilter>(r.intFilter + i * sizeof(SceNpMatching2IntSearchFilter)).get(mem);
        req.int_filters.push_back({ f.searchOperator, { f.attr.id, f.attr.num } });
    }
    for (uint32_t i = 0; r.binFilter && i < r.binFilterNum; i++) {
        const auto &f = *Ptr<SceNpMatching2BinSearchFilter>(r.binFilter + i * sizeof(SceNpMatching2BinSearchFilter)).get(mem);
        req.bin_filters.push_back({ f.searchOperator, { f.attr.id, read_bytes(mem, f.attr.ptr, f.attr.size) } });
    }
    req.attr_ids = read_u16s(mem, r.attrId, r.attrIdNum);
    BEGIN_REQUEST(t);
    queue_task([&emuenv, t, req = std::move(req)] {
        const auto client = rpcn_matching2(emuenv);
        const auto result = client ? client->search_room(com_id_of(t.ctx_id), req) : m2::Result<m2::SearchRoomResult>{ {}, true };
        GuestData g;
        if (result.ok()) {
            const uint32_t resp = g.reserve(sizeof(SceNpMatching2SearchRoomResponse));
            SceNpMatching2SearchRoomResponse sr{};
            sr.startIndex = result.value.start_index;
            sr.total = result.value.total;
            sr.size = static_cast<uint32_t>(result.value.rooms.size());
            g.write(resp, sr);
            g.ptr(resp + offsetof(SceNpMatching2SearchRoomResponse, roomDataExternal), put_rooms_external(g, result.value.rooms));
            LOG_INFO("Matching2: room search found {} of {}", sr.size, sr.total);
        }
        finish_request(emuenv, t, REQUEST_EVENT_SEARCH_ROOM, server_error(result), &g);
    });
    return 0;
}

EXPORT(int, sceNpMatching2GetRoomDataExternalList, uint16_t ctxId, Ptr<SceNpMatching2GetRoomDataExternalListRequest> reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId) {
    if (!reqParam)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    auto &mem = emuenv.mem;
    const auto &r = *reqParam.get(mem);
    std::vector<uint64_t> room_ids;
    for (uint32_t i = 0; r.roomId && i < r.roomIdNum; i++)
        room_ids.push_back(*Ptr<uint64_t>(r.roomId + i * 8).get(mem));
    const auto attr_ids = read_u16s(mem, r.attrId, r.attrIdNum);
    BEGIN_REQUEST(t);
    queue_task([&emuenv, t, room_ids, attr_ids] {
        const auto client = rpcn_matching2(emuenv);
        const auto result = client ? client->get_room_data_external_list(com_id_of(t.ctx_id), room_ids, attr_ids) : m2::Result<std::vector<m2::RoomDataExternal>>{ {}, true };
        GuestData g;
        if (result.ok()) {
            const uint32_t resp = g.reserve(8);
            g.ptr(resp, put_rooms_external(g, result.value));
            g.write<uint32_t>(resp + 4, static_cast<uint32_t>(result.value.size()));
        }
        finish_request(emuenv, t, REQUEST_EVENT_GET_ROOM_DATA_EXTERNAL_LIST, server_error(result), &g);
    });
    return 0;
}

EXPORT(int, sceNpMatching2SetRoomDataExternal, uint16_t ctxId, Ptr<SceNpMatching2SetRoomDataExternalRequest> reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId) {
    if (!reqParam)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    auto &mem = emuenv.mem;
    const auto &r = *reqParam.get(mem);
    m2::SetRoomDataExternalRequest req;
    req.room_id = r.roomId;
    req.searchable_int_attrs = read_int_attrs(mem, r.roomSearchableIntAttrExternal, r.roomSearchableIntAttrExternalNum);
    req.searchable_bin_attrs = read_bin_attrs(mem, r.roomSearchableBinAttrExternal, r.roomSearchableBinAttrExternalNum);
    req.bin_attrs = read_bin_attrs(mem, r.roomBinAttrExternal, r.roomBinAttrExternalNum);
    BEGIN_REQUEST(t);
    queue_task([&emuenv, t, req = std::move(req)] {
        const auto client = rpcn_matching2(emuenv);
        const auto result = client ? client->set_room_data_external(com_id_of(t.ctx_id), req) : m2::Result<m2::Empty>{ {}, true };
        finish_request(emuenv, t, REQUEST_EVENT_SET_ROOM_DATA_EXTERNAL, server_error(result), nullptr);
    });
    return 0;
}

EXPORT(int, sceNpMatching2SetRoomDataInternal, uint16_t ctxId, Ptr<SceNpMatching2SetRoomDataInternalRequest> reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId) {
    if (!reqParam)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    auto &mem = emuenv.mem;
    const auto &r = *reqParam.get(mem);
    m2::SetRoomDataInternalRequest req;
    req.room_id = r.roomId;
    req.flag_filter = r.flagFilter;
    req.flag_attr = r.flagAttr;
    req.bin_attrs = read_bin_attrs(mem, r.roomBinAttrInternal, r.roomBinAttrInternalNum);
    for (uint32_t i = 0; r.passwordConfig && i < r.passwordConfigNum; i++) {
        const uint8_t *c = Ptr<uint8_t>(r.passwordConfig + i * 3).get(mem);
        req.password_config.emplace_back(c[0], c[1] != 0);
    }
    if (r.passwordSlotMask)
        req.password_slot_mask = *Ptr<uint64_t>(r.passwordSlotMask).get(mem);
    req.owner_privilege_rank = read_u16s(mem, r.ownerPrivilegeRank, r.ownerPrivilegeRankNum);
    BEGIN_REQUEST(t);
    queue_task([&emuenv, t, req = std::move(req)] {
        const auto client = rpcn_matching2(emuenv);
        const auto result = client ? client->set_room_data_internal(com_id_of(t.ctx_id), req) : m2::Result<m2::Empty>{ {}, true };
        finish_request(emuenv, t, REQUEST_EVENT_SET_ROOM_DATA_INTERNAL, server_error(result), nullptr);
    });
    return 0;
}

EXPORT(int, sceNpMatching2GetRoomDataInternal, uint16_t ctxId, Ptr<SceNpMatching2GetRoomDataInternalRequest> reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId) {
    if (!reqParam)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    const uint64_t room_id = reqParam.get(emuenv.mem)->roomId;
    const auto attr_ids = read_u16s(emuenv.mem, reqParam.get(emuenv.mem)->attrId, reqParam.get(emuenv.mem)->attrIdNum);
    BEGIN_REQUEST(t);
    queue_task([&emuenv, t, room_id, attr_ids] {
        const auto client = rpcn_matching2(emuenv);
        const auto result = client ? client->get_room_data_internal(com_id_of(t.ctx_id), room_id, attr_ids) : m2::Result<m2::RoomDataInternal>{ {}, true };
        GuestData g;
        if (result.ok()) {
            const uint32_t resp = g.reserve(8);
            g.ptr(resp, put_room_internal(g, result.value, self_npid(t.ctx_id)));
        }
        finish_request(emuenv, t, REQUEST_EVENT_GET_ROOM_DATA_INTERNAL, server_error(result), &g);
    });
    return 0;
}

EXPORT(int, sceNpMatching2SetRoomMemberDataInternal, uint16_t ctxId, Ptr<SceNpMatching2SetRoomMemberDataInternalRequest> reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId) {
    if (!reqParam)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    auto &mem = emuenv.mem;
    const auto &r = *reqParam.get(mem);
    m2::SetRoomMemberDataInternalRequest req;
    req.room_id = r.roomId;
    req.member_id = r.memberId;
    req.team_id = r.teamId;
    req.bin_attrs = read_bin_attrs(mem, r.roomMemberBinAttrInternal, r.roomMemberBinAttrInternalNum);
    BEGIN_REQUEST(t);
    queue_task([&emuenv, t, req = std::move(req)] {
        const auto client = rpcn_matching2(emuenv);
        const auto result = client ? client->set_room_member_data_internal(com_id_of(t.ctx_id), req) : m2::Result<m2::Empty>{ {}, true };
        finish_request(emuenv, t, REQUEST_EVENT_SET_ROOM_MEMBER_DATA_INTERNAL, server_error(result), nullptr);
    });
    return 0;
}

EXPORT(int, sceNpMatching2GetRoomMemberDataInternal, uint16_t ctxId, Ptr<SceNpMatching2GetRoomMemberDataInternalRequest> reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId) {
    if (!reqParam)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    const auto &r = *reqParam.get(emuenv.mem);
    const uint64_t room_id = r.roomId;
    const uint16_t member_id = r.memberId;
    const auto attr_ids = read_u16s(emuenv.mem, r.attrId, r.attrIdNum);
    BEGIN_REQUEST(t);
    queue_task([&emuenv, t, room_id, member_id, attr_ids] {
        const auto client = rpcn_matching2(emuenv);
        const auto result = client ? client->get_room_member_data_internal(com_id_of(t.ctx_id), room_id, member_id, attr_ids) : m2::Result<m2::Member>{ {}, true };
        GuestData g;
        if (result.ok()) {
            const uint32_t resp = g.reserve(8);
            g.ptr(resp, put_member(g, result.value));
        }
        finish_request(emuenv, t, REQUEST_EVENT_GET_ROOM_MEMBER_DATA_INTERNAL, server_error(result), &g);
    });
    return 0;
}

static int send_room_message(EmuEnvState &emuenv, uint16_t ctxId, Ptr<SceNpMatching2SendRoomMessageRequest> reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId, bool chat, const char *export_name) {
    if (!reqParam)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    auto &mem = emuenv.mem;
    const auto &r = *reqParam.get(mem);
    m2::SendRoomMessageRequest req;
    req.room_id = r.roomId;
    req.cast_type = r.castType;
    if (r.castType == CAST_TYPE_UNICAST)
        req.destinations.push_back(r.dst.unicastTarget);
    else if (r.castType == CAST_TYPE_MULTICAST || r.castType == CAST_TYPE_MULTICAST_TEAM)
        req.destinations = read_u16s(mem, r.dst.multicastTarget.memberId, r.dst.multicastTarget.memberIdNum);
    req.message = read_bytes(mem, r.msg, r.msgLen);
    req.option = static_cast<uint8_t>(r.option);
    BEGIN_REQUEST(t);
    queue_task([&emuenv, t, chat, req = std::move(req)] {
        const auto client = rpcn_matching2(emuenv);
        const auto result = client ? client->send_room_message(com_id_of(t.ctx_id), req) : m2::Result<m2::Empty>{ {}, true };
        GuestData g;
        if (chat)
            g.add<uint32_t>(0); // SceNpMatching2SendRoomChatMessageResponse { filtered = false }
        finish_request(emuenv, t, chat ? REQUEST_EVENT_SEND_ROOM_CHAT_MESSAGE : REQUEST_EVENT_SEND_ROOM_MESSAGE, server_error(result), chat ? &g : nullptr);
    });
    return 0;
}

EXPORT(int, sceNpMatching2SendRoomMessage, uint16_t ctxId, Ptr<SceNpMatching2SendRoomMessageRequest> reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId) {
    return send_room_message(emuenv, ctxId, reqParam, optParam, assignedReqId, false, export_name);
}

EXPORT(int, sceNpMatching2SendRoomChatMessage, uint16_t ctxId, Ptr<SceNpMatching2SendRoomMessageRequest> reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId) {
    return send_room_message(emuenv, ctxId, reqParam, optParam, assignedReqId, true, export_name);
}

EXPORT(int, sceNpMatching2SetUserInfo, uint16_t ctxId, Ptr<SceNpMatching2SetUserInfoRequest> reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId) {
    if (!reqParam)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    const auto &r = *reqParam.get(emuenv.mem);
    const uint16_t server_id = r.serverId;
    const auto attrs = read_bin_attrs(emuenv.mem, r.userBinAttr, r.userBinAttrNum);
    BEGIN_REQUEST(t);
    queue_task([&emuenv, t, server_id, attrs] {
        const auto client = rpcn_matching2(emuenv);
        const auto result = client ? client->set_user_info(com_id_of(t.ctx_id), server_id, attrs) : m2::Result<m2::Empty>{ {}, true };
        finish_request(emuenv, t, REQUEST_EVENT_SET_USER_INFO, server_error(result), nullptr);
    });
    return 0;
}

EXPORT(int, sceNpMatching2GetUserInfoList, uint16_t ctxId, Address reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId) {
    // RPCN has no command for it
    BEGIN_REQUEST(t);
    STUBBED("fails with SERVICE_UNAVAILABLE");
    queue_task([&emuenv, t] { finish_request(emuenv, t, REQUEST_EVENT_GET_USER_INFO_LIST, SCE_NP_MATCHING2_SERVER_ERROR_SERVICE_UNAVAILABLE, nullptr); });
    return 0;
}

EXPORT(int, sceNpMatching2KickoutRoomMember, uint16_t ctxId, Address reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId) {
    // RPCN has no command for it
    BEGIN_REQUEST(t);
    STUBBED("fails with SERVICE_UNAVAILABLE");
    queue_task([&emuenv, t] { finish_request(emuenv, t, REQUEST_EVENT_KICKOUT_ROOM_MEMBER, SCE_NP_MATCHING2_SERVER_ERROR_SERVICE_UNAVAILABLE, nullptr); });
    return 0;
}

EXPORT(int, sceNpMatching2GrantRoomOwner, uint16_t ctxId, Address reqParam, Ptr<SceNpMatching2RequestOptParam> optParam, Ptr<uint32_t> assignedReqId) {
    BEGIN_REQUEST(t);
    STUBBED("fails with SERVICE_UNAVAILABLE");
    queue_task([&emuenv, t] { finish_request(emuenv, t, REQUEST_EVENT_GRANT_ROOM_OWNER, SCE_NP_MATCHING2_SERVER_ERROR_SERVICE_UNAVAILABLE, nullptr); });
    return 0;
}

// Signaling

static const m2::Member *find_member(Matching2Context &ctx, uint64_t room_id, uint16_t member_id) {
    if (!ctx.room || ctx.room->data.room_id != room_id)
        return nullptr;
    return member_by_id(ctx, member_id);
}

EXPORT(int, sceNpMatching2SignalingGetConnectionStatus, uint16_t ctxId, uint64_t roomId, uint16_t memberId, Ptr<int32_t> connStatus, Ptr<uint32_t> peerAddr, Ptr<uint16_t> peerPort) {
    if (!connStatus)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    const int r = with_context(ctxId, [&](Matching2Context &ctx) -> int {
        const m2::Member *m = find_member(ctx, roomId, memberId);
        if (!m)
            return SCE_NP_MATCHING2_ERROR_ROOM_MEMBER_NOT_FOUND;
        int32_t status = np::signaling::CONN_STATUS_INACTIVE;
        uint32_t ip = 0;
        uint16_t port = np::signaling::P2P_PORT;
        if (const auto sig = rpcn_signaling(emuenv); sig && ctx.signaling_ctx)
            if (const auto conn = sig->find_connection(ctx.signaling_ctx, m->npid))
                if (const auto info = sig->get_connection(ctx.signaling_ctx, *conn)) {
                    status = info->status;
                    ip = info->ip;
                    if (info->port)
                        port = info->port;
                }
        *connStatus.get(emuenv.mem) = status;
        if (peerAddr)
            *peerAddr.get(emuenv.mem) = ip;
        if (peerPort)
            *peerPort.get(emuenv.mem) = static_cast<uint16_t>((port >> 8) | (port << 8));
        return 0;
    });
    return r ? RET_ERROR(r) : 0;
}

EXPORT(int, sceNpMatching2SignalingGetConnectionInfo, uint16_t ctxId, uint64_t roomId, uint16_t memberId, int32_t code, Ptr<uint8_t> info) {
    if (!info)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    const int r = with_context(ctxId, [&](Matching2Context &ctx) -> int {
        const m2::Member *m = find_member(ctx, roomId, memberId);
        if (!m)
            return SCE_NP_MATCHING2_ERROR_ROOM_MEMBER_NOT_FOUND;
        std::optional<np::signaling::ConnectionInfo> conn_info;
        if (const auto sig = rpcn_signaling(emuenv); sig && ctx.signaling_ctx)
            if (const auto conn = sig->find_connection(ctx.signaling_ctx, m->npid))
                conn_info = sig->get_connection(ctx.signaling_ctx, *conn);
        uint8_t *out = info.get(emuenv.mem);
        // Codes as on the PS3: 1 RTT, 2 bandwidth, 3 NP id, 4 peer address, 5 mapped address, 6 packet loss
        switch (code) {
        case 1: {
            const uint32_t rtt = conn_info ? conn_info->rtt_us : 0;
            std::memcpy(out, &rtt, 4);
            break;
        }
        case 2: {
            const uint32_t bandwidth = 10'000'000;
            std::memcpy(out, &bandwidth, 4);
            break;
        }
        case 3: {
            np::SceNpId id{};
            fill_npid(id, m->npid);
            std::memcpy(out, &id, sizeof(id));
            break;
        }
        case 4:
        case 5: {
            const uint32_t ip = conn_info ? conn_info->ip : 0;
            const uint16_t host_port = conn_info && conn_info->port ? conn_info->port : np::signaling::P2P_PORT;
            const uint16_t port = static_cast<uint16_t>((host_port >> 8) | (host_port << 8));
            std::memcpy(out, &ip, 4);
            std::memcpy(out + 4, &port, 2);
            break;
        }
        case 6:
            std::memset(out, 0, 4);
            break;
        default:
            return SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
        }
        return 0;
    });
    return r ? RET_ERROR(r) : 0;
}

EXPORT(int, sceNpMatching2SignalingGetLocalNetInfo, Ptr<SceNpMatching2SignalingNetInfo> netinfo) {
    if (!netinfo)
        return RET_ERROR(SCE_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    auto &n = *netinfo.get(emuenv.mem);
    // The address other players reach this one at; without a NAT traversal of our own the same for both
    const auto sig = rpcn_signaling(emuenv);
    n.localAddr = sig ? sig->local_ipv4() : 0;
    n.mappedAddr = n.localAddr;
    n.natStatus = 2; // NAT type 2, the usual home router
    return 0;
}

EXPORT(int, sceNpMatching2AbortRequest) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMatching2GetLobbyInfoList) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMatching2GetMemoryInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMatching2GetRoomMemberDataExternalList) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMatching2GetRoomMemberIdListLocal) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMatching2GetRoomPasswordLocal) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMatching2GetSignalingOptParamLocal) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMatching2JoinLobby) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMatching2LeaveLobby) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMatching2RegisterLobbyEventCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMatching2RegisterLobbyMessageCallback) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMatching2SendLobbyChatMessage) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMatching2SetSignalingOptParam) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMatching2SignalingCancelPeerNetInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMatching2SignalingGetPeerNetInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMatching2SignalingGetPeerNetInfoResult) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMatching2SignalingGetPingInfo) {
    return UNIMPLEMENTED();
}
