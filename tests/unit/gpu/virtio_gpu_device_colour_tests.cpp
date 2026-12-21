// SPDX-License-Identifier: GPL-2.0-or-later

/* The device's side of the colour extension (kernel/common/gpu): a guest
 * describes the frames of its scanout with SET_SCANOUT_DESCRIPTION, the
 * description applies to the flushes that follow it in queue order and never
 * to an earlier one, and the device hands it to the display in the call that
 * publishes the frame's pixels, not before, and never when the frame is not
 * published. A guest that never describes, one that
 * reset and one that negotiated again have the description of an sRGB SDR
 * frame; one that resumed from a suspend keeps the one it had, which the
 * requests kept across the suspend were made under. The colour EDID blocks
 * and the 10-bit formats go to a driver that negotiated them only, and a body
 * the device does not know is refused with the description in force kept. */

#include "colour_test_support.hpp"
#include "edid_colour_reader.hpp"
#include "require.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <span>
#include <string>
#include <vector>

namespace uml::gpu::testing {
namespace {

using ::uml::testing::require;
using protocol::GpuResponse;

constexpr std::uint32_t scanoutResourceId = 7;
constexpr std::uint32_t frameSize = 64;
constexpr std::uint32_t colorimetryDisplayP3 = 11;
constexpr std::uint32_t colorimetryBt2020Rgb = 9;
constexpr std::uint32_t colorimetryBt2020Ycc = 10;
constexpr std::uint8_t eotfPq = 2;
constexpr std::uint8_t eotfHlg = 3;

/* A display that advertises every colour the extension can describe: the
 * wide gamut, BT.2020 and ICtCp, and both transfers, with headroom. The
 * tests that follow what a guest may state use it; the ones about what a
 * display does not advertise state their own. */
DisplayColourOptions everyColourDisplay()
{
    return {.capability = {.wide = true,
                .hdr = true,
                .luminanceCode = 115,
                .transfer = HdrTransfer::both}};
}

/* A device and its renderer, with a driver that negotiated what the test
 * says. */
struct Guest {
    ColourRenderer ownedRenderer;
    /* The display the device presents on: its own, or the one of a guest that
     * ran before it, which the display outlived. */
    ColourRenderer& renderer;
    VirtioGpuDevice device {renderer, noGuestReads, noGuestMappings, 160};

    explicit Guest(std::uint64_t features = protocol::virtioGpuFeatureUmlColor)
        : renderer(ownedRenderer)
    {
        ownedRenderer.options = everyColourDisplay();
        device.featuresNegotiated(features);
    }

    Guest(ColourRenderer& display, std::uint64_t features)
        : renderer(display)
    {
        device.featuresNegotiated(features);
    }

    [[nodiscard]] GpuResponse send(const std::vector<std::uint8_t>& request)
    {
        return responseOf(device.process(request, false));
    }

    [[nodiscard]] GpuResponse describe(
        const virtio_gpu_uml_set_scanout_description& wire)
    {
        return send(descriptionCommand(wire));
    }

    /* A 2D resource shown on the scanout, which flushes then present. */
    void showResource()
    {
        protocol::GpuResourceCreate2d create {};
        create.resourceId = scanoutResourceId;
        create.format = static_cast<std::uint32_t>(protocol::GpuFormat::b8g8r8a8Unorm);
        create.width = frameSize;
        create.height = frameSize;
        require(send(command(protocol::GpuCommand::resourceCreate2d, create)) ==
                GpuResponse::okNoData,
            "the resource was not created");
        scanout(scanoutResourceId);
    }

    void scanout(std::uint32_t resourceId)
    {
        protocol::GpuSetScanout set {};
        set.rectangle = {0, 0, frameSize, frameSize};
        set.scanoutId = 0;
        set.resourceId = resourceId;
        require(send(command(protocol::GpuCommand::setScanout, set)) ==
                GpuResponse::okNoData,
            "the scanout was not set");
    }

    /* A blob shown on the scanout: from the memory of the blob, unless the
     * display takes the texture the renderer made for it. */
    void showBlob()
    {
        protocol::GpuContextCreate context {};
        context.header.contextId = 1;
        require(send(command(protocol::GpuCommand::contextCreate, context)) ==
                GpuResponse::okNoData,
            "the context was not created");
        protocol::GpuResourceCreateBlob create {};
        create.header.contextId = 1;
        create.resourceId = scanoutResourceId;
        create.memory = protocol::blobMemoryHost3d;
        create.size = std::uint64_t {frameSize} * frameSize * 4U;
        require(send(command(protocol::GpuCommand::resourceCreateBlob, create)) ==
                GpuResponse::okNoData,
            "the blob was not created");
        protocol::GpuSetScanoutBlob set {};
        set.rectangle = {0, 0, frameSize, frameSize};
        set.scanoutId = 0;
        set.resourceId = scanoutResourceId;
        set.width = frameSize;
        set.height = frameSize;
        set.format =
            static_cast<std::uint32_t>(protocol::GpuFormat::b8g8r8a8Unorm);
        set.strides[0] = frameSize * 4U;
        require(send(command(protocol::GpuCommand::setScanoutBlob, set)) ==
                GpuResponse::okNoData,
            "the blob was not made the scanout");
    }

    [[nodiscard]] GpuResponse flushResponse(
        std::uint32_t resourceId = scanoutResourceId)
    {
        protocol::GpuResourceFlush flushed {};
        flushed.rectangle = {0, 0, frameSize, frameSize};
        flushed.resourceId = resourceId;
        return send(command(protocol::GpuCommand::resourceFlush, flushed));
    }

    void flush(std::uint32_t resourceId = scanoutResourceId)
    {
        require(flushResponse(resourceId) == GpuResponse::okNoData,
            "the flush was refused");
    }

    /* A Virgl resource shown on the scanout, which the renderer reads back
     * to present unless the test lets it present directly. */
    void showVirglResource()
    {
        protocol::GpuResourceCreate3d create {};
        create.resourceId = scanoutResourceId;
        create.target = 2;
        create.format =
            static_cast<std::uint32_t>(protocol::GpuFormat::b8g8r8a8Unorm);
        create.bind = 0x2 | 0x4000;
        create.width = frameSize;
        create.height = frameSize;
        create.depth = 1;
        create.arraySize = 1;
        require(send(command(protocol::GpuCommand::resourceCreate3d, create)) ==
                GpuResponse::okNoData,
            "the 3D resource was not created");
        scanout(scanoutResourceId);
    }

