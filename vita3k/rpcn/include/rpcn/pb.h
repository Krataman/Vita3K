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

// The little of protobuf the RPCN messages need (np2_structs.proto of the server): varints, length-delimited
// fields and nested messages. RPCN wraps 8 and 16 bit numbers in a message of their own (uint8/uint16 with the
// value as field 1), wrapped() and get_wrapped() handle those.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace rpcn::pb {

using Bytes = std::vector<uint8_t>;

enum WireType : uint8_t {
    VARINT = 0,
    FIXED64 = 1,
    LEN = 2,
    FIXED32 = 5,
};

class Writer {
public:
    Bytes data;

    void varint(uint64_t value) {
        while (value >= 0x80) {
            data.push_back(static_cast<uint8_t>(value) | 0x80);
            value >>= 7;
        }
        data.push_back(static_cast<uint8_t>(value));
    }
    void tag(uint32_t field, WireType type) { varint((static_cast<uint64_t>(field) << 3) | type); }

    // Zero is the default of proto3 and left out, like the official encoders do
    void u(uint32_t field, uint64_t value) {
        if (!value)
            return;
        tag(field, VARINT);
        varint(value);
    }
    void i32(uint32_t field, int32_t value) {
        if (!value)
            return;
        tag(field, VARINT);
        varint(static_cast<uint64_t>(static_cast<int64_t>(value)));
    }
    void boolean(uint32_t field, bool value) { u(field, value ? 1 : 0); }
    void bytes(uint32_t field, const uint8_t *ptr, size_t size) {
        tag(field, LEN);
        varint(size);
        data.insert(data.end(), ptr, ptr + size);
    }
    void bytes(uint32_t field, const Bytes &value) { bytes(field, value.data(), value.size()); }
    void str(uint32_t field, std::string_view value) { bytes(field, reinterpret_cast<const uint8_t *>(value.data()), value.size()); }
    void msg(uint32_t field, const Writer &message) { bytes(field, message.data); }
    // RPCN's uint8 / uint16 messages; sent even when zero, as a present message is not the same as a missing one
    void wrapped(uint32_t field, uint32_t value) {
        Writer inner;
        inner.u(1, value);
        msg(field, inner);
    }
};

struct Field {
    uint32_t number = 0;
    WireType type = VARINT;
    uint64_t value = 0; // varint and fixed fields
    const uint8_t *ptr = nullptr; // length-delimited fields
    size_t size = 0;
};

class Reader {
public:
    Reader() = default;
    Reader(const uint8_t *ptr, size_t size) { parse(ptr, size); }
    explicit Reader(const Bytes &data) { parse(data.data(), data.size()); }
    explicit Reader(const Field &field) {
        if (field.type == LEN)
            parse(field.ptr, field.size);
    }

    bool ok() const { return !error; }

    const Field *find(uint32_t number) const {
        // The last one wins for a field that is not repeated
        const Field *found = nullptr;
        for (const auto &f : fields)
            if (f.number == number)
                found = &f;
        return found;
    }
    std::vector<const Field *> all(uint32_t number) const {
        std::vector<const Field *> out;
        for (const auto &f : fields)
            if (f.number == number)
                out.push_back(&f);
        return out;
    }

    uint64_t u(uint32_t number) const {
        const Field *f = find(number);
        return f && f->type != LEN ? f->value : 0;
    }
    bool boolean(uint32_t number) const { return u(number) != 0; }
    Bytes bytes(uint32_t number) const {
        const Field *f = find(number);
        return f && f->type == LEN ? Bytes(f->ptr, f->ptr + f->size) : Bytes{};
    }
    std::string str(uint32_t number) const {
        const Field *f = find(number);
        return f && f->type == LEN ? std::string(reinterpret_cast<const char *>(f->ptr), f->size) : std::string{};
    }
    Reader msg(uint32_t number) const {
        const Field *f = find(number);
        return f ? Reader(*f) : Reader{};
    }
    bool has(uint32_t number) const { return find(number) != nullptr; }
    uint32_t wrapped(uint32_t number) const { return static_cast<uint32_t>(msg(number).u(1)); }
    std::vector<Reader> msgs(uint32_t number) const {
        std::vector<Reader> out;
        for (const Field *f : all(number))
            out.emplace_back(*f);
        return out;
    }
    // A repeated number, packed (proto3's default) or not
    std::vector<uint64_t> numbers(uint32_t number) const {
        std::vector<uint64_t> out;
        for (const Field *f : all(number)) {
            if (f->type != LEN) {
                out.push_back(f->value);
                continue;
            }
            size_t pos = 0;
            uint64_t v;
            while (pos < f->size && read_varint(f->ptr, f->size, pos, v))
                out.push_back(v);
        }
        return out;
    }

private:
    std::vector<Field> fields;
    bool error = false;

    static bool read_varint(const uint8_t *ptr, size_t size, size_t &pos, uint64_t &value) {
        value = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            if (pos >= size)
                return false;
            const uint8_t b = ptr[pos++];
            value |= static_cast<uint64_t>(b & 0x7F) << shift;
            if (!(b & 0x80))
                return true;
        }
        return false;
    }

    void parse(const uint8_t *ptr, size_t size) {
        size_t pos = 0;
        while (pos < size) {
            uint64_t key;
            if (!read_varint(ptr, size, pos, key)) {
                error = true;
                return;
            }
            Field f;
            f.number = static_cast<uint32_t>(key >> 3);
            f.type = static_cast<WireType>(key & 7);
            switch (f.type) {
            case VARINT:
                if (!read_varint(ptr, size, pos, f.value)) {
                    error = true;
                    return;
                }
                break;
            case FIXED64:
            case FIXED32: {
                const size_t n = f.type == FIXED64 ? 8 : 4;
                if (pos + n > size) {
                    error = true;
                    return;
                }
                for (size_t i = 0; i < n; i++)
                    f.value |= static_cast<uint64_t>(ptr[pos + i]) << (8 * i);
                pos += n;
                break;
            }
            case LEN: {
                uint64_t len;
                if (!read_varint(ptr, size, pos, len) || len > size - pos) {
                    error = true;
                    return;
                }
                f.ptr = ptr + pos;
                f.size = static_cast<size_t>(len);
                pos += f.size;
                break;
            }
            default:
                error = true;
                return;
            }
            fields.push_back(f);
        }
    }
};

} // namespace rpcn::pb
