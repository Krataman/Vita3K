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

// NP tickets as RPCN and PSN issue them: big endian header (u32 version, u32 size) followed by
// typed nodes (u16 type, u16 length, data). The first node is a blob (type 0x3000) whose children
// are the ticket fields in the order of the SCE_NP_TICKET_PARAM_* ids.

#include <np/functions.h>

#include <cstring>

namespace {

enum TicketNodeType : uint16_t {
    NODE_EMPTY = 0,
    NODE_U32 = 1,
    NODE_U64 = 2,
    NODE_STRING = 4,
    NODE_TIME = 7,
    NODE_BINARY = 8,
};

constexpr int TICKET_PARAM_DATA_LEN = 256;

uint16_t read_be16(const uint8_t *p) {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

uint64_t read_be(const uint8_t *p, size_t size) {
    uint64_t value = 0;
    for (size_t i = 0; i < size; i++)
        value = (value << 8) | p[i];
    return value;
}

} // namespace

bool np_ticket_get_param(const uint8_t *ticket, size_t size, int param_id, uint8_t *out) {
    if (!ticket || !out || param_id < 0)
        return false;

    // Header, then the user data blob
    size_t pos = 8;
    if (size < pos + 4 || (read_be16(ticket + pos) & 0x3000) != 0x3000)
        return false;
    const size_t blob_end = pos + 4 + read_be16(ticket + pos + 2);
    if (blob_end > size)
        return false;
    pos += 4;

    for (int index = 0; pos + 4 <= blob_end; index++) {
        const uint16_t type = read_be16(ticket + pos);
        const uint16_t len = read_be16(ticket + pos + 2);
        const uint8_t *data = ticket + pos + 4;
        if (pos + 4 + len > blob_end)
            return false;

        if (index == param_id) {
            std::memset(out, 0, TICKET_PARAM_DATA_LEN);
            switch (type) {
            case NODE_U32:
            case NODE_U64:
            case NODE_TIME: {
                if (len != 4 && len != 8)
                    return false;
                const uint64_t value = read_be(data, len);
                std::memcpy(out, &value, len); // the guest is little endian
                return true;
            }
            case NODE_STRING:
            case NODE_BINARY:
                if (len > TICKET_PARAM_DATA_LEN)
                    return false;
                std::memcpy(out, data, len);
                return true;
            default:
                return false;
            }
        }
        pos += 4 + len;
    }
    return false;
}
