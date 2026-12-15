// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

/* A reader of the CTA-861 extension block, for the tests: written from the
 * block's layout and not from the constants of the builder it checks. It
 * accepts a data block only when the block lies whole inside the data
 * collection the extension declares. */

#include <cstddef>
#include <cstdint>
#include <span>

namespace uml::gpu::testing {

/* What an EDID's CTA extension tells a guest's EDID parser: the colour modes
 * and HDR types the Android composer lists for it. */
struct ExtensionReading {
    /* The block is a version 3 CTA-861 extension, and every data block of
     * its collection is whole inside it. */
    bool wellFormed {};
    bool bt2020Cycc {};
    bool bt2020Ycc {};
    bool bt2020Rgb {};
    bool st2113Rgb {};
    bool ictcp {};
    bool pq {};
    bool hlg {};
    bool hasHdrBlock {};
    std::uint8_t desiredMaximum {};
    std::uint8_t desiredAverage {};
    std::uint8_t desiredMinimum {};
};

[[nodiscard]] inline ExtensionReading readExtension(
    std::span<const std::uint8_t> extension) noexcept
{
    constexpr std::size_t blockBytes = 128;
    constexpr std::size_t collectionStart = 4;
    constexpr std::size_t checksumByte = 127;
    constexpr std::uint8_t extendedTag = 7;

    ExtensionReading reading;
    if (extension.size() != blockBytes || extension[0] != 0x02 ||
        extension[1] != 3) {
        return reading;
    }
    /* Byte 2 is where the data collection ends: 0 declares none, and 4 to
     * 127 the byte after its last data block. */
    const std::size_t end = extension[2];
    if (end != 0 && (end < collectionStart || end > checksumByte))
        return reading;
    std::size_t at = collectionStart;
    while (end != 0 && at < end) {
        const std::size_t tag = extension[at] >> 5U;
        const std::size_t length = extension[at] & 0x1fU;
        /* The block, its header byte and payload, ends by the declared end. */
        if (at + 1U + length > end)
            return reading;
        if (tag == extendedTag && length >= 1) {
            const std::uint8_t code = extension[at + 1U];
            if (code == 0x05 && length >= 3) {
                reading.bt2020Cycc = (extension[at + 2U] & 0x20U) != 0;
                reading.bt2020Ycc = (extension[at + 2U] & 0x40U) != 0;
                reading.bt2020Rgb = (extension[at + 2U] & 0x80U) != 0;
                reading.st2113Rgb = (extension[at + 3U] & 0x80U) != 0;
                reading.ictcp = (extension[at + 3U] & 0x40U) != 0;
            } else if (code == 0x06 && length >= 3) {
                reading.hasHdrBlock = true;
                reading.pq = (extension[at + 2U] & 0x04U) != 0;
                reading.hlg = (extension[at + 2U] & 0x08U) != 0;
                if (length >= 4)
                    reading.desiredMaximum = extension[at + 4U];
                if (length >= 5)
                    reading.desiredAverage = extension[at + 5U];
                if (length >= 6)
                    reading.desiredMinimum = extension[at + 6U];
            }
        }
        at += 1U + length;
    }
    reading.wellFormed = true;
    return reading;
}

} // namespace uml::gpu::testing
