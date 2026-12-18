// SPDX-License-Identifier: GPL-2.0-or-later

// What a guest sees of the host's memory types. KosmicKrisp on a GPU with
// hardware ray tracing has two memory types: a device-only one, in the
// placement heap an acceleration structure needs and no CPU can map, and the
// unified one it has always had. Any other host has the unified type alone.
// The renderer gives the guest a device-local type that the host can copy
// images to and from, and a host-visible type it imports anonymous guest
// memory into, and keeps the host's own device-only type in front of them:
//
//  - with one host type, the guest sees two: a device-local type and a
//    host-visible one;
//  - with a device-only type in front of the unified one, the guest sees three:
//    the device-only type, a device-local type, and the host-visible type.
//
// The memory type bits of a resource follow the same mapping: an optimal
// image that the host copies to and from, which is bound to memory the host
// can read with the CPU, never names the device-only type or the host-visible
// one; a buffer and a linear image may use any type of the layout the host has.
//
// The test reads the layout as a guest does, through the memory properties and
// the memory requirements the renderer answers, and runs against the real host
// Vulkan driver in-process. With MESA_KK_EXPERIMENTAL=ray_tracing in the
// environment, or with UML_TEST_RAY_TRACING_ALLOWED=1, which makes the test
// say what a host that allows ray tracing says, it expects the three-type
// layout, and is skipped (status 77) on a host without hardware ray tracing,
// which keeps the unified type alone. With neither it expects the unified type
// alone on every host.

#include "require.hpp"
#include "venus_row_runner.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <vector>

namespace {

using uml::testing::require;
using namespace uml::gpu::testing::venus;

// The object ids the guest assigns.
enum Id : std::uint64_t {
    instanceId = 1, physDevId = 2, deviceId = 3,
    imageId = 10, bufferId = 20,
};
constexpr std::uint32_t extent = 16;
constexpr VkMemoryPropertyFlags hostVisible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
    | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;

// Whether the host is asked for hardware ray tracing, by its environment or
// by the host's own word (the row runner states it before the renderer starts),
// which gives it a device-only memory type where the GPU has it.
bool rayTracingAsked()
{
    const char* allowed = std::getenv("UML_TEST_RAY_TRACING_ALLOWED");
    if (allowed != nullptr && std::strcmp(allowed, "1") == 0)
        return true;
    const char* experimental = std::getenv("MESA_KK_EXPERIMENTAL");
    return experimental != nullptr && std::strstr(experimental, "ray_tracing") != nullptr;
}

struct MemoryProperties {
    std::uint32_t typeCount = 0;
    VkMemoryPropertyFlags flags[VK_MAX_MEMORY_TYPES] {};
    std::uint32_t heap[VK_MAX_MEMORY_TYPES] {};
    std::uint32_t heapCount = 0;
};

// What vkGetPhysicalDeviceMemoryProperties answers: the command, the pointer,
// the type count, the size of the type array and its types, the heap count,
// the size of the heap array and its heaps.
MemoryProperties readMemoryProperties(Session& session)
{
    Stream s;
    s.command(getPhysicalDeviceMemoryProperties, true);
    s.u64(physDevId);
    s.ptr(true);
    s.arraySize(VK_MAX_MEMORY_TYPES);
    s.arraySize(VK_MAX_MEMORY_HEAPS);
    const Answer answer = session.ask(s);
    require(answer.submitted && answer.command == getPhysicalDeviceMemoryProperties,
        "the memory properties were not answered");

    const std::uint8_t* reply = session.replyData();
    MemoryProperties properties;
    std::memcpy(&properties.typeCount, reply + 12, 4);
    require(properties.typeCount > 0 && properties.typeCount <= VK_MAX_MEMORY_TYPES,
        "the memory type count is outside the limit");
    for (std::uint32_t i = 0; i < properties.typeCount; ++i) {
        std::memcpy(&properties.flags[i], reply + 24 + 8 * i, 4);
        std::memcpy(&properties.heap[i], reply + 28 + 8 * i, 4);
    }
    std::memcpy(&properties.heapCount, reply + 24 + 8 * VK_MAX_MEMORY_TYPES, 4);
    require(properties.heapCount > 0 && properties.heapCount <= VK_MAX_MEMORY_HEAPS,
        "the memory heap count is outside the limit");
    return properties;
}

void encodeBuffer(Stream& s, std::uint64_t id, VkBufferUsageFlags usage)
{
    s.command(createBuffer);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO); s.u64(0);
    s.u32(0); s.u64(4096);
    s.u32(usage);
    s.u32(VK_SHARING_MODE_EXCLUSIVE); s.u32(0); s.arraySize(0);
    s.ptr(false);
    s.ptr(true); s.u64(id);
}

void encodeImage(Stream& s, std::uint64_t id, VkImageUsageFlags usage, VkImageTiling tiling)
{
    s.command(createImage);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO); s.u64(0);
    s.u32(0);
    s.u32(VK_IMAGE_TYPE_2D); s.u32(VK_FORMAT_R8G8B8A8_UNORM);
    s.u32(extent); s.u32(extent); s.u32(1);
    s.u32(1); s.u32(1);
    s.u32(VK_SAMPLE_COUNT_1_BIT); s.u32(tiling);
    s.u32(usage);
    s.u32(VK_SHARING_MODE_EXCLUSIVE); s.u32(0); s.arraySize(0);
    s.u32(VK_IMAGE_LAYOUT_UNDEFINED);
    s.ptr(false);
    s.ptr(true); s.u64(id);
}

