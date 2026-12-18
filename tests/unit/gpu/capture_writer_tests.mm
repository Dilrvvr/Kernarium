// SPDX-License-Identifier: GPL-2.0-or-later

/* The capture writer's files, read back the way a person's viewer or the
 * feedback sheet reads them: an 8-bit sRGB frame and an 8-bit Display P3
 * frame each become a PNG that ImageIO decodes with the frame's own profile
 * and exactly the frame's codes. The file's profile is read first, before any
 * pixel. A frame of 10-bit words under an encoding of ten bits becomes a
 * 16-bit PNG whose codes are the frame's, scaled by 65535 / 1023, read back
 * both by ImageIO and by a decoder of the file's own bytes (no colour
 * management, no reference to the writer). Encodings the writer cannot state
 * without changing a code, and images that do not fit their own pixels, are
 * refused. */

#include "capture_writer.hpp"
#include "require.hpp"
#include "png_samples.hpp"
#include "ten_bit.hpp"

#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <semaphore>
#include <string>
#include <thread>
#include <vector>

#include <malloc/malloc.h>

namespace {

using uml::gpu::CaptureEncoding;
using uml::gpu::CaptureGeometry;
using uml::gpu::CaptureImage;
using uml::gpu::CapturePrimaries;
using uml::gpu::CaptureResult;
using uml::gpu::CaptureStatus;
using uml::gpu::CaptureTransfer;
using uml::gpu::encodeCapture;
using uml::gpu::protocol::GpuFormat;
namespace tenbit = uml::gpu::tenbit;
namespace protocol = uml::gpu::protocol;
using uml::testing::require;

using Rgb = std::array<std::uint8_t, 3>;

constexpr std::uint32_t frameWidth = 9;
constexpr std::uint32_t frameHeight = 6;
/* Rows longer than their pixels, as a readback buffer's are. */
constexpr std::size_t paddedRowBytes = frameWidth * 4U + 20U;

/* The frame's codes, by position: a pattern with a colour outside sRGB (a
 * Display P3 primary), SDR white, mid grey, black, and a gradient that no two
 * pixels share. */
[[nodiscard]] Rgb codeAt(std::uint32_t x, std::uint32_t y) {
    if (x == 0 && y == 0)
        return {0, 255, 0};
    if (x == 1 && y == 0)
        return {255, 255, 255};
    if (x == 2 && y == 0)
        return {128, 128, 128};
    if (x == 3 && y == 0)
        return {0, 0, 0};
    if (x == 4 && y == 0)
        return {255, 0, 0};
    return {
        static_cast<std::uint8_t>(10 + x * 25),
        static_cast<std::uint8_t>(240 - y * 30),
        static_cast<std::uint8_t>(x * y * 4 + 1),
    };
}

/* The frame in memory, with the byte after each pixel set to something other
 * than opaque: the writer must not take it for alpha. */
[[nodiscard]] std::vector<std::uint8_t> frame(GpuFormat format) {
    std::vector<std::uint8_t> pixels(paddedRowBytes * frameHeight, 0xA5);
    for (std::uint32_t y = 0; y < frameHeight; ++y) {
        for (std::uint32_t x = 0; x < frameWidth; ++x) {
            const auto code = codeAt(x, y);
            auto* pixel = &pixels[y * paddedRowBytes + x * 4U];
            if (format == GpuFormat::b8g8r8a8Unorm) {
                pixel[0] = code[2];
                pixel[1] = code[1];
                pixel[2] = code[0];
            } else {
                pixel[0] = code[0];
                pixel[1] = code[1];
                pixel[2] = code[2];
            }
            pixel[3] = 0x33;
        }
    }
    return pixels;
}

[[nodiscard]] CaptureImage imageOf(const std::vector<std::uint8_t>& pixels, GpuFormat format) {
    return {
        .pixels = pixels,
        .rowBytes = paddedRowBytes,
        .width = frameWidth,
        .height = frameHeight,
        .format = format,
    };
}

struct Decoded {
    CGImageSourceRef source{};
    CGImageRef image{};
    ~Decoded() {
        if (image != nullptr)
            CGImageRelease(image);
        if (source != nullptr)
            CFRelease(source);
    }
};

[[nodiscard]] std::vector<std::uint8_t> profileOf(CFStringRef name) {
    CGColorSpaceRef space = CGColorSpaceCreateWithName(name);
    CFDataRef data = CGColorSpaceCopyICCData(space);
    require(data != nullptr, "the system colour space has no profile");
    std::vector<std::uint8_t> profile(
        CFDataGetBytePtr(data), CFDataGetBytePtr(data) + CFDataGetLength(data));
    CFRelease(data);
    CGColorSpaceRelease(space);
    return profile;
}

/* The profile a file declares, read from the decoded image's colour space
 * before any pixel is touched. */
[[nodiscard]] std::vector<std::uint8_t> declaredProfile(const Decoded& decoded) {
    CGColorSpaceRef space = CGImageGetColorSpace(decoded.image);
    require(space != nullptr, "the decoded file has no colour space");
    CFDataRef data = CGColorSpaceCopyICCData(space);
    require(data != nullptr, "the decoded file has no profile");
    std::vector<std::uint8_t> profile(
        CFDataGetBytePtr(data), CFDataGetBytePtr(data) + CFDataGetLength(data));
    CFRelease(data);
    return profile;
}

Decoded decode(const CaptureResult& result) {
    Decoded decoded;
    CFDataRef data = CFDataCreate(
        kCFAllocatorDefault, result.png.data(), static_cast<CFIndex>(result.png.size()));
    decoded.source = CGImageSourceCreateWithData(data, nullptr);
    CFRelease(data);
    require(decoded.source != nullptr, "ImageIO could not open the file");
    require(CGImageSourceGetCount(decoded.source) == 1, "the file does not hold one image");
    decoded.image = CGImageSourceCreateImageAtIndex(decoded.source, 0, nullptr);
    require(decoded.image != nullptr, "ImageIO could not decode the file");
    return decoded;
}

/* The decoded codes, taken in the file's own colour space so that nothing
 * converts them: red, green, blue of each pixel, rows tight. */
[[nodiscard]] std::vector<std::uint8_t> decodedCodes(const Decoded& decoded) {
    const auto width = CGImageGetWidth(decoded.image);
    const auto height = CGImageGetHeight(decoded.image);
    std::vector<std::uint8_t> rgba(width * height * 4U, 0);
    CGContextRef context = CGBitmapContextCreate(rgba.data(), width, height, 8, width * 4U,
        CGImageGetColorSpace(decoded.image), static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipLast));
    require(context != nullptr, "no context for the decoded codes");
    CGContextSetInterpolationQuality(context, kCGInterpolationNone);
    CGContextDrawImage(context,
        CGRectMake(0, 0, static_cast<CGFloat>(width), static_cast<CGFloat>(height)), decoded.image);
    CGContextRelease(context);
    return rgba;
}

