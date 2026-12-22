// SPDX-License-Identifier: GPL-2.0-or-later

#include "virtio_gpu_device.hpp"

#include "edid_colour.hpp"
#include "edid_timing.hpp"
#include "platform/frame_figures.hpp"
#include "platform/graphics_wait_figures.hpp"
#include "virtio_gpu_uml.h"

#if UML_GPU_DEVICE_TESTING
#include "virtio_gpu_device_testing.hpp"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cinttypes>
#include <exception>
#include <limits>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>

#include <sys/stat.h>
#include <unistd.h>

namespace uml::gpu {
namespace {

/* How long a reset waits for the guest contexts' work to leave the host GPU
 * before it releases their resources: a driver that does not finish in that
 * time is stuck, not slow. */
constexpr std::chrono::milliseconds resetQuiesceTimeout {10'000};
/* How long a picture may be held back, while flushes of it keep arriving,
 * before a flush waits for it. */
[[maybe_unused]] constexpr std::chrono::milliseconds pendingScanoutPatience {100};

[[nodiscard]] constexpr std::uint64_t alignHostVisibleSize(
    std::uint64_t size) noexcept
{
    constexpr auto alignment = protocol::hostVisibleSharedMemoryAlignment;
    return (size + alignment - 1U) & ~(alignment - 1U);
}

[[nodiscard]] bool headerPaddingIsZero(
    const protocol::GpuControlHeader& header) noexcept
{
    return std::all_of(
        header.padding.begin(), header.padding.end(),
        [](std::uint8_t value) { return value == 0; });
}

[[nodiscard]] bool validVenusFenceHeader(
    const protocol::GpuControlHeader& header) noexcept
{
    constexpr auto validFlags =
        protocol::gpuFlagFence | protocol::gpuFlagInfoRingIndex;
    const bool fenced = (header.flags & protocol::gpuFlagFence) != 0;
    const bool namesRing =
        (header.flags & protocol::gpuFlagInfoRingIndex) != 0;
    return (header.flags & ~validFlags) == 0 &&
        (!namesRing || fenced) &&
        (namesRing
            ? header.ringIndex < protocol::venusContextRingCount
            : header.ringIndex == 0) &&
        headerPaddingIsZero(header);
}

/* Whether a Venus submit asks the renderer for a ring, and with it a ring
 * thread: the guest's driver sends that command first. */
[[nodiscard]] bool requestsVenusRing(
    std::span<const std::uint8_t> commands) noexcept
{
    std::uint32_t command = 0;
    if (commands.size() < sizeof(command))
        return false;
    std::memcpy(&command, commands.data(), sizeof(command));
    return command == protocol::venusCreateRingCommand;
}

/* The Virgl commands a held gate's spool may keep (processHeld), by number in
 * virglrenderer's virgl_protocol.h: those that set state, create or destroy
 * objects, draw, clear, copy or blit on the host, all of which take what they
 * need from the command buffer, and answer the guest nothing. Left out are
 * GET_QUERY_RESULT (21) and GET_QUERY_RESULT_QBO (42), which return host data,
 * RESOURCE_INLINE_WRITE (9), which writes into the guest's pages when its
 * resource is a buffer made of them (guestPageBuffer), TRANSFER3D (43) and
 * COPY_TRANSFER3D (45), which read or write the guest's memory, SET_TWEAKS
 * (46), PIPE_RESOURCE_CREATE (48) and everything numbered above, which make
 * resources the device does not know of or reach hardware the host's renderer
 * owns. END_TRANSFERS (44) is a no-op, which Mesa pads the transfer part of
 * every submission with. */
constexpr std::uint64_t spoolableCommandMask =
    (((std::uint64_t {1} << 42U) - 1U) &
     ~((std::uint64_t {1} << 9U) | (std::uint64_t {1} << 21U))) |
    (std::uint64_t {1} << 44U) | (std::uint64_t {1} << 47U);

/* A buffer the renderer keeps in the guest's own pages: a PIPE_BUFFER whose
 * bind is VIRGL_BIND_CUSTOM (the renderer copies it from the pages when they
 * are attached, into them when they are detached) or VIRGL_BIND_STAGING (its
 * only storage). Creating, backing, unbacking and ending one touch pages the
 * guest may have reused by the time a kept command runs, so they stay in the
 * ring. */
constexpr std::uint32_t pipeBufferTarget = 0;
constexpr std::uint32_t virglBindCustom = std::uint32_t {1} << 17U;
constexpr std::uint32_t virglBindStaging = std::uint32_t {1} << 19U;

[[nodiscard]] constexpr bool guestPageBuffer(
    std::uint32_t target, std::uint32_t bind) noexcept
{
    return target == pipeBufferTarget &&
        (bind & (virglBindCustom | virglBindStaging)) != 0;
}

/* Whether every command in a submission's buffer, walked by the lengths in
 * their headers (command in the low byte, length in words above bit 16), may
 * be kept, and the buffer ends with a command. */
[[nodiscard]] bool spoolableCommandBuffer(
    std::span<const std::uint8_t> commands) noexcept
{
    const std::size_t words = commands.size() / sizeof(std::uint32_t);
    for (std::size_t at = 0; at < words;) {
        std::uint32_t header = 0;
        std::memcpy(
            &header, commands.data() + at * sizeof(std::uint32_t),
            sizeof(header));
        const std::uint32_t command = header & 0xffU;
        const std::size_t length = header >> 16U;
        if (command >= 64U ||
            ((spoolableCommandMask >> command) & 1U) == 0 ||
            length > words - at - 1U) {
            return false;
        }
        at += 1U + length;
    }
    return true;
}

/* Every product offers the Venus capset; a test can withdraw it to cover the
 * refusal of a capset the device does not offer. */
#define UML_GPU_VENUS_PRODUCT 1
#if UML_GPU_DEVICE_TESTING
#define UML_GPU_RENDERER dependencies_
#define UML_GPU_DISPLAY dependencies_
#define UML_GPU_VENUS_OFFERED \
    (UML_GPU_VENUS_PRODUCT && dependencies_.offersVenus())
#else
#define UML_GPU_RENDERER renderer_
#define UML_GPU_DISPLAY display_
#define UML_GPU_VENUS_OFFERED UML_GPU_VENUS_PRODUCT
#endif
/* What the guest's contexts hold of the host GPU's memory (the display keeps
 * it, since the display outlives this connection). */
#define UML_GPU_LEDGER UML_GPU_DISPLAY.graphicsLedger()
/* The device memory budget and the pool's usage, while a renderer with a
 * budget runs. */
#if UML_GPU_DEVICE_TESTING
#define UML_GPU_DEVICE_MEMORY dependencies_.deviceMemory()
#define UML_GPU_RECLAIM_MEMORY dependencies_.reclaimCachedMemory()
#define UML_GPU_HELD_SPOOL_ENTRIES dependencies_.heldSpoolEntries()
#define UML_GPU_HELD_SPOOL_BYTES dependencies_.heldSpoolBytes()
#else
#define UML_GPU_DEVICE_MEMORY VirglRenderer::deviceMemory()
#define UML_GPU_RECLAIM_MEMORY VirglRenderer::reclaimCachedMemory()
#define UML_GPU_HELD_SPOOL_ENTRIES heldSpoolMaximumEntries
#define UML_GPU_HELD_SPOOL_BYTES heldSpoolMaximumBytes
#endif

/* The memory report's wire is the kernel's header; the host's own names for
 * its codes must agree. */
static_assert(protocol::virtioGpuFeatureUmlMemoryReport ==
    1ULL << VIRTIO_GPU_F_UML_MEMORY_REPORT);
static_assert(protocol::gpuEventMemory == VIRTIO_GPU_EVENT_UML_MEMORY);
static_assert(static_cast<std::uint32_t>(protocol::GpuCommand::umlGetMemory) ==
    VIRTIO_GPU_CMD_UML_GET_MEMORY);
static_assert(static_cast<std::uint32_t>(protocol::GpuResponse::okUmlMemory) ==
    VIRTIO_GPU_RESP_OK_UML_MEMORY);
static_assert(sizeof(virtio_gpu_ctrl_hdr) == sizeof(protocol::GpuControlHeader));
static_assert(sizeof(virtio_gpu_uml_get_memory) == 48);
static_assert(sizeof(virtio_gpu_uml_memory) == 72);
static_assert(sizeof(virtio_gpu_uml_memory_holder) == 40);
static_assert(VIRTIO_GPU_UML_COMM_LEN == 16);
static_assert(protocol::virtioGpuFeatureUmlVirglContextFence ==
    1ULL << VIRTIO_GPU_F_UML_VIRGL_CTX_FENCE);

/* The colour extension's wire is the kernel's header too. */
static_assert(protocol::virtioGpuFeatureUmlColor ==
    1ULL << VIRTIO_GPU_F_UML_COLOR);
static_assert(protocol::virtioGpuFeatureUmlScanout10Bit ==
    1ULL << VIRTIO_GPU_F_UML_SCANOUT_10BIT);
static_assert(static_cast<std::uint32_t>(
        protocol::GpuCommand::umlSetScanoutDescription) ==
    VIRTIO_GPU_CMD_UML_SET_SCANOUT_DESCRIPTION);
static_assert(protocol::gpuFormatUmlR10G10B10X2 ==
    VIRTIO_GPU_UML_FORMAT_R10G10B10X2_UNORM);
static_assert(protocol::gpuFormatUmlR10G10B10A2 ==
    VIRTIO_GPU_UML_FORMAT_R10G10B10A2_UNORM);
static_assert(protocol::scanoutDescriptionVersion ==
    VIRTIO_GPU_UML_DESCRIPTION_VERSION);
static_assert(protocol::scanoutDescriptionMetadataPresent ==
    VIRTIO_GPU_UML_DESCRIPTION_METADATA_PRESENT);
static_assert(sizeof(virtio_gpu_uml_hdr_metadata) ==
    sizeof(protocol::GpuHdrMetadata));
static_assert(sizeof(virtio_gpu_uml_set_scanout_description) ==
    sizeof(protocol::GpuScanoutDescription));
#define UML_GPU_WIRE_FIELD(kernelType, kernelField, hostType, hostField) \
    static_assert(offsetof(kernelType, kernelField) == \
        offsetof(hostType, hostField))
UML_GPU_WIRE_FIELD(virtio_gpu_uml_set_scanout_description, version,
    protocol::GpuScanoutDescription, version);
UML_GPU_WIRE_FIELD(virtio_gpu_uml_set_scanout_description, scanout_id,
    protocol::GpuScanoutDescription, scanoutId);
UML_GPU_WIRE_FIELD(virtio_gpu_uml_set_scanout_description, colorimetry,
    protocol::GpuScanoutDescription, colorimetry);
UML_GPU_WIRE_FIELD(virtio_gpu_uml_set_scanout_description, flags,
    protocol::GpuScanoutDescription, flags);
UML_GPU_WIRE_FIELD(virtio_gpu_uml_set_scanout_description, metadata,
    protocol::GpuScanoutDescription, metadata);
UML_GPU_WIRE_FIELD(virtio_gpu_uml_set_scanout_description, reserved,
    protocol::GpuScanoutDescription, reserved);
UML_GPU_WIRE_FIELD(virtio_gpu_uml_hdr_metadata, metadata_type,
    protocol::GpuHdrMetadata, metadataType);
UML_GPU_WIRE_FIELD(virtio_gpu_uml_hdr_metadata, eotf,
    protocol::GpuHdrMetadata, eotf);
UML_GPU_WIRE_FIELD(virtio_gpu_uml_hdr_metadata, static_metadata_type,
    protocol::GpuHdrMetadata, staticMetadataType);
UML_GPU_WIRE_FIELD(virtio_gpu_uml_hdr_metadata, display_primaries,
    protocol::GpuHdrMetadata, displayPrimaries);
UML_GPU_WIRE_FIELD(virtio_gpu_uml_hdr_metadata, white_point,
    protocol::GpuHdrMetadata, whitePoint);
UML_GPU_WIRE_FIELD(virtio_gpu_uml_hdr_metadata, max_display_mastering_luminance,
    protocol::GpuHdrMetadata, maxDisplayMasteringLuminance);
UML_GPU_WIRE_FIELD(virtio_gpu_uml_hdr_metadata, min_display_mastering_luminance,
    protocol::GpuHdrMetadata, minDisplayMasteringLuminance);
UML_GPU_WIRE_FIELD(virtio_gpu_uml_hdr_metadata, max_cll,
    protocol::GpuHdrMetadata, maxCll);
UML_GPU_WIRE_FIELD(virtio_gpu_uml_hdr_metadata, max_fall,
    protocol::GpuHdrMetadata, maxFall);
#undef UML_GPU_WIRE_FIELD

/* The size of the memory reply with no holder, and with every holder. */
constexpr std::size_t memoryReplyFixedSize = sizeof(virtio_gpu_uml_memory);
constexpr std::size_t memoryReplyMaximumSize = memoryReplyFixedSize +
    VIRTIO_GPU_UML_MAX_HOLDERS * sizeof(virtio_gpu_uml_memory_holder);

/* A resource's room in the ledger, given back unless the command commits. */
class LedgerReservation {
public:
    LedgerReservation(ContextMemoryLedger& ledger, std::uint32_t resourceId)
        : ledger_(ledger), resourceId_(resourceId)
    {
        ledger_.reserveResource(resourceId_);
    }
    LedgerReservation(const LedgerReservation&) = delete;
    LedgerReservation& operator=(const LedgerReservation&) = delete;
    ~LedgerReservation()
    {
        if (!committed_)
            ledger_.resourceReleased(resourceId_);
    }
    void commit() noexcept { committed_ = true; }

private:
    ContextMemoryLedger& ledger_;
    std::uint32_t resourceId_;
    bool committed_ {};
};

/* A blob scanout the renderer answered with a native Metal texture is backed
 * by a host allocation; the descriptor the guest exported for it names that
 * allocation and never carries its pixels. Reading it back therefore
 * publishes zeros, which is indistinguishable from a black frame the guest
 * drew, so say once that this happened. */
void reportNativeScanoutFallback() noexcept
{
    static std::atomic_bool reported;
    if (!reported.exchange(true, std::memory_order_relaxed)) {
        std::fputs(
            "Virtio-GPU: a native scanout fell back to CPU readback; its "
            "blob names a host allocation and holds no pixels\n",
            stderr);
    }
}

/* Sets the bit of a Virgl format in the mask of formats that starts at the
 * given offset of a capability set; a set too short to hold the mask is left
 * as it is. */
void addFormatToMask(
    std::span<std::uint8_t> capset,
    std::size_t maskOffset,
    std::uint32_t format) noexcept
{
    const std::size_t wordOffset = maskOffset +
        std::size_t {format / 32U} * sizeof(std::uint32_t);
    if (format >= protocol::virglFormatMaskBytes * 8U ||
        maskOffset > capset.size() ||
        capset.size() - maskOffset < protocol::virglFormatMaskBytes)
        return;
    std::uint32_t word = 0;
    std::memcpy(&word, capset.data() + wordOffset, sizeof(word));
    word |= std::uint32_t {1} << (format % 32U);
    std::memcpy(capset.data() + wordOffset, &word, sizeof(word));
}

template<typename Structure>
const Structure* readStructure(std::span<const std::uint8_t> bytes)
{
    if (bytes.size() < sizeof(Structure))
        return nullptr;
    return reinterpret_cast<const Structure*>(bytes.data());
}

/* The resource a command's structure names: 0 when the request is too short
 * to carry one, and the command fails on its own then. */
template<typename Structure>
[[nodiscard]] std::uint32_t resourceNamedBy(std::span<const std::uint8_t> request)
{
    const auto* body = readStructure<Structure>(request);
    return body != nullptr ? body->resourceId : std::uint32_t {0};
}

/* The size of a control command's successful reply. GET_CAPSET's reply also
 * carries the capability set after its header. */
[[nodiscard]] constexpr std::size_t replySize(
    protocol::GpuCommand command) noexcept
{
    switch (command) {
    case protocol::GpuCommand::getDisplayInfo:
        return sizeof(protocol::GpuDisplayInfo);
    case protocol::GpuCommand::getEdid:
        return sizeof(protocol::GpuEdid);
    case protocol::GpuCommand::getCapsetInfo:
        return sizeof(protocol::GpuCapsetInfo);
    case protocol::GpuCommand::resourceMapBlob:
        return sizeof(protocol::GpuMapInfo);
    case protocol::GpuCommand::umlGetMemory:
        return memoryReplyFixedSize;
    default:
        return sizeof(protocol::GpuControlHeader);
    }
}

#if !UML_GPU_SOFTWARE_RENDERER
/* Two formats that differ only in whether the fourth byte is alpha or
 * padding store their colour channels identically. The native texture lookup
 * that compares them has no software-renderer counterpart. A 10-bit scanout
 * is named by the private A2 code, by the private X2 code, and, for a texture
 * of the renderer, by VIRGL_FORMAT_R10G10B10A2_UNORM: one layout. */
[[nodiscard]] std::uint32_t formatLayout(std::uint32_t format) noexcept
{
    if (format == protocol::virglFormatR10G10B10A2 ||
        protocol::isScanout10BitFormat(format)) {
        return protocol::gpuFormatUmlR10G10B10A2;
    }
    switch (static_cast<protocol::GpuFormat>(format)) {
    case protocol::GpuFormat::b8g8r8x8Unorm:
        return static_cast<std::uint32_t>(protocol::GpuFormat::b8g8r8a8Unorm);
    case protocol::GpuFormat::x8r8g8b8Unorm:
        return static_cast<std::uint32_t>(protocol::GpuFormat::a8r8g8b8Unorm);
    case protocol::GpuFormat::r8g8b8x8Unorm:
        return static_cast<std::uint32_t>(protocol::GpuFormat::r8g8b8a8Unorm);
    case protocol::GpuFormat::x8b8g8r8Unorm:
        return static_cast<std::uint32_t>(protocol::GpuFormat::a8b8g8r8Unorm);
    default:
        return format;
    }
}
#endif

/* The format a Virgl 3D resource is scanned out in. The kernel sends no
 * format with a 3D SET_SCANOUT, so the resource's own names it, in the
 * renderer's numbering: the 8-bit layouts share the wire's numbers, and
 * R10G10B10A2 is the private A2 layout under the renderer's name. */
[[nodiscard]] protocol::GpuFormat scanoutFormatOfVirglResource(
    protocol::GpuFormat format) noexcept
{
    return static_cast<std::uint32_t>(format) ==
            protocol::virglFormatR10G10B10A2 ?
        static_cast<protocol::GpuFormat>(protocol::gpuFormatUmlR10G10B10A2) :
        format;
}

bool supportedFormat(std::uint32_t format)
{
    switch (static_cast<protocol::GpuFormat>(format)) {
    case protocol::GpuFormat::b8g8r8a8Unorm:
    case protocol::GpuFormat::b8g8r8x8Unorm:
    case protocol::GpuFormat::a8r8g8b8Unorm:
    case protocol::GpuFormat::x8r8g8b8Unorm:
    case protocol::GpuFormat::r8g8b8a8Unorm:
    case protocol::GpuFormat::x8b8g8r8Unorm:
    case protocol::GpuFormat::a8b8g8r8Unorm:
    case protocol::GpuFormat::r8g8b8x8Unorm:
        return true;
    default:
        return false;
    }
}

/* The two private 10-bit scanout formats, which a driver sends only when it
 * negotiated the 10-bit feature. */
bool scanout10BitFormat(std::uint32_t format) noexcept
{
    return protocol::isScanout10BitFormat(format);
}

bool backingRangeFits(std::uint64_t address, std::uint32_t length)
{
    return length != 0 &&
        address <= std::numeric_limits<std::uint64_t>::max() - length;
}

bool rectangleFits(
    const protocol::GpuRectangle& rectangle,
    std::uint32_t width,
    std::uint32_t height)
{
    return rectangle.width != 0 && rectangle.height != 0 &&
        rectangle.x <= width && rectangle.y <= height &&
        rectangle.width <= width - rectangle.x &&
        rectangle.height <= height - rectangle.y;
}

bool linearImageRangeFits(
    std::uint64_t size,
    std::uint32_t offset,
    std::uint32_t stride,
    std::uint32_t width,
    std::uint32_t height)
{
    if (width == 0 || height == 0)
        return false;
    const auto rowBytes =
        static_cast<std::uint64_t>(width) * protocol::gpuBytesPerPixel;
    if (stride < rowBytes || offset > size)
        return false;
    const auto remaining = size - offset;
    const auto precedingRows = static_cast<std::uint64_t>(height - 1U);
    return precedingRows <=
            (std::numeric_limits<std::uint64_t>::max() - rowBytes) / stride &&
        precedingRows * stride + rowBytes <= remaining;
}

std::optional<std::size_t> pixelBufferSize(
    std::uint32_t width,
    std::uint32_t height)
{
    if (width == 0 || height == 0)
        return std::nullopt;
    const auto convertedWidth = static_cast<std::size_t>(width);
    if (height >
        std::numeric_limits<std::size_t>::max() / convertedWidth) {
        return std::nullopt;
    }
    const auto pixels = convertedWidth * static_cast<std::size_t>(height);
    if (pixels >
        std::numeric_limits<std::size_t>::max() /
            protocol::gpuBytesPerPixel) {
        return std::nullopt;
    }
    return pixels * protocol::gpuBytesPerPixel;
}

std::optional<protocol::GpuRectangle> intersectRectangles(
    const protocol::GpuRectangle& first,
    const protocol::GpuRectangle& second)
{
    const auto left = std::max(first.x, second.x);
    const auto top = std::max(first.y, second.y);
    const auto right = std::min(
        static_cast<std::uint64_t>(first.x) + first.width,
        static_cast<std::uint64_t>(second.x) + second.width);
    const auto bottom = std::min(
        static_cast<std::uint64_t>(first.y) + first.height,
        static_cast<std::uint64_t>(second.y) + second.height);
    if (right <= left || bottom <= top)
        return std::nullopt;
    return protocol::GpuRectangle {
        .x = left,
        .y = top,
        .width = static_cast<std::uint32_t>(right - left),
        .height = static_cast<std::uint32_t>(bottom - top),
    };
}

/* The smallest rectangle that holds both. */
protocol::GpuRectangle unionRectangles(
    const protocol::GpuRectangle& first,
    const protocol::GpuRectangle& second)
{
    const auto left = std::min(first.x, second.x);
    const auto top = std::min(first.y, second.y);
    const auto right = std::max(
        static_cast<std::uint64_t>(first.x) + first.width,
        static_cast<std::uint64_t>(second.x) + second.width);
    const auto bottom = std::max(
        static_cast<std::uint64_t>(first.y) + first.height,
        static_cast<std::uint64_t>(second.y) + second.height);
    return protocol::GpuRectangle {
        .x = left,
        .y = top,
        .width = static_cast<std::uint32_t>(right - left),
        .height = static_cast<std::uint32_t>(bottom - top),
    };
}

std::uint16_t physicalMillimeters(
    std::uint32_t pixels,
    std::uint32_t dotsPerInch)
{
    const auto numerator =
        static_cast<std::uint64_t>(pixels) * 254U +
        static_cast<std::uint64_t>(dotsPerInch) * 5U;
    const auto millimeters = numerator /
        (static_cast<std::uint64_t>(dotsPerInch) * 10U);
    return static_cast<std::uint16_t>(std::clamp<std::uint64_t>(
        millimeters, 1U, protocol::maximumEdidDimension));
}

void writeMonitorDescriptor(
    std::array<std::uint8_t, protocol::baseEdidSize>& edid,
    std::size_t offset,
    std::uint8_t tag,
    std::string_view text = {})
{
    std::fill_n(edid.begin() + offset, 18, 0);
    edid[offset + 3U] = tag;
    if (text.empty())
        return;
    std::fill_n(edid.begin() + offset + 5U, 13, ' ');
    const auto length = std::min<std::size_t>(text.size(), 12U);
    std::copy_n(text.begin(), length, edid.begin() + offset + 5U);
    edid[offset + 5U + length] = '\n';
}

std::array<std::uint8_t, protocol::baseEdidSize> makeEdid(
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t dotsPerInch,
    std::uint32_t requestedRefreshRate)
{
    std::array<std::uint8_t, protocol::baseEdidSize> edid {};
    constexpr std::array<std::uint8_t, 8> header {
        0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    std::copy(header.begin(), header.end(), edid.begin());
    // Big-endian EISA manufacturer ID "UML" and a little-endian product ID.
    edid[8] = 0x55;
    edid[9] = 0xac;
    edid[10] = 0x01;
    edid[16] = 1;
    edid[17] = 36; // 2026, relative to EDID's 1990 epoch.
    edid[18] = 1;
    edid[19] = 4;
    edid[20] = 0x80; // Digital display input.

    const auto widthMillimeters =
        physicalMillimeters(width, dotsPerInch);
    const auto heightMillimeters =
        physicalMillimeters(height, dotsPerInch);
    edid[21] = static_cast<std::uint8_t>(std::clamp<unsigned>(
        (widthMillimeters + 5U) / 10U, 1U, 255U));
    edid[22] = static_cast<std::uint8_t>(std::clamp<unsigned>(
        (heightMillimeters + 5U) / 10U, 1U, 255U));
    edid[23] = 120; // Gamma 2.2.
    edid[24] = 0x06; // sRGB and the first detailed timing is preferred.
    constexpr std::array<std::uint8_t, 10> srgbChromaticity {
        0xee, 0x91, 0xa3, 0x54, 0x4c,
        0x99, 0x26, 0x0f, 0x50, 0x54};
    std::copy(
        srgbChromaticity.begin(), srgbChromaticity.end(),
        edid.begin() + 25U);
    std::fill(edid.begin() + 38U, edid.begin() + 54U, 0x01);

    const auto blanking = edidBlanking(width, height);
    const auto horizontalBlank = blanking.horizontal;
    const auto verticalBlank = blanking.vertical;
    const auto horizontalSyncOffset = std::min<std::uint32_t>(
        1023U, std::max<std::uint32_t>(8U, horizontalBlank / 3U));
    const auto horizontalSyncPulse = std::min<std::uint32_t>(
        1023U, std::max<std::uint32_t>(8U, horizontalBlank / 3U));
    constexpr std::uint32_t verticalSyncOffset = 3;
    constexpr std::uint32_t verticalSyncPulse = 5;
    /* The one mode is 60 Hz, or 120 Hz when the display was granted it and
     * the clock states it. A size whose 120 Hz clock does not fit is the 60 Hz
     * mode, not a clamped clock that no longer says the rate. */
    const std::uint64_t refreshRate =
        modeRefreshRate(width, height, requestedRefreshRate);
    const auto clock = std::clamp<std::uint64_t>(
        detailedTimingClock(width, height, blanking, refreshRate),
        1U,
        maximumDetailedTimingClock);

    constexpr std::size_t timing = 54;
    edid[timing] = static_cast<std::uint8_t>(clock);
    edid[timing + 1U] = static_cast<std::uint8_t>(clock >> 8U);
    edid[timing + 2U] = static_cast<std::uint8_t>(width);
    edid[timing + 3U] = static_cast<std::uint8_t>(horizontalBlank);
    edid[timing + 4U] = static_cast<std::uint8_t>(
        ((width >> 8U) << 4U) | (horizontalBlank >> 8U));
    edid[timing + 5U] = static_cast<std::uint8_t>(height);
    edid[timing + 6U] = static_cast<std::uint8_t>(verticalBlank);
    edid[timing + 7U] = static_cast<std::uint8_t>(
        ((height >> 8U) << 4U) | (verticalBlank >> 8U));
    edid[timing + 8U] = static_cast<std::uint8_t>(horizontalSyncOffset);
    edid[timing + 9U] = static_cast<std::uint8_t>(horizontalSyncPulse);
    edid[timing + 10U] = static_cast<std::uint8_t>(
        (verticalSyncOffset << 4U) | verticalSyncPulse);
    edid[timing + 11U] = static_cast<std::uint8_t>(
        ((horizontalSyncOffset >> 8U) << 6U) |
        ((horizontalSyncPulse >> 8U) << 4U));
    edid[timing + 12U] = static_cast<std::uint8_t>(widthMillimeters);
    edid[timing + 13U] = static_cast<std::uint8_t>(heightMillimeters);
    edid[timing + 14U] = static_cast<std::uint8_t>(
        ((widthMillimeters >> 8U) << 4U) |
        (heightMillimeters >> 8U));
    edid[timing + 17U] = 0x1e; // Non-interlaced separate positive sync.

    writeMonitorDescriptor(edid, 72, 0xfc, "Kernarium");
    writeMonitorDescriptor(edid, 90, 0x10);
    writeMonitorDescriptor(edid, 108, 0x10);
    edid[126] = 0;
    unsigned checksum = 0;
    for (std::size_t index = 0; index < 127U; ++index)
        checksum += edid[index];
    edid[127] = static_cast<std::uint8_t>(0U - checksum);
    return edid;
}

#if !UML_GPU_DEVICE_TESTING
/* What a refused Venus allocation's wait reads and tells: the display's
 * ledger and the terms of the guest's reclaimer, and the renderer's pool. */
class DisplayReclaimHost final : public ReclaimWait::Host {
public:
    explicit DisplayReclaimHost(Display& display) noexcept
        : display_(display)
    {
    }

    [[nodiscard]] ReclaimWait::Clock::time_point now() const noexcept override
    {
        return ReclaimWait::Clock::now();
    }
    void sleep(ReclaimWait::Clock::duration duration) noexcept override
    {
        std::this_thread::sleep_for(duration);
    }
    [[nodiscard]] bool reclaimerArmed() const noexcept override
    {
        return display_.guestReclaims();
    }
    [[nodiscard]] std::optional<std::uint64_t> shortfall(
        std::uint64_t bytes) const noexcept override
    {
        const auto memory = VirglRenderer::deviceMemory();
        if (!memory)
            return std::nullopt;
        /* The pool charges whole host pages. */
        const auto page = static_cast<std::uint64_t>(getpagesize());
        const std::uint64_t padding = (page - bytes % page) % page;
        const std::uint64_t charged =
            bytes > std::numeric_limits<std::uint64_t>::max() - padding
            ? std::numeric_limits<std::uint64_t>::max()
            : bytes + padding;
        const std::uint64_t ceiling = memory->ceilingBytes != 0
            ? memory->ceilingBytes
            : memory->budgetBytes;
        if (charged > ceiling)
            return std::numeric_limits<std::uint64_t>::max();
        const std::uint64_t room = ceiling - charged;
        return memory->usageBytes > room ? memory->usageBytes - room : 0;
    }
    [[nodiscard]] std::uint32_t processOf(
        std::uint32_t contextId) const noexcept override
    {
        return display_.graphicsLedger().processOf(contextId);
    }
    [[nodiscard]] std::vector<ReclaimWait::Holder> candidates() const override
    {
        const auto snapshot = display_.graphicsLedger().snapshot(now(),
            std::numeric_limits<std::size_t>::max(),
            display_.guestReclaimMinimumIdle(),
            display_.guestReclaimMinimumBytes());
        std::vector<ReclaimWait::Holder> holders;
        holders.reserve(snapshot.holders.size());
        for (const auto& holder : snapshot.holders) {
            if (holder.pid != 0)
                holders.push_back({.pid = holder.pid, .bytes = holder.bytes});
        }
        return holders;
    }
    [[nodiscard]] bool holds(std::uint32_t pid) const noexcept override
    {
        return display_.graphicsLedger().hasProcess(pid);
    }
    void announce() noexcept override { display_.recordMemoryWait(); }
    void finished(bool admitted, ReclaimWait::Clock::duration waited,
        std::uint64_t bytes) noexcept override
    {
        std::fprintf(stderr,
            "uml: a refused GPU allocation of %llu bytes waited %lld ms for "
            "the guest to free memory, and was %s\n",
            static_cast<unsigned long long>(bytes),
            static_cast<long long>(
                std::chrono::duration_cast<std::chrono::milliseconds>(waited)
                    .count()),
            admitted ? "made" : "refused");
    }

private:
    Display& display_;
};
#endif

} // namespace

#if UML_GPU_DEVICE_TESTING
VirtioGpuDevice::VirtioGpuDevice(
    testing::VirtioGpuDeviceDependencies& dependencies,
    GuestReader guestReader,
    GuestMapper guestMapper,
    std::uint32_t dotsPerInch)
    : dependencies_(dependencies)
    , guestReader_(std::move(guestReader))
    , guestMapper_(std::move(guestMapper))
    , dotsPerInch_(dotsPerInch)
{
    sharedMemoryActions_.reserve(protocol::maximumHostVisibleBlobResources);
    blobMappingOwners_.resize(protocol::maximumHostVisibleBlobResources);
}
#else
VirtioGpuDevice::VirtioGpuDevice(
    Display& display,
    GuestReader guestReader,
    GuestMapper guestMapper,
    std::uint32_t dotsPerInch)
    : display_(display)
    , guestReader_(std::move(guestReader))
    , guestMapper_(std::move(guestMapper))
    , dotsPerInch_(dotsPerInch)
{
    sharedMemoryActions_.reserve(protocol::maximumHostVisibleBlobResources);
    blobMappingOwners_.resize(protocol::maximumHostVisibleBlobResources);
    /* A Venus guest's allocation is decided on the render server's thread,
     * long after the guest's command left this device, so the renderer
     * reports a refusal to the display itself. It stops when the renderer
     * goes, with this device. */
    VirglRenderer::setMemoryRefusalObserver(
        [](void* display) noexcept {
            static_cast<Display*>(display)->recordMemoryRefusal();
        },
        &display_);
    /* The same thread reports the device memory a Venus context holds, and
     * the display's ledger credits it to the context. */
    VirglRenderer::setMemoryAccountObserver(
        [](void* ledger, std::uint32_t contextId,
            std::int64_t delta) noexcept {
            static_cast<ContextMemoryLedger*>(ledger)->venusMemory(
                contextId, delta);
        },
        &display_.graphicsLedger());
    /* And a Venus allocation the pool refused waits there, on the thread
     * that runs it, for the guest's reclaimer to make room. */
    VirglRenderer::setMemoryWaitObserver(
        [](void* display, std::uint32_t contextId, std::uint64_t bytes,
            std::uint32_t attempt) noexcept {
            auto& target = *static_cast<Display*>(display);
            DisplayReclaimHost host(target);
            try {
                return target.reclaimWait().wait(
                    host, contextId, bytes, attempt);
            } catch (...) {
                return false;
            }
        },
        [](void* display, bool admitted) noexcept {
            auto& target = *static_cast<Display*>(display);
            DisplayReclaimHost host(target);
            target.reclaimWait().waited(host, admitted);
        },
        &display_);
}
#endif

VirtioGpuDevice::~VirtioGpuDevice()
{
    reset();
}

std::span<std::uint32_t> VirtioGpuDevice::blobMappingPages(
    std::uint64_t offset, std::uint64_t size) noexcept
{
    // Callers validate alignment and extent before reserving an aperture range.
    return std::span {blobMappingOwners_}.subspan(
        offset / protocol::hostVisibleSharedMemoryAlignment,
        size / protocol::hostVisibleSharedMemoryAlignment);
}

void VirtioGpuDevice::releaseBlobScanout() noexcept
{
    if (scanoutMapping_ != nullptr) {
        UML_GPU_RENDERER.unmapResource(scanoutResource_);
        scanoutMapping_ = nullptr;
        scanoutMappingSize_ = 0;
    }
    if (scanoutTexture_ != nullptr) {
        UML_GPU_RENDERER.releaseBlobScanout(scanoutTexture_);
        scanoutTexture_ = nullptr;
    }
    scanoutVirglBlob_ = false;
    pendingScanout_.reset();
    scanoutFormat_ = {};
    scanoutWidth_ = 0;
    scanoutHeight_ = 0;
    scanoutStride_ = 0;
    scanoutOffset_ = 0;
}

void VirtioGpuDevice::clearScanout() noexcept
{
    releaseBlobScanout();
    std::vector<std::uint8_t>().swap(readbackStaging_);
    scanoutResource_ = protocol::invalidResourceId;
    scanoutRectangle_ = {};
    UML_GPU_DISPLAY.setGuestScanoutActive(false);
    UML_GPU_DISPLAY.clear();
}

protocol::GpuResponse VirtioGpuDevice::presentReadback(
    std::uint32_t resourceId,
    protocol::GpuFormat format,
    const protocol::GpuRectangle& damage,
    const FrameDescription& description)
{
    UML_GPU_DISPLAY.recordCpuFallbackFrame();
    const auto fallbackDamage =
        UML_GPU_DISPLAY.needsFullCpuFallbackFor(description) ?
        scanoutRectangle_ : damage;
    const auto stagingBytes = pixelBufferSize(
        scanoutRectangle_.width, scanoutRectangle_.height);
    const auto readbackBytes = pixelBufferSize(
        fallbackDamage.width, fallbackDamage.height);
    if (!stagingBytes || !readbackBytes || *readbackBytes > *stagingBytes)
        return protocol::GpuResponse::errorUnspecified;
    const auto readbackRowBytes =
        static_cast<std::size_t>(fallbackDamage.width) *
        protocol::gpuBytesPerPixel;
    try {
        /* The first readback of a scanout sizes the staging to all of it,
         * and later ones reuse it until the scanout changes. A scanout that
         * the display always takes as a Metal texture never allocates it. */
        if (readbackStaging_.size() != *stagingBytes)
            readbackStaging_.resize(*stagingBytes);
        const auto readback = std::span<std::uint8_t>(readbackStaging_)
            .first(*readbackBytes);
        if (UML_GPU_RENDERER.readResourceRectangle(
                resourceId,
                readback,
                fallbackDamage.x,
                fallbackDamage.y,
                fallbackDamage.width,
                fallbackDamage.height) != 0) {
            return protocol::GpuResponse::errorUnspecified;
        }
        UML_GPU_DISPLAY.update(
            std::span<const std::uint8_t>(readback),
            fallbackDamage.width,
            fallbackDamage.height,
            readbackRowBytes,
            format,
            0,
            0,
            fallbackDamage.x - scanoutRectangle_.x,
            fallbackDamage.y - scanoutRectangle_.y,
            fallbackDamage.width,
            fallbackDamage.height,
            description);
    } catch (const std::bad_alloc&) {
        return protocol::GpuResponse::errorOutOfMemory;
    } catch (...) {
        return protocol::GpuResponse::errorUnspecified;
    }
    return protocol::GpuResponse::okNoData;
}

void VirtioGpuDevice::holdPendingScanout(
    std::uint32_t resourceId,
    const protocol::GpuRectangle& damage,
    const FrameDescription& description)
{
    if (pendingScanout_ && pendingScanout_->resourceId == resourceId) {
        pendingScanout_->damage =
            unionRectangles(pendingScanout_->damage, damage);
        pendingScanout_->description = description;
    } else {
        pendingScanout_ = PendingScanout {
            .resourceId = resourceId,
            .damage = damage,
            .description = description,
            .firstHeldAt = std::chrono::steady_clock::now(),
        };
    }
}

protocol::GpuResponse VirtioGpuDevice::presentVirglScanout(
    std::uint32_t resourceId,
    const VirglScanoutSource& source,
    const protocol::GpuRectangle& flushed,
    const FrameDescription& description,
    [[maybe_unused]] bool fromPoll)
{
    protocol::GpuRectangle damage = flushed;
    /* What earlier flushes of this scanout changed and were held back is shown
     * with this one, whichever way it ends: the picture that is presented
     * holds all of it, and a held flush is dropped once one is shown. */
    if (!fromPoll && pendingScanout_ &&
        pendingScanout_->resourceId == resourceId)
        damage = unionRectangles(pendingScanout_->damage, flushed);
    /* The guest flushes a scanout only once the fence of the rendering it
     * shows has retired, and a Virgl context fence retires only when the
     * host GPU has finished that work. Where the GPU still writes the texture
     * (a guest that draws into what it shows), the renderer says so without
     * waiting for it, though the switch of context it asks from has waited for
     * the old context's driver thread, and the display keeps its picture until
     * the poll finds it ready. */
#if !UML_GPU_SOFTWARE_RENDERER
    VirglRenderer::NativeTexture nativeTexture;
    int textureResult = UML_GPU_RENDERER.resourceMetalTexture(
        resourceId, nativeTexture);
    /* A guest that draws into the scanout it shows, and flushes it again
     * before the last picture was ready, is never found idle by a poll: the
     * flush that finds the same picture overdue waits for it. */
    if (textureResult == EAGAIN && !fromPoll && pendingScanout_ &&
        pendingScanout_->resourceId == resourceId &&
        std::chrono::steady_clock::now() - pendingScanout_->firstHeldAt >=
            pendingScanoutPatience) {
        textureResult = UML_GPU_RENDERER.resourceMetalTextureWaiting(
            resourceId, nativeTexture);
        /* The wait is bounded to about a frame, and a picture it did not find
         * done stays held. Another is a patience away, so a writer that keeps
         * its picture busy costs this thread a frame in a hundred
         * milliseconds, not every flush. */
        if (textureResult == EAGAIN)
            pendingScanout_->firstHeldAt = std::chrono::steady_clock::now();
    }
    if (textureResult == EAGAIN) {
        holdPendingScanout(resourceId, damage, description);
        return protocol::GpuResponse::okNoData;
    }
    if (textureResult == 0 &&
        (nativeTexture.width != source.width ||
         nativeTexture.height != source.height ||
         (source.blob &&
          (scanoutOffset_ != 0 ||
           formatLayout(nativeTexture.format) !=
               formatLayout(static_cast<std::uint32_t>(source.format)))))) {
        textureResult = EINVAL;
    }
    const auto outcome = textureResult == 0
        ? UML_GPU_DISPLAY.presentMetal(MetalScanout {
              .texture = nativeTexture.texture,
              .sourceWidth = source.width,
              .sourceHeight = source.height,
              .sourceX = scanoutRectangle_.x,
              .sourceY = scanoutRectangle_.y,
              .width = scanoutRectangle_.width,
              .height = scanoutRectangle_.height,
              .damageX = damage.x,
              .damageY = damage.y,
              .damageWidth = damage.width,
              .damageHeight = damage.height,
              .flipped = nativeTexture.bottomUp,
              .description = description,
          })
        : PresentOutcome::unsupported;
    if (presentAccepted(outcome)) {
        /* A dropped frame is success for the guest: it renders on its own
         * timeline and the host presents the newest frame it can. */
        pendingScanout_.reset();
        return protocol::GpuResponse::okNoData;
    }
#endif
    pendingScanout_.reset();
    return presentReadback(resourceId, source.format, damage, description);
}

void VirtioGpuDevice::pollPendingScanout() noexcept
{
    if (!pendingScanout_)
        return;
    const auto pending = *pendingScanout_;
    /* The scanout changed since the flush: what it showed is not wanted. */
    if (scanoutResource_ != pending.resourceId) {
        pendingScanout_.reset();
        return;
    }
    VirglScanoutSource source;
    if (const auto virgl = virglResources_.find(pending.resourceId);
        virgl != virglResources_.end()) {
        source = {
            .width = virgl->second.width,
            .height = virgl->second.height,
            .format = scanoutFormatOfVirglResource(virgl->second.format),
        };
    } else if (blobResources_.contains(pending.resourceId) &&
               scanoutVirglBlob_) {
        source = {
            .width = scanoutWidth_,
            .height = scanoutHeight_,
            .format = scanoutFormat_,
            .blob = true,
        };
    } else {
        pendingScanout_.reset();
        return;
    }
    /* A flush that finds the texture still busy leaves itself pending; any
     * other outcome ends it, and a failure is the next flush's to answer. */
    try {
        (void)presentVirglScanout(
            pending.resourceId,
            source,
            pending.damage,
            pending.description,
            true);
    } catch (...) {
        pendingScanout_.reset();
    }
}

protocol::GpuConfig VirtioGpuDevice::config() const noexcept
{
    std::uint32_t events = 0;
    if (displayGeneration_ != clearedDisplayGeneration_)
        events |= protocol::gpuEventDisplay;
    if (memoryGeneration_ != clearedMemoryGeneration_)
        events |= protocol::gpuEventMemory;
    return {
        .eventsRead = events,
        .eventsClear = 0,
        .scanoutCount = protocol::primaryScanoutId + 1U,
        .capsetCount = protocol::venusCapsetIndex +
            (UML_GPU_VENUS_OFFERED ? 1U : 0U),
    };
}

void VirtioGpuDevice::recordConfigRead(
    std::uint32_t offset,
    std::uint32_t size) noexcept
{
    constexpr std::uint32_t eventsReadOffset =
        offsetof(protocol::GpuConfig, eventsRead);
    constexpr std::uint32_t eventsReadEnd =
        eventsReadOffset + sizeof(protocol::GpuConfig::eventsRead);
    const auto readEnd =
        static_cast<std::uint64_t>(offset) + size;
    if (offset <= eventsReadOffset && readEnd >= eventsReadEnd) {
        /* events_clear acknowledges the generation whose events_read field
         * the guest actually received. Unrelated partial config reads must
         * not advance this snapshot. */
        if (displayGeneration_ != clearedDisplayGeneration_)
            reportedDisplayGeneration_ = displayGeneration_;
        if (memoryGeneration_ != clearedMemoryGeneration_)
            reportedMemoryGeneration_ = memoryGeneration_;
    }
}

void VirtioGpuDevice::notifyDisplayChanged() noexcept
{
    ++displayGeneration_;
}

void VirtioGpuDevice::clearEvents(std::uint32_t events) noexcept
{
    if ((events & protocol::gpuEventDisplay) != 0)
        clearedDisplayGeneration_ = reportedDisplayGeneration_;
    if ((events & protocol::gpuEventMemory) != 0)
        clearedMemoryGeneration_ = reportedMemoryGeneration_;
}

bool VirtioGpuDevice::memoryEventPending() const noexcept
{
    return memoryGeneration_ != clearedMemoryGeneration_;
}

bool VirtioGpuDevice::offersMemoryReport() const noexcept
{
    return UML_GPU_DEVICE_MEMORY.has_value();
}

bool VirtioGpuDevice::offersScanout10Bit() const noexcept
{
    const auto colour = UML_GPU_DISPLAY.colourOptions();
    return protocol::productOffersScanout10Bit || colour.test.offerScanout10Bit || colour.wideRun;
}

void VirtioGpuDevice::featuresNegotiated(std::uint64_t features) noexcept
{
    colourNegotiated_ =
        (features & protocol::virtioGpuFeatureUmlColor) != 0;
    /* The 10-bit formats are valid only with the colour extension. */
    scanout10BitNegotiated_ = colourNegotiated_ &&
        (features & protocol::virtioGpuFeatureUmlScanout10Bit) != 0;
    /* A negotiation starts the extension over, whatever it keeps: the
     * description in force goes, so that one that survived into a second
     * SET_FEATURES with the extension still on cannot colour the frames of a
     * driver that has not described any, the EDID is judged again, and a
     * scanout in a format the driver no longer has is dropped. */
    colourNotOfferedReported_ = false;
    descriptionNotAdvertisedReported_ = false;
    descriptionReceived_ = false;
    descriptionChangesSeen_ = 0;
    setDescription({}, "features negotiated");
    if (scanoutResource_ != protocol::invalidResourceId &&
        !scanoutFormatAccepted()) {
        clearScanout();
    }
}

void VirtioGpuDevice::controlQueueResumed() noexcept
{
    /* The description stays in force: the requests the device kept across the
     * suspend were made under it, and the driver's first commit after it
     * describes again whatever it holds. Only the next description is said,
     * as the first of the resume. */
    descriptionReceived_ = false;
}

bool VirtioGpuDevice::acceptsFormat(std::uint32_t format) const noexcept
{
    return supportedFormat(format) ||
        (scanout10BitNegotiated_ && scanout10BitFormat(format));
}

bool VirtioGpuDevice::refusesPrivateFormat(std::uint32_t format) const noexcept
{
    return scanout10BitFormat(format) && !scanout10BitNegotiated_;
}

bool VirtioGpuDevice::scanoutFormatAccepted() const noexcept
{
    if (const auto iterator = resources_.find(scanoutResource_);
        iterator != resources_.end()) {
        return acceptsFormat(static_cast<std::uint32_t>(iterator->second.format));
    }
    if (const auto virgl = virglResources_.find(scanoutResource_);
        virgl != virglResources_.end()) {
        return acceptsFormat(static_cast<std::uint32_t>(
            scanoutFormatOfVirglResource(virgl->second.format)));
    }
    if (blobResources_.contains(scanoutResource_))
        return acceptsFormat(static_cast<std::uint32_t>(scanoutFormat_));
    return true;
}

void VirtioGpuDevice::log(std::string_view line) const noexcept
{
#if UML_GPU_DEVICE_TESTING
    dependencies_.log(line);
#else
    std::fprintf(
        stderr, "%.*s\n", static_cast<int>(line.size()), line.data());
#endif
}

namespace {

/* How many changes of description a connection has logged each before the
 * log takes the powers of two only. */
constexpr std::uint32_t descriptionChangesLogged = 32;

/* The refused blob creations logged each before the log takes the powers of
 * two only, so that a guest cannot fill the log. */
constexpr std::uint32_t blobRefusalsLogged = 16;

/* The text of a description for the log: every field the guest committed. */
std::string describeFrame(const FrameDescription& description)
{
    char text[320];
    if (!description.hasMetadata) {
        std::snprintf(
            text, sizeof(text), "colorimetry=%" PRIu32 " metadata=none",
            description.colorimetry);
        return text;
    }
    std::snprintf(
        text, sizeof(text),
        "colorimetry=%" PRIu32 " eotf=%u primaries=(%u,%u)(%u,%u)(%u,%u) "
        "white=(%u,%u) max_luminance=%u min_luminance=%u max_cll=%u "
        "max_fall=%u",
        description.colorimetry, static_cast<unsigned>(description.eotf),
        description.displayPrimaries[0][0], description.displayPrimaries[0][1],
        description.displayPrimaries[1][0], description.displayPrimaries[1][1],
        description.displayPrimaries[2][0], description.displayPrimaries[2][1],
        description.whitePoint[0], description.whitePoint[1],
        description.maxDisplayMasteringLuminance,
        description.minDisplayMasteringLuminance, description.maxCll,
        description.maxFall);
    return text;
}

} // namespace

void VirtioGpuDevice::logBlobRefusal(
    const char* reason, int rc, std::uint32_t contextId,
    const protocol::GpuResourceCreateBlob* create) noexcept
{
    const auto refusal = ++blobRefusals_;
    if (refusal > blobRefusalsLogged && (refusal & (refusal - 1U)) != 0)
        return;
    /* On the stack: a refusal may be for want of memory. */
    char text[256];
    std::snprintf(
        text, sizeof(text),
        "Virtio-GPU: blob refused (%s, rc %d): context %" PRIu32
        " resource %" PRIu32 " blob %" PRIu64 " size %" PRIu64
        " flags 0x%" PRIx32 ", refusal %" PRIu32,
        reason, rc, contextId, create == nullptr ? 0U : create->resourceId,
        create == nullptr ? std::uint64_t {0} : create->blobId,
        create == nullptr ? std::uint64_t {0} : create->size,
        create == nullptr ? 0U : create->flags, refusal);
    log(text);
}

void VirtioGpuDevice::setDescription(
    const FrameDescription& next, std::string_view cause,
    bool announce) noexcept
{
    if (next == description_ && !announce)
        return;
    /* The display is told when a flush hands it pixels, not now: until then
     * it still holds the frame of the flush before. */
    description_ = next;
    /* A guest that alternates two descriptions writes a line for each, so
     * after a first few the log takes the powers of two only. The first of
     * a connection, a reset or a resume is always said. */
    std::string count;
    if (!announce) {
        const auto changes = ++descriptionChangesSeen_;
        if (changes > descriptionChangesLogged &&
            (changes & (changes - 1U)) != 0) {
            return;
        }
        if (changes > descriptionChangesLogged)
            count = ", change " + std::to_string(changes);
    }
    /* It applies to the flushes after the ones the device has seen. */
    try {
        log("Virtio-GPU: scanout 0 frame description from flush " +
            std::to_string(scanoutFlushes_ + 1U) + " (" + std::string(cause) +
            count + "): " + describeFrame(description_));
    } catch (...) {
    }
}

std::vector<std::uint8_t> VirtioGpuDevice::scanoutDescription(
    const protocol::GpuControlHeader& header,
    std::span<const std::uint8_t> request)
{
    /* The command is unknown to a driver that did not negotiate it. */
    if (!colourNegotiated_)
        return response(header, protocol::GpuResponse::errorUnspecified);
    /* Only the one body there is: a short or long one, a version that is not
     * the first and anything unspecified in it are not understood, and the
     * description in force stays. */
    if (request.size() != sizeof(protocol::GpuScanoutDescription))
        return response(header, protocol::GpuResponse::errorInvalidParameter);
    protocol::GpuScanoutDescription wire {};
    std::memcpy(&wire, request.data(), sizeof(wire));
    if (wire.version != protocol::scanoutDescriptionVersion)
        return response(header, protocol::GpuResponse::errorInvalidParameter);
    if (wire.scanoutId != protocol::primaryScanoutId)
        return response(header, protocol::GpuResponse::errorInvalidScanout);
    const bool metadata =
        (wire.flags & protocol::scanoutDescriptionMetadataPresent) != 0;
    const auto& body = wire.metadata;
    const bool metadataIsZero = std::all_of(
        reinterpret_cast<const std::uint8_t*>(&body),
        reinterpret_cast<const std::uint8_t*>(&body) + sizeof(body),
        [](std::uint8_t byte) { return byte == 0; });
    const bool reservedIsZero = std::all_of(
        wire.reserved.begin(), wire.reserved.end(),
        [](std::uint8_t byte) { return byte == 0; });
    if ((wire.flags & ~protocol::scanoutDescriptionMetadataPresent) != 0 ||
        wire.colorimetry > protocol::maximumColorimetry || !reservedIsZero ||
        (!metadata && !metadataIsZero) ||
        (metadata &&
         (body.metadataType != protocol::hdrMetadataStaticType1 ||
          body.staticMetadataType != 0 || body.eotf > protocol::maximumHdrEotf))) {
        return response(header, protocol::GpuResponse::errorInvalidParameter);
    }
    /* A colour or transfer the display's EDID did not list is refused like a
     * body the host does not know, and the description in force stays: the
     * guest kernel creates the properties that carry it only for a display
     * that offered them, so only a driver that ignores the EDID asks for one
     * (a stale mode, a host that offers less than the last run's). Nothing the
     * display did not advertise reaches the glass, a capture or the VNC
     * conversion. */
    const auto offered = UML_GPU_DISPLAY.colourOptions();
    if (!edid_colour::advertisesDescription(
            offered.capability, offered.test.allowLowHeadroom, wire.colorimetry,
            metadata ? body.eotf : edid_colour::drmEotfSdr)) {
        if (!descriptionNotAdvertisedReported_) {
            descriptionNotAdvertisedReported_ = true;
            log("Virtio-GPU: the frame description (colorimetry " +
                std::to_string(wire.colorimetry) + ", EOTF " +
                std::to_string(metadata ? body.eotf : 0U) +
                ") is not what the display's EDID offers: refused, the "
                "description in force stays");
        }
        return response(header, protocol::GpuResponse::errorInvalidParameter);
    }
    FrameDescription next {.colorimetry = wire.colorimetry};
    if (metadata) {
        next.hasMetadata = true;
        next.eotf = body.eotf;
        /* Element by element: a reference to a packed field is no
         * reference. */
        for (std::size_t primary = 0; primary < 3; ++primary) {
            next.displayPrimaries[primary][0] =
                body.displayPrimaries[primary][0];
            next.displayPrimaries[primary][1] =
                body.displayPrimaries[primary][1];
        }
        next.whitePoint[0] = body.whitePoint[0];
        next.whitePoint[1] = body.whitePoint[1];
        next.maxDisplayMasteringLuminance = body.maxDisplayMasteringLuminance;
        next.minDisplayMasteringLuminance = body.minDisplayMasteringLuminance;
        next.maxCll = body.maxCll;
        next.maxFall = body.maxFall;
    }
    /* The first one after a connection, a reset or a resume is said even
     * when it is what was in force: it is how a log shows the driver sends
     * descriptions at all. */
    const bool first = !descriptionReceived_;
    descriptionReceived_ = true;
    setDescription(next, first ? "command, the first since reset" : "command",
        first);
    return response(header, protocol::GpuResponse::okNoData);
}

void VirtioGpuDevice::setMemoryWake(std::function<void(MemoryWake)> wake)
{
    memoryWake_ = std::move(wake);
    /* A subscription that outlives the call keeps the wake it was made with. */
    if (memoryPressure_.subscribed())
        UML_GPU_LEDGER.setObserver(memoryObserver());
}

std::function<void()> VirtioGpuDevice::memoryObserver()
{
    if (!memoryWake_)
        return {};
    /* A refusal, or an allocation that waits, reaches the ledger's observer
     * as a change does. The ledger calls its observer one call at a time. */
    wokenRefusals_.store(guestMemoryRefusals(), std::memory_order_relaxed);
    return [this, wake = memoryWake_] {
        const std::uint64_t refusals = guestMemoryRefusals();
        const bool refused =
            wokenRefusals_.exchange(refusals, std::memory_order_relaxed) !=
            refusals;
        wake(refused ? MemoryWake::immediate : MemoryWake::coalesced);
    };
}

std::uint64_t VirtioGpuDevice::guestMemoryRefusals() const noexcept
{
    /* An allocation that waits for the guest's reclaimer is told to the guest
     * as a refusal, so the reclaimer acts at once. */
    return UML_GPU_DISPLAY.memoryRefusals() + UML_GPU_DISPLAY.memoryWaits();
}

MemoryPressure::Reading VirtioGpuDevice::memoryReading() const noexcept
{
    MemoryPressure::Reading reading {
        .refusals = guestMemoryRefusals(),
    };
    if (const auto figures = UML_GPU_DEVICE_MEMORY) {
        reading.budgetBytes = figures->budgetBytes;
        reading.usageBytes = figures->usageBytes;
        reading.ceilingBytes = figures->ceilingBytes;
    }
    return reading;
}

bool VirtioGpuDevice::evaluateMemory(
    std::chrono::steady_clock::time_point now) noexcept
{
    if (!memoryPressure_.subscribed())
        return false;
    const bool raise = memoryPressure_.evaluate(now, memoryReading());
    /* The usage holds what the host's drivers cache, which the pool frees
     * before it refuses: free it first, and let the evaluator read the figure
     * that is left once it has settled (its deadline). */
    if (memoryPressure_.reclaimDue(now))
        memoryPressure_.reclaimed(now, UML_GPU_RECLAIM_MEMORY != 0);
    if (!raise)
        return false;
    ++memoryGeneration_;
    ++memoryEventsRaised_;
    return true;
}

std::optional<std::chrono::steady_clock::time_point>
VirtioGpuDevice::memoryDeadline() const noexcept
{
    return memoryPressure_.deadline();
}

std::vector<std::uint8_t> VirtioGpuDevice::memoryReport(
    const protocol::GpuControlHeader& header,
    std::span<const std::uint8_t> bytes,
    std::size_t capacity)
{
    if (!offersMemoryReport())
        return response(header, protocol::GpuResponse::errorUnspecified);
    virtio_gpu_uml_get_memory query;
    constexpr std::uint32_t knownFlags = VIRTIO_GPU_UML_MEMORY_SUBSCRIBE |
        VIRTIO_GPU_UML_MEMORY_GUEST_RECLAIMS;
    if (bytes.size() < sizeof(query))
        return response(header, protocol::GpuResponse::errorInvalidParameter);
    std::memcpy(&query, bytes.data(), sizeof(query));
    if ((query.flags & ~knownFlags) != 0 || query.padding != 0) {
        return response(
            header, protocol::GpuResponse::errorInvalidParameter);
    }

    const auto now = std::chrono::steady_clock::now();
    const auto reading = memoryReading();
    const bool subscribe =
        (query.flags & VIRTIO_GPU_UML_MEMORY_SUBSCRIBE) != 0;
    if (subscribe && !memoryPressure_.subscribed()) {
        memoryPressure_.subscribe(reading);
        UML_GPU_LEDGER.setObserver(memoryObserver());
    } else if (!subscribe && memoryPressure_.subscribed()) {
        memoryPressure_.unsubscribe();
        UML_GPU_LEDGER.setObserver({});
    }
    UML_GPU_DISPLAY.setGuestReclaims(
        (query.flags & VIRTIO_GPU_UML_MEMORY_GUEST_RECLAIMS) != 0);
    UML_GPU_DISPLAY.setGuestReclaimTerms(query.min_bytes, query.min_idle_ms);
    const auto state = memoryPressure_.query(now, reading);

    /* Only a process the host can name is a holder to the guest. */
    const std::size_t room = capacity > memoryReplyFixedSize
        ? (capacity - memoryReplyFixedSize) /
            sizeof(virtio_gpu_uml_memory_holder)
        : 0;
    const std::size_t limit = std::min<std::size_t>(
        {query.max_holders, VIRTIO_GPU_UML_MAX_HOLDERS, room});
    const auto snapshot = UML_GPU_LEDGER.snapshot(
        now,
        std::numeric_limits<std::size_t>::max(),
        std::chrono::milliseconds {query.min_idle_ms},
        query.min_bytes);

    std::vector<std::uint8_t> reply(memoryReplyFixedSize);
    std::uint32_t count = 0;
    for (const auto& holder : snapshot.holders) {
        if (count >= limit)
            break;
        if (holder.pid == 0)
            continue;
        virtio_gpu_uml_memory_holder wire {};
        wire.bytes = holder.bytes;
        wire.pid = holder.pid;
        wire.contexts = holder.contexts;
        wire.idle_ms = static_cast<std::uint32_t>(std::min<std::int64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(holder.idle)
                .count(),
            std::numeric_limits<std::uint32_t>::max()));
        /* A command name is whatever the process chose: keep it to one
         * printable line, so a reader of the guest's file cannot be handed a
         * forged line. */
        const auto length = std::min<std::size_t>(
            holder.name.size(), VIRTIO_GPU_UML_COMM_LEN - 1);
        for (std::size_t index = 0; index < length; ++index) {
            const auto character = static_cast<unsigned char>(holder.name[index]);
            wire.comm[index] = character < 0x20 || character == 0x7f
                ? '?'
                : static_cast<char>(character);
        }
        const auto* wireBytes = reinterpret_cast<const std::uint8_t*>(&wire);
        reply.insert(reply.end(), wireBytes, wireBytes + sizeof(wire));
        ++count;
    }

    virtio_gpu_uml_memory fixed {};
    fixed.hdr.type = VIRTIO_GPU_RESP_OK_UML_MEMORY;
    fixed.hdr.flags = header.flags &
        (protocol::gpuFlagFence | protocol::gpuFlagInfoRingIndex);
    fixed.hdr.fence_id = header.fenceId;
    fixed.hdr.ctx_id = header.contextId;
    fixed.hdr.ring_idx = header.ringIndex;
    fixed.budget_bytes = reading.budgetBytes;
    fixed.used_bytes = reading.usageBytes;
    fixed.context_bytes = snapshot.totalBytes;
    fixed.refusals = reading.refusals;
    fixed.state = (state.pressure ? VIRTIO_GPU_UML_STATE_PRESSURE : 0U) |
        (state.refused ? VIRTIO_GPU_UML_STATE_REFUSED : 0U);
    fixed.generation = memoryEventsRaised_;
    fixed.holder_count = count;
    std::memcpy(reply.data(), &fixed, sizeof(fixed));
    return reply;
}

bool VirtioGpuDevice::displayEventPending() const noexcept
{
    return displayGeneration_ != clearedDisplayGeneration_;
}

void VirtioGpuDevice::setStopRequest(
    const std::atomic_bool* stopRequested) noexcept
{
    stopRequested_ = stopRequested;
}

void VirtioGpuDevice::reset() noexcept
{
    /* Renderer objects may retain iovecs into the current connection's guest
     * mappings. Release them before the transport unmaps those regions. Each
     * tracked renderer object is retired once, then all host bookkeeping is
     * returned to the pristine connection state. */
    /* No wake may reach the transport once the guest is gone, and the
     * ledger's clear below is no change anyone is told of. */
    UML_GPU_LEDGER.setObserver({});
    discardSpool();
    heldFigures_ = {};
    capsetCache_.clear();
    memoryPressure_.unsubscribe();
    UML_GPU_DISPLAY.setGuestReclaims(false);
    memoryGeneration_ = 0;
    reportedMemoryGeneration_ = 0;
    clearedMemoryGeneration_ = 0;
    memoryEventsRaised_ = 0;
    releaseBlobScanout();
    /* The waits of the teardown below (a Venus device's own wait for its
     * queues among them) share one deadline. */
    const auto teardownArmedAt = std::chrono::steady_clock::now();
    UML_GPU_RENDERER.setVenusTeardownDeadline(teardownLimit_);
    /* A context's driver thread may still be reading what a resource keeps
     * on the host, which the unrefs below release and the destruction of the
     * contexts only follows. Let that work finish first, as long as a stuck
     * driver is worth waiting for. */
    if (!quiesceRenderer(resetQuiesceTimeout)) {
        std::fprintf(
            stderr,
            "GPU reset: guest contexts still had work on the host GPU after "
            "%lld ms; releasing their resources anyway\n",
            static_cast<long long>(resetQuiesceTimeout.count()));
    }
    for (auto& [resourceId, resource] : virglResources_) {
        if (!resource.vectors.empty())
            UML_GPU_RENDERER.detachBacking(resourceId);
        UML_GPU_RENDERER.unrefResource(resourceId);
    }
    for (auto& [resourceId, resource] : blobResources_)
        UML_GPU_RENDERER.unrefResource(resourceId);
    for (const auto contextId : contexts_)
        UML_GPU_RENDERER.destroyContext(contextId);
    /* Destroying a context only asks the render server to end its worker, and
     * the worker's own teardown (a Venus device waits for its queues in it)
     * runs after that, so the deadline stays armed until the server says the
     * workers have ended. The wait is as long as the deadline has left, and a
     * moment more for a device that gave up at it to finish. */
    if (!venusContexts_.empty()) {
        const auto left = std::max(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                teardownLimit_ -
                (std::chrono::steady_clock::now() - teardownArmedAt)),
            std::chrono::milliseconds::zero());
        if (UML_GPU_RENDERER.waitContextTeardown(left + teardownGrace_) != 0) {
            std::fprintf(
                stderr,
                "GPU reset: a Venus context's teardown had not ended %lld ms "
                "after the reset began; going on without it\n",
                static_cast<long long>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - teardownArmedAt)
                        .count()));
        }
    }
    UML_GPU_RENDERER.setVenusTeardownDeadline(std::chrono::milliseconds::zero());
    UML_GPU_RENDERER.resetFenceState();
    UML_GPU_LEDGER.clear();
    contexts_.clear();
    venusContexts_.clear();
    uml::platform::graphicsWaitFigures().noteVenusContexts(0);
    virglResources_.clear();
    blobResources_.clear();
    std::fill(blobMappingOwners_.begin(), blobMappingOwners_.end(),
        protocol::invalidResourceId);
    resources_.clear();
    transferStaging_.clear();
    std::vector<std::uint8_t>().swap(readbackStaging_);
    displayGeneration_ = 0;
    reportedDisplayGeneration_ = 0;
    clearedDisplayGeneration_ = 0;
    sharedMemoryActions_.clear();
    scanoutResource_ = protocol::invalidResourceId;
    scanoutRectangle_ = {};
    pendingScanout_.reset();
    UML_GPU_DISPLAY.setGuestScanoutActive(false);
    /* What the guest described belongs to the guest. */
    descriptionReceived_ = false;
    descriptionChangesSeen_ = 0;
    colourNotOfferedReported_ = false;
    blobRefusals_ = 0;
    setDescription({}, "reset");
    UML_GPU_DISPLAY.resetGuestSession();
    UML_GPU_DISPLAY.clear();
}

