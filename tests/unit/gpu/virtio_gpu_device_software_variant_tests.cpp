// SPDX-License-Identifier: GPL-2.0-or-later

/* The device as the iOS Simulator builds it, on a CPU renderer whose Vulkan
 * driver is lavapipe. It offers the Venus capset like every product. A Venus
 * blob has no Metal texture there, so the device accepts it as a scanout and
 * each flush copies from the blob's host mapping, which the device holds from
 * the first flush until the scanout ends. */

#include "protocol.hpp"
#include "require.hpp"
#include "virtio_gpu_device.hpp"
#include "virtio_gpu_device_testing.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <source_location>
#include <span>
#include <string_view>
#include <sys/mman.h>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace uml::gpu::testing {
namespace {

using ::uml::testing::fail;
using ::uml::testing::require;
using protocol::GpuCommand;

constexpr std::uint32_t side = 8;
constexpr std::uint32_t stride = side * protocol::gpuBytesPerPixel;
constexpr std::array<std::uint8_t, 4> venusCapsetBytes {0x4c, 0x56, 0x50, 0x31};

/* A renderer that keeps blobs as host memory and has no Metal texture for
 * any of them, and a display that keeps what it was given. */
class SoftwareRenderer final : public VirtioGpuDeviceDependencies {
public:
    enum class Kind { map, unmap, unref };
    struct Event {
        Kind kind;
        std::uint32_t resourceId;
        friend bool operator==(const Event&, const Event&) = default;
    };

    std::vector<Event> events;
    std::unordered_map<std::uint32_t, std::vector<std::uint8_t>> blobs;
    /* The bytes a blob's mapping covers, where they differ from its size. */
    std::unordered_map<std::uint32_t, std::uint64_t> mappingBytes;
    std::array<std::uint8_t, side * stride> framebuffer {};
    int contexts {};
    int blobScanouts {};
    int updates {};
    /* Whether the display asks for the whole of a frame, as a display does
     * that converts colours; and the source rectangle and the destination
     * origin of its last update. */
    bool needsWholeFrame {};
    protocol::GpuRectangle lastUpdate {};
    std::uint32_t lastDestinationX {};
    std::uint32_t lastDestinationY {};
    bool scanoutActive {};

    [[nodiscard]] int count(Kind kind) const
    {
        int found = 0;
        for (const auto& event : events)
            found += event.kind == kind ? 1 : 0;
        return found;
    }

    [[nodiscard]] std::uint32_t width() const noexcept override { return side; }
    [[nodiscard]] std::uint32_t height() const noexcept override { return side; }
    [[nodiscard]] bool guestScanoutChanged(
        std::uint32_t, std::uint32_t) noexcept override
    {
        return true;
    }
    void resetGuestSession() noexcept override {}
    void clear() noexcept override {}
    void setGuestScanoutActive(bool active) noexcept override
    {
        scanoutActive = active;
    }
    void update(
        std::span<const std::uint8_t> source,
        std::uint32_t,
        std::uint32_t,
        std::size_t sourceRowBytes,
        protocol::GpuFormat,
        std::uint32_t sourceX,
        std::uint32_t sourceY,
        std::uint32_t destinationX,
        std::uint32_t destinationY,
        std::uint32_t rectangleWidth,
        std::uint32_t rectangleHeight,
        const FrameDescription&) override
    {
        lastUpdate = {
            .x = sourceX,
            .y = sourceY,
            .width = rectangleWidth,
            .height = rectangleHeight,
        };
        lastDestinationX = destinationX;
        lastDestinationY = destinationY;
        for (std::uint32_t row = 0; row < rectangleHeight; ++row) {
            const auto from =
                static_cast<std::size_t>(sourceY + row) * sourceRowBytes +
                static_cast<std::size_t>(sourceX) * protocol::gpuBytesPerPixel;
            const auto to =
                static_cast<std::size_t>(destinationY + row) * stride +
                static_cast<std::size_t>(destinationX) *
                    protocol::gpuBytesPerPixel;
            const auto bytes = static_cast<std::size_t>(rectangleWidth) *
                protocol::gpuBytesPerPixel;
            require(from + bytes <= source.size() &&
                    to + bytes <= framebuffer.size(),
                "a display update reached outside its source or the display");
            std::memcpy(framebuffer.data() + to, source.data() + from, bytes);
        }
        ++updates;
    }