void checkCodes(const Decoded& decoded, const char* what) {
    require(CGImageGetWidth(decoded.image) == frameWidth &&
            CGImageGetHeight(decoded.image) == frameHeight,
        "the decoded file has the wrong size");
    const auto rgba = decodedCodes(decoded);
    for (std::uint32_t y = 0; y < frameHeight; ++y) {
        for (std::uint32_t x = 0; x < frameWidth; ++x) {
            const auto expected = codeAt(x, y);
            const auto* pixel = &rgba[(y * frameWidth + x) * 4U];
            if (!std::equal(expected.begin(), expected.end(), pixel)) {
                std::fprintf(stderr,
                    "capture-writer: %s: pixel %u,%u decoded to %u,%u,%u, "
                    "expected %u,%u,%u\n",
                    what, x, y, pixel[0], pixel[1], pixel[2], expected[0], expected[1],
                    expected[2]);
                require(false, "a decoded code differs from the frame's");
            }
        }
    }
}

/* The types of the PNG's chunks, in file order. */
[[nodiscard]] std::vector<std::string> chunkTypes(const CaptureResult& result) {
    std::vector<std::string> types;
    std::size_t offset = 8;
    while (offset + 12 <= result.png.size()) {
        const std::size_t length = (static_cast<std::size_t>(result.png[offset]) << 24U) |
            (static_cast<std::size_t>(result.png[offset + 1]) << 16U) |
            (static_cast<std::size_t>(result.png[offset + 2]) << 8U) |
            static_cast<std::size_t>(result.png[offset + 3]);
        types.emplace_back(reinterpret_cast<const char*>(&result.png[offset + 4]), 4);
        offset += 12 + length;
    }
    return types;
}

[[nodiscard]] bool hasChunk(const CaptureResult& result, const char* type) {
    const auto types = chunkTypes(result);
    return std::find(types.begin(), types.end(), type) != types.end();
}

/* How the file says its colours, in the PNG itself: an sRGB frame by the
 * `sRGB` chunk and no profile, a Display P3 frame by an embedded profile and
 * no `sRGB` chunk, whatever ImageIO makes of them. */
void checkTag(const CaptureResult& result, CapturePrimaries primaries) {
    if (primaries == CapturePrimaries::srgb) {
        require(hasChunk(result, "sRGB"), "an sRGB file has no sRGB chunk");
        require(!hasChunk(result, "iCCP"), "an sRGB file carries a profile");
    } else {
        require(hasChunk(result, "iCCP"), "a Display P3 file has no profile");
        require(!hasChunk(result, "sRGB"), "a Display P3 file says sRGB");
    }
}

/* The PNG's own header: 8 bits a channel, colour type 2 (red, green, blue, no
 * alpha), whatever ImageIO reports. */
