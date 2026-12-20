// SPDX-License-Identifier: GPL-2.0-or-later

// A guest drives the Venus renderer, which in the product runs in the app's own
// process over the host's Vulkan driver, and a guest may write its commands by
// hand. A conforming application never gives the driver a value that the
// specification's valid-usage statements rule out; a hand-made command may. The
// renderer therefore refuses a command that breaks one of those statements: the
// context ends, the renderer logs the command and the statement once, and the
// driver never sees the value. This test checks one statement of the
// specification per row, the statements that the checks of vkr_validate.c name:
//
//  - a hand-made command that breaks the statement ends the context, and the
//    renderer logs "<command> refused: <statement>", once;
//  - a context of its own, which the test makes next, is still served;
//  - the nearest valid call, which the row sends first, is served, so a check
//    never refuses what the specification allows. A limit is the device's own,
//    which the row reads from the device's properties as a guest does, and the
//    controls sit at the limit.
//
// The creation commands are the pipeline layout, the descriptor set layout and
// its support query, the descriptor pool and the allocation of descriptor sets,
// the graphics, compute and ray tracing pipelines (vertex input, viewport
// counts, rendering and colour write counts, attachment locations and input
// indices, and specialization data), the render pass (both versions), the
// framebuffer, and the image view. The recording commands are the begin of a
// secondary command buffer, the viewport and scissor, the vertex buffer binds
// and their strides, the descriptor set binds and pushes, the push constants,
// the colour write enables, the vertex input, dynamic rendering, the clear of
// attachments, the attachment locations and input indices, and the sample
// locations of a render pass begin. A structure that a chain names twice is
// refused, which a row of each chain shows.
//
// A state a command ignores is not checked, and a row of each such case is
// served whatever the state holds: the vertex input state of a pipeline that
// sets it dynamically, of a library made without it, and of a pipeline that
// takes it from libraries; the inheritance info of a command buffer that is
// primary, does not continue a render pass, or names one; a list of mutable
// descriptor types of a pool size that is not mutable.
//
// Every row only records and creates: nothing is submitted to the queue, so a
// row never runs on the GPU. The test drives the real vkr renderer in-process
// against the real host Vulkan driver, with hand-encoded Venus command streams,
// and runs each row in a child process under Guard Malloc, as
// venus_row_runner.hpp describes. A row that needs a device only some hosts
// offer is added when the environment asks for it.

#include "require.hpp"
#include "venus_ring.hpp"
#include "venus_row_runner.hpp"
#include "venus_validation_objects.hpp"
#include "venus_validation_wire.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using uml::testing::require;
using namespace uml::gpu::testing::venus;

// ---------------------------------------------------------------- limits

// The limits the renderer's checks compare with, as the guest reads them: from
// the reply to vkGetPhysicalDeviceProperties.
struct Limits {
    std::uint32_t maxBoundDescriptorSets = 0;
    std::uint32_t maxPushConstantsSize = 0;
    std::uint32_t maxPerStageDescriptorInputAttachments = 0;
    std::uint32_t maxVertexInputAttributes = 0;
    std::uint32_t maxVertexInputBindings = 0;
    std::uint32_t maxVertexInputAttributeOffset = 0;
    std::uint32_t maxVertexInputBindingStride = 0;
    std::uint32_t maxViewports = 0;
    std::uint32_t maxImageArrayLayers = 0;
    std::uint32_t maxFramebufferLayers = 0;
    std::uint32_t maxColorAttachments = 0;
    // What the descriptor checks compare with, as the device states it.  The
    // dynamic descriptors of a set are bounded by VkPhysicalDeviceLimits and, where
    // the device states them, by the update-after-bind and the maintenance7
    // limits: the check holds a pipeline layout to the widest of them, so a
    // count at the first is always valid and one past the widest never is.
    std::uint32_t maxDescriptorSetUniformBuffersDynamic = 0;
    std::uint32_t maxDescriptorSetStorageBuffersDynamic = 0;
    std::uint32_t widestDynamicUniform = 0;
    std::uint32_t widestDynamicStorage = 0;
    // The widest total of dynamic buffers of both kinds, 0 where the device
    // states none.
    std::uint32_t widestDynamicTotal = 0;
    // 0 where the device has no push descriptors.
    std::uint32_t maxPushDescriptors = 0;
};

// Where the reply to vkGetPhysicalDeviceProperties holds each limit, from its
// first byte: the generated encoder lays them out, and the sanity check below
// finds a layout that has changed.
constexpr std::size_t maxImageArrayLayersAt = 336;
constexpr std::size_t maxPushConstantsSizeAt = 352;
constexpr std::size_t maxBoundDescriptorSetsAt = 380;
constexpr std::size_t maxPerStageDescriptorInputAttachmentsAt = 404;
constexpr std::size_t maxDescriptorSetUniformBuffersDynamicAt = 420;
constexpr std::size_t maxDescriptorSetStorageBuffersDynamicAt = 428;
constexpr std::size_t maxVertexInputAttributesAt = 444;
constexpr std::size_t maxVertexInputBindingsAt = 448;
constexpr std::size_t maxVertexInputAttributeOffsetAt = 452;
constexpr std::size_t maxVertexInputBindingStrideAt = 456;
constexpr std::size_t maxViewportsAt = 608;
constexpr std::size_t maxFramebufferLayersAt = 716;
constexpr std::size_t maxColorAttachmentsAt = 736;

// A limit the specification gives a minimum for and that a row adds one to.
void requireLimit(std::uint32_t value, std::uint32_t minimum, const char* name)
{
    if (value >= minimum && value < 0x7fffffffU)
        return;
    std::fprintf(stderr, "  limit %s is %u, the specification's minimum is %u\n", name, value, minimum);
    uml::testing::fail("a limit the properties reply holds is not one a device has");
}

// The limits of the descriptor checks that VkPhysicalDeviceLimits does not hold,
// from the reply to vkGetPhysicalDeviceProperties2 for the chain of the three
// structures that state them.  The reply names the chain first, in the order
// of the request and with the last structure's fields first (each structure's
// pointer and type, then, once the chain ends, the fields from the last to the
// first), so the fields follow the type of the last structure.
void learnDescriptorLimits(Session& session, Limits& limits)
{
    constexpr std::uint32_t chain[] = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES,
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES,
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_7_PROPERTIES_KHR};
    Stream s;
    s.command(getPhysicalDeviceProperties2, true);
    s.u64(physDevId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
    for (const std::uint32_t type : chain) {
        s.ptr(true);
        s.u32(type);
    }
    s.ptr(false);                               // the end of the chain
    const Answer answer = session.ask(s);
    require(answer.submitted && answer.command == static_cast<std::int32_t>(getPhysicalDeviceProperties2),
        "the properties of the physical device were not answered with the descriptor limits");
    const std::uint8_t* reply = session.replyData();
    const auto at = [reply](std::size_t offset) {
        std::uint32_t value = 0;
        std::memcpy(&value, reply + offset, sizeof(value));
        return value;
    };
    // The first type of the chain, then the others each a pointer (eight bytes)
    // and a type later.
    std::size_t first = 0;
    for (; first + 4 <= replyBytesKept / 2; first += 4) {
        if (at(first) == chain[0])
            break;
    }
    require(first + 4 <= replyBytesKept / 2 && at(first + 12) == chain[1] && at(first + 24) == chain[2],
        "the reply to the properties with descriptor limits is not laid out as its encoder lays it out");
    constexpr std::size_t maintenance7Words = 8, indexingWords = 23;
    const std::size_t maintenance7 = first + 24 + 4 + 8;
    const std::size_t indexing = maintenance7 + maintenance7Words * 4;
    const std::size_t push = indexing + indexingWords * 4;
    require(push + 4 < replyBytesKept, "the descriptor limits are past the part of the reply that is kept");

    limits.maxPushDescriptors = at(push);
    const std::uint32_t uabUniform = at(indexing + 17 * 4), uabStorage = at(indexing + 19 * 4);
    const std::uint32_t totalUniform = at(maintenance7 + 2 * 4), totalStorage = at(maintenance7 + 3 * 4);
    const std::uint32_t total = at(maintenance7 + 4 * 4);
    const std::uint32_t uabTotalUniform = at(maintenance7 + 5 * 4), uabTotalStorage = at(maintenance7 + 6 * 4);
    const std::uint32_t uabTotal = at(maintenance7 + 7 * 4);
    limits.widestDynamicUniform = std::max({limits.maxDescriptorSetUniformBuffersDynamic, uabUniform,
        totalUniform, uabTotalUniform});
    limits.widestDynamicStorage = std::max({limits.maxDescriptorSetStorageBuffersDynamic, uabStorage,
        totalStorage, uabTotalStorage});
    limits.widestDynamicTotal = std::max(total, uabTotal);
    requireLimit(limits.widestDynamicUniform, 8, "the widest dynamic uniform buffers");
    requireLimit(limits.widestDynamicStorage, 4, "the widest dynamic storage buffers");
    require(limits.maxPushDescriptors < 0x7fffffffU && limits.widestDynamicTotal < 0x7fffffffU,
        "a limit the properties reply holds is not one a device has");
}

Limits learnLimits(Session& session)
{
    Stream s;
    s.command(getPhysicalDeviceProperties, true);
    s.u64(physDevId);
    s.ptr(true);
    const Answer answer = session.ask(s);
    require(answer.submitted && answer.command == static_cast<std::int32_t>(getPhysicalDeviceProperties),
        "the properties of the physical device were not answered");
    const std::uint8_t* reply = session.replyData();
    const auto at = [reply](std::size_t offset) {
        std::uint32_t value = 0;
        std::memcpy(&value, reply + offset, sizeof(value));
        return value;
    };
    Limits limits;
    limits.maxBoundDescriptorSets = at(maxBoundDescriptorSetsAt);
    limits.maxPushConstantsSize = at(maxPushConstantsSizeAt);
    limits.maxPerStageDescriptorInputAttachments = at(maxPerStageDescriptorInputAttachmentsAt);
    limits.maxVertexInputAttributes = at(maxVertexInputAttributesAt);
    limits.maxVertexInputBindings = at(maxVertexInputBindingsAt);
    limits.maxVertexInputAttributeOffset = at(maxVertexInputAttributeOffsetAt);
    limits.maxVertexInputBindingStride = at(maxVertexInputBindingStrideAt);
    limits.maxViewports = at(maxViewportsAt);
    limits.maxImageArrayLayers = at(maxImageArrayLayersAt);
    limits.maxFramebufferLayers = at(maxFramebufferLayersAt);
    limits.maxColorAttachments = at(maxColorAttachmentsAt);
    limits.maxDescriptorSetUniformBuffersDynamic = at(maxDescriptorSetUniformBuffersDynamicAt);
    limits.maxDescriptorSetStorageBuffersDynamic = at(maxDescriptorSetStorageBuffersDynamicAt);
    // The minimums are the specification's.
    requireLimit(limits.maxBoundDescriptorSets, 4, "maxBoundDescriptorSets");
    requireLimit(limits.maxPushConstantsSize, 128, "maxPushConstantsSize");
    requireLimit(limits.maxPerStageDescriptorInputAttachments, 4, "maxPerStageDescriptorInputAttachments");
    requireLimit(limits.maxVertexInputAttributes, 16, "maxVertexInputAttributes");
    requireLimit(limits.maxVertexInputBindings, 16, "maxVertexInputBindings");
    requireLimit(limits.maxVertexInputAttributeOffset, 2047, "maxVertexInputAttributeOffset");
    requireLimit(limits.maxVertexInputBindingStride, 2048, "maxVertexInputBindingStride");
    requireLimit(limits.maxViewports, 1, "maxViewports");
    requireLimit(limits.maxImageArrayLayers, 256, "maxImageArrayLayers");
    requireLimit(limits.maxFramebufferLayers, 256, "maxFramebufferLayers");
    requireLimit(limits.maxColorAttachments, 4, "maxColorAttachments");
    // The rows build arrays of a limit's size, and the checks hold for a limit
    // that is a multiple of four, as every device's is.
    require(limits.maxPushConstantsSize % 4 == 0, "maxPushConstantsSize is not a multiple of four");
    requireLimit(limits.maxDescriptorSetUniformBuffersDynamic, 8, "maxDescriptorSetUniformBuffersDynamic");
    requireLimit(limits.maxDescriptorSetStorageBuffersDynamic, 4, "maxDescriptorSetStorageBuffersDynamic");
    learnDescriptorLimits(session, limits);
    return limits;
}

// ---------------------------------------------------------------- devices

DeviceExtras plainDevice() { return {}; }

DeviceExtras multiViewportDevice()
{
    DeviceExtras extras;
    extras.multiViewport = true;
    return extras;
}

DeviceExtras vertexInputDevice()
{
    DeviceExtras extras;
    extras.extensions = {VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME};
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
    return extras;
}

DeviceExtras mutableDescriptorDevice()
{
    DeviceExtras extras;
    extras.extensions = {VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME};
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT};
    return extras;
}

DeviceExtras pushConstants2Device()
{
    DeviceExtras extras;
    extras.extensions = {VK_KHR_MAINTENANCE_6_EXTENSION_NAME};
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_6_FEATURES};
    return extras;
}

// vkCmdBindVertexBuffers2, vkCmdSetViewportWithCount and the like are Vulkan 1.3's.
DeviceExtras vertexBuffers2Device()
{
    return plainDevice();
}

DeviceExtras vertexBuffers3Device()
{
    DeviceExtras extras;
    extras.extensions = {VK_KHR_DEVICE_ADDRESS_COMMANDS_EXTENSION_NAME};
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_ADDRESS_COMMANDS_FEATURES_KHR};
    return extras;
}

DeviceExtras renderingDevice()
{
    DeviceExtras extras;
    extras.vulkan13DynamicRendering = true;
    return extras;
}

DeviceExtras localReadDevice()
{
    DeviceExtras extras;
    extras.vulkan13DynamicRendering = true;
    extras.extensions = {VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME};
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES};
    return extras;
}

DeviceExtras sampleLocationsDevice()
{
    DeviceExtras extras;
    extras.extensions = {VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME};
    return extras;
}

// The divisors the rows send are all one, which needs no feature.
DeviceExtras divisorDevice()
{
    DeviceExtras extras;
    extras.vulkan13DynamicRendering = true;
    extras.extensions = {VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME};
    return extras;
}

DeviceExtras libraryDevice()
{
    DeviceExtras extras;
    extras.vulkan13DynamicRendering = true;
    extras.extensions = {VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME,
        VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME};
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    return extras;
}

DeviceExtras colorWriteDevice()
{
    DeviceExtras extras;
    extras.vulkan13DynamicRendering = true;
    extras.extensions = {VK_EXT_COLOR_WRITE_ENABLE_EXTENSION_NAME};
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COLOR_WRITE_ENABLE_FEATURES_EXT};
    return extras;
}

DeviceExtras pushDescriptorDevice()
{
    DeviceExtras extras;
    extras.extensions = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
    return extras;
}

// vkCmdBindDescriptorSets2 and vkCmdPushDescriptorSet2.
DeviceExtras descriptorSets2Device()
{
    DeviceExtras extras;
    extras.extensions = {VK_KHR_MAINTENANCE_6_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_6_FEATURES};
    return extras;
}

DeviceExtras slicedViewDevice()
{
    DeviceExtras extras;
    extras.extensions = {VK_EXT_IMAGE_SLICED_VIEW_OF_3D_EXTENSION_NAME};
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_SLICED_VIEW_OF_3D_FEATURES_EXT};
    return extras;
}

// A device whose images may be made for views of 2D type of a three-dimensional image.
DeviceExtras view2dOf3dDevice()
{
    DeviceExtras extras;
    extras.extensions = {VK_EXT_IMAGE_2D_VIEW_OF_3D_EXTENSION_NAME};
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_2D_VIEW_OF_3D_FEATURES_EXT};
    return extras;
}

// A device that makes a conversion of a multi-planar format to colour.
DeviceExtras ycbcrConversionDevice()
{
    DeviceExtras extras;
    extras.extensions = {VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME};
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES};
    return extras;
}

DeviceExtras shadingRateDevice()
{
    DeviceExtras extras;
    extras.extensions = {VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME};
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
    return extras;
}

// A pipeline whose pre-rasterization stage is a mesh stage has no vertex input.
DeviceExtras meshShaderDevice()
{
    DeviceExtras extras;
    extras.extensions = {VK_EXT_MESH_SHADER_EXTENSION_NAME};
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    return extras;
}

// A library of a pipeline's flags2 is a flag of maintenance5.
DeviceExtras libraryFlags2Device()
{
    DeviceExtras extras = libraryDevice();
    extras.extensions.push_back(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
    extras.features.push_back(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES);
    return extras;
}

DeviceExtras rayTracingDevice()
{
    DeviceExtras extras;
    extras.extensions = {VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
        VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME};
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
    return extras;
}

std::function<void(Stream&)> setupOf(const DeviceExtras& extras)
{
    return [extras](Stream& s) {
        encodeInstanceAndDevice(s, VK_API_VERSION_1_3, instanceId, physDevId, deviceId, extras);
    };
}

// ---------------------------------------------------------------- fixture encoders

struct ImageSpec {
    VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    std::uint32_t mipLevels = 1;
    std::uint32_t arrayLayers = 1;
    VkImageType type = VK_IMAGE_TYPE_2D;
    std::uint32_t depth = 1;
    VkImageCreateFlags flags = 0;
    std::uint32_t aspects = VK_IMAGE_ASPECT_COLOR_BIT;      // of the view imageWithView makes
};

void encodeImage(Stream& s, std::uint64_t id, const ImageSpec& spec = {}, bool reply = false)
{
    s.command(createImage, reply);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO); s.u64(0);
    s.u32(spec.flags);
    s.u32(spec.type); s.u32(spec.format);
    s.u32(extent); s.u32(extent); s.u32(spec.depth);
    s.u32(spec.mipLevels); s.u32(spec.arrayLayers);
    s.u32(VK_SAMPLE_COUNT_1_BIT); s.u32(VK_IMAGE_TILING_OPTIMAL);
    s.u32(spec.usage);
    s.u32(VK_SHARING_MODE_EXCLUSIVE); s.u32(0); s.arraySize(0);
    s.u32(VK_IMAGE_LAYOUT_UNDEFINED);
    s.ptr(false);
    s.ptr(true); s.u64(id);
}

// A conversion of the multi-planar format to colour, which a view of an image of that format names.
void encodeCreateYcbcrConversion(Stream& s, VkFormat format, std::uint64_t id, bool reply = false)
{
    s.command(createSamplerYcbcrConversion, reply);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO); s.u64(0);
    s.u32(format);
    s.u32(VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709);
    s.u32(VK_SAMPLER_YCBCR_RANGE_ITU_FULL);
    for (int component = 0; component < 4; ++component)
        s.u32(VK_COMPONENT_SWIZZLE_IDENTITY);
    s.u32(VK_CHROMA_LOCATION_COSITED_EVEN); s.u32(VK_CHROMA_LOCATION_COSITED_EVEN);
    s.u32(VK_FILTER_NEAREST);
    s.u32(VK_FALSE);                    // forceExplicitReconstruction
    s.ptr(false);
    s.ptr(true); s.u64(id);
}

void encodeFramebuffer(Stream& s, std::uint32_t layers = 1, std::uint64_t id = framebufferId, bool reply = false)
{
    s.command(createFramebuffer, reply);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO); s.u64(0);
    s.u32(0); s.u64(renderPassId);
    s.u32(1); s.arraySize(1); s.u64(viewId);
    s.u32(extent); s.u32(extent); s.u32(layers);
    s.ptr(false);
    s.ptr(true); s.u64(id);
}

// ---------------------------------------------------------------- fixtures

using Fixture = std::function<void(Session&, const Limits&)>;
using Call = std::function<void(Stream&, const Limits&, bool reply)>;

Fixture recording()
{
    return [](Session& session, const Limits&) {
        send(session, [](Stream& s) {
            encodePool(s);
            encodeRecordingCommandBuffer(s);
        });
    };
}

// An empty set layout, and a pipeline layout of it with one push constant range
// that covers every push constant of the device.
Fixture pipelineLayout()
{
    return [](Session& session, const Limits& limits) {
        send(session, [&limits](Stream& s) {
            encodeCreateDescriptorSetLayout(s, deviceId, {}, setLayoutId);
            encodePipelineLayout(s, deviceId,
                {{setLayoutId}, {{VK_SHADER_STAGE_VERTEX_BIT, 0, limits.maxPushConstantsSize}}},
                layoutId);
        });
    };
}

// A buffer of the usage, bound to memory.
Fixture bufferOf(VkBufferUsageFlags usage)
{
    return [usage](Session& session, const Limits&) {
        send(session, [usage](Stream& s) { encodeBuffer(s, bufferId, usage); });
        const std::uint32_t type = memoryTypeOf(session, getBufferMemoryRequirements, bufferId);
        send(session, [type](Stream& s) {
            encodeMemory(s, bufferMemoryId, type);
            s.command(bindBufferMemory);
            s.u64(deviceId); s.u64(bufferId); s.u64(bufferMemoryId); s.u64(0);
        });
    };
}

// A buffer for vertices.
Fixture vertexBuffer() { return bufferOf(VK_BUFFER_USAGE_VERTEX_BUFFER_BIT); }

// An image of the spec, bound to memory, with a view of all of it.
Fixture imageWithView(const ImageSpec& spec = {})
{
    return [spec](Session& session, const Limits&) {
        send(session, [&spec](Stream& s) { encodeImage(s, imageId, spec); });
        const std::uint32_t type = memoryTypeOf(session, getImageMemoryRequirements, imageId);
        const std::uint64_t size = std::max(memorySize, memorySizeOf(session, getImageMemoryRequirements, imageId));
        send(session, [type, size, &spec](Stream& s) {
            encodeMemory(s, memoryId, type, size);
            s.command(bindImageMemory);
            s.u64(deviceId); s.u64(imageId); s.u64(memoryId); s.u64(0);
            ViewSpec view;
            view.format = spec.format;
            view.aspects = spec.aspects;
            view.levels = spec.mipLevels;
            view.layers = spec.arrayLayers;
            view.type = spec.type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D
                : spec.arrayLayers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
            encodeCreateImageView(s, deviceId, imageId, view, viewId);
        });
    };
}

// An image of the multi-planar format, bound to memory, and the conversion that a view of it
// names. A host that does not make the conversion or the image skips the row.
Fixture multiPlanarImage(VkFormat format)
{
    return [format](Session& session, const Limits&) {
        const auto madeOrSkip = [](const Answer& answer, const char* what) {
            require(answer.submitted, what);
            if (answer.result != VK_SUCCESS) {
                std::fprintf(stderr, "the host does not make %s (%d); skipping\n", what, answer.result);
                std::exit(77);
            }
        };
        Stream conversion;
        encodeCreateYcbcrConversion(conversion, format, conversionId, true);
        madeOrSkip(session.ask(conversion), "a conversion of the multi-planar format");
        ImageSpec spec;
        spec.format = format;
        spec.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        Stream image;
        encodeImage(image, imageId, spec, true);
        madeOrSkip(session.ask(image), "an image of the multi-planar format");
        const std::uint32_t type = memoryTypeOf(session, getImageMemoryRequirements, imageId);
        const std::uint64_t size = std::max(memorySize, memorySizeOf(session, getImageMemoryRequirements, imageId));
        send(session, [type, size](Stream& s) {
            encodeMemory(s, memoryId, type, size);
            s.command(bindImageMemory);
            s.u64(deviceId); s.u64(imageId); s.u64(memoryId); s.u64(0);
        });
    };
}

// An image with a view, a render pass of one colour attachment and a framebuffer.
Fixture renderPassTarget()
{
    return [](Session& session, const Limits& limits) {
        imageWithView()(session, limits);
        send(session, [](Stream& s) {
            encodeCreateRenderPass(s, deviceId, {}, false, renderPassId);
            encodeFramebuffer(s);
        });
    };
}

Fixture all(std::vector<Fixture> parts)
{
    return [parts = std::move(parts)](Session& session, const Limits& limits) {
        for (const Fixture& part : parts)
            part(session, limits);
    };
}

// A set layout of one binding of the type.
DescriptorSetLayoutSpec bindingOf(VkDescriptorType type)
{
    DescriptorSetLayoutSpec spec;
    spec.bindings.push_back({0, type, 1, VK_SHADER_STAGE_ALL});
    return spec;
}

// The pool, and a primary and two secondary command buffers, none of which has
// begun: a begin names one buffer, so the call that is valid and the one that
// is not each name their own.
Fixture unbegun()
{
    return [](Session& session, const Limits&) {
        send(session, [](Stream& s) {
            encodePool(s);
            encodeAllocateCommandBuffer(s, commandBufferId, VK_COMMAND_BUFFER_LEVEL_PRIMARY);
            encodeAllocateCommandBuffer(s, secondaryCommandBufferId, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
            encodeAllocateCommandBuffer(s, otherSecondaryCommandBufferId, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
        });
    };
}

// A render pass of one colour attachment.
Fixture renderPassOnly()
{
    return [](Session& session, const Limits&) {
        send(session, [](Stream& s) { encodeCreateRenderPass(s, deviceId, {}, false, renderPassId); });
    };
}

// A pipeline layout of as many set layouts as the device binds, the last two of
// one uniform buffer each, two sets of that layout, and a command buffer that
// is recording.
Fixture setsToBind()
{
    return [](Session& session, const Limits& limits) {
        send(session, [&limits](Stream& s) {
            encodeCreateDescriptorSetLayout(s, deviceId, {}, emptySetLayoutId);
            encodeCreateDescriptorSetLayout(s, deviceId, bindingOf(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), setLayoutId);
            std::vector<std::uint64_t> layouts(limits.maxBoundDescriptorSets - 2, emptySetLayoutId);
            layouts.push_back(setLayoutId);
            layouts.push_back(setLayoutId);
            encodePipelineLayout(s, deviceId, {layouts, {}}, layoutId);
            encodeDescriptorPool(s, deviceId, descriptorPoolId, 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2);
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {setLayoutId, setLayoutId}, std::nullopt}, validSetId);
        });
        recording()(session, limits);
    };
}