std::vector<std::uint8_t> VirtioGpuDevice::response(
    const protocol::GpuControlHeader& request,
    protocol::GpuResponse type) const
{
    protocol::GpuControlHeader header = request;
    header.type = static_cast<std::uint32_t>(type);
    header.flags &=
        protocol::gpuFlagFence | protocol::gpuFlagInfoRingIndex;
    std::vector<std::uint8_t> bytes(sizeof(header));
    std::memcpy(bytes.data(), &header, sizeof(header));
    return bytes;
}

std::vector<std::uint8_t> VirtioGpuDevice::discardedResponse(
    std::span<const std::uint8_t> request,
    bool cursorQueue) const
{
    const auto* header = readStructure<protocol::GpuControlHeader>(request);
    if (cursorQueue || header == nullptr)
        return {};
    const protocol::GpuControlHeader answer {
        .type = static_cast<std::uint32_t>(protocol::GpuResponse::okNoData),
        .flags = header->flags &
            (protocol::gpuFlagFence | protocol::gpuFlagInfoRingIndex),
        .fenceId = header->fenceId,
        .contextId = header->contextId,
        .ringIndex = header->ringIndex,
        .padding = {},
    };
    std::vector<std::uint8_t> bytes(sizeof(answer));
    std::memcpy(bytes.data(), &answer, sizeof(answer));
    return bytes;
}

