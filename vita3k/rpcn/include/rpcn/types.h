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

// Wire protocol of RPCN (https://github.com/RipleyTom/rpcn), the PSN replacement server used by RPCS3.
// The enums mirror the server's order and must not be reordered.

#include <cstdint>

namespace rpcn {

constexpr uint32_t PROTOCOL_VERSION = 34;
constexpr uint32_t HEADER_SIZE = 15; // u8 packet type, u16 command, u32 packet size, u64 packet id (little endian)
constexpr uint32_t MAX_PACKET_SIZE = 0x800000;
constexpr uint16_t DEFAULT_PORT = 31313;
constexpr uint16_t SIGNALING_PORT = 3657;

enum class PacketType : uint8_t {
    Request,
    Reply,
    Notification,
    ServerInfo,
};

enum class CommandType : uint16_t {
    Login,
    Terminate,
    Create,
    Delete,
    SendToken,
    SendResetToken,
    ResetPassword,
    ResetState,
    AddFriend,
    RemoveFriend,
    AddBlock,
    RemoveBlock,
    GetServerList,
    GetWorldList,
    CreateRoom,
    JoinRoom,
    LeaveRoom,
    SearchRoom,
    GetRoomDataExternalList,
    SetRoomDataExternal,
    GetRoomDataInternal,
    SetRoomDataInternal,
    GetRoomMemberDataInternal,
    SetRoomMemberDataInternal,
    SetUserInfo,
    PingRoomOwner,
    SendRoomMessage,
    RequestSignalingInfos,
    RequestTicket,
    SendMessage,
    GetBoardInfos,
    RecordScore,
    RecordScoreData,
    GetScoreData,
    GetScoreRange,
    GetScoreFriends,
    GetScoreNpid,
    GetNetworkTime,
    TusSetMultiSlotVariable,
    TusGetMultiSlotVariable,
    TusGetMultiUserVariable,
    TusGetFriendsVariable,
    TusAddAndGetVariable,
    TusTryAndSetVariable,
    TusDeleteMultiSlotVariable,
    TusSetData,
    TusGetData,
    TusGetMultiSlotDataStatus,
    TusGetMultiUserDataStatus,
    TusGetFriendsDataStatus,
    TusDeleteMultiSlotData,
    SetPresence,
    CreateRoomGUI,
    JoinRoomGUI,
    LeaveRoomGUI,
    GetRoomListGUI,
    SetRoomSearchFlagGUI,
    GetRoomSearchFlagGUI,
    SetRoomInfoGUI,
    GetRoomInfoGUI,
    QuickMatchGUI,
    SearchJoinRoomGUI,
    GetRoomMemberDataExternalList,
    UnlockTrophy,
    SyncTrophies,
    DeleteTrophies,
    GetTss,
};

enum class NotificationType : uint16_t {
    UserJoinedRoom,
    UserLeftRoom,
    RoomDestroyed,
    UpdatedRoomDataInternal,
    UpdatedRoomMemberDataInternal,
    FriendQuery,
    FriendNew,
    FriendLost,
    FriendStatus,
    RoomMessageReceived,
    MessageReceived,
    FriendPresenceChanged,
    SignalingHelper,
    MemberJoinedRoomGUI,
    MemberLeftRoomGUI,
    RoomDisappearedGUI,
    RoomOwnerChangedGUI,
    UserKickedGUI,
    QuickMatchCompleteGUI,
};

// First byte of every reply
enum class ErrorType : uint8_t {
    NoError,
    Malformed,
    Invalid,
    InvalidInput,
    TooSoon,
    LoginError,
    LoginAlreadyLoggedIn,
    LoginInvalidUsername,
    LoginInvalidPassword,
    LoginInvalidToken,
    CreationError,
    CreationExistingUsername,
    CreationBannedEmailProvider,
    CreationExistingEmail,
    RoomMissing,
    RoomAlreadyJoined,
    RoomFull,
    RoomPasswordMismatch,
    RoomPasswordMissing,
    RoomGroupNoJoinLabel,
    RoomGroupFull,
    RoomGroupJoinLabelNotFound,
    RoomGroupMaxSlotMismatch,
    Unauthorized,
    DbFail,
    EmailFail,
    NotFound,
    Blocked,
    AlreadyFriend,
    ScoreNotBest,
    ScoreInvalid,
    ScoreHasData,
    CondFail,
    Unsupported,
};

// Client side connection state, reported to the user
enum class State {
    Ok,
    InvalidInput,
    TlsError,
    ResolveFailed,
    ConnectFailed,
    Disconnected,
    ProtocolMismatch,
    Timeout,
    LoginFailed,
    AlreadyLoggedIn,
    InvalidUsername,
    InvalidPassword,
    InvalidToken,
};

const char *to_string(State state);
const char *to_string(ErrorType error);

} // namespace rpcn
