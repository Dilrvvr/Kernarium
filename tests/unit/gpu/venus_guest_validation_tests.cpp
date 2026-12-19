// SPDX-License-Identifier: GPL-2.0-or-later

// A guest drives the Venus renderer, and in the product the renderer runs in
// the app's own process, against a host Vulkan driver that is built to trust its
// caller: it reads an array past its end, indexes a table of fixed size or
// allocates by a count the caller chose. A conforming application never gives
// it such a value, because the specification's valid-usage statements rule the
// value out, but a guest may write its commands by hand. The renderer therefore
// refuses a command that breaks one of those statements: the context ends, the
// renderer logs the command and the statement once, and the driver never sees
// the value. This test checks one statement of the specification per row, the
// statements that the checks of vkr_validate.c name:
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
// its support query, the allocation of descriptor sets, the graphics and compute
// pipelines (vertex input, viewport counts, rendering and colour write counts,
// attachment locations and input indices, and specialization data), the render
// pass (both versions), and the image view. The recording commands are the
// viewport and scissor, the vertex buffer binds, the push constants, the colour
// write enables, the vertex input, dynamic rendering, the clear of attachments,
// the attachment locations and input indices, and the sample locations of a
// render pass begin.
//
// A state a pipeline ignores is not checked: the vertex input state of a
// pipeline that sets it dynamically, or of a library that is made without it,
// is served whatever it holds.
//
// Every row only records and creates: nothing is submitted to the queue, so a
// row never runs on the GPU. The test drives the real vkr renderer in-process
// against the real host Vulkan driver, with hand-encoded Venus command streams,
// and runs each row in a child process under Guard Malloc, as
// venus_row_runner.hpp describes. A row that needs a device only some hosts
// offer is added when the environment asks for it.

#include "require.hpp"
#include "venus_row_runner.hpp"
#include "venus_validation_wire.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using uml::testing::require;
using namespace uml::gpu::testing::venus;

// The object ids the guest assigns.
enum Id : std::uint64_t {
    instanceId = 1, physDevId = 2, deviceId = 3,
    imageId = 10, memoryId = 11, viewId = 12,
    bufferId = 20, bufferMemoryId = 21,
    poolId = 40, commandBufferId = 41,
    setLayoutId = 50, layoutId = 51, descriptorPoolId = 52,
    renderPassId = 60, framebufferId = 61,
    probePoolId = 99, validId = 100, invalidId = 101, validSetId = 110, invalidSetId = 111,
};
constexpr std::uint32_t extent = 16;
constexpr std::uint64_t memorySize = 64 * 1024;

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
};

// Where the reply to vkGetPhysicalDeviceProperties holds each limit, from its
// first byte: the generated encoder lays them out, and the sanity check below
// finds a layout that has changed.
constexpr std::size_t maxImageArrayLayersAt = 336;
constexpr std::size_t maxPushConstantsSizeAt = 352;
constexpr std::size_t maxBoundDescriptorSetsAt = 380;
constexpr std::size_t maxPerStageDescriptorInputAttachmentsAt = 404;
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
};

void encodeImage(Stream& s, std::uint64_t id, const ImageSpec& spec = {})
{
    s.command(createImage);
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

void encodeBuffer(Stream& s, std::uint64_t id, VkBufferUsageFlags usage, bool reply = false)
{
    s.command(createBuffer, reply);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO); s.u64(0);
    s.u32(0); s.u64(4096);
    s.u32(usage);
    s.u32(VK_SHARING_MODE_EXCLUSIVE); s.u32(0); s.arraySize(0);
    s.ptr(false);
    s.ptr(true); s.u64(id);
}

void encodeMemory(Stream& s, std::uint64_t id, std::uint32_t type)
{
    s.command(allocateMemory);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO); s.u64(0);
    s.u64(memorySize); s.u32(type);
    s.ptr(false);
    s.ptr(true); s.u64(id);
}

// The lowest memory type an object may be bound to, from the memory type bits
// of its requirements.
std::uint32_t memoryTypeOf(Session& session, Cmd requirements, std::uint64_t object)
{
    Stream s;
    s.command(requirements, true);
    s.u64(deviceId); s.u64(object); s.ptr(true);
    // The pointer to the requirements is the reply's, so the command names it
    // as a pointer and nothing else.
    const Answer answer = session.ask(s);
    require(answer.submitted && answer.command == static_cast<std::int32_t>(requirements),
        "the memory type bits were not answered");
    std::uint32_t bits = 0;
    std::memcpy(&bits, session.replyData() + 28, sizeof(bits));
    require(bits != 0, "an object has no memory type");
    return static_cast<std::uint32_t>(__builtin_ctz(bits));
}

void send(Session& session, const std::function<void(Stream&)>& encode)
{
    Stream s;
    encode(s);
    require(session.send(s), "a fixture object was refused");
}