void checkHeader(const CaptureResult& result) {
    constexpr std::array<std::uint8_t, 8> signature{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    require(result.png.size() > 33 &&
            std::equal(signature.begin(), signature.end(), result.png.begin()),
        "the file is not a PNG");
    require(result.png[24] == 8, "the PNG does not hold 8 bits a channel");
    require(result.png[25] == 2, "the PNG is not plain red, green, blue");
}

void checkEncoded(GpuFormat format, CapturePrimaries primaries, CFStringRef profileName,
    CFStringRef otherProfile, const char* what) {
    const auto pixels = frame(format);
    const CaptureEncoding encoding{
        .primaries = primaries, .transfer = CaptureTransfer::srgb, .bitDepth = 8};
    const auto result =
        encodeCapture(imageOf(pixels, format), encoding, CaptureGeometry::presented);
    require(result.status == CaptureStatus::captured, "the frame was refused");
    require(result.encoding == encoding, "the result lost the encoding");
    require(result.geometry == CaptureGeometry::presented, "the result lost the geometry");
    require(result.width == frameWidth && result.height == frameHeight,
        "the result has the wrong size");
    checkHeader(result);
    checkTag(result, primaries);

    const auto decoded = decode(result);
    const auto declared = declaredProfile(decoded);
    require(declared == profileOf(profileName), "the file does not declare the frame's profile");
    require(declared != profileOf(otherProfile), "the file declares the other profile");
    checkCodes(decoded, what);
}

/* P3's green primary lies outside sRGB: converted to extended sRGB it has a
 * negative red component, so the codes and the profile together say a colour
 * no sRGB code can. */
void checkOutsideSrgb(const CaptureResult& result) {
    const auto decoded = decode(result);
    CGColorSpaceRef extended = CGColorSpaceCreateWithName(kCGColorSpaceExtendedLinearSRGB);
    std::vector<float> pixels(frameWidth * frameHeight * 4U, 0.0F);
    CGContextRef context = CGBitmapContextCreate(pixels.data(), frameWidth, frameHeight, 32,
        frameWidth * 16U, extended,
        static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast) |
            static_cast<CGBitmapInfo>(kCGBitmapFloatComponents) |
            static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little));
    require(context != nullptr, "no extended sRGB context");
    CGContextSetInterpolationQuality(context, kCGInterpolationNone);
    CGContextDrawImage(context, CGRectMake(0, 0, frameWidth, frameHeight), decoded.image);
    CGContextRelease(context);
    CGColorSpaceRelease(extended);
    /* The context's first row is the image's top row. Pixel 0,0 is P3 green. */
    const float red = pixels[0];
    const float green = pixels[1];
    require(red < -0.1F && green > 0.9F, "the P3 green primary does not lie outside sRGB");
}

void checkP3OutsideSrgb() {
    const auto pixels = frame(GpuFormat::b8g8r8a8Unorm);
    const auto result = encodeCapture(imageOf(pixels, GpuFormat::b8g8r8a8Unorm),
        {CapturePrimaries::displayP3, CaptureTransfer::srgb, 8}, CaptureGeometry::scanout);
    require(result.status == CaptureStatus::captured, "the P3 frame was refused");
    checkOutsideSrgb(result);
}

void checkRefusals() {
    const auto pixels = frame(GpuFormat::b8g8r8a8Unorm);
    const auto image = imageOf(pixels, GpuFormat::b8g8r8a8Unorm);
    struct Case {
        CaptureEncoding encoding;
        const char* name;
    };
    const std::array<Case, 6> refused{{
        {{CapturePrimaries::srgb, CaptureTransfer::srgb, 10}, "10-bit sRGB"},
        {{CapturePrimaries::displayP3, CaptureTransfer::srgb, 10}, "10-bit P3"},
        {{CapturePrimaries::bt2020, CaptureTransfer::pq, 10}, "10-bit PQ"},
        {{CapturePrimaries::srgb, CaptureTransfer::pq, 8}, "8-bit PQ"},
        {{CapturePrimaries::displayP3, CaptureTransfer::hlg, 8}, "8-bit HLG"},
        {{CapturePrimaries::bt2020, CaptureTransfer::srgb, 8}, "8-bit BT.2020"},
    }};
    for (const auto& item : refused) {
        const auto result = encodeCapture(image, item.encoding, CaptureGeometry::scanout);
        if (result.status != CaptureStatus::unsupportedEncoding || !result.png.empty() ||
            !(result.encoding == item.encoding)) {
            std::fprintf(stderr, "capture-writer: %s was not refused\n", item.name);
            require(false, "an unsupported encoding was written");
        }
    }
    const CaptureEncoding bitDepth{CapturePrimaries::srgb, CaptureTransfer::srgb, 9};
    require(encodeCapture(image, bitDepth, CaptureGeometry::scanout).status ==
            CaptureStatus::unsupportedEncoding,
        "a 9-bit frame was written");
}

void checkBadImages() {
    const auto pixels = frame(GpuFormat::b8g8r8a8Unorm);
    const CaptureEncoding srgb;
    const auto refuse = [&](CaptureImage image, const char* what) {
        const auto result = encodeCapture(image, srgb, CaptureGeometry::scanout);
        if (result.status != CaptureStatus::failed || !result.png.empty()) {
            std::fprintf(stderr, "capture-writer: %s was not refused\n", what);
            require(false, "a malformed image was written");
        }
    };
    auto image = imageOf(pixels, GpuFormat::b8g8r8a8Unorm);
    auto changed = image;
    changed.width = 0;
    refuse(changed, "a zero width");
    changed = image;
    changed.height = 0;
    refuse(changed, "a zero height");
    changed = image;
    changed.rowBytes = frameWidth * 4U - 1U;
    refuse(changed, "rows shorter than the pixels");
    changed = image;
    changed.pixels = image.pixels.first(paddedRowBytes * (frameHeight - 1U));
    refuse(changed, "fewer rows than the height");
    changed = image;
    changed.pixels = {};
    refuse(changed, "no pixels");
    changed = image;
    changed.format = GpuFormat::a8r8g8b8Unorm;
    refuse(changed, "a format the readback never makes");
    changed = image;
    changed.format = GpuFormat::b8g8r8x8Unorm;
    refuse(changed, "an X format");

    /* Rows so long that their offsets wrap the address space: the image
     * would otherwise reach the few pixels there are. */
    changed = image;
    changed.height = 3;
    changed.rowBytes = (std::numeric_limits<std::size_t>::max() / 2U) + 1U;
    refuse(changed, "rows whose offsets overflow");
    changed.height = 65535;
    changed.rowBytes = std::numeric_limits<std::size_t>::max() / 65534U + 1U;
    refuse(changed, "rows whose offsets overflow at the largest height");

    /* The last row needs only its pixels, not the row's padding. */
    changed = image;
    changed.pixels = image.pixels.first(paddedRowBytes * (frameHeight - 1U) + frameWidth * 4U);
    require(
        encodeCapture(changed, srgb, CaptureGeometry::scanout).status == CaptureStatus::captured,
        "a frame whose last row has no padding was refused");
}

