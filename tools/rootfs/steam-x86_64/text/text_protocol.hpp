// SPDX-License-Identifier: GPL-2.0-or-later
// What the host sends to the text service, and the decoding of its text. No sockets and no X
// here, so that any host can test it.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace kernarium::text {

// The vsock port the service listens on; the host connects to it.
inline constexpr std::uint32_t vsockPort = 5560;

// A request is "KT", version 1, a type, the payload's length (32 bits, little-endian) and the
// payload. The service answers every request with one byte, in the order they came:
//   1  taken: the text arrived in the window that has the focus.
//   0  no way: it did not arrive, or only a part of it did. The host must not send it again.
// text    UTF-8, 1 to textLimit bytes, without control characters.
// erase   a 32-bit count, 1 to eraseLimit, of presses of the backspace key.
// enter   no payload: one press of the Enter key.
// release no payload: the usual key map is back when the answer comes. The host sends this before it
//         sends a key of its own, and waits for the answer.
enum class Type : std::uint8_t { text = 1, erase = 2, enter = 3, release = 4 };

inline constexpr std::size_t headerSize = 8;
inline constexpr std::size_t textLimit = 4096;
inline constexpr std::uint32_t eraseLimit = 4096;
inline constexpr std::size_t requestLimit = headerSize + textLimit;
inline constexpr std::uint8_t answerTaken = 1;
inline constexpr std::uint8_t answerRefused = 0;

// Overwrites what was typed, also where the compiler sees no later read.
inline void wipe(void* data, std::size_t size) {
    std::memset(data, 0, size);
    __asm__ __volatile__("" : : "r"(data) : "memory");
}

struct Request {
    Type type{};
    std::span<const std::uint8_t> payload;
};

enum class Parse { complete, partial, malformed };

// The first request in the bytes. `size` is what it takes of them, when it is complete.
[[nodiscard]] inline Parse parseRequest(
    std::span<const std::uint8_t> bytes, Request& request, std::size_t& size) {
    constexpr std::uint8_t magic[] = {'K', 'T', 1};
    for (std::size_t index = 0; index < sizeof magic && index < bytes.size(); ++index) {
        if (bytes[index] != magic[index])
            return Parse::malformed;
    }
    if (bytes.size() < headerSize)
        return Parse::partial;
    const std::uint32_t length = static_cast<std::uint32_t>(bytes[4]) |
        static_cast<std::uint32_t>(bytes[5]) << 8 | static_cast<std::uint32_t>(bytes[6]) << 16 |
        static_cast<std::uint32_t>(bytes[7]) << 24;
    std::size_t least = 0;
    std::size_t most = 0;
    switch (static_cast<Type>(bytes[3])) {
    case Type::text:
        least = 1;
        most = textLimit;
        break;
    case Type::erase:
        least = most = 4;
        break;
    case Type::enter:
    case Type::release:
        break;
    default:
        return Parse::malformed;
    }
    if (length < least || length > most)
        return Parse::malformed;
    if (bytes.size() - headerSize < length)
        return Parse::partial;
    request.type = static_cast<Type>(bytes[3]);
    request.payload = bytes.subspan(headerSize, length);
    size = headerSize + length;
    return Parse::complete;
}

// The count of an erase request, or zero when it is out of range.
[[nodiscard]] inline std::uint32_t eraseCount(std::span<const std::uint8_t> payload) {
    if (payload.size() != 4)
        return 0;
    const std::uint32_t count = static_cast<std::uint32_t>(payload[0]) |
        static_cast<std::uint32_t>(payload[1]) << 8 | static_cast<std::uint32_t>(payload[2]) << 16 |
        static_cast<std::uint32_t>(payload[3]) << 24;
    return count <= eraseLimit ? count : 0;
}

// Writes the text's code points to `out` from `at` on, and moves `at` past each.
[[nodiscard]] inline bool appendText(
    std::span<const std::uint8_t> utf8, std::span<char32_t> out, std::size_t& at) {
    for (std::size_t index = 0; index < utf8.size();) {
        const std::uint8_t lead = utf8[index];
        std::size_t more = 0;
        char32_t value = 0;
        char32_t least = 0;
        if (lead < 0x80) {
            value = lead;
        } else if ((lead & 0xe0) == 0xc0) {
            more = 1;
            value = lead & 0x1f;
            least = 0x80;
        } else if ((lead & 0xf0) == 0xe0) {
            more = 2;
            value = lead & 0x0f;
            least = 0x800;
        } else if ((lead & 0xf8) == 0xf0) {
            more = 3;
            value = lead & 0x07;
            least = 0x10000;
        } else {
            return false;
        }
        if (utf8.size() - index <= more)
            return false;
        for (std::size_t next = 1; next <= more; ++next) {
            const std::uint8_t byte = utf8[index + next];
            if ((byte & 0xc0) != 0x80)
                return false;
            value = value << 6 | (byte & 0x3f);
        }
        if (value < least || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff) ||
            value < 0x20 || (value >= 0x7f && value < 0xa0) || at >= out.size())
            return false;
        out[at++] = value;
        index += more + 1;
    }
    return true;
}

// Appends the text's code points to `out` from `count` on, and moves `count`. False, with `count`
// as it was and nothing of the text left in `out`, for anything that is not strict UTF-8, holds a
// control character, or does not fit.
[[nodiscard]] inline bool decodeText(
    std::span<const std::uint8_t> utf8, std::span<char32_t> out, std::size_t& count) {
    std::size_t at = count;
    const bool good = appendText(utf8, out, at);
    if (good)
        count = at;
    else
        wipe(out.data() + count, (at - count) * sizeof out[0]);
    return good;
}

} // namespace kernarium::text
