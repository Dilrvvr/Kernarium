// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* A renderer and display for the tests of the colour extension: nothing in the
 * renderer, a display whose size, rate and colour options a test sets, and
 * what the device handed it recorded: the frames with the description each
 * carried, the description the display holds with its pixels, and the lines
 * the device logged. */

#include "colour_capability.hpp"
#include "display.hpp"
#include "protocol.hpp"
#include "require.hpp"
#include "virtio_gpu_device.hpp"
#include "virtio_gpu_device_testing.hpp"
#include "virtio_gpu_uml.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace uml::gpu::testing {

class ColourRenderer final : public VirtioGpuDeviceDependencies {
public:
    /* What the display is, which the test sets. */
    std::uint32_t displayWidth {64};
    std::uint32_t displayHeight {64};
    std::uint32_t grantedRate {60};
    DisplayColourOptions options;
    /* The renderer hands a Metal texture to a Virgl resource's flush. */
    bool directPresentation {};
    /* The texture is not ready yet: the renderer says so at once and the
     * display keeps its picture. */
    bool textureBusy {};
    /* The format (the renderer's numbering) of the texture it hands over. */
    std::uint32_t nativeFormat {
        static_cast<std::uint32_t>(protocol::GpuFormat::b8g8r8a8Unorm)};
    /* What a readback of a Virgl resource answers (0 is success; the default,
     * failure, is what a renderer with nothing to read answers), and what
     * runs while it is in flight: the display holds then what it held before
     * the flush. */
    int readbackResult {-1};
    std::function<void()> duringReadback;
    /* A blob scanout: the renderer gives it a texture, which the display
     * takes or refuses (presentOutcome), and the blob's memory, from which a
     * display that refused it is shown the frame. */
    bool blobScanoutTexture {};
    PresentOutcome presentOutcome {PresentOutcome::presented};
    std::vector<std::uint8_t> blobMemory;
    /* The capability sets the renderer has, by id (none: an empty set). */
    std::unordered_map<std::uint32_t, VirglRenderer::Capset> capsets;
    /* The size of the texture the renderer has for a Virgl context's blob
     * (none: zero). */
    std::pair<std::uint32_t, std::uint32_t> blobTextureSize {};

    /* What the device did. */
    struct Frame {
        bool direct {};
        /* What the display held once the frame was published, and what a
         * direct frame carried. */
        FrameDescription held;
        FrameDescription carried;
        /* The description the device asked the display about (whether it
         * needs the frame whole) right before it read this frame. */
        FrameDescription asked;
        /* The format the device named for the pixels it handed the display;
         * a direct frame names none. */
        std::uint32_t format {};
        /* Whether a direct frame had the right to the glass's ten bits
         * (MetalScanout::tenBitAllowed). */
        bool tenBitAllowed {};
    };
    std::vector<Frame> frames;
    std::vector<std::string> lines;
    std::uint32_t modeRate {};

    [[nodiscard]] std::uint32_t width() const noexcept override
    {
        return displayWidth;
    }
    [[nodiscard]] std::uint32_t height() const noexcept override
    {
        return displayHeight;
    }
    [[nodiscard]] std::uint32_t refreshRate() const noexcept override
    {
        return grantedRate;
    }
    void noteModeRefreshRate(std::uint32_t rate) noexcept override
    {
        modeRate = rate;
    }
    [[nodiscard]] DisplayColourOptions colourOptions() const noexcept override
    {
        return options;
    }
    void log(std::string_view line) noexcept override
    {
        lines.emplace_back(line);
    }
    /* What a display would hold now. */
    [[nodiscard]] const FrameDescription& held() const noexcept { return held_; }

