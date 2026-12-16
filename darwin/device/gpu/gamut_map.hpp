// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "ten_bit.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace uml::gpu::gamut {

/* The gamut map of a Display P3 frame onto a display that holds sRGB: the one
 * formula, wherever the host has to convert a frame itself. It has no
 * perceptual part: a colour outside sRGB loses the part of it that sRGB
 * cannot state.
 *
 *   linear = the sRGB transfer function's EOTF of each code / 255
 *   out    = displayP3ToSrgb * linear
 *   out    = out clamped to [0, 1] per channel
 *   code   = the sRGB OETF of out, times 255, rounded half up
 *
 * A 10-bit frame (ten_bit.hpp) takes the same steps from its codes / 1023 and
 * gives 8-bit codes, rounded once, at the end: it is not first reduced to 8
 * bits, which would round twice.
 *
 * Display P3 and sRGB both have a D65 white, so no adaptation is involved.
 * The glass and the frame mirror do not use this: they tag a P3 frame and the
 * system converts it for whatever screen it is on. */

/* Linear Display P3 to linear sRGB, derived from the published chromaticities
 * (P3: 0.680 0.320, 0.265 0.690, 0.150 0.060; sRGB: 0.640 0.330, 0.300
 * 0.600, 0.150 0.060; white 0.3127 0.3290) in exact arithmetic. Each row sums
 * to 1, so a grey stays the same grey. */
inline constexpr std::array<std::array<double, 3>, 3> displayP3ToSrgb {{
    {1.2249401762805598, -0.22494017628055995, 0.0},
    {-0.042056954709688163, 1.0420569547096882, 0.0},
    {-0.019637554590334433, -0.078636045550631886, 1.0982736001409663},
}};

/* The sRGB transfer function (IEC 61966-2-1), on values in [0, 1]. */
[[nodiscard]] inline double srgbDecode(double encoded) noexcept
{
    return encoded <= 0.04045 ? encoded / 12.92 :
                                std::pow((encoded + 0.055) / 1.055, 2.4);
}

class DisplayP3ToSrgb8 {
public:
    DisplayP3ToSrgb8() noexcept
    {
        for (std::size_t code = 0; code < decoded_.size(); ++code)
            decoded_[code] = srgbDecode(static_cast<double>(code) / 255.0);
        /* Code k is the nearest code to every linear value from the sRGB
         * decode of k - 1/2 up to that of k + 1/2, so the code of a value is
         * the number of boundaries at or below it. */
        for (std::size_t k = 1; k <= boundaries_.size(); ++k)
            boundaries_[k - 1] = srgbDecode((static_cast<double>(k) - 0.5) / 255.0);
    }

    /* The sRGB codes of one Display P3 colour. */
    [[nodiscard]] std::array<std::uint8_t, 3> map(
        std::uint8_t red, std::uint8_t green, std::uint8_t blue) const noexcept
    {
        return encodeLinear({decoded_[red], decoded_[green], decoded_[blue]});
    }

    /* The same for a colour of 10-bit codes (0 to 1023 each). */
    [[nodiscard]] std::array<std::uint8_t, 3> mapTen(
        std::uint32_t red, std::uint32_t green, std::uint32_t blue) const noexcept
    {
        return mapTenWith(decodedTen(), red, green, blue);
    }

    /* Whether a 10-bit colour has been mapped: the table of the 10-bit codes
     * is made by the first one, and an 8-bit frame never makes it. */
    [[nodiscard]] bool tenBitTableBuilt() const noexcept
    {
        return tenBitTableBuilt_.load(std::memory_order_acquire);
    }

