// SPDX-License-Identifier: GPL-2.0-or-later
#include "turned_still.hpp"

#include "accelerated_nv12.hpp"
#include "nv12_transform.hpp"
#include "video_encoder.hpp"

#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>

#include <poll.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace uml::platform {
namespace {

// The encoder takes a few milliseconds for a still this size; a bound that is never reached on a healthy host.
constexpr std::chrono::milliseconds kEncodeBound {5000};

struct CfRelease {
    void operator()(CFTypeRef value) const noexcept { if (value) CFRelease(value); }
};
template <typename T>
using Cf = std::unique_ptr<std::remove_pointer_t<T>, CfRelease>;

class PixelLock {
public:
    explicit PixelLock(CVPixelBufferRef pixels) : pixels_(pixels) { ok_ = CVPixelBufferLockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess; }
    ~PixelLock() { if (ok_) CVPixelBufferUnlockBaseAddress(pixels_, kCVPixelBufferLock_ReadOnly); }
    PixelLock(const PixelLock&) = delete;
    PixelLock& operator=(const PixelLock&) = delete;
    [[nodiscard]] bool ok() const noexcept { return ok_; }

private:
    CVPixelBufferRef pixels_;
    bool ok_ {};
};

// The colours a photo states, by its attachments, the colour space object it carries and its ICC profile. A file is read
// as sRGB when it has no profile, so what matters is which of two it states: sRGB (BT.709's primaries, sRGB's too) or
// Display P3 (the P3 D65 primaries), each with an sRGB or BT.709 transfer. Those are the explicit attachments, the named
// colour spaces (kCGColorSpaceSRGB, kCGColorSpaceITUR_709, kCGColorSpaceDisplayP3) and the spaces Core Video itself makes
// of those attachments, which are equal to no named space. A colour space made of an ICC profile is equal to the one it
// is the profile of.
struct StatedColours {
    bool other {};     // something it states is neither
    bool srgb {};      // its primaries are stated, and are BT.709's
    bool displayP3 {}; // or are P3 D65's
    bool transfer {};  // its transfer is stated, and is one of those
};

// The colour space Core Video makes of these primaries over this transfer function and, when there is one, this matrix: the
// space it makes over the sRGB transfer differs with the matrix a photo carries.
Cf<CGColorSpaceRef> coreVideoSpaceOf(CFStringRef primaries, CFStringRef transfer, CFStringRef matrix)
{
    const void* keys[3] = {kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey, kCVImageBufferYCbCrMatrixKey};
    const void* values[3] = {primaries, transfer, matrix};
    Cf<CFDictionaryRef> attachments(CFDictionaryCreate(nullptr, keys, values, matrix ? 3 : 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
    return Cf<CGColorSpaceRef>(attachments ? CVImageBufferCreateColorSpaceFromAttachments(attachments.get()) : nullptr);
}

// Whether the space is one of the named space `name` (and `otherName`, if any) or what Core Video makes of `primaries`:
// equal to it, or made of the same ICC profile.
bool isSpaceOf(CGColorSpaceRef space, CFStringRef name, CFStringRef otherName, CFStringRef primaries)
{
    std::vector<Cf<CGColorSpaceRef>> known;
    known.emplace_back(CGColorSpaceCreateWithName(name));
    if (otherName) known.emplace_back(CGColorSpaceCreateWithName(otherName));
    for (const CFStringRef transfer : {kCVImageBufferTransferFunction_ITU_R_709_2, kCVImageBufferTransferFunction_sRGB})
        for (const CFStringRef matrix : {static_cast<CFStringRef>(nullptr), kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVImageBufferYCbCrMatrix_ITU_R_709_2})
            known.push_back(coreVideoSpaceOf(primaries, transfer, matrix));
    const Cf<CFDataRef> profile(CGColorSpaceCopyICCData(space));
    for (const auto& each : known) {
        if (!each) continue;
        if (CFEqual(space, each.get())) return true;
        const Cf<CFDataRef> knownProfile(CGColorSpaceCopyICCData(each.get()));
        if (profile && knownProfile && CFEqual(profile.get(), knownProfile.get())) return true;
    }
    return false;
}

// What a colour space object or profile states, added to `colours`.
void stateSpace(StatedColours& colours, CGColorSpaceRef space)
{
    if (isSpaceOf(space, kCGColorSpaceSRGB, kCGColorSpaceITUR_709, kCVImageBufferColorPrimaries_ITU_R_709_2)) colours.srgb = true;
    else if (isSpaceOf(space, kCGColorSpaceDisplayP3, nullptr, kCVImageBufferColorPrimaries_P3_D65)) colours.displayP3 = true;
    else {
        colours.other = true;
        return;
    }
    colours.transfer = true;
}

StatedColours statedColours(CVPixelBufferRef photo)
{
    StatedColours colours;
    Cf<CFTypeRef> primaries(CVBufferCopyAttachment(photo, kCVImageBufferColorPrimariesKey, nullptr));
    if (primaries) {
        if (CFEqual(primaries.get(), kCVImageBufferColorPrimaries_ITU_R_709_2)) colours.srgb = true;
        else if (CFEqual(primaries.get(), kCVImageBufferColorPrimaries_P3_D65)) colours.displayP3 = true;
        else colours.other = true;
    }
    Cf<CFTypeRef> transfer(CVBufferCopyAttachment(photo, kCVImageBufferTransferFunctionKey, nullptr));
    if (transfer) {
        if (CFEqual(transfer.get(), kCVImageBufferTransferFunction_ITU_R_709_2) || CFEqual(transfer.get(), kCVImageBufferTransferFunction_sRGB)) colours.transfer = true;
        else colours.other = true;
    } else if (Cf<CFTypeRef> gamma(CVBufferCopyAttachment(photo, kCVImageBufferGammaLevelKey, nullptr)); gamma) {
        colours.other = true;   // a gamma stated without a transfer function is no transfer this accepts
    }
    Cf<CFTypeRef> object(CVBufferCopyAttachment(photo, kCVImageBufferCGColorSpaceKey, nullptr));
    if (object) {
        if (CFGetTypeID(object.get()) == CGColorSpaceGetTypeID())
            stateSpace(colours, static_cast<CGColorSpaceRef>(const_cast<void*>(object.get())));
        else colours.other = true;
    }
    Cf<CFTypeRef> profile(CVBufferCopyAttachment(photo, kCVImageBufferICCProfileKey, nullptr));
    if (profile) {
        Cf<CGColorSpaceRef> space(CFGetTypeID(profile.get()) == CFDataGetTypeID() ? CGColorSpaceCreateWithICCData(static_cast<CFDataRef>(profile.get())) : nullptr);
        if (space) stateSpace(colours, space.get());
        else colours.other = true;
    }
    return colours;
}

// The matrix the photo states: whether it is BT.709's, or a matrix that is neither that nor BT.601's (none stated is
// BT.601's).
struct StatedMatrix {
    bool bt709 {};
    bool other {};
};

StatedMatrix statedMatrix(CVPixelBufferRef photo)
{
    Cf<CFTypeRef> matrix(CVBufferCopyAttachment(photo, kCVImageBufferYCbCrMatrixKey, nullptr));
    StatedMatrix stated;
    if (!matrix || CFEqual(matrix.get(), kCVImageBufferYCbCrMatrix_ITU_R_601_4)) return stated;
    if (CFEqual(matrix.get(), kCVImageBufferYCbCrMatrix_ITU_R_709_2)) stated.bt709 = true;
    else stated.other = true;
    return stated;
}

// The APP2 segment that states Display P3 to a reader, as the platform's own Display P3 files do; empty where it cannot
// be made. A profile that does not fit one segment is not split (the platform's is a few hundred bytes).
std::vector<std::uint8_t> displayP3Segment()
{
    const Cf<CGColorSpaceRef> space(CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3));
    const Cf<CFDataRef> profile(space ? CGColorSpaceCopyICCData(space.get()) : nullptr);
    static constexpr std::uint8_t identifier[] = {'I', 'C', 'C', '_', 'P', 'R', 'O', 'F', 'I', 'L', 'E', 0, 1, 1};
    const std::size_t size = profile ? std::size_t(CFDataGetLength(profile.get())) : 0;
    const std::size_t length = 2 + sizeof(identifier) + size;
    if (size == 0 || length > 0xffff) return {};
    std::vector<std::uint8_t> segment {0xff, 0xe2, std::uint8_t(length >> 8), std::uint8_t(length)};
    segment.insert(segment.end(), std::begin(identifier), std::end(identifier));
    const std::uint8_t* bytes = CFDataGetBytePtr(profile.get());
    segment.insert(segment.end(), bytes, bytes + size);
    return segment;
}

// `segment` put after the start of image and the JFIF segments that follow it.
void insertAfterJfif(std::vector<std::uint8_t>& jpeg, const std::vector<std::uint8_t>& segment)
{
    std::size_t at = 2;
    while (at + 4 <= jpeg.size() && jpeg[at] == 0xff && jpeg[at + 1] == 0xe0)
        at += 2 + ((std::size_t(jpeg[at + 2]) << 8) | jpeg[at + 3]);
    jpeg.insert(jpeg.begin() + std::ptrdiff_t(std::min(at, jpeg.size())), segment.begin(), segment.end());
}

} // namespace

TurnedStill turnedStillOf(CVPixelBufferRef photo, std::uint32_t jpegQuality, std::uint64_t maximumBytes, bool captureIsSrgb)
{
    StillEncoding how;
    how.jpegQuality = jpegQuality;
    how.maximumBytes = maximumBytes;
    how.turnHalf = true;
    how.captureIsSrgb = captureIsSrgb;
    return encodedStillOf(photo, how);
}

bool putStillPicture(const Nv12Source& source, const Nv12Target& target, bool turnHalf, bool bt709)
{
    if (turnHalf && target.width == source.width && target.height == source.height) {
        turnPlaneHalf(source.luma, source.lumaStride, target.luma, target.lumaStride, source.width, source.height, false);
        turnPlaneHalf(source.chroma, source.chromaStride, target.chroma, target.chromaStride, source.width / 2, source.height / 2, true);
    } else if (!makeAcceleratedNv12Transformer()->transform(source, {0, 0, source.width, source.height}, turnHalf ? 180 : 0, target)) {
        return false;
    }
    if (bt709) convertNv12Bt709ToBt601(target);
    return true;
}

TurnedStill encodedStillOf(CVPixelBufferRef photo, const StillEncoding& how)
{
    TurnedStill result;
    const auto fail = [&](TurnedStillFailure failure) {
        result.jpeg.clear();
        result.failure = failure;
        return std::move(result);
    };
    if (photo == nullptr) return fail(TurnedStillFailure::noPixels);
    const std::size_t width = CVPixelBufferGetWidth(photo);
    const std::size_t height = CVPixelBufferGetHeight(photo);
    if (CVPixelBufferGetPixelFormatType(photo) != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
        CVPixelBufferGetPlaneCount(photo) != 2 || width == 0 || height == 0 || ((width | height) & 1) != 0 || width > 0xffff || height > 0xffff)
        return fail(TurnedStillFailure::unsupportedFormat);
    // A buffer may state planes smaller than its sides: nothing is read past one.
    const auto planeHolds = [&](std::size_t plane, std::size_t rows) {
        return CVPixelBufferGetWidthOfPlane(photo, plane) >= (plane == 0 ? width : width / 2) &&
            CVPixelBufferGetHeightOfPlane(photo, plane) >= rows && CVPixelBufferGetBytesPerRowOfPlane(photo, plane) >= width;
    };
    if (!planeHolds(0, height) || !planeHolds(1, height / 2)) return fail(TurnedStillFailure::unsupportedFormat);
    const std::size_t outWidth = how.width != 0 ? how.width : width;
    const std::size_t outHeight = how.height != 0 ? how.height : height;
    if (((outWidth | outHeight) & 1) != 0 || outWidth > 0xffff || outHeight > 0xffff) return fail(TurnedStillFailure::unsupportedFormat);
    const StatedMatrix matrix = statedMatrix(photo);
    if (matrix.other || (matrix.bt709 && !how.convertBt709)) return fail(TurnedStillFailure::notBt601);
    const StatedColours colours = statedColours(photo);
    if (colours.other || (colours.srgb && colours.displayP3) || (colours.displayP3 && !how.displayP3))
        return fail(TurnedStillFailure::notSrgb);
    bool displayP3 = colours.displayP3;
    // What the photo does not state is the capture's colour space: sRGB or Display P3 only if it is held in one of them.
    if (!((colours.srgb || colours.displayP3) && colours.transfer)) {
        const bool asSrgb = how.captureIsSrgb && !colours.displayP3;
        const bool asDisplayP3 = how.displayP3 && how.captureIsDisplayP3 && !colours.srgb;
        if (!asSrgb && !asDisplayP3) return fail(TurnedStillFailure::unknownColours);
        displayP3 = asDisplayP3;
    }
    const std::vector<std::uint8_t> profile = displayP3 ? displayP3Segment() : std::vector<std::uint8_t>();
    if (displayP3 && profile.empty()) return fail(TurnedStillFailure::notSrgb);

    auto encoder = makeVideoEncoder();
    if (!encoder) return fail(TurnedStillFailure::noEncoder);
    VideoEncodeSettings settings;
    settings.codec = VideoCodec::jpeg;
    settings.profile = VideoEncodeProfile::jpegBaseline;
    settings.input = RawVideoLayout::nv12;
    settings.width = std::uint32_t(outWidth);
    settings.height = std::uint32_t(outHeight);
    // The samples go to the encoder as they are: a JFIF image states BT.601 over the full range, and the encoder
    // converts nothing for JPEG.
    settings.color = {VideoColorPrimaries::unspecified, VideoTransferFunction::unspecified, VideoMatrixCoefficients::bt601, true};
    settings.jpegQuality = std::clamp<std::uint32_t>(how.jpegQuality, 1, 100);
    // The profile is part of the file the bound is of.
    settings.maximumJpegBytes = how.maximumBytes == 0 ? 0 : how.maximumBytes > profile.size() ? how.maximumBytes - profile.size() : 1;
    if (encoder->configure(settings) != VideoEncodeStatus::ok) return fail(TurnedStillFailure::noEncoder);
    auto frame = encoder->acquireFrame();
    if (!frame || frame->planeCount() < 2) return fail(TurnedStillFailure::noEncoder);
    {
        const PixelLock lock(photo);
        if (!lock.ok() || CVPixelBufferGetBaseAddressOfPlane(photo, 0) == nullptr || CVPixelBufferGetBaseAddressOfPlane(photo, 1) == nullptr)
            return fail(TurnedStillFailure::noPixels);
        auto luma = frame->plane(0);
        auto chroma = frame->plane(1);
        if (frame->stride(0) < outWidth || frame->rows(0) < outHeight || frame->stride(1) < outWidth || frame->rows(1) < outHeight / 2 ||
            luma.size() < std::size_t(frame->stride(0)) * outHeight || chroma.size() < std::size_t(frame->stride(1)) * (outHeight / 2))
            return fail(TurnedStillFailure::noEncoder);
        const Nv12Source source {static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(photo, 0)),
                                 CVPixelBufferGetBytesPerRowOfPlane(photo, 0),
                                 static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(photo, 1)),
                                 CVPixelBufferGetBytesPerRowOfPlane(photo, 1), std::uint32_t(width), std::uint32_t(height), nullptr};
        const Nv12Target target {luma.data(), frame->stride(0), chroma.data(), frame->stride(1), std::uint32_t(outWidth),
                                 std::uint32_t(outHeight)};
        if (!putStillPicture(source, target, how.turnHalf, matrix.bt709)) return fail(TurnedStillFailure::notScaled);
    }
    encoder->submit(std::move(frame), 0, true);
    encoder->drain();

    std::vector<std::uint8_t> image;
    bool drained = false, errored = false;
    const auto deadline = std::chrono::steady_clock::now() + kEncodeBound;
    while (!drained && std::chrono::steady_clock::now() < deadline) {
        pollfd readable {encoder->readinessDescriptor(), POLLIN, 0};
        (void)::poll(&readable, 1, 20);
        for (auto& item : encoder->takeFrames()) {
            switch (item.kind) {
            case EncodedVideoFrameKind::frame: image = std::move(item.bytes); break;
            case EncodedVideoFrameKind::drained: drained = true; break;
            case EncodedVideoFrameKind::error: errored = true; break;
            case EncodedVideoFrameKind::parameterSets: break;
            }
        }
    }
    if (!drained) return fail(TurnedStillFailure::timedOut);
    if (errored || image.empty()) return fail(TurnedStillFailure::failed);
    if (!profile.empty()) insertAfterJfif(image, profile);
    result.jpeg = std::move(image);
    return result;
}

} // namespace uml::platform