/* ---- Frames of ten bits and the 16-bit file ---------------------------- */

constexpr auto formatA2 = static_cast<GpuFormat>(protocol::gpuFormatUmlR10G10B10A2);
constexpr auto formatX2 = static_cast<GpuFormat>(protocol::gpuFormatUmlR10G10B10X2);

using Ten = std::array<std::uint32_t, 3>;

/* The scalings, stated again as exact rational rounding (round half up of
 * 65535 v / 1023 and 255 v / 1023, with no tie to break) and not as the
 * writer's own expression. */
[[nodiscard]] std::uint32_t sixteenOf(std::uint32_t code) {
    return (2U * 65535U * code + 1023U) / 2046U;
}
[[nodiscard]] std::uint32_t eightOf(std::uint32_t code) {
    return (2U * 255U * code + 1023U) / 2046U;
}

struct TenFrame {
    std::vector<std::uint8_t> pixels;
    std::size_t rowBytes{};
    std::uint32_t width{};
    std::uint32_t height{};
    GpuFormat format{formatA2};

    [[nodiscard]] CaptureImage image() const {
        return {pixels, rowBytes, width, height, format};
    }
};

/* A frame of ten-bit words, rows padded and the padding and each word's alpha
 * bits set to something other than opaque: neither may reach the file. */
template <typename Codes>
[[nodiscard]] TenFrame tenFrame(
    std::uint32_t width, std::uint32_t height, GpuFormat format, Codes&& codes) {
    TenFrame frame;
    frame.width = width;
    frame.height = height;
    frame.format = format;
    frame.rowBytes = static_cast<std::size_t>(width) * 4U + 12U;
    frame.pixels.assign(frame.rowBytes * height, 0xA5);
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            const Ten code = codes(x, y);
            const std::uint32_t alpha = format == formatA2 ? (x + y) % 4U << 30U : 0U;
            const std::uint32_t word = tenbit::pack(code[0], code[1], code[2], alpha);
            std::memcpy(&frame.pixels[y * frame.rowBytes + x * 4U], &word, sizeof(word));
        }
    }
    return frame;
}

/* The file's samples, from its own bytes (png_samples.hpp). */
using uml::testing::RawPng;

[[nodiscard]] RawPng decodeRaw(const CaptureResult& result) {
    auto png = uml::testing::decodeRawPng(result.png);
    require(png.error == nullptr, png.error != nullptr ? png.error : "");
    return png;
}

[[nodiscard]] std::uint32_t sampleAt16(
    const RawPng& png, std::uint32_t x, std::uint32_t y, unsigned channel) {
    require(png.depth == 16, "the PNG does not hold 16 bits a channel");
    return png.sample(x, y, channel);
}

/* What ImageIO decodes: the codes of the file in its own colour space, 16
 * bits a channel, as the decoded image's data provider holds them. */
[[nodiscard]] std::uint32_t imageIoSample(const std::vector<std::uint8_t>& data,
    const Decoded& decoded, std::uint32_t x, std::uint32_t y, unsigned channel) {
    const auto rowBytes = CGImageGetBytesPerRow(decoded.image);
    const std::uint8_t* at = &data[rowBytes * y + x * 6U + 2U * channel];
    const auto order = CGImageGetBitmapInfo(decoded.image) & kCGBitmapByteOrderMask;
    return order == kCGBitmapByteOrder16Big ? static_cast<std::uint32_t>(at[0]) << 8U | at[1]
                                            : static_cast<std::uint32_t>(at[1]) << 8U | at[0];
}

[[nodiscard]] CaptureEncoding tenBitEncoding(CapturePrimaries primaries) {
    return {.primaries = primaries, .transfer = CaptureTransfer::srgb, .bitDepth = 10};
}

/* Every pixel of the file, by the file's own bytes and by ImageIO, holds the
 * frame's codes scaled to 16 bits; `codes` says the frame's. */