std::vector<std::uint8_t> VirtioGpuDevice::displayInfo(
    const protocol::GpuControlHeader& request) const
{
    protocol::GpuDisplayInfo information {};
    information.header = request;
    information.header.type =
        static_cast<std::uint32_t>(protocol::GpuResponse::okDisplayInfo);
    information.header.flags &=
        protocol::gpuFlagFence | protocol::gpuFlagInfoRingIndex;
    information.modes[0].rectangle = {
        .x = 0,
        .y = 0,
        .width = UML_GPU_DISPLAY.width(),
        .height = UML_GPU_DISPLAY.height(),
    };
    information.modes[protocol::primaryScanoutId].enabled =
        protocol::enabledDisplayMode;
    std::vector<std::uint8_t> bytes(sizeof(information));
    std::memcpy(bytes.data(), &information, sizeof(information));
    return bytes;
}

std::vector<std::uint8_t> VirtioGpuDevice::edid(
    const protocol::GpuGetEdid& request) const
{
    const auto width = UML_GPU_DISPLAY.width();
    const auto height = UML_GPU_DISPLAY.height();
    if (request.scanoutId != protocol::primaryScanoutId) {
        return response(
            request.header, protocol::GpuResponse::errorInvalidScanout);
    }
    if (dotsPerInch_ == 0 || width == 0 || height == 0 ||
        width > protocol::maximumEdidDimension ||
        height > protocol::maximumEdidDimension) {
        return response(
            request.header, protocol::GpuResponse::errorInvalidParameter);
    }
    protocol::GpuEdid information {};
    information.header = request.header;
    information.header.type =
        static_cast<std::uint32_t>(protocol::GpuResponse::okEdid);
    information.header.flags &=
        protocol::gpuFlagFence | protocol::gpuFlagInfoRingIndex;
    const auto granted = UML_GPU_DISPLAY.refreshRate();
    const auto base = makeEdid(width, height, dotsPerInch_, granted);
    /* The display paces by the rate the mode states. */
    UML_GPU_DISPLAY.noteModeRefreshRate(
        statedRefreshRate(width, height, granted));
    /* A display with a wide-colour or HDR capability adds its colour blocks
     * for a driver that negotiated the colour extension; every other driver,
     * and a display without the capability, gets the base block alone. */
    const auto colour = UML_GPU_DISPLAY.colourOptions();
    const auto built = edid_colour::build(
        base,
        colour.capability,
        colourNegotiated_,
        colour.test.allowLowHeadroom);
    if ((built.outcome == edid_colour::Outcome::notNegotiated ||
         built.outcome == edid_colour::Outcome::refusedHeadroom) &&
        !colourNotOfferedReported_) {
        colourNotOfferedReported_ = true;
        log(built.outcome == edid_colour::Outcome::notNegotiated
                ? "Virtio-GPU: the display has a wide-colour capability but "
                  "the driver did not negotiate the colour extension; the "
                  "EDID has no colour blocks"
                : "Virtio-GPU: the display's HDR capability states less "
                  "headroom than HDR needs; the EDID has no colour blocks");
    }
    information.size = static_cast<std::uint32_t>(built.bytes.size());
    std::copy(
        built.bytes.begin(), built.bytes.end(), information.edid.begin());
    std::vector<std::uint8_t> bytes(sizeof(information));
    std::memcpy(bytes.data(), &information, sizeof(information));
    return bytes;
}