    /* `count` four-byte pixels in place: red, green, blue with `redFirst`,
     * blue, green, red without. The fourth byte is left as it is. */
    void mapPixels(
        std::uint8_t* pixels, std::size_t count, bool redFirst) const noexcept
    {
        const std::size_t redAt = redFirst ? 0 : 2;
        const std::size_t blueAt = redFirst ? 2 : 0;
        std::array<std::uint8_t, 3> previousIn {};
        std::array<std::uint8_t, 3> previousOut {};
        bool have = false;
        for (std::size_t index = 0; index < count; ++index, pixels += 4) {
            const std::array<std::uint8_t, 3> in {
                pixels[redAt], pixels[1], pixels[blueAt]};
            /* A flat area, most of a user interface, repeats a pixel. */
            if (!have || in != previousIn) {
                previousOut = map(in[0], in[1], in[2]);
                previousIn = in;
                have = true;
            }
            pixels[redAt] = previousOut[0];
            pixels[1] = previousOut[1];
            pixels[blueAt] = previousOut[2];
        }
    }

    /* `count` 10-bit words (red in the low bits, ten_bit.hpp) to four-byte
     * pixels, blue, green, red and an opaque fourth byte. */
    void mapTenBitPixels(
        const std::uint32_t* words,
        std::uint8_t* pixels,
        std::size_t count) const noexcept
    {
        const auto& table = decodedTen();
        std::uint32_t previousIn = 0;
        std::array<std::uint8_t, 3> previousOut {};
        bool have = false;
        for (std::size_t index = 0; index < count; ++index, pixels += 4) {
            const std::uint32_t colour = words[index] & 0x3fffffffU;
            if (!have || colour != previousIn) {
                previousOut = mapTenWith(
                    table, tenbit::red(colour), tenbit::green(colour),
                    tenbit::blue(colour));
                previousIn = colour;
                have = true;
            }
            pixels[0] = previousOut[2];
            pixels[1] = previousOut[1];
            pixels[2] = previousOut[0];
            pixels[3] = 0xffU;
        }
    }

    /* The map every caller shares. */
    [[nodiscard]] static const DisplayP3ToSrgb8& shared() noexcept
    {
        static const DisplayP3ToSrgb8 instance;
        return instance;
    }

private:
    using TenBitTable = std::array<double, tenbit::maximumCode + 1U>;

    /* The sRGB decode of every 10-bit code, made when the first 10-bit colour
     * is mapped and then only read. */
    [[nodiscard]] const TenBitTable& decodedTen() const noexcept
    {
        std::call_once(tenBitTableOnce_, [this] {
            for (std::size_t code = 0; code < decodedTen_.size(); ++code) {
                decodedTen_[code] = srgbDecode(
                    static_cast<double>(code) / tenbit::maximumCode);
            }
            tenBitTableBuilt_.store(true, std::memory_order_release);
        });
        return decodedTen_;
    }

    [[nodiscard]] std::array<std::uint8_t, 3> mapTenWith(
        const TenBitTable& table,
        std::uint32_t red,
        std::uint32_t green,
        std::uint32_t blue) const noexcept
    {
        return encodeLinear({table[red], table[green], table[blue]});
    }

    [[nodiscard]] std::array<std::uint8_t, 3> encodeLinear(
        const std::array<double, 3>& linear) const noexcept
    {
        std::array<std::uint8_t, 3> result {};
        for (std::size_t row = 0; row < 3; ++row) {
            const auto& m = displayP3ToSrgb[row];
            const double value =
                m[0] * linear[0] + m[1] * linear[1] + m[2] * linear[2];
            result[row] = encode(std::clamp(value, 0.0, 1.0));
        }
        return result;
    }

    [[nodiscard]] std::uint8_t encode(double linear) const noexcept
    {
        return static_cast<std::uint8_t>(
            std::upper_bound(boundaries_.begin(), boundaries_.end(), linear) -
            boundaries_.begin());
    }

    std::array<double, 256> decoded_ {};
    std::array<double, 255> boundaries_ {};
    mutable std::once_flag tenBitTableOnce_;
    mutable std::atomic_bool tenBitTableBuilt_ {false};
    mutable TenBitTable decodedTen_ {};
};

} // namespace uml::gpu::gamut