    [[nodiscard]] bool guestScanoutChanged(
        std::uint32_t, std::uint32_t) noexcept override
    {
        return true;
    }
    void resetGuestSession() noexcept override {}
    void clear() noexcept override {}
    /* A display that holds the description with the pixels it publishes. */
    void update(std::span<const std::uint8_t>, std::uint32_t, std::uint32_t,
        std::size_t, protocol::GpuFormat format, std::uint32_t, std::uint32_t,
        std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
        const FrameDescription& description) override
    {
        held_ = description;
        frames.push_back({.direct = false,
            .held = held_,
            .carried = {},
            .asked = asked_,
            .format = static_cast<std::uint32_t>(format)});
    }
    [[nodiscard]] VirglRenderer::Capset capset(
        std::uint32_t capsetId) const override
    {
        const auto found = capsets.find(capsetId);
        return found == capsets.end() ? VirglRenderer::Capset {} : found->second;
    }
    [[nodiscard]] int createContext(
        std::uint32_t, std::uint32_t, std::string_view) noexcept override
    {
        return 0;
    }
    void destroyContext(std::uint32_t) noexcept override {}
    [[nodiscard]] int submit(
        std::uint32_t, std::span<const std::uint8_t>) noexcept override
    {
        return 0;
    }
    [[nodiscard]] int createResource3d(
        const VirglRenderer::Resource3d& resource) noexcept override
    {
        textureSizes_[resource.resourceId] = {resource.width, resource.height};
        return 0;
    }
    [[nodiscard]] int createResourceBlob(
        const VirglRenderer::ResourceBlob&) noexcept override
    {
        return 0;
    }
    [[nodiscard]] int exportResourceBlob(
        std::uint32_t, std::uint32_t&, int&) noexcept override
    {
        return -1;
    }
    [[nodiscard]] int resourceMapInfo(
        std::uint32_t, std::uint32_t&) noexcept override
    {
        return -1;
    }
    [[nodiscard]] int mapResource(
        std::uint32_t, void*& mapping, std::uint64_t& size) noexcept override
    {
        if (blobMemory.empty())
            return -1;
        mapping = blobMemory.data();
        size = blobMemory.size();
        return 0;
    }
    void unmapResource(std::uint32_t) noexcept override {}
    [[nodiscard]] int createBlobScanout(std::uint32_t, std::uint32_t,
        std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
        void*& texture) noexcept override
    {
        if (!blobScanoutTexture)
            return -1;
        texture = &textureStorage_;
        return 0;
    }
    void releaseBlobScanout(void*) noexcept override {}
    [[nodiscard]] int transferResource(bool, std::uint32_t, std::uint32_t,
        std::uint32_t, std::uint32_t, std::uint32_t,
        const VirglRenderer::Box&, std::uint64_t) noexcept override
    {
        return 0;
    }
    [[nodiscard]] int transferResourceFromBytes(std::uint32_t, std::uint32_t,
        std::uint32_t, std::uint32_t, std::uint32_t,
        const VirglRenderer::Box&, std::span<const std::uint8_t>) noexcept override
    {
        return 0;
    }
    [[nodiscard]] int readResourceRectangle(std::uint32_t,
        std::span<std::uint8_t>, std::uint32_t, std::uint32_t, std::uint32_t,
        std::uint32_t) override
    {
        if (duringReadback)
            duringReadback();
        return readbackResult;
    }
    [[nodiscard]] int resourceMetalTexture(
        std::uint32_t resourceId,
        VirglRenderer::NativeTexture& texture) noexcept override
    {
        const auto size = textureSizes_.find(resourceId);
        const auto found = size != textureSizes_.end() ? size->second :
                                                         blobTextureSize;
        if (!directPresentation || found.first == 0)
            return -1;
        if (textureBusy)
            return EAGAIN;
        texture = {.texture = &textureStorage_,
            .format = nativeFormat,
            .width = found.first,
            .height = found.second,
            .bottomUp = false};
        return 0;
    }
    [[nodiscard]] PresentOutcome presentMetal(
        const MetalScanout& scanout) noexcept override
    {
        if (!presentAccepted(presentOutcome))
            return presentOutcome;
        held_ = scanout.description;
        frames.push_back({.direct = true,
            .held = held_,
            .carried = scanout.description,
            .tenBitAllowed = scanout.tenBitAllowed});
        return presentOutcome;
    }
    [[nodiscard]] bool needsFullCpuFallback() const noexcept override
    {
        return false;
    }
    [[nodiscard]] bool needsFullCpuFallbackFor(
        const FrameDescription& next) const noexcept override
    {
        asked_ = next;
        return false;
    }
    void recordCpuFallbackFrame() noexcept override {}
    [[nodiscard]] int createFenceAndWait(std::uint32_t, std::uint32_t,
        std::uint64_t, const std::atomic_bool*) noexcept override
    {
        return 0;
    }
    [[nodiscard]] int createContextFence(
        std::uint32_t, std::uint32_t, std::uint64_t) noexcept override
    {
        return 0;
    }
    [[nodiscard]] int pollContextFences(std::uint32_t) noexcept override
    {
        return 0;
    }
    [[nodiscard]] int pollRenderer() noexcept override { return 0; }
    [[nodiscard]] bool hasPendingWork() noexcept override { return false; }
    [[nodiscard]] std::optional<std::chrono::steady_clock::duration>
        nextIdleTrimDelay() const noexcept override
    {
        return std::nullopt;
    }
    void trimIdleContexts() noexcept override {}
    [[nodiscard]] int contextFenceStatus(
        std::uint32_t, std::uint32_t, std::uint64_t) noexcept override
    {
        return 0;
    }
    void unrefResource(std::uint32_t) noexcept override {}
    [[nodiscard]] int attachBacking(
        std::uint32_t, std::span<iovec>) noexcept override
    {
        return 0;
    }
    void detachBacking(std::uint32_t) noexcept override {}
    [[nodiscard]] int attachResource(
        std::uint32_t, std::uint32_t) noexcept override
    {
        return 0;
    }
    [[nodiscard]] int detachResource(
        std::uint32_t, std::uint32_t) noexcept override
    {
        return 0;
    }
    void resetFenceState() noexcept override {}

private:
    FrameDescription held_;
    mutable FrameDescription asked_;
    int textureStorage_ {};
    std::unordered_map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>>
        textureSizes_;
};