template <typename Codes>
void checkSixteenCodes(
    const TenFrame& frame, const CaptureResult& result, Codes&& codes, const char* what) {
    require(result.status == CaptureStatus::captured, "a frame of ten bits was refused");
    require(result.width == frame.width && result.height == frame.height,
        "the result has the wrong size");
    const auto raw = decodeRaw(result);
    require(raw.depth == 16, "the PNG does not hold 16 bits a channel");
    require(raw.width == frame.width && raw.height == frame.height, "the PNG has the wrong size");
    const auto decoded = decode(result);
    require(
        CGImageGetBitsPerComponent(decoded.image) == 16, "ImageIO does not read 16 bits a channel");
    require(CGImageGetBitsPerPixel(decoded.image) == 48, "ImageIO does not read plain RGB");
    CFDataRef copy = CGDataProviderCopyData(CGImageGetDataProvider(decoded.image));
    require(copy != nullptr, "ImageIO has no decoded data");
    const std::vector<std::uint8_t> data(
        CFDataGetBytePtr(copy), CFDataGetBytePtr(copy) + CFDataGetLength(copy));
    CFRelease(copy);
    unsigned bad = 0;
    for (std::uint32_t y = 0; y < frame.height; ++y) {
        for (std::uint32_t x = 0; x < frame.width; ++x) {
            const Ten code = codes(x, y);
            for (unsigned channel = 0; channel < 3; ++channel) {
                const std::uint32_t expected = sixteenOf(code[channel]);
                const std::uint32_t fromBytes = sampleAt16(raw, x, y, channel);
                const std::uint32_t fromImageIo = imageIoSample(data, decoded, x, y, channel);
                if (fromBytes != expected || fromImageIo != expected) {
                    if (bad++ < 5) {
                        std::fprintf(stderr,
                            "capture-writer: %s: pixel %u,%u channel %u holds %u (ImageIO %u), "
                            "expected %u for code %u\n",
                            what, x, y, channel, fromBytes, fromImageIo, expected, code[channel]);
                    }
                }
            }
        }
    }
    require(bad == 0, "a 16-bit code differs from the frame's scaled code");
}

/* All 1024 codes of the four ramps, each a row: grey, red alone, green alone
 * and blue alone. */
[[nodiscard]] Ten rampCode(std::uint32_t x, std::uint32_t y) {
    switch (y) {
    case 0:
        return {x, x, x};
    case 1:
        return {x, 0, 0};
    case 2:
        return {0, x, 0};
    default:
        return {0, 0, x};
    }
}

void checkRampsKeepAllCodes() {
    for (const auto format : {formatA2, formatX2}) {
        for (const auto primaries : {CapturePrimaries::srgb, CapturePrimaries::displayP3}) {
            const auto frame = tenFrame(1024, 4, format, rampCode);
            const auto result =
                encodeCapture(frame.image(), tenBitEncoding(primaries), CaptureGeometry::scanout);
            require(result.encoding == tenBitEncoding(primaries), "the result lost the encoding");
            checkSixteenCodes(frame, result, rampCode, "the four ramps");
            checkTag(result, primaries);
            /* No two codes of a ramp share a 16-bit code, so a reader that
             * takes the file back to ten bits finds every one: the scaling
             * is undone exactly. */
            const auto raw = decodeRaw(result);
            for (std::uint32_t y = 0; y < 4; ++y) {
                for (std::uint32_t x = 0; x < 1024; ++x) {
                    const unsigned channel = y == 0 ? 0U : y - 1U;
                    require(tenbit::fromSixteen(sampleAt16(raw, x, y, channel)) == x,
                        "a code does not come back from the file");
                    require(x == 0 ||
                            sampleAt16(raw, x, y, channel) > sampleAt16(raw, x - 1U, y, channel),
                        "two adjacent codes share a 16-bit code");
                }
            }
        }
    }
}

/* Adjacent codes that the one 8-bit rule would merge, side by side. */
void checkAdjacentCodesStayApart() {
    std::uint32_t merged = 0;
    for (std::uint32_t code = 0; code + 1 < 1024; ++code)
        merged += eightOf(code) == eightOf(code + 1) ? 1U : 0U;
    require(merged > 600, "the 8-bit rule should merge most adjacent pairs");
    const auto pairs = [](std::uint32_t x, std::uint32_t y) -> Ten {
        const std::uint32_t code = (x / 2U + y * 64U) % 1023U;
        const std::uint32_t value = code + x % 2U;
        return {value, 1023U - value, (value * 7U) % 1024U};
    };
    const auto frame = tenFrame(2046, 16, formatA2, pairs);
    const auto result = encodeCapture(
        frame.image(), tenBitEncoding(CapturePrimaries::srgb), CaptureGeometry::scanout);
    checkSixteenCodes(frame, result, pairs, "adjacent pairs");
    const auto raw = decodeRaw(result);
    for (std::uint32_t y = 0; y < 16; ++y) {
        for (std::uint32_t x = 0; x < 2046; x += 2) {
            require(sampleAt16(raw, x, y, 0) != sampleAt16(raw, x + 1U, y, 0),
                "two adjacent codes were written as one");
        }
    }
}

/* A wide colour keeps its codes: Display P3's green primary, and a few
 * colours of both gamuts, with the Display P3 profile and none of sRGB. */