bool VirtioGpuDevice::readBacking(
    const Resource& resource,
    std::uint64_t offset,
    std::span<std::uint8_t> destination) const
{
    std::uint64_t logicalStart = 0;
    std::size_t copied = 0;
    for (const auto& entry : resource.backing) {
        const std::uint64_t logicalEnd = logicalStart + entry.length;
        if (logicalEnd < logicalStart)
            return false;
        if (offset < logicalEnd && copied < destination.size()) {
            const std::uint64_t entryOffset =
                offset > logicalStart ? offset - logicalStart : 0;
            if (entry.address >
                std::numeric_limits<std::uint64_t>::max() - entryOffset) {
                return false;
            }
            const auto available = static_cast<std::size_t>(
                entry.length - entryOffset);
            const auto count =
                std::min(available, destination.size() - copied);
            if (!guestReader_(
                    entry.address + entryOffset,
                    destination.subspan(copied, count))) {
                return false;
            }
            copied += count;
            offset += count;
        }
        logicalStart = logicalEnd;
    }
    return copied == destination.size();
}

bool VirtioGpuDevice::parseBacking(
    std::span<const std::uint8_t> request,
    std::size_t entriesOffset,
    std::uint32_t entryCount,
    std::vector<iovec>& vectors) const
{
    if (entryCount > protocol::maximumResourceBackingEntries)
        return false;
    const auto entriesSize =
        static_cast<std::size_t>(entryCount) *
        sizeof(protocol::GpuMemoryEntry);
    if (entriesOffset > request.size() ||
        entriesSize > request.size() - entriesOffset) {
        return false;
    }

    vectors.clear();
    vectors.reserve(entryCount);
    for (std::uint32_t index = 0; index < entryCount; ++index) {
        const auto* entry = readStructure<protocol::GpuMemoryEntry>(
            request.subspan(
                entriesOffset +
                static_cast<std::size_t>(index) *
                    sizeof(protocol::GpuMemoryEntry)));
        if (entry == nullptr ||
            !backingRangeFits(entry->address, entry->length))
            return false;
        auto mapping = guestMapper_(entry->address, entry->length);
        if (mapping.size() != entry->length)
            return false;
        vectors.push_back({
            .iov_base = mapping.data(),
            .iov_len = mapping.size(),
        });
    }
    return true;
}

std::variant<VirglRenderer::Capset, protocol::GpuResponse>
VirtioGpuDevice::rendererCapset(std::uint32_t capsetId) const
{
    try {
        if (const auto cached = capsetCache_.find(capsetId);
            cached != capsetCache_.end()) {
            return cached->second;
        }
        auto fetched = UML_GPU_RENDERER.capset(capsetId);
        capsetCache_.insert_or_assign(capsetId, fetched);
        return fetched;
    } catch (const std::bad_alloc&) {
        return protocol::GpuResponse::errorOutOfMemory;
    } catch (const std::exception&) {
        /* A capability set the renderer cannot fill, as when it has lost its
         * GL context, fails the query that asked for it and nothing else. */
        return protocol::GpuResponse::errorUnspecified;
    }
}

std::vector<std::uint8_t> VirtioGpuDevice::capsetInfo(
    const protocol::GpuGetCapsetInfo& request) const
{
    protocol::GpuCapsetInfo information {};
    information.header = request.header;
    information.header.type =
        static_cast<std::uint32_t>(protocol::GpuResponse::okCapsetInfo);
    information.header.flags &=
        protocol::gpuFlagFence | protocol::gpuFlagInfoRingIndex;
    if (request.capsetIndex == protocol::virglCapsetIndex ||
        request.capsetIndex == protocol::virgl2CapsetIndex ||
        (UML_GPU_VENUS_OFFERED &&
         request.capsetIndex == protocol::venusCapsetIndex)) {
        information.capsetId =
            request.capsetIndex == protocol::virglCapsetIndex
            ? protocol::virglCapsetId
            : request.capsetIndex == protocol::virgl2CapsetIndex
                ? protocol::virgl2CapsetId
                : protocol::venusCapsetId;
        const auto result = rendererCapset(information.capsetId);
        if (const auto* error = std::get_if<protocol::GpuResponse>(&result))
            return response(request.header, *error);
        const auto& virglCapset = std::get<VirglRenderer::Capset>(result);
        information.maximumVersion = virglCapset.maximumVersion;
        information.maximumSize =
            static_cast<std::uint32_t>(virglCapset.data.size());
    }
    std::vector<std::uint8_t> bytes(sizeof(information));
    std::memcpy(bytes.data(), &information, sizeof(information));
    return bytes;
}

std::vector<std::uint8_t> VirtioGpuDevice::capset(
    const protocol::GpuGetCapset& request) const
{
    if (request.capsetId != protocol::virglCapsetId &&
        request.capsetId != protocol::virgl2CapsetId &&
        !(UML_GPU_VENUS_OFFERED &&
          request.capsetId == protocol::venusCapsetId)) {
        return response(
            request.header, protocol::GpuResponse::errorInvalidParameter);
    }
    const auto result = rendererCapset(request.capsetId);
    if (const auto* error = std::get_if<protocol::GpuResponse>(&result))
        return response(request.header, *error);
    const auto& virglCapset = std::get<VirglRenderer::Capset>(result);
    if (request.version > virglCapset.maximumVersion)
        return response(
            request.header, protocol::GpuResponse::errorInvalidParameter);

    auto header = request.header;
    header.type = static_cast<std::uint32_t>(protocol::GpuResponse::okCapset);
    header.flags &=
        protocol::gpuFlagFence | protocol::gpuFlagInfoRingIndex;
    std::vector<std::uint8_t> bytes(
        sizeof(header) + virglCapset.data.size());
    std::memcpy(bytes.data(), &header, sizeof(header));
    std::memcpy(
        bytes.data() + sizeof(header),
        virglCapset.data.data(),
        virglCapset.data.size());
    if (request.capsetId == protocol::virgl2CapsetId && offersScanout10Bit()) {
        /* The renderer's scanout mask names the formats of 8 bits. The guest
         * believes the mask (minigbm keeps the scanout use on exactly the
         * buffers it names), so the 10-bit layout is named only when this
         * display offers it. */
        addFormatToMask(
            std::span {bytes}.subspan(sizeof(header)),
            protocol::virgl2CapsetScanoutMaskOffset,
            protocol::virglFormatR10G10B10A2);
    }
    return bytes;
}

std::vector<std::uint8_t> VirtioGpuDevice::process(
    std::span<const std::uint8_t> request,
    bool cursorQueue)
{
    return processInternal(request, cursorQueue, 0, nullptr, nullptr);
}

VirtioGpuDevice::ProcessResult VirtioGpuDevice::processWithDeferredFence(
    std::span<const std::uint8_t> request,
    bool cursorQueue,
    std::uint64_t fenceCookie,
    std::size_t responseCapacity)
{
    /* A reply the guest left no room for is refused before the command runs,
     * so the command changes nothing. The refusal is a bare header, which the
     * caller has checked fits. */
    const auto* header = readStructure<protocol::GpuControlHeader>(request);
    const bool control = !cursorQueue && header != nullptr;
    const auto command = control
        ? static_cast<protocol::GpuCommand>(header->type)
        : protocol::GpuCommand {};
    if (control && responseCapacity < replySize(command)) {
        return {
            .response = response(
                *header, protocol::GpuResponse::errorInvalidParameter),
        };
    }

    /* The reply to a memory query is cut to the room the guest left, and
     * the query is no part of the renderer's order. */
    if (control && command == protocol::GpuCommand::umlGetMemory)
        return {.response = memoryReport(*header, request, responseCapacity)};

    std::optional<DeferredFence> deferredFence;
    std::optional<std::uint32_t> destroyedContextId;
    auto reply = processInternal(
        request,
        cursorQueue,
        fenceCookie,
        &deferredFence,
        &destroyedContextId);
    /* GET_CAPSET's reply also carries the capability set, whose size only
     * the renderer knows. The query changes nothing, so it is refused once
     * its reply is built. */
    if (command == protocol::GpuCommand::getCapset &&
        reply.size() > responseCapacity) {
        reply = response(*header, protocol::GpuResponse::errorInvalidParameter);
    }
    return {
        .response = std::move(reply),
        .fence = deferredFence,
        .destroyedContextId = destroyedContextId,
    };
}

