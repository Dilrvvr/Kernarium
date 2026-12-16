// SPDX-License-Identifier: GPL-2.0-or-later

#include "capture_writer.hpp"

#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>

#include <limits>
#include <memory>
#include <new>
#include <utility>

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
    CGBitmapInfo info = 0;
    const std::size_t reached = reachedBytes(image);
    if (reached == 0 || !bitmapInfo(image.format, info))
        return result;
    @autoreleasepool {
        try {
            Owned<CGColorSpaceRef> colourSpace(
                CGColorSpaceCreateWithName(colourSpaceName(encoding)));
            /* The provider reads the caller's pixels in place; nothing holds
             * them once the destination is finalized below. */
            Owned<CGDataProviderRef> provider(
                CGDataProviderCreateWithData(nullptr, image.pixels.data(), reached, nullptr));
            if (!colourSpace || !provider)
                return result;
            Owned<CGImageRef> picture(CGImageCreate(image.width, image.height, 8,
                8U * protocol::gpuBytesPerPixel, image.rowBytes, colourSpace.get(), info,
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