void checkWideColourKeepsItsCodes() {
    const std::array<Ten, 9> colours{{
        {0, 1023, 0},
        {1023, 0, 0},
        {0, 0, 1023},
        {1023, 1023, 1023},
        {512, 511, 513},
        {341, 682, 5},
        {1, 2, 3},
        {1022, 1021, 1020},
        {600, 20, 940},
    }};
    const auto at = [&](std::uint32_t x, std::uint32_t y) -> Ten {
        return colours[(x + 3U * y) % colours.size()];
    };
    const auto frame = tenFrame(13, 7, formatA2, at);
    const auto result = encodeCapture(
        frame.image(), tenBitEncoding(CapturePrimaries::displayP3), CaptureGeometry::presented);
    require(result.geometry == CaptureGeometry::presented, "the result lost the geometry");
    checkSixteenCodes(frame, result, at, "wide colour");
    checkTag(result, CapturePrimaries::displayP3);
    const auto decoded = decode(result);
    require(declaredProfile(decoded) == profileOf(kCGColorSpaceDisplayP3),
        "the file does not declare Display P3");
    /* Pixel 0,0 is P3 green: through the file's own profile it lies outside
     * sRGB, so the codes and the profile together state a colour no sRGB
     * code can. */
    CGColorSpaceRef extended = CGColorSpaceCreateWithName(kCGColorSpaceExtendedLinearSRGB);
    std::vector<float> pixels(13U * 7U * 4U, 0.0F);
    CGContextRef context = CGBitmapContextCreate(pixels.data(), 13, 7, 32, 13U * 16U, extended,
        static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast) |
            static_cast<CGBitmapInfo>(kCGBitmapFloatComponents) |
            static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little));
    require(context != nullptr, "no extended sRGB context");
    CGContextSetInterpolationQuality(context, kCGInterpolationNone);
    CGContextDrawImage(context, CGRectMake(0, 0, 13, 7), decoded.image);
    CGContextRelease(context);
    CGColorSpaceRelease(extended);
    require(
        pixels[0] < -0.1F && pixels[1] > 0.9F, "the P3 green primary does not lie outside sRGB");

    const auto srgb = encodeCapture(
        frame.image(), tenBitEncoding(CapturePrimaries::srgb), CaptureGeometry::scanout);
    checkSixteenCodes(frame, srgb, at, "the same codes tagged sRGB");
    checkTag(srgb, CapturePrimaries::srgb);
}

/* Sizes that put the file's rows at odd offsets of the frame's, and rows that
 * the encoder may ask for in pieces of any length. */
void checkOddSizes() {
    for (const auto size : std::array<std::array<std::uint32_t, 2>, 7>{
             {{1, 1}, {1, 5}, {2, 3}, {7, 3}, {1023, 2}, {5, 301}, {640, 4}}}) {
        const auto codes = [](std::uint32_t x, std::uint32_t y) -> Ten {
            return {(x * 37U + y * 11U) % 1024U, (x * 5U + y * 301U + 7U) % 1024U,
                (x * 211U + y) % 1024U};
        };
        const auto frame = tenFrame(size[0], size[1], formatX2, codes);
        const auto result = encodeCapture(
            frame.image(), tenBitEncoding(CapturePrimaries::srgb), CaptureGeometry::scanout);
        checkSixteenCodes(frame, result, codes, "an odd size");
    }
}

/* A frame of ten bits whose encoding says 8 is the 8-bit file of the one
 * rounding, with the codes of the 8-bit rule; nothing else of that file
 * differs from the file of the same rounded 8-bit frame. */
void checkEightBitEncodingRoundsOnce() {
    for (const auto format : {formatA2, formatX2}) {
        const auto frame = tenFrame(1024, 4, format, rampCode);
        const auto result =
            encodeCapture(frame.image(), CaptureEncoding{}, CaptureGeometry::scanout);
        require(result.status == CaptureStatus::captured,
            "an 8-bit encoding of ten-bit words was refused");
        const auto raw = decodeRaw(result);
        require(raw.depth == 8, "the 8-bit encoding wrote more than 8 bits");
        for (std::uint32_t y = 0; y < 4; ++y) {
            for (std::uint32_t x = 0; x < 1024; ++x) {
                const Ten code = rampCode(x, y);
                for (unsigned channel = 0; channel < 3; ++channel) {
                    require(raw.sample(x, y, channel) == eightOf(code[channel]),
                        "a code was not rounded once");
                }
            }
        }
        /* The file is the file of the 8-bit frame of those codes. */
        std::vector<std::uint8_t> eight(1024U * 4U * 4U);
        for (std::uint32_t y = 0; y < 4; ++y) {
            for (std::uint32_t x = 0; x < 1024; ++x) {
                const Ten code = rampCode(x, y);
                auto* pixel = &eight[(1024U * y + x) * 4U];
                pixel[0] = static_cast<std::uint8_t>(eightOf(code[2]));
                pixel[1] = static_cast<std::uint8_t>(eightOf(code[1]));
                pixel[2] = static_cast<std::uint8_t>(eightOf(code[0]));
                pixel[3] = 0xFF;
            }
        }
        const CaptureImage image{eight, 1024U * 4U, 1024, 4, GpuFormat::b8g8r8a8Unorm};
        const auto reference = encodeCapture(image, CaptureEncoding{}, CaptureGeometry::scanout);
        require(
            reference.png == result.png, "the rounded frame's file differs from the 8-bit frame's");
    }
}

/* The encoder reads the frame from any thread, in any order: the same frame
 * written on several threads at once is the same file. */