    [[nodiscard]] const FrameDescription& lastFrame() const
    {
        require(!renderer.frames.empty(), "no frame was presented");
        const auto& frame = renderer.frames.back();
        return frame.direct ? frame.carried : frame.held;
    }
};

FrameDescription srgb() { return {}; }

[[nodiscard]] bool contains(const std::string& line, const std::string& text)
{
    return line.find(text) != std::string::npos;
}

void noDescriptionIsSrgbSdr()
{
    Guest guest;
    guest.showResource();
    guest.flush();
    guest.flush();
    require(guest.renderer.frames.size() == 2, "the flushes were not presented");
    for (const auto& frame : guest.renderer.frames) {
        require(frame.held == srgb() && !frame.held.hdr(),
            "a frame with no description was not sRGB SDR");
    }
    require(guest.renderer.lines.empty(), "a guest that never described logged");
    /* A guest without the extension has nothing to describe with. */
    Guest plain {0};
    plain.showResource();
    require(plain.describe(withMetadata(colorimetryDisplayP3, eotfPq)) ==
            GpuResponse::errorUnspecified,
        "a driver without the extension described its frames");
    plain.flush();
    require(plain.lastFrame() == srgb() && plain.renderer.lines.empty(),
        "a refused description changed the frames");
    /* The 10-bit feature alone is not the colour extension. */
    Guest tenBit {protocol::virtioGpuFeatureUmlScanout10Bit};
    require(tenBit.describe(wireDescription(colorimetryDisplayP3)) ==
            GpuResponse::errorUnspecified,
        "the 10-bit feature alone allowed a description");
}

void everyColorimetryValueIsKept()
{
    Guest guest;
    guest.showResource();
    /* The ones the EDID of the display lists (edid_colour.hpp); the rest are
     * refused, which aDescriptionTheDisplayDidNotAdvertiseIsRefused tries. */
    for (const std::uint32_t value : {0U, colorimetryBt2020Rgb,
             colorimetryBt2020Ycc, colorimetryDisplayP3}) {
        require(guest.describe(wireDescription(value)) == GpuResponse::okNoData,
            "a colorimetry value was refused");
        guest.flush();
        const auto& frame = guest.lastFrame();
        require(frame.colorimetry == value && !frame.hasMetadata,
            "a frame does not carry the colorimetry described");
        require(guest.device.frameDescription().colorimetry == value,
            "the device does not keep the colorimetry");
    }
    /* Past the last the kernel defines: refused, the last one stays. */
    require(guest.describe(wireDescription(16)) ==
            GpuResponse::errorInvalidParameter,
        "an unknown colorimetry was accepted");
    guest.flush();
    require(guest.lastFrame().colorimetry == colorimetryDisplayP3,
        "a refused colorimetry changed the frames");
}

void metadataIsPresentAbsentOrSdr()
{
    Guest guest;
    guest.showResource();

    /* Metadata with PQ: every field arrives, and the frame is HDR. */
    require(guest.describe(withMetadata(colorimetryBt2020Rgb, eotfPq)) ==
            GpuResponse::okNoData,
        "metadata was refused");
    guest.flush();
    auto frame = guest.lastFrame();
    require(frame.colorimetry == colorimetryBt2020Rgb && frame.hasMetadata &&
            frame.eotf == eotfPq && frame.hdr(),
        "the PQ description is not HDR");
    require(frame.displayPrimaries[0][0] == 34000 &&
            frame.displayPrimaries[0][1] == 16000 &&
            frame.displayPrimaries[1][0] == 13250 &&
            frame.displayPrimaries[1][1] == 34500 &&
            frame.displayPrimaries[2][0] == 7500 &&
            frame.displayPrimaries[2][1] == 3000 &&
            frame.whitePoint[0] == 15635 && frame.whitePoint[1] == 16450,
        "the primaries or the white point were not kept");
    require(frame.maxDisplayMasteringLuminance == 1000 &&
            frame.minDisplayMasteringLuminance == 50 && frame.maxCll == 800 &&
            frame.maxFall == 400,
        "the luminances were not kept");

    /* HLG. */
    require(guest.describe(withMetadata(colorimetryBt2020Ycc, eotfHlg)) ==
            GpuResponse::okNoData,
        "an HLG description was refused");
    guest.flush();
    require(guest.lastFrame().eotf == eotfHlg && guest.lastFrame().hdr() &&
            guest.lastFrame().colorimetry == colorimetryBt2020Ycc,
        "the HLG description is not HLG");

    /* Metadata that says traditional SDR gamma: present, and not HDR. */
    require(guest.describe(withMetadata(colorimetryDisplayP3, 0)) ==
            GpuResponse::okNoData,
        "SDR metadata was refused");
    guest.flush();
    frame = guest.lastFrame();
    require(frame.hasMetadata && frame.eotf == 0 && !frame.hdr() &&
            frame.colorimetry == colorimetryDisplayP3,
        "metadata with the SDR EOTF is HDR");
    /* Traditional gamma HDR is an EOTF of the wire, which no EDID block of
     * this display lists: refused, and the SDR metadata stays. */
    require(guest.describe(withMetadata(colorimetryDisplayP3, 1)) ==
            GpuResponse::errorInvalidParameter,
        "EOTF 1 was accepted");
    guest.flush();
    require(guest.lastFrame().eotf == 0 && !guest.lastFrame().hdr() &&
            guest.lastFrame().hasMetadata,
        "a refused EOTF changed the frames");

    /* No metadata: the committed blob is gone, whatever the colorimetry. */
    require(guest.describe(wireDescription(colorimetryDisplayP3)) ==
            GpuResponse::okNoData,
        "a description without metadata was refused");
    guest.flush();
    frame = guest.lastFrame();
    require(!frame.hasMetadata && frame.eotf == 0 && !frame.hdr() &&
            frame.maxCll == 0 && frame.displayPrimaries[0][0] == 0 &&
            frame.colorimetry == colorimetryDisplayP3,
        "a description without metadata kept the last one's");
    /* A fifth EOTF does not exist. */
    require(guest.describe(withMetadata(colorimetryDisplayP3, 4)) ==
            GpuResponse::errorInvalidParameter,
        "EOTF 4 was accepted");
    guest.flush();
    require(!guest.lastFrame().hasMetadata,
        "a refused EOTF changed the frames");
}

void aDescriptionAppliesFromTheNextFlush()
{
    Guest guest;
    guest.showResource();
    /* flush 1: nothing described; then P3; flush 2 and 3; then HDR; flush 4;
     * then back to sRGB; flush 5. A description never reaches a flush that
     * came before it in the queue. */
    guest.flush();
    require(guest.describe(wireDescription(colorimetryDisplayP3)) ==
            GpuResponse::okNoData,
        "the P3 description was refused");
    guest.flush();
    guest.flush();
    require(guest.describe(withMetadata(colorimetryBt2020Rgb, eotfPq)) ==
            GpuResponse::okNoData,
        "the HDR description was refused");
    guest.flush();
    require(guest.describe(wireDescription(0)) == GpuResponse::okNoData,
        "the sRGB description was refused");
    guest.flush();
    const auto& frames = guest.renderer.frames;
    require(frames.size() == 5, "five flushes were not five frames");
    require(frames[0].held == srgb(), "flush 1 saw a later description");
    require(frames[1].held.colorimetry == colorimetryDisplayP3 &&
            !frames[1].held.hasMetadata,
        "flush 2 does not have the P3 description");
    require(frames[2].held == frames[1].held,
        "flush 3 does not keep the P3 description");
    require(frames[3].held.colorimetry == colorimetryBt2020Rgb &&
            frames[3].held.eotf == eotfPq,
        "flush 4 does not have the HDR description");
    require(frames[4].held == srgb(), "flush 5 does not have sRGB again");
    /* Described again unchanged: not logged again. */
    const auto logged = guest.renderer.lines.size();
    require(guest.describe(wireDescription(0)) == GpuResponse::okNoData,
        "a repeat was refused");
    require(guest.renderer.lines.size() == logged,
        "an unchanged description was logged again");
}

void everyChangeIsLoggedOnceWithItsFlush()
{
    Guest guest;
    guest.showResource();
    guest.flush();
    guest.flush();
    require(guest.describe(wireDescription(colorimetryDisplayP3)) ==
            GpuResponse::okNoData,
        "the description was refused");
    guest.flush();
    require(guest.describe(withMetadata(colorimetryBt2020Rgb, eotfPq)) ==
            GpuResponse::okNoData,
        "the HDR description was refused");
    const auto& lines = guest.renderer.lines;
    require(lines.size() == 2, "each change is logged once");
    /* Two flushes have come: the description applies from the third. */
    require(contains(lines[0], "from flush 3") &&
            contains(lines[0], "colorimetry=11") &&
            contains(lines[0], "metadata=none"),
        "the first line does not say what changed and from which flush");
    require(contains(lines[1], "from flush 4") &&
            contains(lines[1], "colorimetry=9") && contains(lines[1], "eotf=2") &&
            contains(lines[1], "max_luminance=1000") &&
            contains(lines[1], "min_luminance=50") &&
            contains(lines[1], "max_cll=800") && contains(lines[1], "max_fall=400"),
        "the second line does not say what changed and from which flush");
    /* The count of flushes runs on across the guest's reset. */
    guest.device.reset();
    require(guest.device.scanoutFlushCount() == 3,
        "the flush count did not survive the reset");
}

/* A log shows a driver sends descriptions at all by its first one, even
 * when that is what the device already holds. */
void theFirstDescriptionIsLoggedEvenWhenItIsSrgb()
{
    Guest guest;
    guest.showResource();
    guest.flush();
    require(guest.describe(wireDescription(0)) == GpuResponse::okNoData,
        "the sRGB description was refused");
    const auto& lines = guest.renderer.lines;
    require(lines.size() == 1 && contains(lines[0], "from flush 2") &&
            contains(lines[0], "first since reset") &&
            contains(lines[0], "colorimetry=0") &&
            contains(lines[0], "metadata=none"),
        "the first description was not logged with its flush");
    require(guest.renderer.frames.size() == 1,
        "a description presented a frame");
    require(guest.describe(wireDescription(0)) == GpuResponse::okNoData &&
            lines.size() == 1,
        "the second description was logged");

    /* Each return to nothing described makes the next one the first. */
    for (const int how : {0, 1, 2}) {
        const auto before = lines.size();
        if (how == 0)
            guest.device.reset();
        else if (how == 1)
            guest.device.controlQueueResumed();
        else
            guest.device.featuresNegotiated(protocol::virtioGpuFeatureUmlColor);
        require(lines.size() == before,
            "a return to sRGB that changes nothing was logged");
        require(guest.describe(wireDescription(0)) == GpuResponse::okNoData &&
                lines.size() == before + 1 &&
                contains(lines.back(), "first since reset"),
            "the first description after a return was not logged");
        require(guest.describe(wireDescription(0)) == GpuResponse::okNoData &&
                lines.size() == before + 1,
            "the second description after a return was logged");
    }
}

void resetAndRenegotiationReturnToSrgb()
{
    for (const bool negotiate : {false, true}) {
        Guest guest;
        guest.showResource();
        require(guest.describe(withMetadata(colorimetryBt2020Rgb, eotfPq)) ==
                GpuResponse::okNoData,
            "the HDR description was refused");
        guest.flush();
        require(guest.lastFrame().hdr(), "the description did not apply");
        /* A second SET_FEATURES that keeps the extension is a new start. */
        if (negotiate)
            guest.device.featuresNegotiated(protocol::virtioGpuFeatureUmlColor);
        else
            guest.device.reset();
        require(guest.device.frameDescription() == srgb(),
            "the device kept the description");
        require(contains(guest.renderer.lines.back(),
                    negotiate ? "features negotiated" : "reset"),
            "the return to sRGB was not logged with its cause");
        if (!negotiate)
            guest.showResource();
        guest.flush();
        require(guest.lastFrame() == srgb(),
            "a frame after the return was not sRGB SDR");
        require(guest.renderer.held() == srgb(),
            "the display does not hold sRGB SDR after the flush after the return");
        /* Until the next description. */
        require(guest.describe(wireDescription(colorimetryDisplayP3)) ==
                GpuResponse::okNoData,
            "a description after the return was refused");
        guest.flush();
        require(guest.lastFrame().colorimetry == colorimetryDisplayP3,
            "a description after the return did not apply");
    }

    /* A return that finds sRGB says nothing. */
    Guest quiet;
    quiet.device.controlQueueResumed();
    quiet.device.featuresNegotiated(protocol::virtioGpuFeatureUmlColor);
    require(quiet.renderer.lines.empty(),
        "a return without a description logged");

    /* The connection's end: the description is the guest's. */
    Guest ended;
    ended.showResource();
    require(ended.describe(wireDescription(colorimetryDisplayP3)) ==
            GpuResponse::okNoData,
        "the description was refused");
    ended.device.featuresNegotiated(0);
    require(ended.device.frameDescription() == srgb(),
        "the connection's end kept the description");
    require(ended.describe(wireDescription(colorimetryDisplayP3)) ==
            GpuResponse::errorUnspecified,
        "a description came through without the extension");
}

/* A resume keeps what the guest described: a flush kept across the suspend
 * (behind a fence, or a closed gate) is presented under the description it was
 * made under, and the next description is said as the first of the resume.
 * Mutant: the resume returns to sRGB SDR. */
void aSuspendKeepsTheDescriptionAKeptFlushWasMadeUnder()
{
    Guest guest;
    guest.showResource();
    require(guest.describe(withMetadata(colorimetryBt2020Rgb, eotfPq)) ==
            GpuResponse::okNoData,
        "the HDR description was refused");
    /* The flush of the same commit is still in the ring when the guest
     * sleeps. */
    guest.device.controlQueueResumed();
    require(guest.device.frameDescription().hdr(),
        "the resume did not keep the description");
    guest.flush();
    require(guest.lastFrame().hdr() &&
            guest.lastFrame().colorimetry == colorimetryBt2020Rgb,
        "a flush kept across the suspend was presented as sRGB SDR");
    /* The first description of the resume is said even when it is the one in
     * force. */
    const auto before = guest.renderer.lines.size();
    require(guest.describe(withMetadata(colorimetryBt2020Rgb, eotfPq)) ==
                GpuResponse::okNoData &&
            guest.renderer.lines.size() == before + 1 &&
            contains(guest.renderer.lines.back(), "first since reset"),
        "the first description after the resume was not said");
    require(guest.describe(withMetadata(colorimetryBt2020Rgb, eotfPq)) ==
                GpuResponse::okNoData &&
            guest.renderer.lines.size() == before + 1,
        "the second description after the resume was said");
    /* And the guest's own description after the wake applies as any. */
    require(guest.describe(wireDescription(0)) == GpuResponse::okNoData,
        "the description after the wake was refused");
    guest.flush();
    require(guest.lastFrame() == srgb(),
        "the description after the wake did not apply");
}

/* The display holds the description of the frame it was handed. A description
 * for the next frame, which arrives before that frame's flush, does not change
 * it, and neither does one that no flush follows.
 * Mutant: a description command presents the frame again under the new
 * description. */
void theDisplayHoldsTheDescriptionOfItsFrameUntilTheNextFlush()
{
    Guest guest;
    guest.showResource();
    require(guest.describe(wireDescription(colorimetryDisplayP3)) ==
            GpuResponse::okNoData,
        "the P3 description was refused");
    guest.flush();
    require(guest.renderer.held().colorimetry == colorimetryDisplayP3,
        "the display does not hold the description of its frame");
    /* The commit of the next frame describes it as sRGB before it flushes. */
    require(guest.describe(wireDescription(0)) == GpuResponse::okNoData,
        "the sRGB description was refused");
    require(guest.renderer.held().colorimetry == colorimetryDisplayP3 &&
            guest.renderer.frames.size() == 1,
        "the display holds the description of a frame it was not handed");
    require(guest.device.frameDescription() == srgb(),
        "the device does not keep the description for the next flush");
    guest.flush();
    require(guest.renderer.held() == srgb() && guest.renderer.frames.size() == 2,
        "the next flush did not hand the display its description");
    require(guest.renderer.frames.size() == 2 &&
            guest.renderer.frames[0].held.colorimetry == colorimetryDisplayP3 &&
            guest.renderer.frames[1].held == srgb(),
        "a frame was presented under another frame's description");
    /* A description that no flush follows never reaches the display. */
    require(guest.describe(withMetadata(colorimetryBt2020Rgb, eotfPq)) ==
            GpuResponse::okNoData,
        "the HDR description was refused");
    require(guest.renderer.held() == srgb() && guest.renderer.frames.size() == 2,
        "a description with no flush reached the display");
}

/* A frame the renderer reads back reaches the display with its description,
 * in the one call that publishes its pixels: while the readback is in flight,
 * and when it fails, the display holds the frame before it with that frame's
 * description, never the next frame's.
 * Mutant: the display is handed the description before the readback. */
void aReadbackKeepsTheDisplaysFrameAndItsDescriptionTogether()
{
    Guest guest;
    guest.showVirglResource();
    guest.renderer.readbackResult = 0;
    require(guest.describe(wireDescription(colorimetryDisplayP3)) ==
            GpuResponse::okNoData,
        "the P3 description was refused");
    guest.flush();
    require(guest.renderer.frames.size() == 1 &&
            guest.renderer.held().colorimetry == colorimetryDisplayP3,
        "the readback frame was not shown with its description");

    /* The next frame is described sRGB, and its readback is in flight. */
    require(guest.describe(wireDescription(0)) == GpuResponse::okNoData,
        "the sRGB description was refused");
    bool inFlight = false;
    std::size_t framesInFlight = 0;
    FrameDescription heldInFlight;
    guest.renderer.duringReadback = [&] {
        inFlight = true;
        framesInFlight = guest.renderer.frames.size();
        heldInFlight = guest.renderer.held();
    };
    guest.flush();
    require(inFlight, "the flush did not read the resource back");
    require(framesInFlight == 1 &&
            heldInFlight.colorimetry == colorimetryDisplayP3,
        "the display held a frame under the next frame's description while "
        "its readback was in flight");
    require(guest.renderer.frames.size() == 2 && guest.renderer.held() == srgb(),
        "the second frame did not arrive with its description");

    /* An HDR frame whose readback fails is not shown, and the display keeps
     * the frame before it with its description. */
    guest.renderer.duringReadback = nullptr;
    require(guest.describe(withMetadata(colorimetryBt2020Rgb, eotfPq)) ==
            GpuResponse::okNoData,
        "the HDR description was refused");
    guest.renderer.readbackResult = -1;
    require(guest.flushResponse() == GpuResponse::errorUnspecified,
        "a failed readback was answered as a success");
    require(guest.renderer.frames.size() == 2 && guest.renderer.held() == srgb(),
        "a failed readback changed what the display holds");
    require(guest.device.frameDescription().hdr(),
        "the device lost the description of the frame that failed");
    /* The next readback that succeeds shows that frame's description. */
    guest.renderer.readbackResult = 0;
    guest.flush();
    require(guest.renderer.frames.size() == 3 && guest.renderer.held().hdr(),
        "the frame after the failure did not arrive with its description");
    /* Before it reads a frame the device asks the display whether it wants
     * the frame whole, with that frame's own description, so that a change
     * of colour is read whole at once and not on the frame after. */
    require(guest.renderer.frames[0].asked.colorimetry == colorimetryDisplayP3 &&
            guest.renderer.frames[1].asked == srgb() &&
            guest.renderer.frames[2].asked.hdr(),
        "a readback asked the display about another frame's description "
        "than its own");
}

/* A blob scanout is published under its frame's description by whichever of
 * its two ways shows it: as the texture the display takes, and, when the
 * display refuses the texture, from the blob's memory.
 * Mutant: the frame shown from the blob's memory carries no description. */
void aBlobFrameIsPublishedUnderItsDescription()
{
    Guest guest;
    guest.renderer.blobScanoutTexture = true;
    guest.renderer.blobMemory.assign(
        std::size_t {frameSize} * frameSize * 4U, 0);
    guest.showBlob();
    require(guest.describe(withMetadata(colorimetryBt2020Rgb, eotfPq)) ==
            GpuResponse::okNoData,
        "the HDR description was refused");
    guest.flush();
    require(guest.renderer.frames.size() == 1 &&
            guest.renderer.frames[0].direct &&
            guest.renderer.frames[0].carried.hdr(),
        "a blob texture was not presented under its description");

    /* The display refuses the texture: the frame is the blob's memory. */
    guest.renderer.presentOutcome = PresentOutcome::unsupported;
    require(guest.describe(wireDescription(colorimetryDisplayP3)) ==
            GpuResponse::okNoData,
        "the P3 description was refused");
    guest.flush();
    require(guest.renderer.frames.size() == 2 &&
            !guest.renderer.frames[1].direct &&
            guest.renderer.held().colorimetry == colorimetryDisplayP3 &&
            !guest.renderer.held().hdr(),
        "a frame shown from a blob's memory did not carry its description");
}

/* A flush whose texture was not ready keeps the description it was flushed
 * under: the poll that finds the picture ready shows it under that one, and
 * so does the readback that follows when the display no longer takes the
 * texture, whatever the guest described in between.
 * Mutant: a held flush is shown under the description in force when it is
 * shown. */
void aHeldFlushKeepsItsDescription()
{
    Guest guest;
    guest.renderer.directPresentation = true;
    guest.showVirglResource();
    require(guest.describe(wireDescription(colorimetryDisplayP3)) ==
            GpuResponse::okNoData,
        "the P3 description was refused");
    guest.renderer.textureBusy = true;
    guest.flush();
    require(guest.renderer.frames.empty() && guest.device.hasPendingScanout(),
        "a flush of a texture that was not ready was shown");
    require(guest.describe(withMetadata(colorimetryBt2020Rgb, eotfPq)) ==
            GpuResponse::okNoData,
        "the HDR description was refused");
    guest.renderer.textureBusy = false;
    guest.device.pollPendingScanout();
    require(guest.renderer.frames.size() == 1 &&
            guest.renderer.frames[0].direct &&
            guest.renderer.frames[0].carried.colorimetry == colorimetryDisplayP3 &&
            !guest.renderer.frames[0].carried.hdr(),
        "a held flush was shown under a description that came after it");

    /* The same flush, and the display no longer takes the texture: the frame
     * is read back. */
    guest.renderer.textureBusy = true;
    guest.flush();
    require(guest.device.hasPendingScanout(),
        "a flush of a texture that was not ready was not held");
    require(guest.describe(wireDescription(colorimetryDisplayP3)) ==
            GpuResponse::okNoData,
        "the second P3 description was refused");
    guest.renderer.textureBusy = false;
    guest.renderer.directPresentation = false;
    guest.renderer.readbackResult = 0;
    guest.device.pollPendingScanout();
    require(guest.renderer.frames.size() == 2 &&
            !guest.renderer.frames[1].direct &&
            guest.renderer.held().hdr(),
        "a held flush that was read back lost its description");
}

/* The display outlives the device: the device that borrows it from a guest
 * that left it in an HDR description presents its own frames with their own
 * description from its first, whether its driver described, negotiated the
 * extension or has not got it at all.
 * Mutant: a device does not hand the display a description it believes the
 * display already holds. */
void aDeviceOnTheDisplayOfAnEarlierGuestStartsFromItsOwnDescription()
{
    for (const bool virgl : {false, true}) {
        for (const auto features :
            {protocol::virtioGpuFeatureUmlColor, std::uint64_t {0}}) {
            Guest first;
            if (virgl) {
                first.showVirglResource();
                first.renderer.readbackResult = 0;
            } else {
                first.showResource();
            }
            require(first.describe(withMetadata(colorimetryBt2020Rgb, eotfPq)) ==
                    GpuResponse::okNoData,
                "the HDR description was refused");
            first.flush();
            require(first.renderer.held().hdr(),
                "the first guest's HDR frame was not shown");

            /* That guest is gone, and the next one describes nothing. */
            Guest second {first.renderer, features};
            if (virgl)
                second.showVirglResource();
            else
                second.showResource();
            second.flush();
            require(first.renderer.frames.size() == 2,
                "the second guest's frame was not presented");
            require(first.renderer.held() == srgb(),
                "the display kept the earlier guest's description for a frame "
                "of a guest that described nothing");
            /* And what it then describes is its own. */
            if (features != 0) {
                require(second.describe(wireDescription(colorimetryDisplayP3)) ==
                        GpuResponse::okNoData,
                    "the second guest's description was refused");
                second.flush();
                require(first.renderer.held().colorimetry == colorimetryDisplayP3,
                    "the second guest's description did not reach the display");
            }
        }
    }
}

/* A guest that alternates two descriptions without flushing between them does
 * not write a line for each, and what it described last still applies. */
void alternatingDescriptionsAreLoggedBounded()
{
    Guest guest;
    guest.showResource();
    for (int round = 0; round < 500; ++round) {
        require(guest.describe(wireDescription(round % 2 == 0 ? 9 : 10)) ==
                GpuResponse::okNoData,
            "a description was refused");
    }
    const auto& lines = guest.renderer.lines;
    require(lines.size() <= 32 + 10 && lines.size() >= 32,
        "the log of alternating descriptions is not bounded: " +
            std::to_string(lines.size()));
    require(contains(lines.back(), "change 256"),
        "the last logged change does not say how many have come");
    guest.flush();
    require(guest.lastFrame().colorimetry == 10,
        "a suppressed log line lost the description");
    /* A reset starts the count again. */
    guest.device.reset();
    const auto before = lines.size();
    guest.showResource();
    require(guest.describe(wireDescription(9)) == GpuResponse::okNoData &&
            lines.size() == before + 1,
        "the log stayed quiet after a reset");
}

/* A flush of resource 0, which is no scanout, counts as nothing. */
void aFlushOfNoScanoutIsNotCounted()
{
    Guest guest;
    protocol::GpuResourceFlush flushed {};
    flushed.rectangle = {0, 0, frameSize, frameSize};
    flushed.resourceId = 0;
    require(guest.send(command(protocol::GpuCommand::resourceFlush, flushed)) ==
            GpuResponse::errorInvalidResource,
        "a flush of no resource was not refused");
    require(guest.device.scanoutFlushCount() == 0,
        "a flush of no scanout was counted");
    guest.showResource();
    guest.flush();
    require(guest.device.scanoutFlushCount() == 1, "a flush was not counted");
}

/* A second SET_FEATURES that keeps the extension starts it over: the
 * description goes, the EDID is judged and reported again, and a private
 * format the driver gave up is no scanout.
 * Mutants: the description survives; the EDID line is said once for the
 * device's life; a 10-bit scanout outlives its feature. */
void aSecondNegotiationStartsTheExtensionOver()
{
    const DisplayColourOptions hdr {
        .capability = {.wide = true,
            .hdr = true,
            .luminanceCode = 115,
            .transfer = HdrTransfer::both}};
    Guest plain {0};
    plain.renderer.options = hdr;
    auto readEdid = [&] {
        protocol::GpuGetEdid request {};
        request.header.type =
            static_cast<std::uint32_t>(protocol::GpuCommand::getEdid);
        std::vector<std::uint8_t> bytes(sizeof(request));
        std::memcpy(bytes.data(), &request, sizeof(request));
        (void)plain.device.process(bytes, false);
    };
    auto notOffered = [&] {
        std::size_t count = 0;
        for (const auto& line : plain.renderer.lines) {
            if (contains(line, "did not negotiate"))
                ++count;
        }
        return count;
    };
    readEdid();
    readEdid();
    require(notOffered() == 1, "the EDID line was not said once");
    plain.device.featuresNegotiated(0);
    readEdid();
    require(notOffered() == 2, "the EDID line was not said again after a negotiation");

    /* A 10-bit scanout whose feature the driver then gives up. */
    Guest guest {protocol::virtioGpuFeatureUmlColor |
        protocol::virtioGpuFeatureUmlScanout10Bit};
    protocol::GpuResourceCreate2d create {};
    create.resourceId = scanoutResourceId;
    create.format = protocol::gpuFormatUmlR10G10B10X2;
    create.width = frameSize;
    create.height = frameSize;
    require(guest.send(command(protocol::GpuCommand::resourceCreate2d, create)) ==
            GpuResponse::okNoData,
        "the 10-bit resource was not created");
    guest.scanout(scanoutResourceId);
    guest.flush();
    require(guest.renderer.frames.size() == 1, "the 10-bit frame was not presented");
    guest.device.featuresNegotiated(protocol::virtioGpuFeatureUmlColor);
    guest.flush();
    require(guest.renderer.frames.size() == 1,
        "a 10-bit scanout outlived the feature");
    protocol::GpuSetScanout set {};
    set.rectangle = {0, 0, frameSize, frameSize};
    set.scanoutId = 0;
    set.resourceId = scanoutResourceId;
    require(guest.send(command(protocol::GpuCommand::setScanout, set)) ==
            GpuResponse::errorInvalidParameter,
        "a 10-bit resource became a scanout without its feature");
    /* An ordinary scanout survives a negotiation that keeps its formats. */
    Guest ordinary;
    ordinary.showResource();
    ordinary.device.featuresNegotiated(protocol::virtioGpuFeatureUmlColor);
    ordinary.flush();
    require(ordinary.renderer.frames.size() == 1,
        "a negotiation dropped an ordinary scanout");
}

/* A held gate that spools a 3D create does not answer it before the format is
 * judged: a private format the driver did not negotiate waits for the command
 * to run, which refuses it, and the answer is not OK.
 * Mutant: the spooling admission does not look at the format. */
void aHeldGateDoesNotSpoolAPrivateFormatTheDriverLacks()
{
    constexpr std::size_t room = sizeof(protocol::GpuControlHeader);
    constexpr std::uint32_t formats[] {
        protocol::gpuFormatUmlR10G10B10X2, protocol::gpuFormatUmlR10G10B10A2,
        static_cast<std::uint32_t>(protocol::GpuFormat::b8g8r8a8Unorm)};
    for (const bool negotiated : {false, true}) {
        for (const auto format : formats) {
            Guest guest {protocol::virtioGpuFeatureUmlColor |
                (negotiated ? protocol::virtioGpuFeatureUmlScanout10Bit : 0U)};
            protocol::GpuContextCreate context {};
            context.header.contextId = 1;
            require(guest.send(command(
                        protocol::GpuCommand::contextCreate, context)) ==
                    GpuResponse::okNoData,
                "the context was not created");
            protocol::GpuResourceCreate3d create {};
            create.header.contextId = 1;
            create.resourceId = 4;
            create.target = 2;
            create.format = format;
            create.bind = 0x2 | 0x4000;
            create.width = 8;
            create.height = 8;
            create.depth = 1;
            create.arraySize = 1;
            const auto request =
                command(protocol::GpuCommand::resourceCreate3d, create);
            const bool privateFormat = format != static_cast<std::uint32_t>(
                protocol::GpuFormat::b8g8r8a8Unorm);
            const auto held = guest.device.processHeld(
                request, false, false, room);
            require(held.answered == (negotiated || !privateFormat),
                "a held gate decided a 3D create's format wrongly");
            if (held.answered) {
                require(guest.device.hasSpooledWork(),
                    "an answered create was not kept");
                continue;
            }
            /* Run in order, the command is refused, and nothing was kept. */
            require(!guest.device.hasSpooledWork(),
                "a refused create was kept");
            require(guest.send(request) == GpuResponse::errorInvalidParameter,
                "the create was not refused when it ran");
        }
    }
}

void aDirectFrameCarriesItsDescription()
{
    Guest guest;
    guest.renderer.directPresentation = true;
    protocol::GpuResourceCreate3d create {};
    create.resourceId = scanoutResourceId;
    create.target = 2;
    create.format = static_cast<std::uint32_t>(protocol::GpuFormat::b8g8r8a8Unorm);
    create.bind = 0x2 | 0x4000;
    create.width = frameSize;
    create.height = frameSize;
    create.depth = 1;
    create.arraySize = 1;
    require(guest.send(command(protocol::GpuCommand::resourceCreate3d, create)) ==
            GpuResponse::okNoData,
        "the 3D resource was not created");
    guest.scanout(scanoutResourceId);
    guest.flush();
    require(guest.renderer.frames.size() == 1 &&
            guest.renderer.frames[0].direct &&
            guest.renderer.frames[0].carried == srgb(),
        "a direct frame with no description is not sRGB SDR");
    require(guest.describe(withMetadata(colorimetryBt2020Rgb, eotfPq)) ==
            GpuResponse::okNoData,
        "the HDR description was refused");
    guest.flush();
    require(guest.renderer.frames.size() == 2 &&
            guest.renderer.frames[1].direct &&
            guest.renderer.frames[1].carried.hdr() &&
            guest.renderer.frames[1].carried.colorimetry == colorimetryBt2020Rgb,
        "a direct frame does not carry the description");
    require(guest.renderer.frames[0].carried == srgb(),
        "the earlier frame's description changed");
    /* A display that keeps what it was handed holds it with the texture. */
    require(guest.renderer.held().hdr(),
        "the display does not hold the direct frame's description");
}

void aBodyTheDeviceDoesNotKnowIsRefused()
{
    Guest guest;
    guest.showResource();
    require(guest.describe(withMetadata(colorimetryDisplayP3, eotfPq)) ==
            GpuResponse::okNoData,
        "the description was refused");
    guest.flush();
    const auto held = guest.lastFrame();
    const auto logged = guest.renderer.lines.size();

    auto expectRefused = [&](const char* what, GpuResponse expected,
                             const std::vector<std::uint8_t>& request) {
        require(guest.send(request) == expected, what);
        guest.flush();
        require(guest.lastFrame() == held && guest.device.frameDescription() == held,
            what);
        require(guest.renderer.lines.size() == logged &&
                guest.renderer.held() == held,
            what);
    };

    const auto good = descriptionCommand(wireDescription(colorimetryBt2020Rgb));
    /* A body that is not 96 bytes. */
    auto shortBody = good;
    shortBody.pop_back();
    expectRefused("a short body", GpuResponse::errorInvalidParameter, shortBody);
    auto longBody = good;
    longBody.push_back(0);
    expectRefused("a long body", GpuResponse::errorInvalidParameter, longBody);
    expectRefused("a header alone", GpuResponse::errorInvalidParameter,
        std::vector<std::uint8_t>(good.begin(),
            good.begin() + sizeof(protocol::GpuControlHeader)));

    auto edited = [&](auto edit) {
        auto wire = wireDescription(colorimetryBt2020Rgb);
        edit(wire);
        return descriptionCommand(wire);
    };
    expectRefused("another version", GpuResponse::errorInvalidParameter,
        edited([](auto& wire) { wire.version = 2; }));
    expectRefused("version 0", GpuResponse::errorInvalidParameter,
        edited([](auto& wire) { wire.version = 0; }));
    expectRefused("another scanout", GpuResponse::errorInvalidScanout,
        edited([](auto& wire) { wire.scanout_id = 1; }));
    expectRefused("an unknown flag", GpuResponse::errorInvalidParameter,
        edited([](auto& wire) { wire.flags = 2; }));
    expectRefused("a flag beside the known one", GpuResponse::errorInvalidParameter,
        edited([](auto& wire) {
            wire.flags = VIRTIO_GPU_UML_DESCRIPTION_METADATA_PRESENT | 0x100;
        }));
    expectRefused("a colorimetry past the last", GpuResponse::errorInvalidParameter,
        edited([](auto& wire) { wire.colorimetry = 16; }));
    expectRefused("reserved bytes", GpuResponse::errorInvalidParameter,
        edited([](auto& wire) { wire.reserved[25] = 1; }));
    expectRefused("metadata without its flag", GpuResponse::errorInvalidParameter,
        edited([](auto& wire) { wire.metadata.max_cll = 1; }));
    expectRefused("another metadata type", GpuResponse::errorInvalidParameter,
        edited([](auto& wire) {
            wire.flags = VIRTIO_GPU_UML_DESCRIPTION_METADATA_PRESENT;
            wire.metadata.metadata_type = 1;
        }));
    expectRefused("another static metadata type", GpuResponse::errorInvalidParameter,
        edited([](auto& wire) {
            wire.flags = VIRTIO_GPU_UML_DESCRIPTION_METADATA_PRESENT;
            wire.metadata.static_metadata_type = 1;
        }));
    expectRefused("an unknown EOTF", GpuResponse::errorInvalidParameter,
        edited([](auto& wire) {
            wire.flags = VIRTIO_GPU_UML_DESCRIPTION_METADATA_PRESENT;
            wire.metadata.eotf = 4;
        }));
    /* The one that is whole still applies. */
    require(guest.send(good) == GpuResponse::okNoData,
        "a whole body was refused after the others");
    guest.flush();
    require(guest.lastFrame().colorimetry == colorimetryBt2020Rgb &&
            !guest.lastFrame().hasMetadata,
        "the whole body did not apply");
}

/* A description states a colorimetry and an EOTF the display's EDID lists or
 * it is refused like any body the device does not take, with the description
 * in force kept: the frames after the refusal carry what they carried before
 * it, nothing the display did not advertise reaches the display, and the
 * refusal is said once. Each display below is tried with every colorimetry
 * and every EOTF there is, in order, and the answer is the one the EDID
 * gives.
 * Mutants: a colorimetry or transfer accepted that no block lists (the
 * sRGB display accepting BT.2020; the pq display accepting HLG); a refusal
 * that changes what the frames carry; one log line per refusal; the low
 * headroom HDR display taken for an HDR one. */
void aDescriptionTheDisplayDidNotAdvertiseIsRefused()
{
    struct Display {
        const char* name;
        DisplayColourOptions options;
    };
    DisplayColourOptions pq = everyColourDisplay();
    pq.capability.transfer = HdrTransfer::pq;
    DisplayColourOptions hlg = everyColourDisplay();
    hlg.capability.transfer = HdrTransfer::hlg;
    DisplayColourOptions lowHeadroom = everyColourDisplay();
    lowHeadroom.capability.luminanceCode = 83;
    DisplayColourOptions lowHeadroomAllowed = lowHeadroom;
    lowHeadroomAllowed.test.allowLowHeadroom = true;
    const Display displays[] = {
        {"an sRGB display", DisplayColourOptions {}},
        {"a wide display", wideRunColourOptions()},
        {"an HDR display with PQ", pq},
        {"an HDR display with HLG", hlg},
        {"an HDR display with both", everyColourDisplay()},
        {"an HDR display the product refuses", lowHeadroom},
        {"an HDR display a test allows", lowHeadroomAllowed},
    };
    for (const auto& display : displays) {
        const auto& capability = display.options.capability;
        const bool hdrListed = capability.hdr &&
            (capability.luminanceCode >= minimumHdrLuminanceCode ||
                display.options.test.allowLowHeadroom);
        const bool wideListed = hdrListed || (capability.wide && !capability.hdr);
        const bool pqListed = hdrListed && capability.transfer != HdrTransfer::hlg;
        const bool hlgListed = hdrListed && capability.transfer != HdrTransfer::pq;
        Guest guest;
        guest.renderer.options = display.options;
        guest.showResource();
        guest.flush();
        FrameDescription inForce = guest.lastFrame();
        std::size_t refusals = 0;
        auto refusedLines = [&] {
            std::size_t count = 0;
            for (const auto& line : guest.renderer.lines) {
                if (contains(line, "is not what the display's EDID offers"))
                    ++count;
            }
            return count;
        };
        for (std::uint32_t colorimetry = 0; colorimetry <= 15; ++colorimetry) {
            for (const int eotf : {-1, 0, 1, 2, 3}) {
                const bool colourListed = colorimetry == 0 ||
                    (colorimetry == colorimetryDisplayP3 && wideListed) ||
                    ((colorimetry == colorimetryBt2020Rgb ||
                         colorimetry == colorimetryBt2020Ycc) &&
                        hdrListed);
                const bool eotfListed = eotf <= 0 || (eotf == 2 && pqListed) ||
                    (eotf == 3 && hlgListed);
                const bool listed = colourListed && eotfListed;
                const auto wire = eotf < 0
                    ? wireDescription(colorimetry)
                    : withMetadata(colorimetry, static_cast<std::uint8_t>(eotf));
                const auto answer = guest.describe(wire);
                guest.flush();
                const auto& frame = guest.lastFrame();
                if (listed) {
                    require(answer == GpuResponse::okNoData,
                        display.name);
                    require(frame.colorimetry == colorimetry &&
                            frame.hasMetadata == (eotf >= 0) &&
                            (eotf < 0 || frame.eotf == eotf),
                        display.name);
                    inForce = frame;
                } else {
                    ++refusals;
                    require(answer == GpuResponse::errorInvalidParameter,
                        display.name);
                    require(frame == inForce &&
                            guest.device.frameDescription() == inForce &&
                            guest.renderer.held() == inForce,
                        display.name);
                }
                require(refusedLines() == (refusals == 0 ? 0U : 1U),
                    display.name);
            }
        }
        require(refusals != 0, "the display refused nothing");
        /* The refusal comes again with the renegotiated features: the log
         * says it once for each connection. */
        guest.device.featuresNegotiated(protocol::virtioGpuFeatureUmlColor);
        const auto before = refusedLines();
        require(guest.describe(wireDescription(5)) ==
                GpuResponse::errorInvalidParameter,
            display.name);
        require(refusedLines() == before + 1,
            "a refusal after a renegotiation was not said");
    }
}

void theColourEdidGoesToANegotiatingDriverOnly()
{
    const DisplayColourOptions hdr {
        .capability = {.wide = true,
            .hdr = true,
            .luminanceCode = 115,
            .transfer = HdrTransfer::both}};
    auto edidSize = [](Guest& guest) {
        protocol::GpuGetEdid request {};
        request.header.type =
            static_cast<std::uint32_t>(protocol::GpuCommand::getEdid);
        std::vector<std::uint8_t> bytes(sizeof(request));
        std::memcpy(bytes.data(), &request, sizeof(request));
        const auto reply = guest.device.process(bytes, false);
        require(responseOf(reply) == GpuResponse::okEdid, "no EDID");
        protocol::GpuEdid information {};
        std::memcpy(&information, reply.data(),
            std::min(reply.size(), sizeof(information)));
        return information.size;
    };
    Guest negotiating;
    negotiating.renderer.options = hdr;
    require(edidSize(negotiating) == 256, "a negotiating driver got no blocks");
    Guest plain {0};
    plain.renderer.options = hdr;
    require(edidSize(plain) == 128, "a driver without the extension got blocks");
    Guest tenBitOnly {protocol::virtioGpuFeatureUmlScanout10Bit};
    tenBitOnly.renderer.options = hdr;
    require(edidSize(tenBitOnly) == 128,
        "the 10-bit feature alone got colour blocks");
    /* A display with no capability gives every driver the one EDID. */
    Guest sdr;
    sdr.renderer.options = {};
    require(edidSize(sdr) == 128, "an sRGB display's EDID has blocks");
    /* The driver negotiates again after the connection ended. */
    negotiating.device.featuresNegotiated(0);
    require(edidSize(negotiating) == 128, "the blocks outlived the connection");
    negotiating.device.featuresNegotiated(protocol::virtioGpuFeatureUmlColor);
    require(edidSize(negotiating) == 256, "a driver that negotiated again");
}

void tenBitFormatsAreRefusedUnlessNegotiated()
{
    constexpr std::uint32_t formats[] {
        protocol::gpuFormatUmlR10G10B10X2, protocol::gpuFormatUmlR10G10B10A2};
    for (const auto format : formats) {
        for (const bool negotiated : {false, true}) {
            Guest guest {protocol::virtioGpuFeatureUmlColor |
                (negotiated ? protocol::virtioGpuFeatureUmlScanout10Bit : 0U)};
            const auto expected = negotiated ? GpuResponse::okNoData
                                             : GpuResponse::errorInvalidParameter;
            protocol::GpuResourceCreate2d create2d {};
            create2d.resourceId = 3;
            create2d.format = format;
            create2d.width = 8;
            create2d.height = 8;
            require(guest.send(command(
                        protocol::GpuCommand::resourceCreate2d, create2d)) ==
                    expected,
                "a 10-bit RESOURCE_CREATE_2D was decided wrongly");
            protocol::GpuResourceCreate3d create3d {};
            create3d.resourceId = 4;
            create3d.target = 2;
            create3d.format = format;
            create3d.width = 8;
            create3d.height = 8;
            create3d.depth = 1;
            create3d.arraySize = 1;
            require(guest.send(command(
                        protocol::GpuCommand::resourceCreate3d, create3d)) ==
                    expected,
                "a 10-bit RESOURCE_CREATE_3D was decided wrongly");
            /* A blob scanout: the format is the one thing that differs. */
            protocol::GpuContextCreate context {};
            context.header.contextId = 1;
            require(guest.send(command(
                        protocol::GpuCommand::contextCreate, context)) ==
                    GpuResponse::okNoData,
                "the context was not created");
            protocol::GpuResourceCreateBlob blobCreate {};
            blobCreate.header.contextId = 1;
            blobCreate.resourceId = 9;
            blobCreate.memory = protocol::blobMemoryHost3d;
            blobCreate.size = 4096;
            require(guest.send(command(
                        protocol::GpuCommand::resourceCreateBlob, blobCreate)) ==
                    GpuResponse::okNoData,
                "the blob was not created");
            protocol::GpuSetScanoutBlob blob {};
            blob.rectangle = {0, 0, 8, 8};
            blob.scanoutId = 0;
            blob.resourceId = 9;
            blob.width = 8;
            blob.height = 8;
            blob.format = format;
            blob.strides = {32, 0, 0, 0};
            require(guest.send(command(
                        protocol::GpuCommand::setScanoutBlob, blob)) == expected,
                "a 10-bit SET_SCANOUT_BLOB was decided wrongly");
        }
    }
    /* The 10-bit feature without the colour feature negotiates neither. */
    Guest tenBitOnly {protocol::virtioGpuFeatureUmlScanout10Bit};
    protocol::GpuResourceCreate2d create {};
    create.resourceId = 3;
    create.format = protocol::gpuFormatUmlR10G10B10X2;
    create.width = 8;
    create.height = 8;
    require(tenBitOnly.send(command(
                protocol::GpuCommand::resourceCreate2d, create)) ==
            GpuResponse::errorInvalidParameter,
        "the 10-bit feature without colour allowed a format");
    /* Today's formats stay as they were. */
    Guest ordinary {0};
    create.format = static_cast<std::uint32_t>(protocol::GpuFormat::b8g8r8x8Unorm);
    require(ordinary.send(command(
                protocol::GpuCommand::resourceCreate2d, create)) ==
            GpuResponse::okNoData,
        "an ordinary format was refused");
    /* The device does not name the formats it never converts. */
    create.resourceId = 5;
    create.format = 0x0f03;
    require(ordinary.send(command(
                protocol::GpuCommand::resourceCreate2d, create)) ==
            GpuResponse::errorInvalidParameter,
        "an unknown format was accepted");
}

void theProductOffersNo10BitUnlessATestSaysSo()
{
    Guest product;
    require(!product.device.offersScanout10Bit() &&
            !protocol::productOffersScanout10Bit,
        "the product offers the 10-bit formats");
    Guest test;
    test.renderer.options.test.offerScanout10Bit = true;
    require(test.device.offersScanout10Bit(),
        "the test launcher's offer was not honoured");
}

/* The EDID a driver is given, by the bytes the device states. */
[[nodiscard]] std::vector<std::uint8_t> edidBytes(Guest& guest) {
    protocol::GpuGetEdid request{};
    request.header.type = static_cast<std::uint32_t>(protocol::GpuCommand::getEdid);
    std::vector<std::uint8_t> bytes(sizeof(request));
    std::memcpy(bytes.data(), &request, sizeof(request));
    const auto reply = guest.device.process(bytes, false);
    require(responseOf(reply) == GpuResponse::okEdid, "no EDID");
    protocol::GpuEdid information{};
    std::memcpy(&information, reply.data(), std::min(reply.size(), sizeof(information)));
    require(information.size <= sizeof(information.edid), "a long EDID");
    return {information.edid.begin(), information.edid.begin() + information.size};
}

/* A 3D resource in R10G10B10A2 (the renderer's name for the private A2
 * layout) is a scanout only when the driver negotiated the 10-bit feature,
 * and a renderer's texture of it or a readback of it reaches the display in
 * that layout. An 8-bit resource is presented as it always was.
 * Mutant: a 3D scanout format is not mapped to the private A2 code. */
void aVirglResourceInTenBitsIsAScanoutOnlyWhenNegotiated()
{
    constexpr auto tenBitFormat = protocol::virglFormatR10G10B10A2;
    for (const bool negotiated : {false, true}) {
        Guest guest {protocol::virtioGpuFeatureUmlColor |
            (negotiated ? protocol::virtioGpuFeatureUmlScanout10Bit : 0U)};
        guest.renderer.directPresentation = true;
        guest.renderer.nativeFormat = tenBitFormat;
        protocol::GpuResourceCreate3d create {};
        create.resourceId = scanoutResourceId;
        create.target = 2;
        create.format = tenBitFormat;
        create.bind = 0x2 | 0x4000;
        create.width = frameSize;
        create.height = frameSize;
        create.depth = 1;
        create.arraySize = 1;
        require(guest.send(command(
                    protocol::GpuCommand::resourceCreate3d, create)) ==
                GpuResponse::okNoData,
            "the 10-bit 3D resource was not created");
        protocol::GpuSetScanout set {};
        set.rectangle = {0, 0, frameSize, frameSize};
        set.scanoutId = 0;
        set.resourceId = scanoutResourceId;
        const auto setResponse =
            guest.send(command(protocol::GpuCommand::setScanout, set));
        if (!negotiated) {
            /* Today's answer: the resource is no scanout. */
            require(setResponse == GpuResponse::errorInvalidParameter,
                "a 10-bit 3D resource was a scanout without the feature");
            continue;
        }
        require(setResponse == GpuResponse::okNoData,
            "a 10-bit 3D resource was no scanout with the feature");
        guest.flush();
        require(guest.renderer.frames.size() == 1 &&
                guest.renderer.frames[0].direct &&
                guest.renderer.frames[0].tenBitAllowed,
            "the texture of a 10-bit resource was not presented");
        /* Without a texture, the readback is handed over as the private A2
         * layout, which the display takes as ten bits. */
        guest.renderer.directPresentation = false;
        guest.renderer.readbackResult = 0;
        guest.flush();
        require(guest.renderer.frames.size() == 2 &&
                !guest.renderer.frames[1].direct &&
                guest.renderer.frames[1].format ==
                    protocol::gpuFormatUmlR10G10B10A2,
            "the readback of a 10-bit resource was not named as such");
    }
    /* An 8-bit resource is read back and named as it was. */
    Guest eight;
    eight.showVirglResource();
    eight.renderer.readbackResult = 0;
    eight.flush();
    require(eight.renderer.frames.size() == 1 &&
            eight.renderer.frames[0].format ==
                static_cast<std::uint32_t>(protocol::GpuFormat::b8g8r8a8Unorm),
        "an 8-bit readback was named differently");
}

/* A Virgl context's blob shown as a 10-bit scanout is presented from the
 * renderer's texture when the texture is R10G10B10A2 whichever private code
 * the guest named, and read back otherwise; an 8-bit blob never takes a
 * texture of ten bits.
 * Mutant: the layout of a texture is compared without the 10-bit mapping. */
void aVirglBlobInTenBitsIsPresentedFromATextureOfTenBits()
{
    struct Case {
        std::uint32_t scanoutFormat;
        std::uint32_t textureFormat;
        bool presentedDirectly;
    };
    constexpr auto eightBit =
        static_cast<std::uint32_t>(protocol::GpuFormat::b8g8r8a8Unorm);
    const Case cases[] {
        {protocol::gpuFormatUmlR10G10B10A2, protocol::virglFormatR10G10B10A2,
            true},
        {protocol::gpuFormatUmlR10G10B10X2, protocol::virglFormatR10G10B10A2,
            true},
        {protocol::gpuFormatUmlR10G10B10A2, eightBit, false},
        {eightBit, protocol::virglFormatR10G10B10A2, false},
        {eightBit, eightBit, true},
    };
    for (const auto& item : cases) {
        Guest guest {protocol::virtioGpuFeatureUmlColor |
            protocol::virtioGpuFeatureUmlScanout10Bit};
        guest.renderer.directPresentation = true;
        guest.renderer.nativeFormat = item.textureFormat;
        guest.renderer.blobTextureSize = {frameSize, frameSize};
        guest.renderer.readbackResult = 0;
        protocol::GpuContextCreate context {};
        context.header.contextId = 1;
        require(guest.send(command(
                    protocol::GpuCommand::contextCreate, context)) ==
                GpuResponse::okNoData,
            "the context was not created");
        protocol::GpuResourceCreateBlob create {};
        create.header.contextId = 1;
        create.resourceId = scanoutResourceId;
        create.memory = protocol::blobMemoryHost3d;
        create.size = std::uint64_t {frameSize} * frameSize * 4U;
        require(guest.send(command(
                    protocol::GpuCommand::resourceCreateBlob, create)) ==
                GpuResponse::okNoData,
            "the blob was not created");
        protocol::GpuSetScanoutBlob set {};
        set.rectangle = {0, 0, frameSize, frameSize};
        set.scanoutId = 0;
        set.resourceId = scanoutResourceId;
        set.width = frameSize;
        set.height = frameSize;
        set.format = item.scanoutFormat;
        set.strides[0] = frameSize * 4U;
        require(guest.send(command(
                    protocol::GpuCommand::setScanoutBlob, set)) ==
                GpuResponse::okNoData,
            "the blob was not made the scanout");
        guest.flush();
        require(guest.renderer.frames.size() == 1 &&
                guest.renderer.frames[0].direct == item.presentedDirectly,
            "a blob's texture was matched against the wrong layout");
        /* A texture matched against its scanout's layout needs no further
         * permission. */
        require(!item.presentedDirectly || guest.renderer.frames[0].tenBitAllowed,
            "a Virgl blob's texture was denied its depth");
        if (!item.presentedDirectly) {
            require(guest.renderer.frames[0].format == item.scanoutFormat,
                "a blob readback was named differently from its scanout");
        }
    }
}

/* What the guest reads of the Virgl capability sets. The scanout mask of the
 * Virgl2 set (the 64 bytes at offset 624 of virgl_caps_v2, one bit per Virgl
 * format) tells the guest which formats the display presents, and the guest
 * believes it. The device hands the renderer's sets over as they are and adds
 * the 10-bit layout (Virgl format 8, bit 8 of the mask's first word) to the
 * Virgl2 set when this display offers the 10-bit scanout, whatever the guest
 * negotiated, and to no other byte of any set.
 * Mutant: the bit is added to the set whether or not the display offers it. */
constexpr std::size_t capsetScanoutMask = 624;
constexpr std::size_t capsetV2Size = 1408;
constexpr std::size_t capsetHeaderSize = sizeof(protocol::GpuControlHeader);

/* A set whose every byte is distinct from its neighbours', with the eight bit
 * layouts of the renderer's own mask: Virgl formats 1, 2, 3, 4, 67, 68, 121
 * and 134, and not the ten bit one. */
[[nodiscard]] std::vector<std::uint8_t> rendererCapset(std::size_t size)
{
    std::vector<std::uint8_t> data(size);
    for (std::size_t index = 0; index < size; ++index)
        data[index] = static_cast<std::uint8_t>((index * 131U + 17U) % 251U);
    if (size >= capsetScanoutMask + 64) {
        const std::uint32_t words[16] {0x1e, 0, 0x18, (1U << 25U), 1U << 6U};
        std::memcpy(data.data() + capsetScanoutMask, words, sizeof(words));
    }
    return data;
}

[[nodiscard]] std::vector<std::uint8_t> capsetReply(
    Guest& guest, std::uint32_t capsetId, std::vector<std::uint8_t> data)
{
    guest.renderer.capsets[capsetId] = {2, std::move(data)};
    protocol::GpuGetCapset request {};
    request.capsetId = capsetId;
    request.version = 2;
    return guest.device.process(
        command(protocol::GpuCommand::getCapset, request), false);
}

void theCapsetNamesTheTenBitFormatOnlyWhenTheDisplayOffersIt()
{
    const auto renderer = rendererCapset(capsetV2Size);
    /* Off: every byte the guest reads is the renderer's. */
    {
        Guest guest;
        const auto reply = capsetReply(guest, protocol::virgl2CapsetId, renderer);
        require(reply.size() == capsetHeaderSize + capsetV2Size &&
                std::equal(renderer.begin(), renderer.end(),
                    reply.begin() + capsetHeaderSize),
            "the Virgl2 capset differs from the renderer's with no offer");
    }
    /* On, with the driver having negotiated nothing and with everything: the
     * mask has the one bit more, and nothing else differs. */
    for (const std::uint64_t features : {std::uint64_t {0},
             protocol::virtioGpuFeatureUmlColor |
                 protocol::virtioGpuFeatureUmlScanout10Bit}) {
        Guest guest {features};
        guest.renderer.options.test.offerScanout10Bit = true;
        auto expected = renderer;
        expected[capsetScanoutMask + 1] |= 0x01;
        const auto reply = capsetReply(guest, protocol::virgl2CapsetId, renderer);
        require(reply.size() == capsetHeaderSize + capsetV2Size &&
                std::equal(expected.begin(), expected.end(),
                    reply.begin() + capsetHeaderSize),
            "the Virgl2 capset does not differ by the 10-bit bit alone");
        /* Asking again gives the same. */
        const auto again = capsetReply(guest, protocol::virgl2CapsetId, renderer);
        require(again == reply, "the capset changed between two requests");
    }
    /* On: a mask that has the bit already is left alone, a set too short for
     * the mask is left alone, and so is the other Virgl set, which has no
     * scanout mask, whatever its length. The device keeps the first set the
     * renderer gave it, so each of these has a device of its own. */
    {
        Guest guest;
        guest.renderer.options.test.offerScanout10Bit = true;
        auto held = renderer;
        held[capsetScanoutMask + 1] |= 0x01;
        const auto reply = capsetReply(guest, protocol::virgl2CapsetId, held);
        require(std::equal(held.begin(), held.end(),
                    reply.begin() + capsetHeaderSize),
            "a mask that named the format changed");
    }
    for (const std::size_t size : {std::size_t {0}, std::size_t {308},
             capsetScanoutMask, capsetScanoutMask + 63}) {
        Guest guest;
        guest.renderer.options.test.offerScanout10Bit = true;
        const auto shortSet = rendererCapset(size);
        const auto shortReply =
            capsetReply(guest, protocol::virgl2CapsetId, shortSet);
        require(shortReply.size() == capsetHeaderSize + size &&
                std::equal(shortSet.begin(), shortSet.end(),
                    shortReply.begin() + capsetHeaderSize),
            "a capset too short for the mask was changed");
    }
    {
        Guest guest;
        guest.renderer.options.test.offerScanout10Bit = true;
        const auto virgl = rendererCapset(capsetV2Size);
        const auto virglReply = capsetReply(guest, protocol::virglCapsetId, virgl);
        require(virglReply.size() == capsetHeaderSize + capsetV2Size &&
                std::equal(virgl.begin(), virgl.end(),
                    virglReply.begin() + capsetHeaderSize),
            "the first Virgl capset was changed");
    }
}

/* A run that states wide colour (the application's switch, granted by the
 * runtime) tells its guest the Display P3 gamut and offers it the 10-bit
 * scanout, and does nothing else: its EDID is the one a lab's Display P3
 * display that offers the formats gives, byte for byte, with no HDR block; a
 * driver that has not negotiated the colour extension is given the sRGB EDID,
 * which is the display's EDID without the run, and the log says so once; and a
 * run that does not state it is the product's display, which offers nothing.
 * Mutants: the wide run offers no 10-bit formats; it gives an HDR block; a
 * run without it offers them. */
void aWideRunStatesTheGamutAndOffersTenBitsAndNothingElse() {
    Guest wide;
    wide.renderer.options = wideRunColourOptions();
    require(wide.device.offersScanout10Bit(), "a wide run does not offer the 10-bit formats");
    require(!protocol::productOffersScanout10Bit, "the product constant offers the 10-bit formats");
    Guest lab;
    lab.renderer.options = {};
    lab.renderer.options.capability.wide = true;
    lab.renderer.options.test.offerScanout10Bit = true;
    const auto wideEdid = edidBytes(wide);
    require(wideEdid.size() == 256, "a wide run's EDID has no colour blocks");
    require(wideEdid == edidBytes(lab), "a wide run's EDID is not the lab's Display P3 display");
    /* The extension is well formed and states no HDR block: wide colour is
     * not HDR. The base block differs from the sRGB display's in its
     * chromaticities. */
    const auto extension = readExtension(std::span<const std::uint8_t>{wideEdid}.subspan(128));
    require(extension.wellFormed && !extension.hasHdrBlock && !extension.pq && !extension.hlg,
        "a wide run's EDID states more than the gamut");
    Guest srgbDisplay;
    srgbDisplay.renderer.options = {};
    require(!std::equal(wideEdid.begin(), wideEdid.begin() + 128, edidBytes(srgbDisplay).begin()),
        "a wide run's base block is the sRGB display's");

    /* A driver that did not negotiate the extension gets today's EDID. */
    Guest plain{0};
    plain.renderer.options = wideRunColourOptions();
    Guest srgb{0};
    srgb.renderer.options = {};
    require(edidBytes(plain) == edidBytes(srgb) && edidBytes(plain).size() == 128,
        "an old driver got colour blocks from a wide run");
    require(std::count_if(plain.renderer.lines.begin(), plain.renderer.lines.end(),
                [](const std::string& line) {
                    return line.find("did not negotiate the colour extension") != std::string::npos;
                }) == 1,
        "the mismatch was not logged once");

    /* A run without W is the product's display. */
    Guest ordinary;
    ordinary.renderer.options = {};
    require(!ordinary.device.offersScanout10Bit() && edidBytes(ordinary).size() == 128,
        "a run without wide colour is not the product's display");
    require(!DisplayColourOptions{}.wideRun, "the default display states a wide run");

    /* The Virgl2 capset names the 10-bit format for a wide run, and for it
     * alone. */
    const auto renderer = rendererCapset(capsetV2Size);
    auto expected = renderer;
    expected[capsetScanoutMask + 1] |= 0x01;
    const auto reply = capsetReply(wide, protocol::virgl2CapsetId, renderer);
    require(reply.size() == capsetHeaderSize + capsetV2Size &&
            std::equal(expected.begin(), expected.end(), reply.begin() + capsetHeaderSize),
        "a wide run's capset does not differ by the 10-bit bit alone");
    const auto untouched = capsetReply(ordinary, protocol::virgl2CapsetId, renderer);
    require(std::equal(renderer.begin(), renderer.end(), untouched.begin() + capsetHeaderSize),
        "a run without wide colour changed the renderer's capset");
}

/* A display that shows nothing: the colour options' word is all it is asked
 * about. */
class OptionsDisplay final : public Display {
public:
    [[nodiscard]] std::uint32_t width() const noexcept override {
        return 64;
    }
    [[nodiscard]] std::uint32_t height() const noexcept override {
        return 64;
    }
    void clear() noexcept override {}
    void update(std::span<const std::uint8_t>, std::uint32_t, std::uint32_t, std::size_t,
        protocol::GpuFormat, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
        std::uint32_t, std::uint32_t, const FrameDescription&) override {}
    void fillSelfTestPattern() override {}
};

/* The display's one word keeps every colour option as it was set, and the
 * wide run's flag is a bit of its own: a run that states wide colour is not
 * the lab's capability W with the 10-bit offer (the two answer alike to the
 * device but a lab option must not become a product's state), and a display
 * that was told nothing states nothing. Mutants: the flag shares a bit with
 * another option; a combination loses a field. */
void aDisplayKeepsEveryColourOptionAsSet() {
    OptionsDisplay untold;
    require(untold.colourOptions() == DisplayColourOptions{},
        "a display that was told nothing states colour options");
    for (unsigned word = 0; word < (1U << 7U); ++word) {
        DisplayColourOptions options;
        options.capability.wide = (word & 1U) != 0;
        options.capability.hdr = (word & 2U) != 0;
        options.test.offerScanout10Bit = (word & 4U) != 0;
        options.test.allowLowHeadroom = (word & 8U) != 0;
        options.wideRun = (word & 16U) != 0;
        options.capability.transfer = static_cast<HdrTransfer>((word >> 5U) & 3U);
        for (const std::uint8_t code :
            {std::uint8_t{0}, std::uint8_t{1}, std::uint8_t{37}, std::uint8_t{255}}) {
            options.capability.luminanceCode = code;
            OptionsDisplay display;
            display.setColourOptions(options);
            require(display.colourOptions() == options,
                "a combination of colour options was changed by the display");
        }
    }
    /* The wide run alone is the wide run alone. */
    OptionsDisplay display;
    display.setColourOptions(wideRunColourOptions());
    const auto stated = display.colourOptions();
    require(stated.wideRun && stated.capability.wide && !stated.capability.hdr &&
            !stated.test.offerScanout10Bit && !stated.test.allowLowHeadroom,
        "the wide run states more than the gamut");
}

/* A device whose display offers nothing is the device it was before the
 * 10-bit scanout: the formats a driver may use for a resource, a scanout of
 * either kind and a blob scanout are the eight of 8 bits and no other, whether
 * the driver negotiated the extension or not, by the codes it sends; and
 * the 10-bit codes and the 10-bit Virgl format are refused. The sets are
 * spelled out, not read from the device.
 * Mutant: a 10-bit format is accepted without the offer. */
void aDeviceOfferingNothingAcceptsTheFormatsItAlwaysDid()
{
    constexpr std::uint32_t eightBit[] {1, 2, 3, 4, 67, 68, 121, 134};
    const auto isEightBit = [&](std::uint32_t format) {
        return std::find(std::begin(eightBit), std::end(eightBit), format) !=
            std::end(eightBit);
    };
    std::vector<std::uint32_t> codes;
    for (std::uint32_t code = 0; code < 0x200; ++code)
        codes.push_back(code);
    for (std::uint32_t code = 0x0ef0; code < 0x0f10; ++code)
        codes.push_back(code);
    codes.push_back(0xffffffffU);
    /* The transport lets a driver take only a feature the device offers, so
     * the 10-bit one is never negotiated here. */
    for (const std::uint64_t features : {std::uint64_t {0},
             protocol::virtioGpuFeatureUmlColor}) {
        Guest guest {features};
        require(!guest.device.offersScanout10Bit(),
            "a device offered the 10-bit scanout with no offer");
        protocol::GpuContextCreate context {};
        context.header.contextId = 1;
        require(guest.send(command(protocol::GpuCommand::contextCreate, context)) ==
                GpuResponse::okNoData,
            "the context was not created");
        for (const auto code : codes) {
            const GpuResponse accepted = GpuResponse::okNoData;
            const GpuResponse refused = GpuResponse::errorInvalidParameter;
            /* A 2D resource. */
            protocol::GpuResourceCreate2d create {};
            create.resourceId = 20;
            create.format = code;
            create.width = 4;
            create.height = 4;
            const auto created =
                guest.send(command(protocol::GpuCommand::resourceCreate2d, create));
            require(created == (isEightBit(code) ? accepted : refused),
                "a 2D resource's format was judged differently");
            if (isEightBit(code)) {
                protocol::GpuResourceReference unref {};
                unref.resourceId = 20;
                require(guest.send(command(
                            protocol::GpuCommand::resourceUnref, unref)) == accepted,
                    "a 2D resource was not released");
            }
            /* A 3D resource, shown by SET_SCANOUT. */
            protocol::GpuResourceCreate3d create3d {};
            create3d.resourceId = 21;
            create3d.target = 2;
            create3d.format = code;
            create3d.bind = 0x2 | 0x4000;
            create3d.width = 4;
            create3d.height = 4;
            create3d.depth = 1;
            create3d.arraySize = 1;
            const auto created3d = guest.send(command(
                protocol::GpuCommand::resourceCreate3d, create3d));
            const bool privateCode = code == protocol::gpuFormatUmlR10G10B10X2 ||
                code == protocol::gpuFormatUmlR10G10B10A2;
            require(created3d == (privateCode ? refused : accepted),
                "a 3D resource's format was judged differently");
            if (created3d == accepted) {
                protocol::GpuSetScanout set {};
                set.rectangle = {0, 0, 4, 4};
                set.scanoutId = 0;
                set.resourceId = 21;
                require(guest.send(command(protocol::GpuCommand::setScanout, set)) ==
                        (isEightBit(code) ? accepted : refused),
                    "a 3D scanout's format was judged differently");
                protocol::GpuResourceReference unref3d {};
                unref3d.resourceId = 21;
                require(guest.send(command(
                            protocol::GpuCommand::resourceUnref, unref3d)) ==
                        accepted,
                    "a 3D resource was not released");
            }
            /* A blob, shown by SET_SCANOUT_BLOB. */
            protocol::GpuResourceCreateBlob blob {};
            blob.header.contextId = 1;
            blob.resourceId = 22;
            blob.memory = protocol::blobMemoryHost3d;
            blob.size = 4U * 4U * 4U;
            require(guest.send(command(
                        protocol::GpuCommand::resourceCreateBlob, blob)) == accepted,
                "a blob was refused");
            protocol::GpuSetScanoutBlob setBlob {};
            setBlob.rectangle = {0, 0, 4, 4};
            setBlob.scanoutId = 0;
            setBlob.resourceId = 22;
            setBlob.width = 4;
            setBlob.height = 4;
            setBlob.format = code;
            setBlob.strides[0] = 16;
            require(guest.send(command(
                        protocol::GpuCommand::setScanoutBlob, setBlob)) ==
                    (isEightBit(code) ? accepted : refused),
                "a blob scanout's format was judged differently");
            protocol::GpuResourceReference unrefBlob {};
            unrefBlob.resourceId = 22;
            require(guest.send(command(
                        protocol::GpuCommand::resourceUnref, unrefBlob)) == accepted,
                "a blob was not released");
        }
    }
}

/* A Venus context's blob scanout shows the texture the renderer made for it,
 * whatever format the guest declared, so the device tells the display whether
 * the guest declared ten bits (and negotiated them): a texture behind a scanout
 * declared at 8 bits is shown at 8.
 * Mutant: the permission is always given. */
void aVenusScanoutIsShownAtTenBitsOnlyWhenItWasDeclaredSo()
{
    struct Case {
        std::uint32_t declared;
        bool negotiated;
        bool allowed;
    };
    constexpr auto eightBit =
        static_cast<std::uint32_t>(protocol::GpuFormat::b8g8r8a8Unorm);
    const Case cases[] {
        {protocol::gpuFormatUmlR10G10B10A2, true, true},
        {protocol::gpuFormatUmlR10G10B10X2, true, true},
        {eightBit, true, false},
        {eightBit, false, false},
    };
    for (const auto& item : cases) {
        Guest guest {protocol::virtioGpuFeatureUmlColor |
            (item.negotiated ? protocol::virtioGpuFeatureUmlScanout10Bit : 0U)};
        guest.renderer.blobScanoutTexture = true;
        protocol::GpuContextCreate context {};
        context.header.contextId = 1;
        require(guest.send(command(
                    protocol::GpuCommand::contextCreate, context)) ==
                GpuResponse::okNoData,
            "the context was not created");
        protocol::GpuResourceCreateBlob create {};
        create.header.contextId = 1;
        create.resourceId = scanoutResourceId;
        create.memory = protocol::blobMemoryHost3d;
        create.size = std::uint64_t {frameSize} * frameSize * 4U;
        require(guest.send(command(
                    protocol::GpuCommand::resourceCreateBlob, create)) ==
                GpuResponse::okNoData,
            "the blob was not created");
        protocol::GpuSetScanoutBlob set {};
        set.rectangle = {0, 0, frameSize, frameSize};
        set.scanoutId = 0;
        set.resourceId = scanoutResourceId;
        set.width = frameSize;
        set.height = frameSize;
        set.format = item.declared;
        set.strides[0] = frameSize * 4U;
        require(guest.send(command(
                    protocol::GpuCommand::setScanoutBlob, set)) ==
                GpuResponse::okNoData,
            "the blob was not made the scanout");
        guest.flush();
        require(guest.renderer.frames.size() == 1 &&
                guest.renderer.frames[0].direct &&
                guest.renderer.frames[0].tenBitAllowed == item.allowed,
            "a Venus scanout was shown at a depth it was not declared at");
    }
}

} // namespace
} // namespace uml::gpu::testing