    [[nodiscard]] VirglRenderer::Capset capset(
        std::uint32_t capsetId) const override
    {
        if (capsetId == protocol::venusCapsetId) {
            return {
                .maximumVersion = 0,
                .data = {venusCapsetBytes.begin(), venusCapsetBytes.end()},
            };
        }
        return {.maximumVersion = 1, .data = {0, 0, 0, 0}};
    }
    [[nodiscard]] int createContext(
        std::uint32_t, std::uint32_t, std::string_view) noexcept override
    {
        ++contexts;
        return 0;
    }
    void destroyContext(std::uint32_t) noexcept override {}
    [[nodiscard]] int submit(
        std::uint32_t, std::span<const std::uint8_t>) noexcept override
    {
        return 0;
    }
    [[nodiscard]] int createResource3d(
        const VirglRenderer::Resource3d&) noexcept override
    {
        return 0;
    }
    [[nodiscard]] int createResourceBlob(
        const VirglRenderer::ResourceBlob& resource) noexcept override
    {
        try {
            blobs[resource.resourceId].assign(
                static_cast<std::size_t>(resource.size), 0);
        } catch (...) {
            return ENOMEM;
        }
        return 0;
    }
    [[nodiscard]] int exportResourceBlob(
        std::uint32_t resourceId,
        std::uint32_t& descriptorType,
        int& descriptor) noexcept override
    {
        const auto blob = blobs.find(resourceId);
        if (blob == blobs.end())
            return ENOENT;
        static std::atomic<unsigned> counter {};
        char name[32];
        std::snprintf(name, sizeof(name), "/umlgpusw-%d.%u",
            static_cast<int>(::getpid()), counter.fetch_add(1));
        descriptor = ::shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (descriptor < 0)
            return errno;
        (void)::shm_unlink(name);
        if (::ftruncate(
                descriptor, static_cast<off_t>(blob->second.size())) != 0) {
            const int saved = errno;
            ::close(descriptor);
            descriptor = -1;
            return saved;
        }
        descriptorType = VirglRenderer::sharedMemoryBlobDescriptor;
        return 0;
    }
    [[nodiscard]] int resourceMapInfo(
        std::uint32_t resourceId, std::uint32_t& mapInfo) noexcept override
    {
        if (!blobs.contains(resourceId))
            return ENOENT;
        mapInfo = protocol::mapCacheCached;
        return 0;
    }
    [[nodiscard]] int mapResource(
        std::uint32_t resourceId,
        void*& mapping,
        std::uint64_t& size) noexcept override
    {
        const auto blob = blobs.find(resourceId);
        if (blob == blobs.end()) {
            mapping = nullptr;
            size = 0;
            return ENOENT;
        }
        mapping = blob->second.data();
        size = blob->second.size();
        if (const auto bytes = mappingBytes.find(resourceId);
            bytes != mappingBytes.end())
            size = bytes->second;
        events.push_back({Kind::map, resourceId});
        return 0;
    }
    void unmapResource(std::uint32_t resourceId) noexcept override
    {
        events.push_back({Kind::unmap, resourceId});
    }
    /* No Metal texture stores a blob of this renderer. */
    [[nodiscard]] int createBlobScanout(std::uint32_t, std::uint32_t,
        std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
        void*& texture) noexcept override
    {
        ++blobScanouts;
        texture = nullptr;
        return ENOTSUP;
    }
    void releaseBlobScanout(void*) noexcept override
    {
        fail("a scanout without a texture released one");
    }
    [[nodiscard]] int transferResource(bool, std::uint32_t, std::uint32_t,
        std::uint32_t, std::uint32_t, std::uint32_t,
        const VirglRenderer::Box&, std::uint64_t) noexcept override
    {
        return 0;
    }
    [[nodiscard]] int transferResourceFromBytes(std::uint32_t, std::uint32_t,
        std::uint32_t, std::uint32_t, std::uint32_t,
        const VirglRenderer::Box&,
        std::span<const std::uint8_t>) noexcept override
    {
        return 0;
    }
    [[nodiscard]] int readResourceRectangle(std::uint32_t,
        std::span<std::uint8_t>, std::uint32_t, std::uint32_t, std::uint32_t,
        std::uint32_t) override
    {
        fail("a Venus scanout was read back as a Virgl resource");
    }
    [[nodiscard]] int resourceMetalTexture(
        std::uint32_t, VirglRenderer::NativeTexture&) noexcept override
    {
        return ENOTSUP;
    }
    [[nodiscard]] PresentOutcome presentMetal(
        const MetalScanout&) noexcept override
    {
        return PresentOutcome::unsupported;
    }
    /* The device asks about the frame it is about to read, and only that
     * answer says whole: a device that asks the plain question is told no. */
    [[nodiscard]] bool needsFullCpuFallback() const noexcept override
    {
        return false;
    }
    [[nodiscard]] bool needsFullCpuFallbackFor(
        const FrameDescription&) const noexcept override
    {
        return needsWholeFrame;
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
    void unrefResource(std::uint32_t resourceId) noexcept override
    {
        events.push_back({Kind::unref, resourceId});
        blobs.erase(resourceId);
    }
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
};

using Event = SoftwareRenderer::Event;
using Kind = SoftwareRenderer::Kind;

bool noGuestReads(std::uint64_t, std::span<std::uint8_t>)
{
    return false;
}

std::span<std::uint8_t> noGuestMappings(std::uint64_t, std::size_t)
{
    return {};
}

template<typename Request>
[[nodiscard]] std::span<const std::uint8_t> requestBytes(
    const Request& request)
{
    return {reinterpret_cast<const std::uint8_t*>(&request), sizeof(request)};
}

template<typename Request>
[[nodiscard]] Request newRequest(GpuCommand command)
{
    Request request {};
    request.header.type = static_cast<std::uint32_t>(command);
    return request;
}

[[nodiscard]] protocol::GpuResponse responseType(
    const std::vector<std::uint8_t>& response)
{
    require(response.size() >= sizeof(protocol::GpuControlHeader));
    protocol::GpuControlHeader header {};
    std::memcpy(&header, response.data(), sizeof(header));
    return static_cast<protocol::GpuResponse>(header.type);
}

void requireResponse(
    VirtioGpuDevice& device,
    std::span<const std::uint8_t> request,
    protocol::GpuResponse expected,
    const std::source_location location = std::source_location::current())
{
    const auto actual = responseType(device.process(request, false));
    if (actual == expected)
        return;
    char message[64];
    std::snprintf(message, sizeof(message), "response 0x%x, expected 0x%x",
        static_cast<unsigned>(actual), static_cast<unsigned>(expected));
    fail(message, location);
}

void requireOk(
    VirtioGpuDevice& device,
    std::span<const std::uint8_t> request,
    const std::source_location location = std::source_location::current())
{
    requireResponse(device, request, protocol::GpuResponse::okNoData, location);
}

constexpr std::uint32_t venusContext = 0x501;

void createVenusContext(VirtioGpuDevice& device)
{
    auto context = newRequest<protocol::GpuContextCreate>(
        GpuCommand::contextCreate);
    context.header.contextId = venusContext;
    context.contextInit = protocol::venusCapsetId;
    requireOk(device, requestBytes(context));
}

/* A Venus blob of one aperture page, which the guest may map. */
void createBlob(
    VirtioGpuDevice& device,
    std::uint32_t resourceId,
    const std::source_location location = std::source_location::current())
{
    auto create = newRequest<protocol::GpuResourceCreateBlob>(
        GpuCommand::resourceCreateBlob);
    create.header.contextId = venusContext;
    create.resourceId = resourceId;
    create.memory = protocol::blobMemoryHost3d;
    create.flags = protocol::blobFlagMappable | protocol::blobFlagShareable |
        protocol::blobFlagCrossDevice;
    create.blobId = resourceId;
    create.size = protocol::hostVisibleSharedMemoryAlignment;
    requireOk(device, requestBytes(create), location);
}

/* A scanout of `rectangle` in a resource of the given size, whose rows are
 * packed. */
[[nodiscard]] protocol::GpuSetScanoutBlob scanoutIn(
    std::uint32_t resourceId,
    std::uint32_t resourceWidth,
    std::uint32_t resourceHeight,
    const protocol::GpuRectangle& rectangle)
{
    auto scanout = newRequest<protocol::GpuSetScanoutBlob>(
        GpuCommand::setScanoutBlob);
    scanout.rectangle = rectangle;
    scanout.scanoutId = protocol::primaryScanoutId;
    scanout.resourceId = resourceId;
    scanout.width = resourceWidth;
    scanout.height = resourceHeight;
    scanout.format = static_cast<std::uint32_t>(
        protocol::GpuFormat::b8g8r8a8Unorm);
    scanout.strides[0] = resourceWidth * protocol::gpuBytesPerPixel;
    return scanout;
}

[[nodiscard]] protocol::GpuSetScanoutBlob scanoutOf(std::uint32_t resourceId)
{
    return scanoutIn(resourceId, side, side,
        {.width = side, .height = side});
}

[[nodiscard]] protocol::GpuResourceFlush flushOf(std::uint32_t resourceId)
{
    auto flush = newRequest<protocol::GpuResourceFlush>(
        GpuCommand::resourceFlush);
    flush.rectangle = {.width = side, .height = side};
    flush.resourceId = resourceId;
    return flush;
}

/* A device with a Venus context and the blob `resourceId` as its scanout. */
void scanOut(
    VirtioGpuDevice& device,
    SoftwareRenderer& renderer,
    std::uint32_t resourceId)
{
    createVenusContext(device);
    createBlob(device, resourceId);
    requireOk(device, requestBytes(scanoutOf(resourceId)));
    require(renderer.scanoutActive, "the scanout left the display off");
}

void theVenusCapsetIsOfferedAndServed()
{
    SoftwareRenderer renderer;
    VirtioGpuDevice device {renderer, noGuestReads, noGuestMappings};
    require(device.config().capsetCount == protocol::venusCapsetIndex + 1U,
        "the software device does not count the Venus capset");

    auto capsetInfo = newRequest<protocol::GpuGetCapsetInfo>(
        GpuCommand::getCapsetInfo);
    capsetInfo.capsetIndex = protocol::venusCapsetIndex;
    const auto infoReply = device.process(requestBytes(capsetInfo), false);
    require(responseType(infoReply) == protocol::GpuResponse::okCapsetInfo);
    protocol::GpuCapsetInfo information {};
    require(infoReply.size() >= sizeof(information));
    std::memcpy(&information, infoReply.data(), sizeof(information));
    require(information.capsetId == protocol::venusCapsetId,
        "the Venus index names no Venus capset");
    require(information.maximumSize == venusCapsetBytes.size());

    auto capset = newRequest<protocol::GpuGetCapset>(GpuCommand::getCapset);
    capset.capsetId = protocol::venusCapsetId;
    capset.version = 0;
    const auto capsetReply = device.process(requestBytes(capset), false);
    require(responseType(capsetReply) == protocol::GpuResponse::okCapset);
    require(capsetReply.size() ==
            sizeof(protocol::GpuControlHeader) + venusCapsetBytes.size() &&
        std::memcmp(
            capsetReply.data() + sizeof(protocol::GpuControlHeader),
            venusCapsetBytes.data(), venusCapsetBytes.size()) == 0,
        "the Venus capset is not the renderer's");

    createVenusContext(device);
    require(renderer.contexts == 1, "the renderer saw no Venus context");
    require(device.isVenusContext(venusContext));
}

void aVenusBlobScanoutIsCopiedFromItsMapping()
{
    SoftwareRenderer renderer;
    VirtioGpuDevice device {renderer, noGuestReads, noGuestMappings};
    constexpr std::uint32_t blob = 0x511;
    scanOut(device, renderer, blob);
    require(renderer.blobScanouts == 1);
    /* Nothing is mapped until a flush needs it. */
    require(renderer.events.empty());

    auto& pixels = renderer.blobs.at(blob);
    for (std::size_t at = 0; at < side * stride; ++at)
        pixels[at] = static_cast<std::uint8_t>(at * 7U + 3U);
    const auto flush = flushOf(blob);
    requireOk(device, requestBytes(flush));
    require(renderer.updates == 1, "the flush copied nothing");
    require(renderer.events == std::vector<Event> {{Kind::map, blob}});
    require(std::memcmp(renderer.framebuffer.data(), pixels.data(),
                renderer.framebuffer.size()) == 0,
        "the display does not hold the blob's pixels");

    /* The mapping lasts for the scanout: a second flush copies again and
     * maps nothing. */
    pixels[5] ^= 0xffU;
    requireOk(device, requestBytes(flush));
    require(renderer.updates == 2);
    require(renderer.count(Kind::map) == 1,
        "a repeat flush mapped the blob again");
    require(renderer.framebuffer[5] == pixels[5]);
}

/* The part of a frame a flush leaves alone is in the colour class of the
 * frame before it, so a display that converts colours is given the whole
 * frame (the scanout's rectangle, not the resource), as for a 2-D resource;
 * any other display is given the damage. The scanout's rectangle lies in a
 * larger resource, at the origin the case names, so a copy reads the
 * resource's own coordinates and writes the display's. */
void aMappedBlobFlushIsWholeWhereTheDisplayNeedsIt()
{
    struct Origin {
        std::uint32_t x;
        std::uint32_t y;
    };
    for (const Origin origin : {Origin {0, 0}, Origin {1, 2}}) {
        for (const bool wholeFrame : {false, true}) {
            SoftwareRenderer renderer;
            renderer.needsWholeFrame = wholeFrame;
            VirtioGpuDevice device {renderer, noGuestReads, noGuestMappings};
            constexpr std::uint32_t blob = 0x515;
            const std::uint32_t resourceWidth = side + origin.x + 1;
            const std::uint32_t resourceHeight = side + origin.y + 1;
            const std::size_t resourceStride =
                std::size_t {resourceWidth} * protocol::gpuBytesPerPixel;
            createVenusContext(device);
            createBlob(device, blob);
            requireOk(device, requestBytes(scanoutIn(blob, resourceWidth,
                resourceHeight,
                {.x = origin.x, .y = origin.y, .width = side,
                    .height = side})));
            auto& pixels = renderer.blobs.at(blob);
            for (std::size_t at = 0; at < resourceStride * resourceHeight;
                 ++at)
                pixels[at] = static_cast<std::uint8_t>(at * 5U + 1U);
            auto flush = flushOf(blob);
            flush.rectangle = {
                .x = origin.x + 2, .y = origin.y + 3, .width = 3, .height = 2};
            requireOk(device, requestBytes(flush));
            require(renderer.updates == 1, "the flush copied nothing");

            const protocol::GpuRectangle wanted = wholeFrame
                ? protocol::GpuRectangle {.x = origin.x, .y = origin.y,
                      .width = side, .height = side}
                : flush.rectangle;
            const auto& copied = renderer.lastUpdate;
            require(copied.x == wanted.x && copied.y == wanted.y &&
                    copied.width == wanted.width &&
                    copied.height == wanted.height,
                wholeFrame ? "a mapped blob's flush was not the whole frame"
                           : "a mapped blob's flush was not the damage");
            require(renderer.lastDestinationX == wanted.x - origin.x &&
                    renderer.lastDestinationY == wanted.y - origin.y,
                "a mapped blob's flush did not land at the display's origin");
            for (std::uint32_t row = 0; row < wanted.height; ++row) {
                const auto from = (wanted.y + row) * resourceStride +
                    std::size_t {wanted.x} * protocol::gpuBytesPerPixel;
                const auto to = (wanted.y - origin.y + row) * stride +
                    std::size_t {wanted.x - origin.x} *
                        protocol::gpuBytesPerPixel;
                require(std::memcmp(renderer.framebuffer.data() + to,
                            pixels.data() + from,
                            std::size_t {wanted.width} *
                                protocol::gpuBytesPerPixel) == 0,
                    "the display does not hold the copied rectangle");
            }
        }
    }
}

void releasingTheScannedOutBlobUnmapsItFirst()
{
    SoftwareRenderer renderer;
    VirtioGpuDevice device {renderer, noGuestReads, noGuestMappings};
    constexpr std::uint32_t blob = 0x521;
    scanOut(device, renderer, blob);
    const auto flush = flushOf(blob);
    requireOk(device, requestBytes(flush));

    auto unref = newRequest<protocol::GpuResourceReference>(
        GpuCommand::resourceUnref);
    unref.resourceId = blob;
    requireOk(device, requestBytes(unref));
    require(renderer.events == std::vector<Event> {
                {Kind::map, blob}, {Kind::unmap, blob}, {Kind::unref, blob}},
        "the blob was not unmapped before it was released");
    require(!renderer.scanoutActive, "the display stayed on without a scanout");

    const int updates = renderer.updates;
    require(responseType(device.process(requestBytes(flush), false)) !=
        protocol::GpuResponse::okNoData);
    require(renderer.updates == updates, "a released blob was copied");
    require(renderer.count(Kind::map) == 1);
}

void aScanoutPastItsMappingIsNotCopied()
{
    SoftwareRenderer renderer;
    VirtioGpuDevice device {renderer, noGuestReads, noGuestMappings};
    constexpr std::uint32_t blob = 0x531;
    scanOut(device, renderer, blob);
    /* The mapping ends inside the last row. */
    renderer.mappingBytes[blob] = side * stride - 1U;
    require(responseType(device.process(
                requestBytes(flushOf(blob)), false)) ==
            protocol::GpuResponse::errorUnspecified,
        "a flush past the mapping was accepted");
    require(renderer.updates == 0, "bytes past the mapping were copied");
    /* The device kept no mapping it cannot use. */
    require(renderer.events == std::vector<Event> {
                {Kind::map, blob}, {Kind::unmap, blob}});

    /* So does one whose offset leaves too little. */
    auto offset = scanoutOf(blob);
    offset.offsets[0] = stride;
    requireOk(device, requestBytes(offset));
    renderer.mappingBytes[blob] = side * stride;
    require(responseType(device.process(
                requestBytes(flushOf(blob)), false)) ==
        protocol::GpuResponse::errorUnspecified);
    require(renderer.updates == 0);
}

void theGuestsOwnMappingIsIndependentOfTheScanouts()
{
    SoftwareRenderer renderer;
    VirtioGpuDevice device {renderer, noGuestReads, noGuestMappings};
    constexpr std::uint32_t blob = 0x541;
    scanOut(device, renderer, blob);
    const auto flush = flushOf(blob);
    requireOk(device, requestBytes(flush));

    const auto completeAction =
        [&](VirtioGpuDevice::SharedMemoryAction::Type type) {
            const auto action = device.takeSharedMemoryAction();
            require(action.has_value() && action->type == type &&
                    action->resourceId == blob,
                "the device queued no such shared-memory action");
            device.completeSharedMemoryAction(action->actionId, true);
        };
    auto map = newRequest<protocol::GpuResourceMapBlob>(
        GpuCommand::resourceMapBlob);
    map.resourceId = blob;
    requireResponse(device, requestBytes(map),
        protocol::GpuResponse::okMapInfo);
    completeAction(VirtioGpuDevice::SharedMemoryAction::Type::map);
    auto unmap = newRequest<protocol::GpuResourceUnmapBlob>(
        GpuCommand::resourceUnmapBlob);
    unmap.resourceId = blob;
    requireOk(device, requestBytes(unmap));
    completeAction(VirtioGpuDevice::SharedMemoryAction::Type::unmap);

    /* The guest unmapped its window of the aperture; the scanout's mapping
     * is the device's own and still serves the next flush. */
    renderer.blobs.at(blob)[9] = 0x5a;
    requireOk(device, requestBytes(flush));
    require(renderer.updates == 2);
    require(renderer.framebuffer[9] == 0x5a);
    require(renderer.events == std::vector<Event> {{Kind::map, blob}},
        "the guest's unmap touched the scanout's mapping");
}

void aNewScanoutReleasesTheMappingOfTheLast()
{
    SoftwareRenderer renderer;
    VirtioGpuDevice device {renderer, noGuestReads, noGuestMappings};
    constexpr std::uint32_t first = 0x551;
    constexpr std::uint32_t second = 0x552;
    scanOut(device, renderer, first);
    createBlob(device, second);
    requireOk(device, requestBytes(flushOf(first)));

    requireOk(device, requestBytes(scanoutOf(second)));
    require(renderer.events == std::vector<Event> {
                {Kind::map, first}, {Kind::unmap, first}},
        "the first scanout's mapping outlived it");
    renderer.blobs.at(second)[0] = 0x33;
    requireOk(device, requestBytes(flushOf(second)));
    require(renderer.events.back() == Event {Kind::map, second});
    require(renderer.framebuffer[0] == 0x33);

    /* SET_SCANOUT with no resource ends the scanout and its mapping. */
    auto none = newRequest<protocol::GpuSetScanout>(GpuCommand::setScanout);
    none.scanoutId = protocol::primaryScanoutId;
    none.resourceId = protocol::invalidResourceId;
    requireOk(device, requestBytes(none));
    require(renderer.events.back() == Event {Kind::unmap, second});
    require(renderer.count(Kind::unmap) == 2);
    require(!renderer.scanoutActive);
}

void aResetUnmapsTheScanoutBeforeItDestroysResources()
{
    SoftwareRenderer renderer;
    VirtioGpuDevice device {renderer, noGuestReads, noGuestMappings};
    constexpr std::uint32_t blob = 0x561;
    scanOut(device, renderer, blob);
    requireOk(device, requestBytes(flushOf(blob)));

    device.reset();
    require(renderer.events == std::vector<Event> {
                {Kind::map, blob}, {Kind::unmap, blob}, {Kind::unref, blob}},
        "a reset destroyed the blob under its scanout mapping");
    require(!renderer.scanoutActive);
}

} // namespace
} // namespace uml::gpu::testing

int main()
{
    using namespace uml::gpu::testing;
    theVenusCapsetIsOfferedAndServed();
    aVenusBlobScanoutIsCopiedFromItsMapping();
    aMappedBlobFlushIsWholeWhereTheDisplayNeedsIt();
    releasingTheScannedOutBlobUnmapsItFirst();
    aScanoutPastItsMappingIsNotCopied();
    theGuestsOwnMappingIsIndependentOfTheScanouts();
    aNewScanoutReleasesTheMappingOfTheLast();
    aResetUnmapsTheScanoutBeforeItDestroysResources();
    return 0;
}