void encodePool(Stream& s)
{
    s.command(createCommandPool);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO); s.u64(0);
    s.u32(0); s.u32(0);
    s.ptr(false);
    s.ptr(true); s.u64(poolId);
}

// A command buffer of the pool, in the recording state.
void encodeRecordingCommandBuffer(Stream& s)
{
    s.command(allocateCommandBuffers);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO); s.u64(0);
    s.u64(poolId); s.u32(VK_COMMAND_BUFFER_LEVEL_PRIMARY); s.u32(1);
    s.arraySize(1); s.u64(commandBufferId);

    s.command(beginCommandBuffer);
    s.u64(commandBufferId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO); s.u64(0);
    s.u32(0); s.ptr(false);
}

void encodeFramebuffer(Stream& s)
{
    s.command(createFramebuffer);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO); s.u64(0);
    s.u32(0); s.u64(renderPassId);
    s.u32(1); s.arraySize(1); s.u64(viewId);
    s.u32(extent); s.u32(extent); s.u32(1);
    s.ptr(false);
    s.ptr(true); s.u64(framebufferId);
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

// A buffer for vertices, bound to memory.
Fixture vertexBuffer()
{
    return [](Session& session, const Limits&) {
        send(session, [](Stream& s) { encodeBuffer(s, bufferId, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT); });
        const std::uint32_t type = memoryTypeOf(session, getBufferMemoryRequirements, bufferId);
        send(session, [type](Stream& s) {
            encodeMemory(s, bufferMemoryId, type);
            s.command(bindBufferMemory);
            s.u64(deviceId); s.u64(bufferId); s.u64(bufferMemoryId); s.u64(0);
        });
    };
}