int main()
{
    try {
        uml::gpu::testing::noDescriptionIsSrgbSdr();
        uml::gpu::testing::everyColorimetryValueIsKept();
        uml::gpu::testing::metadataIsPresentAbsentOrSdr();
        uml::gpu::testing::aDescriptionAppliesFromTheNextFlush();
        uml::gpu::testing::everyChangeIsLoggedOnceWithItsFlush();
        uml::gpu::testing::theFirstDescriptionIsLoggedEvenWhenItIsSrgb();
        uml::gpu::testing::resetAndRenegotiationReturnToSrgb();
        uml::gpu::testing::aSuspendKeepsTheDescriptionAKeptFlushWasMadeUnder();
        uml::gpu::testing::theDisplayHoldsTheDescriptionOfItsFrameUntilTheNextFlush();
        uml::gpu::testing::aReadbackKeepsTheDisplaysFrameAndItsDescriptionTogether();
        uml::gpu::testing::aBlobFrameIsPublishedUnderItsDescription();
        uml::gpu::testing::aHeldFlushKeepsItsDescription();
        uml::gpu::testing::aDeviceOnTheDisplayOfAnEarlierGuestStartsFromItsOwnDescription();
        uml::gpu::testing::alternatingDescriptionsAreLoggedBounded();
        uml::gpu::testing::aFlushOfNoScanoutIsNotCounted();
        uml::gpu::testing::aSecondNegotiationStartsTheExtensionOver();
        uml::gpu::testing::aHeldGateDoesNotSpoolAPrivateFormatTheDriverLacks();
        uml::gpu::testing::aDirectFrameCarriesItsDescription();
        uml::gpu::testing::aBodyTheDeviceDoesNotKnowIsRefused();
        uml::gpu::testing::aDescriptionTheDisplayDidNotAdvertiseIsRefused();
        uml::gpu::testing::theColourEdidGoesToANegotiatingDriverOnly();
        uml::gpu::testing::tenBitFormatsAreRefusedUnlessNegotiated();
        uml::gpu::testing::theProductOffersNo10BitUnlessATestSaysSo();
        uml::gpu::testing::aWideRunStatesTheGamutAndOffersTenBitsAndNothingElse();
        uml::gpu::testing::aDisplayKeepsEveryColourOptionAsSet();
        uml::gpu::testing::aVirglResourceInTenBitsIsAScanoutOnlyWhenNegotiated();
        uml::gpu::testing::aVirglBlobInTenBitsIsPresentedFromATextureOfTenBits();
        uml::gpu::testing::theCapsetNamesTheTenBitFormatOnlyWhenTheDisplayOffersIt();
        uml::gpu::testing::aDeviceOfferingNothingAcceptsTheFormatsItAlwaysDid();
        uml::gpu::testing::aVenusScanoutIsShownAtTenBitsOnlyWhenItWasDeclaredSo();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    std::puts("gpu-scanout-description: ok");
    return 0;
}
