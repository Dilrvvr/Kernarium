// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "protocol.hpp"

#include <cstddef>
#include <cstdint>

namespace uml::gpu {

/* How many bits a frame's colour channels have. A frame is 8-bit unless the
 * guest scanned it out in one of the private 10-bit formats (protocol.hpp),
 * which it can do only on a host that offered them. */
enum class FrameDepth : std::uint8_t {
    eight,
    ten,
};

[[nodiscard]] constexpr FrameDepth frameDepthOf(
    protocol::GpuFormat format) noexcept
{
    return protocol::isScanout10BitFormat(static_cast<std::uint32_t>(format)) ?
        FrameDepth::ten :
        FrameDepth::eight;
}

/* The 10-bit scanout words: 32 bits, red in bits 0-9, green in 10-19, blue in
 * 20-29 and the top two bits alpha, or unused in the X2 format. That is DRM's
 * ABGR2101010 and Metal's RGB10A2Unorm. */
namespace tenbit {

inline constexpr std::uint32_t maximumCode = 1023;
inline constexpr std::uint32_t opaqueAlphaBits = 3U << 30U;

[[nodiscard]] constexpr std::uint32_t red(std::uint32_t word) noexcept
{
    return word & 0x3ffU;
}
[[nodiscard]] constexpr std::uint32_t green(std::uint32_t word) noexcept
{
    return (word >> 10U) & 0x3ffU;
}
[[nodiscard]] constexpr std::uint32_t blue(std::uint32_t word) noexcept
{
    return (word >> 20U) & 0x3ffU;
}
[[nodiscard]] constexpr std::uint32_t pack(
    std::uint32_t redCode,
    std::uint32_t greenCode,
    std::uint32_t blueCode,
    std::uint32_t alphaBits = opaqueAlphaBits) noexcept
{
    return redCode | greenCode << 10U | blueCode << 20U | alphaBits;
}

/* The words of Metal's BGR10A2Unorm (red in bits 20-29, blue in 0-9) as the
 * private formats' words (red in 0-9, blue in 20-29), and back: red and blue
 * exchanged, green and alpha where they are. */
[[nodiscard]] constexpr std::uint32_t swapRedAndBlue(std::uint32_t word) noexcept {
    return (word & 0xc00ffc00U) | ((word >> 20U) & 0x3ffU) | ((word & 0x3ffU) << 20U);
}

/* The one rule that takes a 10-bit code to 8 bits, wherever the host has to:
 * the 8-bit code nearest to code/1023, which is (255 code + 511) / 1023.
 * 1023 is odd, so no code lies halfway between two 8-bit codes and the rule
 * has no tie to break. The GPU's store of a sampled 10-bit texel into an
 * 8-bit render target rounds to the same code (a test checks all 1024). */
[[nodiscard]] constexpr std::uint8_t toEight(std::uint32_t code) noexcept
{
    return static_cast<std::uint8_t>((255U * code + 511U) / 1023U);
}

/* The 10-bit code nearest to an 8-bit one, (1023 code + 127) / 255: the codes
 * an 8-bit image keeps when its frame turns 10-bit, whose toEight is the
 * code it started from. */
[[nodiscard]] constexpr std::uint32_t fromEight(std::uint8_t code) noexcept
{
    return (1023U * code + 127U) / 255U;
}

/* The 16-bit code a capture's PNG holds for a 10-bit code: the one nearest to
 * code * 65535 / 1023, which is (65535 code + 511) / 1023. It maps 0 and 1023
 * to 0 and 65535, and, as 1023 is odd, has no tie to break. fromSixteen is its
 * inverse on the codes it forms, so a reader that scales a file's 16-bit codes
 * back by 1023 / 65535 finds the frame's codes exactly. */
[[nodiscard]] constexpr std::uint32_t toSixteen(std::uint32_t code) noexcept {
    return (65535U * code + 511U) / 1023U;
}

/* The 10-bit code nearest to a 16-bit one, (1023 code + 32767) / 65535. */
[[nodiscard]] constexpr std::uint32_t fromSixteen(std::uint32_t code) noexcept {
    return (1023U * code + 32767U) / 65535U;
}

/* The same as toEight for a code of 0 to 1023, with the division by 1023
 * written as the shift and add that a vector register does:
 * floor(x / 1023) = (x + 1 + (x >> 10)) >> 10 for every x the rule forms. */
[[nodiscard]] constexpr std::uint32_t toEightByShifts(
    std::uint32_t code) noexcept
{
    const std::uint32_t numerator = 255U * code + 511U;
    return (numerator + 1U + (numerator >> 10U)) >> 10U;
}

} // namespace tenbit
} // namespace uml::gpu