// An image of the spec, bound to memory, with a view of all of it.
Fixture imageWithView(const ImageSpec& spec = {})
{
    return [spec](Session& session, const Limits&) {
        send(session, [&spec](Stream& s) { encodeImage(s, imageId, spec); });
        const std::uint32_t type = memoryTypeOf(session, getImageMemoryRequirements, imageId);
        send(session, [type, &spec](Stream& s) {
            encodeMemory(s, memoryId, type);
            s.command(bindImageMemory);
            s.u64(deviceId); s.u64(imageId); s.u64(memoryId); s.u64(0);
            ViewSpec view;
            view.format = spec.format;
            view.levels = spec.mipLevels;
            view.layers = spec.arrayLayers;
            view.type = spec.type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D
                : spec.arrayLayers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
            encodeCreateImageView(s, deviceId, imageId, view, viewId);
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
};

// How many times the renderer has logged a refusal since the row began.
std::size_t refusalsLogged()
{
    std::size_t count = 0;
    const std::string& log = rendererLog();
    for (std::size_t at = log.find(" refused: "); at != std::string::npos;
         at = log.find(" refused: ", at + 1))
        ++count;
    return count;
}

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

    // The specification lets a range name no stage, and the renderer passes the
    // layout on without it.
    checks.push_back(controls("pipeline-layout-with-ranges-of-no-stage-is-served", plainDevice(), nullptr,
        [](Stream& s, const Limits&, bool reply) {
            encodePipelineLayout(s, deviceId, {{}, {{0, 0, 4}, {0, 4, 4}, {0, 8, 4}, {VK_SHADER_STAGE_VERTEX_BIT, 12, 4}}},
                validId, reply);
        }, true));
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

// A set layout of one binding of the type.
DescriptorSetLayoutSpec bindingOf(VkDescriptorType type)
{
    DescriptorSetLayoutSpec spec;
    spec.bindings.push_back({0, type, 1, VK_SHADER_STAGE_ALL});
    return spec;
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
    std::function<GraphicsSpec(const Limits&)> valid, std::function<GraphicsSpec(const Limits&)> invalid)
{
    return {name, graphicsCommand, rule, device, pipelineLayout(),
        [valid](Stream& s, const Limits& l, bool reply) {
            encodeCreateGraphicsPipeline(s, deviceId, valid(l), validId, reply);
        },
        [invalid](Stream& s, const Limits& l, bool) {
            encodeCreateGraphicsPipeline(s, deviceId, invalid(l), invalidId);
        },
        false};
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
    checks.push_back(pipelineCheck("pipeline-with-a-vertex-divisor-of-a-binding-past-the-last",
        "VUID-VkVertexInputBindingDivisorDescription-binding-01869", divisorDevice(),
        [](const Limits&) {
            GraphicsSpec spec = vertexPipeline();
            spec.divisors = {{0, 1}};
            return spec;
        },
        [](const Limits& l) {
            GraphicsSpec spec = vertexPipeline();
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
        checks.push_back({name("graphics-pipeline"), graphicsCommand, c.rule, plainDevice(), pipelineLayout(),
            graphics(fits), invalidGraphics(c.invalid), false});
        checks.push_back({name("compute-pipeline"), "vkCreateComputePipelines", c.rule, plainDevice(), pipelineLayout(),
            compute(fits), invalidCompute(c.invalid), false});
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
        const char* preserveRule = v2 ? "VUID-VkSubpassDescription2-attachment-03073"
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
            [](const Limits&) { return passOf(2, subpassOf({VK_ATTACHMENT_UNUSED}, {0})); },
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
        checks.push_back(renderPassCheck(named("with-a-preserve-attachment-past-the-last"), v2, preserveRule, plain,
            [](const Limits&) { return passOf(2, subpassOf({}, {0}, {}, std::nullopt, {1})); },
            [](const Limits&) { return passOf(2, subpassOf({}, {0}, {}, std::nullopt, {2})); }));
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

    // A dependency of a subpass on itself, which names no external subpass: the
    // dependency of the control reaches the driver unchanged.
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
    return checks;
}

// ---------------------------------------------------------------- image view

Check viewCheck(const char* name, const char* rule, ViewSpec valid, ViewSpec invalid)
{
    return {name, "vkCreateImageView", rule, plainDevice(),
        // An image of four mip levels and four layers, bound to memory.
        [](Session& session, const Limits& limits) {
            ImageSpec spec;
            spec.mipLevels = 4;
            spec.arrayLayers = 4;
            imageWithView(spec)(session, limits);
        },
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
    checks.push_back(viewCheck("image-view-of-no-mip-levels", "VUID-VkImageViewCreateInfo-subresourceRange-01718",
        layers(0, VK_REMAINING_MIP_LEVELS, 0, 1), layers(0, 0, 0, 1)));
    checks.push_back(viewCheck("image-view-of-mip-levels-whose-end-wraps", "VUID-VkImageViewCreateInfo-subresourceRange-01718",
        layers(3, 1, 0, 1), layers(3, 0xfffffffeU, 0, 1)));
    checks.push_back(viewCheck("image-view-from-a-layer-past-the-last", "VUID-VkImageViewCreateInfo-image-06724",
        layers(0, 1, 3, 1), layers(0, 1, 4, 1)));
    checks.push_back(viewCheck("image-view-of-more-layers-than-the-image-has", "VUID-VkImageViewCreateInfo-subresourceRange-06725",
        layers(0, 1, 0, 4), layers(0, 1, 0, 5)));
    checks.push_back(viewCheck("image-view-of-no-layers", "VUID-VkImageViewCreateInfo-subresourceRange-06725",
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
    // A count of none is the one no application sends, and nothing in the
    // renderer's checks stops it: the statement the checks hold to is the upper bound.
    checks.push_back(controls("set-viewport-of-no-viewports-is-served", multi, recording(),
        [](Stream& s, const Limits&, bool) { encodeSetViewports(s, commandBufferId, false, 0, 0); }));
    checks.push_back(controls("set-viewport-with-count-of-no-viewports-is-served", counted, recording(),
        [](Stream& s, const Limits&, bool) { encodeSetViewports(s, commandBufferId, true, 0, 0); }));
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
    return checks;
}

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
        "VUID-vkCmdClearAttachments-aspectMask-07271", device, begun,
        [](Stream& s, const Limits&, bool) { encodeClearAttachments(s, commandBufferId, {{VK_IMAGE_ASPECT_COLOR_BIT, 0}}, {{0, 1}}); },
        [](Stream& s, const Limits& l, bool) {
            encodeClearAttachments(s, commandBufferId, {{VK_IMAGE_ASPECT_COLOR_BIT, l.maxColorAttachments}}, {{0, 1}});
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
    for (const bool v2 : {false, true}) {
        checks.push_back(recordingCheck(v2 ? "begin-render-pass-2-with-sample-locations-of-an-attachment-past-the-last"
                                           : "begin-render-pass-with-sample-locations-of-an-attachment-past-the-last",
            v2 ? "vkCmdBeginRenderPass2" : "vkCmdBeginRenderPass",
            "VUID-VkAttachmentSampleLocationsEXT-attachmentIndex-01531", device, target,
            [v2](Stream& s, const Limits&, bool) { encodeBeginRenderPass(s, commandBufferId, v2, renderPassId, framebufferId, 0); },
            [v2](Stream& s, const Limits&, bool) { encodeBeginRenderPass(s, commandBufferId, v2, renderPassId, framebufferId, 1); }));
    }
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
    checks.push_back(recordingCheck("set-color-write-enable-of-more-attachments-than-the-device-has",
        "vkCmdSetColorWriteEnableEXT", "VUID-vkCmdSetColorWriteEnableEXT-attachmentCount-06656", device, recording(),
        [](Stream& s, const Limits& l, bool) { encodeSetColorWriteEnable(s, commandBufferId, l.maxColorAttachments); },
        [](Stream& s, const Limits& l, bool) { encodeSetColorWriteEnable(s, commandBufferId, over(l.maxColorAttachments)); }));
    return checks;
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
        add(colorWriteChecks());

        // A row whose device only some hosts offer skips on a host without it.
        std::vector<Row> table;
        for (const Check& check : checks)
            table.push_back(checkRow(check));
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