// A pipeline layout of as many set layouts as the device binds, the last of
// them the layout of a push descriptor set of one uniform buffer, the buffer
// that a push writes, and a command buffer that is recording.
Fixture setToPush()
{
    return [](Session& session, const Limits& limits) {
        bufferOf(VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)(session, limits);
        send(session, [&limits](Stream& s) {
            encodeCreateDescriptorSetLayout(s, deviceId, {}, emptySetLayoutId);
            DescriptorSetLayoutSpec push = bindingOf(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
            push.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
            encodeCreateDescriptorSetLayout(s, deviceId, push, pushSetLayoutId);
            std::vector<std::uint64_t> layouts(limits.maxBoundDescriptorSets - 1, emptySetLayoutId);
            layouts.push_back(pushSetLayoutId);
            encodePipelineLayout(s, deviceId, {layouts, {}}, layoutId);
        });
        recording()(session, limits);
    };
}

// The same, of a push descriptor set of one sampled image and the view that a push writes.
Fixture setToPushImage()
{
    return [](Session& session, const Limits& limits) {
        imageWithView()(session, limits);
        send(session, [&limits](Stream& s) {
            encodeCreateDescriptorSetLayout(s, deviceId, {}, emptySetLayoutId);
            DescriptorSetLayoutSpec push = bindingOf(VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
            push.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
            encodeCreateDescriptorSetLayout(s, deviceId, push, pushSetLayoutId);
            std::vector<std::uint64_t> layouts(limits.maxBoundDescriptorSets - 1, emptySetLayoutId);
            layouts.push_back(pushSetLayoutId);
            encodePipelineLayout(s, deviceId, {layouts, {}}, layoutId);
        });
        recording()(session, limits);
    };
}

// ---------------------------------------------------------------- checks

struct Check {
    const char* name;
    const char* command;        // as the renderer's log names it; null for a row of controls
    const char* rule;           // the valid-usage statement, as the log names it
    DeviceExtras device;
    Fixture fixture;
    Call valid;                 // the nearest valid call
    Call invalid;               // the hand-made command; none for a row of controls
    // The host makes what a valid creation describes: the row asks for the
    // reply and expects VK_SUCCESS.
    bool succeeds = false;
    // The invalid command is one the generated decoder fails, so the context ends
    // without the layer's refusal line.
    bool endsInDecoder = false;
};

// A context of its own is still served: a host that lives on answers a buffer.
void requireFreshContextServed(const DeviceExtras& extras)
{
    Session fresh(2, setupOf(extras), replyResourceId + 1);
    Stream s;
    encodeBuffer(s, bufferId, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true);
    requireAnswered(fresh.ask(s), createBuffer, VK_SUCCESS,
        "a context of its own was not served after another was lost");
}

// A second context that is alive before the command a row refuses and is
// served after it: the refusal ends the one context and no other.
class Bystander {
public:
    explicit Bystander(const DeviceExtras& extras)
        : session_(2, setupOf(extras), replyResourceId + 1)
    {
        serve(bufferId, "the second context was not served before the refusal");
    }

    void requireServed() { serve(bufferId + 1, "the second context was not served after another was lost"); }

private:
    void serve(std::uint64_t id, const char* message)
    {
        Stream s;
        encodeBuffer(s, id, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true);
        requireAnswered(session_.ask(s), createBuffer, VK_SUCCESS, message);
    }

    Session session_;
};

// Whether a device is the plain one every host brings up.
bool isPlain(const DeviceExtras& extras)
{
    return extras.extensions.empty() && extras.features.empty() && !extras.multiViewport &&
        !extras.vulkan13DynamicRendering && !extras.vulkan13Synchronization2;
}

// A host that lacks an extension answers vkCreateDevice with an error and keeps
// the context, so the device is not there. A command pool is the first thing
// to ask of it: the renderer loses the context for a device it does not know.
void skipUnlessDeviceIsUp(Session& session)
{
    Stream probe;
    probe.command(createCommandPool);
    probe.u64(deviceId);
    probe.ptr(true);
    probe.u32(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO); probe.u64(0);
    probe.u32(0); probe.u32(0);
    probe.ptr(false);
    probe.ptr(true); probe.u64(probePoolId);
    if (session.send(probe))
        return;
    std::fprintf(stderr, "the host does not offer the device the row needs; skipping\n");
    std::exit(77);
}

Row checkRow(const Check& check)
{
    Row row {check.name, [check](Session& session) {
        if (!isPlain(check.device))
            skipUnlessDeviceIsUp(session);
        const Limits limits = learnLimits(session);
        if (check.fixture)
            check.fixture(session, limits);

        if (check.valid) {
            Stream s;
            check.valid(s, limits, check.succeeds);
            const Answer answer = session.ask(s);
            require(answer.submitted, "the nearest valid call ended the context");
            require(refusalsLogged() == 0, "the renderer refused the nearest valid call");
            if (check.succeeds) {
                if (answer.result != VK_SUCCESS)
                    std::fprintf(stderr, "  answered %d\n", answer.result);
                require(answer.result == VK_SUCCESS, "the host did not make what the valid call describes");
            }
        }
        if (!check.invalid) {
            requireFreshContextServed(check.device);
            return;
        }

        Bystander bystander(check.device);
        Stream bad;
        check.invalid(bad, limits, false);
        const Answer answer = session.ask(bad);
        require(!answer.submitted, "a command that breaks the statement was served");
        if (check.endsInDecoder) {
            require(rendererSaid("submit_cmd: vn_dispatch_command failed"), "the decoder did not fail the stream");
            require(refusalsLogged() == 0, "the layer refused a command that the decoder fails");
            bystander.requireServed();
            return;
        }
        const std::string line = std::string(check.command) + " refused: " + check.rule;
        if (!rendererSaid(line.c_str()))
            std::fprintf(stderr, "  expected: %s\n", line.c_str());
        require(rendererSaid(line.c_str()), "the renderer did not refuse the command for the statement");
        require(refusalsLogged() == 1, "the renderer did not log the refusal once");
        bystander.requireServed();
    }, false, setupOf(check.device)};
    row.skippedIfDeviceRefused = !isPlain(check.device);
    return row;
}

Check controls(const char* name, DeviceExtras device, Fixture fixture, Call valid, bool succeeds = false)
{
    return {name, nullptr, nullptr, std::move(device), std::move(fixture), std::move(valid), nullptr, succeeds};
}

// A limit and one more.
std::uint32_t over(std::uint32_t limit) { return limit + 1; }

// A row's name when the table builds it: kept for the life of the process.
const char* keep(const std::string& name)
{
    static std::deque<std::string> names;
    names.push_back(name);
    return names.back().c_str();
}

// ---------------------------------------------------------------- pipeline layout

constexpr const char* layoutCommand = "vkCreatePipelineLayout";

Check layoutCheck(const char* name, const char* rule,
    std::function<PipelineLayoutSpec(const Limits&)> valid,
    std::function<PipelineLayoutSpec(const Limits&)> invalid)
{
    return {name, layoutCommand, rule, plainDevice(), pipelineLayout(),
        [valid](Stream& s, const Limits& l, bool reply) {
            encodePipelineLayout(s, deviceId, valid(l), validId, reply);
        },
        [invalid](Stream& s, const Limits& l, bool) {
            encodePipelineLayout(s, deviceId, invalid(l), invalidId);
        },
        true};
}

std::vector<Check> pipelineLayoutChecks()
{
    constexpr std::uint32_t allStages = VK_SHADER_STAGE_ALL;
    std::vector<Check> checks;
    checks.push_back(layoutCheck("pipeline-layout-with-more-set-layouts-than-the-device-binds",
        "VUID-VkPipelineLayoutCreateInfo-setLayoutCount-00286",
        [](const Limits& l) { return PipelineLayoutSpec {std::vector<std::uint64_t>(l.maxBoundDescriptorSets, setLayoutId), {}}; },
        [](const Limits& l) { return PipelineLayoutSpec {std::vector<std::uint64_t>(over(l.maxBoundDescriptorSets), setLayoutId), {}}; }));
    checks.push_back(layoutCheck("pipeline-layout-with-a-range-of-an-unknown-stage",
        "VUID-VkPushConstantRange-stageFlags-parameter",
        [](const Limits&) { return PipelineLayoutSpec {{}, {{VK_SHADER_STAGE_VERTEX_BIT, 0, 4}}}; },
        [](const Limits&) { return PipelineLayoutSpec {{}, {{0x80000000U, 0, 4}}}; }));
    checks.push_back(layoutCheck("pipeline-layout-with-two-ranges-of-one-stage",
        "VUID-VkPipelineLayoutCreateInfo-pPushConstantRanges-00292",
        [](const Limits&) {
            return PipelineLayoutSpec {{}, {{VK_SHADER_STAGE_VERTEX_BIT, 0, 4}, {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4}}};
        },
        [](const Limits&) {
            return PipelineLayoutSpec {{}, {{VK_SHADER_STAGE_VERTEX_BIT, 0, 4}, {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 4, 4}}};
        }));
    checks.push_back(layoutCheck("pipeline-layout-with-a-range-of-all-stages-and-another",
        "VUID-VkPipelineLayoutCreateInfo-pPushConstantRanges-00292",
        [](const Limits&) { return PipelineLayoutSpec {{}, {{allStages, 0, 4}}}; },
        [](const Limits&) {
            return PipelineLayoutSpec {{}, {{allStages, 0, 4}, {VK_SHADER_STAGE_COMPUTE_BIT, 4, 4}}};
        }));
    checks.push_back(layoutCheck("pipeline-layout-with-a-range-from-the-end-of-the-push-constants",
        "VUID-VkPushConstantRange-offset-00294",
        [](const Limits& l) { return PipelineLayoutSpec {{}, {{VK_SHADER_STAGE_VERTEX_BIT, l.maxPushConstantsSize - 4, 4}}}; },
        [](const Limits& l) { return PipelineLayoutSpec {{}, {{VK_SHADER_STAGE_VERTEX_BIT, l.maxPushConstantsSize, 4}}}; }));
    checks.push_back(layoutCheck("pipeline-layout-with-a-range-offset-off-a-multiple-of-four",
        "VUID-VkPushConstantRange-offset-00295",
        [](const Limits&) { return PipelineLayoutSpec {{}, {{VK_SHADER_STAGE_VERTEX_BIT, 4, 4}}}; },
        [](const Limits&) { return PipelineLayoutSpec {{}, {{VK_SHADER_STAGE_VERTEX_BIT, 2, 4}}}; }));
    checks.push_back(layoutCheck("pipeline-layout-with-an-empty-range",
        "VUID-VkPushConstantRange-size-00296",
        [](const Limits&) { return PipelineLayoutSpec {{}, {{VK_SHADER_STAGE_VERTEX_BIT, 0, 4}}}; },
        [](const Limits&) { return PipelineLayoutSpec {{}, {{VK_SHADER_STAGE_VERTEX_BIT, 0, 0}}}; }));
    checks.push_back(layoutCheck("pipeline-layout-with-a-range-size-off-a-multiple-of-four",
        "VUID-VkPushConstantRange-size-00297",
        [](const Limits&) { return PipelineLayoutSpec {{}, {{VK_SHADER_STAGE_VERTEX_BIT, 0, 8}}}; },
        [](const Limits&) { return PipelineLayoutSpec {{}, {{VK_SHADER_STAGE_VERTEX_BIT, 0, 6}}}; }));
    checks.push_back(layoutCheck("pipeline-layout-with-a-range-past-the-end-of-the-push-constants",
        "VUID-VkPushConstantRange-size-00298",
        [](const Limits& l) { return PipelineLayoutSpec {{}, {{VK_SHADER_STAGE_VERTEX_BIT, 4, l.maxPushConstantsSize - 4}}}; },
        [](const Limits& l) { return PipelineLayoutSpec {{}, {{VK_SHADER_STAGE_VERTEX_BIT, 4, l.maxPushConstantsSize}}}; }));

    // A range names a stage: the statement is that of the range's own definition,
    // which the registry's valid-usage list does not carry as an identifier.
    checks.push_back(layoutCheck("pipeline-layout-with-a-range-of-no-stage",
        "VkPushConstantRange stageFlags must not be 0",
        [](const Limits&) { return PipelineLayoutSpec {{}, {{VK_SHADER_STAGE_VERTEX_BIT, 0, 4}}}; },
        [](const Limits&) { return PipelineLayoutSpec {{}, {{0, 0, 4}}}; }));
    checks.push_back(layoutCheck("pipeline-layout-with-a-range-of-no-stage-among-others",
        "VkPushConstantRange stageFlags must not be 0",
        [](const Limits&) {
            return PipelineLayoutSpec {{}, {{VK_SHADER_STAGE_VERTEX_BIT, 0, 4}, {VK_SHADER_STAGE_FRAGMENT_BIT, 4, 4}}};
        },
        [](const Limits&) {
            return PipelineLayoutSpec {{}, {{VK_SHADER_STAGE_VERTEX_BIT, 0, 4}, {0, 4, 4}, {VK_SHADER_STAGE_FRAGMENT_BIT, 8, 4}}};
        }));
    // A range that names every stage and covers every push constant.
    checks.push_back(controls("pipeline-layout-with-the-whole-range-of-all-stages-is-served", plainDevice(), nullptr,
        [](Stream& s, const Limits& l, bool reply) {
            encodePipelineLayout(s, deviceId, {{}, {{VK_SHADER_STAGE_ALL, 0, l.maxPushConstantsSize}}}, validId, reply);
        }, true));
    return checks;
}

// ---------------------------------------------------------------- descriptor set layout

Check descriptorLayoutCheck(const char* name, const char* command, const char* rule,
    const DeviceExtras& device, DescriptorSetLayoutSpec valid, DescriptorSetLayoutSpec invalid, bool support)
{
    return {name, command, rule, device, nullptr,
        [valid, support](Stream& s, const Limits&, bool reply) {
            if (support)
                encodeGetDescriptorSetLayoutSupport(s, deviceId, valid, reply);
            else
                encodeCreateDescriptorSetLayout(s, deviceId, valid, validId, reply);
        },
        [invalid, support](Stream& s, const Limits&, bool) {
            if (support)
                encodeGetDescriptorSetLayoutSupport(s, deviceId, invalid);
            else
                encodeCreateDescriptorSetLayout(s, deviceId, invalid, invalidId);
        },
        !support};
}

std::vector<Check> descriptorChecks()
{
    std::vector<Check> checks;
    const DescriptorSetLayoutSpec oneBinding = bindingOf(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
    DescriptorSetLayoutSpec flagsMatch = oneBinding;
    flagsMatch.bindingFlags = 1;
    DescriptorSetLayoutSpec flagsOver = oneBinding;
    flagsOver.bindingFlags = 2;
    DescriptorSetLayoutSpec mutableOk = bindingOf(VK_DESCRIPTOR_TYPE_MUTABLE_EXT);
    mutableOk.mutableLists = std::vector<std::vector<VkDescriptorType>> {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}};
    DescriptorSetLayoutSpec mutableNoList = mutableOk;
    mutableNoList.mutableLists = std::vector<std::vector<VkDescriptorType>> {};
    const DescriptorSetLayoutSpec mutableNoChain = bindingOf(VK_DESCRIPTOR_TYPE_MUTABLE_EXT);
    DescriptorSetLayoutSpec mutableEmptyList = mutableOk;
    mutableEmptyList.mutableLists = std::vector<std::vector<VkDescriptorType>> {{}};
    DescriptorSetLayoutSpec mutableInMutable = mutableOk;
    mutableInMutable.mutableLists = std::vector<std::vector<VkDescriptorType>> {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_MUTABLE_EXT}};

    checks.push_back(descriptorLayoutCheck("descriptor-set-layout-with-more-binding-flags-than-bindings",
        "vkCreateDescriptorSetLayout", "VUID-VkDescriptorSetLayoutBindingFlagsCreateInfo-bindingCount-03002",
        plainDevice(), flagsMatch, flagsOver, false));
    checks.push_back(descriptorLayoutCheck("descriptor-set-layout-support-with-more-binding-flags-than-bindings",
        "vkGetDescriptorSetLayoutSupport", "VUID-VkDescriptorSetLayoutBindingFlagsCreateInfo-bindingCount-03002",
        plainDevice(), flagsMatch, flagsOver, true));
    checks.push_back(descriptorLayoutCheck("descriptor-set-layout-with-a-mutable-binding-and-no-list",
        "vkCreateDescriptorSetLayout", "VUID-VkDescriptorSetLayoutCreateInfo-pBindings-07303",
        mutableDescriptorDevice(), mutableOk, mutableNoList, false));
    checks.push_back(descriptorLayoutCheck("descriptor-set-layout-support-with-a-mutable-binding-and-no-list",
        "vkGetDescriptorSetLayoutSupport", "VUID-VkDescriptorSetLayoutCreateInfo-pBindings-07303",
        mutableDescriptorDevice(), mutableOk, mutableNoList, true));
    checks.push_back(descriptorLayoutCheck("descriptor-set-layout-with-a-mutable-binding-and-no-mutable-chain",
        "vkCreateDescriptorSetLayout", "VUID-VkDescriptorSetLayoutCreateInfo-pBindings-07303",
        mutableDescriptorDevice(), mutableOk, mutableNoChain, false));
    checks.push_back(descriptorLayoutCheck("descriptor-set-layout-with-a-mutable-binding-of-no-types",
        "vkCreateDescriptorSetLayout", "VUID-VkMutableDescriptorTypeListEXT-descriptorTypeCount-04597",
        mutableDescriptorDevice(), mutableOk, mutableEmptyList, false));
    checks.push_back(descriptorLayoutCheck("descriptor-set-layout-with-a-mutable-binding-that-holds-a-mutable-type",
        "vkCreateDescriptorSetLayout", "VUID-VkMutableDescriptorTypeListEXT-pDescriptorTypes-04600",
        mutableDescriptorDevice(), mutableOk, mutableInMutable, false));
    checks.push_back(descriptorLayoutCheck("descriptor-set-layout-support-with-a-mutable-binding-that-holds-a-mutable-type",
        "vkGetDescriptorSetLayoutSupport", "VUID-VkMutableDescriptorTypeListEXT-pDescriptorTypes-04600",
        mutableDescriptorDevice(), mutableOk, mutableInMutable, true));

    checks.push_back(descriptorLayoutCheck("descriptor-set-layout-support-with-a-mutable-binding-of-no-types",
        "vkGetDescriptorSetLayoutSupport", "VUID-VkMutableDescriptorTypeListEXT-descriptorTypeCount-04597",
        mutableDescriptorDevice(), mutableOk, mutableEmptyList, true));

    // A structure that the chain names twice.
    DescriptorSetLayoutSpec flagsTwice = flagsMatch;
    flagsTwice.repeatLast = true;
    DescriptorSetLayoutSpec mutableTwice = mutableOk;
    mutableTwice.repeatLast = true;
    checks.push_back(descriptorLayoutCheck("descriptor-set-layout-with-two-binding-flags-structures",
        "vkCreateDescriptorSetLayout", "VUID-VkDescriptorSetLayoutCreateInfo-sType-unique",
        plainDevice(), flagsMatch, flagsTwice, false));
    checks.push_back(descriptorLayoutCheck("descriptor-set-layout-support-with-two-binding-flags-structures",
        "vkGetDescriptorSetLayoutSupport", "VUID-VkDescriptorSetLayoutCreateInfo-sType-unique",
        plainDevice(), flagsMatch, flagsTwice, true));
    checks.push_back(descriptorLayoutCheck("descriptor-set-layout-with-two-mutable-structures",
        "vkCreateDescriptorSetLayout", "VUID-VkDescriptorSetLayoutCreateInfo-sType-unique",
        mutableDescriptorDevice(), mutableOk, mutableTwice, false));

    // The descriptor pool names the list of each mutable pool size by the size's own index.
    DescriptorPoolSpec mutablePool;
    mutablePool.sizes = {{VK_DESCRIPTOR_TYPE_MUTABLE_EXT, 8}};
    mutablePool.mutableLists = std::vector<std::vector<VkDescriptorType>> {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}};
    DescriptorPoolSpec mutableInPool = mutablePool;
    mutableInPool.mutableLists = std::vector<std::vector<VkDescriptorType>> {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_MUTABLE_EXT}};
    DescriptorPoolSpec poolTwice = mutablePool;
    poolTwice.repeatLast = true;
    const auto createPool = [](DescriptorPoolSpec spec, std::uint64_t id) -> Call {
        return [spec, id](Stream& s, const Limits&, bool reply) { encodeCreateDescriptorPool(s, deviceId, spec, id, reply); };
    };
    checks.push_back({"descriptor-pool-with-a-mutable-pool-size-that-holds-a-mutable-type", "vkCreateDescriptorPool",
        "VUID-VkMutableDescriptorTypeListEXT-pDescriptorTypes-04600", mutableDescriptorDevice(), nullptr,
        createPool(mutablePool, validId), createPool(mutableInPool, invalidId), true});
    checks.push_back({"descriptor-pool-with-two-mutable-structures", "vkCreateDescriptorPool",
        "VUID-VkDescriptorPoolCreateInfo-sType-unique", mutableDescriptorDevice(), nullptr,
        createPool(mutablePool, validId), createPool(poolTwice, invalidId), true});
    // A pool size that is not mutable has a list of no types, and one that is has its own.
    DescriptorPoolSpec emptyList;
    emptyList.mutableLists = std::vector<std::vector<VkDescriptorType>> {{}};
    checks.push_back(controls("descriptor-pool-with-an-empty-list-for-a-pool-size-that-is-not-mutable-is-served",
        mutableDescriptorDevice(), nullptr, createPool(emptyList, validId), true));

    // Binding flags of none are served: the specification allows no flags at all.
    DescriptorSetLayoutSpec noFlags = oneBinding;
    noFlags.bindingFlags = 0;
    checks.push_back(controls("descriptor-set-layout-with-no-binding-flags-is-served", plainDevice(), nullptr,
        [noFlags](Stream& s, const Limits&, bool reply) {
            encodeCreateDescriptorSetLayout(s, deviceId, noFlags, validId, reply);
        }, true));

    // The allocation of descriptor sets with a variable count of descriptors for
    // each: the counts are as many as the sets.
    const Fixture pool = [](Session& session, const Limits&) {
        send(session, [](Stream& s) {
            encodeCreateDescriptorSetLayout(s, deviceId, bindingOf(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), setLayoutId);
            encodeDescriptorPool(s, deviceId, descriptorPoolId, 8, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 8);
        });
    };
    checks.push_back({"descriptor-set-allocation-with-more-variable-counts-than-sets",
        "vkAllocateDescriptorSets", "VUID-VkDescriptorSetVariableDescriptorCountAllocateInfo-descriptorSetCount-03045",
        plainDevice(), pool,
        [](Stream& s, const Limits&, bool reply) {
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {setLayoutId, setLayoutId}, 2}, validSetId, reply);
        },
        [](Stream& s, const Limits&, bool) {
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {setLayoutId, setLayoutId}, 3}, invalidSetId);
        },
        true});
    checks.push_back({"descriptor-set-allocation-with-fewer-variable-counts-than-sets",
        "vkAllocateDescriptorSets", "VUID-VkDescriptorSetVariableDescriptorCountAllocateInfo-descriptorSetCount-03045",
        plainDevice(), pool,
        [](Stream& s, const Limits&, bool reply) {
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {setLayoutId, setLayoutId}, 2}, validSetId, reply);
        },
        [](Stream& s, const Limits&, bool) {
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {setLayoutId, setLayoutId}, 1}, invalidSetId);
        },
        true});
    checks.push_back({"descriptor-set-allocation-with-two-variable-count-structures",
        "vkAllocateDescriptorSets", "VUID-VkDescriptorSetAllocateInfo-sType-unique", plainDevice(), pool,
        [](Stream& s, const Limits&, bool reply) {
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {setLayoutId, setLayoutId}, 2}, validSetId, reply);
        },
        [](Stream& s, const Limits&, bool) {
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {setLayoutId, setLayoutId}, 2, true}, invalidSetId);
        },
        true});
    checks.push_back(controls("descriptor-set-allocation-with-no-variable-counts-is-served", plainDevice(), pool,
        [](Stream& s, const Limits&, bool reply) {
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {setLayoutId, setLayoutId}, 0}, validSetId, reply);
        }, true));
    return checks;
}

// ---------------------------------------------------------------- graphics pipelines

constexpr const char* graphicsCommand = "vkCreateGraphicsPipelines";

// A pipeline, made on a layout the row's fixture makes.
GraphicsSpec basePipeline()
{
    GraphicsSpec spec;
    spec.layout = layoutId;
    return spec;
}

Check pipelineCheck(const char* name, const char* rule, const DeviceExtras& device,
    std::function<GraphicsSpec(const Limits&)> valid, std::function<GraphicsSpec(const Limits&)> invalid,
    bool succeeds = true)
{
    return {name, graphicsCommand, rule, device, pipelineLayout(),
        [valid](Stream& s, const Limits& l, bool reply) {
            encodeCreateGraphicsPipeline(s, deviceId, valid(l), validId, reply);
        },
        [invalid](Stream& s, const Limits& l, bool) {
            encodeCreateGraphicsPipeline(s, deviceId, invalid(l), invalidId);
        },
        succeeds};
}

std::vector<VertexBinding> bindingsOf(std::uint32_t count)
{
    std::vector<VertexBinding> bindings;
    for (std::uint32_t i = 0; i < count; ++i)
        bindings.push_back({i, 16});
    return bindings;
}

std::vector<VertexAttribute> attributesOf(std::uint32_t count)
{
    std::vector<VertexAttribute> attributes;
    for (std::uint32_t i = 0; i < count; ++i)
        attributes.push_back({i, 0, 0});
    return attributes;
}

// A pipeline with a vertex input state of one binding and one attribute, which
// a row changes by one field.
GraphicsSpec vertexPipeline()
{
    GraphicsSpec spec = basePipeline();
    spec.vertexInput = true;
    spec.bindings = {{0, 16}};
    spec.attributes = {{0, 0, 0}};
    return spec;
}

// A graphics pipeline library of all four subsets, which a pipeline of the same
// layout links. A host that cannot make it skips the row.
Fixture libraryOfAllSubsets()
{
    return [](Session& session, const Limits& limits) {
        pipelineLayout()(session, limits);
        GraphicsSpec spec = basePipeline();
        spec.libraryFlags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT |
            VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT |
            VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT |
            VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
        spec.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
        spec.rasterizerDiscard = false;
        spec.viewportState = true;
        spec.multisample = true;
        spec.renderingColorCount = 0;
        Stream s;
        encodeCreateGraphicsPipeline(s, deviceId, spec, libraryId, true);
        const Answer answer = session.ask(s);
        require(answer.submitted, "the renderer refused a library of all four subsets");
        if (answer.result != VK_SUCCESS) {
            std::fprintf(stderr, "the host does not make a library of all four subsets (%d); skipping\n", answer.result);
            std::exit(77);
        }
    };
}