bool VirtioGpuDevice::canProcessWhileFencesPending(
    std::span<const std::uint8_t> request,
    bool cursorQueue) const noexcept
{
    const auto* header = readStructure<protocol::GpuControlHeader>(request);
    if (cursorQueue || header == nullptr)
        return true;
    switch (static_cast<protocol::GpuCommand>(header->type)) {
    case protocol::GpuCommand::getDisplayInfo:
    case protocol::GpuCommand::getEdid:
    case protocol::GpuCommand::getCapsetInfo:
    case protocol::GpuCommand::getCapset:
    case protocol::GpuCommand::umlGetMemory:
    case protocol::GpuCommand::submit3d:
    case protocol::GpuCommand::transferToHost3d:
    case protocol::GpuCommand::transferFromHost3d:
    case protocol::GpuCommand::transferToHost2d:
        return true;
    case protocol::GpuCommand::resourceFlush: {
        /* Console pixels are CPU-owned. Blocking their flush behind a
         * renderer fence can also block a later submit carrying the host
         * signal that fence needs. Renderer flushes retain ordering. */
        const auto* flush = readStructure<protocol::GpuResourceFlush>(request);
        return flush != nullptr && resources_.contains(flush->resourceId);
    }
    default:
        return false;
    }
}

VirtioGpuDevice::ResourceView VirtioGpuDevice::resourceInView(
    std::uint32_t id) const
{
    if (const auto kept = heldResources_.find(id); kept != heldResources_.end()) {
        if (!kept->second)
            return {};
        return {.kind = ResourceView::Kind::virgl, .backed = *kept->second};
    }
    if (const auto virgl = virglResources_.find(id);
        virgl != virglResources_.end()) {
        return {
            .kind = ResourceView::Kind::virgl,
            .backed = !virgl->second.vectors.empty(),
            .guestPages = virgl->second.guestPages,
        };
    }
    if (const auto blob = blobResources_.find(id); blob != blobResources_.end()) {
        return {
            .kind = ResourceView::Kind::blob,
            .venus = blob->second.venus,
            .unmapped = blob->second.mappingState ==
                BlobResource::MappingState::unmapped,
        };
    }
    if (resources_.contains(id))
        return {.kind = ResourceView::Kind::twoDimensional};
    return {};
}

bool VirtioGpuDevice::contextInView(std::uint32_t id) const
{
    if (const auto kept = heldContexts_.find(id); kept != heldContexts_.end())
        return kept->second;
    return contexts_.contains(id);
}

bool VirtioGpuDevice::capsetReadyWithoutRenderer(
    std::span<const std::uint8_t> request,
    const protocol::GpuControlHeader& header) const
{
    std::optional<std::uint32_t> capsetId;
    if (header.type ==
        static_cast<std::uint32_t>(protocol::GpuCommand::getCapsetInfo)) {
        const auto* query = readStructure<protocol::GpuGetCapsetInfo>(request);
        if (query == nullptr)
            return true;
        if (query->capsetIndex == protocol::virglCapsetIndex)
            capsetId = protocol::virglCapsetId;
        else if (query->capsetIndex == protocol::virgl2CapsetIndex)
            capsetId = protocol::virgl2CapsetId;
        else if (UML_GPU_VENUS_OFFERED &&
                 query->capsetIndex == protocol::venusCapsetIndex)
            capsetId = protocol::venusCapsetId;
    } else {
        const auto* query = readStructure<protocol::GpuGetCapset>(request);
        if (query == nullptr)
            return true;
        if (query->capsetId == protocol::virglCapsetId ||
            query->capsetId == protocol::virgl2CapsetId ||
            (UML_GPU_VENUS_OFFERED &&
             query->capsetId == protocol::venusCapsetId)) {
            capsetId = query->capsetId;
        }
    }
    /* A set the device does not offer is refused without asking the renderer. */
    return !capsetId || capsetCache_.contains(*capsetId);
}

void VirtioGpuDevice::describeParked(
    std::span<const std::uint8_t> request,
    const protocol::GpuControlHeader& header,
    HeldAnswer& answer) const
{
    switch (static_cast<protocol::GpuCommand>(header.type)) {
    case protocol::GpuCommand::transferFromHost3d:
        answer.readback = true;
        [[fallthrough]];
    case protocol::GpuCommand::transferToHost3d:
        if (const auto* transfer = readStructure<protocol::GpuTransferHost3d>(request))
            answer.resource = transfer->resourceId;
        break;
    case protocol::GpuCommand::resourceAttachBacking:
        if (const auto* attach = readStructure<protocol::GpuAttachBacking>(request))
            answer.resource = attach->resourceId;
        break;
    case protocol::GpuCommand::resourceDetachBacking:
    case protocol::GpuCommand::resourceUnref:
        if (const auto* reference = readStructure<protocol::GpuResourceReference>(request))
            answer.resource = reference->resourceId;
        break;
    case protocol::GpuCommand::resourceCreate3d:
        if (const auto* create = readStructure<protocol::GpuResourceCreate3d>(request))
            answer.resource = create->resourceId;
        break;
    case protocol::GpuCommand::resourceCreateBlob:
        if (const auto* create = readStructure<protocol::GpuResourceCreateBlob>(request))
            answer.resource = create->resourceId;
        break;
    /* A Virgl command buffer that is not kept may copy from the host into a
     * resource's backing; a Venus one reaches the guest through mapped memory. */
    case protocol::GpuCommand::submit3d:
        answer.readback = !venusContexts_.contains(header.contextId);
        break;
    default:
        break;
    }
}

std::optional<VirtioGpuDevice::OrderingKeys> VirtioGpuDevice::orderingKeys(
    std::span<const std::uint8_t> request) noexcept
{
    const auto* header = readStructure<protocol::GpuControlHeader>(request);
    if (header == nullptr)
        return std::nullopt;
    /* Every command is listed, and none has a default: see the declaration. */
    switch (static_cast<protocol::GpuCommand>(header->type)) {
    case protocol::GpuCommand::getDisplayInfo:
    case protocol::GpuCommand::getCapsetInfo:
    case protocol::GpuCommand::getCapset:
    case protocol::GpuCommand::getEdid:
    case protocol::GpuCommand::contextCreate:
    case protocol::GpuCommand::contextDestroy:
    case protocol::GpuCommand::submit3d:
    case protocol::GpuCommand::updateCursor:
    case protocol::GpuCommand::moveCursor:
    case protocol::GpuCommand::umlGetMemory:
        return OrderingKeys {};
    case protocol::GpuCommand::resourceCreate2d:
        return OrderingKeys {.resource = resourceNamedBy<protocol::GpuResourceCreate2d>(request)};
    case protocol::GpuCommand::resourceDetachBacking:
        return OrderingKeys {.resource = resourceNamedBy<protocol::GpuResourceReference>(request)};
    case protocol::GpuCommand::resourceUnref:
        return OrderingKeys {
            .resource = resourceNamedBy<protocol::GpuResourceReference>(request),
            .releases = true};
    case protocol::GpuCommand::transferToHost2d:
        return OrderingKeys {.resource = resourceNamedBy<protocol::GpuTransferToHost2d>(request)};
    case protocol::GpuCommand::resourceAttachBacking:
        return OrderingKeys {.resource = resourceNamedBy<protocol::GpuAttachBacking>(request)};
    case protocol::GpuCommand::resourceCreateBlob:
        return OrderingKeys {.resource = resourceNamedBy<protocol::GpuResourceCreateBlob>(request)};
    case protocol::GpuCommand::contextAttachResource:
    case protocol::GpuCommand::contextDetachResource:
        return OrderingKeys {.resource = resourceNamedBy<protocol::GpuContextResource>(request)};
    case protocol::GpuCommand::resourceCreate3d:
        return OrderingKeys {.resource = resourceNamedBy<protocol::GpuResourceCreate3d>(request)};
    case protocol::GpuCommand::transferToHost3d:
    case protocol::GpuCommand::transferFromHost3d:
        return OrderingKeys {.resource = resourceNamedBy<protocol::GpuTransferHost3d>(request)};
    /* The host-visible aperture is shared by every mapped blob. */
    case protocol::GpuCommand::resourceMapBlob:
        return OrderingKeys {
            .resource = resourceNamedBy<protocol::GpuResourceMapBlob>(request),
            .aperture = true};
    case protocol::GpuCommand::resourceUnmapBlob:
        return OrderingKeys {
            .resource = resourceNamedBy<protocol::GpuResourceUnmapBlob>(request),
            .aperture = true};
    /* What changes or presents the scanout, with a resource or with none. */
    case protocol::GpuCommand::setScanout:
        return OrderingKeys {
            .resource = resourceNamedBy<protocol::GpuSetScanout>(request), .scanout = true};
    case protocol::GpuCommand::setScanoutBlob:
        return OrderingKeys {
            .resource = resourceNamedBy<protocol::GpuSetScanoutBlob>(request), .scanout = true};
    case protocol::GpuCommand::resourceFlush:
        return OrderingKeys {
            .resource = resourceNamedBy<protocol::GpuResourceFlush>(request), .scanout = true};
    case protocol::GpuCommand::umlSetScanoutDescription:
        return OrderingKeys {.scanout = true};
    }
    return std::nullopt;
}

VirtioGpuDevice::ReleaseEffects VirtioGpuDevice::releaseEffects(
    std::uint32_t resourceId) const noexcept
{
    ReleaseEffects effects;
    effects.scanout = resourceId != 0 && scanoutResource_ == resourceId;
    if (const auto blob = blobResources_.find(resourceId); blob != blobResources_.end()) {
        effects.aperture =
            blob->second.mappingState != BlobResource::MappingState::unmapped;
    }
    return effects;
}

std::vector<std::uint32_t> VirtioGpuDevice::contextsHolding(
    std::uint32_t resourceId) const
{
    std::vector<std::uint32_t> holders;
    UML_GPU_LEDGER.holdersOf(resourceId, holders);
    return holders;
}

std::optional<VirtioGpuDevice::HeldEffect> VirtioGpuDevice::heldEffect(
    std::span<const std::uint8_t> request,
    const protocol::GpuControlHeader& header,
    const HeldAhead& ahead)
{
    using Type = HeldEffect::Type;
    switch (static_cast<protocol::GpuCommand>(header.type)) {
    case protocol::GpuCommand::contextCreate: {
        const auto* create = readStructure<protocol::GpuContextCreate>(request);
        if (create == nullptr)
            return std::nullopt;
        const auto capset = create->contextInit & protocol::contextInitCapsetMask;
        /* Venus contexts stay in the ring, and so does what this refuses. */
        if (create->header.contextId == protocol::invalidContextId ||
            create->nameLength > protocol::maximumContextDebugNameLength ||
            (capset != 0 && capset != protocol::virglCapsetId &&
             capset != protocol::virgl2CapsetId) ||
            (create->contextInit & ~protocol::contextInitCapsetMask) != 0 ||
            contextInView(create->header.contextId)) {
            return std::nullopt;
        }
        return HeldEffect {Type::contextMade, create->header.contextId};
    }

    case protocol::GpuCommand::contextDestroy:
        if (header.contextId == protocol::invalidContextId ||
            !contextInView(header.contextId) ||
            venusContexts_.contains(header.contextId)) {
            return std::nullopt;
        }
        return HeldEffect {Type::contextEnded, header.contextId};

    case protocol::GpuCommand::contextAttachResource:
    case protocol::GpuCommand::contextDetachResource: {
        const auto* attachment =
            readStructure<protocol::GpuContextResource>(request);
        if (attachment == nullptr || venusContexts_.contains(header.contextId))
            return std::nullopt;
        const auto resource = resourceInView(attachment->resourceId);
        if (resource.kind == ResourceView::Kind::blob && resource.venus)
            return std::nullopt;
        if (static_cast<protocol::GpuCommand>(header.type) ==
                protocol::GpuCommand::contextAttachResource &&
            (!contextInView(header.contextId) ||
             (resource.kind != ResourceView::Kind::virgl &&
              resource.kind != ResourceView::Kind::blob))) {
            return std::nullopt;
        }
        return HeldEffect {};
    }

    case protocol::GpuCommand::submit3d: {
        const auto* submit = readStructure<protocol::GpuSubmit3d>(request);
        if (submit == nullptr ||
            submit->size > protocol::maximumGpuSubmitSize ||
            submit->size % protocol::gpuCommandWordSize != 0 ||
            submit->size != request.size() - sizeof(*submit) ||
            venusContexts_.contains(header.contextId) ||
            !contextInView(header.contextId) ||
            !spoolableCommandBuffer(
                request.subspan(sizeof(*submit), submit->size))) {
            return std::nullopt;
        }
        return HeldEffect {};
    }

    /* A transfer to the host of a resource that exists and has its backing:
     * the bytes it reads are copied from the backing now, as the guest wrote
     * them for this command, and the command runs on the copy when the gate
     * opens, so that nothing reads the guest's pages then. The copy runs from
     * the transfer's offset to the end of the backing, which holds what the
     * box reads whatever its layout; a transfer whose copy would pass the
     * spool's bytes waits. A resource a kept command made or ended has no
     * backing of the device's yet, and one that keeps its storage in the
     * guest's pages is read and written at its end: both wait. */
    case protocol::GpuCommand::transferToHost3d: {
        const auto* transfer = readStructure<protocol::GpuTransferHost3d>(request);
        if (transfer == nullptr || request.size() != sizeof(*transfer) ||
            transfer->box.width == 0 || transfer->box.height == 0 ||
            transfer->box.depth == 0 ||
            (header.contextId != protocol::invalidContextId &&
             (!contextInView(header.contextId) ||
              venusContexts_.contains(header.contextId))) ||
            heldResources_.contains(transfer->resourceId) ||
            ahead.readback || ahead.names(transfer->resourceId)) {
            return std::nullopt;
        }
        const auto resource = virglResources_.find(transfer->resourceId);
        if (resource == virglResources_.end() || resource->second.guestPages ||
            resource->second.vectors.empty()) {
            return std::nullopt;
        }
        std::uint64_t total = 0;
        for (const auto& vector : resource->second.vectors)
            total += vector.iov_len;
        if (transfer->offset >= total)
            return std::nullopt;
        const auto length = total - transfer->offset;
        if (length > UML_GPU_HELD_SPOOL_BYTES - spoolBytes_ - request.size()) {
            heldFigures_.boundReached = true;
            return std::nullopt;
        }
        HeldEffect effect {Type::transferToHost, transfer->resourceId};
        try {
            effect.payload.resize(static_cast<std::size_t>(length));
        } catch (const std::bad_alloc&) {
            return std::nullopt;
        }
        std::uint64_t skipped = transfer->offset;
        std::size_t written = 0;
        for (const auto& vector : resource->second.vectors) {
            if (skipped >= vector.iov_len) {
                skipped -= vector.iov_len;
                continue;
            }
            const auto count = static_cast<std::size_t>(vector.iov_len - skipped);
            std::memcpy(
                effect.payload.data() + written,
                static_cast<const std::uint8_t*>(vector.iov_base) + skipped,
                count);
            written += count;
            skipped = 0;
        }
        return effect;
    }

    case protocol::GpuCommand::resourceCreate3d: {
        const auto* create = readStructure<protocol::GpuResourceCreate3d>(request);
        if (create == nullptr ||
            create->resourceId == protocol::invalidResourceId ||
            create->width == 0 || create->height == 0 ||
            create->depth == 0 || create->arraySize == 0 ||
            guestPageBuffer(create->target, create->bind) ||
            /* A private format the driver did not negotiate is refused when
             * the command runs, and a refused create made no resource to
             * stand in for. */
            refusesPrivateFormat(create->format) ||
            resourceInView(create->resourceId).kind !=
                ResourceView::Kind::none) {
            return std::nullopt;
        }
        return HeldEffect {Type::resourceMade, create->resourceId};
    }

    case protocol::GpuCommand::resourceUnref: {
        const auto* reference =
            readStructure<protocol::GpuResourceReference>(request);
        if (reference == nullptr)
            return std::nullopt;
        /* A blob that is mapped, or being mapped, stays: ending it waits for
         * the guest's mapping to go. A 2D resource does too, since it may be
         * the scanout. */
        const auto resource = resourceInView(reference->resourceId);
        if ((resource.kind == ResourceView::Kind::virgl &&
             !resource.guestPages) ||
            (resource.kind == ResourceView::Kind::blob && !resource.venus &&
             resource.unmapped)) {
            return HeldEffect {Type::resourceEnded, reference->resourceId};
        }
        return std::nullopt;
    }

    case protocol::GpuCommand::resourceAttachBacking: {
        const auto* attach = readStructure<protocol::GpuAttachBacking>(request);
        if (attach == nullptr || attach->entryCount == 0 ||
            attach->entryCount > protocol::maximumResourceBackingEntries) {
            return std::nullopt;
        }
        const auto resource = resourceInView(attach->resourceId);
        std::vector<iovec> vectors;
        if (resource.kind != ResourceView::Kind::virgl || resource.backed ||
            resource.guestPages ||
            !parseBacking(request, sizeof(*attach), attach->entryCount, vectors)) {
            return std::nullopt;
        }
        return HeldEffect {Type::resourceBacked, attach->resourceId};
    }

    case protocol::GpuCommand::resourceDetachBacking: {
        const auto* reference =
            readStructure<protocol::GpuResourceReference>(request);
        if (reference == nullptr)
            return std::nullopt;
        const auto resource = resourceInView(reference->resourceId);
        if (resource.kind != ResourceView::Kind::virgl || resource.guestPages)
            return std::nullopt;
        return HeldEffect {Type::resourceUnbacked, reference->resourceId};
    }

    default:
        return std::nullopt;
    }
}

