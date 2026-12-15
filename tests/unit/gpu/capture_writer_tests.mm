// SPDX-License-Identifier: GPL-2.0-or-later

/* The capture writer's files, read back the way a person's viewer or the
 * feedback sheet reads them: an 8-bit sRGB frame and an 8-bit Display P3
 * frame each become a PNG that ImageIO decodes with the frame's own profile
 * and exactly the frame's codes. The file's profile is read first, before any
 * pixel. Encodings the writer cannot state without changing a code, and
 * images that do not fit their own pixels, are refused. */

#include "capture_writer.hpp"
#include "require.hpp"

#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <limits>
#include <semaphore>
#include <string>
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
        checkFrameFreedBeforeTheFileIsGiven();
    }
    return 0;
}