std::vector<Check> graphicsChecks()
{
    std::vector<Check> checks;
    const DeviceExtras rendering = renderingDevice();

    checks.push_back(pipelineCheck("pipeline-with-more-vertex-bindings-than-the-device-has",
        "VUID-VkPipelineVertexInputStateCreateInfo-vertexBindingDescriptionCount-00613", rendering,
        [](const Limits& l) {
            GraphicsSpec spec = basePipeline();
            spec.vertexInput = true;
            spec.bindings = bindingsOf(l.maxVertexInputBindings);
            return spec;
        },
        [](const Limits& l) {
            GraphicsSpec spec = basePipeline();
            spec.vertexInput = true;
            spec.bindings = bindingsOf(over(l.maxVertexInputBindings));
            return spec;
        }));
    checks.push_back(pipelineCheck("pipeline-with-more-vertex-attributes-than-the-device-has",
        "VUID-VkPipelineVertexInputStateCreateInfo-vertexAttributeDescriptionCount-00614", rendering,
        [](const Limits& l) {
            GraphicsSpec spec = vertexPipeline();
            spec.attributes = attributesOf(l.maxVertexInputAttributes);
            return spec;
        },
        [](const Limits& l) {
            GraphicsSpec spec = vertexPipeline();
            spec.attributes = attributesOf(over(l.maxVertexInputAttributes));
            return spec;
        }));
    checks.push_back(pipelineCheck("pipeline-with-a-vertex-binding-past-the-last",
        "VUID-VkVertexInputBindingDescription-binding-00618", rendering,
        [](const Limits& l) {
            GraphicsSpec spec = vertexPipeline();
            spec.bindings = {{l.maxVertexInputBindings - 1, 16}};
            spec.attributes = {{0, l.maxVertexInputBindings - 1, 0}};
            return spec;
        },
        [](const Limits& l) {
            GraphicsSpec spec = vertexPipeline();
            spec.bindings = {{l.maxVertexInputBindings, 16}};
            spec.attributes = {};
            return spec;
        }));
    checks.push_back(pipelineCheck("pipeline-with-a-vertex-stride-past-the-largest",
        "VUID-VkVertexInputBindingDescription-stride-00619", rendering,
        [](const Limits& l) {
            GraphicsSpec spec = vertexPipeline();
            spec.bindings = {{0, l.maxVertexInputBindingStride}};
            return spec;
        },
        [](const Limits& l) {
            GraphicsSpec spec = vertexPipeline();
            spec.bindings = {{0, over(l.maxVertexInputBindingStride)}};
            return spec;
        }));
    checks.push_back(pipelineCheck("pipeline-with-a-vertex-location-past-the-last",
        "VUID-VkVertexInputAttributeDescription-location-00620", rendering,
        [](const Limits& l) {
            GraphicsSpec spec = vertexPipeline();
            spec.attributes = {{l.maxVertexInputAttributes - 1, 0, 0}};
            return spec;
        },
        [](const Limits& l) {
            GraphicsSpec spec = vertexPipeline();
            spec.attributes = {{l.maxVertexInputAttributes, 0, 0}};
            return spec;
        }));
    checks.push_back(pipelineCheck("pipeline-with-a-vertex-attribute-of-a-binding-past-the-last",
        "VUID-VkVertexInputAttributeDescription-binding-00621", rendering,
        [](const Limits& l) {
            GraphicsSpec spec = vertexPipeline();
            spec.bindings = {{l.maxVertexInputBindings - 1, 16}};
            spec.attributes = {{0, l.maxVertexInputBindings - 1, 0}};
            return spec;
        },
        [](const Limits& l) {
            GraphicsSpec spec = vertexPipeline();
            spec.attributes = {{0, l.maxVertexInputBindings, 0}};
            return spec;
        }));
    checks.push_back(pipelineCheck("pipeline-with-a-vertex-offset-past-the-largest",
        "VUID-VkVertexInputAttributeDescription-offset-00622", rendering,
        [](const Limits& l) {
            GraphicsSpec spec = vertexPipeline();
            spec.attributes = {{0, 0, l.maxVertexInputAttributeOffset}};
            return spec;
        },
        [](const Limits& l) {
            GraphicsSpec spec = vertexPipeline();
            spec.attributes = {{0, 0, over(l.maxVertexInputAttributeOffset)}};
            return spec;
        }));
    // The binding of a divisor is an instance binding of the pipeline, the last the device has.
    const auto divided = [](const Limits& l) {
        GraphicsSpec spec = vertexPipeline();
        spec.bindings = {{l.maxVertexInputBindings - 1, 16, VK_VERTEX_INPUT_RATE_INSTANCE}};
        spec.attributes = {{0, l.maxVertexInputBindings - 1, 0}};
        spec.divisors = {{l.maxVertexInputBindings - 1, 1}};
        return spec;
    };
    checks.push_back(pipelineCheck("pipeline-with-a-vertex-divisor-of-a-binding-past-the-last",
        "VUID-VkVertexInputBindingDivisorDescription-binding-01869", divisorDevice(), divided,
        [divided](const Limits& l) {
            GraphicsSpec spec = divided(l);
            spec.divisors = {{l.maxVertexInputBindings, 1}};
            return spec;
        }));

    // A pipeline that sets the vertex input dynamically ignores the state, and a
    // library made without the vertex input interface has none: any value is served.
    checks.push_back(controls("pipeline-with-dynamic-vertex-input-ignores-its-vertex-input-state", vertexInputDevice(),
        pipelineLayout(),
        [](Stream& s, const Limits& l, bool) {
            GraphicsSpec spec = basePipeline();
            spec.vertexInput = true;
            spec.bindings = bindingsOf(over(l.maxVertexInputBindings));
            spec.attributes = {{l.maxVertexInputAttributes, l.maxVertexInputBindings, over(l.maxVertexInputAttributeOffset)}};
            spec.dynamic = {VK_DYNAMIC_STATE_VERTEX_INPUT_EXT};
            encodeCreateGraphicsPipeline(s, deviceId, spec, validId);
        }));
    checks.push_back(controls("pipeline-library-without-the-vertex-input-interface-ignores-its-vertex-input-state",
        libraryDevice(), pipelineLayout(),
        [](Stream& s, const Limits& l, bool) {
            GraphicsSpec spec = basePipeline();
            spec.vertexInput = true;
            spec.bindings = bindingsOf(over(l.maxVertexInputBindings));
            spec.libraryFlags = VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
            spec.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
            encodeCreateGraphicsPipeline(s, deviceId, spec, validId);
        }));
    checks.push_back({"pipeline-library-with-the-vertex-input-interface-checks-its-vertex-input-state",
        graphicsCommand, "VUID-VkPipelineVertexInputStateCreateInfo-vertexBindingDescriptionCount-00613",
        libraryDevice(), pipelineLayout(),
        [](Stream& s, const Limits& l, bool) {
            GraphicsSpec spec = basePipeline();
            spec.vertexInput = true;
            spec.bindings = bindingsOf(l.maxVertexInputBindings);
            spec.libraryFlags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT |
                VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
            spec.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
            encodeCreateGraphicsPipeline(s, deviceId, spec, validId);
        },
        [](Stream& s, const Limits& l, bool) {
            GraphicsSpec spec = basePipeline();
            spec.vertexInput = true;
            spec.bindings = bindingsOf(over(l.maxVertexInputBindings));
            spec.libraryFlags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT |
                VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
            spec.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
            encodeCreateGraphicsPipeline(s, deviceId, spec, invalidId);
        },
        false});

    // A viewport state that is not null must be valid, whether or not the
    // pipeline's rasterization is discarded (VUID-VkGraphicsPipelineCreateInfo-
    // pViewportState-09025), and so must a colour blend state
    // (-pColorBlendState-09038). The pipelines of these rows discard
    // rasterization and name the state anyway.
    checks.push_back(pipelineCheck("pipeline-with-more-viewports-than-the-device-has",
        "VUID-VkPipelineViewportStateCreateInfo-viewportCount-01218", multiViewportDevice(),
        [](const Limits& l) {
            GraphicsSpec spec = basePipeline();
            spec.viewportState = true;
            spec.viewportCount = l.maxViewports;
            spec.scissorCount = l.maxViewports;
            return spec;
        },
        [](const Limits& l) {
            GraphicsSpec spec = basePipeline();
            spec.viewportState = true;
            spec.viewportCount = over(l.maxViewports);
            spec.scissorCount = over(l.maxViewports);
            return spec;
        }));
    checks.push_back(pipelineCheck("pipeline-with-more-scissors-than-the-device-has-viewports",
        "VUID-VkPipelineViewportStateCreateInfo-scissorCount-01219", multiViewportDevice(),
        [](const Limits& l) {
            GraphicsSpec spec = basePipeline();
            spec.viewportState = true;
            spec.viewportCount = l.maxViewports;
            spec.scissorCount = l.maxViewports;
            return spec;
        },
        [](const Limits& l) {
            GraphicsSpec spec = basePipeline();
            spec.viewportState = true;
            spec.viewportCount = l.maxViewports;
            spec.scissorCount = over(l.maxViewports);
            return spec;
        }));

    // The structures of rendering without a render pass.
    checks.push_back(pipelineCheck("pipeline-with-more-colour-formats-than-the-device-has-attachments",
        "VUID-VkPipelineRenderingCreateInfo-colorAttachmentCount-09533", rendering,
        [](const Limits& l) {
            GraphicsSpec spec = basePipeline();
            spec.renderingColorCount = l.maxColorAttachments;
            return spec;
        },
        [](const Limits& l) {
            GraphicsSpec spec = basePipeline();
            spec.renderingColorCount = over(l.maxColorAttachments);
            return spec;
        }));
    // The pipeline of these rows renders to the colour attachments the
    // structure after it names.
    using Indices = std::vector<std::uint32_t>;
    const auto renders = [](std::uint32_t count) {
        GraphicsSpec spec = basePipeline();
        spec.renderingColorCount = count;
        return spec;
    };
    const auto locations = [renders](std::uint32_t renderingCount, Indices values) {
        GraphicsSpec spec = renders(renderingCount);
        spec.attachmentLocations = std::move(values);
        return spec;
    };
    const auto inputs = [renders](std::uint32_t renderingCount, Indices colors,
                            std::optional<std::uint32_t> depth, std::optional<std::uint32_t> stencil) {
        GraphicsSpec spec = renders(renderingCount);
        spec.inputIndices = std::move(colors);
        spec.depthInputIndex = depth;
        spec.stencilInputIndex = stencil;
        return spec;
    };
    const auto unusedOf = [](std::uint32_t count) { return Indices(count, VK_ATTACHMENT_UNUSED); };
    const DeviceExtras localRead = localReadDevice();

    checks.push_back(pipelineCheck("pipeline-with-more-attachment-locations-than-the-device-has-attachments",
        "VUID-VkRenderingAttachmentLocationInfo-colorAttachmentCount-09514", localRead,
        [=](const Limits& l) { return locations(l.maxColorAttachments, unusedOf(l.maxColorAttachments)); },
        [=](const Limits& l) { return locations(l.maxColorAttachments, unusedOf(over(l.maxColorAttachments))); }));
    checks.push_back(pipelineCheck("pipeline-with-an-attachment-location-past-the-last",
        "VUID-VkRenderingAttachmentLocationInfo-pColorAttachmentLocations-09515", localRead,
        [=](const Limits& l) { return locations(1, {l.maxColorAttachments - 1}); },
        [=](const Limits& l) { return locations(1, {l.maxColorAttachments}); }));
    checks.push_back(pipelineCheck("pipeline-with-more-input-indices-than-the-device-has-attachments",
        "VUID-VkRenderingInputAttachmentIndexInfo-colorAttachmentCount-09525", localRead,
        [=](const Limits& l) {
            return inputs(l.maxColorAttachments, unusedOf(l.maxColorAttachments), std::nullopt, std::nullopt);
        },
        [=](const Limits& l) {
            return inputs(l.maxColorAttachments, unusedOf(over(l.maxColorAttachments)), std::nullopt, std::nullopt);
        }));
    checks.push_back(pipelineCheck("pipeline-with-a-colour-input-index-past-the-last",
        "VUID-VkRenderingInputAttachmentIndexInfo-pDepthInputAttachmentIndex-12274", localRead,
        [=](const Limits& l) {
            return inputs(1, {l.maxPerStageDescriptorInputAttachments - 1}, std::nullopt, std::nullopt);
        },
        [=](const Limits& l) {
            return inputs(1, {l.maxPerStageDescriptorInputAttachments}, std::nullopt, std::nullopt);
        }));
    checks.push_back(pipelineCheck("pipeline-with-a-depth-input-index-past-the-last",
        "VUID-VkRenderingInputAttachmentIndexInfo-pDepthInputAttachmentIndex-12274", localRead,
        [=](const Limits& l) {
            return inputs(0, {}, l.maxPerStageDescriptorInputAttachments - 1, std::nullopt);
        },
        [=](const Limits& l) { return inputs(0, {}, l.maxPerStageDescriptorInputAttachments, std::nullopt); }));
    checks.push_back(pipelineCheck("pipeline-with-a-stencil-input-index-past-the-last",
        "VUID-VkRenderingInputAttachmentIndexInfo-pDepthInputAttachmentIndex-12274", localRead,
        [=](const Limits& l) {
            return inputs(0, {}, std::nullopt, l.maxPerStageDescriptorInputAttachments - 1);
        },
        [=](const Limits& l) { return inputs(0, {}, std::nullopt, l.maxPerStageDescriptorInputAttachments); }));

    // Unused attachments are served: the specification allows a location and an
    // input index to be unused.
    checks.push_back(controls("pipeline-with-unused-attachment-locations-and-input-indices-is-served", localRead,
        pipelineLayout(),
        [=](Stream& s, const Limits&, bool) {
            GraphicsSpec spec = inputs(1, {VK_ATTACHMENT_UNUSED}, VK_ATTACHMENT_UNUSED, VK_ATTACHMENT_UNUSED);
            spec.attachmentLocations = Indices {VK_ATTACHMENT_UNUSED};
            encodeCreateGraphicsPipeline(s, deviceId, spec, validId);
        }));

    // A structure that the chain names twice.
    checks.push_back(pipelineCheck("pipeline-with-two-rendering-infos",
        "VUID-VkGraphicsPipelineCreateInfo-sType-unique", rendering,
        [renders](const Limits&) { return renders(1); },
        [renders](const Limits&) {
            GraphicsSpec spec = renders(1);
            spec.repeatRendering = true;
            return spec;
        }));
    checks.push_back(pipelineCheck("pipeline-with-two-vertex-divisor-structures",
        "VUID-VkPipelineVertexInputStateCreateInfo-sType-unique", divisorDevice(), divided,
        [divided](const Limits& l) {
            GraphicsSpec spec = divided(l);
            spec.repeatDivisors = true;
            return spec;
        }));

    // The vertex input state is read only by a pipeline whose subsets include the
    // vertex input interface. A pipeline that names no subset, that is a library
    // without naming one, that links libraries, or whose flags2 make a library
    // names it by no structure of its own, and its state is served whatever it holds.
    const auto outOfLimits = [](const Limits& l) {
        GraphicsSpec spec = basePipeline();
        spec.bindings = bindingsOf(over(l.maxVertexInputBindings));
        spec.attributes = {{l.maxVertexInputAttributes, l.maxVertexInputBindings, over(l.maxVertexInputAttributeOffset)}};
        return spec;
    };
    checks.push_back(controls("pipeline-library-of-no-subsets-ignores-its-vertex-input-state", libraryDevice(),
        pipelineLayout(),
        [outOfLimits](Stream& s, const Limits& l, bool) {
            GraphicsSpec spec = outOfLimits(l);
            spec.libraryFlags = 0;
            spec.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
            encodeCreateGraphicsPipeline(s, deviceId, spec, validId);
        }));
    checks.push_back(controls("pipeline-library-that-names-no-subset-ignores-its-vertex-input-state", libraryDevice(),
        pipelineLayout(),
        [outOfLimits](Stream& s, const Limits& l, bool) {
            GraphicsSpec spec = outOfLimits(l);
            spec.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
            encodeCreateGraphicsPipeline(s, deviceId, spec, validId);
        }));
    checks.push_back(controls("pipeline-library-of-flags2-that-names-no-subset-ignores-its-vertex-input-state",
        libraryFlags2Device(), pipelineLayout(),
        [outOfLimits](Stream& s, const Limits& l, bool) {
            GraphicsSpec spec = outOfLimits(l);
            spec.flags2 = VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR;
            encodeCreateGraphicsPipeline(s, deviceId, spec, validId);
        }));
    checks.push_back(controls("pipeline-linked-from-libraries-ignores-its-vertex-input-state", libraryDevice(),
        libraryOfAllSubsets(),
        [outOfLimits](Stream& s, const Limits& l, bool) {
            GraphicsSpec spec = outOfLimits(l);
            spec.linkedLibraries = {libraryId};
            spec.noStages = true;
            encodeCreateGraphicsPipeline(s, deviceId, spec, validId);
        }));
    // A pipeline of a mesh stage has no vertex stage, and so no vertex input. The
    // module is the vertex fixture's: a host that offers mesh shaders only reads
    // the stage's name here, and one that does not skips the row.
    checks.push_back(controls("pipeline-of-a-mesh-stage-ignores-its-vertex-input-state", meshShaderDevice(),
        pipelineLayout(),
        [outOfLimits](Stream& s, const Limits& l, bool) {
            GraphicsSpec spec = outOfLimits(l);
            spec.meshStage = true;
            encodeCreateGraphicsPipeline(s, deviceId, spec, validId);
        }));
    return checks;
}

// ---------------------------------------------------------------- specialization

std::vector<Check> specializationChecks()
{
    std::vector<Check> checks;
    const SpecializationSpec fits {{{0, 4}, {12, 4}}, 16};
    const auto compute = [](const SpecializationSpec& spec) -> Call {
        return [spec](Stream& s, const Limits&, bool reply) {
            encodeCreateComputePipeline(s, deviceId, spec, layoutId, validId, reply);
        };
    };
    const auto invalidCompute = [](const SpecializationSpec& spec) -> Call {
        return [spec](Stream& s, const Limits&, bool) {
            encodeCreateComputePipeline(s, deviceId, spec, layoutId, invalidId);
        };
    };
    const auto graphics = [](const SpecializationSpec& spec) -> Call {
        return [spec](Stream& s, const Limits&, bool reply) {
            GraphicsSpec pipeline = basePipeline();
            pipeline.specialization = spec;
            encodeCreateGraphicsPipeline(s, deviceId, pipeline, validId, reply);
        };
    };
    const auto invalidGraphics = [](const SpecializationSpec& spec) -> Call {
        return [spec](Stream& s, const Limits&, bool) {
            GraphicsSpec pipeline = basePipeline();
            pipeline.specialization = spec;
            encodeCreateGraphicsPipeline(s, deviceId, pipeline, invalidId);
        };
    };

    struct Case {
        const char* what;
        const char* rule;
        SpecializationSpec invalid;
    };
    const Case cases[] = {
        {"an-entry-from-past-the-data", "VUID-VkSpecializationInfo-offset-00773", {{{16, 4}}, 16}},
        {"an-entry-from-a-wrapping-offset", "VUID-VkSpecializationInfo-offset-00773", {{{0xfffffffcU, 4}}, 16}},
        {"an-entry-that-ends-past-the-data", "VUID-VkSpecializationInfo-pMapEntries-00774", {{{12, 8}}, 16}},
        {"an-entry-whose-size-wraps", "VUID-VkSpecializationInfo-pMapEntries-00774", {{{4, 0xfffffffcU}}, 16}},
    };
    for (const Case& c : cases) {
        const std::string suffix = c.what;
        const auto name = [&suffix](const char* stage) {
            return keep(std::string(stage) + "-with-" + suffix);
        };
        checks.push_back({name("graphics-pipeline"), graphicsCommand, c.rule, renderingDevice(), pipelineLayout(),
            graphics(fits), invalidGraphics(c.invalid), true});
        checks.push_back({name("compute-pipeline"), "vkCreateComputePipelines", c.rule, plainDevice(), pipelineLayout(),
            compute(fits), invalidCompute(c.invalid), true});
    }
    // An entry that fills the data to its last byte is served.
    checks.push_back(controls("compute-pipeline-with-an-entry-to-the-last-byte-of-the-data-is-served", plainDevice(),
        pipelineLayout(), compute({{{12, 4}}, 16})));
    return checks;
}

// ---------------------------------------------------------------- render pass

Check renderPassCheck(const char* name, bool version2, const char* rule, const DeviceExtras& device,
    std::function<RenderPassSpec(const Limits&)> valid, std::function<RenderPassSpec(const Limits&)> invalid,
    bool succeeds = true)
{
    return {name, version2 ? "vkCreateRenderPass2" : "vkCreateRenderPass", rule, device, nullptr,
        [valid, version2](Stream& s, const Limits& l, bool reply) {
            encodeCreateRenderPass(s, deviceId, valid(l), version2, validId, reply);
        },
        [invalid, version2](Stream& s, const Limits& l, bool) {
            encodeCreateRenderPass(s, deviceId, invalid(l), version2, invalidId);
        },
        succeeds};
}

// A subpass with the references the row changes.
SubpassSpec subpassOf(std::vector<std::uint32_t> inputs, std::vector<std::uint32_t> colors,
    std::vector<std::uint32_t> resolves = {}, std::optional<std::uint32_t> depth = std::nullopt,
    std::vector<std::uint32_t> preserves = {})
{
    SubpassSpec subpass;
    subpass.inputs = std::move(inputs);
    subpass.colors = std::move(colors);
    subpass.resolves = std::move(resolves);
    subpass.depth = depth;
    subpass.preserves = std::move(preserves);
    return subpass;
}

RenderPassSpec passOf(std::uint32_t attachments, SubpassSpec subpass)
{
    RenderPassSpec spec;
    spec.attachments = attachments;
    spec.subpasses = {std::move(subpass)};
    return spec;
}

std::vector<Check> renderPassChecks()
{
    std::vector<Check> checks;
    const DeviceExtras plain = plainDevice();
    const DeviceExtras multiview = plainDevice();
    const std::uint32_t unused = VK_ATTACHMENT_UNUSED;

    for (const bool v2 : {false, true}) {
        const std::string version = v2 ? "render-pass-2" : "render-pass";
        const auto named = [&version](const char* what) { return keep(version + "-" + what); };
        const char* attachmentRule = v2 ? "VUID-VkRenderPassCreateInfo2-attachment-03051"
                                        : "VUID-VkRenderPassCreateInfo-attachment-00834";
        const char* unusedPreserveRule = v2 ? "VUID-VkSubpassDescription2-attachment-03073"
                                            : "VUID-VkSubpassDescription-attachment-00853";
        const char* inputsRule = v2 ? "VUID-VkSubpassDescription2-inputAttachmentCount-12293"
                                    : "VUID-VkSubpassDescription-inputAttachmentCount-12293";
        const char* colorsRule = v2 ? "VUID-VkSubpassDescription2-colorAttachmentCount-00845"
                                    : "VUID-VkSubpassDescription-colorAttachmentCount-00845";
        const char* srcRule = v2 ? "VUID-VkRenderPassCreateInfo2-srcSubpass-02526"
                                 : "VUID-VkRenderPassCreateInfo-pDependencies-06866";
        const char* dstRule = v2 ? "VUID-VkRenderPassCreateInfo2-dstSubpass-02527"
                                 : "VUID-VkRenderPassCreateInfo-pDependencies-06867";
        const char* srcLocalRule = v2 ? "VUID-VkSubpassDependency2-dependencyFlags-03090"
                                      : "VUID-VkSubpassDependency-dependencyFlags-02520";
        const char* dstLocalRule = v2 ? "VUID-VkSubpassDependency2-dependencyFlags-03091"
                                      : "VUID-VkSubpassDependency-dependencyFlags-02521";

        checks.push_back(renderPassCheck(named("without-subpasses"), v2,
            v2 ? "VUID-VkRenderPassCreateInfo2-subpassCount-arraylength"
               : "VUID-VkRenderPassCreateInfo-subpassCount-arraylength", plain,
            [](const Limits&) { return RenderPassSpec {}; },
            [](const Limits&) { RenderPassSpec spec; spec.subpasses = {}; return spec; }));
        checks.push_back(renderPassCheck(named("with-more-input-attachments-than-a-stage-binds"), v2, inputsRule, plain,
            [unused](const Limits& l) {
                return passOf(1, subpassOf(std::vector<std::uint32_t>(l.maxPerStageDescriptorInputAttachments, unused), {0}));
            },
            [unused](const Limits& l) {
                return passOf(1, subpassOf(std::vector<std::uint32_t>(over(l.maxPerStageDescriptorInputAttachments), unused), {0}));
            }));
        checks.push_back(renderPassCheck(named("with-more-colour-attachments-than-the-device-has"), v2, colorsRule, plain,
            [](const Limits& l) { return passOf(1, subpassOf({}, std::vector<std::uint32_t>(l.maxColorAttachments, VK_ATTACHMENT_UNUSED))); },
            [](const Limits& l) { return passOf(1, subpassOf({}, std::vector<std::uint32_t>(over(l.maxColorAttachments), VK_ATTACHMENT_UNUSED))); }));
        checks.push_back(renderPassCheck(named("with-an-input-attachment-past-the-last"), v2, attachmentRule, plain,
            [](const Limits&) { return passOf(2, subpassOf({1}, {0})); },
            [](const Limits&) { return passOf(2, subpassOf({2}, {0})); }));
        checks.push_back(renderPassCheck(named("with-a-colour-attachment-past-the-last"), v2, attachmentRule, plain,
            [](const Limits&) { return passOf(2, subpassOf({}, {1})); },
            [](const Limits&) { return passOf(2, subpassOf({}, {2})); }));
        checks.push_back(renderPassCheck(named("with-a-resolve-attachment-past-the-last"), v2, attachmentRule, plain,
            [](const Limits&) { return passOf(2, subpassOf({}, {0}, {1})); },
            [](const Limits&) { return passOf(2, subpassOf({}, {0}, {2})); }));
        checks.push_back(renderPassCheck(named("with-a-depth-attachment-past-the-last"), v2, attachmentRule, plain,
            [](const Limits&) {
                RenderPassSpec spec = passOf(2, subpassOf({}, {0}, {}, 1));
                spec.formats = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT};
                return spec;
            },
            [](const Limits&) { return passOf(2, subpassOf({}, {0}, {}, 2)); }));
        checks.push_back(renderPassCheck(named("with-a-preserve-attachment-past-the-last"), v2, attachmentRule, plain,
            [](const Limits&) { return passOf(2, subpassOf({}, {0}, {}, std::nullopt, {1})); },
            [](const Limits&) { return passOf(2, subpassOf({}, {0}, {}, std::nullopt, {2})); }));
        // A preserve attachment names an attachment: the unused value is not one.
        checks.push_back(renderPassCheck(named("with-an-unused-preserve-attachment"), v2, unusedPreserveRule, plain,
            [](const Limits&) { return passOf(2, subpassOf({}, {0}, {}, std::nullopt, {1})); },
            [](const Limits&) { return passOf(2, subpassOf({}, {0}, {}, std::nullopt, {VK_ATTACHMENT_UNUSED})); }));
        checks.push_back(renderPassCheck(named("with-a-dependency-from-a-subpass-past-the-last"), v2, srcRule, plain,
            [](const Limits&) { RenderPassSpec spec; spec.dependencies = {{VK_SUBPASS_EXTERNAL, 0, 0}}; return spec; },
            [](const Limits&) { RenderPassSpec spec; spec.dependencies = {{1, 0, 0}}; return spec; }));
        checks.push_back(renderPassCheck(named("with-a-dependency-to-a-subpass-past-the-last"), v2, dstRule, plain,
            [](const Limits&) { RenderPassSpec spec; spec.dependencies = {{0, VK_SUBPASS_EXTERNAL, 0}}; return spec; },
            [](const Limits&) { RenderPassSpec spec; spec.dependencies = {{VK_SUBPASS_EXTERNAL, 1, 0}}; return spec; }));
        checks.push_back(renderPassCheck(named("with-a-view-local-dependency-from-the-external-subpass"), v2, srcLocalRule, multiview,
            [](const Limits&) { RenderPassSpec spec; spec.dependencies = {{VK_SUBPASS_EXTERNAL, 0, 0}}; return spec; },
            [](const Limits&) {
                RenderPassSpec spec;
                spec.dependencies = {{VK_SUBPASS_EXTERNAL, 0, VK_DEPENDENCY_VIEW_LOCAL_BIT}};
                return spec;
            }));
        checks.push_back(renderPassCheck(named("with-a-view-local-dependency-to-the-external-subpass"), v2, dstLocalRule, multiview,
            [](const Limits&) { RenderPassSpec spec; spec.dependencies = {{0, VK_SUBPASS_EXTERNAL, 0}}; return spec; },
            [](const Limits&) {
                RenderPassSpec spec;
                spec.dependencies = {{0, VK_SUBPASS_EXTERNAL, VK_DEPENDENCY_VIEW_LOCAL_BIT}};
                return spec;
            }));
    }

    // A dependency of a subpass on itself names no external subpass, and is view
    // local without a multiview chain: the specification allows it, and the
    // dependency reaches the driver unchanged.
    for (const bool v2 : {false, true}) {
        checks.push_back(controls(v2 ? "render-pass-2-with-a-view-local-dependency-of-a-subpass-on-itself-is-served"
                                     : "render-pass-with-a-view-local-dependency-of-a-subpass-on-itself-is-served",
            plain, nullptr,
            [v2](Stream& s, const Limits&, bool reply) {
                RenderPassSpec spec;
                spec.dependencies = {{0, 0, VK_DEPENDENCY_VIEW_LOCAL_BIT | VK_DEPENDENCY_BY_REGION_BIT}};
                encodeCreateRenderPass(s, deviceId, spec, v2, validId, reply);
            }, true));
    }

    // The unused value names no attachment in any array that takes it.
    for (const bool v2 : {false, true}) {
        checks.push_back(controls(v2 ? "render-pass-2-with-an-unused-reference-in-every-array-is-served"
                                     : "render-pass-with-an-unused-reference-in-every-array-is-served",
            plain, nullptr,
            [v2](Stream& s, const Limits&, bool reply) {
                const std::uint32_t none = VK_ATTACHMENT_UNUSED;
                encodeCreateRenderPass(s, deviceId, passOf(1, subpassOf({none}, {none}, {none}, none, {0})), v2,
                    validId, reply);
            }, true));
    }

    // Depth and stencil resolve, which only version 2 has.
    const auto resolvePass = [](std::optional<std::uint32_t> depth, std::uint32_t resolve) {
        RenderPassSpec spec = passOf(2, subpassOf({}, {}, {}, depth));
        spec.subpasses[0].depthResolve = resolve;
        spec.formats = {VK_FORMAT_D32_SFLOAT, VK_FORMAT_D32_SFLOAT};
        spec.samples = {VK_SAMPLE_COUNT_4_BIT, VK_SAMPLE_COUNT_1_BIT};
        return spec;
    };
    checks.push_back(renderPassCheck("render-pass-2-with-a-depth-resolve-attachment-past-the-last", true,
        "VUID-VkRenderPassCreateInfo2-pSubpasses-06473", plainDevice(),
        [resolvePass](const Limits&) { return resolvePass(0, 1); },
        [resolvePass](const Limits&) { return resolvePass(0, 2); }, false));
    checks.push_back(renderPassCheck("render-pass-2-with-a-depth-resolve-and-no-depth-attachment", true,
        "VUID-VkSubpassDescriptionDepthStencilResolve-pDepthStencilResolveAttachment-03177", plainDevice(),
        [resolvePass](const Limits&) { return resolvePass(0, 1); },
        [resolvePass](const Limits&) { return resolvePass(std::nullopt, 1); }, false));
    // No resolve attachment at all is served, with or without a depth attachment.
    checks.push_back(controls("render-pass-2-with-an-unused-depth-resolve-attachment-is-served", plainDevice(), nullptr,
        [](Stream& s, const Limits&, bool reply) {
            RenderPassSpec spec = passOf(1, subpassOf({}, {0}));
            spec.subpasses[0].depthResolve = VK_ATTACHMENT_UNUSED;
            encodeCreateRenderPass(s, deviceId, spec, true, validId, reply);
        }));

    // The chains of the first version's create info.
    checks.push_back(renderPassCheck("render-pass-with-multiview-view-masks-for-other-subpasses", false,
        "VUID-VkRenderPassCreateInfo-pNext-01928", plainDevice(),
        [](const Limits&) { RenderPassSpec spec; spec.multiview = std::make_pair(1U, 0U); return spec; },
        [](const Limits&) { RenderPassSpec spec; spec.multiview = std::make_pair(2U, 0U); return spec; }));
    // A multiview structure that names no subpasses or no dependencies names as many as the pass has.
    checks.push_back(controls("render-pass-with-a-multiview-structure-of-no-dependencies-is-served", plainDevice(), nullptr,
        [](Stream& s, const Limits&, bool reply) {
            RenderPassSpec spec;
            spec.dependencies = {{VK_SUBPASS_EXTERNAL, 0, 0}};
            spec.multiview = std::make_pair(1U, 0U);
            encodeCreateRenderPass(s, deviceId, spec, false, validId, reply);
        }));
    checks.push_back(renderPassCheck("render-pass-with-multiview-view-offsets-for-other-dependencies", false,
        "VUID-VkRenderPassCreateInfo-pNext-01929", plainDevice(),
        [](const Limits&) {
            RenderPassSpec spec;
            spec.dependencies = {{VK_SUBPASS_EXTERNAL, 0, 0}};
            spec.multiview = std::make_pair(0U, 1U);
            return spec;
        },
        [](const Limits&) {
            RenderPassSpec spec;
            spec.dependencies = {{VK_SUBPASS_EXTERNAL, 0, 0}};
            spec.multiview = std::make_pair(0U, 2U);
            return spec;
        }));
    checks.push_back(renderPassCheck("render-pass-with-an-input-aspect-of-a-subpass-past-the-last", false,
        "VUID-VkRenderPassCreateInfo-pNext-01926", plainDevice(),
        [](const Limits&) {
            RenderPassSpec spec = passOf(2, subpassOf({1}, {0}));
            spec.aspect = std::make_pair(0U, 0U);
            return spec;
        },
        [](const Limits&) {
            RenderPassSpec spec = passOf(2, subpassOf({1}, {0}));
            spec.aspect = std::make_pair(1U, 0U);
            return spec;
        }));
    checks.push_back(renderPassCheck("render-pass-with-an-input-aspect-of-an-input-attachment-past-the-last", false,
        "VUID-VkRenderPassCreateInfo-pNext-01927", plainDevice(),
        [](const Limits&) {
            RenderPassSpec spec = passOf(2, subpassOf({1}, {0}));
            spec.aspect = std::make_pair(0U, 0U);
            return spec;
        },
        [](const Limits&) {
            RenderPassSpec spec = passOf(2, subpassOf({1}, {0}));
            spec.aspect = std::make_pair(0U, 1U);
            return spec;
        }));

    // A structure that the chain names twice.
    checks.push_back(renderPassCheck("render-pass-with-two-multiview-structures", false,
        "VUID-VkRenderPassCreateInfo-sType-unique", plainDevice(),
        [](const Limits&) { RenderPassSpec spec; spec.multiview = std::make_pair(1U, 0U); return spec; },
        [](const Limits&) {
            RenderPassSpec spec;
            spec.multiview = std::make_pair(1U, 0U);
            spec.repeatMultiview = true;
            return spec;
        }));
    checks.push_back(renderPassCheck("render-pass-2-with-two-depth-resolve-structures", true,
        "VUID-VkSubpassDescription2-sType-unique", plainDevice(),
        [resolvePass](const Limits&) { return resolvePass(0, 1); },
        [resolvePass](const Limits&) {
            RenderPassSpec spec = resolvePass(0, 1);
            spec.subpasses[0].repeatDepthResolve = true;
            return spec;
        }, false));

    // The shading rate attachment is a reference to an attachment of the pass, or none.
    const auto shadingPass = [](std::uint32_t attachment) {
        RenderPassSpec spec = passOf(2, subpassOf({}, {0}));
        spec.formats = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8_UINT};
        spec.subpasses[0].shadingRate = attachment;
        return spec;
    };
    checks.push_back(renderPassCheck("render-pass-2-with-a-shading-rate-attachment-past-the-last", true,
        "VkAttachmentReference2 attachment names an attachment of the render pass, or none", shadingRateDevice(),
        [shadingPass](const Limits&) { return shadingPass(1); },
        [shadingPass](const Limits&) { return shadingPass(2); }, false));
    checks.push_back(controls("render-pass-2-with-an-unused-shading-rate-attachment-is-served", shadingRateDevice(), nullptr,
        [shadingPass](Stream& s, const Limits&, bool reply) {
            encodeCreateRenderPass(s, deviceId, shadingPass(VK_ATTACHMENT_UNUSED), true, validId, reply);
        }));
    checks.push_back(controls("render-pass-2-with-a-shading-rate-structure-of-no-attachment-is-served", shadingRateDevice(), nullptr,
        [](Stream& s, const Limits&, bool reply) {
            RenderPassSpec spec = passOf(1, subpassOf({}, {0}));
            spec.subpasses[0].shadingRateNone = true;
            encodeCreateRenderPass(s, deviceId, spec, true, validId, reply);
        }));
    return checks;
}