void checkConcurrentWritesAgree() {
    const auto frame = tenFrame(777, 333, formatA2, [](std::uint32_t x, std::uint32_t y) -> Ten {
        return {(x * 3U + y) % 1024U, (x + y * 5U) % 1024U, (x * y) % 1024U};
    });
    const auto reference = encodeCapture(
        frame.image(), tenBitEncoding(CapturePrimaries::displayP3), CaptureGeometry::scanout);
    require(reference.status == CaptureStatus::captured, "the reference file was refused");
    std::array<CaptureResult, 4> results;
    std::vector<std::thread> threads;
    for (auto& result : results) {
        threads.emplace_back([&] {
            result = encodeCapture(frame.image(), tenBitEncoding(CapturePrimaries::displayP3),
                CaptureGeometry::scanout);
        });
    }
    for (auto& thread : threads)
        thread.join();
    for (const auto& result : results)
        require(result.png == reference.png, "concurrent writes of one frame differ");
}

/* An encoding of ten bits, on a frame of ten bits, is written only in the
 * encodings the writer can state: HDR and BT.2020 stay refused, and so does a
 * depth that is neither 8 nor 10. */
void checkTenBitRefusals() {
    const auto frame = tenFrame(8, 2, formatA2, rampCode);
    struct Case {
        CaptureEncoding encoding;
        const char* name;
    };
    const std::array<Case, 6> refused{{
        {{CapturePrimaries::bt2020, CaptureTransfer::pq, 10}, "10-bit PQ"},
        {{CapturePrimaries::bt2020, CaptureTransfer::hlg, 10}, "10-bit HLG"},
        {{CapturePrimaries::srgb, CaptureTransfer::pq, 10}, "10-bit sRGB primaries with PQ"},
        {{CapturePrimaries::displayP3, CaptureTransfer::hlg, 10}, "10-bit P3 with HLG"},
        {{CapturePrimaries::bt2020, CaptureTransfer::srgb, 10}, "10-bit BT.2020"},
        {{CapturePrimaries::srgb, CaptureTransfer::srgb, 9}, "9-bit"},
    }};
    for (const auto& item : refused) {
        const auto result = encodeCapture(frame.image(), item.encoding, CaptureGeometry::scanout);
        if (result.status != CaptureStatus::unsupportedEncoding || !result.png.empty()) {
            std::fprintf(stderr, "capture-writer: %s was not refused\n", item.name);
            require(false, "an unsupported encoding was written");
        }
    }
    /* 12 bits is not a depth either. */
    require(encodeCapture(frame.image(), {CapturePrimaries::srgb, CaptureTransfer::srgb, 12},
                CaptureGeometry::scanout)
                .status == CaptureStatus::unsupportedEncoding,
        "a 12-bit encoding was written");
    /* An image of ten bits that does not fit its pixels is refused as any. */
    auto short_ = frame.image();
    short_.pixels = short_.pixels.first(frame.rowBytes);
    require(encodeCapture(short_, tenBitEncoding(CapturePrimaries::srgb), CaptureGeometry::scanout)
                .status == CaptureStatus::failed,
        "a ten-bit frame with too few rows was written");
}

/* A depth that is neither 8 nor 10, of any value a byte holds, is refused for
 * an image of either kind and writes nothing; 8 and 10 are the only two (10
 * only of an image of words). */
void checkOnlyEightAndTenAreDepths() {
    const auto eight = frame(GpuFormat::b8g8r8a8Unorm);
    const auto eightImage = imageOf(eight, GpuFormat::b8g8r8a8Unorm);
    const auto ten = tenFrame(8, 2, formatA2, rampCode);
    for (unsigned depth = 0; depth < 256; ++depth) {
        const CaptureEncoding encoding{
            CapturePrimaries::srgb, CaptureTransfer::srgb, static_cast<std::uint8_t>(depth)};
        const auto fromEight = encodeCapture(eightImage, encoding, CaptureGeometry::scanout);
        const auto fromTen = encodeCapture(ten.image(), encoding, CaptureGeometry::scanout);
        if (depth == 8) {
            require(fromEight.status == CaptureStatus::captured &&
                    fromTen.status == CaptureStatus::captured,
                "an 8-bit encoding was refused");
        } else if (depth == 10) {
            require(fromEight.status == CaptureStatus::unsupportedEncoding && fromEight.png.empty(),
                "an 8-bit image was written at ten bits");
            require(fromTen.status == CaptureStatus::captured, "a 10-bit encoding was refused");
        } else {
            if (fromEight.status != CaptureStatus::unsupportedEncoding ||
                fromTen.status != CaptureStatus::unsupportedEncoding || !fromEight.png.empty() ||
                !fromTen.png.empty()) {
                std::fprintf(stderr, "capture-writer: a depth of %u was not refused\n", depth);
                require(false, "a depth that is not 8 or 10 was written");
            }
        }
    }
}

/* The rows of the 16-bit file read in pieces of every size, from every
 * position, equal the whole read, and the whole read is the frame's codes
 * scaled and written big-endian (stated here from the frame, not from the
 * writer's code). The encoder may read the rows in any pieces, so a piece
 * that starts or ends inside a pixel's six bytes, or crosses a row, or runs
 * past the end, is as good as the rest. */