// The memory type bits that the requirements of an object answer: after the
// command and the pointer come the size and the alignment.
std::uint32_t memoryTypeBitsOf(Session& session, Cmd command, std::uint64_t object)
{
    Stream s;
    s.command(command, true);
    s.u64(deviceId); s.u64(object); s.ptr(true);
    const Answer answer = session.ask(s);
    require(answer.submitted && answer.command == static_cast<std::int32_t>(command),
        "the memory requirements were not answered");
    std::uint32_t bits = 0;
    std::memcpy(&bits, session.replyData() + 28, 4);
    return bits;
}

// The layout the host gives: the unified type behind the guest's two, or
// behind the device-only type's three.
struct Layout {
    MemoryProperties properties;
    std::uint32_t deviceOnly = ~0u;    // the device-only type, when the host has one
    std::uint32_t deviceLocal = 0;     // the device-local type that is not host-visible
    std::uint32_t visible = 0;         // the host-visible type
};

Layout requireLayout(Session& session)
{
    Layout layout;
    layout.properties = readMemoryProperties(session);
    const MemoryProperties& p = layout.properties;
    if (rayTracingAsked() && p.typeCount == 2) {
        std::fprintf(stderr, "the host has no hardware ray tracing; skipping\n");
        std::exit(77);
    }

    if (rayTracingAsked()) {
        require(p.typeCount == 3, "a host with a device-only type does not show the guest three types");
        require(p.flags[0] == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            "the device-only type is not device-local alone");
        layout.deviceOnly = 0;
        layout.deviceLocal = 1;
        layout.visible = 2;
    } else {
        require(p.typeCount == 2, "a host with one type does not show the guest two");
        layout.deviceLocal = 0;
        layout.visible = 1;
    }
    require(p.flags[layout.deviceLocal] == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        "the device-local type is not device-local alone");
    require((p.flags[layout.visible] & (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | hostVisible))
            == (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | hostVisible),
        "the host-visible type is not device-local, coherent and cached");
    for (std::uint32_t i = 0; i < p.typeCount; ++i)
        require(p.heap[i] < p.heapCount, "a memory type names a heap that is not there");
    require(layout.deviceOnly == ~0u || p.heap[layout.deviceOnly] == p.heap[layout.deviceLocal],
        "the device-only and device-local types are not in one heap");
    return layout;
}

DeviceExtras hostCopyDevice()
{
    DeviceExtras extras;
    extras.extensions = {VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME};
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES};
    return extras;
}

std::function<void(Stream&)> setupOf(const DeviceExtras& extras)
{
    return [extras](Stream& s) {
        encodeInstanceAndDevice(s, VK_API_VERSION_1_3, instanceId, physDevId, deviceId, extras);
    };
}

const std::vector<Row>& rows()
{
    static const std::vector<Row> all = {
        {"layout-of-the-guest-types", [](Session& session) {
            requireLayout(session);
        }, false, setupOf({})},

        // The image a host copy reads and writes lives in memory the host can
        // reach with the CPU, so it names the device-local type and neither the
        // device-only type nor the host-visible one, which an optimal image does
        // not use.
        {"host-copy-image-uses-the-device-local-type", [](Session& session) {
            const Layout layout = requireLayout(session);
            Stream s;
            encodeImage(s, imageId,
                VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_HOST_TRANSFER_BIT,
                VK_IMAGE_TILING_OPTIMAL);
            require(session.send(s), "the image was refused");
            const std::uint32_t bits = memoryTypeBitsOf(session, getImageMemoryRequirements, imageId);
            require(bits == (1u << layout.deviceLocal),
                "a host copy image does not name the device-local type alone");
        }, false, setupOf(hostCopyDevice())},

        // A buffer is placed in any type the host has, and the guest may map
        // the host-visible one; an acceleration structure is placed in the
        // device-only one.
        {"buffer-uses-every-type", [](Session& session) {
            const Layout layout = requireLayout(session);
            Stream s;
            encodeBuffer(s, bufferId, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            require(session.send(s), "the buffer was refused");
            const std::uint32_t bits = memoryTypeBitsOf(session, getBufferMemoryRequirements, bufferId);
            require(bits == (1u << layout.properties.typeCount) - 1,
                "a buffer does not name every type");
        }, false, setupOf({})},

        // An optimal image that no host copy touches is placed in any
        // device-local type, and in none that the guest maps.
        {"optimal-image-avoids-the-host-visible-type", [](Session& session) {
            const Layout layout = requireLayout(session);
            Stream s;
            encodeImage(s, imageId, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                VK_IMAGE_TILING_OPTIMAL);
            require(session.send(s), "the image was refused");
            const std::uint32_t bits = memoryTypeBitsOf(session, getImageMemoryRequirements, imageId);
            require(bits != 0 && (bits & (1u << layout.visible)) == 0,
                "an optimal image names the host-visible type");
            require((bits & (1u << layout.deviceLocal)) != 0,
                "an optimal image does not name the device-local type");
        }, false, setupOf({})},

        // A linear image is the one the guest maps, so it names the
        // host-visible type, and is placed where the guest can map it.
        {"linear-image-may-use-the-host-visible-type", [](Session& session) {
            const Layout layout = requireLayout(session);
            Stream s;
            encodeImage(s, imageId, VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_TILING_LINEAR);
            require(session.send(s), "the image was refused");
            const std::uint32_t bits = memoryTypeBitsOf(session, getImageMemoryRequirements, imageId);
            require((bits & (1u << layout.visible)) != 0,
                "a linear image does not name the host-visible type");
        }, false, setupOf({})},
    };
    return all;
}

} // namespace

int main(int argc, char** argv)
{
    const row_runner::Suite suite {rows(), setupOf({}), "memory type"};
    return row_runner::main(argc, argv, suite);
}