// ---------------------------------------------------------------- image view

// An image of four mip levels and four layers.
ImageSpec layeredImage()
{
    ImageSpec spec;
    spec.mipLevels = 4;
    spec.arrayLayers = 4;
    return spec;
}

// A three-dimensional image of four slices at the first level, which views of 2D
// array type may name as layers.
ImageSpec sliceableImage(std::uint32_t mips)
{
    ImageSpec spec;
    spec.type = VK_IMAGE_TYPE_3D;
    spec.depth = 4;
    spec.mipLevels = mips;
    spec.flags = VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    spec.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    return spec;
}

// A three-dimensional image of four slices that a sliced view names.
ImageSpec slicedImage(std::uint32_t mips)
{
    ImageSpec spec;
    spec.type = VK_IMAGE_TYPE_3D;
    spec.depth = 4;
    spec.mipLevels = mips;
    spec.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    return spec;
}

// A three-dimensional image of four slices at the first level that is made for views of 2D type
// alone: it is not made for views of 2D array type.
ImageSpec viewCompatibleImage(std::uint32_t mips)
{
    ImageSpec spec;
    spec.type = VK_IMAGE_TYPE_3D;
    spec.depth = 4;
    spec.mipLevels = mips;
    spec.flags = VK_IMAGE_CREATE_2D_VIEW_COMPATIBLE_BIT_EXT;
    spec.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    return spec;
}

Check viewCheck(const char* name, const char* rule, ViewSpec valid, ViewSpec invalid,
    ImageSpec image = layeredImage(), DeviceExtras device = plainDevice())
{
    return {name, "vkCreateImageView", rule, std::move(device),
        // An image, bound to memory.
        [image](Session& session, const Limits& limits) { imageWithView(image)(session, limits); },
        [valid](Stream& s, const Limits&, bool reply) {
            encodeCreateImageView(s, deviceId, imageId, valid, validId, reply);
        },
        [invalid](Stream& s, const Limits&, bool) {
            encodeCreateImageView(s, deviceId, imageId, invalid, invalidId);
        },
        true};
}

std::vector<Check> imageViewChecks()
{
    std::vector<Check> checks;
    const auto layers = [](std::uint32_t baseMip, std::uint32_t levels, std::uint32_t baseLayer, std::uint32_t count) {
        ViewSpec view;
        view.type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        view.baseMip = baseMip; view.levels = levels;
        view.baseLayer = baseLayer; view.layers = count;
        return view;
    };
    const auto aspects = [](std::uint32_t mask) {
        ViewSpec view;
        view.type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        view.aspects = mask;
        return view;
    };
    checks.push_back(viewCheck("image-view-of-colour-and-a-plane", "VUID-VkImageSubresourceRange-aspectMask-01670",
        aspects(VK_IMAGE_ASPECT_COLOR_BIT), aspects(VK_IMAGE_ASPECT_COLOR_BIT | VK_IMAGE_ASPECT_PLANE_0_BIT)));
    checks.push_back(viewCheck("image-view-of-two-planes", "VUID-VkImageViewCreateInfo-subresourceRange-07818",
        aspects(VK_IMAGE_ASPECT_COLOR_BIT), aspects(VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT)));
    checks.push_back(viewCheck("image-view-of-an-aspect-the-format-lacks", "VUID-VkImageViewCreateInfo-subresourceRange-09594",
        aspects(VK_IMAGE_ASPECT_COLOR_BIT), aspects(VK_IMAGE_ASPECT_DEPTH_BIT)));
    checks.push_back(viewCheck("image-view-from-a-mip-level-past-the-last", "VUID-VkImageViewCreateInfo-subresourceRange-01478",
        layers(3, 1, 0, 1), layers(4, 1, 0, 1)));
    checks.push_back(viewCheck("image-view-of-more-mip-levels-than-the-image-has", "VUID-VkImageViewCreateInfo-subresourceRange-01718",
        layers(0, 4, 0, 1), layers(0, 5, 0, 1)));
    checks.push_back(viewCheck("image-view-of-no-mip-levels", "VUID-VkImageSubresourceRange-levelCount-01720",
        layers(0, VK_REMAINING_MIP_LEVELS, 0, 1), layers(0, 0, 0, 1)));
    checks.push_back(viewCheck("image-view-of-mip-levels-whose-end-wraps", "VUID-VkImageViewCreateInfo-subresourceRange-01718",
        layers(3, 1, 0, 1), layers(3, 0xfffffffeU, 0, 1)));
    checks.push_back(viewCheck("image-view-from-a-layer-past-the-last", "VUID-VkImageViewCreateInfo-image-06724",
        layers(0, 1, 3, 1), layers(0, 1, 4, 1)));
    checks.push_back(viewCheck("image-view-of-more-layers-than-the-image-has", "VUID-VkImageViewCreateInfo-subresourceRange-06725",
        layers(0, 1, 0, 4), layers(0, 1, 0, 5)));
    checks.push_back(viewCheck("image-view-of-no-layers", "VUID-VkImageSubresourceRange-layerCount-01721",
        layers(0, 1, 0, VK_REMAINING_ARRAY_LAYERS), layers(0, 1, 0, 0)));
    checks.push_back(viewCheck("image-view-of-layers-whose-end-wraps", "VUID-VkImageViewCreateInfo-subresourceRange-06725",
        layers(0, 1, 3, 1), layers(0, 1, 3, 0xfffffffeU)));
    // The slices of a three-dimensional image are the layers of a view of 2D array type: the image has one
    // array layer and four slices, and a view of all four is valid.
    for (const auto& [name, view] : {
             std::pair<const char*, ViewSpec> {"image-view-of-all-the-slices-of-a-3d-image-is-served", layers(0, 1, 0, 4)},
             std::pair<const char*, ViewSpec> {"image-view-of-the-last-slice-of-a-3d-image-is-served", layers(0, 1, 3, 1)}}) {
        checks.push_back(controls(name, plainDevice(),
            [](Session& session, const Limits& limits) {
                ImageSpec spec;
                spec.type = VK_IMAGE_TYPE_3D;
                spec.depth = 4;
                spec.flags = VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
                spec.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
                imageWithView(spec)(session, limits);
            },
            [view](Stream& s, const Limits&, bool reply) {
                encodeCreateImageView(s, deviceId, imageId, view, validId, reply);
            },
            true));
    }

    // A view of no aspect.
    checks.push_back(viewCheck("image-view-of-no-aspects", "VkImageSubresourceRange aspectMask must not be 0",
        aspects(VK_IMAGE_ASPECT_COLOR_BIT), aspects(0)));

    // The colour aspect is the whole of an image of a multi-planar format, which a view of it names
    // through a conversion.
    checks.push_back(controls("image-view-of-colour-of-a-multi-planar-image-is-served", ycbcrConversionDevice(),
        multiPlanarImage(VK_FORMAT_G8_B8R8_2PLANE_420_UNORM),
        [](Stream& s, const Limits&, bool reply) {
            ViewSpec view;
            view.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
            view.conversion = conversionId;
            encodeCreateImageView(s, deviceId, imageId, view, validId, reply);
        }, true));

    // A view of 2D array type of a three-dimensional image counts the depth at its
    // first mip level as layers: the image has two slices at the second level.
    const auto of3d = [](const char* name, const char* rule, ViewSpec valid, ViewSpec invalid, std::uint32_t mips = 1) {
        return viewCheck(name, rule, valid, invalid, sliceableImage(mips));
    };
    checks.push_back(of3d("image-view-from-a-slice-past-the-last", "VUID-VkImageViewCreateInfo-image-02724",
        layers(0, 1, 3, 1), layers(0, 1, 4, 1)));
    checks.push_back(of3d("image-view-of-more-layers-than-the-image-has-slices", "VUID-VkImageViewCreateInfo-subresourceRange-02725",
        layers(0, 1, 0, 4), layers(0, 1, 0, 5)));
    checks.push_back(of3d("image-view-of-no-slices", "VUID-VkImageSubresourceRange-layerCount-01721",
        layers(0, 1, 0, VK_REMAINING_ARRAY_LAYERS), layers(0, 1, 0, 0)));
    checks.push_back(of3d("image-view-of-slices-whose-end-wraps", "VUID-VkImageViewCreateInfo-subresourceRange-02725",
        layers(0, 1, 3, 1), layers(0, 1, 3, 0xfffffffeU)));
    checks.push_back(of3d("image-view-from-a-slice-past-the-last-of-the-second-mip-level",
        "VUID-VkImageViewCreateInfo-image-02724", layers(1, 1, 1, 1), layers(1, 1, 2, 1), 2));
    checks.push_back(of3d("image-view-of-more-layers-than-the-slices-of-the-second-mip-level",
        "VUID-VkImageViewCreateInfo-subresourceRange-02725", layers(1, 1, 0, 2), layers(1, 1, 0, 3), 2));

    // A 3D image made for views of 2D type alone has slices a view of 2D type names one of, of the
    // depth at the level the view starts at; a view of 2D array type of it is not valid.
    const auto sliceView = [](std::uint32_t baseMip, std::uint32_t levels, std::uint32_t slice, std::uint32_t count) {
        ViewSpec view;
        view.type = VK_IMAGE_VIEW_TYPE_2D;
        view.baseMip = baseMip; view.levels = levels;
        view.baseLayer = slice; view.layers = count;
        return view;
    };
    const auto of2dView = [](const char* name, const char* rule, ViewSpec valid, ViewSpec invalid,
                              std::uint32_t mips = 1) {
        return viewCheck(name, rule, valid, invalid, viewCompatibleImage(mips), view2dOf3dDevice());
    };
    constexpr const char* sliceRule =
        "VkImageViewCreateInfo baseArrayLayer of a 2D view of a 3D image names a slice of the image";
    checks.push_back(of2dView("2d-view-of-a-3d-image-from-a-slice-past-the-last", sliceRule,
        sliceView(0, 1, 3, 1), sliceView(0, 1, 4, 1)));
    checks.push_back(of2dView("2d-view-of-a-3d-image-from-a-slice-past-the-last-of-the-second-mip-level", sliceRule,
        sliceView(1, 1, 1, 1), sliceView(1, 1, 2, 1), 2));
    checks.push_back(of2dView("2d-view-of-a-3d-image-of-no-slices", "VUID-VkImageSubresourceRange-layerCount-01721",
        sliceView(0, 1, 0, 1), sliceView(0, 1, 0, 0)));
    checks.push_back(of2dView("2d-view-of-a-3d-image-of-two-slices", "VUID-VkImageViewCreateInfo-imageViewType-04973",
        sliceView(0, 1, 0, 1), sliceView(0, 1, 0, 2)));
    checks.push_back(of2dView("2d-view-of-a-3d-image-of-more-slices-than-it-has", "VUID-VkImageViewCreateInfo-imageViewType-04973",
        sliceView(0, 1, 0, 1), sliceView(0, 1, 0, 5)));
    checks.push_back(of2dView("2d-array-view-of-a-3d-image-made-for-2d-views-alone", "VUID-VkImageViewCreateInfo-image-06723",
        sliceView(0, 1, 0, 1), layers(0, 1, 0, 1)));
    checks.push_back(of2dView("2d-view-of-a-3d-image-of-two-mip-levels", "VUID-VkImageViewCreateInfo-image-04970",
        sliceView(0, 1, 0, 1), sliceView(0, 2, 0, 1), 2));
    checks.push_back(of2dView("2d-view-of-the-remaining-mip-levels-of-a-3d-image", "VUID-VkImageViewCreateInfo-image-04970",
        sliceView(1, VK_REMAINING_MIP_LEVELS, 0, 1), sliceView(0, VK_REMAINING_MIP_LEVELS, 0, 1), 2));
    // The levels of a view of 2D array type of an image made for it are counted the same way.
    checks.push_back(of3d("2d-array-view-of-a-3d-image-of-two-mip-levels", "VUID-VkImageViewCreateInfo-image-04970",
        layers(0, 1, 0, 1), layers(0, 2, 0, 1), 2));
    // A view of the last slice of the first and of the second level is served, and so is one of the
    // slices that remain from the last slice of the first.
    checks.push_back(controls("2d-view-of-the-last-slice-of-a-3d-image-is-served", view2dOf3dDevice(),
        [](Session& session, const Limits& limits) { imageWithView(viewCompatibleImage(2))(session, limits); },
        [sliceView](Stream& s, const Limits&, bool reply) {
            encodeCreateImageView(s, deviceId, imageId, sliceView(0, 1, 3, 1), validId, reply);
        }, true));
    checks.push_back(controls("2d-view-of-the-last-slice-of-the-second-mip-level-is-served", view2dOf3dDevice(),
        [](Session& session, const Limits& limits) { imageWithView(viewCompatibleImage(2))(session, limits); },
        [sliceView](Stream& s, const Limits&, bool reply) {
            encodeCreateImageView(s, deviceId, imageId, sliceView(1, 1, 1, 1), validId, reply);
        }, true));
    checks.push_back(controls("2d-view-of-the-last-slice-through-the-remaining-count-is-served", view2dOf3dDevice(),
        [](Session& session, const Limits& limits) { imageWithView(viewCompatibleImage(1))(session, limits); },
        [sliceView](Stream& s, const Limits&, bool reply) {
            encodeCreateImageView(s, deviceId, imageId, sliceView(0, VK_REMAINING_MIP_LEVELS, 3, VK_REMAINING_ARRAY_LAYERS),
                validId, reply);
        }, true));

    // A sliced view names slices of the depth at the level it starts at.
    const auto sliceOf = [](std::uint32_t baseMip, std::uint32_t offset, std::uint32_t count) {
        ViewSpec view;
        view.type = VK_IMAGE_VIEW_TYPE_3D;
        view.baseMip = baseMip;
        view.sliced = std::make_pair(offset, count);
        return view;
    };
    const auto sliced = [](const char* name, const char* rule, ViewSpec valid, ViewSpec invalid,
                            std::uint32_t mips = 1) {
        return viewCheck(name, rule, valid, invalid, slicedImage(mips), slicedViewDevice());
    };
    checks.push_back(sliced("sliced-image-view-from-a-slice-past-the-last",
        "VUID-VkImageViewSlicedCreateInfoEXT-sliceOffset-07867", sliceOf(0, 3, 1), sliceOf(0, 4, 1)));
    checks.push_back(sliced("sliced-image-view-from-a-slice-past-the-last-of-the-second-mip-level",
        "VUID-VkImageViewSlicedCreateInfoEXT-sliceOffset-07867", sliceOf(1, 1, 1), sliceOf(1, 2, 1), 2));
    checks.push_back(sliced("sliced-image-view-of-more-slices-than-the-image-has",
        "VUID-VkImageViewSlicedCreateInfoEXT-sliceCount-07868", sliceOf(0, 0, 4), sliceOf(0, 0, 5)));
    checks.push_back(sliced("sliced-image-view-of-slices-that-end-past-the-image",
        "VUID-VkImageViewSlicedCreateInfoEXT-sliceCount-07868", sliceOf(0, 3, 1), sliceOf(0, 3, 2)));
    checks.push_back(sliced("sliced-image-view-of-no-slices",
        "VUID-VkImageViewSlicedCreateInfoEXT-sliceCount-07868", sliceOf(0, 0, 1), sliceOf(0, 0, 0)));
    checks.push_back(sliced("sliced-image-view-of-slices-whose-end-wraps",
        "VUID-VkImageViewSlicedCreateInfoEXT-sliceCount-07868", sliceOf(0, 3, 1), sliceOf(0, 3, 0xfffffffeU)));
    checks.push_back(sliced("image-view-with-two-sliced-structures", "VUID-VkImageViewCreateInfo-sType-unique",
        sliceOf(0, 0, 4), [sliceOf]() { ViewSpec view = sliceOf(0, 0, 4); view.repeatSliced = true; return view; }()));
    // The remaining slices are the ones from the offset on.
    checks.push_back(controls("sliced-image-view-of-the-remaining-slices-is-served", slicedViewDevice(),
        [](Session& session, const Limits& limits) { imageWithView(slicedImage(1))(session, limits); },
        [sliceOf](Stream& s, const Limits&, bool reply) {
            encodeCreateImageView(s, deviceId, imageId, sliceOf(0, 1, VK_REMAINING_3D_SLICES_EXT), validId, reply);
        }, true));
    return checks;
}

// ---------------------------------------------------------------- framebuffer

std::vector<Check> framebufferChecks()
{
    std::vector<Check> checks;
    // An image of as many layers as the device renders to, with a view of them all, and a render pass.
    const Fixture target = [](Session& session, const Limits& limits) {
        ImageSpec spec;
        spec.arrayLayers = std::min(limits.maxFramebufferLayers, limits.maxImageArrayLayers);
        imageWithView(spec)(session, limits);
        renderPassOnly()(session, limits);
    };
    constexpr const char* command = "vkCreateFramebuffer";
    checks.push_back({"framebuffer-of-no-layers", command, "VUID-VkFramebufferCreateInfo-layers-00889", plainDevice(),
        target,
        [](Stream& s, const Limits&, bool reply) { encodeFramebuffer(s, 1, validId, reply); },
        [](Stream& s, const Limits&, bool) { encodeFramebuffer(s, 0, invalidId); },
        true});
    checks.push_back({"framebuffer-of-more-layers-than-the-device-has", command,
        "VUID-VkFramebufferCreateInfo-layers-00890", plainDevice(), target,
        [](Stream& s, const Limits& l, bool reply) {
            encodeFramebuffer(s, std::min(l.maxFramebufferLayers, l.maxImageArrayLayers), validId, reply);
        },
        [](Stream& s, const Limits& l, bool) { encodeFramebuffer(s, over(l.maxFramebufferLayers), invalidId); },
        true});
    return checks;
}

// ---------------------------------------------------------------- recording

Check recordingCheck(const char* name, const char* command, const char* rule, const DeviceExtras& device,
    Fixture fixture, Call valid, Call invalid)
{
    return {name, command, rule, device, std::move(fixture), std::move(valid), std::move(invalid), false};
}

// The viewports, scissors and bindings of the controls and of the commands that
// break the rule.
std::vector<Check> viewportChecks()
{
    std::vector<Check> checks;
    const DeviceExtras multi = multiViewportDevice();
    checks.push_back(recordingCheck("set-viewport-past-the-last-viewport", "vkCmdSetViewport",
        "VUID-vkCmdSetViewport-firstViewport-01223", multi, recording(),
        [](Stream& s, const Limits& l, bool) { encodeSetViewports(s, commandBufferId, false, l.maxViewports - 1, 1); },
        [](Stream& s, const Limits& l, bool) { encodeSetViewports(s, commandBufferId, false, l.maxViewports - 1, 2); }));
    checks.push_back(recordingCheck("set-viewport-from-a-first-viewport-whose-end-wraps", "vkCmdSetViewport",
        "VUID-vkCmdSetViewport-firstViewport-01223", multi, recording(),
        [](Stream& s, const Limits& l, bool) { encodeSetViewports(s, commandBufferId, false, 0, l.maxViewports); },
        [](Stream& s, const Limits&, bool) { encodeSetViewports(s, commandBufferId, false, 0xffffffffU, 2); }));
    checks.push_back(recordingCheck("set-scissor-past-the-last-viewport", "vkCmdSetScissor",
        "VUID-vkCmdSetScissor-firstScissor-00592", multi, recording(),
        [](Stream& s, const Limits& l, bool) { encodeSetScissors(s, commandBufferId, false, l.maxViewports - 1, 1); },
        [](Stream& s, const Limits& l, bool) { encodeSetScissors(s, commandBufferId, false, l.maxViewports - 1, 2); }));
    checks.push_back(recordingCheck("set-scissor-from-a-first-scissor-whose-end-wraps", "vkCmdSetScissor",
        "VUID-vkCmdSetScissor-firstScissor-00592", multi, recording(),
        [](Stream& s, const Limits& l, bool) { encodeSetScissors(s, commandBufferId, false, 0, l.maxViewports); },
        [](Stream& s, const Limits&, bool) { encodeSetScissors(s, commandBufferId, false, 0xffffffffU, 2); }));
    const DeviceExtras counted = multiViewportDevice();
    checks.push_back(recordingCheck("set-viewport-with-count-of-more-viewports-than-the-device-has", "vkCmdSetViewportWithCount",
        "VUID-vkCmdSetViewportWithCount-viewportCount-03394", counted, recording(),
        [](Stream& s, const Limits& l, bool) { encodeSetViewports(s, commandBufferId, true, 0, l.maxViewports); },
        [](Stream& s, const Limits& l, bool) { encodeSetViewports(s, commandBufferId, true, 0, over(l.maxViewports)); }));
    checks.push_back(recordingCheck("set-scissor-with-count-of-more-scissors-than-the-device-has", "vkCmdSetScissorWithCount",
        "VUID-vkCmdSetScissorWithCount-scissorCount-03397", counted, recording(),
        [](Stream& s, const Limits& l, bool) { encodeSetScissors(s, commandBufferId, true, 0, l.maxViewports); },
        [](Stream& s, const Limits& l, bool) { encodeSetScissors(s, commandBufferId, true, 0, over(l.maxViewports)); }));
    // The first viewport alone is served, with and without a count.
    checks.push_back(controls("set-the-first-viewport-is-served", multi, recording(),
        [](Stream& s, const Limits&, bool) { encodeSetViewports(s, commandBufferId, false, 0, 1); }));
    checks.push_back(controls("set-viewport-with-count-of-the-first-viewport-is-served", counted, recording(),
        [](Stream& s, const Limits&, bool) { encodeSetViewports(s, commandBufferId, true, 0, 1); }));
    return checks;
}

std::vector<Check> vertexBufferChecks()
{
    std::vector<Check> checks;
    const auto fixture = all({vertexBuffer(), recording()});
    const struct {
        const char* name;
        const char* command;
        const char* rule;
        int form;
        DeviceExtras device;
    } forms[] = {
        {"bind-vertex-buffers", "vkCmdBindVertexBuffers", "VUID-vkCmdBindVertexBuffers-firstBinding-00625", 1, plainDevice()},
        {"bind-vertex-buffers-2", "vkCmdBindVertexBuffers2", "VUID-vkCmdBindVertexBuffers2-firstBinding-03356", 2,
            vertexBuffers2Device()},
        {"bind-vertex-buffers-3", "vkCmdBindVertexBuffers3KHR", "VUID-vkCmdBindVertexBuffers3KHR-firstBinding-13071", 3,
            vertexBuffers3Device()},
    };
    for (const auto& form : forms) {
        const int kind = form.form;
        const std::string name = form.name;
        checks.push_back(recordingCheck(keep(name + "-past-the-last-binding"), form.command, form.rule,
            form.device, fixture,
            [kind](Stream& s, const Limits& l, bool) {
                encodeBindVertexBuffers(s, commandBufferId, kind, l.maxVertexInputBindings - 1, 1, bufferId);
            },
            [kind](Stream& s, const Limits& l, bool) {
                encodeBindVertexBuffers(s, commandBufferId, kind, l.maxVertexInputBindings - 1, 2, bufferId);
            }));
        checks.push_back(recordingCheck(keep(name + "-from-a-first-binding-whose-end-wraps"),
            form.command, form.rule, form.device, fixture,
            [kind](Stream& s, const Limits& l, bool) {
                encodeBindVertexBuffers(s, commandBufferId, kind, 0, l.maxVertexInputBindings, bufferId);
            },
            [kind](Stream& s, const Limits&, bool) {
                encodeBindVertexBuffers(s, commandBufferId, kind, 0xffffffffU, 2, bufferId);
            }));
    }

    // The strides of the binds that carry them: the second form names them in an
    // array that it may leave out, and the third sets the stride of a binding
    // only when it says so.
    checks.push_back(recordingCheck("bind-vertex-buffers-2-with-a-stride-past-the-largest", "vkCmdBindVertexBuffers2",
        "VUID-vkCmdBindVertexBuffers2-pStrides-03362", vertexBuffers2Device(), fixture,
        [](Stream& s, const Limits& l, bool) {
            encodeBindVertexBuffers(s, commandBufferId, 2, 0, 1, bufferId, l.maxVertexInputBindingStride);
        },
        [](Stream& s, const Limits& l, bool) {
            encodeBindVertexBuffers(s, commandBufferId, 2, 0, 1, bufferId, over(l.maxVertexInputBindingStride));
        }));
    checks.push_back(recordingCheck("bind-vertex-buffers-3-with-a-stride-past-the-largest", "vkCmdBindVertexBuffers3KHR",
        "VUID-VkBindVertexBuffer3InfoKHR-setStride-13126", vertexBuffers3Device(), fixture,
        [](Stream& s, const Limits& l, bool) {
            encodeBindVertexBuffers(s, commandBufferId, 3, 0, 1, bufferId, l.maxVertexInputBindingStride);
        },
        [](Stream& s, const Limits& l, bool) {
            encodeBindVertexBuffers(s, commandBufferId, 3, 0, 1, bufferId, over(l.maxVertexInputBindingStride));
        }));
    checks.push_back(controls("bind-vertex-buffers-2-without-strides-is-served", vertexBuffers2Device(), fixture,
        [](Stream& s, const Limits&, bool) { encodeBindVertexBuffers(s, commandBufferId, 2, 0, 1, bufferId); }));
    checks.push_back(controls("bind-vertex-buffers-3-with-a-stride-it-does-not-set-is-served", vertexBuffers3Device(),
        fixture,
        [](Stream& s, const Limits&, bool) {
            encodeBindVertexBuffers(s, commandBufferId, 3, 0, 1, bufferId, 0xffffffffffffffffULL, false);
        }));
    return checks;
}