inline bool noGuestReads(std::uint64_t, std::span<std::uint8_t>)
{
    return false;
}

inline std::span<std::uint8_t> noGuestMappings(std::uint64_t, std::size_t)
{
    return {};
}

/* A control command's bytes: its header, then the body the test fills. */
template<typename Body>
[[nodiscard]] std::vector<std::uint8_t> command(
    protocol::GpuCommand type, const Body& body)
{
    std::vector<std::uint8_t> bytes(sizeof(Body));
    std::memcpy(bytes.data(), &body, sizeof(Body));
    protocol::GpuControlHeader header {};
    std::memcpy(&header, bytes.data(), sizeof(header));
    header.type = static_cast<std::uint32_t>(type);
    std::memcpy(bytes.data(), &header, sizeof(header));
    return bytes;
}

[[nodiscard]] inline protocol::GpuResponse responseOf(
    const std::vector<std::uint8_t>& reply)
{
    ::uml::testing::require(reply.size() >= sizeof(protocol::GpuControlHeader),
        "a reply was shorter than a header");
    protocol::GpuControlHeader header {};
    std::memcpy(&header, reply.data(), sizeof(header));
    return static_cast<protocol::GpuResponse>(header.type);
}

/* The wire of a description, as the guest's driver builds it. */
[[nodiscard]] inline virtio_gpu_uml_set_scanout_description wireDescription(
    std::uint32_t colorimetry = 0)
{
    virtio_gpu_uml_set_scanout_description wire {};
    wire.hdr.type = VIRTIO_GPU_CMD_UML_SET_SCANOUT_DESCRIPTION;
    wire.version = VIRTIO_GPU_UML_DESCRIPTION_VERSION;
    wire.scanout_id = 0;
    wire.colorimetry = colorimetry;
    return wire;
}

/* A description with the HDR10 metadata a composer commits: Display P3
 * primaries and the D65 white point, 1000 cd/m2 at most. */
[[nodiscard]] inline virtio_gpu_uml_set_scanout_description withMetadata(
    std::uint32_t colorimetry, std::uint8_t eotf)
{
    auto wire = wireDescription(colorimetry);
    wire.flags = VIRTIO_GPU_UML_DESCRIPTION_METADATA_PRESENT;
    wire.metadata.eotf = eotf;
    wire.metadata.display_primaries[0][0] = 34000;
    wire.metadata.display_primaries[0][1] = 16000;
    wire.metadata.display_primaries[1][0] = 13250;
    wire.metadata.display_primaries[1][1] = 34500;
    wire.metadata.display_primaries[2][0] = 7500;
    wire.metadata.display_primaries[2][1] = 3000;
    wire.metadata.white_point[0] = 15635;
    wire.metadata.white_point[1] = 16450;
    wire.metadata.max_display_mastering_luminance = 1000;
    wire.metadata.min_display_mastering_luminance = 50;
    wire.metadata.max_cll = 800;
    wire.metadata.max_fall = 400;
    return wire;
}

[[nodiscard]] inline std::vector<std::uint8_t> descriptionCommand(
    const virtio_gpu_uml_set_scanout_description& wire)
{
    std::vector<std::uint8_t> bytes(sizeof(wire));
    std::memcpy(bytes.data(), &wire, sizeof(wire));
    return bytes;
}

} // namespace uml::gpu::testing