VirtioGpuDevice::HeldAnswer VirtioGpuDevice::processHeld(
    std::span<const std::uint8_t> request,
    bool cursorQueue,
    const HeldAhead& ahead,
    std::size_t responseCapacity)
{
    const bool fenceBlocked = ahead.fenced;
    /* The device has no cursor plane: its commands are consumed. */
    if (cursorQueue)
        return {.answered = true};
    /* The caller's own refusals, which it makes before it runs a request. */
    if (responseCapacity < sizeof(protocol::GpuControlHeader))
        return {.answered = true};
    const auto* headerPointer = readStructure<protocol::GpuControlHeader>(request);
    if (headerPointer == nullptr) {
        return {
            .answered = true,
            .response = response(
                protocol::GpuControlHeader {},
                protocol::GpuResponse::errorInvalidParameter),
        };
    }
    const protocol::GpuControlHeader header = *headerPointer;
    const bool fenced = (header.flags & protocol::gpuFlagFence) != 0;
    /* A request that is not answered waits for the gate's opening; if it
     * carries a fence, so do the fenced requests after it. */
    HeldAnswer waits {.fenced = fenced};
    describeParked(request, header, waits);

    switch (static_cast<protocol::GpuCommand>(header.type)) {
    case protocol::GpuCommand::getCapsetInfo:
    case protocol::GpuCommand::getCapset:
        if (!capsetReadyWithoutRenderer(request, header))
            return waits;
        [[fallthrough]];
    case protocol::GpuCommand::getDisplayInfo:
    case protocol::GpuCommand::getEdid:
    case protocol::GpuCommand::umlGetMemory: {
        /* An answer that carries a fence retires it, so it waits for the
         * fence of a request parked before it, as every fence does. */
        if (fenced && fenceBlocked)
            return waits;
        auto result = processWithDeferredFence(
            request, false, 0, responseCapacity);
        ++heldFigures_.answered;
        return {.answered = true, .response = std::move(result.response)};
    }
    default:
        break;
    }

    if ((fenced && fenceBlocked) ||
        spool_.size() >= UML_GPU_HELD_SPOOL_ENTRIES ||
        request.size() > UML_GPU_HELD_SPOOL_BYTES - spoolBytes_) {
        if (!(fenced && fenceBlocked))
            heldFigures_.boundReached = true;
        return waits;
    }
    const auto effect = heldEffect(request, header, ahead);
    if (!effect)
        return waits;
    /* The view of the numbers the kept commands made and ended is released
     * when the spool is empty, which a gate that closes again before then
     * never lets it be: it is bounded as the spool is, and a command that
     * would add a number past the bound stays in its ring. */
    if (effect->type != HeldEffect::Type::none &&
        effect->type != HeldEffect::Type::transferToHost) {
        const bool context = effect->type == HeldEffect::Type::contextMade ||
            effect->type == HeldEffect::Type::contextEnded;
        const bool known = context ? heldContexts_.contains(effect->id)
                                   : heldResources_.contains(effect->id);
        if (!known &&
            heldContexts_.size() + heldResources_.size() >=
                UML_GPU_HELD_SPOOL_ENTRIES) {
            heldFigures_.boundReached = true;
            return waits;
        }
    }
    std::size_t payloadBytes = 0;
    try {
        payloadBytes = effect->payload.size();
        spool_.push_back(Spooled {
            std::vector<std::uint8_t>(request.begin(), request.end()),
            std::move(effect->payload),
        });
        try {
            switch (effect->type) {
            case HeldEffect::Type::none:
                break;
            case HeldEffect::Type::contextMade:
                heldContexts_.insert_or_assign(effect->id, true);
                break;
            case HeldEffect::Type::contextEnded:
                heldContexts_.insert_or_assign(effect->id, false);
                break;
            case HeldEffect::Type::resourceMade:
            case HeldEffect::Type::resourceUnbacked:
                heldResources_.insert_or_assign(effect->id, false);
                break;
            case HeldEffect::Type::resourceBacked:
                heldResources_.insert_or_assign(effect->id, true);
                break;
            case HeldEffect::Type::resourceEnded:
                heldResources_.insert_or_assign(effect->id, std::nullopt);
                break;
            case HeldEffect::Type::transferToHost:
                break;
            }
        } catch (...) {
            spool_.pop_back();
            throw;
        }
    } catch (const std::bad_alloc&) {
        return waits;
    }
    spoolBytes_ += request.size() + payloadBytes;
    ++spoolAdded_;
    ++heldFigures_.spooled;
    heldFigures_.peakEntries =
        std::max(heldFigures_.peakEntries, spool_.size());
    heldFigures_.peakBytes = std::max(heldFigures_.peakBytes, spoolBytes_);
    return {
        .answered = true,
        .response = response(header, protocol::GpuResponse::okNoData),
    };
}

std::optional<std::uint32_t> VirtioGpuDevice::replayOneSpooled() noexcept
{
    if (spool_.empty())
        return std::nullopt;
    auto kept = std::move(spool_.front());
    spool_.pop_front();
    spoolBytes_ -= kept.bytes.size() + kept.payload.size();
    auto& bytes = kept.bytes;
    ++spoolRun_;
    /* The guest's answer, and the fence it carried, went when the command was
     * kept. */
    protocol::GpuControlHeader header {};
    std::memcpy(&header, bytes.data(), sizeof(header));
    header.flags &=
        ~(protocol::gpuFlagFence | protocol::gpuFlagInfoRingIndex);
    header.fenceId = 0;
    header.ringIndex = 0;
    std::memcpy(bytes.data(), &header, sizeof(header));
    std::uint32_t outcome = static_cast<std::uint32_t>(
        protocol::GpuResponse::errorUnspecified);
    std::optional<std::uint32_t> destroyedContextId;
    try {
        replayPayload_ = kept.payload.empty() ? nullptr : &kept.payload;
        const auto reply = processInternal(
            bytes, false, 0, nullptr, &destroyedContextId);
        replayPayload_ = nullptr;
        if (reply.size() >= sizeof(header)) {
            protocol::GpuControlHeader answer {};
            std::memcpy(&answer, reply.data(), sizeof(answer));
            outcome = answer.type;
        }
    } catch (...) {
        replayPayload_ = nullptr;
    }
    if (outcome != static_cast<std::uint32_t>(protocol::GpuResponse::okNoData)) {
        if (replayFailures_++ == 0) {
            firstReplayFailureCommand_ = header.type;
            firstReplayFailureResponse_ = outcome;
        }
    }
    if (!spool_.empty())
        return destroyedContextId;
    heldContexts_.clear();
    heldResources_.clear();
    if (replayFailures_ != 0) {
        /* One line for the whole replay, whatever failed in it. */
        std::fprintf(
            stderr,
            "Virtio-GPU held replay: %zu command(s) failed, the first "
            "command 0x%04x with response 0x%04x\n",
            replayFailures_,
            firstReplayFailureCommand_,
            firstReplayFailureResponse_);
        replayFailures_ = 0;
    }
    return destroyedContextId;
}

void VirtioGpuDevice::discardSpool() noexcept
{
    spoolRun_ = spoolAdded_;
    spool_.clear();
    spoolBytes_ = 0;
    heldContexts_.clear();
    heldResources_.clear();
    replayFailures_ = 0;
}

VirtioGpuDevice::HeldFigures VirtioGpuDevice::takeHeldFigures() noexcept
{
    const auto figures = heldFigures_;
    heldFigures_ = {};
    return figures;
}

int VirtioGpuDevice::pollContextFences(
    std::uint32_t contextId) noexcept
{
    return UML_GPU_RENDERER.pollContextFences(contextId);
}

int VirtioGpuDevice::pollRenderer() noexcept
{
    return UML_GPU_RENDERER.pollRenderer();
}

bool VirtioGpuDevice::rendererHasPendingWork() noexcept
{
    return pendingScanout_.has_value() || UML_GPU_RENDERER.hasPendingWork();
}

bool VirtioGpuDevice::rendererHasWaitingQueries() noexcept
{
    return UML_GPU_RENDERER.hasPendingWork();
}

std::optional<std::chrono::steady_clock::duration>
VirtioGpuDevice::nextIdleTrimDelay() const noexcept
{
    return UML_GPU_RENDERER.nextIdleTrimDelay();
}

void VirtioGpuDevice::trimIdleContexts() noexcept
{
    UML_GPU_RENDERER.trimIdleContexts();
}

void VirtioGpuDevice::noteFencesAnswered() noexcept
{
    UML_GPU_RENDERER.noteFencesAnswered();
}

bool VirtioGpuDevice::quiesceRenderer(
    std::chrono::milliseconds timeout) noexcept
{
    const auto began = std::chrono::steady_clock::now();
    const bool glSettled = UML_GPU_RENDERER.quiesce(timeout) == 0;
    if (venusContexts_.empty())
        return glSettled;
    /* A Venus context's queues are the host GPU's too, and what the guest
     * submitted to them is finished or not whatever the GL contexts did: the
     * time that is left is theirs, and nothing is submitted meanwhile. */
    const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - began);
    const bool venusSettled =
        UML_GPU_RENDERER.quiesceVenus(std::max(
            timeout - spent, std::chrono::milliseconds::zero())) == 0;
    return glSettled && venusSettled;
}

int VirtioGpuDevice::contextFenceStatus(
    const DeferredFence& fence) noexcept
{
    return UML_GPU_RENDERER.contextFenceStatus(
        fence.contextId, fence.ringIndex, fence.cookie);
}

/* Inlined into both callers: as a call it costs each fenced command 17
 * instructions. */
[[gnu::always_inline]] bool VirtioGpuDevice::completeFence(
    const protocol::GpuControlHeader& header,
    std::uint64_t fenceCookie,
    std::optional<DeferredFence>* deferredFence)
{
    const std::uint32_t ringIndex =
        (header.flags & protocol::gpuFlagInfoRingIndex) != 0
        ? header.ringIndex
        : 0;
    /* Venus places each guest ring on its own fence timeline, so any ring of
     * a Venus context is deferrable; Virgl retires one timeline per context,
     * so only its ring zero is. Venus ring indexes are already bounded by
     * validVenusFenceHeader().
     *
     * A fence without the ring flag is on the device's timeline, which the
     * wire answers in order (VIRTIO_GPU_F_UML_VIRGL_CTX_FENCE). The renderer
     * retires each Virgl context's fences on its own, so the order of the
     * flagless entries is kept by DeferredFences::retire(), which holds a
     * later one behind an earlier busy one. */
    auto& figures = uml::platform::graphicsWaitFigures();
    if (deferredFence != nullptr && fenceCookie != 0 &&
        header.contextId != 0 &&
        (ringIndex == 0 || venusContexts_.contains(header.contextId))) {
        const uml::platform::ScopedGraphicsPhase phase(
            figures, uml::platform::GraphicsPhase::fenceCreate);
        if (const int error = UML_GPU_RENDERER.createContextFence(
                header.contextId, ringIndex, fenceCookie)) {
            figures.noteRendererError(static_cast<std::uint32_t>(error));
            return false;
        }
        *deferredFence = DeferredFence {
            .contextId = header.contextId,
            .ringIndex = ringIndex,
            .cookie = fenceCookie,
            .ownTimeline = (header.flags & protocol::gpuFlagInfoRingIndex) != 0,
            .venus = venusContexts_.contains(header.contextId),
        };
        return true;
    }
    const uml::platform::ScopedGraphicsPhase phase(
        figures, uml::platform::GraphicsPhase::fenceWait);
    const int error = UML_GPU_RENDERER.createFenceAndWait(
        header.contextId,
        ringIndex,
        header.fenceId,
        stopRequested_);
    if (error != 0)
        figures.noteRendererError(static_cast<std::uint32_t>(error));
    return error == 0;
}