void checkSixteenBitRowsInPieces() {
    const auto frame = tenFrame(5, 3, formatA2, [](std::uint32_t x, std::uint32_t y) -> Ten {
        return {(x * 211U + y * 5U) % 1024U, (x * 97U + y * 331U + 1U) % 1024U,
            1023U - (x * 257U + y * 61U) % 1024U};
    });
    const std::size_t line = 5U * 6U;
    const std::size_t total = line * 3U;
    std::vector<std::uint8_t> expected(total);
    for (std::uint32_t y = 0; y < 3; ++y) {
        for (std::uint32_t x = 0; x < 5; ++x) {
            std::uint32_t word = 0;
            std::memcpy(&word, &frame.pixels[y * frame.rowBytes + x * 4U], sizeof(word));
            const std::uint32_t codes[3] = {
                word & 0x3ffU, (word >> 10U) & 0x3ffU, (word >> 20U) & 0x3ffU};
            for (std::size_t channel = 0; channel < 3; ++channel) {
                const std::uint32_t sample = sixteenOf(codes[channel]);
                expected[y * line + x * 6U + channel * 2U] =
                    static_cast<std::uint8_t>(sample >> 8U);
                expected[y * line + x * 6U + channel * 2U + 1U] = static_cast<std::uint8_t>(sample);
            }
        }
    }
    std::vector<std::uint8_t> whole(total + 8U, 0xEE);
    require(uml::gpu::sixteenBitRows(frame.image(), 0, whole.data(), whole.size()) == total,
        "the whole rows were not read");
    require(std::equal(expected.begin(), expected.end(), whole.begin()),
        "the rows are not the codes scaled to 16 bits, big-endian");
    require(whole[total] == 0xEE, "a read wrote past the rows");
    for (std::size_t position = 0; position <= total + 2U; ++position) {
        for (std::size_t count = 0; count <= total + 3U; ++count) {
            std::vector<std::uint8_t> piece(count + 1U, 0xEE);
            const std::size_t got =
                uml::gpu::sixteenBitRows(frame.image(), position, piece.data(), count);
            const std::size_t want = position >= total ? 0 : std::min(count, total - position);
            if (got != want ||
                (want != 0 &&
                    !std::equal(piece.begin(), piece.begin() + static_cast<long>(want),
                        expected.begin() + static_cast<long>(position))) ||
                piece[want] != 0xEE) {
                std::fprintf(stderr, "capture-writer: rows read at %zu for %zu gave %zu\n",
                    position, count, got);
                require(false, "a read of the 16-bit rows in pieces differs from the whole");
            }
        }
    }
}

/* The bytes the process holds in its malloc zones. */
[[nodiscard]] std::size_t heapInUse() {
    malloc_statistics_t statistics{};
    malloc_zone_statistics(nullptr, &statistics);
    return statistics.size_in_use;
}

/* encodeCaptureLater gives the caller the file once the frame it came from
 * is gone, so the two are not held together while the caller copies the
 * file. */
void checkFrameFreedBeforeTheFileIsGiven() {
    constexpr std::uint32_t width = 2048;
    constexpr std::uint32_t height = 2048;
    uml::gpu::CaptureFrame big;
    big.width = width;
    big.height = height;
    big.rowBytes = static_cast<std::size_t>(width) * 4U;
    big.format = GpuFormat::b8g8r8a8Unorm;
    big.pixels.assign(big.rowBytes * height, 0x40);
    const std::size_t frameBytes = big.pixels.size();
    const std::size_t before = heapInUse();
    std::binary_semaphore delivered{0};
    std::size_t during = 0;
    CaptureResult given;
    uml::gpu::encodeCaptureLater(
        std::move(big), CaptureEncoding{}, CaptureGeometry::scanout, [&](CaptureResult result) {
            during = heapInUse();
            given = std::move(result);
            delivered.release();
        });
    require(delivered.try_acquire_for(std::chrono::seconds(30)), "the file was never given");
    require(given.status == CaptureStatus::captured, "the large frame was not encoded");
    if (during + frameBytes / 2U > before) {
        std::fprintf(stderr,
            "capture-writer: the heap held %zu bytes when the file was "
            "given, %zu before the frame was handed over (frame %zu)\n",
            during, before, frameBytes);
        require(false, "the frame was still held when the file was given");
    }
}

} // namespace

int main() {
    @autoreleasepool {
        checkEncoded(GpuFormat::b8g8r8a8Unorm, CapturePrimaries::srgb, kCGColorSpaceSRGB,
            kCGColorSpaceDisplayP3, "BGRA sRGB");
        checkEncoded(GpuFormat::r8g8b8a8Unorm, CapturePrimaries::srgb, kCGColorSpaceSRGB,
            kCGColorSpaceDisplayP3, "RGBA sRGB");
        checkEncoded(GpuFormat::b8g8r8a8Unorm, CapturePrimaries::displayP3, kCGColorSpaceDisplayP3,
            kCGColorSpaceSRGB, "BGRA Display P3");
        checkEncoded(GpuFormat::r8g8b8a8Unorm, CapturePrimaries::displayP3, kCGColorSpaceDisplayP3,
            kCGColorSpaceSRGB, "RGBA Display P3");
        checkP3OutsideSrgb();
        checkRefusals();
        checkBadImages();
        checkRampsKeepAllCodes();
        checkAdjacentCodesStayApart();
        checkWideColourKeepsItsCodes();
        checkOddSizes();
        checkEightBitEncodingRoundsOnce();
        checkConcurrentWritesAgree();
        checkTenBitRefusals();
        checkOnlyEightAndTenAreDepths();
        checkSixteenBitRowsInPieces();
        checkFrameFreedBeforeTheFileIsGiven();
    }
    return 0;
}