// ---------------------------------------------------------------- descriptor set binds and pushes

std::vector<Check> descriptorSetBindChecks()
{
    std::vector<Check> checks;
    const auto bindSets = [](Stream& s, bool version2, std::uint32_t first, std::uint32_t count) {
        std::vector<std::uint64_t> sets;
        for (std::uint32_t i = 0; i < count; ++i)
            sets.push_back(validSetId + (i & 1));
        encodeBindDescriptorSets(s, commandBufferId, version2, layoutId, first, sets);
    };
    for (const bool v2 : {false, true}) {
        const DeviceExtras bindDevice = v2 ? descriptorSets2Device() : plainDevice();
        const DeviceExtras pushDevice = v2 ? descriptorSets2Device() : pushDescriptorDevice();
        const char* bindCommand = v2 ? "vkCmdBindDescriptorSets2" : "vkCmdBindDescriptorSets";
        const char* pushCommand = v2 ? "vkCmdPushDescriptorSet2" : "vkCmdPushDescriptorSet";
        const char* bindRule = v2 ? "VUID-VkBindDescriptorSetsInfo-firstSet-00360"
                                  : "VUID-vkCmdBindDescriptorSets-firstSet-00360";
        const char* pushRule = v2 ? "VUID-VkPushDescriptorSetInfo-set-00364" : "VUID-vkCmdPushDescriptorSet-set-00364";
        const std::string version = v2 ? "bind-descriptor-sets-2" : "bind-descriptor-sets";
        // The last two sets the device binds.
        const Call atLimit = [v2, bindSets](Stream& s, const Limits& l, bool) {
            bindSets(s, v2, l.maxBoundDescriptorSets - 2, 2);
        };
        checks.push_back(recordingCheck(keep(version + "-past-the-last-set"), bindCommand, bindRule, bindDevice,
            setsToBind(), atLimit,
            [v2, bindSets](Stream& s, const Limits& l, bool) { bindSets(s, v2, l.maxBoundDescriptorSets - 2, 3); }));
        checks.push_back(recordingCheck(keep(version + "-from-a-first-set-whose-end-wraps"), bindCommand, bindRule,
            bindDevice, setsToBind(), atLimit,
            [v2, bindSets](Stream& s, const Limits&, bool) { bindSets(s, v2, 0xffffffffU, 2); }));
        checks.push_back(recordingCheck(v2 ? "push-descriptor-set-2-of-a-set-past-the-last" : "push-descriptor-set-of-a-set-past-the-last",
            pushCommand, pushRule, pushDevice, setToPush(),
            [v2](Stream& s, const Limits& l, bool) {
                encodePushDescriptorSet(s, commandBufferId, v2, layoutId, l.maxBoundDescriptorSets - 1, bufferId);
            },
            [v2](Stream& s, const Limits& l, bool) {
                encodePushDescriptorSet(s, commandBufferId, v2, layoutId, l.maxBoundDescriptorSets, bufferId);
            }));
    }
    return checks;
}

// ---------------------------------------------------------------- begin of a command buffer

std::vector<Check> beginInfoChecks()
{
    std::vector<Check> checks;
    const DeviceExtras device = localReadDevice();
    constexpr const char* command = "vkBeginCommandBuffer";
    using Indices = std::vector<std::uint32_t>;
    const auto unusedOf = [](std::uint32_t count) { return Indices(count, VK_ATTACHMENT_UNUSED); };
    // A secondary command buffer that continues a render pass the rendering names.
    const auto continuing = [](std::uint32_t colors) {
        BeginSpec spec;
        spec.flags = VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
        spec.inheritance = true;
        spec.colorCount = colors;
        return spec;
    };
    using Spec = std::function<BeginSpec(const Limits&)>;
    const auto row = [&](const char* name, const char* rule, Spec valid, Spec invalid) {
        checks.push_back(recordingCheck(name, command, rule, device, unbegun(),
            [valid](Stream& s, const Limits& l, bool) { encodeBeginCommandBuffer(s, secondaryCommandBufferId, valid(l)); },
            [invalid](Stream& s, const Limits& l, bool) {
                encodeBeginCommandBuffer(s, otherSecondaryCommandBufferId, invalid(l));
            }));
    };
    row("begin-secondary-command-buffer-of-more-colour-attachments-than-the-device-has",
        "VkCommandBufferInheritanceRenderingInfo colorAttachmentCount must not exceed maxColorAttachments",
        [=](const Limits& l) { return continuing(l.maxColorAttachments); },
        [=](const Limits& l) { return continuing(over(l.maxColorAttachments)); });
    row("begin-secondary-command-buffer-of-more-attachment-locations-than-the-device-has-attachments",
        "VUID-VkRenderingAttachmentLocationInfo-colorAttachmentCount-09514",
        [=](const Limits& l) {
            BeginSpec spec = continuing(l.maxColorAttachments);
            spec.attachmentLocations = unusedOf(l.maxColorAttachments);
            return spec;
        },
        [=](const Limits& l) {
            BeginSpec spec = continuing(l.maxColorAttachments);
            spec.attachmentLocations = unusedOf(over(l.maxColorAttachments));
            return spec;
        });
    row("begin-secondary-command-buffer-of-an-attachment-location-past-the-last",
        "VUID-VkRenderingAttachmentLocationInfo-pColorAttachmentLocations-09515",
        [=](const Limits& l) {
            BeginSpec spec = continuing(1);
            spec.attachmentLocations = Indices {l.maxColorAttachments - 1};
            return spec;
        },
        [=](const Limits& l) {
            BeginSpec spec = continuing(1);
            spec.attachmentLocations = Indices {l.maxColorAttachments};
            return spec;
        });
    row("begin-secondary-command-buffer-of-more-input-indices-than-the-device-has-attachments",
        "VUID-VkRenderingInputAttachmentIndexInfo-colorAttachmentCount-09525",
        [=](const Limits& l) {
            BeginSpec spec = continuing(l.maxColorAttachments);
            spec.inputIndices = unusedOf(l.maxColorAttachments);
            return spec;
        },
        [=](const Limits& l) {
            BeginSpec spec = continuing(l.maxColorAttachments);
            spec.inputIndices = unusedOf(over(l.maxColorAttachments));
            return spec;
        });
    row("begin-secondary-command-buffer-of-a-colour-input-index-past-the-last",
        "VUID-VkRenderingInputAttachmentIndexInfo-pDepthInputAttachmentIndex-12274",
        [=](const Limits& l) {
            BeginSpec spec = continuing(1);
            spec.inputIndices = Indices {l.maxPerStageDescriptorInputAttachments - 1};
            return spec;
        },
        [=](const Limits& l) {
            BeginSpec spec = continuing(1);
            spec.inputIndices = Indices {l.maxPerStageDescriptorInputAttachments};
            return spec;
        });
    // A structure that the chain names twice.
    row("begin-secondary-command-buffer-with-two-rendering-infos", "VUID-VkCommandBufferInheritanceInfo-sType-unique",
        [=](const Limits&) { return continuing(1); },
        [=](const Limits&) {
            BeginSpec spec = continuing(1);
            spec.repeatLast = true;
            return spec;
        });
    row("begin-secondary-command-buffer-with-two-attachment-location-structures",
        "VUID-VkCommandBufferInheritanceInfo-sType-unique",
        [=](const Limits&) {
            BeginSpec spec = continuing(1);
            spec.attachmentLocations = unusedOf(1);
            return spec;
        },
        [=](const Limits&) {
            BeginSpec spec = continuing(1);
            spec.attachmentLocations = unusedOf(1);
            spec.repeatLast = true;
            return spec;
        });

    // The inheritance info is read by a secondary command buffer that continues
    // a render pass without naming one, and by no other: what it holds is served,
    // counts over the limits and a structure that the chain names twice alike.
    const auto tooMany = [=](const Limits& l) {
        BeginSpec spec = continuing(over(l.maxColorAttachments));
        spec.attachmentLocations = unusedOf(over(l.maxColorAttachments));
        spec.inputIndices = unusedOf(over(l.maxColorAttachments));
        spec.repeatLast = true;
        return spec;
    };
    // (The render pass continue bit of a primary command buffer is ignored too.)
    checks.push_back(controls("begin-primary-command-buffer-ignores-the-inheritance-info", device, unbegun(),
        [tooMany](Stream& s, const Limits& l, bool) {
            const BeginSpec spec = tooMany(l);
            encodeBeginCommandBuffer(s, commandBufferId, spec);
        }));
    checks.push_back(controls("begin-secondary-command-buffer-that-does-not-continue-a-render-pass-ignores-the-inheritance-info",
        device, unbegun(),
        [tooMany](Stream& s, const Limits& l, bool) {
            BeginSpec spec = tooMany(l);
            spec.flags = 0;
            encodeBeginCommandBuffer(s, secondaryCommandBufferId, spec);
        }));
    checks.push_back(controls("begin-secondary-command-buffer-that-names-a-render-pass-ignores-the-rendering-infos",
        device, all({renderPassOnly(), unbegun()}),
        [tooMany](Stream& s, const Limits& l, bool) {
            BeginSpec spec = tooMany(l);
            spec.renderPass = renderPassId;
            encodeBeginCommandBuffer(s, secondaryCommandBufferId, spec);
        }));
    return checks;
}

// ---------------------------------------------------------------- ray tracing

// Whether the host is asked for ray tracing, which a device with ray tracing
// pipelines needs.
bool rayTracingAsked()
{
    const char* allowed = std::getenv("UML_TEST_RAY_TRACING_ALLOWED");
    if (allowed != nullptr && std::strcmp(allowed, "1") == 0)
        return true;
    const char* experimental = std::getenv("MESA_KK_EXPERIMENTAL");
    return experimental != nullptr && std::strstr(experimental, "ray_tracing") != nullptr;
}

std::vector<Check> rayTracingChecks()
{
    std::vector<Check> checks;
    const SpecializationSpec fits {{{0, 4}, {12, 4}}, 16};
    const auto row = [&](const char* name, const char* rule, SpecializationSpec invalid) {
        checks.push_back({name, "vkCreateRayTracingPipelinesKHR", rule, rayTracingDevice(), pipelineLayout(),
            [fits](Stream& s, const Limits&, bool reply) {
                encodeCreateRayTracingPipeline(s, deviceId, fits, layoutId, validId, reply);
            },
            [invalid](Stream& s, const Limits&, bool) {
                encodeCreateRayTracingPipeline(s, deviceId, invalid, layoutId, invalidId);
            },
            false});
    };
    row("ray-tracing-pipeline-with-an-entry-from-past-the-data", "VUID-VkSpecializationInfo-offset-00773", {{{16, 4}}, 16});
    row("ray-tracing-pipeline-with-an-entry-that-ends-past-the-data", "VUID-VkSpecializationInfo-pMapEntries-00774",
        {{{12, 8}}, 16});
    return checks;
}

// ---------------------------------------------------------------- a command that a ring carries