std::vector<std::uint8_t> VirtioGpuDevice::processInternal(
    std::span<const std::uint8_t> request,
    bool cursorQueue,
    std::uint64_t fenceCookie,
    std::optional<DeferredFence>* deferredFence,
    std::optional<std::uint32_t>* destroyedContextId)
{
    const auto* header = readStructure<protocol::GpuControlHeader>(request);
    if (header == nullptr) {
        protocol::GpuControlHeader empty {};
        return response(empty, protocol::GpuResponse::errorInvalidParameter);
    }
    const auto command = static_cast<protocol::GpuCommand>(header->type);

    if (cursorQueue) {
        /*
         * The cursor virtqueue has only a device-readable command
         * descriptor. Unlike the control queue, cursor commands do not carry
         * a writable response buffer; completion is reported solely through
         * the used ring. The device has no cursor plane, so it consumes them.
         */
        return {};
    }

    switch (command) {
    case protocol::GpuCommand::getDisplayInfo:
        return displayInfo(*header);

    case protocol::GpuCommand::getEdid: {
        const auto* edidRequest =
            readStructure<protocol::GpuGetEdid>(request);
        if (edidRequest == nullptr)
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        return edid(*edidRequest);
    }

    case protocol::GpuCommand::getCapsetInfo: {
        const auto* capsetInfoRequest =
            readStructure<protocol::GpuGetCapsetInfo>(request);
        if (capsetInfoRequest == nullptr)
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        return capsetInfo(*capsetInfoRequest);
    }

    case protocol::GpuCommand::umlGetMemory:
        return memoryReport(*header, request, memoryReplyMaximumSize);

    case protocol::GpuCommand::umlSetScanoutDescription:
        return scanoutDescription(*header, request);

    case protocol::GpuCommand::getCapset: {
        const auto* capsetRequest =
            readStructure<protocol::GpuGetCapset>(request);
        if (capsetRequest == nullptr)
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        return capset(*capsetRequest);
    }

    case protocol::GpuCommand::contextCreate: {
        const auto* create =
            readStructure<protocol::GpuContextCreate>(request);
        if (create == nullptr) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }
        const auto requestedCapset =
            create->contextInit & protocol::contextInitCapsetMask;
        if (create->header.contextId == protocol::invalidContextId ||
            create->nameLength >
                protocol::maximumContextDebugNameLength ||
            (requestedCapset != 0 &&
             requestedCapset != protocol::virglCapsetId &&
             requestedCapset != protocol::virgl2CapsetId &&
             !(UML_GPU_VENUS_OFFERED &&
               requestedCapset == protocol::venusCapsetId)) ||
            (create->contextInit & ~protocol::contextInitCapsetMask) != 0 ||
            contexts_.contains(create->header.contextId)) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }
        const auto rendererContextInit = requestedCapset == 0 ?
            protocol::virgl2CapsetId : create->contextInit;
        const std::string_view debugName(
            create->debugName.data(), create->nameLength);
        auto success = response(*header, protocol::GpuResponse::okNoData);
        /* A Venus context is named by both sets and the ledger, so it enters
         * all of them or none: a create that runs out of memory leaves no
         * trace, and the guest's retry of the same ID succeeds. The ledger
         * knows the context before the renderer does, since the renderer
         * reports the context's device memory from its first allocation. */
        try {
            contexts_.insert(create->header.contextId);
            if (requestedCapset == protocol::venusCapsetId)
                venusContexts_.insert(create->header.contextId);
            UML_GPU_LEDGER.contextCreated(
                create->header.contextId,
                debugName,
                requestedCapset == protocol::venusCapsetId,
                ContextMemoryLedger::Clock::now());
        } catch (const std::bad_alloc&) {
            contexts_.erase(create->header.contextId);
            venusContexts_.erase(create->header.contextId);
            return response(
                *header, protocol::GpuResponse::errorOutOfMemory);
        }
        if (UML_GPU_RENDERER.createContext(
                create->header.contextId,
                rendererContextInit,
                debugName) != 0) {
            UML_GPU_LEDGER.contextDestroyed(create->header.contextId);
            contexts_.erase(create->header.contextId);
            venusContexts_.erase(create->header.contextId);
            return response(
                *header, protocol::GpuResponse::errorInvalidContext);
        }
        if (requestedCapset == protocol::venusCapsetId) {
            uml::platform::graphicsWaitFigures().noteVenusContexts(
                venusContexts_.size());
        }
        return success;
    }

    case protocol::GpuCommand::contextDestroy: {
        if (header->contextId == protocol::invalidContextId ||
            !contexts_.contains(header->contextId)) {
            return response(
                *header, protocol::GpuResponse::errorInvalidContext);
        }
        auto success = response(*header, protocol::GpuResponse::okNoData);
        UML_GPU_RENDERER.destroyContext(header->contextId);
        UML_GPU_LEDGER.contextDestroyed(header->contextId);
        contexts_.erase(header->contextId);
        if (venusContexts_.erase(header->contextId) != 0) {
            uml::platform::graphicsWaitFigures().noteVenusContexts(
                venusContexts_.size());
        }
        if (destroyedContextId != nullptr)
            *destroyedContextId = header->contextId;
        return success;
    }

    case protocol::GpuCommand::contextAttachResource:
    case protocol::GpuCommand::contextDetachResource: {
        const auto* contextResource =
            readStructure<protocol::GpuContextResource>(request);
        if (contextResource == nullptr) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }
        if (command == protocol::GpuCommand::contextAttachResource) {
            if (!contexts_.contains(header->contextId)) {
                return response(
                    *header, protocol::GpuResponse::errorInvalidContext);
            }
            if (!virglResources_.contains(contextResource->resourceId) &&
                !blobResources_.contains(contextResource->resourceId) &&
                !resources_.contains(contextResource->resourceId)) {
                return response(
                    *header, protocol::GpuResponse::errorInvalidResource);
            }
            auto success = response(
                *header, protocol::GpuResponse::okNoData);
            if (virglResources_.contains(contextResource->resourceId) ||
                blobResources_.contains(contextResource->resourceId)) {
                bool credited = false;
                UML_GPU_LEDGER.contextActive(
                    header->contextId, ContextMemoryLedger::Clock::now());
                try {
                    credited = UML_GPU_LEDGER.resourceAttached(
                        header->contextId, contextResource->resourceId);
                } catch (const std::bad_alloc&) {
                    return response(
                        *header, protocol::GpuResponse::errorOutOfMemory);
                }
                if (UML_GPU_RENDERER.attachResource(
                        header->contextId,
                        contextResource->resourceId) != 0) {
                    if (credited) {
                        UML_GPU_LEDGER.resourceDetached(
                            header->contextId, contextResource->resourceId);
                    }
                    return response(
                        *header, protocol::GpuResponse::errorUnspecified);
                }
            }
            /*
             * Linux also associates legacy RESOURCE_CREATE_2D buffers with a
             * Virgl context. Those buffers remain on the device's software
             * 2D path, so there is no virglrenderer object to attach; context
             * association is valid bookkeeping and intentionally a no-op.
             */
            return success;
        }
        auto success = response(*header, protocol::GpuResponse::okNoData);
        if (contexts_.contains(header->contextId) &&
            (virglResources_.contains(contextResource->resourceId) ||
             blobResources_.contains(contextResource->resourceId))) {
            /*
             * RESOURCE_UNREF asks virglrenderer to detach the resource from
             * every context before removing it, and context destruction may
             * race the guest's resource bookkeeping. Preserve
             * virglrenderer's idempotent no-op semantics when either object
             * has already gone away.
             */
            if (UML_GPU_RENDERER.detachResource(
                    header->contextId,
                    contextResource->resourceId) != 0) {
                return response(
                    *header, protocol::GpuResponse::errorUnspecified);
            }
            UML_GPU_LEDGER.resourceDetached(
                header->contextId, contextResource->resourceId);
        }
        return success;
    }

    case protocol::GpuCommand::submit3d: {
        const auto* submit =
            readStructure<protocol::GpuSubmit3d>(request);
        if (submit == nullptr ||
            submit->size > protocol::maximumGpuSubmitSize ||
            submit->size % protocol::gpuCommandWordSize != 0 ||
            submit->size != request.size() - sizeof(*submit) ||
            (venusContexts_.contains(header->contextId) &&
             !validVenusFenceHeader(*header))) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }
        if (!contexts_.contains(header->contextId)) {
            std::fprintf(
                stderr,
                "Virtio-GPU submit rejected unknown context: id=%u bytes=%u\n",
                header->contextId,
                submit->size);
            return response(
                *header, protocol::GpuResponse::errorInvalidContext);
        }
        auto success = response(*header, protocol::GpuResponse::okNoData);
        UML_GPU_LEDGER.contextActive(
            header->contextId, ContextMemoryLedger::Clock::now());
        const auto commands = request.subspan(sizeof(*submit), submit->size);
        const int submitResult =
            UML_GPU_RENDERER.submit(header->contextId, commands);
        if (venusContexts_.contains(header->contextId) &&
            requestsVenusRing(commands)) {
            uml::platform::graphicsWaitFigures().noteVenusRingRequest();
        }
        if (submitResult != 0) {
            std::fprintf(
                stderr,
                "Virtio-GPU renderer submit failed: context=%u bytes=%u "
                "result=%d venus=%u\n",
                header->contextId,
                submit->size,
                submitResult,
                venusContexts_.contains(header->contextId) ? 1U : 0U);
            return response(
                *header, protocol::GpuResponse::errorInvalidContext);
        }
        if ((header->flags & protocol::gpuFlagFence) != 0 &&
            !completeFence(*header, fenceCookie, deferredFence)) {
            return response(
                *header, protocol::GpuResponse::errorUnspecified);
        }
        return success;
    }

    case protocol::GpuCommand::resourceCreate3d: {
        const auto* create =
            readStructure<protocol::GpuResourceCreate3d>(request);
        if (create == nullptr ||
            create->resourceId == protocol::invalidResourceId ||
            create->width == 0 || create->height == 0 ||
            create->depth == 0 || create->arraySize == 0 ||
            refusesPrivateFormat(create->format) ||
            resourceIdInUse(create->resourceId)) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }
        const VirglRenderer::Resource3d resource {
            .resourceId = create->resourceId,
            .target = create->target,
            .format = create->format,
            .bind = create->bind,
            .width = create->width,
            .height = create->height,
            .depth = create->depth,
            .arraySize = create->arraySize,
            .lastLevel = create->lastLevel,
            .sampleCount = create->sampleCount,
            .flags = create->flags,
        };
        auto success = response(*header, protocol::GpuResponse::okNoData);
        /* A resource made for a context is the context's activity once it
         * holds the bytes. */
        UML_GPU_LEDGER.contextActive(
            header->contextId, ContextMemoryLedger::Clock::now());
        try {
            UML_GPU_LEDGER.reserveResource(create->resourceId);
            virglResources_.emplace(
                create->resourceId,
                VirglResource {
                    .format =
                        static_cast<protocol::GpuFormat>(create->format),
                    .target = create->target,
                    .width = create->width,
                    .height = create->height,
                    .guestPages =
                        guestPageBuffer(create->target, create->bind),
                });
        } catch (const std::bad_alloc&) {
            UML_GPU_LEDGER.resourceReleased(create->resourceId);
            return response(
                *header, protocol::GpuResponse::errorOutOfMemory);
        }
        if (const int created = UML_GPU_RENDERER.createResource3d(resource);
            created != 0) {
            UML_GPU_LEDGER.resourceReleased(create->resourceId);
            virglResources_.erase(create->resourceId);
            /* The renderer reports a host driver with no room for the
             * resource's storage as ENOMEM, which is the one failure the
             * guest can tell from a resource it described wrongly: the
             * driver gives its application GL_OUT_OF_MEMORY, and the guest
             * kernel fails the creation ioctl with -ENOMEM. The renderer has
             * already reclaimed and retried by now, so this is a refusal that
             * reaches the guest, and the display counts it for the
             * application to report. */
            const bool noRoom = created == ENOMEM || created == -ENOMEM;
            if (noRoom)
                UML_GPU_DISPLAY.recordMemoryRefusal();
            return response(
                *header,
                noRoom ? protocol::GpuResponse::errorOutOfMemory
                       : protocol::GpuResponse::errorInvalidParameter);
        }
        UML_GPU_LEDGER.setResourceBytes(
            create->resourceId,
            UML_GPU_RENDERER.resourceStorageBytes(create->resourceId));
        return success;
    }

    case protocol::GpuCommand::resourceCreateBlob: {
        const auto* create =
            readStructure<protocol::GpuResourceCreateBlob>(request);
        const auto chargedSize = create == nullptr || create->size == 0 ||
                create->size > protocol::hostVisibleSharedMemoryRegionSize
            ? 0U
            : alignHostVisibleSize(create->size);
        const auto refuse = [&](const char* reason,
                                protocol::GpuResponse answer, int rc = 0) {
            logBlobRefusal(reason, rc, header->contextId, create);
            return response(*header, answer);
        };
        if (create == nullptr ||
            create->resourceId == protocol::invalidResourceId ||
            create->header.flags != 0 ||
            create->header.fenceId != 0 ||
            create->header.ringIndex != 0 ||
            !headerPaddingIsZero(create->header) ||
            create->size == 0 ||
            create->size > protocol::hostVisibleSharedMemoryRegionSize ||
            chargedSize == 0 ||
            (create->flags & ~protocol::blobFlagMask) != 0 ||
            create->memory != protocol::blobMemoryHost3d ||
            create->entryCount != 0 ||
            resourceIdInUse(create->resourceId)) {
            return refuse(
                "bad arguments",
                protocol::GpuResponse::errorInvalidParameter);
        }
        /* Renderer-owned blob storage is not resident in the guest-visible
         * aperture until RESOURCE_MAP_BLOB. Bound the control-plane objects
         * here; map-time range and overlap checks bound aperture residency. */
        if (blobResources_.size() >=
            protocol::maximumHostVisibleBlobResources) {
            return refuse(
                "too many blob resources",
                protocol::GpuResponse::errorOutOfMemory);
        }
        /*
         * Both renderer capsets own host storage the guest can map: Venus
         * publishes Vulkan device memory, and Virgl publishes the coherent
         * buffer storage behind GL_ARB_buffer_storage. Any 3D context may
         * therefore create a host-visible blob; the aperture bounds above
         * apply equally to both.
         */
        if (!contexts_.contains(header->contextId)) {
            return refuse(
                "unknown context",
                protocol::GpuResponse::errorInvalidContext);
        }
        if (request.size() != sizeof(*create)) {
            return refuse(
                "bad request size",
                protocol::GpuResponse::errorInvalidParameter);
        }

        UML_GPU_LEDGER.contextActive(
            header->contextId, ContextMemoryLedger::Clock::now());
        try {
            auto success = response(*header, protocol::GpuResponse::okNoData);
            LedgerReservation reservation(UML_GPU_LEDGER, create->resourceId);
            auto [iterator, inserted] = blobResources_.emplace(
                create->resourceId,
                BlobResource {
                    .contextId = header->contextId,
                    .venus = venusContexts_.contains(header->contextId),
                    .memory = create->memory,
                    .flags = create->flags,
                    .size = create->size,
                    .chargedSize = chargedSize,
                });
            if (!inserted) {
                return refuse(
                    "resource in use",
                    protocol::GpuResponse::errorInvalidResource);
            }
            const VirglRenderer::ResourceBlob resource {
                .resourceId = create->resourceId,
                .contextId = header->contextId,
                .memory = create->memory,
                .flags = create->flags,
                .blobId = create->blobId,
                .size = create->size,
            };
            if (const int created =
                    UML_GPU_RENDERER.createResourceBlob(resource);
                created != 0) {
                blobResources_.erase(iterator);
                /* A blob the host had no memory to create is answered as
                 * out of memory, so the guest can tell it from a blob it
                 * described wrongly, and the display counts it as it counts
                 * a refused 3D resource. */
                const bool noRoom = created == ENOMEM || created == -ENOMEM;
                if (noRoom)
                    UML_GPU_DISPLAY.recordMemoryRefusal();
                return refuse(
                    "renderer",
                    noRoom ? protocol::GpuResponse::errorOutOfMemory
                           : protocol::GpuResponse::errorInvalidParameter,
                    created);
            }
            UML_GPU_LEDGER.blobMade(
                create->resourceId, header->contextId, create->size);
            reservation.commit();
            return success;
        } catch (const std::bad_alloc&) {
            return refuse(
                "host out of memory",
                protocol::GpuResponse::errorOutOfMemory);
        }
    }

    case protocol::GpuCommand::resourceMapBlob: {
        const auto* map =
            readStructure<protocol::GpuResourceMapBlob>(request);
        if (map == nullptr ||
            request.size() != sizeof(*map) ||
            map->header.flags != 0 ||
            map->header.fenceId != 0 ||
            map->header.contextId != 0 ||
            map->header.ringIndex != 0 ||
            !headerPaddingIsZero(map->header) ||
            map->padding != 0 ||
            map->offset % protocol::hostVisibleSharedMemoryAlignment != 0) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }
        const auto iterator = blobResources_.find(map->resourceId);
        if (iterator == blobResources_.end()) {
            return response(
                *header, protocol::GpuResponse::errorInvalidResource);
        }
        auto& resource = iterator->second;
        if ((resource.flags & protocol::blobFlagMappable) == 0 ||
            resource.mappingState != BlobResource::MappingState::unmapped ||
            map->offset > protocol::hostVisibleSharedMemoryRegionSize ||
            resource.chargedSize >
                protocol::hostVisibleSharedMemoryRegionSize - map->offset) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }
        const auto pages = blobMappingPages(map->offset, resource.chargedSize);
        if (std::any_of(pages.begin(), pages.end(), [](std::uint32_t owner) {
                return owner != protocol::invalidResourceId;
            })) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }

        std::uint32_t descriptorType = 0;
        int descriptor = -1;
        const int exportResult = UML_GPU_RENDERER.exportResourceBlob(
            map->resourceId, descriptorType, descriptor);
        UniqueDescriptor ownedDescriptor {descriptor};
        if (exportResult != 0 || descriptor < 0 ||
            descriptorType != VirglRenderer::sharedMemoryBlobDescriptor) {
            return response(
                *header, protocol::GpuResponse::errorUnspecified);
        }
        /* The guest is given chargedSize bytes of this file, and the host maps
         * the same range; an access past the file's end ends the host process.
         * The renderer bounds a blob where it is created, and the transport
         * checks the range again before it hands the guest a descriptor. This
         * answers a request that the descriptor cannot back, whatever the
         * renderer made of it, before anything is queued: the descriptor is
         * closed here and the guest keeps its device. */
        struct stat descriptorStatus {};
        if (::fstat(descriptor, &descriptorStatus) != 0 ||
            descriptorStatus.st_size < 0 ||
            static_cast<std::uint64_t>(descriptorStatus.st_size) <
                resource.chargedSize) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }
        std::uint32_t mapInfo = 0;
        if (UML_GPU_RENDERER.resourceMapInfo(
                map->resourceId, mapInfo) != 0 ||
            (mapInfo & ~protocol::mapCacheMask) != 0 ||
            (mapInfo & protocol::mapCacheMask) >
                protocol::mapCacheWriteCombined) {
            return response(
                *header, protocol::GpuResponse::errorUnspecified);
        }

        if (nextSharedMemoryActionId_ == 0) {
            return response(
                *header, protocol::GpuResponse::errorUnspecified);
        }
        protocol::GpuMapInfo information {};
        information.header = *header;
        information.header.type =
            static_cast<std::uint32_t>(protocol::GpuResponse::okMapInfo);
        information.header.flags &=
            protocol::gpuFlagFence | protocol::gpuFlagInfoRingIndex;
        information.mapInfo = mapInfo;
        std::vector<std::uint8_t> bytes(sizeof(information));
        std::memcpy(bytes.data(), &information, sizeof(information));
        const auto actionId = nextSharedMemoryActionId_++;
        try {
            sharedMemoryActions_.push_back(SharedMemoryAction {
                .type = SharedMemoryAction::Type::map,
                .actionId = actionId,
                .resourceId = map->resourceId,
                .regionId = protocol::hostVisibleSharedMemoryRegionId,
                .descriptorOffset = 0,
                .regionOffset = map->offset,
                .length = resource.chargedSize,
                .writable = true,
                .descriptor = std::move(ownedDescriptor),
            });
        } catch (const std::bad_alloc&) {
            return response(
                *header, protocol::GpuResponse::errorOutOfMemory);
        }
        resource.mappingState = BlobResource::MappingState::mapping;
        resource.regionOffset = map->offset;
        resource.pendingActionId = actionId;
        std::fill(pages.begin(), pages.end(), map->resourceId);
        return bytes;
    }

    case protocol::GpuCommand::resourceUnmapBlob: {
        const auto* unmap =
            readStructure<protocol::GpuResourceUnmapBlob>(request);
        if (unmap == nullptr ||
            request.size() != sizeof(*unmap) ||
            unmap->header.flags != 0 ||
            unmap->header.fenceId != 0 ||
            unmap->header.contextId != 0 ||
            unmap->header.ringIndex != 0 ||
            !headerPaddingIsZero(unmap->header) ||
            unmap->padding != 0) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }
        const auto iterator = blobResources_.find(unmap->resourceId);
        if (iterator == blobResources_.end()) {
            return response(
                *header, protocol::GpuResponse::errorInvalidResource);
        }
        auto& resource = iterator->second;
        if (resource.mappingState != BlobResource::MappingState::mapped) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }
        auto success = response(*header, protocol::GpuResponse::okNoData);
        if (const auto error = queueUnmap(unmap->resourceId, resource))
            return response(*header, *error);
        return success;
    }

    case protocol::GpuCommand::transferToHost3d:
    case protocol::GpuCommand::transferFromHost3d: {
        const auto* transfer =
            readStructure<protocol::GpuTransferHost3d>(request);
        if (transfer == nullptr) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }
        if (header->contextId != protocol::invalidContextId &&
            !contexts_.contains(header->contextId)) {
            return response(
                *header, protocol::GpuResponse::errorInvalidContext);
        }
        if (header->contextId != protocol::invalidContextId) {
            UML_GPU_LEDGER.contextActive(
                header->contextId, ContextMemoryLedger::Clock::now());
        }
        const auto resource =
            virglResources_.find(transfer->resourceId);
        if (resource == virglResources_.end()) {
            return response(
                *header, protocol::GpuResponse::errorInvalidResource);
        }
        if (resource->second.vectors.empty() ||
            transfer->box.width == 0 ||
            transfer->box.height == 0 ||
            transfer->box.depth == 0) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }
        const VirglRenderer::Box box {
            .x = transfer->box.x,
            .y = transfer->box.y,
            .z = transfer->box.z,
            .width = transfer->box.width,
            .height = transfer->box.height,
            .depth = transfer->box.depth,
        };
        auto success = response(*header, protocol::GpuResponse::okNoData);
        /* A kept transfer runs on the bytes copied when it arrived. */
        const int transferred = replayPayload_ != nullptr
            ? UML_GPU_RENDERER.transferResourceFromBytes(
                  transfer->resourceId,
                  header->contextId,
                  transfer->level,
                  transfer->stride,
                  transfer->layerStride,
                  box,
                  *replayPayload_)
            : UML_GPU_RENDERER.transferResource(
                  command == protocol::GpuCommand::transferToHost3d,
                  transfer->resourceId,
                  header->contextId,
                  transfer->level,
                  transfer->stride,
                  transfer->layerStride,
                  box,
                  transfer->offset);
        if (transferred != 0) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }
        if ((header->flags & protocol::gpuFlagFence) != 0 &&
            !completeFence(*header, fenceCookie, deferredFence)) {
            return response(
                *header, protocol::GpuResponse::errorUnspecified);
        }
        return success;
    }

    case protocol::GpuCommand::resourceCreate2d: {
        const auto* create =
            readStructure<protocol::GpuResourceCreate2d>(request);
        if (create == nullptr ||
            create->resourceId == protocol::invalidResourceId ||
            create->width == 0 || create->height == 0 ||
            !acceptsFormat(create->format)) {
            return response(*header, protocol::GpuResponse::errorInvalidParameter);
        }
        if (resourceIdInUse(create->resourceId)) {
            return response(*header, protocol::GpuResponse::errorInvalidResource);
        }
        const auto size = pixelBufferSize(create->width, create->height);
        if (!size)
            return response(*header, protocol::GpuResponse::errorOutOfMemory);
        try {
            auto success = response(
                *header, protocol::GpuResponse::okNoData);
            Resource resource {
                .format = static_cast<protocol::GpuFormat>(create->format),
                .width = create->width,
                .height = create->height,
                .pixels = std::vector<std::uint8_t>(*size),
            };
            resources_.emplace(create->resourceId, std::move(resource));
            return success;
        } catch (const std::bad_alloc&) {
            return response(*header, protocol::GpuResponse::errorOutOfMemory);
        }
    }

    case protocol::GpuCommand::resourceUnref: {
        const auto* reference =
            readStructure<protocol::GpuResourceReference>(request);
        if (reference == nullptr)
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        auto success = response(*header, protocol::GpuResponse::okNoData);
        if (resources_.erase(reference->resourceId) != 0) {
            if (scanoutResource_ == reference->resourceId) {
                clearScanout();
            }
            return success;
        }
        if (const auto virgl = virglResources_.find(reference->resourceId);
            virgl != virglResources_.end()) {
            /* The renderer retains the resource's iovec array, so release its
             * reference before erasing the vector that owns that array. */
            UML_GPU_RENDERER.unrefResource(reference->resourceId);
            UML_GPU_LEDGER.resourceReleased(reference->resourceId);
            virglResources_.erase(virgl);
            if (scanoutResource_ == reference->resourceId) {
                clearScanout();
            }
            return success;
        }
        if (const auto blob = blobResources_.find(reference->resourceId);
            blob != blobResources_.end()) {
            auto& resource = blob->second;
            if (scanoutResource_ == reference->resourceId)
                clearScanout();
            if (resource.mappingState == BlobResource::MappingState::mapping ||
                resource.mappingState == BlobResource::MappingState::unmapping) {
                return response(
                    *header, protocol::GpuResponse::errorInvalidParameter);
            }
            if (resource.mappingState == BlobResource::MappingState::mapped) {
                if (const auto error =
                        queueUnmap(reference->resourceId, resource)) {
                    return response(*header, *error);
                }
                resource.retireAfterAction = true;
                return success;
            }
            UML_GPU_RENDERER.unrefResource(reference->resourceId);
            UML_GPU_LEDGER.resourceReleased(reference->resourceId);
            blobResources_.erase(blob);
            return success;
        }
        return response(*header, protocol::GpuResponse::errorInvalidResource);
    }

    case protocol::GpuCommand::resourceAttachBacking: {
        const auto* attach =
            readStructure<protocol::GpuAttachBacking>(request);
        if (attach == nullptr ||
            attach->entryCount == 0 ||
            attach->entryCount > protocol::maximumResourceBackingEntries)
            return response(*header, protocol::GpuResponse::errorInvalidParameter);
        if (const auto iterator = resources_.find(attach->resourceId);
            iterator != resources_.end()) {
            if (!iterator->second.backing.empty())
                return response(
                    *header, protocol::GpuResponse::errorInvalidParameter);
            const std::size_t expected =
                sizeof(*attach) +
                static_cast<std::size_t>(attach->entryCount) *
                    sizeof(protocol::GpuMemoryEntry);
            if (request.size() < expected)
                return response(
                    *header, protocol::GpuResponse::errorInvalidParameter);
            std::vector<BackingEntry> backing;
            backing.reserve(attach->entryCount);
            const auto* entries =
                reinterpret_cast<const protocol::GpuMemoryEntry*>(
                    request.data() + sizeof(*attach));
            for (std::uint32_t index = 0;
                 index < attach->entryCount;
                 ++index) {
                if (!backingRangeFits(
                        entries[index].address, entries[index].length))
                    return response(
                        *header,
                        protocol::GpuResponse::errorInvalidParameter);
                backing.push_back({
                    .address = entries[index].address,
                    .length = entries[index].length,
                });
            }
            auto success = response(
                *header, protocol::GpuResponse::okNoData);
            iterator->second.backing = std::move(backing);
            return success;
        }

        const auto virgl = virglResources_.find(attach->resourceId);
        if (virgl == virglResources_.end())
            return response(
                *header, protocol::GpuResponse::errorInvalidResource);
        if (!virgl->second.vectors.empty())
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        auto success = response(*header, protocol::GpuResponse::okNoData);
        std::vector<iovec> vectors;
        if (!parseBacking(
                request,
                sizeof(*attach),
                attach->entryCount,
                vectors)) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }
        const int attachResult = UML_GPU_RENDERER.attachBacking(
            attach->resourceId, vectors);
        if (attachResult != 0) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }
        /* Virgl retains the iovec array pointer. Swapping the successfully
         * attached allocation into the resource preserves that address and
         * makes the final bookkeeping commit non-throwing. */
        virgl->second.vectors.swap(vectors);
        return success;
    }

    case protocol::GpuCommand::resourceDetachBacking: {
        const auto* reference =
            readStructure<protocol::GpuResourceReference>(request);
        if (reference == nullptr)
            return response(*header, protocol::GpuResponse::errorInvalidParameter);
        if (const auto iterator = resources_.find(reference->resourceId);
            iterator != resources_.end()) {
            auto success = response(
                *header, protocol::GpuResponse::okNoData);
            iterator->second.backing.clear();
            return success;
        }
        const auto virgl =
            virglResources_.find(reference->resourceId);
        if (virgl == virglResources_.end())
            return response(
                *header, protocol::GpuResponse::errorInvalidResource);
        auto success = response(*header, protocol::GpuResponse::okNoData);
        UML_GPU_RENDERER.detachBacking(reference->resourceId);
        virgl->second.vectors.clear();
        return success;
    }

    case protocol::GpuCommand::transferToHost2d: {
        const auto* transfer =
            readStructure<protocol::GpuTransferToHost2d>(request);
        if (transfer == nullptr)
            return response(*header, protocol::GpuResponse::errorInvalidParameter);
        const auto iterator = resources_.find(transfer->resourceId);
        if (iterator == resources_.end())
            return response(*header, protocol::GpuResponse::errorInvalidResource);
        auto& resource = iterator->second;
        if (!rectangleFits(
                transfer->rectangle, resource.width, resource.height)) {
            return response(*header, protocol::GpuResponse::errorInvalidParameter);
        }
        const auto rowBytes =
            static_cast<std::size_t>(transfer->rectangle.width) *
            protocol::gpuBytesPerPixel;
        auto success = response(*header, protocol::GpuResponse::okNoData);
        try {
            transferStaging_.resize(
                rowBytes * static_cast<std::size_t>(
                    transfer->rectangle.height));
        } catch (const std::bad_alloc&) {
            return response(*header, protocol::GpuResponse::errorOutOfMemory);
        }
        const std::uint64_t sourceStride =
            static_cast<std::uint64_t>(resource.width) *
            protocol::gpuBytesPerPixel;
        for (std::uint32_t row = 0; row < transfer->rectangle.height; ++row) {
            if (static_cast<std::uint64_t>(row) >
                (std::numeric_limits<std::uint64_t>::max() -
                    transfer->offset) /
                    sourceStride) {
                return response(
                    *header, protocol::GpuResponse::errorInvalidParameter);
            }
            const auto sourceOffset =
                transfer->offset +
                static_cast<std::uint64_t>(row) * sourceStride;
            if (!readBacking(
                    resource,
                    sourceOffset,
                    std::span(transferStaging_).subspan(
                        static_cast<std::size_t>(row) * rowBytes,
                        rowBytes))) {
                return response(
                    *header, protocol::GpuResponse::errorInvalidParameter);
            }
        }
        for (std::uint32_t row = 0; row < transfer->rectangle.height; ++row) {
            const auto destinationOffset =
                (static_cast<std::size_t>(transfer->rectangle.y + row) *
                    resource.width +
                    transfer->rectangle.x) *
                protocol::gpuBytesPerPixel;
            std::memcpy(
                resource.pixels.data() + destinationOffset,
                transferStaging_.data() +
                    static_cast<std::size_t>(row) * rowBytes,
                rowBytes);
        }
        return success;
    }

    case protocol::GpuCommand::setScanout: {
        const auto* scanout =
            readStructure<protocol::GpuSetScanout>(request);
        if (scanout == nullptr ||
            scanout->scanoutId != protocol::primaryScanoutId)
            return response(*header, protocol::GpuResponse::errorInvalidScanout);
        if (scanout->resourceId == protocol::invalidResourceId) {
            auto success = response(
                *header, protocol::GpuResponse::okNoData);
            clearScanout();
            return success;
        }
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        VirglResource* virglResource = nullptr;
        if (const auto iterator = resources_.find(scanout->resourceId);
            iterator != resources_.end()) {
            /* A resource made while the driver had the 10-bit feature stays
             * after a negotiation without it, and is no scanout then. */
            if (!acceptsFormat(
                    static_cast<std::uint32_t>(iterator->second.format))) {
                return response(
                    *header, protocol::GpuResponse::errorInvalidParameter);
            }
            width = iterator->second.width;
            height = iterator->second.height;
        } else if (const auto virgl =
                       virglResources_.find(scanout->resourceId);
                   virgl != virglResources_.end()) {
            if (!acceptsFormat(static_cast<std::uint32_t>(
                    scanoutFormatOfVirglResource(virgl->second.format)))) {
                return response(
                    *header, protocol::GpuResponse::errorInvalidParameter);
            }
            width = virgl->second.width;
            height = virgl->second.height;
            virglResource = &virgl->second;
        } else {
            return response(
                *header, protocol::GpuResponse::errorInvalidResource);
        }
        if (!rectangleFits(scanout->rectangle, width, height))
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        /* A Virgl scanout's readback staging is allocated by its first flush
         * that reads back, but the scanout must be one it could hold. */
        if (virglResource != nullptr &&
            !pixelBufferSize(
                scanout->rectangle.width, scanout->rectangle.height)) {
            return response(*header, protocol::GpuResponse::errorOutOfMemory);
        }
        auto success = response(*header, protocol::GpuResponse::okNoData);
        const bool dimensionsChanged =
            scanoutRectangle_.width != scanout->rectangle.width ||
            scanoutRectangle_.height != scanout->rectangle.height;
        if (dimensionsChanged &&
            !UML_GPU_DISPLAY.guestScanoutChanged(
                scanout->rectangle.width,
                scanout->rectangle.height)) {
            protocol::GpuControlHeader failure = *header;
            failure.type = static_cast<std::uint32_t>(
                protocol::GpuResponse::errorOutOfMemory);
            failure.flags &=
                protocol::gpuFlagFence | protocol::gpuFlagInfoRingIndex;
            std::memcpy(success.data(), &failure, sizeof(failure));
            return success;
        }
        /* Staging for another size, or for a scanout that never reads back,
         * is only held memory. */
        if (virglResource == nullptr || dimensionsChanged)
            std::vector<std::uint8_t>().swap(readbackStaging_);
        releaseBlobScanout();
        scanoutResource_ = scanout->resourceId;
        scanoutRectangle_ = scanout->rectangle;
        UML_GPU_DISPLAY.setGuestScanoutMode(
            scanout->rectangle.width, scanout->rectangle.height);
        UML_GPU_DISPLAY.setGuestScanoutActive(true);
        return success;
    }

    case protocol::GpuCommand::setScanoutBlob: {
        const auto* scanout =
            readStructure<protocol::GpuSetScanoutBlob>(request);
        if (scanout == nullptr ||
            request.size() != sizeof(*scanout) ||
            scanout->scanoutId != protocol::primaryScanoutId) {
            return response(
                *header, protocol::GpuResponse::errorInvalidScanout);
        }
        if (scanout->resourceId == protocol::invalidResourceId) {
            auto success = response(
                *header, protocol::GpuResponse::okNoData);
            clearScanout();
            return success;
        }
        const auto blob = blobResources_.find(scanout->resourceId);
        if (blob == blobResources_.end()) {
            return response(
                *header, protocol::GpuResponse::errorInvalidResource);
        }
        const bool unusedPlanesAreZero = std::all_of(
            scanout->strides.begin() + 1, scanout->strides.end(),
            [](std::uint32_t value) { return value == 0; }) &&
            std::all_of(
                scanout->offsets.begin() + 1, scanout->offsets.end(),
                [](std::uint32_t value) { return value == 0; });
        if (!acceptsFormat(scanout->format) || scanout->padding != 0 ||
            !unusedPlanesAreZero ||
            !rectangleFits(
                scanout->rectangle, scanout->width, scanout->height) ||
            !linearImageRangeFits(
                blob->second.size, scanout->offsets[0],
                scanout->strides[0], scanout->width, scanout->height)) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }

        auto success = response(*header, protocol::GpuResponse::okNoData);
        void* texture = nullptr;
        const int scanoutResult = UML_GPU_RENDERER.createBlobScanout(
            scanout->resourceId, scanout->width, scanout->height,
            scanout->format, scanout->strides[0], scanout->offsets[0],
            texture);
        const bool readback = scanoutResult != 0 || texture == nullptr;
