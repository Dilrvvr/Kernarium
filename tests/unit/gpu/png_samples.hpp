// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* A PNG's samples read from the file's own bytes, with no ImageIO, no colour
 * management and no reference to the writer under test: the chunks are walked,
 * the IDAT data (a zlib stream) is inflated, and the scanline filters are
 * undone. Plain red, green, blue (colour type 2), 8 or 16 bits, no
 * interlacing: the only files the capture writer makes. */

#include <compression.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

namespace uml::testing {

struct RawPng {
    /* Why the file could not be read; null when it could. */
    const char* error{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint8_t depth{};
    /* Samples in file order (big-endian at 16 bits), rows tight. */
    std::vector<std::uint8_t> samples;

    [[nodiscard]] std::uint32_t sample(
        std::uint32_t x, std::uint32_t y, unsigned channel) const noexcept {
        const std::size_t bytes = depth == 16 ? 2U : 1U;
        const std::uint8_t* at =
            &samples[(static_cast<std::size_t>(width) * y + x) * 3U * bytes + channel * bytes];
        return depth == 16 ? static_cast<std::uint32_t>(at[0]) << 8U | at[1] : at[0];
    }
};

namespace png_detail {

[[nodiscard]] inline std::uint32_t be32(const std::uint8_t* bytes) noexcept {
    return static_cast<std::uint32_t>(bytes[0]) << 24U |
        static_cast<std::uint32_t>(bytes[1]) << 16U | static_cast<std::uint32_t>(bytes[2]) << 8U |
        static_cast<std::uint32_t>(bytes[3]);
}

[[nodiscard]] inline int paeth(int left, int up, int upLeft) noexcept {
    const int estimate = left + up - upLeft;
    const int toLeft = std::abs(estimate - left);
    const int toUp = std::abs(estimate - up);
    const int toUpLeft = std::abs(estimate - upLeft);
    return toLeft <= toUp && toLeft <= toUpLeft ? left : toUp <= toUpLeft ? up : upLeft;
}

} // namespace png_detail

[[nodiscard]] inline RawPng decodeRawPng(std::span<const std::uint8_t> png) {
    using png_detail::be32;
    RawPng raw;
    std::uint8_t colourType = 0;
    std::uint8_t interlace = 0;
    std::vector<std::uint8_t> idat;
    if (png.size() < 33) {
        raw.error = "the file is shorter than a PNG header";
        return raw;
    }
    std::size_t offset = 8;
    while (offset + 12 <= png.size()) {
        const std::uint32_t length = be32(&png[offset]);
        if (length > png.size() - offset - 12U) {
            raw.error = "a chunk runs past the end of the file";
            return raw;
        }
        const char* type = reinterpret_cast<const char*>(&png[offset + 4]);
        const std::uint8_t* body = &png[offset + 8];
        if (type[0] == 'I' && type[1] == 'H' && type[2] == 'D' && type[3] == 'R' && length == 13) {
            raw.width = be32(body);
            raw.height = be32(body + 4);
            raw.depth = body[8];
            colourType = body[9];
            interlace = body[12];
        } else if (type[0] == 'I' && type[1] == 'D' && type[2] == 'A' && type[3] == 'T') {
            idat.insert(idat.end(), body, body + length);
        }
        offset += 12U + length;
    }
    if (interlace != 0 || colourType != 2 || (raw.depth != 8 && raw.depth != 16)) {
        raw.error = "the PNG is not plain red, green, blue of 8 or 16 bits";
        return raw;
    }
    if (idat.size() <= 6 || raw.width == 0 || raw.height == 0) {
        raw.error = "the PNG has no image data";
        return raw;
    }
    const std::size_t bytesPerPixel = raw.depth == 16 ? 6U : 3U;
    const std::size_t line = bytesPerPixel * raw.width;
    std::vector<std::uint8_t> filtered((line + 1U) * raw.height);
    /* A zlib stream: two bytes of header, the deflate data, four of checksum. */
    const std::size_t inflated = compression_decode_buffer(filtered.data(), filtered.size(),
        idat.data() + 2, idat.size() - 6, nullptr, COMPRESSION_ZLIB);
    if (inflated != filtered.size()) {
        raw.error = "the image data does not inflate to the rows";
        return raw;
    }
    raw.samples.assign(line * raw.height, 0);
    for (std::uint32_t y = 0; y < raw.height; ++y) {
        const std::uint8_t kind = filtered[(line + 1U) * y];
        const std::uint8_t* in = &filtered[(line + 1U) * y + 1U];
        std::uint8_t* out = &raw.samples[line * y];
        const std::uint8_t* above = y == 0 ? nullptr : &raw.samples[line * (y - 1U)];
        for (std::size_t i = 0; i < line; ++i) {
            const int left = i >= bytesPerPixel ? out[i - bytesPerPixel] : 0;
            const int up = above != nullptr ? above[i] : 0;
            const int upLeft =
                above != nullptr && i >= bytesPerPixel ? above[i - bytesPerPixel] : 0;
            int predictor = 0;
            switch (kind) {
            case 0:
                predictor = 0;
                break;
            case 1:
                predictor = left;
                break;
            case 2:
                predictor = up;
                break;
            case 3:
                predictor = (left + up) / 2;
                break;
            case 4:
                predictor = png_detail::paeth(left, up, upLeft);
                break;
            default:
                raw.error = "an unknown scanline filter";
                return raw;
            }
            out[i] = static_cast<std::uint8_t>(in[i] + predictor);
        }
    }
    return raw;
}

} // namespace uml::testing
