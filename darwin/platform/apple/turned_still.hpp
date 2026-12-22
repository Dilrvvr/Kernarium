// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// A still the host encodes from the platform's pixels, because the platform's own JPEG cannot be used: a camera whose
// pictures the host presents half around (CameraInfo::presentationTurn) gives a photo that must be turned, and a photo
// taken while a video is stabilized is a crop of the size asked and must be scaled up to it. The pixels are asked for
// uncompressed, turned or scaled while they are copied into the hardware encoder's own frame, and encoded at the guest's
// quality. An sRGB file carries no colour profile, as the platform's own files carried none (a reader takes sRGB), so a
// photo is delivered only while its colours are verified; Display P3 ones carry the profile.

#include "nv12_transform.hpp"

#include <CoreVideo/CoreVideo.h>

#include <cstdint>
#include <string_view>
#include <vector>

namespace uml::platform {

// Why a photo could not be turned and encoded. Fixed words, as the rest of the still's failures: no framework message
// or value of the photo enters them.
enum class TurnedStillFailure : std::uint8_t {
    none,
    noPixels,           // the photo has no pixel buffer
    unsupportedFormat,  // the pixels are not two planes of full-range 4:2:0, or a side is odd
    notBt601,           // the pixels state a matrix a JPEG cannot carry (JFIF is BT.601)
    notSrgb,            // the pixels state primaries, a transfer or a colour space that the file cannot carry: it would show wrong colours
    unknownColours,     // the pixels state no colours, and the capture is not known to be in one the file can carry
    notScaled,          // the pixels could not be scaled to the size asked
    noEncoder,          // the host has no hardware JPEG encoder that takes this picture
    timedOut,           // the encoder did not finish in time
    failed,             // the encoder reported an error, or its image was not a JPEG
};

[[nodiscard]] constexpr std::string_view turnedStillFailureName(TurnedStillFailure failure) noexcept
{
    switch (failure) {
    case TurnedStillFailure::none: return "none";
    case TurnedStillFailure::noPixels: return "the photo has no pixels";
    case TurnedStillFailure::unsupportedFormat: return "the photo is not full-range 4:2:0 of even size";
    case TurnedStillFailure::notBt601: return "the photo's YCbCr matrix is not BT.601";
    case TurnedStillFailure::notSrgb: return "the photo's colours are not ones its file can carry";
    case TurnedStillFailure::unknownColours: return "the photo states no colours and its capture's are not known";
    case TurnedStillFailure::notScaled: return "the photo could not be scaled to the size asked";
    case TurnedStillFailure::noEncoder: return "no hardware JPEG encoder takes the photo";
    case TurnedStillFailure::timedOut: return "the JPEG encoder did not finish in time";
    case TurnedStillFailure::failed: return "the JPEG encoder failed or its file passed the size bound";
    }
    return "unknown";
}

struct TurnedStill {
    // A JFIF image; empty on failure.
    std::vector<std::uint8_t> jpeg;
    TurnedStillFailure failure {TurnedStillFailure::none};
};

// How the host encodes a still from the platform's pixels.
struct StillEncoding {
    std::uint32_t jpegQuality {95};  // 1 to 100
    std::uint64_t maximumBytes {};   // the file may not pass it; zero: no bound
    std::uint32_t width {};          // the picture's size, the pixels scaled to it; zero sides: the pixels' own
    std::uint32_t height {};
    bool turnHalf {};
    bool captureIsSrgb {};       // the capture is held in sRGB: what a photo that states no colours is
    bool captureIsDisplayP3 {};  // or in Display P3, when `displayP3` takes it
    bool displayP3 {};           // Display P3 pixels are delivered, with the profile in the file
    bool convertBt709 {};        // BT.709 samples are converted to BT.601, which the file states
};

// The samples of a photo put into the picture that is encoded: turned half around where `turnHalf`, scaled where the
// sizes differ, and converted from BT.709 to BT.601 where `bt709`. False where they could not be scaled.
[[nodiscard]] bool putStillPicture(const Nv12Source& source, const Nv12Target& target, bool turnHalf, bool bt709);

// Encodes `photo` (full-range 4:2:0 in two planes, even sides, each plane no smaller than those sides) as `how` says,
// under the rules of turnedStillOf but for what `how` adds. A stabilized capture's photo is scaled by vImage straight
// into the encoder's frame; turned as well, it is scaled into a scratch of the size asked first.
[[nodiscard]] TurnedStill encodedStillOf(CVPixelBufferRef photo, const StillEncoding& how);

// Turns `photo` (full-range 4:2:0 in two planes, with BT.601 or no matrix stated) half around and encodes it at `jpegQuality`
// (1 to 100) in the hardware encoder. The file has no colour profile, so what a reader takes of it is sRGB, and the photo is
// delivered only when that is what it is: its primaries, transfer, colour space object and ICC profile, those it carries,
// are BT.709 or sRGB's (the primaries of both, the transfer of either), and a photo that carries none of a statement is
// taken as sRGB only if `captureIsSrgb` (the capture's colour space is the device's sRGB, selected and still in effect).
// The file may not pass `maximumBytes` (zero: no bound): the encoder fails a larger one before its bytes are copied out,
// so none of the host's copies of a file that is not passed on is ever made. The photo is only read. The encoder lives for
// this call.
[[nodiscard]] TurnedStill turnedStillOf(CVPixelBufferRef photo, std::uint32_t jpegQuality, std::uint64_t maximumBytes, bool captureIsSrgb);

} // namespace uml::platform
