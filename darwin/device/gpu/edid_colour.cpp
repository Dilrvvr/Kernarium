// SPDX-License-Identifier: GPL-2.0-or-later

#include "edid_colour.hpp"

#include <algorithm>
#include <initializer_list>

namespace uml::gpu::edid_colour {
namespace {

constexpr std::size_t featureOffset = 24;
constexpr std::size_t chromaticityOffset = 25;
constexpr std::size_t extensionCountOffset = 126;
constexpr std::size_t checksumOffset = 127;
/* Bit 2 of the feature byte: sRGB is the default colour space. */
constexpr std::uint8_t featureSrgbDefault = 0x04;

/* The CTA-861 extension block: tag 2, revision 3, no native timings, no audio
 * and no YCbCr; the data blocks follow its four bytes. */
constexpr std::uint8_t ctaTag = 0x02;
constexpr std::uint8_t ctaRevision = 0x03;
constexpr std::size_t ctaDataOffset = 4;
constexpr std::uint8_t extendedTagBlock = 0x07;
constexpr std::uint8_t extendedColorimetry = 0x05;
constexpr std::uint8_t extendedHdrStaticMetadata = 0x06;
/* HDR static metadata descriptor type 1. */
constexpr std::uint8_t staticMetadataType1 = 0x01;

unsigned chromaticityCode(double value) noexcept
{
    return static_cast<unsigned>(value * 1024.0 + 0.5);
}

void seal(std::span<std::uint8_t> block) noexcept
{
    unsigned sum = 0;
    for (std::size_t index = 0; index < checksumOffset; ++index)
        sum += block[index];
    block[checksumOffset] = static_cast<std::uint8_t>(0U - sum);
}

/* A CTA data block of an extended tag: the header byte states the tag 7 and
 * the length of what follows it. */
void appendExtendedBlock(
    std::vector<std::uint8_t>& blocks,
    std::uint8_t extendedTag,
    std::initializer_list<std::uint8_t> payload)
{
    blocks.push_back(static_cast<std::uint8_t>(
        (extendedTagBlock << 5U) | (payload.size() + 1U)));
    blocks.push_back(extendedTag);
    blocks.insert(blocks.end(), payload.begin(), payload.end());
}

std::array<std::uint8_t, blockSize> extensionOf(
    std::span<const std::uint8_t> dataBlocks) noexcept
{
    std::array<std::uint8_t, blockSize> block {};
    block[0] = ctaTag;
    block[1] = ctaRevision;
    const auto room = std::min<std::size_t>(
        dataBlocks.size(), checksumOffset - ctaDataOffset);
    /* The offset of the first detailed timing, which is the end of the data
     * blocks when there is none. */
    block[2] = static_cast<std::uint8_t>(ctaDataOffset + room);
    std::copy_n(dataBlocks.begin(), room, block.begin() + ctaDataOffset);
    seal(block);
    return block;
}

} // namespace

std::array<std::uint8_t, 10> encodeChromaticity(const Primaries& primaries) noexcept
{
    const unsigned codes[8] = {
        chromaticityCode(primaries.red.x),
        chromaticityCode(primaries.red.y),
        chromaticityCode(primaries.green.x),
        chromaticityCode(primaries.green.y),
        chromaticityCode(primaries.blue.x),
        chromaticityCode(primaries.blue.y),
        chromaticityCode(primaries.white.x),
        chromaticityCode(primaries.white.y),
    };
    std::array<std::uint8_t, 10> bytes {};
    for (unsigned index = 0; index < 4; ++index) {
        bytes[0] = static_cast<std::uint8_t>(
            bytes[0] | ((codes[index] & 3U) << (6U - 2U * index)));
        bytes[1] = static_cast<std::uint8_t>(
            bytes[1] | ((codes[4 + index] & 3U) << (6U - 2U * index)));
    }
    for (unsigned index = 0; index < 8; ++index)
        bytes[2 + index] = static_cast<std::uint8_t>(codes[index] >> 2U);
    return bytes;
}

std::uint8_t eotfFlagsOf(HdrTransfer transfer) noexcept
{
    switch (transfer) {
    case HdrTransfer::pq:
        return eotfSdr | eotfPq;
    case HdrTransfer::hlg:
        return eotfSdr | eotfHlg;
    case HdrTransfer::both:
        break;
    }
    return eotfSdr | eotfPq | eotfHlg;
}

Result build(
    std::span<const std::uint8_t, blockSize> base,
    const ColourCapability& capability,
    bool negotiated,
    bool allowLowHeadroom)
{
    Result result;
    result.bytes.assign(base.begin(), base.end());
    const bool hdr = capability.hdr;
    const bool wide = capability.wide || hdr;
    if (!wide)
        return result;
    if (!negotiated) {
        result.outcome = Outcome::notNegotiated;
        return result;
    }
    if (hdr && capability.luminanceCode < minimumHdrLuminanceCode &&
        !allowLowHeadroom) {
        result.outcome = Outcome::refusedHeadroom;
        return result;
    }

    std::vector<std::uint8_t> blocks;
    if (hdr) {
        appendExtendedBlock(
            blocks,
            extendedColorimetry,
            {static_cast<std::uint8_t>(
                 colorimetryBt2020Rgb | colorimetryBt2020Ycc),
             static_cast<std::uint8_t>(
                 colorimetrySt2113Rgb | colorimetryIctcp)});
        appendExtendedBlock(
            blocks,
            extendedHdrStaticMetadata,
            {eotfFlagsOf(capability.transfer),
             staticMetadataType1,
             capability.luminanceCode,
             capability.luminanceCode,
             hdrMinimumLuminanceCode});
    } else {
        appendExtendedBlock(
            blocks, extendedColorimetry, {0, colorimetrySt2113Rgb});
    }

    const auto chromaticity = encodeChromaticity(displayP3Primaries);
    std::copy(
        chromaticity.begin(),
        chromaticity.end(),
        result.bytes.begin() + chromaticityOffset);
    /* No longer the sRGB default colour space. */
    result.bytes[featureOffset] = static_cast<std::uint8_t>(
        result.bytes[featureOffset] & ~featureSrgbDefault);
    result.bytes[extensionCountOffset] = 1;
    seal(std::span<std::uint8_t>(result.bytes.data(), blockSize));
    const auto extension = extensionOf(blocks);
    result.bytes.insert(result.bytes.end(), extension.begin(), extension.end());
    result.outcome = hdr ? Outcome::hdr : Outcome::wide;
    return result;
}

} // namespace uml::gpu::edid_colour
