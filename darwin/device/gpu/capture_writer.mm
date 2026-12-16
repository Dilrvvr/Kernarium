// SPDX-License-Identifier: GPL-2.0-or-later

#include "capture_writer.hpp"

#include "ten_bit.hpp"

#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>

#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <utility>
#include <vector>

namespace uml::gpu {
namespace {

/* A CF object released at scope end. */
template <typename T> class Owned final {
public:
    explicit Owned(T object) noexcept : object_(object) {}
    ~Owned() {
        if (object_ != nullptr)
            CFRelease(object_);
    }
    Owned(const Owned&) = delete;
    Owned& operator=(const Owned&) = delete;

    [[nodiscard]] T get() const noexcept {
        return object_;
    }
    [[nodiscard]] explicit operator bool() const noexcept {
        return object_ != nullptr;
    }

private:
    T object_;
};

[[nodiscard]] bool supportedEncoding(const CaptureEncoding& encoding) noexcept {
    return encoding.bitDepth == 8 && encoding.transfer == CaptureTransfer::srgb &&
        (encoding.primaries == CapturePrimaries::srgb ||
            encoding.primaries == CapturePrimaries::displayP3);
}

[[nodiscard]] CFStringRef colourSpaceName(const CaptureEncoding& encoding) noexcept {
    return encoding.primaries == CapturePrimaries::displayP3 ? kCGColorSpaceDisplayP3
                                                             : kCGColorSpaceSRGB;
}

/* The bytes of `image` that the rows reach, or zero when its rows, size and
 * pixels do not fit one another. */
[[nodiscard]] std::size_t reachedBytes(const CaptureImage& image) noexcept {
    constexpr std::size_t bytesPerPixel = protocol::gpuBytesPerPixel;
    if (image.width == 0 || image.height == 0 ||
        image.width > std::numeric_limits<std::uint16_t>::max() ||
        image.height > std::numeric_limits<std::uint16_t>::max()) {
        return 0;
    }
    const std::size_t line = static_cast<std::size_t>(image.width) * bytesPerPixel;
    if (image.rowBytes < line)
        return 0;
    const std::size_t rows = static_cast<std::size_t>(image.height) - 1U;
    if (rows != 0 && image.rowBytes > (std::numeric_limits<std::size_t>::max() - line) / rows)
        return 0;
    const std::size_t reached = image.rowBytes * rows + line;
    return image.pixels.size() >= reached ? reached : 0;
}

/* The 8-bit BGRA rows of a frame of 10-bit words: each channel rounded by the
 * one rule (ten_bit.hpp), the fourth byte opaque. */
[[nodiscard]] std::vector<std::uint8_t> roundedToEightBits(const CaptureImage& image) {
    const std::size_t line = static_cast<std::size_t>(image.width) * protocol::gpuBytesPerPixel;
    std::vector<std::uint8_t> rounded(line * image.height);
    for (std::uint32_t row = 0; row < image.height; ++row) {
        const std::uint8_t* source = image.pixels.data() + image.rowBytes * row;
        std::uint8_t* target = rounded.data() + line * row;
        for (std::uint32_t column = 0; column < image.width; ++column) {
            std::uint32_t word = 0;
            std::memcpy(&word, source + 4U * column, sizeof(word));
            target[4U * column + 0U] = tenbit::toEight(tenbit::blue(word));
            target[4U * column + 1U] = tenbit::toEight(tenbit::green(word));
            target[4U * column + 2U] = tenbit::toEight(tenbit::red(word));
            target[4U * column + 3U] = 0xffU;
        }
    }
    return rounded;
}

[[nodiscard]] bool bitmapInfo(protocol::GpuFormat format, CGBitmapInfo& info) noexcept {
    switch (format) {
    case protocol::GpuFormat::b8g8r8a8Unorm:
        info = static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
            static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipFirst);
        return true;
    case protocol::GpuFormat::r8g8b8a8Unorm:
        info = static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Big) |
            static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipLast);
        return true;
    default:
        return false;
    }
}

} // namespace

CaptureResult encodeCapture(
    const CaptureImage& image, const CaptureEncoding& encoding, CaptureGeometry geometry) noexcept {
    CaptureResult result;
    result.encoding = encoding;
    result.geometry = geometry;
    result.width = image.width;
    result.height = image.height;
    if (!supportedEncoding(encoding)) {
        result.status = CaptureStatus::unsupportedEncoding;
        return result;
    }
    const bool tenBit = frameDepthOf(image.format) == FrameDepth::ten;
    CGBitmapInfo info = 0;
    const std::size_t reached = reachedBytes(image);
    if (reached == 0 ||
        !bitmapInfo(tenBit ? protocol::GpuFormat::b8g8r8a8Unorm : image.format, info)) {
        return result;
    }
    @autoreleasepool {
        try {
            /* A frame of ten bits is rounded to the 8-bit rows the file
             * holds; the rest of the encoding reads those. */
            std::vector<std::uint8_t> rounded;
            if (tenBit)
                rounded = roundedToEightBits(image);
            const std::uint8_t* rows = tenBit ? rounded.data() : image.pixels.data();
            const std::size_t rowBytes = tenBit ?
                static_cast<std::size_t>(image.width) * protocol::gpuBytesPerPixel :
                image.rowBytes;
            const std::size_t length = tenBit ? rounded.size() : reached;
            Owned<CGColorSpaceRef> colourSpace(
                CGColorSpaceCreateWithName(colourSpaceName(encoding)));
            /* The provider reads the caller's pixels in place; nothing holds
             * them once the destination is finalized below. */
            Owned<CGDataProviderRef> provider(
                CGDataProviderCreateWithData(nullptr, rows, length, nullptr));
            if (!colourSpace || !provider)
                return result;
            Owned<CGImageRef> picture(CGImageCreate(image.width, image.height, 8,
                8U * protocol::gpuBytesPerPixel, rowBytes, colourSpace.get(), info,
                provider.get(), nullptr, false, kCGRenderingIntentDefault));
            Owned<CFMutableDataRef> data(CFDataCreateMutable(kCFAllocatorDefault, 0));
            if (!picture || !data)
                return result;
            Owned<CGImageDestinationRef> destination(
                CGImageDestinationCreateWithData(data.get(), CFSTR("public.png"), 1, nullptr));
            if (!destination)
                return result;
            CGImageDestinationAddImage(destination.get(), picture.get(), nullptr);
            if (!CGImageDestinationFinalize(destination.get()))
                return result;
            const auto size = static_cast<std::size_t>(CFDataGetLength(data.get()));
            const UInt8* bytes = CFDataGetBytePtr(data.get());
            result.png.assign(bytes, bytes + size);
            result.status = CaptureStatus::captured;
        } catch (const std::bad_alloc&) {
            result.png.clear();
            result.status = CaptureStatus::failed;
        }
    }
    return result;
}

void encodeCaptureLater(CaptureFrame frame, const CaptureEncoding& encoding,
    CaptureGeometry geometry, CaptureCompletion done) noexcept {
    std::shared_ptr<CaptureFrame> owned;
    try {
        owned = std::make_shared<CaptureFrame>(std::move(frame));
    } catch (...) {
        completeCaptureLater(CaptureStatus::failed, encoding, geometry, std::move(done));
        return;
    }
    /* The frame is not needed once it is a file: the caller's copy of the
     * file is made while only the file is held. */
    runCaptureLater(
        [frame = std::move(owned), encoding, geometry, done = std::move(done)]() mutable {
            auto result = encodeCapture(frame->image(), encoding, geometry);
            frame.reset();
            done(std::move(result));
        });
}

} // namespace uml::gpu
