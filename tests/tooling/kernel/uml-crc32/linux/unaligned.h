/* SPDX-License-Identifier: GPL-2.0-or-later */
// The kernel names um/crc32.h uses, for a build on the host.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using std::size_t;

enum {
    CRC32_LE_OPTIMIZATION = 1,
    CRC32_BE_OPTIMIZATION = 2,
    CRC32C_OPTIMIZATION = 4,
};

inline u32 get_unaligned_le16(const void* from) {
    std::uint16_t value;
    std::memcpy(&value, from, sizeof(value));
    return value;
}

inline u32 get_unaligned_le32(const void* from) {
    u32 value;
    std::memcpy(&value, from, sizeof(value));
    return value;
}

inline u64 get_unaligned_le64(const void* from) {
    u64 value;
    std::memcpy(&value, from, sizeof(value));
    return value;
}