// A command that a ring carries is refused as one the context sends is: the
// ring's thread ends with its fatal status, the renderer says so once, and a
// context of its own is served.
Row ringRefusalRow()
{
    Row row {"refusal-on-a-ring-ends-the-ring-and-the-context", [](Session& session) {
        const Limits limits = learnLimits(session);
        recording()(session, limits);
        Bystander bystander(plainDevice());
        Ring::Region region(1, replyResourceId + 2, 1);
        Ring ring(1, region, 0, 7);

        // The nearest valid command runs and leaves the ring well.
        Stream good;
        encodeSetViewports(good, commandBufferId, false, 0, 1);
        ring.submit(good);
        require(ring.drained(), "the ring did not run a valid command");
        require(refusalsLogged() == 0, "the renderer refused the nearest valid command on a ring");
        require((ring.status() & Ring::fatalBit) == 0, "the ring failed on a valid command");

        Stream bad;
        encodeSetViewports(bad, commandBufferId, false, 0xffffffffU, 2);
        ring.submit(bad, true);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while ((ring.status() & Ring::fatalBit) == 0 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        require((ring.status() & Ring::fatalBit) != 0, "the ring did not end on a command that breaks the statement");
        // The ring thread has ended and the context has failed with it: the
        // context's destruction takes the ring.
        ring.abandon();
        require(rendererSaidWithin("vkCmdSetViewport refused: VUID-vkCmdSetViewport-firstViewport-01223"),
            "the renderer did not refuse the command on the ring for the statement");
        require(refusalsLogged() == 1, "the renderer did not log the refusal once");
        bystander.requireServed();
    }, false, setupOf(plainDevice())};
    return row;
}

// ---------------------------------------------------------------- end of the recording checks

std::vector<Check> pushConstantChecks()
{
    std::vector<Check> checks;
    const auto fixture = all({pipelineLayout(), recording()});
    for (const bool v2 : {false, true}) {
        const DeviceExtras device = v2 ? pushConstants2Device() : plainDevice();
        const char* command = v2 ? "vkCmdPushConstants2" : "vkCmdPushConstants";
        const char* offsetRule = v2 ? "VUID-VkPushConstantsInfo-offset-00370" : "VUID-vkCmdPushConstants-offset-00370";
        const char* sizeRule = v2 ? "VUID-VkPushConstantsInfo-size-00371" : "VUID-vkCmdPushConstants-size-00371";
        checks.push_back(recordingCheck(v2 ? "push-constants-2-from-the-end-of-the-push-constants" : "push-constants-from-the-end-of-the-push-constants",
            command, offsetRule, device, fixture,
            [v2](Stream& s, const Limits& l, bool) {
                encodePushConstants(s, commandBufferId, v2, layoutId, VK_SHADER_STAGE_VERTEX_BIT, l.maxPushConstantsSize - 4, 4);
            },
            [v2](Stream& s, const Limits& l, bool) {
                encodePushConstants(s, commandBufferId, v2, layoutId, VK_SHADER_STAGE_VERTEX_BIT, l.maxPushConstantsSize, 4);
            }));
        checks.push_back(recordingCheck(v2 ? "push-constants-2-past-the-end-of-the-push-constants" : "push-constants-past-the-end-of-the-push-constants",
            command, sizeRule, device, fixture,
            [v2](Stream& s, const Limits& l, bool) {
                encodePushConstants(s, commandBufferId, v2, layoutId, VK_SHADER_STAGE_VERTEX_BIT, 4, l.maxPushConstantsSize - 4);
            },
            [v2](Stream& s, const Limits& l, bool) {
                encodePushConstants(s, commandBufferId, v2, layoutId, VK_SHADER_STAGE_VERTEX_BIT, 4, l.maxPushConstantsSize);
            }));
        // The offset and the size are each a multiple of four, and the size is not zero.
        checks.push_back(recordingCheck(v2 ? "push-constants-2-at-an-offset-that-is-not-a-multiple-of-four" : "push-constants-at-an-offset-that-is-not-a-multiple-of-four",
            command, v2 ? "VUID-VkPushConstantsInfo-offset-00368" : "VUID-vkCmdPushConstants-offset-00368", device, fixture,
            [v2](Stream& s, const Limits&, bool) {
                encodePushConstants(s, commandBufferId, v2, layoutId, VK_SHADER_STAGE_VERTEX_BIT, 4, 4);
            },
            [v2](Stream& s, const Limits&, bool) {
                encodePushConstants(s, commandBufferId, v2, layoutId, VK_SHADER_STAGE_VERTEX_BIT, 2, 4);
            }));
        checks.push_back(recordingCheck(v2 ? "push-constants-2-of-a-size-that-is-not-a-multiple-of-four" : "push-constants-of-a-size-that-is-not-a-multiple-of-four",
            command, v2 ? "VUID-VkPushConstantsInfo-size-00369" : "VUID-vkCmdPushConstants-size-00369", device, fixture,
            [v2](Stream& s, const Limits&, bool) {
                encodePushConstants(s, commandBufferId, v2, layoutId, VK_SHADER_STAGE_VERTEX_BIT, 0, 4);
            },
            [v2](Stream& s, const Limits&, bool) {
                encodePushConstants(s, commandBufferId, v2, layoutId, VK_SHADER_STAGE_VERTEX_BIT, 0, 6);
            }));
        checks.push_back(recordingCheck(v2 ? "push-constants-2-of-no-size" : "push-constants-of-no-size",
            command, v2 ? "VUID-VkPushConstantsInfo-size-arraylength" : "VUID-vkCmdPushConstants-size-arraylength", device, fixture,
            [v2](Stream& s, const Limits&, bool) {
                encodePushConstants(s, commandBufferId, v2, layoutId, VK_SHADER_STAGE_VERTEX_BIT, 0, 4);
            },
            [v2](Stream& s, const Limits&, bool) {
                encodePushConstants(s, commandBufferId, v2, layoutId, VK_SHADER_STAGE_VERTEX_BIT, 0, 0);
            }));
    }
    return checks;
}

std::vector<Check> vertexInputChecks()
{
    std::vector<Check> checks;
    const DeviceExtras device = vertexInputDevice();
    constexpr const char* command = "vkCmdSetVertexInputEXT";
    const auto one = []() { return VertexInputSpec {{{0, 16}}, {{0, 0, 0}}}; };
    const auto row = [&](const char* name, const char* rule, std::function<VertexInputSpec(const Limits&)> invalid) {
        checks.push_back(recordingCheck(name, command, rule, device, recording(),
            [one](Stream& s, const Limits&, bool) { encodeSetVertexInput(s, commandBufferId, one()); },
            [invalid](Stream& s, const Limits& l, bool) { encodeSetVertexInput(s, commandBufferId, invalid(l)); }));
    };
    row("set-vertex-input-of-more-bindings-than-the-device-has",
        "VUID-vkCmdSetVertexInputEXT-vertexBindingDescriptionCount-04791",
        [](const Limits& l) { return VertexInputSpec {bindingsOf(over(l.maxVertexInputBindings)), {}}; });
    row("set-vertex-input-of-more-attributes-than-the-device-has",
        "VUID-vkCmdSetVertexInputEXT-vertexAttributeDescriptionCount-04792",
        [](const Limits& l) { return VertexInputSpec {{{0, 16}}, attributesOf(over(l.maxVertexInputAttributes))}; });
    row("set-vertex-input-of-a-binding-past-the-last", "VUID-VkVertexInputBindingDescription2EXT-binding-04796",
        [](const Limits& l) { return VertexInputSpec {{{l.maxVertexInputBindings, 16}}, {}}; });
    row("set-vertex-input-of-a-stride-past-the-largest", "VUID-VkVertexInputBindingDescription2EXT-stride-04797",
        [](const Limits& l) { return VertexInputSpec {{{0, over(l.maxVertexInputBindingStride)}}, {}}; });
    row("set-vertex-input-of-a-location-past-the-last", "VUID-VkVertexInputAttributeDescription2EXT-location-06228",
        [](const Limits& l) { return VertexInputSpec {{{0, 16}}, {{l.maxVertexInputAttributes, 0, 0}}}; });
    row("set-vertex-input-of-an-attribute-of-a-binding-past-the-last",
        "VUID-VkVertexInputAttributeDescription2EXT-binding-06229",
        [](const Limits& l) { return VertexInputSpec {{{0, 16}}, {{0, l.maxVertexInputBindings, 0}}}; });
    row("set-vertex-input-of-an-offset-past-the-largest", "VUID-VkVertexInputAttributeDescription2EXT-offset-06230",
        [](const Limits& l) { return VertexInputSpec {{{0, 16}}, {{0, 0, over(l.maxVertexInputAttributeOffset)}}}; });
    // The controls at every limit.
    checks.push_back(controls("set-vertex-input-at-every-limit-is-served", device, recording(),
        [](Stream& s, const Limits& l, bool) {
            VertexInputSpec spec;
            spec.bindings = bindingsOf(l.maxVertexInputBindings);
            spec.bindings.back().stride = l.maxVertexInputBindingStride;
            spec.attributes = attributesOf(l.maxVertexInputAttributes);
            spec.attributes.back().binding = l.maxVertexInputBindings - 1;
            spec.attributes.back().offset = l.maxVertexInputAttributeOffset;
            encodeSetVertexInput(s, commandBufferId, spec);
        }));
    return checks;
}

std::vector<Check> renderingChecks()
{
    std::vector<Check> checks;
    const DeviceExtras device = renderingDevice();
    const Fixture target = all({imageWithView(), recording()});
    // The layers a rendering at the layer limit names, and an image of as many: the most the device
    // can render to, which is the framebuffer limit unless the device's images have fewer layers.
    const auto layersAtLimit = [](const Limits& l) { return std::min(l.maxFramebufferLayers, l.maxImageArrayLayers); };
    const Fixture layered = all({
        [layersAtLimit](Session& session, const Limits& limits) {
            ImageSpec spec;
            spec.arrayLayers = layersAtLimit(limits);
            imageWithView(spec)(session, limits);
        },
        recording()});
    // A rendering of every layer of that image.
    const Fixture begun = [layered, layersAtLimit](Session& session, const Limits& limits) {
        layered(session, limits);
        send(session, [layers = layersAtLimit(limits)](Stream& s) { encodeBeginRendering(s, commandBufferId, {1, layers, viewId}); });
    };
    // The same, with as many colour attachments as the device has: all but the
    // first without a view.
    const Fixture begunFull = [target](Session& session, const Limits& limits) {
        target(session, limits);
        send(session, [&limits](Stream& s) {
            encodeBeginRendering(s, commandBufferId, {limits.maxColorAttachments, 1, viewId});
        });
    };
    checks.push_back(recordingCheck("begin-rendering-of-more-colour-attachments-than-the-device-has", "vkCmdBeginRendering",
        "VUID-VkRenderingInfo-colorAttachmentCount-06106", device, target,
        [](Stream& s, const Limits& l, bool) { encodeBeginRendering(s, commandBufferId, {l.maxColorAttachments, 1, viewId}); },
        [](Stream& s, const Limits& l, bool) { encodeBeginRendering(s, commandBufferId, {over(l.maxColorAttachments), 1, viewId}); }));
    checks.push_back(recordingCheck("begin-rendering-of-more-layers-than-the-device-has", "vkCmdBeginRendering",
        "VUID-VkRenderingInfo-layerCount-07817", device, layered,
        [layersAtLimit](Stream& s, const Limits& l, bool) { encodeBeginRendering(s, commandBufferId, {1, layersAtLimit(l), viewId}); },
        [](Stream& s, const Limits& l, bool) { encodeBeginRendering(s, commandBufferId, {1, over(l.maxFramebufferLayers), viewId}); }));

    checks.push_back(recordingCheck("clear-attachments-of-a-colour-attachment-past-the-last", "vkCmdClearAttachments",
        "VUID-vkCmdClearAttachments-aspectMask-07271", device, begunFull,
        [](Stream& s, const Limits& l, bool) {
            encodeClearAttachments(s, commandBufferId, {{VK_IMAGE_ASPECT_COLOR_BIT, l.maxColorAttachments - 1}}, {{0, 1}});
        },
        [](Stream& s, const Limits& l, bool) {
            encodeClearAttachments(s, commandBufferId, {{VK_IMAGE_ASPECT_COLOR_BIT, l.maxColorAttachments}}, {{0, 1}});
        }));
    // The attachment index of a clear of the depth is not read: a rendering of a depth attachment alone has
    // no colour attachment for it to name.
    const Fixture depthRendering = [](Session& session, const Limits& limits) {
        ImageSpec spec;
        spec.format = VK_FORMAT_D32_SFLOAT;
        spec.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        spec.aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
        imageWithView(spec)(session, limits);
        recording()(session, limits);
        send(session, [](Stream& s) { encodeBeginRendering(s, commandBufferId, {0, 1, 0, viewId}); });
    };
    checks.push_back(controls("clear-attachments-of-the-depth-ignores-the-colour-attachment-index-is-served", device, depthRendering,
        [](Stream& s, const Limits& l, bool) {
            encodeClearAttachments(s, commandBufferId, {{VK_IMAGE_ASPECT_DEPTH_BIT, over(l.maxColorAttachments)}}, {{0, 1}});
        }));
    // The unused attachment is one a clear skips.
    checks.push_back(controls("clear-attachments-of-the-unused-attachment-is-served", device, begun,
        [](Stream& s, const Limits&, bool) {
            encodeClearAttachments(s, commandBufferId, {{VK_IMAGE_ASPECT_COLOR_BIT, VK_ATTACHMENT_UNUSED}}, {{0, 1}});
        }));
    checks.push_back(recordingCheck("clear-attachments-of-no-layers", "vkCmdClearAttachments",
        "VUID-vkCmdClearAttachments-layerCount-01934", device, begun,
        [](Stream& s, const Limits&, bool) { encodeClearAttachments(s, commandBufferId, {{VK_IMAGE_ASPECT_COLOR_BIT, 0}}, {{0, 1}}); },
        [](Stream& s, const Limits&, bool) { encodeClearAttachments(s, commandBufferId, {{VK_IMAGE_ASPECT_COLOR_BIT, 0}}, {{0, 0}}); }));
    checks.push_back(recordingCheck("clear-attachments-of-layers-past-the-last", "vkCmdClearAttachments",
        "VUID-vkCmdClearAttachments-pRects-06937", device, begun,
        // The last layer the rendering names.
        [layersAtLimit](Stream& s, const Limits& l, bool) {
            encodeClearAttachments(s, commandBufferId, {{VK_IMAGE_ASPECT_COLOR_BIT, 0}}, {{layersAtLimit(l) - 1, 1}});
        },
        [](Stream& s, const Limits& l, bool) {
            encodeClearAttachments(s, commandBufferId, {{VK_IMAGE_ASPECT_COLOR_BIT, 0}}, {{l.maxFramebufferLayers, 1}});
        }));
    checks.push_back(recordingCheck("clear-attachments-of-layers-whose-end-wraps", "vkCmdClearAttachments",
        "VUID-vkCmdClearAttachments-pRects-06937", device, begun,
        [](Stream& s, const Limits&, bool) { encodeClearAttachments(s, commandBufferId, {{VK_IMAGE_ASPECT_COLOR_BIT, 0}}, {{0, 1}}); },
        [](Stream& s, const Limits&, bool) {
            encodeClearAttachments(s, commandBufferId, {{VK_IMAGE_ASPECT_COLOR_BIT, 0}}, {{0xffffffffU, 2}});
        }));

    const DeviceExtras localRead = localReadDevice();
    checks.push_back(recordingCheck("set-attachment-locations-of-more-attachments-than-the-device-has",
        "vkCmdSetRenderingAttachmentLocations", "VUID-VkRenderingAttachmentLocationInfo-colorAttachmentCount-09514",
        localRead, begunFull,
        [](Stream& s, const Limits& l, bool) {
            encodeSetAttachmentLocations(s, commandBufferId, std::vector<std::uint32_t>(l.maxColorAttachments, VK_ATTACHMENT_UNUSED));
        },
        [](Stream& s, const Limits& l, bool) {
            encodeSetAttachmentLocations(s, commandBufferId, std::vector<std::uint32_t>(over(l.maxColorAttachments), VK_ATTACHMENT_UNUSED));
        }));
    checks.push_back(recordingCheck("set-attachment-locations-of-a-location-past-the-last",
        "vkCmdSetRenderingAttachmentLocations", "VUID-VkRenderingAttachmentLocationInfo-pColorAttachmentLocations-09515",
        localRead, begun,
        [](Stream& s, const Limits& l, bool) {
            encodeSetAttachmentLocations(s, commandBufferId, {l.maxColorAttachments - 1});
        },
        [](Stream& s, const Limits& l, bool) { encodeSetAttachmentLocations(s, commandBufferId, {l.maxColorAttachments}); }));
    // A location or an input index that the guest leaves out is one the renderer has nothing to read of.
    checks.push_back(controls("set-attachment-locations-without-the-locations-is-served", localRead, begunFull,
        [](Stream& s, const Limits& l, bool) {
            encodeSetAttachmentLocations(s, commandBufferId,
                std::vector<std::uint32_t>(l.maxColorAttachments, VK_ATTACHMENT_UNUSED), true);
        }));
    checks.push_back(controls("set-input-attachment-indices-without-the-indices-is-served", localRead, begunFull,
        [](Stream& s, const Limits& l, bool) {
            encodeSetInputAttachmentIndices(s, commandBufferId,
                std::vector<std::uint32_t>(l.maxColorAttachments, VK_ATTACHMENT_UNUSED), std::nullopt, std::nullopt, true);
        }));
    checks.push_back(recordingCheck("set-input-attachment-indices-of-more-attachments-than-the-device-has",
        "vkCmdSetRenderingInputAttachmentIndices", "VUID-VkRenderingInputAttachmentIndexInfo-colorAttachmentCount-09525",
        localRead, begunFull,
        [](Stream& s, const Limits& l, bool) {
            encodeSetInputAttachmentIndices(s, commandBufferId,
                std::vector<std::uint32_t>(l.maxColorAttachments, VK_ATTACHMENT_UNUSED), std::nullopt, std::nullopt);
        },
        [](Stream& s, const Limits& l, bool) {
            encodeSetInputAttachmentIndices(s, commandBufferId,
                std::vector<std::uint32_t>(over(l.maxColorAttachments), VK_ATTACHMENT_UNUSED), std::nullopt, std::nullopt);
        }));
    checks.push_back(recordingCheck("set-input-attachment-indices-of-a-colour-index-past-the-last",
        "vkCmdSetRenderingInputAttachmentIndices", "VUID-VkRenderingInputAttachmentIndexInfo-pDepthInputAttachmentIndex-12274",
        localRead, begun,
        [](Stream& s, const Limits& l, bool) {
            encodeSetInputAttachmentIndices(s, commandBufferId,
                {l.maxPerStageDescriptorInputAttachments - 1}, std::nullopt, std::nullopt);
        },
        [](Stream& s, const Limits& l, bool) {
            encodeSetInputAttachmentIndices(s, commandBufferId,
                {l.maxPerStageDescriptorInputAttachments}, std::nullopt, std::nullopt);
        }));
    checks.push_back(recordingCheck("set-input-attachment-indices-of-a-depth-index-past-the-last",
        "vkCmdSetRenderingInputAttachmentIndices", "VUID-VkRenderingInputAttachmentIndexInfo-pDepthInputAttachmentIndex-12274",
        localRead, begun,
        [](Stream& s, const Limits& l, bool) {
            encodeSetInputAttachmentIndices(s, commandBufferId, {VK_ATTACHMENT_UNUSED}, l.maxPerStageDescriptorInputAttachments - 1, std::nullopt);
        },
        [](Stream& s, const Limits& l, bool) {
            encodeSetInputAttachmentIndices(s, commandBufferId, {VK_ATTACHMENT_UNUSED}, l.maxPerStageDescriptorInputAttachments, std::nullopt);
        }));
    checks.push_back(recordingCheck("set-input-attachment-indices-of-a-stencil-index-past-the-last",
        "vkCmdSetRenderingInputAttachmentIndices", "VUID-VkRenderingInputAttachmentIndexInfo-pDepthInputAttachmentIndex-12274",
        localRead, begun,
        [](Stream& s, const Limits& l, bool) {
            encodeSetInputAttachmentIndices(s, commandBufferId, {VK_ATTACHMENT_UNUSED}, std::nullopt, l.maxPerStageDescriptorInputAttachments - 1);
        },
        [](Stream& s, const Limits& l, bool) {
            encodeSetInputAttachmentIndices(s, commandBufferId, {VK_ATTACHMENT_UNUSED}, std::nullopt, l.maxPerStageDescriptorInputAttachments);
        }));
    return checks;
}

std::vector<Check> renderPassBeginChecks()
{
    std::vector<Check> checks;
    const DeviceExtras device = sampleLocationsDevice();
    const Fixture target = all({renderPassTarget(), recording()});
    // The sample locations of one attachment's initial locations, of one subpass's, or both.
    const auto locationsOf = [](std::optional<std::uint32_t> attachment, std::optional<std::uint32_t> subpass,
                                 bool repeat = false) {
        SampleLocationsSpec spec;
        spec.attachment = attachment;
        spec.subpass = subpass;
        spec.repeat = repeat;
        return spec;
    };
    for (const bool v2 : {false, true}) {
        const char* command = v2 ? "vkCmdBeginRenderPass2" : "vkCmdBeginRenderPass";
        const std::string version = v2 ? "begin-render-pass-2" : "begin-render-pass";
        const auto begin = [v2](SampleLocationsSpec spec) -> Call {
            return [v2, spec](Stream& s, const Limits&, bool) {
                encodeBeginRenderPass(s, commandBufferId, v2, renderPassId, framebufferId, spec);
            };
        };
        checks.push_back(recordingCheck(keep(version + "-with-sample-locations-of-an-attachment-past-the-last"), command,
            "VUID-VkAttachmentSampleLocationsEXT-attachmentIndex-01531", device, target,
            begin(locationsOf(0, std::nullopt)), begin(locationsOf(1, std::nullopt))));
        checks.push_back(recordingCheck(keep(version + "-with-sample-locations-of-a-subpass-past-the-last"), command,
            "VUID-VkSubpassSampleLocationsEXT-subpassIndex-01532", device, target,
            begin(locationsOf(std::nullopt, 0)), begin(locationsOf(std::nullopt, 1))));
        checks.push_back(recordingCheck(keep(version + "-with-two-sample-locations-structures"), command,
            "VUID-VkRenderPassBeginInfo-sType-unique", device, target,
            begin(locationsOf(0, 0)), begin(locationsOf(0, 0, true))));
    }
    return checks;
}

// ---------------------------------------------------------------- what the decoder refuses

// The command with the array that `array` names sent empty, which the command says has elements.
Call emptied(const char* array, Call call)
{
    return [array, call = std::move(call)](Stream& s, const Limits& limits, bool reply) {
        EmptiedArray::name = array;
        EmptiedArray::reached = false;
        call(s, limits, reply);
        const bool reached = EmptiedArray::reached;
        EmptiedArray::name = nullptr;
        require(reached, "the command has no array of that name that it sends");
    };
}

// The generated decoder reads each counted array with its count and fails the stream when they
// disagree, so the layer does not check an array that a count says is there. The row shows it: the
// valid call is served, and the same call with the one array empty ends the context in the decoder.
Check decoderCheck(const char* name, const char* command, const char* rule, const char* array,
    const DeviceExtras& device, Fixture fixture, Call call)
{
    Check check {name, command, rule, device, std::move(fixture), call, emptied(array, call), false};
    check.endsInDecoder = true;
    return check;
}

// The same for the pointer to an info structure, which the decoder fails when it is null.
Check decoderNullCheck(const char* name, const char* command, const char* rule, const DeviceExtras& device,
    Fixture fixture, Call valid, Call invalid)
{
    Check check {name, command, rule, device, std::move(fixture), std::move(valid), std::move(invalid), false};
    check.endsInDecoder = true;
    return check;
}

std::vector<Check> decoderChecks()
{
    std::vector<Check> checks;
    const DeviceExtras plain = plainDevice();

    // Pipeline layout: its set layouts and push constant ranges.
    const Call layoutOf = [](Stream& s, const Limits&, bool reply) {
        encodePipelineLayout(s, deviceId, {{setLayoutId}, {{VK_SHADER_STAGE_VERTEX_BIT, 0, 4}}}, validId, reply);
    };
    checks.push_back(decoderCheck("decoder-ends-a-pipeline-layout-with-no-set-layouts-array", "vkCreatePipelineLayout",
        "VUID-VkPipelineLayoutCreateInfo-pSetLayouts-parameter", "VkPipelineLayoutCreateInfo.pSetLayouts",
        plain, pipelineLayout(), layoutOf));
    checks.push_back(decoderCheck("decoder-ends-a-pipeline-layout-with-no-push-constant-ranges-array",
        "vkCreatePipelineLayout", "VUID-VkPipelineLayoutCreateInfo-pPushConstantRanges-parameter",
        "VkPipelineLayoutCreateInfo.pPushConstantRanges", plain, pipelineLayout(), layoutOf));

    // Descriptor set layout: its bindings, and the binding flags and the mutable lists of its chain.
    constexpr const char* setLayoutCommand = "vkCreateDescriptorSetLayout";
    const auto setLayoutOf = [](DescriptorSetLayoutSpec spec) -> Call {
        return [spec](Stream& s, const Limits&, bool reply) {
            encodeCreateDescriptorSetLayout(s, deviceId, spec, validId, reply);
        };
    };
    checks.push_back(decoderNullCheck("decoder-ends-a-descriptor-set-layout-with-no-create-info", setLayoutCommand,
        "VUID-vkCreateDescriptorSetLayout-pCreateInfo-parameter", plain, nullptr,
        setLayoutOf(bindingOf(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)),
        [](Stream& s, const Limits&, bool) {
            s.command(createDescriptorSetLayout);
            s.u64(deviceId);
            s.ptr(false);                       // pCreateInfo
            s.ptr(false);                       // pAllocator
            s.ptr(true); s.u64(invalidId);
        }));
    checks.push_back(decoderCheck("decoder-ends-a-descriptor-set-layout-with-no-bindings-array", setLayoutCommand,
        "VUID-VkDescriptorSetLayoutCreateInfo-pBindings-parameter", "VkDescriptorSetLayoutCreateInfo.pBindings",
        plain, nullptr, setLayoutOf(bindingOf(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER))));
    DescriptorSetLayoutSpec flagged = bindingOf(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
    flagged.bindingFlags = 1;
    checks.push_back(decoderCheck("decoder-ends-a-descriptor-set-layout-with-no-binding-flags-array", setLayoutCommand,
        "VUID-VkDescriptorSetLayoutBindingFlagsCreateInfo-pBindingFlags-parameter",
        "VkDescriptorSetLayoutBindingFlagsCreateInfo.pBindingFlags", plain, nullptr, setLayoutOf(flagged)));
    DescriptorSetLayoutSpec mutableList = bindingOf(VK_DESCRIPTOR_TYPE_MUTABLE_EXT);
    mutableList.mutableLists = std::vector<std::vector<VkDescriptorType>> {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}};
    checks.push_back(decoderCheck("decoder-ends-a-mutable-descriptor-list-with-no-types-array", setLayoutCommand,
        "VUID-VkMutableDescriptorTypeListEXT-pDescriptorTypes-04598", "VkMutableDescriptorTypeListEXT.pDescriptorTypes",
        mutableDescriptorDevice(), nullptr, setLayoutOf(mutableList)));

    // Descriptor sets: the layouts of the allocation, and the counts of descriptors of a variable binding.
    const Fixture pool = [](Session& session, const Limits&) {
        send(session, [](Stream& s) {
            encodeCreateDescriptorSetLayout(s, deviceId, bindingOf(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), setLayoutId);
            encodeDescriptorPool(s, deviceId, descriptorPoolId, 8, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 8);
        });
    };
    const auto allocation = [](std::optional<std::uint32_t> variableCounts) -> Call {
        return [variableCounts](Stream& s, const Limits&, bool reply) {
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {setLayoutId}, variableCounts}, validSetId, reply);
        };
    };
    checks.push_back(decoderCheck("decoder-ends-a-descriptor-set-allocation-with-no-set-layouts-array",
        "vkAllocateDescriptorSets", "VUID-VkDescriptorSetAllocateInfo-pSetLayouts-parameter",
        "VkDescriptorSetAllocateInfo.pSetLayouts", plain, pool, allocation(std::nullopt)));
    checks.push_back(decoderCheck("decoder-ends-a-descriptor-set-allocation-with-no-descriptor-counts-array",
        "vkAllocateDescriptorSets",
        "VUID-VkDescriptorSetVariableDescriptorCountAllocateInfo-pDescriptorCounts-parameter",
        "VkDescriptorSetVariableDescriptorCountAllocateInfo.pDescriptorCounts", plain, pool, allocation(1)));

    // Graphics pipeline: the vertex input state, its divisors, and the specialization of a stage.
    const auto pipelineOf = [](GraphicsSpec spec) -> Call {
        return [spec](Stream& s, const Limits&, bool reply) {
            encodeCreateGraphicsPipeline(s, deviceId, spec, validId, reply);
        };
    };
    constexpr const char* pipelineCommand = "vkCreateGraphicsPipelines";
    checks.push_back(decoderCheck("decoder-ends-a-pipeline-with-no-vertex-bindings-array", pipelineCommand,
        "VUID-VkPipelineVertexInputStateCreateInfo-pVertexBindingDescriptions-parameter",
        "VkPipelineVertexInputStateCreateInfo.pVertexBindingDescriptions", plain, pipelineLayout(),
        pipelineOf(vertexPipeline())));
    checks.push_back(decoderCheck("decoder-ends-a-pipeline-with-no-vertex-attributes-array", pipelineCommand,
        "VUID-VkPipelineVertexInputStateCreateInfo-pVertexAttributeDescriptions-parameter",
        "VkPipelineVertexInputStateCreateInfo.pVertexAttributeDescriptions", plain, pipelineLayout(),
        pipelineOf(vertexPipeline())));
    GraphicsSpec divided = vertexPipeline();
    divided.bindings = {{0, 16, VK_VERTEX_INPUT_RATE_INSTANCE}};
    divided.divisors = {{0, 1}};
    checks.push_back(decoderCheck("decoder-ends-a-pipeline-with-no-vertex-divisors-array", pipelineCommand,
        "VUID-VkPipelineVertexInputDivisorStateCreateInfo-pVertexBindingDivisors-parameter",
        "VkPipelineVertexInputDivisorStateCreateInfo.pVertexBindingDivisors", divisorDevice(), pipelineLayout(),
        pipelineOf(divided)));
    GraphicsSpec specialized = basePipeline();
    specialized.specialization = SpecializationSpec {{{0, 4}}, 16};
    checks.push_back(decoderCheck("decoder-ends-a-specialization-with-no-map-entries-array", pipelineCommand,
        "VUID-VkSpecializationInfo-pMapEntries-parameter", "VkSpecializationInfo.pMapEntries", plain,
        pipelineLayout(), pipelineOf(specialized)));
    checks.push_back(decoderCheck("decoder-ends-a-specialization-with-no-data-array", pipelineCommand,
        "VUID-VkSpecializationInfo-pData-parameter", "VkSpecializationInfo.pData", plain, pipelineLayout(),
        pipelineOf(specialized)));

    // Render pass, in both versions: its attachments, subpasses and dependencies, what a subpass names, and
    // what the chain of the first version carries.
    for (const bool v2 : {false, true}) {
        const char* command = v2 ? "vkCreateRenderPass2" : "vkCreateRenderPass";
        const std::string version = v2 ? "render-pass-2" : "render-pass";
        const std::string info = v2 ? "VkRenderPassCreateInfo2" : "VkRenderPassCreateInfo";
        const std::string subpass = v2 ? "VkSubpassDescription2" : "VkSubpassDescription";
        // Three attachments: one the subpass renders to, one it reads and one it preserves.
        RenderPassSpec spec = passOf(3, subpassOf({1}, {0}, {}, std::nullopt, {2}));
        spec.dependencies = {{VK_SUBPASS_EXTERNAL, 0, 0}};
        spec.correlationMasks = 1;
        if (!v2) {
            spec.multiview = std::make_pair(1U, 1U);
            spec.aspect = std::make_pair(0U, 0U);
        }
        const Call call = [spec, v2](Stream& s, const Limits&, bool reply) {
            encodeCreateRenderPass(s, deviceId, spec, v2, validId, reply);
        };
        struct Array {
            const char* what;
            std::string field;
        };
        std::vector<Array> arrays = {
            {"attachments", info + ".pAttachments"}, {"subpasses", info + ".pSubpasses"},
            {"dependencies", info + ".pDependencies"},
            {"input-attachments", subpass + ".pInputAttachments"},
            {"colour-attachments", subpass + ".pColorAttachments"},
            {"preserve-attachments", subpass + ".pPreserveAttachments"}};
        if (v2) {
            arrays.push_back({"correlated-view-masks", info + ".pCorrelatedViewMasks"});
        } else {
            arrays.push_back({"view-masks", "VkRenderPassMultiviewCreateInfo.pViewMasks"});
            arrays.push_back({"view-offsets", "VkRenderPassMultiviewCreateInfo.pViewOffsets"});
            arrays.push_back({"correlation-masks", "VkRenderPassMultiviewCreateInfo.pCorrelationMasks"});
            arrays.push_back({"aspect-references", "VkRenderPassInputAttachmentAspectCreateInfo.pAspectReferences"});
        }
        for (const Array& array : arrays) {
            const std::string field = array.field.substr(array.field.find('.') + 1);
            const std::string type = array.field.substr(0, array.field.find('.'));
            checks.push_back(decoderCheck(keep("decoder-ends-a-" + version + "-with-no-" + array.what + "-array"),
                command, keep("VUID-" + type + "-" + field + "-parameter"), keep(array.field), plain, nullptr, call));
        }
    }

    // Recording commands: the vertex input, the clear, the begin of a render pass with sample locations, and
    // the commands that take a structure by pointer.
    checks.push_back(decoderCheck("decoder-ends-a-set-vertex-input-with-no-bindings-array", "vkCmdSetVertexInputEXT",
        "VUID-vkCmdSetVertexInputEXT-pVertexBindingDescriptions-parameter",
        "vkCmdSetVertexInputEXT.pVertexBindingDescriptions", vertexInputDevice(), recording(),
        [](Stream& s, const Limits&, bool) { encodeSetVertexInput(s, commandBufferId, {{{0, 16}}, {{0, 0, 0}}}); }));
    checks.push_back(decoderCheck("decoder-ends-a-set-vertex-input-with-no-attributes-array", "vkCmdSetVertexInputEXT",
        "VUID-vkCmdSetVertexInputEXT-pVertexAttributeDescriptions-parameter",
        "vkCmdSetVertexInputEXT.pVertexAttributeDescriptions", vertexInputDevice(), recording(),
        [](Stream& s, const Limits&, bool) { encodeSetVertexInput(s, commandBufferId, {{{0, 16}}, {{0, 0, 0}}}); }));

    const DeviceExtras rendering = renderingDevice();
    const Fixture target = all({imageWithView(), recording()});
    const Fixture begun = [target](Session& session, const Limits& limits) {
        target(session, limits);
        send(session, [](Stream& s) { encodeBeginRendering(s, commandBufferId, {1, 1, viewId}); });
    };
    const Call clear = [](Stream& s, const Limits&, bool) {
        encodeClearAttachments(s, commandBufferId, {{VK_IMAGE_ASPECT_COLOR_BIT, 0}}, {{0, 1}});
    };
    checks.push_back(decoderCheck("decoder-ends-a-clear-with-no-attachments-array", "vkCmdClearAttachments",
        "VUID-vkCmdClearAttachments-pAttachments-parameter", "vkCmdClearAttachments.pAttachments", rendering,
        begun, clear));
    checks.push_back(decoderCheck("decoder-ends-a-clear-with-no-rects-array", "vkCmdClearAttachments",
        "VUID-vkCmdClearAttachments-pRects-parameter", "vkCmdClearAttachments.pRects", rendering, begun, clear));

    checks.push_back(decoderCheck("decoder-ends-a-begin-render-pass-with-no-initial-sample-locations-array",
        "vkCmdBeginRenderPass",
        "VUID-VkRenderPassSampleLocationsBeginInfoEXT-pAttachmentInitialSampleLocations-parameter",
        "VkRenderPassSampleLocationsBeginInfoEXT.pAttachmentInitialSampleLocations", sampleLocationsDevice(),
        all({renderPassTarget(), recording()}),
        [](Stream& s, const Limits&, bool) {
            SampleLocationsSpec locations;
            locations.attachment = 0;
            encodeBeginRenderPass(s, commandBufferId, false, renderPassId, framebufferId, locations);
        }));

    // A command that takes an info structure by pointer is failed by the decoder when the pointer is null.
    const auto withoutInfo = [](Cmd command) -> Call {
        return [command](Stream& s, const Limits&, bool) {
            s.command(command);
            s.u64(commandBufferId);
            s.ptr(false);
        };
    };
    checks.push_back(decoderNullCheck("decoder-ends-a-begin-rendering-with-no-rendering-info", "vkCmdBeginRendering",
        "VUID-vkCmdBeginRendering-pRenderingInfo-parameter", rendering, target,
        [](Stream& s, const Limits&, bool) { encodeBeginRendering(s, commandBufferId, {1, 1, viewId}); },
        withoutInfo(cmdBeginRendering)));
    const DeviceExtras localRead = localReadDevice();
    checks.push_back(decoderNullCheck("decoder-ends-a-set-attachment-locations-with-no-location-info",
        "vkCmdSetRenderingAttachmentLocations", "VUID-vkCmdSetRenderingAttachmentLocations-pLocationInfo-parameter",
        localRead, begun,
        [](Stream& s, const Limits&, bool) { encodeSetAttachmentLocations(s, commandBufferId, {0}); },
        withoutInfo(cmdSetRenderingAttachmentLocations)));
    checks.push_back(decoderNullCheck("decoder-ends-a-set-input-attachment-indices-with-no-index-info",
        "vkCmdSetRenderingInputAttachmentIndices",
        "VUID-vkCmdSetRenderingInputAttachmentIndices-pInputAttachmentIndexInfo-parameter", localRead, begun,
        [](Stream& s, const Limits&, bool) {
            encodeSetInputAttachmentIndices(s, commandBufferId, {VK_ATTACHMENT_UNUSED}, std::nullopt, std::nullopt);
        },
        withoutInfo(cmdSetRenderingInputAttachmentIndices)));
    checks.push_back(decoderNullCheck("decoder-ends-a-push-constants-2-with-no-push-constants-info", "vkCmdPushConstants2",
        "VUID-vkCmdPushConstants2-pPushConstantsInfo-parameter", pushConstants2Device(),
        all({pipelineLayout(), recording()}),
        [](Stream& s, const Limits&, bool) {
            encodePushConstants(s, commandBufferId, true, layoutId, VK_SHADER_STAGE_VERTEX_BIT, 0, 4);
        },
        withoutInfo(cmdPushConstants2)));
    return checks;
}

std::vector<Check> colorWriteChecks()
{
    std::vector<Check> checks;
    const DeviceExtras device = colorWriteDevice();
    checks.push_back(pipelineCheck("pipeline-with-more-colour-writes-than-the-device-has-attachments",
        "VUID-VkPipelineColorWriteCreateInfoEXT-attachmentCount-06655", device,
        [](const Limits& l) {
            GraphicsSpec spec = basePipeline();
            spec.blendState = true;
            spec.blendAttachments = l.maxColorAttachments;
            spec.colorWriteCount = l.maxColorAttachments;
            return spec;
        },
        [](const Limits& l) {
            GraphicsSpec spec = basePipeline();
            spec.blendState = true;
            spec.blendAttachments = over(l.maxColorAttachments);
            spec.colorWriteCount = over(l.maxColorAttachments);
            return spec;
        }));
    checks.push_back(pipelineCheck("pipeline-with-two-colour-write-structures",
        "VUID-VkPipelineColorBlendStateCreateInfo-sType-unique", device,
        [](const Limits&) {
            GraphicsSpec spec = basePipeline();
            spec.blendState = true;
            spec.blendAttachments = 1;
            spec.colorWriteCount = 1;
            return spec;
        },
        [](const Limits&) {
            GraphicsSpec spec = basePipeline();
            spec.blendState = true;
            spec.blendAttachments = 1;
            spec.colorWriteCount = 1;
            spec.repeatColorWrite = true;
            return spec;
        }));
    checks.push_back(recordingCheck("set-color-write-enable-of-more-attachments-than-the-device-has",
        "vkCmdSetColorWriteEnableEXT", "VUID-vkCmdSetColorWriteEnableEXT-attachmentCount-06656", device, recording(),
        [](Stream& s, const Limits& l, bool) { encodeSetColorWriteEnable(s, commandBufferId, l.maxColorAttachments); },
        [](Stream& s, const Limits& l, bool) { encodeSetColorWriteEnable(s, commandBufferId, over(l.maxColorAttachments)); }));
    return checks;
}

// ---------------------------------------------------------------- descriptor metadata

constexpr std::uint32_t variableBit = VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;

DeviceExtras inlineUniformDevice()
{
    DeviceExtras extras;
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES};
    return extras;
}

DeviceExtras pushInlineDevice()
{
    DeviceExtras extras = pushDescriptorDevice();
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES};
    return extras;
}

DeviceExtras pushMutableDevice()
{
    DeviceExtras extras = mutableDescriptorDevice();
    extras.extensions.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    return extras;
}

// A device whose set layouts may hold a binding that takes a variable count of
// descriptors.
DeviceExtras variableCountDevice()
{
    DeviceExtras extras;
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES};
    return extras;
}

// A device that states the totals of its dynamic buffers.
DeviceExtras maintenance7Device()
{
    DeviceExtras extras;
    extras.extensions = {VK_KHR_MAINTENANCE_7_EXTENSION_NAME};
    return extras;
}

Binding bindingAt(std::uint32_t number, VkDescriptorType type, std::uint32_t count = 1)
{
    return {number, type, count, VK_SHADER_STAGE_ALL};
}

DescriptorSetLayoutSpec layoutOfBindings(std::vector<Binding> bindings, std::uint32_t flags = 0)
{
    DescriptorSetLayoutSpec spec;
    spec.bindings = std::move(bindings);
    spec.flags = flags;
    return spec;
}

DescriptorSetLayoutSpec pushLayoutOf(std::vector<Binding> bindings)
{
    return layoutOfBindings(std::move(bindings), VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT);
}

// A set layout of one binding of dynamic buffers of each kind that has any.
DescriptorSetLayoutSpec dynamicLayoutOf(std::uint32_t uniform, std::uint32_t storage)
{
    DescriptorSetLayoutSpec spec;
    if (uniform)
        spec.bindings.push_back(bindingAt(static_cast<std::uint32_t>(spec.bindings.size()),
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, uniform));
    if (storage)
        spec.bindings.push_back(bindingAt(static_cast<std::uint32_t>(spec.bindings.size()),
            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, storage));
    return spec;
}

WriteSpec writeOf(std::uint64_t set, std::uint32_t binding, VkDescriptorType type, std::uint64_t object,
    std::uint32_t count = 1, std::uint32_t element = 0)
{
    WriteSpec write;
    write.set = set;
    write.binding = binding;
    write.element = element;
    write.count = count;
    write.type = type;
    write.object = object;
    return write;
}

// A set layout, and the statement it breaks, for the commands that take the same
// create info of a layout.
using LayoutSpecs = std::function<DescriptorSetLayoutSpec(const Limits&)>;

Check limitedLayoutCheck(const std::string& name, const char* command, const char* rule, const DeviceExtras& device,
    LayoutSpecs valid, LayoutSpecs invalid, bool support)
{
    return {keep(name), command, rule, device, nullptr,
        [valid, support](Stream& s, const Limits& l, bool reply) {
            if (support)
                encodeGetDescriptorSetLayoutSupport(s, deviceId, valid(l), reply);
            else
                encodeCreateDescriptorSetLayout(s, deviceId, valid(l), validId, reply);
        },
        [invalid, support](Stream& s, const Limits& l, bool) {
            if (support)
                encodeGetDescriptorSetLayoutSupport(s, deviceId, invalid(l));
            else
                encodeCreateDescriptorSetLayout(s, deviceId, invalid(l), invalidId);
        },
        !support};
}

