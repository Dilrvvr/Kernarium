// SPDX-License-Identifier: GPL-2.0-or-later

#include "capture_writer.hpp"

#include "ten_bit.hpp"

#if UML_GPU_VNC_STARTUP_TESTING
#include "vnc_display_testing.hpp"
#endif

#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>

#include <algorithm>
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

/* The encodings the writer states in a file without changing a code: sRGB
 * transfer with sRGB or Display P3 primaries, at 8 bits, or at 10 bits for an
 * image that holds ten-bit words. A frame of ten bits whose encoding says 8
 * is the one rounding of the 8-bit file; an encoding of 10 bits has nothing
 * to write an 8-bit image as. */
[[nodiscard]] bool supportedEncoding(const CaptureEncoding& encoding, bool tenBitImage) noexcept {
    if (encoding.transfer != CaptureTransfer::srgb ||
        (encoding.primaries != CapturePrimaries::srgb &&
            encoding.primaries != CapturePrimaries::displayP3)) {
        return false;
    }
    return encoding.bitDepth == 8 || (encoding.bitDepth == 10 && tenBitImage);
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

/* The rows of the 16-bit file (sixteenBitRows). ImageIO reads the whole
 * picture in one call and keeps its own copy while it encodes, so the frame
 * and that copy are what the encoder holds; a read of any position and length
 * is still answered from the image alone. */
constexpr std::size_t sixteenBitBytesPerPixel = 6;

[[nodiscard]] std::size_t sixteenBitRowBytes(const CaptureImage& image) noexcept {
    return static_cast<std::size_t>(image.width) * sixteenBitBytesPerPixel;
}

/* The six bytes of the pixel whose word is at `source`. */
void sixteenBitPixel(const std::uint8_t* source, std::uint8_t* out) noexcept {
    std::uint32_t word = 0;
    std::memcpy(&word, source, sizeof(word));
    const std::uint32_t codes[3] = {
        tenbit::toSixteen(tenbit::red(word)),
        tenbit::toSixteen(tenbit::green(word)),
        tenbit::toSixteen(tenbit::blue(word)),
    };
    for (std::size_t channel = 0; channel < 3; ++channel) {
        out[2 * channel] = static_cast<std::uint8_t>(codes[channel] >> 8U);
        out[2 * channel + 1] = static_cast<std::uint8_t>(codes[channel]);
    }
}

std::size_t sixteenBitRead(void* info, void* buffer, off_t position, size_t count) {
    return sixteenBitRows(*static_cast<const CaptureImage*>(info),
        static_cast<std::size_t>(position), static_cast<std::uint8_t*>(buffer), count);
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

/* The picture of 8-bit rows the provider reads in place; nothing holds them
 * once the destination that encodes the picture is finalized. */
[[nodiscard]] Owned<CGImageRef> eightBitPicture(const std::uint8_t* rows, std::size_t length,
    std::size_t rowBytes, std::uint32_t width, std::uint32_t height, CGBitmapInfo info,
    CGColorSpaceRef colourSpace) noexcept {
    Owned<CGDataProviderRef> provider(CGDataProviderCreateWithData(nullptr, rows, length, nullptr));
    if (!provider)
        return Owned<CGImageRef>(nullptr);
    return Owned<CGImageRef>(CGImageCreate(width, height, 8, 8U * protocol::gpuBytesPerPixel,
        rowBytes, colourSpace, info, provider.get(), nullptr, false, kCGRenderingIntentDefault));
}

/* The picture of the 16-bit rows of `image`, made from its words as the
 * encoder reads them. `image` outlives the destination that encodes it. */
[[nodiscard]] Owned<CGImageRef> sixteenBitPicture(
    const CaptureImage& image, CGColorSpaceRef colourSpace) noexcept {
    const CGDataProviderDirectCallbacks callbacks = {0, nullptr, nullptr, sixteenBitRead, nullptr};
    Owned<CGDataProviderRef> provider(CGDataProviderCreateDirect(const_cast<CaptureImage*>(&image),
        static_cast<off_t>(sixteenBitRowBytes(image) * image.height), &callbacks));
    if (!provider)
        return Owned<CGImageRef>(nullptr);
    return Owned<CGImageRef>(CGImageCreate(image.width, image.height, 16,
        8U * sixteenBitBytesPerPixel, sixteenBitRowBytes(image), colourSpace,
        static_cast<CGBitmapInfo>(kCGBitmapByteOrder16Big) |
            static_cast<CGBitmapInfo>(kCGImageAlphaNone),
        provider.get(), nullptr, false, kCGRenderingIntentDefault));
}

} // namespace

std::size_t sixteenBitRows(const CaptureImage& image, std::size_t position, std::uint8_t* out,
    std::size_t count) noexcept {
    const std::size_t line = sixteenBitRowBytes(image);
    const std::size_t total = line * image.height;
    if (position >= total)
        return 0;
    count = std::min(count, total - position);
    std::size_t done = 0;
    std::uint8_t edge[sixteenBitBytesPerPixel];
    while (done < count) {
        const std::size_t at = position + done;
        const std::size_t row = at / line;
        const std::size_t offset = at % line;
        const std::uint8_t* source = image.pixels.data() + image.rowBytes * row;
        std::size_t pixel = offset / sixteenBitBytesPerPixel;
        const std::size_t part = offset % sixteenBitBytesPerPixel;
        std::size_t left = std::min(count - done, line - offset);
        /* A pixel the read starts in the middle of, whole pixels, and a pixel
         * it ends in the middle of. */
        if (part != 0) {
            sixteenBitPixel(source + 4U * pixel, edge);
            const std::size_t taken = std::min(sixteenBitBytesPerPixel - part, left);
            std::memcpy(out + done, edge + part, taken);
            done += taken;
            left -= taken;
            ++pixel;
        }
        for (; left >= sixteenBitBytesPerPixel; left -= sixteenBitBytesPerPixel, ++pixel) {
            sixteenBitPixel(source + 4U * pixel, out + done);
            done += sixteenBitBytesPerPixel;
        }
        if (left != 0) {
            sixteenBitPixel(source + 4U * pixel, edge);
            std::memcpy(out + done, edge, left);
            done += left;
        }
    }
    return done;
}

CaptureResult encodeCapture(
    const CaptureImage& image, const CaptureEncoding& encoding, CaptureGeometry geometry) noexcept {
    CaptureResult result;
    result.encoding = encoding;
    result.geometry = geometry;
    result.width = image.width;
    result.height = image.height;
    const bool tenBit = frameDepthOf(image.format) == FrameDepth::ten;
    if (!supportedEncoding(encoding, tenBit)) {
        result.status = CaptureStatus::unsupportedEncoding;
        return result;
    }
    /* The words of a frame of ten bits are kept as they are (16-bit file) when
     * the encoding says ten bits, and rounded to 8 bits, once, when it says 8. */
    const bool sixteen = encoding.bitDepth == 10;
    CGBitmapInfo info = 0;
    const std::size_t reached = reachedBytes(image);
    if (reached == 0 ||
        !bitmapInfo(tenBit ? protocol::GpuFormat::b8g8r8a8Unorm : image.format, info)) {
        return result;
    }
    @autoreleasepool {
        try {
            /* The rows of the 8-bit file of a frame of ten bits are made
             * here, and the encoding below reads them. */
            std::vector<std::uint8_t> rounded;
            if (tenBit && !sixteen)
                rounded = roundedToEightBits(image);
            Owned<CGColorSpaceRef> colourSpace(
                CGColorSpaceCreateWithName(colourSpaceName(encoding)));
            if (!colourSpace)
                return result;
            const Owned<CGImageRef> picture = sixteen
                ? sixteenBitPicture(image, colourSpace.get())
                : eightBitPicture(tenBit ? rounded.data() : image.pixels.data(),
                      tenBit ? rounded.size() : reached,
                      tenBit ? static_cast<std::size_t>(image.width) * protocol::gpuBytesPerPixel
                             : image.rowBytes,
                      image.width, image.height, info, colourSpace.get());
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
#if UML_GPU_VNC_STARTUP_TESTING
            testing::captureStep(testing::CaptureStep::encoding);
#endif
            auto result = encodeCapture(frame->image(), encoding, geometry);
            frame.reset();
            done(std::move(result));
        });
}

} // namespace uml::gpu