#if !UML_GPU_SOFTWARE_RENDERER
        if (readback && blob->second.venus) {
            return response(
                *header, protocol::GpuResponse::errorInvalidParameter);
        }
#endif
        /*
         * A Virgl context's blob is a GL texture with no scanout texture of
         * its own; Android's gralloc allocates the compositor's framebuffers
         * this way once blobs exist. Each flush presents the Metal texture
         * that stores the GL texture, and reads the blob back into the CPU
         * framebuffer only when there is none. That readback allocates its
         * staging at the first flush that needs it, so a scanout the display
         * always takes as a Metal texture holds none.
         */
        if (readback &&
            !pixelBufferSize(
                scanout->rectangle.width, scanout->rectangle.height)) {
            return response(*header, protocol::GpuResponse::errorOutOfMemory);
        }
        /* The scanout rectangle is the guest mode whichever path shows it,
         * so the display sizes presentation, input and its window to it as
         * it does for a classic scanout. */
        const bool dimensionsChanged =
            scanoutRectangle_.width != scanout->rectangle.width ||
            scanoutRectangle_.height != scanout->rectangle.height;
        if (dimensionsChanged &&
            !UML_GPU_DISPLAY.guestScanoutChanged(
                scanout->rectangle.width,
                scanout->rectangle.height)) {
            if (texture != nullptr)
                UML_GPU_RENDERER.releaseBlobScanout(texture);
            protocol::GpuControlHeader failure = *header;
            failure.type = static_cast<std::uint32_t>(
                protocol::GpuResponse::errorOutOfMemory);
            failure.flags &=
                protocol::gpuFlagFence | protocol::gpuFlagInfoRingIndex;
            std::memcpy(success.data(), &failure, sizeof(failure));
            return success;
        }
        if (!readback || dimensionsChanged)
            std::vector<std::uint8_t>().swap(readbackStaging_);
        releaseBlobScanout();
        scanoutResource_ = scanout->resourceId;
        scanoutRectangle_ = scanout->rectangle;
        scanoutFormat_ = static_cast<protocol::GpuFormat>(scanout->format);
        scanoutWidth_ = scanout->width;
        scanoutHeight_ = scanout->height;
        scanoutStride_ = scanout->strides[0];
        scanoutOffset_ = scanout->offsets[0];
        scanoutTexture_ = texture;
#if UML_GPU_SOFTWARE_RENDERER
        // lavapipe's Venus blobs are host memory in a shared-memory file, so
        // each flush copies from the blob's mapping.
        scanoutVirglBlob_ = readback && !blob->second.venus;
#else
        scanoutVirglBlob_ = readback;
#endif
        UML_GPU_DISPLAY.setGuestScanoutMode(
            scanout->rectangle.width, scanout->rectangle.height);
        UML_GPU_DISPLAY.setGuestScanoutActive(true);
        return success;
    }

    case protocol::GpuCommand::resourceFlush: {
        const auto* flush =
            readStructure<protocol::GpuResourceFlush>(request);
        if (flush == nullptr)
            return response(*header, protocol::GpuResponse::errorInvalidParameter);
        /* The session record's frame count and longest gap
         * (platform/frame_figures.hpp): the flush of the guest's scanout,
         * whichever way it is shown. */
        if (scanoutResource_ != protocol::invalidResourceId &&
            flush->resourceId == scanoutResource_) {
            uml::platform::noteScanoutFlush();
            ++scanoutFlushes_;
        }
        if (const auto iterator = resources_.find(flush->resourceId);
            iterator != resources_.end()) {
            const auto& resource = iterator->second;
            if (!rectangleFits(
                    flush->rectangle, resource.width, resource.height)) {
                return response(
                    *header, protocol::GpuResponse::errorInvalidParameter);
            }
            if (flush->resourceId != scanoutResource_)
                return response(*header, protocol::GpuResponse::okNoData);
            const auto flushed = intersectRectangles(
                flush->rectangle, scanoutRectangle_);
            if (!flushed)
                return response(*header, protocol::GpuResponse::okNoData);
            /* A display that converts a frame's colours needs the whole of
             * it: the part a flush did not touch is converted under this
             * frame's description (as for a frame read back,
             * presentReadback). */
            const auto damage = UML_GPU_DISPLAY.needsFullCpuFallbackFor(description_)
                ? scanoutRectangle_ : *flushed;
            auto success = response(
                *header, protocol::GpuResponse::okNoData);
            try {
                UML_GPU_DISPLAY.update(
                    std::span<const std::uint8_t>(resource.pixels),
                    resource.width,
                    resource.height,
                    static_cast<std::size_t>(resource.width) *
                        protocol::gpuBytesPerPixel,
                    resource.format,
                    damage.x,
                    damage.y,
                    damage.x - scanoutRectangle_.x,
                    damage.y - scanoutRectangle_.y,
                    damage.width,
                    damage.height,
                    description_);
            } catch (const std::bad_alloc&) {
                return response(
                    *header, protocol::GpuResponse::errorOutOfMemory);
            } catch (...) {
                return response(
                    *header, protocol::GpuResponse::errorUnspecified);
            }
            return success;
        }

        if (const auto virgl = virglResources_.find(flush->resourceId);
            virgl != virglResources_.end()) {
            auto& resource = virgl->second;
            if (!rectangleFits(
                    flush->rectangle, resource.width, resource.height)) {
                return response(
                    *header, protocol::GpuResponse::errorInvalidParameter);
            }
            if (flush->resourceId != scanoutResource_)
                return response(
                    *header, protocol::GpuResponse::okNoData);
            const auto damage = intersectRectangles(
                flush->rectangle, scanoutRectangle_);
            if (!damage)
                return response(
                    *header, protocol::GpuResponse::okNoData);
            auto success = response(
                *header, protocol::GpuResponse::okNoData);
            if (const auto result = presentVirglScanout(
                    flush->resourceId,
                    VirglScanoutSource {
                        .width = resource.width,
                        .height = resource.height,
                        .format = scanoutFormatOfVirglResource(
                            resource.format),
                    },
                    *damage,
                    description_);
                result != protocol::GpuResponse::okNoData) {
                return response(*header, result);
            }
            return success;
        }

        if (blobResources_.contains(flush->resourceId)) {
            if (flush->resourceId != scanoutResource_)
                return response(
                    *header, protocol::GpuResponse::okNoData);
            if (!rectangleFits(
                    flush->rectangle, scanoutWidth_, scanoutHeight_)) {
                return response(
                    *header, protocol::GpuResponse::errorInvalidParameter);
            }
            const auto damage = intersectRectangles(
                flush->rectangle, scanoutRectangle_);
            if (!damage)
                return response(
                    *header, protocol::GpuResponse::okNoData);
            auto success = response(
                *header, protocol::GpuResponse::okNoData);
            if (scanoutVirglBlob_) {
                /* A Virgl context's blob is a GL texture. Show the Metal
                 * texture that stores it when it holds exactly this scanout,
                 * and read it back otherwise. */
                if (const auto result = presentVirglScanout(
                        flush->resourceId,
                        VirglScanoutSource {
                            .width = scanoutWidth_,
                            .height = scanoutHeight_,
                            .format = scanoutFormat_,
                            .blob = true,
                        },
                        *damage,
                        description_);
                    result != protocol::GpuResponse::okNoData) {
                    return response(*header, result);
                }
                return success;
            }
            const auto outcome = scanoutTexture_ != nullptr
                ? UML_GPU_DISPLAY.presentMetal(MetalScanout {
                      .texture = scanoutTexture_,
                      .sourceWidth = scanoutWidth_,
                      .sourceHeight = scanoutHeight_,
                      .sourceX = scanoutRectangle_.x,
                      .sourceY = scanoutRectangle_.y,
                      .width = scanoutRectangle_.width,
                      .height = scanoutRectangle_.height,
                      .damageX = damage->x,
                      .damageY = damage->y,
                      .damageWidth = damage->width,
                      .damageHeight = damage->height,
                      .description = description_,
                      /* The texture of a blob the Venus driver made says
                       * nothing of the format the guest declared for it. */
                      .tenBitAllowed = scanout10BitNegotiated_ &&
                          scanout10BitFormat(
                              static_cast<std::uint32_t>(scanoutFormat_)),
                  })
                : PresentOutcome::unsupported;
            if (presentAccepted(outcome)) {
                return success;
            }

            UML_GPU_DISPLAY.recordCpuFallbackFrame();
            if (scanoutTexture_ != nullptr)
                reportNativeScanoutFallback();
            if (scanoutMapping_ == nullptr) {
                void* mapping = nullptr;
                std::uint64_t mappingSize = 0;
                if (UML_GPU_RENDERER.mapResource(
                        flush->resourceId, mapping, mappingSize) != 0 ||
                    mapping == nullptr ||
                    !linearImageRangeFits(
                        mappingSize, scanoutOffset_, scanoutStride_,
                        scanoutWidth_, scanoutHeight_)) {
                    if (mapping != nullptr)
                        UML_GPU_RENDERER.unmapResource(flush->resourceId);
                    return response(
                        *header, protocol::GpuResponse::errorUnspecified);
                }
                scanoutMapping_ = mapping;
                scanoutMappingSize_ = mappingSize;
            }

            /* As for a 2-D resource: a display that converts a frame's
             * colours needs the whole of it. */
            const auto fallbackDamage =
                UML_GPU_DISPLAY.needsFullCpuFallbackFor(description_) ?
                scanoutRectangle_ : *damage;
            try {
                const auto* pixels = static_cast<const std::uint8_t*>(
                    scanoutMapping_);
                UML_GPU_DISPLAY.update(
                    std::span<const std::uint8_t>(
                        pixels + scanoutOffset_,
                        static_cast<std::size_t>(
                            scanoutMappingSize_ - scanoutOffset_)),
                    scanoutWidth_,
                    scanoutHeight_,
                    scanoutStride_,
                    scanoutFormat_,
                    fallbackDamage.x,
                    fallbackDamage.y,
                    fallbackDamage.x - scanoutRectangle_.x,
                    fallbackDamage.y - scanoutRectangle_.y,
                    fallbackDamage.width,
                    fallbackDamage.height,
                    description_);
            } catch (const std::bad_alloc&) {
                return response(
                    *header, protocol::GpuResponse::errorOutOfMemory);
            } catch (...) {
                return response(
                    *header, protocol::GpuResponse::errorUnspecified);
            }
            return success;
        }

        return response(*header, protocol::GpuResponse::errorInvalidResource);
    }

    default:
        return response(*header, protocol::GpuResponse::errorUnspecified);
    }
}

std::optional<VirtioGpuDevice::SharedMemoryAction>
VirtioGpuDevice::takeSharedMemoryAction() noexcept
{
    if (sharedMemoryActions_.empty())
        return std::nullopt;
    auto action = std::move(sharedMemoryActions_.front());
    sharedMemoryActions_.erase(sharedMemoryActions_.begin());
    return action;
}

void VirtioGpuDevice::completeSharedMemoryAction(
    std::uint64_t actionId,
    bool success) noexcept
{
    for (auto iterator = blobResources_.begin();
         iterator != blobResources_.end();
         ++iterator) {
        auto& resource = iterator->second;
        if (resource.pendingActionId != actionId)
            continue;
        resource.pendingActionId = 0;
        if (resource.mappingState == BlobResource::MappingState::mapping) {
            resource.mappingState = success
                ? BlobResource::MappingState::mapped
                : BlobResource::MappingState::unmapped;
            if (!success) {
                const auto pages = blobMappingPages(
                    resource.regionOffset, resource.chargedSize);
                std::fill(pages.begin(), pages.end(), protocol::invalidResourceId);
                resource.regionOffset = 0;
            }
            return;
        }
        if (resource.mappingState ==
            BlobResource::MappingState::unmapping) {
            if (!success) {
                resource.mappingState = BlobResource::MappingState::mapped;
                return;
            }
            resource.mappingState = BlobResource::MappingState::unmapped;
            const auto pages = blobMappingPages(
                resource.regionOffset, resource.chargedSize);
            std::fill(pages.begin(), pages.end(), protocol::invalidResourceId);
            resource.regionOffset = 0;
            if (resource.retireAfterAction) {
                const auto resourceId = iterator->first;
                UML_GPU_RENDERER.unrefResource(resourceId);
                UML_GPU_LEDGER.resourceReleased(resourceId);
                blobResources_.erase(iterator);
            }
            return;
        }
        return;
    }
}

std::optional<protocol::GpuResponse> VirtioGpuDevice::queueUnmap(
    std::uint32_t resourceId, BlobResource& resource)
{
    if (nextSharedMemoryActionId_ == 0)
        return protocol::GpuResponse::errorUnspecified;
    const auto actionId = nextSharedMemoryActionId_++;
    try {
        sharedMemoryActions_.push_back(SharedMemoryAction {
            .type = SharedMemoryAction::Type::unmap,
            .actionId = actionId,
            .resourceId = resourceId,
            .regionId = protocol::hostVisibleSharedMemoryRegionId,
            .regionOffset = resource.regionOffset,
            .length = resource.chargedSize,
        });
    } catch (const std::bad_alloc&) {
        return protocol::GpuResponse::errorOutOfMemory;
    }
    resource.mappingState = BlobResource::MappingState::unmapping;
    resource.pendingActionId = actionId;
    return std::nullopt;
}

void VirtioGpuDevice::prepareReset() noexcept
{
    try {
        std::size_t mappedCount = 0;
        for (const auto& entry : blobResources_) {
            if (entry.second.mappingState ==
                BlobResource::MappingState::mapped) {
                ++mappedCount;
            }
        }
        sharedMemoryActions_.reserve(
            sharedMemoryActions_.size() + mappedCount);
        for (auto& [resourceId, resource] : blobResources_) {
            if (resource.mappingState != BlobResource::MappingState::mapped)
                continue;
            if (queueUnmap(resourceId, resource))
                return;
        }
    } catch (...) {
    }
}

} // namespace uml::gpu

#undef UML_GPU_RENDERER
#undef UML_GPU_DISPLAY