std::vector<Check> setLayoutMetadataChecks()
{
    std::vector<Check> checks;
    // The create and the support query of a layout say the same of the same info.
    const auto both = [&checks](const std::string& name, const char* rule, const DeviceExtras& device, LayoutSpecs valid,
                          LayoutSpecs invalid) {
        checks.push_back(limitedLayoutCheck("descriptor-set-layout-" + name, "vkCreateDescriptorSetLayout", rule, device,
            valid, invalid, false));
        checks.push_back(limitedLayoutCheck("descriptor-set-layout-support-" + name, "vkGetDescriptorSetLayoutSupport",
            rule, device, valid, invalid, true));
    };
    const auto fixed = [](DescriptorSetLayoutSpec spec) -> LayoutSpecs {
        return [spec](const Limits&) { return spec; };
    };
    const auto flagged = [](std::vector<Binding> bindings, std::vector<std::uint32_t> flags) {
        DescriptorSetLayoutSpec spec = layoutOfBindings(std::move(bindings));
        spec.flagValues = std::move(flags);
        return spec;
    };
    constexpr VkDescriptorType uniform = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;

    // The binding that takes a variable count is the one of the highest number.
    both("with-a-variable-count-on-a-binding-below-the-last",
        "VUID-VkDescriptorSetLayoutBindingFlagsCreateInfo-pBindingFlags-03004", variableCountDevice(),
        fixed(flagged({bindingAt(0, uniform), bindingAt(1, uniform)}, {0, variableBit})),
        fixed(flagged({bindingAt(0, uniform), bindingAt(1, uniform)}, {variableBit, 0})));
    both("with-a-variable-count-on-a-binding-numbered-out-of-order",
        "VUID-VkDescriptorSetLayoutBindingFlagsCreateInfo-pBindingFlags-03004", variableCountDevice(),
        fixed(flagged({bindingAt(5, uniform), bindingAt(2, uniform)}, {variableBit, 0})),
        fixed(flagged({bindingAt(5, uniform), bindingAt(2, uniform)}, {0, variableBit})));
    both("with-a-variable-count-on-a-dynamic-binding",
        "VUID-VkDescriptorSetLayoutBindingFlagsCreateInfo-pBindingFlags-03015", variableCountDevice(),
        fixed(flagged({bindingAt(0, uniform)}, {variableBit})),
        fixed(flagged({bindingAt(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)}, {variableBit})));

    // The layout of a push descriptor set holds the kinds a push carries, and no
    // more of them than a push does.
    both("of-push-descriptors-with-a-dynamic-binding", "VUID-VkDescriptorSetLayoutCreateInfo-flags-00280",
        pushDescriptorDevice(), fixed(pushLayoutOf({bindingAt(0, uniform)})),
        fixed(pushLayoutOf({bindingAt(0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC)})));
    both("of-push-descriptors-with-an-inline-uniform-block", "VUID-VkDescriptorSetLayoutCreateInfo-flags-02208",
        pushInlineDevice(), fixed(pushLayoutOf({bindingAt(0, uniform)})),
        fixed(pushLayoutOf({bindingAt(0, VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 16)})));
    DescriptorSetLayoutSpec pushMutable = pushLayoutOf({bindingAt(0, VK_DESCRIPTOR_TYPE_MUTABLE_EXT)});
    pushMutable.mutableLists = std::vector<std::vector<VkDescriptorType>> {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}};
    both("of-push-descriptors-with-a-mutable-binding", "VUID-VkDescriptorSetLayoutCreateInfo-flags-04591",
        pushMutableDevice(), fixed(pushLayoutOf({bindingAt(0, uniform)})), fixed(pushMutable));
    both("of-more-push-descriptors-than-the-device-pushes", "VUID-VkDescriptorSetLayoutCreateInfo-flags-00281",
        pushDescriptorDevice(),
        [](const Limits& l) { return pushLayoutOf({bindingAt(0, uniform, l.maxPushDescriptors)}); },
        [](const Limits& l) { return pushLayoutOf({bindingAt(0, uniform, over(l.maxPushDescriptors))}); });
    both("of-push-descriptors-in-two-bindings-past-the-most-a-device-pushes",
        "VUID-VkDescriptorSetLayoutCreateInfo-flags-00281", pushDescriptorDevice(),
        [](const Limits& l) { return pushLayoutOf({bindingAt(0, uniform, l.maxPushDescriptors - 1), bindingAt(1, uniform)}); },
        [](const Limits& l) { return pushLayoutOf({bindingAt(0, uniform, l.maxPushDescriptors), bindingAt(1, uniform)}); });

    // A binding number names one binding.
    both("with-a-binding-number-named-twice", "VUID-VkDescriptorSetLayoutCreateInfo-binding-00279", plainDevice(),
        fixed(layoutOfBindings({bindingAt(0, uniform), bindingAt(1, uniform)})),
        fixed(layoutOfBindings({bindingAt(0, uniform), bindingAt(0, uniform)})));
    both("with-a-binding-number-named-twice-out-of-order", "VUID-VkDescriptorSetLayoutCreateInfo-binding-00279",
        plainDevice(), fixed(layoutOfBindings({bindingAt(2, uniform), bindingAt(0, uniform), bindingAt(1, uniform)})),
        fixed(layoutOfBindings({bindingAt(1, uniform), bindingAt(0, uniform), bindingAt(1, uniform)})));
    both("with-a-binding-number-named-twice-where-one-holds-no-descriptors",
        "VUID-VkDescriptorSetLayoutCreateInfo-binding-00279", plainDevice(),
        fixed(layoutOfBindings({bindingAt(0, uniform, 0), bindingAt(1, uniform)})),
        fixed(layoutOfBindings({bindingAt(0, uniform, 0), bindingAt(0, uniform)})));

    // What the layer keeps of a layout does not change what the host makes of one.
    checks.push_back(controls("descriptor-set-layout-of-bindings-numbered-out-of-order-and-apart-is-served", plainDevice(),
        nullptr,
        [](Stream& s, const Limits&, bool reply) {
            encodeCreateDescriptorSetLayout(s, deviceId,
                layoutOfBindings({bindingAt(9, uniform), bindingAt(3, uniform, 0), bindingAt(0, uniform, 2)}), validId, reply);
        },
        true));
    return checks;
}

// ---------------------------------------------------------------- pipeline layout of the sets

using LayoutsOfSets = std::function<std::vector<DescriptorSetLayoutSpec>(const Limits&)>;

// The set layouts, from the id given, and the pipeline layout of all of them.
Call pipelineLayoutOfSets(LayoutsOfSets sets, std::uint64_t firstId, std::uint64_t layoutObject)
{
    return [sets, firstId, layoutObject](Stream& s, const Limits& l, bool reply) {
        const std::vector<DescriptorSetLayoutSpec> specs = sets(l);
        std::vector<std::uint64_t> ids;
        for (std::size_t i = 0; i < specs.size(); ++i) {
            encodeCreateDescriptorSetLayout(s, deviceId, specs[i], firstId + i);
            ids.push_back(firstId + i);
        }
        encodePipelineLayout(s, deviceId, {ids, {}}, layoutObject, reply);
    };
}

constexpr std::uint64_t validLayoutsAt = 200;
constexpr std::uint64_t invalidLayoutsAt = 210;

Check layoutOfSetsCheck(const char* name, const char* rule, const DeviceExtras& device, LayoutsOfSets valid,
    LayoutsOfSets invalid)
{
    return {name, layoutCommand, rule, device, nullptr, pipelineLayoutOfSets(valid, validLayoutsAt, validId),
        pipelineLayoutOfSets(invalid, invalidLayoutsAt, invalidId), true};
}

// The most dynamic uniform and storage buffers of one layout that the device's own limits allow
// together.
std::pair<std::uint32_t, std::uint32_t> mostDynamicBuffers(const Limits& l)
{
    std::uint32_t uniforms = l.maxDescriptorSetUniformBuffersDynamic;
    std::uint32_t storages = l.maxDescriptorSetStorageBuffersDynamic;
    if (l.widestDynamicTotal) {
        uniforms = std::min(uniforms, l.widestDynamicTotal);
        storages = std::min(storages, l.widestDynamicTotal - uniforms);
    }
    return {uniforms, storages};
}

[[noreturn]] void skipRow(const char* why)
{
    std::fprintf(stderr, "%s; skipping\n", why);
    std::exit(77);
}

// Whether the rows that create a set layout of 2^31 dynamic descriptors in each of two bindings are asked for. The
// layer holds a pipeline layout to the sum of its set layouts, which a 32-bit sum would wrap, so the rows send such
// layouts; a set layout of that many dynamic uniform buffers faults the host's own descriptor set layout creation
// (kk_CreateDescriptorSetLayout) on the real driver, so they run only where the environment asks for them.
bool wideDynamicLayoutsAsked()
{
    const char* asked = std::getenv("UML_TEST_VENUS_WIDE_DYNAMIC_LAYOUTS");
    return asked != nullptr && std::strcmp(asked, "1") == 0;
}

std::vector<Check> pipelineLayoutMetadataChecks()
{
    std::vector<Check> checks;
    constexpr VkDescriptorType uniform = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;

    checks.push_back(layoutOfSetsCheck("pipeline-layout-of-two-push-descriptor-set-layouts",
        "VUID-VkPipelineLayoutCreateInfo-pSetLayouts-00293", pushDescriptorDevice(),
        [](const Limits&) {
            return std::vector<DescriptorSetLayoutSpec> {pushLayoutOf({bindingAt(0, uniform)}),
                layoutOfBindings({bindingAt(0, uniform)})};
        },
        [](const Limits&) {
            return std::vector<DescriptorSetLayoutSpec> {pushLayoutOf({bindingAt(0, uniform)}),
                pushLayoutOf({bindingAt(0, uniform)})};
        }));

    // The dynamic descriptors of all the layouts are no more than the device's
    // widest bound: the layout at that bound is served, and one descriptor more
    // is not.
    checks.push_back(layoutOfSetsCheck("pipeline-layout-of-more-dynamic-uniform-buffers-than-the-device-has",
        "VUID-VkPipelineLayoutCreateInfo-pSetLayouts-03038", plainDevice(),
        [](const Limits& l) {
            return std::vector<DescriptorSetLayoutSpec> {dynamicLayoutOf(l.widestDynamicUniform, 0)};
        },
        [](const Limits& l) {
            return std::vector<DescriptorSetLayoutSpec> {dynamicLayoutOf(l.widestDynamicUniform, 0), dynamicLayoutOf(1, 0)};
        }));
    checks.push_back(layoutOfSetsCheck("pipeline-layout-of-more-dynamic-uniform-buffers-in-one-layout-than-the-device-has",
        "VUID-VkPipelineLayoutCreateInfo-pSetLayouts-03038", plainDevice(),
        [](const Limits& l) {
            return std::vector<DescriptorSetLayoutSpec> {dynamicLayoutOf(l.widestDynamicUniform, 0)};
        },
        [](const Limits& l) {
            return std::vector<DescriptorSetLayoutSpec> {dynamicLayoutOf(over(l.widestDynamicUniform), 0)};
        }));
    checks.push_back(layoutOfSetsCheck("pipeline-layout-of-more-dynamic-storage-buffers-than-the-device-has",
        "VUID-VkPipelineLayoutCreateInfo-pSetLayouts-03040", plainDevice(),
        [](const Limits& l) {
            return std::vector<DescriptorSetLayoutSpec> {dynamicLayoutOf(0, l.widestDynamicStorage)};
        },
        [](const Limits& l) {
            return std::vector<DescriptorSetLayoutSpec> {dynamicLayoutOf(0, l.widestDynamicStorage), dynamicLayoutOf(0, 1)};
        }));
    checks.push_back(layoutOfSetsCheck("pipeline-layout-of-more-dynamic-storage-buffers-in-one-layout-than-the-device-has",
        "VUID-VkPipelineLayoutCreateInfo-pSetLayouts-03040", plainDevice(),
        [](const Limits& l) {
            return std::vector<DescriptorSetLayoutSpec> {dynamicLayoutOf(0, l.widestDynamicStorage)};
        },
        [](const Limits& l) {
            return std::vector<DescriptorSetLayoutSpec> {dynamicLayoutOf(0, over(l.widestDynamicStorage))};
        }));
    // The dynamic buffers of both kinds together, which a device states with
    // maintenance7 and the layer holds a layout to when the guest is offered it.
    checks.push_back(layoutOfSetsCheck("pipeline-layout-of-more-dynamic-buffers-in-all-than-the-device-has",
        "VUID-VkPipelineLayoutCreateInfo-pSetLayouts-10006", maintenance7Device(),
        [](const Limits& l) {
            if (!l.widestDynamicTotal)
                skipRow("the device states no total of dynamic buffers");
            const std::uint32_t storages = std::min(l.widestDynamicStorage, l.widestDynamicTotal);
            const std::uint32_t uniforms = l.widestDynamicTotal - storages;
            if (uniforms > l.widestDynamicUniform)
                skipRow("the totals of the dynamic buffers of the device leave no layout that only the sum breaks");
            return std::vector<DescriptorSetLayoutSpec> {dynamicLayoutOf(uniforms, storages)};
        },
        [](const Limits& l) {
            if (!l.widestDynamicTotal)
                skipRow("the device states no total of dynamic buffers");
            const std::uint32_t storages = std::min(l.widestDynamicStorage, l.widestDynamicTotal);
            const std::uint32_t uniforms = l.widestDynamicTotal + 1 - storages;
            if (uniforms > l.widestDynamicUniform)
                skipRow("the totals of the dynamic buffers of the device leave no layout that only the sum breaks");
            return std::vector<DescriptorSetLayoutSpec> {dynamicLayoutOf(uniforms, storages)};
        }));
    // The dynamic descriptors of a layout are counted in more than 32 bits.
    checks.push_back(layoutOfSetsCheck("pipeline-layout-of-dynamic-uniform-buffers-whose-count-wraps-in-32-bits",
        "VUID-VkPipelineLayoutCreateInfo-pSetLayouts-03038", plainDevice(),
        [](const Limits& l) {
            if (!wideDynamicLayoutsAsked())
                skipRow("a set layout of 2^31 dynamic descriptors is sent only when UML_TEST_VENUS_WIDE_DYNAMIC_LAYOUTS=1");
            return std::vector<DescriptorSetLayoutSpec> {dynamicLayoutOf(l.maxDescriptorSetUniformBuffersDynamic, 0)};
        },
        [](const Limits&) {
            DescriptorSetLayoutSpec wide;
            wide.bindings = {bindingAt(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 0x80000000U),
                bindingAt(1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 0x80000000U)};
            return std::vector<DescriptorSetLayoutSpec> {wide};
        }));
    checks.push_back(layoutOfSetsCheck("pipeline-layout-of-dynamic-storage-buffers-whose-count-wraps-in-32-bits",
        "VUID-VkPipelineLayoutCreateInfo-pSetLayouts-03040", plainDevice(),
        [](const Limits& l) {
            if (!wideDynamicLayoutsAsked())
                skipRow("a set layout of 2^31 dynamic descriptors is sent only when UML_TEST_VENUS_WIDE_DYNAMIC_LAYOUTS=1");
            return std::vector<DescriptorSetLayoutSpec> {dynamicLayoutOf(0, l.maxDescriptorSetStorageBuffersDynamic)};
        },
        [](const Limits&) {
            DescriptorSetLayoutSpec wide;
            wide.bindings = {bindingAt(0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 0x80000000U),
                bindingAt(1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 0x80000000U)};
            return std::vector<DescriptorSetLayoutSpec> {wide};
        }));
    // A layout of the sets that holds no dynamic descriptors adds none.
    checks.push_back(controls("pipeline-layout-of-the-widest-dynamic-layout-and-plain-layouts-is-served", plainDevice(),
        nullptr,
        pipelineLayoutOfSets(
            [](const Limits& l) {
                const auto most = mostDynamicBuffers(l);
                return std::vector<DescriptorSetLayoutSpec> {layoutOfBindings({bindingAt(0, uniform)}),
                    dynamicLayoutOf(most.first, most.second), layoutOfBindings({})};
            },
            validLayoutsAt, validId),
        true));
    return checks;
}

// ---------------------------------------------------------------- allocation of the sets

std::vector<Check> descriptorSetAllocationChecks()
{
    std::vector<Check> checks;
    constexpr const char* command = "vkAllocateDescriptorSets";

    // A binding of up to four descriptors that takes a variable count.
    const Fixture variableLayout = [](Session& session, const Limits&) {
        send(session, [](Stream& s) {
            DescriptorSetLayoutSpec spec = layoutOfBindings({bindingAt(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4)});
            spec.flagValues = {variableBit};
            encodeCreateDescriptorSetLayout(s, deviceId, spec, setLayoutId);
            encodeDescriptorPool(s, deviceId, descriptorPoolId, 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 8);
        });
    };
    const auto variableCounts = [](std::uint32_t count, std::uint64_t firstSet) -> Call {
        return [count, firstSet](Stream& s, const Limits&, bool reply) {
            AllocateSpec spec {descriptorPoolId, {setLayoutId}, std::nullopt};
            spec.variableValues = {count};
            encodeAllocateDescriptorSets(s, deviceId, spec, firstSet, reply);
        };
    };
    checks.push_back({"descriptor-set-allocation-of-more-variable-descriptors-than-the-binding-holds", command,
        "VUID-VkDescriptorSetAllocateInfo-pSetLayouts-09380", variableCountDevice(), variableLayout,
        variableCounts(4, validSetId), variableCounts(5, invalidSetId), true});
    checks.push_back({"descriptor-set-allocation-of-more-variable-descriptors-than-the-binding-holds-by-far", command,
        "VUID-VkDescriptorSetAllocateInfo-pSetLayouts-09380", variableCountDevice(), variableLayout,
        variableCounts(4, validSetId), variableCounts(0xffffffffU, invalidSetId), true});
    checks.push_back(controls("descriptor-set-allocation-of-no-variable-descriptors-is-served", variableCountDevice(),
        variableLayout, variableCounts(0, validSetId), true));

    // The sets of a push descriptor layout are not allocated.
    const Fixture plainAndPushLayouts = [](Session& session, const Limits&) {
        send(session, [](Stream& s) {
            encodeCreateDescriptorSetLayout(s, deviceId, bindingOf(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), setLayoutId);
            encodeCreateDescriptorSetLayout(s, deviceId, pushLayoutOf({bindingAt(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)}),
                pushSetLayoutId);
            encodeDescriptorPool(s, deviceId, descriptorPoolId, 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2);
        });
    };
    const auto allocateOf = [](std::uint64_t layout, std::uint64_t firstSet) -> Call {
        return [layout, firstSet](Stream& s, const Limits&, bool reply) {
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {layout}, std::nullopt}, firstSet, reply);
        };
    };
    checks.push_back({"descriptor-set-allocation-of-a-push-descriptor-layout", command,
        "VUID-VkDescriptorSetAllocateInfo-pSetLayouts-00308", pushDescriptorDevice(), plainAndPushLayouts,
        allocateOf(setLayoutId, validSetId), allocateOf(pushSetLayoutId, invalidSetId), true});
    checks.push_back({"descriptor-set-allocation-of-no-layout", command,
        "VUID-VkDescriptorSetAllocateInfo-pSetLayouts-parameter", plainDevice(), plainAndPushLayouts,
        allocateOf(setLayoutId, validSetId), allocateOf(0, invalidSetId), true});
    return checks;
}

// ---------------------------------------------------------------- binds and pushes of the sets

// A pipeline layout of one empty set layout, a set of it, a set of a layout whose dynamic descriptors of the two
// kinds together are 2^32 (which a 32-bit count would make none), and a command buffer that is recording. The
// layout is sent only where the environment asks for the wide rows (wideDynamicLayoutsAsked above).
Fixture wideSetOfDynamicBuffers()
{
    return [](Session& session, const Limits& limits) {
        if (!wideDynamicLayoutsAsked())
            skipRow("a set layout of 2^31 dynamic descriptors is sent only when UML_TEST_VENUS_WIDE_DYNAMIC_LAYOUTS=1");
        send(session, [](Stream& s) {
            encodeCreateDescriptorSetLayout(s, deviceId, {}, emptySetLayoutId);
            DescriptorSetLayoutSpec wide;
            wide.bindings = {bindingAt(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 0x80000000U),
                bindingAt(1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 0x80000000U)};
            encodeCreateDescriptorSetLayout(s, deviceId, wide, dynamicSetLayoutId);
            encodePipelineLayout(s, deviceId, {{emptySetLayoutId}, {}}, narrowLayoutId);
            DescriptorPoolSpec pool;
            pool.maxSets = 2;
            pool.sizes = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 0x80000000U},
                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 0x80000000U}};
            encodeCreateDescriptorPool(s, deviceId, pool, descriptorPoolId);
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {emptySetLayoutId}, std::nullopt}, validSetId);
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {dynamicSetLayoutId}, std::nullopt}, dynamicSetId);
        });
        recording()(session, limits);
    };
}

// A pipeline layout of two set layouts, the second of one dynamic uniform
// buffer, a set of each, and a command buffer that is recording.
Fixture twoLayoutsOfSets()
{
    return [](Session& session, const Limits& limits) {
        send(session, [](Stream& s) {
            encodeCreateDescriptorSetLayout(s, deviceId, bindingOf(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), setLayoutId);
            encodeCreateDescriptorSetLayout(s, deviceId, dynamicLayoutOf(1, 1), dynamicSetLayoutId);
            encodePipelineLayout(s, deviceId, {{setLayoutId, dynamicSetLayoutId}, {}}, narrowLayoutId);
            DescriptorPoolSpec pool;
            pool.maxSets = 2;
            pool.sizes = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1},
                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1}};
            encodeCreateDescriptorPool(s, deviceId, pool, descriptorPoolId);
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {setLayoutId}, std::nullopt}, validSetId);
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {dynamicSetLayoutId}, std::nullopt}, dynamicSetId);
        });
        recording()(session, limits);
    };
}

std::vector<Check> descriptorSetMetadataBindChecks()
{
    std::vector<Check> checks;
    for (const bool v2 : {false, true}) {
        const DeviceExtras device = v2 ? descriptorSets2Device() : plainDevice();
        const char* command = v2 ? "vkCmdBindDescriptorSets2" : "vkCmdBindDescriptorSets";
        const std::string version = v2 ? "bind-descriptor-sets-2" : "bind-descriptor-sets";
        const char* firstRule = v2 ? "VUID-VkBindDescriptorSetsInfo-firstSet-00360"
                                   : "VUID-vkCmdBindDescriptorSets-firstSet-00360";
        const char* countRule = v2 ? "VUID-VkBindDescriptorSetsInfo-dynamicOffsetCount-00359"
                                   : "VUID-vkCmdBindDescriptorSets-dynamicOffsetCount-00359";
        const char* layoutOfSetRule = v2 ? "VUID-VkBindDescriptorSetsInfo-pDescriptorSets-00358"
                                         : "VUID-vkCmdBindDescriptorSets-pDescriptorSets-00358";
        const char* layoutRule = v2 ? "VUID-VkBindDescriptorSetsInfo-None-09495"
                                    : "VUID-vkCmdBindDescriptorSets-layout-parameter";
        const auto bind = [v2](std::uint64_t layout, std::uint32_t first, std::vector<std::uint64_t> sets,
                              std::uint32_t offsets, bool absent = false) -> Call {
            return [=](Stream& s, const Limits&, bool) {
                encodeBindDescriptorSets(s, commandBufferId, v2, layout, first, sets, offsets, absent);
            };
        };
        // The set of the plain layout, then the set of the dynamic one with its two offsets.
        const Call valid = bind(narrowLayoutId, 0, {validSetId, dynamicSetId}, 2);
        const auto row = [&](const std::string& what, const char* rule, Call invalid) {
            checks.push_back(recordingCheck(keep(version + what), command, rule, device, twoLayoutsOfSets(), valid,
                std::move(invalid)));
        };
        row("-past-the-last-set-of-the-layout", firstRule, bind(narrowLayoutId, 1, {dynamicSetId, dynamicSetId}, 4));
        row("-from-a-first-set-whose-end-wraps", firstRule, bind(narrowLayoutId, 0xffffffffU, {dynamicSetId, dynamicSetId}, 4));
        row("-of-a-set-with-dynamic-descriptors-the-layout-has-none-for", layoutOfSetRule,
            bind(narrowLayoutId, 0, {dynamicSetId, validSetId}, 2));
        row("-of-a-set-with-no-dynamic-descriptors-the-layout-has-some-for", layoutOfSetRule,
            bind(narrowLayoutId, 0, {validSetId, validSetId}, 0));
        row("-with-fewer-offsets-than-dynamic-descriptors", countRule, bind(narrowLayoutId, 0, {validSetId, dynamicSetId}, 1));
        row("-with-no-offsets-for-dynamic-descriptors", countRule, bind(narrowLayoutId, 0, {validSetId, dynamicSetId}, 0));
        row("-with-more-offsets-than-dynamic-descriptors", countRule, bind(narrowLayoutId, 0, {validSetId, dynamicSetId}, 3));
        row("-with-offsets-for-sets-that-have-none", countRule, bind(narrowLayoutId, 0, {validSetId}, 1));
        row("-of-no-layout", layoutRule, bind(0, 0, {validSetId, dynamicSetId}, 2));
        // The array of offsets that the count names is not on the wire.
        if (v2) {
            row("-with-an-array-of-offsets-that-is-left-out", "VUID-VkBindDescriptorSetsInfo-pDynamicOffsets-parameter",
                bind(narrowLayoutId, 0, {validSetId, dynamicSetId}, 2, true));
        } else {
            checks.push_back({keep(version + "-with-an-array-of-offsets-that-is-left-out"), command,
                "VUID-vkCmdBindDescriptorSets-pDynamicOffsets-parameter", device, twoLayoutsOfSets(), valid,
                bind(narrowLayoutId, 0, {validSetId, dynamicSetId}, 2, true), false, true});
        }
        // The dynamic descriptors of both kinds of one layout are counted in more than 32 bits: a set of 2^32 of
        // them is not one of a layout that has none.
        checks.push_back(recordingCheck(keep(version + "-of-a-set-whose-dynamic-descriptors-of-both-kinds-wrap-in-32-bits"),
            command, layoutOfSetRule, device, wideSetOfDynamicBuffers(), bind(narrowLayoutId, 0, {validSetId}, 0),
            bind(narrowLayoutId, 0, {dynamicSetId}, 0)));
        // What the layer accepts of a bind that the layout and the sets agree on.
        checks.push_back(controls(keep(version + "-of-the-first-set-alone-is-served"), device, twoLayoutsOfSets(),
            bind(narrowLayoutId, 0, {validSetId}, 0)));
        checks.push_back(controls(keep(version + "-of-the-last-set-alone-is-served"), device, twoLayoutsOfSets(),
            bind(narrowLayoutId, 1, {dynamicSetId}, 2)));
        checks.push_back(controls(keep(version + "-of-no-sets-is-served"), device, twoLayoutsOfSets(),
            bind(narrowLayoutId, 2, {}, 0)));
    }
    return checks;
}

std::vector<Check> descriptorPushMetadataChecks()
{
    std::vector<Check> checks;
    for (const bool v2 : {false, true}) {
        const DeviceExtras device = v2 ? descriptorSets2Device() : pushDescriptorDevice();
        const char* command = v2 ? "vkCmdPushDescriptorSet2" : "vkCmdPushDescriptorSet";
        const std::string version = v2 ? "push-descriptor-set-2" : "push-descriptor-set";
        const char* pushRule = v2 ? "VUID-VkPushDescriptorSetInfo-set-00365" : "VUID-vkCmdPushDescriptorSet-set-00365";
        const char* writesRule = v2 ? "VUID-VkPushDescriptorSetInfo-pDescriptorWrites-06494"
                                    : "VUID-vkCmdPushDescriptorSet-pDescriptorWrites-06494";
        const char* layoutRule = v2 ? "VUID-VkPushDescriptorSetInfo-None-09495" : "VUID-vkCmdPushDescriptorSet-layout-parameter";
        // The push set is the last of the layout, and the sets before it are empty.
        const auto push = [v2](std::uint64_t layout, bool pushSet, WriteSpec write) -> Call {
            return [=](Stream& s, const Limits& l, bool) {
                encodePushDescriptorWrites(s, commandBufferId, v2, layout, pushSet ? l.maxBoundDescriptorSets - 1 : 0, {write});
            };
        };
        const WriteSpec uniform = writeOf(0, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bufferId);
        const Call valid = push(layoutId, true, uniform);
        const auto row = [&](const std::string& what, const char* rule, Call invalid) {
            checks.push_back(recordingCheck(keep(version + what), command, rule, device, setToPush(), valid,
                std::move(invalid)));
        };
        row("-of-a-set-that-is-not-a-push-set", pushRule, push(layoutId, false, uniform));
        row("-of-no-layout", layoutRule, push(0, true, uniform));
        row("-to-a-binding-the-layout-lacks", "VUID-VkWriteDescriptorSet-dstBinding-00316",
            push(layoutId, true, writeOf(0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bufferId)));
        row("-of-a-type-the-binding-lacks", "VUID-VkWriteDescriptorSet-descriptorType-00319",
            push(layoutId, true, writeOf(0, 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, bufferId)));
        row("-past-the-end-of-the-binding", "VUID-VkWriteDescriptorSet-dstArrayElement-00321",
            push(layoutId, true, writeOf(0, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bufferId, 2)));
        row("-from-an-element-past-the-end-of-the-binding", "VUID-VkWriteDescriptorSet-dstArrayElement-00321",
            push(layoutId, true, writeOf(0, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bufferId, 1, 1)));
        WriteSpec absent = uniform;
        absent.absent = true;
        row("-with-no-buffers-for-a-buffer-binding", "VUID-VkWriteDescriptorSet-descriptorType-00324",
            push(layoutId, true, absent));
        // The images of an image binding: the rule of the command that pushes.
        const WriteSpec image = writeOf(0, 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, viewId);
        WriteSpec noImages = image;
        noImages.absent = true;
        checks.push_back(recordingCheck(keep(version + "-with-no-images-for-an-image-binding"), command, writesRule,
            device, setToPushImage(), push(layoutId, true, image), push(layoutId, true, noImages)));
        checks.push_back(controls(keep(version + "-of-no-writes-is-served"), device, setToPush(),
            [v2](Stream& s, const Limits& l, bool) {
                encodePushDescriptorWrites(s, commandBufferId, v2, layoutId, l.maxBoundDescriptorSets - 1, {});
            }));
    }
    return checks;
}

// ---------------------------------------------------------------- updates of the sets

// A layout of every kind of binding a write or a copy names, a pool of them, two sets,
// and the objects the writes name, the first set written throughout.
//   0: two uniform buffers, 1: one uniform buffer (so a range goes on from 0 to 1),
//   2: one storage buffer, 3: one sampled image, 4: one uniform texel buffer, 5: none.
Fixture descriptorTargets()
{
    return [](Session& session, const Limits& limits) {
        bufferOf(VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
            VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT)(session, limits);
        imageWithView()(session, limits);
        send(session, [](Stream& s) {
            encodeCreateBufferView(s, deviceId, bufferId, bufferViewId);
            encodeCreateDescriptorSetLayout(s, deviceId,
                layoutOfBindings({bindingAt(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2),
                    bindingAt(1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), bindingAt(2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
                    bindingAt(3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE), bindingAt(4, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER),
                    bindingAt(5, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0),
                    bindingAt(6, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC),
                    bindingAt(7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC)}),
                updateLayoutId);
            DescriptorPoolSpec pool;
            pool.maxSets = 2;
            pool.sizes = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 8}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4},
                {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4}, {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 4},
                {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 2}};
            encodeCreateDescriptorPool(s, deviceId, pool, descriptorPoolId);
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {updateLayoutId, updateLayoutId}, std::nullopt},
                updateSetId);
            encodeUpdateDescriptorSets(s, deviceId,
                {writeOf(updateSetId, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bufferId, 3),
                    writeOf(updateSetId, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, bufferId),
                    writeOf(updateSetId, 3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, viewId),
                    writeOf(updateSetId, 4, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, bufferViewId)});
        });
    };
}

std::vector<Check> descriptorUpdateChecks()
{
    std::vector<Check> checks;
    constexpr const char* command = "vkUpdateDescriptorSets";
    const DeviceExtras device = plainDevice();
    const auto update = [](WriteSpec write) -> Call {
        return [write](Stream& s, const Limits&, bool) { encodeUpdateDescriptorSets(s, deviceId, {write}); };
    };
    const WriteSpec uniform = writeOf(updateSetId, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bufferId);
    const Call valid = update(uniform);
    const auto row = [&](const char* name, const char* rule, Call invalid, Call nearest = nullptr) {
        checks.push_back(recordingCheck(name, command, rule, device, descriptorTargets(), nearest ? nearest : valid,
            std::move(invalid)));
    };
    const auto withSet = [&](std::uint64_t set) { WriteSpec w = uniform; w.set = set; return w; };

    row("update-descriptor-sets-of-no-set", "VUID-VkWriteDescriptorSet-dstSet-00320", update(withSet(0)));
    row("update-descriptor-sets-of-a-binding-the-layout-lacks", "VUID-VkWriteDescriptorSet-dstBinding-00316",
        update(writeOf(updateSetId, 9, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bufferId)));
    row("update-descriptor-sets-of-a-binding-numbered-far-past-the-last", "VUID-VkWriteDescriptorSet-dstBinding-00316",
        update(writeOf(updateSetId, 0xffffffffU, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bufferId)));
    row("update-descriptor-sets-of-a-binding-that-holds-no-descriptors", "VUID-VkWriteDescriptorSet-dstBinding-00316",
        update(writeOf(updateSetId, 5, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bufferId)));
    row("update-descriptor-sets-of-a-type-the-binding-lacks", "VUID-VkWriteDescriptorSet-descriptorType-00319",
        update(writeOf(updateSetId, 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, bufferId)));
    row("update-descriptor-sets-from-an-element-past-the-last-binding", "VUID-VkWriteDescriptorSet-dstArrayElement-00321",
        update(writeOf(updateSetId, 7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, bufferId, 1, 1)),
        update(writeOf(updateSetId, 7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, bufferId, 1, 0)));
    // An element and a count whose sum wraps past 2^32 reach no further than the end.
    row("update-descriptor-sets-from-an-element-whose-end-wraps", "VUID-VkWriteDescriptorSet-dstArrayElement-00321",
        update(writeOf(updateSetId, 7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, bufferId, 1, 0xffffffffU)),
        update(writeOf(updateSetId, 7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, bufferId, 1, 0)));
    // An element past a binding goes on into the next, which holds another type.
    row("update-descriptor-sets-from-an-element-past-a-binding-into-one-of-another-type",
        "VUID-VkWriteDescriptorSet-descriptorCount-00317",
        update(writeOf(updateSetId, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, bufferId, 1, 1)),
        update(writeOf(updateSetId, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, bufferId, 1, 0)));
    row("update-descriptor-sets-of-a-range-that-goes-on-into-a-binding-of-another-type",
        "VUID-VkWriteDescriptorSet-descriptorCount-00317",
        update(writeOf(updateSetId, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bufferId, 2)),
        update(writeOf(updateSetId, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bufferId, 1)));
    // The range goes on from a binding into the next of the same type.
    checks.push_back(controls("update-descriptor-sets-of-a-range-that-goes-on-into-the-next-binding-is-served", device,
        descriptorTargets(), update(writeOf(updateSetId, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bufferId, 3))));
    checks.push_back(controls("update-descriptor-sets-of-a-range-from-the-last-element-of-a-binding-is-served", device,
        descriptorTargets(), update(writeOf(updateSetId, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bufferId, 2, 1))));
    WriteSpec noBuffers = uniform;
    noBuffers.absent = true;
    row("update-descriptor-sets-with-no-buffers-for-a-buffer-binding", "VUID-VkWriteDescriptorSet-descriptorType-00324",
        update(noBuffers));
    WriteSpec noImages = writeOf(updateSetId, 3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, viewId);
    const Call validImage = update(noImages);
    noImages.absent = true;
    row("update-descriptor-sets-with-no-images-for-an-image-binding", "VUID-vkUpdateDescriptorSets-pDescriptorWrites-06493",
        update(noImages), validImage);
    WriteSpec noTexels = writeOf(updateSetId, 4, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, bufferViewId);
    const Call validTexel = update(noTexels);
    noTexels.absent = true;
    row("update-descriptor-sets-with-no-views-for-a-texel-buffer-binding", "VUID-VkWriteDescriptorSet-descriptorType-02994",
        update(noTexels), validTexel);
    // Every kind of buffer binding names its buffers.
    WriteSpec noStorage = writeOf(updateSetId, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, bufferId);
    const Call validStorage = update(noStorage);
    noStorage.absent = true;
    row("update-descriptor-sets-with-no-buffers-for-a-storage-buffer-binding", "VUID-VkWriteDescriptorSet-descriptorType-00324",
        update(noStorage), validStorage);
    WriteSpec noDynamicUniform = writeOf(updateSetId, 6, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, bufferId);
    const Call validDynamicUniform = update(noDynamicUniform);
    noDynamicUniform.absent = true;
    row("update-descriptor-sets-with-no-buffers-for-a-dynamic-uniform-buffer-binding",
        "VUID-VkWriteDescriptorSet-descriptorType-00324", update(noDynamicUniform), validDynamicUniform);
    WriteSpec noDynamicStorage = writeOf(updateSetId, 7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, bufferId);
    const Call validDynamicStorage = update(noDynamicStorage);
    noDynamicStorage.absent = true;
    row("update-descriptor-sets-with-no-buffers-for-a-dynamic-storage-buffer-binding",
        "VUID-VkWriteDescriptorSet-descriptorType-00324", update(noDynamicStorage), validDynamicStorage);
    // A write of no descriptors names none.
    WriteSpec noDescriptors = uniform;
    noDescriptors.count = 0;
    noDescriptors.absent = true;
    checks.push_back(controls("update-descriptor-sets-of-a-write-of-no-descriptors-is-served", device, descriptorTargets(),
        update(noDescriptors)));
    // The writes after the first are held to the layout as the first is.
    row("update-descriptor-sets-of-a-second-write-to-a-binding-the-layout-lacks", "VUID-VkWriteDescriptorSet-dstBinding-00316",
        [uniform](Stream& s, const Limits&, bool) {
            encodeUpdateDescriptorSets(s, deviceId, {uniform, writeOf(updateSetId, 9, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bufferId)});
        },
        [uniform](Stream& s, const Limits&, bool) { encodeUpdateDescriptorSets(s, deviceId, {uniform, uniform}); });
    // A write to the second set, which no write made before.
    checks.push_back(controls("update-descriptor-sets-of-the-second-set-is-served", device, descriptorTargets(),
        update(withSet(copySetId))));
    checks.push_back(controls("update-descriptor-sets-of-no-writes-and-no-copies-is-served", device, descriptorTargets(),
        [](Stream& s, const Limits&, bool) { encodeUpdateDescriptorSets(s, deviceId, {}); }));

    // Copies.
    const CopySpec copy = {updateSetId, 0, 0, copySetId, 0, 0, 1};
    const Call validCopy = [copy](Stream& s, const Limits&, bool) { encodeUpdateDescriptorSets(s, deviceId, {}, {copy}); };
    const auto copyRow = [&](const char* name, const char* rule, CopySpec bad) {
        row(name, rule, [bad](Stream& s, const Limits&, bool) { encodeUpdateDescriptorSets(s, deviceId, {}, {bad}); },
            validCopy);
    };
    CopySpec noSource = copy;
    noSource.srcSet = 0;
    copyRow("update-descriptor-sets-of-a-copy-from-no-set", "VUID-VkCopyDescriptorSet-srcSet-parameter", noSource);
    CopySpec noTarget = copy;
    noTarget.dstSet = 0;
    copyRow("update-descriptor-sets-of-a-copy-to-no-set", "VUID-VkCopyDescriptorSet-dstSet-parameter", noTarget);
    CopySpec noSourceBinding = copy;
    noSourceBinding.srcBinding = 9;
    copyRow("update-descriptor-sets-of-a-copy-from-a-binding-the-layout-lacks", "VUID-VkCopyDescriptorSet-srcBinding-00345",
        noSourceBinding);
    CopySpec noTargetBinding = copy;
    noTargetBinding.dstBinding = 9;
    copyRow("update-descriptor-sets-of-a-copy-to-a-binding-the-layout-lacks", "VUID-VkCopyDescriptorSet-dstBinding-00347",
        noTargetBinding);
    CopySpec noSourceDescriptors = copy;
    noSourceDescriptors.srcBinding = 5;
    copyRow("update-descriptor-sets-of-a-copy-from-a-binding-that-holds-no-descriptors",
        "VUID-VkCopyDescriptorSet-srcBinding-00345", noSourceDescriptors);
    CopySpec pastSource = {updateSetId, 7, 1, copySetId, 7, 0, 1};
    copyRow("update-descriptor-sets-of-a-copy-from-past-the-end-of-the-last-binding", "VUID-VkCopyDescriptorSet-srcArrayElement-00346",
        pastSource);
    CopySpec pastTarget = {updateSetId, 7, 0, copySetId, 7, 1, 1};
    copyRow("update-descriptor-sets-of-a-copy-to-past-the-end-of-the-last-binding", "VUID-VkCopyDescriptorSet-dstArrayElement-00348",
        pastTarget);
    CopySpec otherType = {updateSetId, 0, 0, copySetId, 2, 0, 1};
    copyRow("update-descriptor-sets-of-a-copy-between-bindings-of-two-types", "VUID-VkCopyDescriptorSet-dstBinding-02632",
        otherType);
    checks.push_back(controls("update-descriptor-sets-of-a-copy-that-goes-on-into-the-next-binding-is-served", device,
        descriptorTargets(),
        [](Stream& s, const Limits&, bool) {
            encodeUpdateDescriptorSets(s, deviceId, {}, {{updateSetId, 0, 0, copySetId, 0, 0, 3}});
        }));
    // A copy goes on into bindings of other types, as the descriptors of both sets do.
    checks.push_back(controls("update-descriptor-sets-of-a-copy-that-goes-on-into-a-binding-of-another-type-is-served",
        device, descriptorTargets(),
        [](Stream& s, const Limits&, bool) {
            encodeUpdateDescriptorSets(s, deviceId, {}, {{updateSetId, 0, 0, copySetId, 0, 0, 4}});
        }));
    // The array of copies that the count names: the generated decoder checks the count against the array.
    checks.push_back({"update-descriptor-sets-with-no-array-for-the-copies", command,
        "VUID-vkUpdateDescriptorSets-pDescriptorCopies-parameter", device, descriptorTargets(), validCopy,
        [copy](Stream& s, const Limits&, bool) { encodeUpdateDescriptorSets(s, deviceId, {}, {copy}, true); }, false,
        true});
    return checks;
}

// A layout of one inline uniform block, a pool that has room for one, and a set.
Fixture inlineBlockTargets()
{
    return [](Session& session, const Limits&) {
        send(session, [](Stream& s) {
            encodeCreateDescriptorSetLayout(s, deviceId,
                layoutOfBindings({bindingAt(0, VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 16)}), inlineSetLayoutId);
            DescriptorPoolSpec pool;
            pool.maxSets = 1;
            pool.sizes = {{VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 16}};
            pool.inlineBindings = 1;
            encodeCreateDescriptorPool(s, deviceId, pool, descriptorPoolId);
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {inlineSetLayoutId}, std::nullopt}, inlineSetId);
        });
    };
}

std::vector<Check> inlineBlockWriteChecks()
{
    std::vector<Check> checks;
    const auto inlineWrite = [](std::uint32_t bytes, bool absent) {
        WriteSpec write = writeOf(inlineSetId, 0, VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 0, 16);
        write.inlineBytes = bytes;
        write.inlineAbsent = absent;
        return write;
    };
    const auto update = [](WriteSpec write) -> Call {
        return [write](Stream& s, const Limits&, bool) { encodeUpdateDescriptorSets(s, deviceId, {write}); };
    };
    const Call valid = update(inlineWrite(16, false));
    // The bytes that the size names: the generated decoder checks the size against the array.
    checks.push_back({"update-descriptor-sets-of-an-inline-block-with-no-bytes", "vkUpdateDescriptorSets",
        "VUID-VkWriteDescriptorSet-descriptorType-02221", inlineUniformDevice(), inlineBlockTargets(), valid,
        update(inlineWrite(16, true)), false, true});
    checks.push_back(recordingCheck("update-descriptor-sets-of-an-inline-block-of-fewer-bytes-than-the-write-names",
        "vkUpdateDescriptorSets", "VUID-VkWriteDescriptorSet-descriptorType-02221", inlineUniformDevice(),
        inlineBlockTargets(), valid, update(inlineWrite(8, false))));
    checks.push_back(recordingCheck("update-descriptor-sets-of-an-inline-block-of-more-bytes-than-the-write-names",
        "vkUpdateDescriptorSets", "VUID-VkWriteDescriptorSet-descriptorType-02221", inlineUniformDevice(),
        inlineBlockTargets(), valid, update(inlineWrite(32, false))));
    return checks;
}

// A layout whose bindings are numbered apart, and the sets of layouts that hold a variable count of descriptors or a
// mutable binding: the writes to them are held to what the layout and the set say.
Fixture sparseTargets()
{
    return [](Session& session, const Limits& limits) {
        bufferOf(VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)(session, limits);
        send(session, [](Stream& s) {
            encodeCreateDescriptorSetLayout(s, deviceId,
                layoutOfBindings({bindingAt(7, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), bindingAt(2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2)}),
                updateLayoutId);
            encodeDescriptorPool(s, deviceId, descriptorPoolId, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 3);
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {updateLayoutId}, std::nullopt}, updateSetId);
        });
    };
}

Fixture variableTargets()
{
    return [](Session& session, const Limits& limits) {
        bufferOf(VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)(session, limits);
        send(session, [](Stream& s) {
            DescriptorSetLayoutSpec spec = layoutOfBindings({bindingAt(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4)});
            spec.flagValues = {variableBit};
            encodeCreateDescriptorSetLayout(s, deviceId, spec, updateLayoutId);
            encodeDescriptorPool(s, deviceId, descriptorPoolId, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4);
            AllocateSpec allocate {descriptorPoolId, {updateLayoutId}, std::nullopt};
            allocate.variableValues = {2};
            encodeAllocateDescriptorSets(s, deviceId, allocate, updateSetId);
        });
    };
}

Fixture mutableTargets()
{
    return [](Session& session, const Limits& limits) {
        bufferOf(VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)(session, limits);
        send(session, [](Stream& s) {
            DescriptorSetLayoutSpec spec = layoutOfBindings({bindingAt(0, VK_DESCRIPTOR_TYPE_MUTABLE_EXT, 2)});
            spec.mutableLists = std::vector<std::vector<VkDescriptorType>> {
                {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}};
            encodeCreateDescriptorSetLayout(s, deviceId, spec, updateLayoutId);
            DescriptorPoolSpec pool;
            pool.maxSets = 1;
            pool.sizes = {{VK_DESCRIPTOR_TYPE_MUTABLE_EXT, 2}};
            pool.mutableLists = std::vector<std::vector<VkDescriptorType>> {
                {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}};
            encodeCreateDescriptorPool(s, deviceId, pool, descriptorPoolId);
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {updateLayoutId}, std::nullopt}, updateSetId);
        });
    };
}

// A mutable binding followed by one of the type a write names: a write that starts in the mutable binding reaches it.
Fixture mutableThenUniformTargets()
{
    return [](Session& session, const Limits& limits) {
        bufferOf(VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)(session, limits);
        send(session, [](Stream& s) {
            DescriptorSetLayoutSpec spec = layoutOfBindings(
                {bindingAt(0, VK_DESCRIPTOR_TYPE_MUTABLE_EXT, 1), bindingAt(1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1)});
            spec.mutableLists = std::vector<std::vector<VkDescriptorType>> {
                {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, {}};
            encodeCreateDescriptorSetLayout(s, deviceId, spec, updateLayoutId);
            DescriptorPoolSpec pool;
            pool.maxSets = 1;
            pool.sizes = {{VK_DESCRIPTOR_TYPE_MUTABLE_EXT, 1}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}};
            pool.mutableLists = std::vector<std::vector<VkDescriptorType>> {
                {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, {}};
            encodeCreateDescriptorPool(s, deviceId, pool, descriptorPoolId);
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {updateLayoutId}, std::nullopt}, updateSetId);
        });
    };
}

std::vector<Check> descriptorSetShapeChecks()
{
    std::vector<Check> checks;
    constexpr const char* command = "vkUpdateDescriptorSets";
    constexpr VkDescriptorType uniform = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    const auto update = [](WriteSpec write) -> Call {
        return [write](Stream& s, const Limits&, bool) { encodeUpdateDescriptorSets(s, deviceId, {write}); };
    };

    // Bindings numbered apart: a lookup finds the numbers the layout has, a range goes on to the binding of the next
    // number and ends with the last.
    const Call sparseValid = update(writeOf(updateSetId, 2, uniform, bufferId, 3));
    const auto sparse = [&](const char* name, const char* rule, WriteSpec bad) {
        checks.push_back(recordingCheck(name, command, rule, plainDevice(), sparseTargets(), sparseValid, update(bad)));
    };
    sparse("update-descriptor-sets-of-a-layout-numbered-apart-to-a-binding-in-the-gap",
        "VUID-VkWriteDescriptorSet-dstBinding-00316", writeOf(updateSetId, 5, uniform, bufferId));
    sparse("update-descriptor-sets-of-a-layout-numbered-apart-to-a-binding-below-the-first",
        "VUID-VkWriteDescriptorSet-dstBinding-00316", writeOf(updateSetId, 0, uniform, bufferId));
    sparse("update-descriptor-sets-of-a-layout-numbered-apart-past-the-last-binding",
        "VUID-VkWriteDescriptorSet-dstArrayElement-00321", writeOf(updateSetId, 2, uniform, bufferId, 4));
    checks.push_back(controls("update-descriptor-sets-of-a-layout-numbered-apart-to-the-last-binding-is-served", plainDevice(),
        sparseTargets(), update(writeOf(updateSetId, 7, uniform, bufferId))));

    // A variable binding holds the descriptors its set was allocated with.
    const Call variableValid = update(writeOf(updateSetId, 0, uniform, bufferId, 2));
    const auto variable = [&](const char* name, WriteSpec bad) {
        checks.push_back(recordingCheck(name, command, "VUID-VkWriteDescriptorSet-dstArrayElement-00321",
            variableCountDevice(), variableTargets(), variableValid, update(bad)));
    };
    variable("update-descriptor-sets-of-more-descriptors-than-the-set-was-allocated-with",
        writeOf(updateSetId, 0, uniform, bufferId, 3));
    variable("update-descriptor-sets-from-an-element-past-the-descriptors-the-set-was-allocated-with",
        writeOf(updateSetId, 0, uniform, bufferId, 1, 2));
    checks.push_back(controls("update-descriptor-sets-of-the-last-descriptor-the-set-was-allocated-with-is-served",
        variableCountDevice(), variableTargets(), update(writeOf(updateSetId, 0, uniform, bufferId, 1, 1))));

    // A mutable binding takes a write of any type that its list holds.
    checks.push_back(controls("update-descriptor-sets-of-a-mutable-binding-is-served", mutableDescriptorDevice(),
        mutableTargets(),
        [](Stream& s, const Limits&, bool) {
            encodeUpdateDescriptorSets(s, deviceId,
                {writeOf(updateSetId, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bufferId),
                    writeOf(updateSetId, 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, bufferId, 1, 1)});
        }));
    checks.push_back(recordingCheck("update-descriptor-sets-of-a-mutable-binding-past-its-last-descriptor", command,
        "VUID-VkWriteDescriptorSet-dstArrayElement-00321", mutableDescriptorDevice(), mutableTargets(),
        update(writeOf(updateSetId, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bufferId, 2)),
        update(writeOf(updateSetId, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bufferId, 3))));
    // A write that starts in a mutable binding goes on to the bindings after it, of the type the write names.
    checks.push_back(controls("update-descriptor-sets-from-a-mutable-binding-on-to-a-binding-of-the-type-written-is-served",
        mutableDescriptorDevice(), mutableThenUniformTargets(), update(writeOf(updateSetId, 0, uniform, bufferId, 2))));
    return checks;
}

// ---------------------------------------------------------------- lifetime of what the layer keeps

std::vector<Row> descriptorLifetimeRows()
{
    std::vector<Row> rows;

    // What a set and a pipeline layout keep of their set layout outlives the set layout.
    rows.push_back(Row {"descriptor-set-layout-destroyed-before-its-set-and-its-pipeline-layout", [](Session& session) {
        const Limits limits = learnLimits(session);
        bufferOf(VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)(session, limits);
        send(session, [](Stream& s) {
            encodeCreateDescriptorSetLayout(s, deviceId, bindingOf(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC), setLayoutId);
            encodePipelineLayout(s, deviceId, {{setLayoutId}, {}}, layoutId);
            encodeCreateDescriptorPool(s, deviceId, {1, {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1}}, std::nullopt, false, std::nullopt},
                descriptorPoolId);
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {setLayoutId}, std::nullopt}, validSetId);
        });
        recording()(session, limits);
        send(session, [](Stream& s) { encodeDestroy(s, destroyDescriptorSetLayout, deviceId, setLayoutId); });

        // The layer holds a bind and a write to what the layout said.
        Stream good;
        encodeBindDescriptorSets(good, commandBufferId, false, layoutId, 0, {validSetId}, 1);
        encodeUpdateDescriptorSets(good, deviceId, {writeOf(validSetId, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, bufferId)});
        require(session.send(good), "a bind and a write that agree with the destroyed layout were refused");
        require(refusalsLogged() == 0, "the renderer refused a call that agrees with the destroyed layout");

        Bystander bystander(plainDevice());
        Stream bad;
        encodeUpdateDescriptorSets(bad, deviceId, {writeOf(validSetId, 3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, bufferId)});
        require(!session.ask(bad).submitted, "a write to a binding the destroyed layout lacked was served");
        require(rendererSaid("vkUpdateDescriptorSets refused: VUID-VkWriteDescriptorSet-dstBinding-00316"),
            "the renderer did not refuse the write to the set of a destroyed layout");
        require(refusalsLogged() == 1, "the renderer did not log the refusal once");
        bystander.requireServed();
    }, true, setupOf(plainDevice())});

    // Whatever the order in which the objects go, nothing of them stays.
    rows.push_back(Row {"descriptor-objects-destroyed-and-reset-in-any-order", [](Session& session) {
        const Limits limits = learnLimits(session);
        send(session, [](Stream& s) {
            encodeCreateDescriptorSetLayout(s, deviceId, dynamicLayoutOf(2, 1), setLayoutId);
            encodeCreateDescriptorSetLayout(s, deviceId, bindingOf(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), emptySetLayoutId);
            encodePipelineLayout(s, deviceId, {{setLayoutId, emptySetLayoutId}, {}}, layoutId);
            encodePipelineLayout(s, deviceId, {{emptySetLayoutId, setLayoutId}, {}}, validId);
            DescriptorPoolSpec pool;
            pool.maxSets = 2;
            pool.sizes = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 4}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 2},
                {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2}};
            encodeCreateDescriptorPool(s, deviceId, pool, descriptorPoolId);
            encodeCreateDescriptorPool(s, deviceId, pool, secondDescriptorPoolId);
            encodeAllocateDescriptorSets(s, deviceId, {descriptorPoolId, {setLayoutId, emptySetLayoutId}, std::nullopt}, validSetId);
            encodeAllocateDescriptorSets(s, deviceId, {secondDescriptorPoolId, {setLayoutId, emptySetLayoutId}, std::nullopt},
                updateSetId);
            // the second pool's sets go with its reset, and it is allocated from again
            encodeResetDescriptorPool(s, deviceId, secondDescriptorPoolId);
            encodeAllocateDescriptorSets(s, deviceId, {secondDescriptorPoolId, {setLayoutId}, std::nullopt}, copySetId);
            // the first pool goes with its sets, then a pipeline layout, then the set layout
            encodeDestroy(s, destroyDescriptorPool, deviceId, descriptorPoolId);
            encodeDestroy(s, destroyPipelineLayout, deviceId, layoutId);
            encodeDestroy(s, destroyDescriptorSetLayout, deviceId, setLayoutId);
        });
        require(refusalsLogged() == 0, "the renderer refused objects that were made and destroyed in order");
        requireFreshContextServed(plainDevice());
        (void)limits;
    }, true, setupOf(plainDevice())});

    // An allocation that the pool cannot serve leaves the sets of no pool and none of what they would keep.
    rows.push_back(Row {"descriptor-set-allocation-that-fails-leaves-nothing", [](Session& session) {
        const Limits limits = learnLimits(session);
        send(session, [](Stream& s) {
            encodeCreateDescriptorSetLayout(s, deviceId, dynamicLayoutOf(1, 0), setLayoutId);
            encodeDescriptorPool(s, deviceId, descriptorPoolId, 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2);
        });
        Stream tooMany;
        encodeAllocateDescriptorSets(tooMany, deviceId, {descriptorPoolId, {setLayoutId, setLayoutId, setLayoutId}, std::nullopt},
            validSetId, true);
        const Answer failed = session.ask(tooMany);
        require(failed.submitted && failed.command == static_cast<std::int32_t>(allocateDescriptorSets),
            "the allocation that the pool cannot serve was not answered");
        // A driver is not bound to fail an allocation that exceeds its pool; the row has nothing to show when it serves it.
        if (failed.result == VK_SUCCESS)
            skipRow("the driver served more sets than the pool holds");
        require(refusalsLogged() == 0, "the renderer refused an allocation that only the pool could not serve");
        Stream good;
        encodeAllocateDescriptorSets(good, deviceId, {descriptorPoolId, {setLayoutId, setLayoutId}, std::nullopt}, validSetId, true);
        requireAnswered(session.ask(good), allocateDescriptorSets, VK_SUCCESS,
            "an allocation of the pool's own size was not served after one it could not serve");
        (void)limits;
    }, true, setupOf(plainDevice())});
    return rows;
}

// ---------------------------------------------------------------- rows

const std::vector<Row>& rows()
{
    static const std::vector<Row> all = [] {
        std::vector<Check> checks;
        const auto add = [&checks](std::vector<Check> more) {
            for (Check& check : more)
                checks.push_back(std::move(check));
        };
        add(pipelineLayoutChecks());
        add(descriptorChecks());
        add(graphicsChecks());
        add(specializationChecks());
        add(renderPassChecks());
        add(imageViewChecks());
        add(viewportChecks());
        add(vertexBufferChecks());
        add(pushConstantChecks());
        add(vertexInputChecks());
        add(renderingChecks());
        add(renderPassBeginChecks());
        add(decoderChecks());
        add(colorWriteChecks());
        add(framebufferChecks());
        add(descriptorSetBindChecks());
        add(setLayoutMetadataChecks());
        add(pipelineLayoutMetadataChecks());
        add(descriptorSetAllocationChecks());
        add(descriptorSetMetadataBindChecks());
        add(descriptorPushMetadataChecks());
        add(descriptorUpdateChecks());
        add(inlineBlockWriteChecks());
        add(descriptorSetShapeChecks());
        add(beginInfoChecks());
        // The device with ray tracing pipelines exists where the host is asked
        // for ray tracing; the test names each of these rows alone.
        if (rayTracingAsked())
            add(rayTracingChecks());

        // A row whose device only some hosts offer skips on a host without it.
        std::vector<Row> table;
        for (const Check& check : checks)
            table.push_back(checkRow(check));
        table.push_back(ringRefusalRow());
        for (Row& row : descriptorLifetimeRows())
            table.push_back(std::move(row));
        return table;
    }();
    return all;
}

} // namespace

int main(int argc, char** argv)
{
    const row_runner::Suite suite {rows(), setupOf(plainDevice()), "guest validation", true};
    return row_runner::main(argc, argv, suite);
}
