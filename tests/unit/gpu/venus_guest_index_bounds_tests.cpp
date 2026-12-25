// SPDX-License-Identifier: GPL-2.0-or-later

// A guest must not be able to write into the host's memory, or end the
// emulator, with the first, the count or the index of a command. The renderer
// hands every command of a command buffer to the host driver as the guest
// encoded it, and the driver keeps the state of a command buffer in arrays of a
// fixed size: four transform feedback buffers, eight colour attachments,
// sixteen viewports, thirty-two vertex bindings and descriptor sets, and 256
// bytes of push constants. Nothing between the guest and the driver compared
// what the guest sent with those sizes, and the host builds compile the
// driver's own assertions out, so a first or a count that ran past an array
// wrote past it. Each row records one command the way a guest does, several
// times, in a command buffer that is recording:
//
//  - the transform feedback buffers bound, the counter ranges that begin and
//    end it, the stream of an indexed query, and a counter buffer that is the
//    null handle;
//  - the dynamic state of the blend of each colour attachment (enable,
//    equation, write mask and the advanced blend), of the viewports and
//    scissors, of the sample locations, and of the vertex input;
//  - the vertex buffers bound, with and without the strides the same command
//    may set;
//  - the colour attachments a rendering begins with and the ones it clears,
//    their locations and their input indices;
//  - the descriptor sets bound, with the dynamic offsets they come with, the
//    set, binding and elements of a push descriptor update and of an update of
//    descriptor sets, and the range of the push constants;
//  - the layers of the rectangles a clear covers, the queries of a pool, the
//    attachments of a render pass and its subpasses, and the buffers of
//    commands, which a guest may leave the null handle.
//
// A call lies inside the array it indexes, starts inside it and ends outside,
// starts at its end, starts far past it, starts so near the top of 32 bits that
// the sum of first and count wraps, or holds more elements than any array of
// the driver. The driver uses what lies inside the array and ignores the
// rest, so the command buffer ends, and the renderer and the host live on. With
// the renderer's input check in place, a call that lies past a limit of the
// device no longer reaches the driver's clipping from a guest, and the rows of
// those calls (refusals() below) take the check's refusal in place of the
// driver's answer. The faults of the unfixed driver lie past the end of a heap
// block, at an unmapped address or beyond the stack, so each row runs in a
// child process under Guard Malloc, as venus_row_runner.hpp describes. What a
// call that lies inside the arrays does is the business of the tests that draw
// with it.
//
// The test drives the real vkr renderer in-process against the real host
// Vulkan driver, with hand-encoded Venus command streams.

#include "require.hpp"
#include "venus_row_runner.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using uml::testing::require;
using namespace uml::gpu::testing::venus;

// The object ids the guest assigns.
enum Id : std::uint64_t {
    instanceId = 1,
    physDevId = 2,
    deviceId = 3,
    poolId = 50,
    cmdBufId = 60,
    setLayoutId = 70,
    layoutId = 71,
    otherSetLayoutId = 72,
    bufferId = 73,
    descriptorPoolId = 74,
    setId = 75,
    renderPassId = 76,
    framebufferId = 77,
    queryPoolId = 80,
    samplerId = 81,
    imageId = 82,
    memoryId = 83,
    viewId = 84,
    imageMemoryId = 85,
};

// The names of the rows that are made in a loop, which a row refers to by a
// pointer and which the rows therefore outlive.
std::deque<std::string>& strings() {
    static std::deque<std::string> names;
    return names;
}

// A first no array of the driver reaches, whatever its elements, and the
// largest first, which a count of two or more carries past the top of 32 bits.
constexpr std::uint32_t farIndex = 0x40000000;
constexpr std::uint32_t topIndex = 0xffffffff;

// What one call of a row sends: a first (or a set, a binding, an index or an
// offset) and a count (or a size). A command with only one of them ignores the
// other.
struct Call {
    std::uint32_t first;
    std::uint32_t count;
};

// The command that answers a call, and what it answers.
struct Reply {
    Cmd command;
    VkResult result;
};

// A row: the device it needs, the objects it makes once the command buffer is
// recording, and the calls it makes.
struct Plan {
    const char* name;
    DeviceExtras device;
    std::function<void(Stream&)> objects;
    std::function<void(Stream&, const Call&)> command;
    std::vector<Call> calls;
    // What vkEndCommandBuffer answers: the null buffer of a command fails the
    // command buffer, as a buffer without memory does.
    VkResult end = VK_SUCCESS;
    // The command answers each call (it is encoded with a reply, as
    // vkGetQueryPoolResults is), and the answer is what the row expects of it.
    std::optional<Reply> answers = std::nullopt;
    // What the row does after its objects instead of the calls, for a row that
    // needs a reply (the address of a buffer) to choose them.
    std::function<void(Session&)> script = {};
    // The objects end the context: a bind the driver refuses fails the stream,
    // as every failed bind does in the renderer, which ends the context of the
    // guest that sent it. The row then checks that another context is served.
    bool endsContext = false;
    // How long the row's child may run, in seconds, when not the runner's own
    // (zero): a driver that loops on a count it does not clip fails the row.
    int budgetSeconds = 0;
};

// ---------------------------------------------------------------- devices

DeviceExtras deviceWith(std::vector<const char*> extensions) {
    DeviceExtras device;
    device.extensions = std::move(extensions);
    return device;
}

// VK_KHR_device_address_commands, with the feature that turns it on.
DeviceExtras addressCommandsWith(std::vector<const char*> extensions) {
    DeviceExtras device = deviceWith(std::move(extensions));
    device.extensions.push_back(VK_KHR_DEVICE_ADDRESS_COMMANDS_EXTENSION_NAME);
    device.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_ADDRESS_COMMANDS_FEATURES_KHR};
    return device;
}

// ---------------------------------------------------------------- objects

// A command pool and one primary command buffer from it, begun.
void recordCommandBuffer(Session& session) {
    Stream s;
    s.command(createCommandPool);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    s.u64(0);
    s.u32(0);
    s.u32(0);
    s.ptr(false);
    s.ptr(true);
    s.u64(poolId);

    s.command(allocateCommandBuffers);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    s.u64(0);
    s.u64(poolId);
    s.u32(VK_COMMAND_BUFFER_LEVEL_PRIMARY);
    s.u32(1);
    s.arraySize(1);
    s.u64(cmdBufId);

    s.command(beginCommandBuffer);
    s.u64(cmdBufId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    s.u64(0);
    s.u32(0);
    s.ptr(false);
    require(session.send(s), "a command buffer could not be recorded");
}

// A pipeline layout of no set layout and no push constant range.
void encodeEmptyPipelineLayout(Stream& s) {
    s.command(createPipelineLayout);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    s.u64(0);
    s.u32(0);
    s.u32(0);
    s.arraySize(0);
    s.u32(0);
    s.arraySize(0);
    s.ptr(false);
    s.ptr(true);
    s.u64(layoutId);
}

// A pipeline layout of one push descriptor set layout, which has one uniform
// buffer binding.
void encodePushDescriptorLayout(Stream& s) {
    s.command(createDescriptorSetLayout);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    s.u64(0);
    s.u32(VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT);
    s.u32(1);
    s.arraySize(1);
    s.u32(0);
    s.u32(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
    s.u32(1);
    s.u32(VK_SHADER_STAGE_ALL_GRAPHICS);
    s.arraySize(0);                       // no immutable samplers
    s.ptr(false);
    s.ptr(true);
    s.u64(setLayoutId);

    s.command(createPipelineLayout);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    s.u64(0);
    s.u32(0);
    s.u32(1);
    s.arraySize(1);
    s.u64(setLayoutId);
    s.u32(0);
    s.arraySize(0);
    s.ptr(false);
    s.ptr(true);
    s.u64(layoutId);
}

// A pool of one query of the transform feedback stream type.
void encodeStreamQueryPool(Stream& s) {
    s.command(createQueryPool);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
    s.u64(0);
    s.u32(0);
    s.u32(VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT);
    s.u32(1);
    s.u32(0);
    s.ptr(false);
    s.ptr(true);
    s.u64(queryPoolId);
}

// A descriptor set layout of one binding, number zero, of `count` descriptors
// of `type`.
void encodeSetLayout(Stream& s, std::uint64_t id, VkDescriptorType type, std::uint32_t count,
    VkDescriptorSetLayoutCreateFlags flags = 0) {
    s.command(createDescriptorSetLayout);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    s.u64(0);
    s.u32(flags);
    s.u32(1);
    s.arraySize(1);
    s.u32(0);
    s.u32(type);
    s.u32(count);
    s.u32(VK_SHADER_STAGE_ALL_GRAPHICS);
    s.arraySize(0);                       // no immutable samplers
    s.ptr(false);
    s.ptr(true);
    s.u64(id);
}

// The pipeline layout layoutId of the given set layouts, where a zero is a set
// number the layout leaves empty.
void encodePipelineLayoutOf(Stream& s, const std::vector<std::uint64_t>& setLayouts) {
    s.command(createPipelineLayout);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    s.u64(0);
    s.u32(0);
    s.u32(static_cast<std::uint32_t>(setLayouts.size()));
    s.arraySize(setLayouts.size());
    for (const std::uint64_t layout : setLayouts)
        s.u64(layout);
    s.u32(0);
    s.arraySize(0);
    s.ptr(false);
    s.ptr(true);
    s.u64(layoutId);
}

// A pool of room for one descriptor set of `count` descriptors of `type`, and
// that set, allocated from the set layout `layout`.
void encodeDescriptorSet(
    Stream& s, std::uint64_t layout, VkDescriptorType type, std::uint32_t count) {
    s.command(createDescriptorPool);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
    s.u64(0);
    s.u32(0);
    s.u32(1);
    s.u32(1);
    s.arraySize(1);
    s.u32(type);
    s.u32(count);
    s.ptr(false);
    s.ptr(true);
    s.u64(descriptorPoolId);

    s.command(allocateDescriptorSets);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    s.u64(0);
    s.u64(descriptorPoolId);
    s.u32(1);
    s.arraySize(1);
    s.u64(layout);
    s.arraySize(1);
    s.u64(setId);
}

// A pool of `count` queries of `type`.
void encodeQueryPoolOf(Stream& s, VkQueryType type, std::uint32_t count) {
    s.command(createQueryPool);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
    s.u64(0);
    s.u32(0);
    s.u32(type);
    s.u32(count);
    s.u32(0);
    s.ptr(false);
    s.ptr(true);
    s.u64(queryPoolId);
}

// A buffer no memory is bound to, which a command only names.
void encodeUnboundBuffer(Stream& s, bool reply = false) {
    s.command(createBuffer, reply);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    s.u64(0);
    s.u32(0);
    s.u64(4096);
    s.u32(VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    s.u32(VK_SHARING_MODE_EXCLUSIVE);
    s.u32(0);
    s.arraySize(0);
    s.ptr(false);
    s.ptr(true);
    s.u64(bufferId);
}

// The buffer of encodeUnboundBuffer with 64 KiB of memory bound to it at
// `offset`, which gives it an address if it fits.
void encodeBoundBufferAt(Stream& s, std::uint64_t offset) {
    encodeUnboundBuffer(s);

    s.command(getBufferMemoryRequirements);
    s.u64(deviceId);
    s.u64(bufferId);
    s.ptr(true);

    s.command(allocateMemory);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    s.u64(0);
    s.u64(64 * 1024);
    s.u32(0);
    s.ptr(false);
    s.ptr(true);
    s.u64(memoryId);

    s.command(bindBufferMemory);
    s.u64(deviceId);
    s.u64(bufferId);
    s.u64(memoryId);
    s.u64(offset);
}

// The buffer of encodeUnboundBuffer with 64 KiB of memory bound to it, which
// gives it an address.
void encodeBoundBuffer(Stream& s) {
    encodeBoundBufferAt(s, 0);
}

// The size of the buffer encodeBoundBuffer makes.
constexpr std::uint64_t boundBufferSize = 4096;

// A sampler of the default filters, which a set layout below takes as the
// immutable sampler of its binding.
void encodeSampler(Stream& s) {
    s.command(createSampler);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
    s.u64(0);
    s.u32(0);
    s.u32(VK_FILTER_NEAREST);
    s.u32(VK_FILTER_NEAREST);
    s.u32(VK_SAMPLER_MIPMAP_MODE_NEAREST);
    for (int axis = 0; axis < 3; ++axis)
        s.u32(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    s.f32(0.0F);
    s.u32(VK_FALSE);
    s.f32(1.0F);
    s.u32(VK_FALSE);
    s.u32(VK_COMPARE_OP_NEVER);
    s.f32(0.0F);
    s.f32(0.0F);
    s.u32(VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK);
    s.u32(VK_FALSE);
    s.ptr(false);
    s.ptr(true);
    s.u64(samplerId);
}

// A set layout of one binding, number zero, of one combined image sampler
// whose sampler is the immutable one samplerId.
void encodeImmutableSamplerLayout(
    Stream& s, std::uint64_t id, VkDescriptorSetLayoutCreateFlags flags) {
    s.command(createDescriptorSetLayout);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    s.u64(0);
    s.u32(flags);
    s.u32(1);
    s.arraySize(1);
    s.u32(0);
    s.u32(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    s.u32(1);
    s.u32(VK_SHADER_STAGE_ALL_GRAPHICS);
    s.arraySize(1);
    s.u64(samplerId);
    s.ptr(false);
    s.ptr(true);
    s.u64(id);
}

// A colour image of 64 by 64 pixels with memory bound to it, and a view of it:
// the attachment of a rendering that the driver begins on a framebuffer.
void encodeColourImageView(Stream& s) {
    s.command(createImage);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    s.u64(0);
    s.u32(0);
    s.u32(VK_IMAGE_TYPE_2D);
    s.u32(VK_FORMAT_R8G8B8A8_UNORM);
    s.u32(64);
    s.u32(64);
    s.u32(1);
    s.u32(1);
    s.u32(1);
    s.u32(VK_SAMPLE_COUNT_1_BIT);
    s.u32(VK_IMAGE_TILING_OPTIMAL);
    s.u32(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    s.u32(VK_SHARING_MODE_EXCLUSIVE);
    s.u32(0);
    s.arraySize(0);
    s.u32(VK_IMAGE_LAYOUT_UNDEFINED);
    s.ptr(false);
    s.ptr(true);
    s.u64(imageId);

    s.command(getImageMemoryRequirements);
    s.u64(deviceId);
    s.u64(imageId);
    s.ptr(true);

    s.command(allocateMemory);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    s.u64(0);
    s.u64(64 * 1024);
    s.u32(0);
    s.ptr(false);
    s.ptr(true);
    s.u64(memoryId);

    s.command(bindImageMemory);
    s.u64(deviceId);
    s.u64(imageId);
    s.u64(memoryId);
    s.u64(0);

    s.command(createImageView);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    s.u64(0);
    s.u32(0);
    s.u64(imageId);
    s.u32(VK_IMAGE_VIEW_TYPE_2D);
    s.u32(VK_FORMAT_R8G8B8A8_UNORM);
    for (int component = 0; component < 4; ++component)
        s.u32(VK_COMPONENT_SWIZZLE_IDENTITY);
    s.u32(VK_IMAGE_ASPECT_COLOR_BIT);
    s.u32(0);
    s.u32(1);
    s.u32(0);
    s.u32(1);
    s.ptr(false);
    s.ptr(true);
    s.u64(viewId);
}

// A render pass of one subpass that has no attachment, and the framebuffer
// that has none either.
void encodeEmptyRenderPass(Stream& s) {
    s.command(createRenderPass);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
    s.u64(0);
    s.u32(0);
    s.u32(0);
    s.arraySize(0);                       // no attachment
    s.u32(1);
    s.arraySize(1);                       // one subpass
    s.u32(0);
    s.u32(VK_PIPELINE_BIND_POINT_GRAPHICS);
    s.u32(0);
    s.arraySize(0);                       // input
    s.u32(0);
    s.arraySize(0);                       // colour
    s.arraySize(0);                       // resolve absent
    s.ptr(false);                         // depth and stencil
    s.u32(0);
    s.arraySize(0);                       // preserve
    s.u32(0);
    s.arraySize(0);                       // no dependency
    s.ptr(false);
    s.ptr(true);
    s.u64(renderPassId);

    s.command(createFramebuffer);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
    s.u64(0);
    s.u32(0);
    s.u64(renderPassId);
    s.u32(0);
    s.arraySize(0);                       // no view
    s.u32(64);
    s.u32(64);
    s.u32(1);
    s.ptr(false);
    s.ptr(true);
    s.u64(framebufferId);
}

// ---------------------------------------------------------------- one command

void words(Stream& s, std::uint64_t count, std::uint32_t word) {
    for (std::uint64_t i = 0; i < count; ++i)
        s.u32(word);
}

// One VkBindTransformFeedbackBuffer2InfoEXT of a range.
void encodeAddressRange(Stream& s, std::uint64_t address, std::uint64_t size) {
    s.u32(VK_STRUCTURE_TYPE_BIND_TRANSFORM_FEEDBACK_BUFFER_2_INFO_EXT);
    s.u64(0);
    s.u64(address);
    s.u64(size);
    s.u32(0);
}

// `count` VkBindTransformFeedbackBuffer2InfoEXT, each the range of no bytes at
// the address zero, which names no memory and which the driver only records.
void encodeAddressRanges(Stream& s, std::uint32_t count) {
    s.arraySize(count);
    for (std::uint32_t i = 0; i < count; ++i)
        encodeAddressRange(s, 0, 0);
}

// The 64-bit value a call carries when its first is the high word and its count
// the low one: an offset, an address or a stride.
std::uint64_t wideOf(const Call& call) {
    return std::uint64_t(call.first) << 32 | call.count;
}

// An indirect draw of `drawCount` commands that start `stride` bytes apart from
// `offset` of the buffer, and the same indexed.
void encodeBufferDrawIndirect(
    Stream& s, Cmd command, std::uint64_t offset, std::uint32_t drawCount, std::uint32_t stride) {
    s.command(command);
    s.u64(cmdBufId);
    s.u64(bufferId);
    s.u64(offset);
    s.u32(drawCount);
    s.u32(stride);
}

// An indirect draw whose count is read at `countOffset` of the buffer, of up to
// `maxDrawCount` commands from `offset`.
void encodeBufferDrawIndirectCount(Stream& s, std::uint64_t offset, std::uint64_t countOffset,
    std::uint32_t maxDrawCount, std::uint32_t stride, Cmd command = cmdDrawIndirectCount) {
    s.command(command);
    s.u64(cmdBufId);
    s.u64(bufferId);
    s.u64(offset);
    s.u64(bufferId);
    s.u64(countOffset);
    s.u32(maxDrawCount);
    s.u32(stride);
}

// vkCmdUpdateBuffer of `size` bytes at `offset` of the bound buffer.
void encodeBufferUpdate(Stream& s, std::uint64_t offset, std::uint64_t size) {
    s.command(cmdUpdateBuffer);
    s.u64(cmdBufId);
    s.u64(bufferId);
    s.u64(offset);
    s.u64(size);
    s.arraySize(size);
    const std::vector<std::uint8_t> bytes(size, 0x5a);
    s.blob(bytes.data(), bytes.size());
}

// A region of a copy of the bound buffer onto itself.
struct CopyRegion {
    std::uint64_t srcOffset;
    std::uint64_t dstOffset;
    std::uint64_t size;
};

void encodeBufferCopy(Stream& s, const CopyRegion& region) {
    s.command(cmdCopyBuffer2);
    s.u64(cmdBufId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2);
    s.u64(0);
    s.u64(bufferId);
    s.u64(bufferId);
    s.u32(1);
    s.arraySize(1);
    s.u32(VK_STRUCTURE_TYPE_BUFFER_COPY_2);
    s.u64(0);
    s.u64(region.srcOffset);
    s.u64(region.dstOffset);
    s.u64(region.size);
}

// A draw of one instance whose vertex count is the counter at `offset` of
// `buffer`, divided by `stride`.
void encodeByteCountDraw(
    Stream& s, std::uint64_t buffer, std::uint64_t offset, std::uint32_t stride) {
    s.command(cmdDrawIndirectByteCountEXT);
    s.u64(cmdBufId);
    s.u32(1);
    s.u32(0);                   // the first instance
    s.u64(buffer);
    s.u64(offset);
    s.u32(0);                   // the counter offset
    s.u32(stride);
}

// The same draw with the counter named by address.
void encodeByteCountDrawByAddress(Stream& s, std::uint64_t address) {
    s.command(cmdDrawIndirectByteCount2EXT);
    s.u64(cmdBufId);
    s.u32(1);
    s.u32(0);
    s.ptr(true);
    encodeAddressRange(s, address, 4);
    s.u32(0);
    s.u32(16);
}

// The indirect draws and the dispatch that name their commands by address: the
// one draw (or `count`) at `address`, with a count at the same address for the
// forms that read one, and the dispatch of one.
void encodeAddressDraw(Stream& s, Cmd command, std::uint64_t address) {
    const bool counted =
        command == cmdDrawIndirectCount2KHR || command == cmdDrawIndexedIndirectCount2KHR;
    s.command(command);
    s.u64(cmdBufId);
    if (command == cmdDispatchIndirect2KHR) {
        s.ptr(true);
        s.u32(VK_STRUCTURE_TYPE_DISPATCH_INDIRECT_2_INFO_KHR);
        s.u64(0);
        s.u64(address);
        s.u64(12);
        s.u32(0);   // the address flags
        return;
    }
    s.ptr(true);
    s.u32(counted ? VK_STRUCTURE_TYPE_DRAW_INDIRECT_COUNT_2_INFO_KHR
                  : VK_STRUCTURE_TYPE_DRAW_INDIRECT_2_INFO_KHR);
    s.u64(0);
    s.u64(address);
    s.u64(0x1000);
    s.u64(32);  // the stride
    s.u32(0);   // the address flags
    if (counted) {
        s.u64(address);
        s.u64(4);
        s.u32(0);  // the flags of the count
    }
    s.u32(1);   // the draw count
}

// The address of the memory the bound buffer starts in, as the host gives it:
// vkGetBufferDeviceAddress.
std::uint64_t askBufferAddress(Session& session) {
    Stream s;
    s.command(getBufferDeviceAddress, true);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO);
    s.u64(0);
    s.u64(bufferId);
    const Answer answer = session.ask(s);
    require(answer.submitted, "the context was lost on the address of the buffer");
    require(answer.command == static_cast<std::int32_t>(getBufferDeviceAddress),
        "the reply to the address of the buffer names another command");
    // The command type, then the 64-bit address.
    std::uint64_t address = 0;
    std::memcpy(&address, answer.raw.data() + sizeof(std::int32_t), sizeof(address));
    require(address != 0, "the bound buffer has no address");
    return address;
}

// The one range of a binding of the transform feedback buffers by address.
void encodeBindFeedbackByAddress(Stream& s, std::uint64_t address, std::uint64_t size) {
    s.command(cmdBindTransformFeedbackBuffers2EXT);
    s.u64(cmdBufId);
    s.u32(0);
    s.u32(1);
    s.arraySize(1);
    encodeAddressRange(s, address, size);
}

// The memory of encodeBoundBuffer is freed, which the buffer survives unbound.
void encodeFreeBoundMemory(Stream& s) {
    s.command(freeMemory);
    s.u64(deviceId);
    s.u64(memoryId);
    s.ptr(false);
}

// A copy of the results of `count` queries of the pool, from the first, to the
// range at `address`, a `stride` apart: vkCmdCopyQueryPoolResultsToMemoryKHR.
void encodeCopyQueryResultsToAddress(
    Stream& s, std::uint64_t address, std::uint64_t stride, std::uint32_t count) {
    s.command(cmdCopyQueryPoolResultsToMemoryKHR);
    s.u64(cmdBufId);
    s.u64(queryPoolId);
    s.u32(0);
    s.u32(count);
    s.ptr(true);
    s.u64(address);
    s.u64(0x10000);
    s.u64(stride);
    s.u32(0);   // the address flags
    s.u32(VK_QUERY_RESULT_64_BIT);
}

// The image of the copy rows: 64 by 64 texels of `format` in `layers` layers and
// `mips` mip levels, with 64 KiB of memory of its own bound to it at `offset`.
// A `depth` above one makes it a 3D image of that many slices, which is also
// made to be seen as an array.
void encodeTransferImageAt(Stream& s, VkFormat format, std::uint32_t layers, std::uint32_t mips,
    std::uint64_t offset, std::uint32_t depth = 1) {
    s.command(createImage);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    s.u64(0);
    s.u32(depth > 1 ? VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT : 0);
    s.u32(depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D);
    s.u32(format);
    s.u32(64);
    s.u32(64);
    s.u32(depth);
    s.u32(mips);
    s.u32(layers);
    s.u32(VK_SAMPLE_COUNT_1_BIT);
    s.u32(VK_IMAGE_TILING_OPTIMAL);
    s.u32(VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    s.u32(VK_SHARING_MODE_EXCLUSIVE);
    s.u32(0);
    s.arraySize(0);
    s.u32(VK_IMAGE_LAYOUT_UNDEFINED);
    s.ptr(false);
    s.ptr(true);
    s.u64(imageId);

    s.command(getImageMemoryRequirements);
    s.u64(deviceId);
    s.u64(imageId);
    s.ptr(true);

    s.command(allocateMemory);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    s.u64(0);
    s.u64(64 * 1024);
    s.u32(0);
    s.ptr(false);
    s.ptr(true);
    s.u64(imageMemoryId);

    s.command(bindImageMemory);
    s.u64(deviceId);
    s.u64(imageId);
    s.u64(imageMemoryId);
    s.u64(offset);
}

void encodeTransferImage(Stream& s, VkFormat format, std::uint32_t layers) {
    encodeTransferImageAt(s, format, layers, 1, 0);
}

// The bound buffer of encodeBoundBuffer and the image of encodeTransferImage.
void encodeBufferAndImage(Stream& s, VkFormat format, std::uint32_t layers) {
    encodeBoundBuffer(s);
    encodeTransferImage(s, format, layers);
}

// The same with `mips` mip levels.
void encodeBufferAndMippedImage(
    Stream& s, VkFormat format, std::uint32_t layers, std::uint32_t mips) {
    encodeBoundBuffer(s);
    encodeTransferImageAt(s, format, layers, mips, 0);
}

// The bound buffer and a 3D image of 64 by 64 by 2 RGBA8 texels (32 KiB) made to
// be seen as an array of two layers, whose array layers are one.
void encodeBufferAndVolume(Stream& s) {
    encodeBoundBuffer(s);
    encodeTransferImageAt(s, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 0, 2);
}

// vkCmdFillBuffer of the first 16 bytes of the buffer of encodeBoundBuffer.
void encodeFillBoundBuffer(Stream& s) {
    s.command(cmdFillBuffer);
    s.u64(cmdBufId);
    s.u64(bufferId);
    s.u64(0);
    s.u64(16);
    s.u32(0);
}

// A region of a copy between a buffer, or memory, and the image: the row length
// and the image height of the buffer (zero is the extent), and the layers and
// the extent of the image.
struct ImageRegion {
    std::uint32_t rowLength;
    std::uint32_t imageHeight;
    std::uint32_t layers;
    std::uint32_t width;
    std::uint32_t height;
    // Where in the image: the mip level, the first layer and the offset.
    std::uint32_t mip = 0;
    std::uint32_t baseLayer = 0;
    std::int32_t x = 0;
    std::int32_t y = 0;
};

// The subresource, offset and extent that the two kinds of region end with.
void encodeRegionOfImage(Stream& s, const ImageRegion& region) {
    s.u32(VK_IMAGE_ASPECT_COLOR_BIT);
    s.u32(region.mip);
    s.u32(region.baseLayer);
    s.u32(region.layers);
}

void encodeExtentOfImage(Stream& s, const ImageRegion& region) {
    s.u32(static_cast<std::uint32_t>(region.x));   // the offset
    s.u32(static_cast<std::uint32_t>(region.y));
    s.u32(0);
    s.u32(region.width);
    s.u32(region.height);
    s.u32(1);
}

// vkCmdCopyBufferToImage2 or vkCmdCopyImageToBuffer2 of one region, with the
// buffer at `bufferOffset`.
void encodeBufferImageCopy(
    Stream& s, Cmd command, const ImageRegion& region, std::uint64_t bufferOffset) {
    const bool toImage = command == cmdCopyBufferToImage2;
    s.command(command);
    s.u64(cmdBufId);
    s.ptr(true);
    s.u32(toImage ? VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2
                  : VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2);
    s.u64(0);
    if (toImage) {
        s.u64(bufferId);
        s.u64(imageId);
        s.u32(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    } else {
        s.u64(imageId);
        s.u32(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        s.u64(bufferId);
    }
    s.u32(1);
    s.arraySize(1);
    s.u32(VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2);
    s.u64(0);
    s.u64(bufferOffset);
    s.u32(region.rowLength);
    s.u32(region.imageHeight);
    encodeRegionOfImage(s, region);
    encodeExtentOfImage(s, region);
}

// vkCmdCopyMemoryToImageKHR or vkCmdCopyImageToMemoryKHR of one region, with
// the memory at `address` and a range of `size` bytes claimed for it.
void encodeMemoryImageCopy(
    Stream& s, Cmd command, const ImageRegion& region, std::uint64_t address, std::uint64_t size) {
    s.command(command);
    s.u64(cmdBufId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_COPY_DEVICE_MEMORY_IMAGE_INFO_KHR);
    s.u64(0);
    s.u64(imageId);
    s.u32(1);
    s.arraySize(1);
    s.u32(VK_STRUCTURE_TYPE_DEVICE_MEMORY_IMAGE_COPY_KHR);
    s.u64(0);
    s.u64(address);
    s.u64(size);
    s.u32(0);   // the address flags
    s.u32(region.rowLength);
    s.u32(region.imageHeight);
    encodeRegionOfImage(s, region);
    s.u32(command == cmdCopyMemoryToImageKHR ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
                                             : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    encodeExtentOfImage(s, region);
}

// vkCmdUpdateMemoryKHR of `dataSize` bytes to the range of `rangeSize` bytes
// the application claims at `address`.
void encodeUpdateMemory(
    Stream& s, std::uint64_t address, std::uint64_t rangeSize, std::uint64_t dataSize) {
    s.command(cmdUpdateMemoryKHR);
    s.u64(cmdBufId);
    s.ptr(true);
    s.u64(address);
    s.u64(rangeSize);
    s.u32(0);   // the address flags
    s.u64(dataSize);
    s.arraySize(dataSize);
    const std::vector<std::uint8_t> bytes(dataSize, 0x5a);
    s.blob(bytes.data(), bytes.size());
}

// vkCmdCopyMemoryKHR of one region: `srcSize` bytes from `src`, to `dst`, with
// the destination range claiming `dstSize` bytes.
void encodeCopyMemory(
    Stream& s, std::uint64_t src, std::uint64_t srcSize, std::uint64_t dst, std::uint64_t dstSize) {
    s.command(cmdCopyMemoryKHR);
    s.u64(cmdBufId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_COPY_DEVICE_MEMORY_INFO_KHR);
    s.u64(0);
    s.u32(1);
    s.arraySize(1);
    s.u32(VK_STRUCTURE_TYPE_DEVICE_MEMORY_COPY_KHR);
    s.u64(0);
    s.u64(src);
    s.u64(srcSize);
    s.u32(0);
    s.u64(dst);
    s.u64(dstSize);
    s.u32(0);
}

// vkCmdBindIndexBuffer3KHR of the range at `address`.
void encodeBindIndexByAddress(Stream& s, std::uint64_t address, std::uint64_t size) {
    s.command(cmdBindIndexBuffer3KHR);
    s.u64(cmdBufId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_BIND_INDEX_BUFFER_3_INFO_KHR);
    s.u64(0);
    s.u64(address);
    s.u64(size);
    s.u32(0);   // the address flags
    s.u32(VK_INDEX_TYPE_UINT32);
}

// vkCmdBindVertexBuffers3KHR of one binding at `address`.
void encodeBindVertexByAddress(Stream& s, std::uint64_t address, std::uint64_t size) {
    s.command(cmdBindVertexBuffers3KHR);
    s.u64(cmdBufId);
    s.u32(0);
    s.u32(1);
    s.arraySize(1);
    s.u32(VK_STRUCTURE_TYPE_BIND_VERTEX_BUFFER_3_INFO_KHR);
    s.u64(0);
    s.u32(VK_TRUE);   // setStride
    s.u64(address);
    s.u64(size);
    s.u64(16);
    s.u32(0);
}

// An indirect draw that reads its count at `countAddress`, of up to `maxDraws`
// commands that start `stride` bytes apart at `address`, or the indexed form.
void encodeCountDrawByAddress(Stream& s, Cmd command, std::uint64_t address,
    std::uint64_t countAddress, std::uint32_t maxDraws, std::uint64_t stride) {
    s.command(command);
    s.u64(cmdBufId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_DRAW_INDIRECT_COUNT_2_INFO_KHR);
    s.u64(0);
    s.u64(address);
    s.u64(0x1000);     // the size the application claims
    s.u64(stride);
    s.u32(0);          // the address flags
    s.u64(countAddress);
    s.u64(4);
    s.u32(0);          // the flags of the count
    s.u32(maxDraws);
}

// A transform feedback begun or ended with one counter, at `offset` of
// `buffer`.
void encodeFeedbackCounter(Stream& s, Cmd command, std::uint64_t buffer, std::uint64_t offset) {
    s.command(command);
    s.u64(cmdBufId);
    s.u32(0);
    s.u32(1);
    s.arraySize(1);
    s.u64(buffer);
    s.arraySize(1);
    s.u64(offset);
}

// The same with the counter named by address.
void encodeFeedbackCounterByAddress(Stream& s, Cmd command, std::uint64_t address) {
    s.command(command);
    s.u64(cmdBufId);
    s.u32(0);
    s.u32(1);
    s.arraySize(1);
    encodeAddressRange(s, address, 4);
}

// A command with a first, a count, and an array of `count` elements of `width`
// words, each word `word`.
void encodeFirstCountArray(
    Stream& s, Cmd command, const Call& call, std::uint32_t width, std::uint32_t word) {
    s.command(command);
    s.u64(cmdBufId);
    s.u32(call.first);
    s.u32(call.count);
    s.arraySize(call.count);
    words(s, std::uint64_t(call.count) * width, word);
}

// A command with a count, and an array of `count` elements of `width` words.
void encodeCountArray(
    Stream& s, Cmd command, const Call& call, std::uint32_t width, std::uint32_t word) {
    s.command(command);
    s.u64(cmdBufId);
    s.u32(call.count);
    s.arraySize(call.count);
    words(s, std::uint64_t(call.count) * width, word);
}

// A command with a first, a count, and `arrays` arrays of `count` 64-bit
// values, each zero, which as handles are the null handle.
void encodeFirstCountHandles(Stream& s, Cmd command, const Call& call, std::uint32_t arrays) {
    s.command(command);
    s.u64(cmdBufId);
    s.u32(call.first);
    s.u32(call.count);
    for (std::uint32_t a = 0; a < arrays; ++a) {
        s.arraySize(call.count);
        words(s, std::uint64_t(call.count) * 2, 0);
    }
}

void encodeBindVertexBuffers3(Stream& s, const Call& call, std::uint64_t size = 0) {
    s.command(cmdBindVertexBuffers3KHR);
    s.u64(cmdBufId);
    s.u32(call.first);
    s.u32(call.count);
    s.arraySize(call.count);
    for (std::uint32_t i = 0; i < call.count; ++i) {
        s.u32(VK_STRUCTURE_TYPE_BIND_VERTEX_BUFFER_3_INFO_KHR);
        s.u64(0);
        s.u32(VK_TRUE);                                     // setStride
        s.u64(0x10000ull * (i + 1));
        s.u64(size);
        s.u64(16);
        s.u32(0);
    }
}

// VkSampleLocationsInfoEXT of one sample per pixel and a grid of `count` by
// `count` pixels, which has count * count locations, as the specification wants.
void encodeSampleLocations(Stream& s, const Call& call) {
    const std::uint64_t locations = std::uint64_t(call.count) * call.count;
    s.command(cmdSetSampleLocationsEXT);
    s.u64(cmdBufId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT);
    s.u64(0);
    s.u32(VK_SAMPLE_COUNT_1_BIT);
    s.u32(call.count);
    s.u32(call.count);
    s.u32(static_cast<std::uint32_t>(locations));
    s.arraySize(locations);
    for (std::uint64_t i = 0; i < locations; ++i) {
        s.f32(0.5F);
        s.f32(0.5F);
    }
}

// One binding and one attribute of the vertex input. The first of the call is
// the binding the description names, or the location of the attribute.
void encodeVertexInput(Stream& s, const Call& call, bool firstIsBinding) {
    const std::uint32_t binding = firstIsBinding ? call.first : 0;
    const std::uint32_t location = firstIsBinding ? 0 : call.first;
    s.command(cmdSetVertexInputEXT);
    s.u64(cmdBufId);
    s.u32(1);
    s.arraySize(1);
    s.u32(VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT);
    s.u64(0);
    s.u32(binding);
    s.u32(16);
    s.u32(VK_VERTEX_INPUT_RATE_VERTEX);
    s.u32(1);
    s.u32(1);
    s.arraySize(1);
    s.u32(VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT);
    s.u64(0);
    s.u32(location);
    s.u32(binding);
    s.u32(VK_FORMAT_R32G32B32A32_SFLOAT);
    s.u32(0);
}

// The locations of `count` colour attachments, each the call's first or, for a
// first of zero, the attachment's own.
void encodeRenderingAttachmentLocations(Stream& s, const Call& call) {
    s.command(cmdSetRenderingAttachmentLocations);
    s.u64(cmdBufId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO);
    s.u64(0);
    s.u32(call.count);
    s.arraySize(call.count);
    for (std::uint32_t i = 0; i < call.count; ++i)
        s.u32(call.first == 0 ? i % 8 : call.first);
}

void encodeRenderingInputAttachmentIndices(Stream& s, const Call& call) {
    s.command(cmdSetRenderingInputAttachmentIndices);
    s.u64(cmdBufId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO);
    s.u64(0);
    s.u32(call.count);
    s.arraySize(call.count);
    for (std::uint32_t i = 0; i < call.count; ++i)
        s.u32(i % 8);
    s.ptr(false);
    s.ptr(false);
}

// The VkClearValue of colour zero.
void encodeClearValue(Stream& s) {
    s.u32(0);
    s.u32(2);
    s.arraySize(4);   // the union's colour member, as uint32
    words(s, 4, 0);
}

// vkCmdBeginRendering of `count` colour attachments that have no image view,
// or that are all the view `view` of the image, loaded when `view` is not zero.
void encodeBeginRendering(Stream& s, std::uint32_t count, std::uint64_t view = 0) {
    s.command(cmdBeginRendering);
    s.u64(cmdBufId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_RENDERING_INFO);
    s.u64(0);
    s.u32(0);                                                 // flags
    s.u32(0);
    s.u32(0);
    s.u32(64);
    s.u32(64);                 // renderArea
    s.u32(1);
    s.u32(0);                                       // layerCount, viewMask
    s.u32(count);
    s.arraySize(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        s.u32(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        s.u64(0);
        s.u64(view);
        s.u32(view != 0 ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                        : VK_IMAGE_LAYOUT_UNDEFINED);   // imageView, imageLayout
        s.u32(VK_RESOLVE_MODE_NONE);
        s.u64(0);
        s.u32(VK_IMAGE_LAYOUT_UNDEFINED);
        s.u32(view != 0 ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE);
        s.u32(view != 0 ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE);
        encodeClearValue(s);
    }
    s.ptr(false);
    s.ptr(false);                               // depth, stencil
}

void encodeEndRendering(Stream& s) {
    s.command(cmdEndRendering);
    s.u64(cmdBufId);
}

// A rendering of the call's count of attachments, begun and ended.
void encodeRendering(Stream& s, const Call& call) {
    encodeBeginRendering(s, call.count);
    encodeEndRendering(s);
}

// vkCmdClearAttachments of colour attachment `first`, in a rendering of one
// attachment.
void encodeClearAttachment(Stream& s, const Call& call) {
    encodeBeginRendering(s, 1);
    s.command(cmdClearAttachments);
    s.u64(cmdBufId);
    s.u32(1);
    s.arraySize(1);
    s.u32(VK_IMAGE_ASPECT_COLOR_BIT);
    s.u32(call.first);
    encodeClearValue(s);
    s.u32(1);
    s.arraySize(1);
    s.u32(0);
    s.u32(0);
    s.u32(64);
    s.u32(64);
    s.u32(0);
    s.u32(1);   // rect, layers
    encodeEndRendering(s);
}

// vkCmdBindDescriptorSets of `count` sets, each the null handle, from set `first`.
void encodeBindDescriptorSets(Stream& s, const Call& call) {
    s.command(cmdBindDescriptorSets);
    s.u64(cmdBufId);
    s.u32(VK_PIPELINE_BIND_POINT_GRAPHICS);
    s.u64(layoutId);
    s.u32(call.first);
    s.u32(call.count);
    s.arraySize(call.count);
    words(s, std::uint64_t(call.count) * 2, 0);
    s.u32(0);
    s.arraySize(0);
}

// vkCmdPushConstants of `count` bytes at offset `first`.
void encodePushConstants(Stream& s, const Call& call) {
    s.command(cmdPushConstants);
    s.u64(cmdBufId);
    s.u64(layoutId);
    s.u32(VK_SHADER_STAGE_ALL_GRAPHICS);
    s.u32(call.first);
    s.u32(call.count);
    s.arraySize(call.count);
    const std::vector<std::uint8_t> bytes(call.count, 0x5a);
    s.blob(bytes.data(), bytes.size());
}

// vkCmdPushDescriptorSet of no write, at set `first`.
void encodePushDescriptorSet(Stream& s, const Call& call) {
    s.command(cmdPushDescriptorSet);
    s.u64(cmdBufId);
    s.u32(VK_PIPELINE_BIND_POINT_GRAPHICS);
    s.u64(layoutId);
    s.u32(call.first);
    s.u32(0);
    s.arraySize(0);
}

// vkCmdBindDescriptorSets from set zero of `first` descriptor sets, all the one
// set setId, with `count` dynamic offsets of `offset`, at a bind point.
void encodeBindSetsWithOffsets(Stream& s, const Call& call,
    VkPipelineBindPoint bindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, std::uint32_t offset = 0) {
    s.command(cmdBindDescriptorSets);
    s.u64(cmdBufId);
    s.u32(bindPoint);
    s.u64(layoutId);
    s.u32(0);
    s.u32(call.first);
    s.arraySize(call.first);
    for (std::uint32_t i = 0; i < call.first; ++i)
        s.u64(setId);
    s.u32(call.count);
    s.arraySize(call.count);
    words(s, call.count, offset);
}

// The same with offsets of zero at the graphics bind point.
void encodeBindSetsWithZeroOffsets(Stream& s, const Call& call) {
    encodeBindSetsWithOffsets(s, call);
}

// What the one write of a push descriptor update varies.
enum class PushWrite { binding, element };

// vkCmdPushDescriptorSet of one write of `count` uniform buffer descriptors,
// each the null buffer, to the binding or from the element that the call's
// first names (the other is zero), to set `set`.
void encodePushDescriptorWrite(Stream& s, const Call& call, PushWrite vary, std::uint32_t set) {
    s.command(cmdPushDescriptorSet);
    s.u64(cmdBufId);
    s.u32(VK_PIPELINE_BIND_POINT_GRAPHICS);
    s.u64(layoutId);
    s.u32(set);
    s.u32(1);
    s.arraySize(1);
    s.u32(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
    s.u64(0);
    s.u64(0);                                           // dstSet
    s.u32(vary == PushWrite::binding ? call.first : 0);
    s.u32(vary == PushWrite::element ? call.first : 0);
    s.u32(call.count);
    s.u32(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
    s.arraySize(0);                                     // no image info
    s.arraySize(call.count);
    for (std::uint32_t i = 0; i < call.count; ++i) {
        s.u64(0);
        s.u64(0);
        s.u64(VK_WHOLE_SIZE);
    }
    s.arraySize(0);                                     // no texel buffer view
}

// What a write names its descriptors with: an array of image infos, of buffer
// infos, or none.
enum class Infos { image, buffer, none };

// A VkWriteDescriptorSet of `count` descriptors of `type` from element
// `element` of binding `binding` of the set `dstSet`. Every info is the null
// handle, or the first an image view and a sampler that are null.
void encodeWriteDescriptorSet(Stream& s, std::uint64_t dstSet, std::uint32_t binding,
    std::uint32_t element, std::uint32_t count, VkDescriptorType type, Infos infos) {
    s.u32(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
    s.u64(0);
    s.u64(dstSet);
    s.u32(binding);
    s.u32(element);
    s.u32(count);
    s.u32(type);
    if (infos == Infos::image) {
        s.arraySize(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            s.u64(0);
            s.u64(0);
            s.u32(VK_IMAGE_LAYOUT_UNDEFINED);
        }
    } else {
        s.arraySize(0);
    }
    if (infos == Infos::buffer) {
        s.arraySize(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            s.u64(0);
            s.u64(0);
            s.u64(VK_WHOLE_SIZE);
        }
    } else {
        s.arraySize(0);
    }
    s.arraySize(0);   // no texel buffer view
}

// vkCmdPushDescriptorSet of one write to binding zero of set zero, from the
// element that the call's first names, of the call's count of descriptors.
void encodePushWrite(Stream& s, const Call& call, VkDescriptorType type, Infos infos) {
    s.command(cmdPushDescriptorSet);
    s.u64(cmdBufId);
    s.u32(VK_PIPELINE_BIND_POINT_GRAPHICS);
    s.u64(layoutId);
    s.u32(0);
    s.u32(1);
    s.arraySize(1);
    encodeWriteDescriptorSet(s, 0, 0, call.first, call.count, type, infos);
}

// vkUpdateDescriptorSets of one write like it to the set setId. With `byBinding`
// the call's first is the binding of the write, and the element is zero.
void encodeUpdateWrite(
    Stream& s, const Call& call, VkDescriptorType type, Infos infos, bool byBinding = false) {
    s.command(updateDescriptorSets);
    s.u64(deviceId);
    s.u32(1);
    s.arraySize(1);
    encodeWriteDescriptorSet(
        s, setId, byBinding ? call.first : 0, byBinding ? 0 : call.first, call.count, type, infos);
    s.u32(0);
    s.arraySize(0);   // no copy
}

// vkCmdClearAttachments of colour attachment zero over one rectangle of
// `first` layers, and a second one of `count` layers unless that is zero, in a
// rendering of one attachment.
void encodeClearLayers(Stream& s, const Call& call) {
    const std::uint32_t rects = call.count == 0 ? 1 : 2;
    encodeBeginRendering(s, 1);
    s.command(cmdClearAttachments);
    s.u64(cmdBufId);
    s.u32(1);
    s.arraySize(1);
    s.u32(VK_IMAGE_ASPECT_COLOR_BIT);
    s.u32(0);
    encodeClearValue(s);
    s.u32(rects);
    s.arraySize(rects);
    for (std::uint32_t r = 0; r < rects; ++r) {
        s.u32(0);
        s.u32(0);
        s.u32(64);
        s.u32(64);
        s.u32(0);
        s.u32(r == 0 ? call.first : call.count);   // baseArrayLayer, layerCount
    }
    encodeEndRendering(s);
}

// A query of the pool queryPoolId begun and ended, with the call's first as the
// query.
void encodeBeginEndQuery(Stream& s, const Call& call) {
    s.command(cmdBeginQuery);
    s.u64(cmdBufId);
    s.u64(queryPoolId);
    s.u32(call.first);
    s.u32(0);
    s.command(cmdEndQuery);
    s.u64(cmdBufId);
    s.u64(queryPoolId);
    s.u32(call.first);
}

void encodeResetQueries(Stream& s, const Call& call) {
    s.command(cmdResetQueryPool);
    s.u64(cmdBufId);
    s.u64(queryPoolId);
    s.u32(call.first);
    s.u32(call.count);
}

// vkResetQueryPool of the call's queries, which the driver zeroes on the host.
void encodeResetQueriesByTheHost(Stream& s, const Call& call) {
    s.command(resetQueryPool);
    s.u64(deviceId);
    s.u64(queryPoolId);
    s.u32(call.first);
    s.u32(call.count);
}

// vkGetQueryPoolResults of `count` queries from `first`, into the `dataSize`
// bytes of the reply that the command is given.
void encodeGetQueryResults(Stream& s, std::uint32_t first, std::uint32_t count,
    std::uint64_t dataSize, std::uint64_t stride, VkQueryResultFlags flags) {
    s.command(getQueryPoolResults, true);
    s.u64(deviceId);
    s.u64(queryPoolId);
    s.u32(first);
    s.u32(count);
    s.u64(dataSize);
    s.arraySize(dataSize);
    s.u64(stride);
    s.u32(flags);
}

// A timestamp written to the call's first query, at no stage of the pipeline a
// pass owns.
void encodeWriteTimestamp(Stream& s, const Call& call) {
    s.command(cmdWriteTimestamp2);
    s.u64(cmdBufId);
    s.u64(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    s.u64(queryPoolId);
    s.u32(call.first);
}

// Two timestamps in one rendering of an image that it loads, at its vertex and
// fragment stages, to the one query of a pool of one. Such a rendering begins
// without an encoder, and the first render stage that is sampled starts it.
void encodeWriteStageTimestamps(Stream& s, const Call&) {
    encodeBeginRendering(s, 1, viewId);
    for (const std::uint64_t stage :
        {VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT}) {
        s.command(cmdWriteTimestamp2);
        s.u64(cmdBufId);
        s.u64(stage);
        s.u64(queryPoolId);
        s.u32(0);
    }
    encodeEndRendering(s);
}

// The results of the call's queries copied to the start of the bound buffer.
void encodeCopyQueryResults(Stream& s, const Call& call) {
    s.command(cmdCopyQueryPoolResults);
    s.u64(cmdBufId);
    s.u64(queryPoolId);
    s.u32(call.first);
    s.u32(call.count);
    s.u64(bufferId);
    s.u64(0);
    s.u64(8);
    s.u32(VK_QUERY_RESULT_64_BIT);
}

// A copy of the results of `count` queries of the pool, from the first, to
// `offset` of the bound buffer, a `stride` apart.
struct CopyOfResults {
    std::uint64_t offset;
    std::uint64_t stride;
    std::uint32_t count;
};

void encodeCopyQueryResultsTo(Stream& s, const CopyOfResults& copy) {
    s.command(cmdCopyQueryPoolResults);
    s.u64(cmdBufId);
    s.u64(queryPoolId);
    s.u32(0);
    s.u32(copy.count);
    s.u64(bufferId);
    s.u64(copy.offset);
    s.u64(copy.stride);
    s.u32(VK_QUERY_RESULT_64_BIT);
}

// vkCmdBeginRenderPass2 of the empty render pass, chained with one set of
// initial sample locations for attachment `call.first` unless the call's count is
// zero, and the end of that render pass.
void encodeBeginRenderPassSampleLocations(Stream& s, const Call& call) {
    s.command(cmdBeginRenderPass2);
    s.u64(cmdBufId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_RENDER_PASS_SAMPLE_LOCATIONS_BEGIN_INFO_EXT);
    s.ptr(false);
    s.u32(call.count);
    s.arraySize(call.count);
    for (std::uint32_t i = 0; i < call.count; ++i) {
        s.u32(call.first);
        s.u32(VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT);
        s.u64(0);
        s.u32(VK_SAMPLE_COUNT_1_BIT);
        s.u32(1);
        s.u32(1);
        s.u32(1);
        s.arraySize(1);
        s.f32(0.5F);
        s.f32(0.5F);
    }
    s.u32(0);
    s.arraySize(0);                                    // no post subpass locations
    s.u64(renderPassId);
    s.u64(framebufferId);
    s.u32(0);
    s.u32(0);
    s.u32(64);
    s.u32(64);
    s.u32(0);
    s.arraySize(0);                                    // no clear value
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO);
    s.u64(0);
    s.u32(VK_SUBPASS_CONTENTS_INLINE);
    s.command(cmdEndRenderPass);
    s.u64(cmdBufId);
}

// The empty render pass begun, `call.count` next subpasses, and its end.
void encodeNextSubpasses(Stream& s, const Call& call) {
    s.command(cmdBeginRenderPass);
    s.u64(cmdBufId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
    s.u64(0);
    s.u64(renderPassId);
    s.u64(framebufferId);
    s.u32(0);
    s.u32(0);
    s.u32(64);
    s.u32(64);
    s.u32(0);
    s.arraySize(0);
    s.u32(VK_SUBPASS_CONTENTS_INLINE);
    for (std::uint32_t i = 0; i < call.count; ++i) {
        s.command(cmdNextSubpass);
        s.u64(cmdBufId);
        s.u32(VK_SUBPASS_CONTENTS_INLINE);
    }
    s.command(cmdEndRenderPass);
    s.u64(cmdBufId);
}

// The next subpass and the end of a render pass nobody began.
void encodeSubpassesOutsideRenderPass(Stream& s, const Call&) {
    s.command(cmdNextSubpass);
    s.u64(cmdBufId);
    s.u32(VK_SUBPASS_CONTENTS_INLINE);
    s.command(cmdEndRenderPass);
    s.u64(cmdBufId);
}

// ---- the buffer that is the null handle

void encodeNullDrawIndirect(Stream& s, Cmd command) {
    s.command(command);
    s.u64(cmdBufId);
    s.u64(0);
    s.u64(0);
    s.u32(1);
    s.u32(16);
}

void encodeNullDrawIndirectCount(Stream& s) {
    s.command(cmdDrawIndirectCount);
    s.u64(cmdBufId);
    s.u64(0);
    s.u64(0);
    s.u64(0);
    s.u64(0);
    s.u32(1);
    s.u32(16);
}

void encodeNullDispatchIndirect(Stream& s) {
    s.command(cmdDispatchIndirect);
    s.u64(cmdBufId);
    s.u64(0);
    s.u64(0);
}

void encodeNullFillBuffer(Stream& s) {
    s.command(cmdFillBuffer);
    s.u64(cmdBufId);
    s.u64(0);
    s.u64(0);
    s.u64(16);
    s.u32(0);
}

void encodeNullUpdateBuffer(Stream& s) {
    s.command(cmdUpdateBuffer);
    s.u64(cmdBufId);
    s.u64(0);
    s.u64(0);
    s.u64(16);
    s.arraySize(16);
    const std::vector<std::uint8_t> bytes(16, 0x5a);
    s.blob(bytes.data(), bytes.size());
}

void encodeNullCopyBuffer(Stream& s) {
    s.command(cmdCopyBuffer2);
    s.u64(cmdBufId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2);
    s.u64(0);
    s.u64(0);
    s.u64(0);
    s.u32(1);
    s.arraySize(1);
    s.u32(VK_STRUCTURE_TYPE_BUFFER_COPY_2);
    s.u64(0);
    s.u64(0);
    s.u64(0);
    s.u64(16);
}

// ---------------------------------------------------------------- the rows

// The calls of a command with a first and a count into an array of `limit`
// elements: inside it, over its end, outside it at the limit and far past it,
// with a first and a count that sum past the top of 32 bits, with a count no
// array holds, and inside it again.
std::vector<Call> rangeCalls(std::uint32_t limit, std::uint32_t big = 4096) {
    return {{0, 1}, {limit - 1, 2}, {limit, 1}, {farIndex, 1}, {topIndex, 2}, {0, big}, {0, 1}};
}

// The calls of a command with only a count, into an array of `limit` elements.
std::vector<Call> countCalls(std::uint32_t limit, std::uint32_t big = 4096) {
    return {{0, 1}, {0, limit}, {0, limit + 1}, {0, big}, {0, 1}};
}

// The calls of a command with only an index into an array of `limit` elements.
std::vector<Call> indexCalls(std::uint32_t limit) {
    return {{0, 1}, {limit - 1, 1}, {limit, 1}, {farIndex, 1}, {topIndex, 1}, {0, 1}};
}

Plan rangeRow(const char* name, DeviceExtras device, Cmd command, std::uint32_t width,
    std::uint32_t limit, std::uint32_t word = 0) {
    return {name, std::move(device), {},
        [command, width, word](
            Stream& s, const Call& call) { encodeFirstCountArray(s, command, call, width, word); },
        rangeCalls(limit)};
}

Plan countRow(
    const char* name, Cmd command, std::uint32_t width, std::uint32_t limit, std::uint32_t word) {
    return {name, {}, {},
        [command, width, word](
            Stream& s, const Call& call) { encodeCountArray(s, command, call, width, word); },
        countCalls(limit)};
}

constexpr std::uint32_t floatOne = 0x3f800000;

const std::vector<Plan>& plans() {
    static const std::vector<Plan> all = [] {
        std::vector<Plan> p;

        // The transform feedback commands of VK_KHR_device_address_commands
        // name the ranges by address, which the driver only records.
        const DeviceExtras ranges = addressCommandsWith({VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME});
        p.push_back({"transform-feedback-bind-buffers", ranges, {},
            [](Stream& s, const Call& call) {
                s.command(cmdBindTransformFeedbackBuffers2EXT);
                s.u64(cmdBufId);
                s.u32(call.first);
                s.u32(call.count);
                encodeAddressRanges(s, call.count);
            },
            rangeCalls(4)});
        for (const auto& [name, command] :
            {std::pair{"transform-feedback-begin", cmdBeginTransformFeedback2EXT},
                std::pair{"transform-feedback-end", cmdEndTransformFeedback2EXT}}) {
            p.push_back({name, ranges, {},
                [command](Stream& s, const Call& call) {
                    s.command(command);
                    s.u64(cmdBufId);
                    s.u32(call.first);
                    s.u32(call.count);
                    encodeAddressRanges(s, call.count);
                },
                rangeCalls(4)});
        }
        // The same commands as the application programming interface has
        // them: the buffers are handles, here the null handle, so that the
        // driver only records an address of zero.
        const DeviceExtras feedback = deviceWith({VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME});
        p.push_back({"transform-feedback-bind-buffers-by-handle", feedback, {},
            [](Stream& s, const Call& call) {
                encodeFirstCountHandles(s, cmdBindTransformFeedbackBuffersEXT, call, 3);
            },
            rangeCalls(4)});
        p.push_back({"transform-feedback-begin-by-handle", feedback, {},
            [](Stream& s, const Call& call) {
                encodeFirstCountHandles(s, cmdBeginTransformFeedbackEXT, call, 2);
            },
            rangeCalls(4)});
        // The counter of a transform feedback and of a byte-count draw. The GPU
        // reads it when the feedback begins and when the draw runs, and writes
        // it when the feedback ends, at the address of the buffer and the
        // offset, so a counter buffer that is the null handle, that has no
        // memory, or that ends before its counter does fails the command buffer.
        // On a driver without the check each row records the command with that
        // address (the null handle is the address zero) and the command buffer
        // ends VK_SUCCESS; nothing is submitted, so the GPU reads nothing.
        p.push_back({"transform-feedback-draw-by-null-counter-buffer", feedback, {},
            [](Stream& s, const Call&) { encodeByteCountDraw(s, 0, 0, 16); }, {{0, 0}},
            VK_ERROR_VALIDATION_FAILED_EXT});
        p.push_back({"transform-feedback-draw-by-unbound-counter-buffer", feedback,
            [](Stream& s) { encodeUnboundBuffer(s); },
            [](Stream& s, const Call&) { encodeByteCountDraw(s, bufferId, 0, 16); }, {{0, 0}},
            VK_ERROR_VALIDATION_FAILED_EXT});
        // The offsets (the call's first and count are their high and low
        // words) that leave less than the four bytes of the counter in a
        // buffer of 4096 bytes, the last two of which wrap to a small offset
        // when four is added to them.
        const std::vector<Call> beyondTheBuffer = {{0, boundBufferSize}, {0, boundBufferSize - 3},
            {0, boundBufferSize + 1}, {0x80000000, 0}, {0xffffffff, 0xfffffffc},
            {0xffffffff, 0xffffffff}};
        p.push_back({"transform-feedback-draw-by-counter-past-the-buffer", feedback,
            encodeBoundBuffer,
            [](Stream& s, const Call& call) { encodeByteCountDraw(s, bufferId, wideOf(call), 16); },
            beyondTheBuffer, VK_ERROR_VALIDATION_FAILED_EXT});
        // A stride of zero divides the counter on the GPU by zero; the counter
        // here is a valid one.
        p.push_back({"transform-feedback-draw-by-zero-stride", feedback, encodeBoundBuffer,
            [](Stream& s, const Call&) { encodeByteCountDraw(s, bufferId, 0, 0); }, {{0, 0}},
            VK_ERROR_VALIDATION_FAILED_EXT});
        // The counter named by an address that no memory holds: zero, one in
        // the first page, and two at the top of the address space.
        const std::vector<Call> outsideMemory = {
            {0, 0}, {0, 0x10000}, {0x80000000, 0}, {0xffffffff, 0xfffffffc}};
        p.push_back({"transform-feedback-draw-by-counter-address-outside-memory", ranges, {},
            [](Stream& s, const Call& call) { encodeByteCountDrawByAddress(s, wideOf(call)); },
            outsideMemory, VK_ERROR_VALIDATION_FAILED_EXT});
        for (const auto& [name, command] :
            {std::pair{
                 "transform-feedback-begin-counter-past-the-buffer", cmdBeginTransformFeedbackEXT},
                std::pair{"transform-feedback-end-counter-past-the-buffer",
                    cmdEndTransformFeedbackEXT}}) {
            p.push_back({name, feedback, encodeBoundBuffer,
                [command](Stream& s, const Call& call) {
                    encodeFeedbackCounter(s, command, bufferId, wideOf(call));
                },
                beyondTheBuffer, VK_ERROR_VALIDATION_FAILED_EXT});
        }
        // The indirect commands read their arguments from the buffer on the GPU:
        // 16 bytes (20 for an indexed draw, 12 for a dispatch) at the offset,
        // and one more at the stride after the one before it. A command that
        // reaches past the buffer fails the command buffer. On a driver without
        // the check the command is recorded with the address of the buffer plus
        // the offset and the command buffer ends VK_SUCCESS, or the host faults
        // first on the pipeline the draw does not have, as it does for the null
        // buffer; nothing is submitted.
        const auto pastOffsets = [](std::uint32_t bytes) {
            return std::vector<Call>{{0, std::uint32_t(boundBufferSize - bytes + 1)},
                {0, boundBufferSize}, {0x80000000, 0}, {0xffffffff, 0xfffffff0},
                {0xffffffff, 0xffffffff}};
        };
        p.push_back({"indirect-draw-past-the-buffer", {}, encodeBoundBuffer,
            [](Stream& s, const Call& call) {
                encodeBufferDrawIndirect(s, cmdDrawIndirect, wideOf(call), 1, 16);
            },
            pastOffsets(16), VK_ERROR_VALIDATION_FAILED_EXT});
        p.push_back({"indirect-draw-indexed-past-the-buffer", {}, encodeBoundBuffer,
            [](Stream& s, const Call& call) {
                encodeBufferDrawIndirect(s, cmdDrawIndexedIndirect, wideOf(call), 1, 20);
            },
            pastOffsets(20), VK_ERROR_VALIDATION_FAILED_EXT});
        // The call's first is the count and its count the stride: 257 commands
        // of 16 bytes do not fit in 4096, nor do two a page apart, nor 0x10001
        // that are 0x10000 apart, whose strides add up to a multiple of 2^32
        // that a sum in 32 bits would take for none.
        const std::vector<Call> manyDraws = {{257, 16}, {2, boundBufferSize}, {0x10001, 0x10000},
            {0xffffffff, 16}, {0xffffffff, 0xffffffff}};
        p.push_back({"indirect-draws-past-the-buffer", {}, encodeBoundBuffer,
            [](Stream& s, const Call& call) {
                encodeBufferDrawIndirect(s, cmdDrawIndirect, 0, call.first, call.count);
            },
            manyDraws, VK_ERROR_VALIDATION_FAILED_EXT});
        p.push_back({"indirect-draws-indexed-past-the-buffer", {}, encodeBoundBuffer,
            [](Stream& s, const Call& call) {
                encodeBufferDrawIndirect(s, cmdDrawIndexedIndirect, 0, call.first, call.count);
            },
            manyDraws, VK_ERROR_VALIDATION_FAILED_EXT});
        // The count forms read the lesser of the maximum and a count from the
        // GPU, so the buffer need not hold the maximum: the draws that do not
        // fit are cut from it, and an offset that leaves room for none leaves the
        // command out with no error. (A draw that does fit is recorded for the
        // GPU, and a row has no pipeline to record it with; the draw cases of
        // gpu-vulkan-device-address-commands and of the pipeline statistics run
        // those.) A driver that refuses the maximum ends the command buffer
        // with an error.
        p.push_back({"indirect-draw-count-no-room-in-the-buffer", {}, encodeBoundBuffer,
            [](Stream& s, const Call& call) {
                encodeBufferDrawIndirectCount(s, wideOf(call), 0, 1024, 16);
            },
            pastOffsets(16)});
        p.push_back({"indirect-draw-indexed-count-no-room-in-the-buffer", {}, encodeBoundBuffer,
            [](Stream& s, const Call& call) {
                encodeBufferDrawIndirectCount(
                    s, wideOf(call), 0, 0xffffffff, 20, cmdDrawIndexedIndirectCount);
            },
            pastOffsets(20)});
        // The count, four bytes of the buffer, is not where the buffer ends.
        p.push_back({"indirect-draw-count-buffer-past-the-buffer", {}, encodeBoundBuffer,
            [](Stream& s, const Call& call) {
                encodeBufferDrawIndirectCount(s, 0, wideOf(call), 1, 16);
            },
            pastOffsets(4), VK_ERROR_VALIDATION_FAILED_EXT});
        p.push_back({"indirect-dispatch-past-the-buffer", {}, encodeBoundBuffer,
            [](Stream& s, const Call& call) {
                s.command(cmdDispatchIndirect);
                s.u64(cmdBufId);
                s.u64(bufferId);
                s.u64(wideOf(call));
            },
            pastOffsets(12), VK_ERROR_VALIDATION_FAILED_EXT});
        // A blit writes what it is told to: an update past the end of the
        // buffer, or larger than it, and a copy from or to a range that is not
        // inside it, fail the command buffer. A driver without the check
        // records the blit, and the command buffer ends VK_SUCCESS.
        p.push_back({"buffer-update-past-the-buffer", {}, encodeBoundBuffer,
            [](Stream& s, const Call& call) { encodeBufferUpdate(s, wideOf(call), 16); },
            pastOffsets(16), VK_ERROR_VALIDATION_FAILED_EXT});
        p.push_back({"buffer-update-larger-than-the-buffer", {}, encodeBoundBuffer,
            [](Stream& s, const Call&) { encodeBufferUpdate(s, 0, 2 * boundBufferSize); }, {{0, 0}},
            VK_ERROR_VALIDATION_FAILED_EXT});
        p.push_back({"buffer-update-in-the-buffer", {}, encodeBoundBuffer,
            [](Stream& s, const Call& call) { encodeBufferUpdate(s, wideOf(call), 16); },
            {{0, 0}, {0, boundBufferSize - 16}}});
        // A command buffer that has one copy refused fails whatever else it
        // holds, so each region that reaches past the buffer is a row of its own:
        // the one that the check of the destination alone refuses is not
        // refused by the check of the source, and a row of both would pass
        // without it. The size of the first three fits the memory behind the
        // buffer, whose 64 KiB hold what they name.
        const std::vector<std::pair<const char*, CopyRegion>> copiesPast = {
            {"source-end", {boundBufferSize - 8, 0, 16}},
            {"destination-end", {0, boundBufferSize - 8, 16}},
            {"size-above-the-buffer", {0, 0, boundBufferSize + 1}},
            {"source-offset-at-the-top", {~0ull - 7, 0, 16}},
            {"destination-offset-at-the-top", {0, ~0ull - 7, 16}},
            {"size-wraps-the-source", {4000, 0, 0xfffffffffffffff0ull}},
            {"size-wraps-the-destination", {0, 4000, 0x8000000000000000ull}}};
        for (const auto& [tag, region] : copiesPast) {
            p.push_back({.name = strings()
                             .emplace_back(std::string("buffer-copy-past-the-buffer-") + tag)
                             .c_str(),
                .objects = encodeBoundBuffer,
                .command = [region = region](
                               Stream& s, const Call&) { encodeBufferCopy(s, region); },
                .calls = {{0, 0}},
                .end = VK_ERROR_VALIDATION_FAILED_EXT});
        }
        const std::vector<CopyRegion> copiesIn = {{0, 2048, 2048}, {2048, 0, 2048},
            {boundBufferSize - 16, 0, 16}, {0, boundBufferSize - 16, 16}};
        p.push_back({"buffer-copy-in-the-buffer", {}, encodeBoundBuffer,
            [copiesIn](Stream& s, const Call& call) { encodeBufferCopy(s, copiesIn[call.first]); },
            {{0, 0}, {1, 0}, {2, 0}, {3, 0}}});
        // The predicate of a conditional rendering is read on the GPU too.
        const DeviceExtras conditional = deviceWith({VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME});
        p.push_back({"conditional-rendering-past-the-buffer", conditional, encodeBoundBuffer,
            [](Stream& s, const Call& call) {
                s.command(cmdBeginConditionalRenderingEXT);
                s.u64(cmdBufId);
                s.ptr(true);
                s.u32(VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT);
                s.u64(0);
                s.u64(bufferId);
                s.u64(wideOf(call));
                s.u32(0);
            },
            pastOffsets(4), VK_ERROR_VALIDATION_FAILED_EXT});
        // The predicate named by an address that no memory holds.
        DeviceExtras conditionalRanges =
            addressCommandsWith({VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME});
        p.push_back({"conditional-rendering-address-outside-memory", conditionalRanges, {},
            [](Stream& s, const Call& call) {
                s.command(cmdBeginConditionalRendering2EXT);
                s.u64(cmdBufId);
                s.ptr(true);
                s.u32(VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_2_EXT);
                s.u64(0);
                s.u64(wideOf(call));
                s.u64(4);
                s.u32(0);   // the address flags
                s.u32(0);   // the flags
            },
            {{0, 0}, {0, 0x10000}, {0x80000000, 0}, {0xffffffff, 0xfffffffc}},
            VK_ERROR_VALIDATION_FAILED_EXT});
        // A predicate in the first four bytes and in the last four: the command
        // buffer ends as it did before the check.
        p.push_back({"conditional-rendering-in-the-buffer", conditional, encodeBoundBuffer,
            [](Stream& s, const Call& call) {
                s.command(cmdBeginConditionalRenderingEXT);
                s.u64(cmdBufId);
                s.ptr(true);
                s.u32(VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT);
                s.u64(0);
                s.u64(bufferId);
                s.u64(wideOf(call));
                s.u32(0);
            },
            {{0, 0}, {0, boundBufferSize - 4}}});
        // The counters that do lie in the buffer: the first four bytes and the
        // last four. The command buffer ends as it did before the check.
        for (const auto& [name, command] :
            {std::pair{
                 "transform-feedback-begin-counter-in-the-buffer", cmdBeginTransformFeedbackEXT},
                std::pair{
                    "transform-feedback-end-counter-in-the-buffer", cmdEndTransformFeedbackEXT}}) {
            p.push_back({name, feedback, encodeBoundBuffer,
                [command](Stream& s, const Call& call) {
                    encodeFeedbackCounter(s, command, bufferId, wideOf(call));
                },
                {{0, 0}, {0, boundBufferSize - 4}}});
        }
        for (const auto& [name, command] :
            {std::pair{"transform-feedback-begin-counter-address-outside-memory",
                 cmdBeginTransformFeedback2EXT},
                std::pair{"transform-feedback-end-counter-address-outside-memory",
                    cmdEndTransformFeedback2EXT}}) {
            // The address zero is no counter, and is not one of the calls.
            p.push_back({name, ranges, {},
                [command](Stream& s, const Call& call) {
                    encodeFeedbackCounterByAddress(s, command, wideOf(call));
                },
                {{0, 0x10000}, {0x80000000, 0}, {0xffffffff, 0xfffffffc}},
                VK_ERROR_VALIDATION_FAILED_EXT});
        }
        // The commands that name an address, with one no memory holds: zero, one
        // in the first page, and two at the top of the address space. The
        // driver without the check records the command with it, and the host
        // faults on the pipeline the command does not have.
        const DeviceExtras addressed = addressCommandsWith({});
        const std::vector<Call> addressesOutside = {
            {0, 0}, {0, 0x10000}, {0x80000000, 0}, {0xffffffff, 0xfffffffc}};
        for (const auto& [name, command] :
            {std::pair{"indirect-draw-address-outside-memory", cmdDrawIndirect2KHR},
                std::pair{
                    "indirect-draw-indexed-address-outside-memory", cmdDrawIndexedIndirect2KHR},
                std::pair{"indirect-draw-count-address-outside-memory", cmdDrawIndirectCount2KHR},
                std::pair{"indirect-draw-indexed-count-address-outside-memory",
                    cmdDrawIndexedIndirectCount2KHR},
                std::pair{"indirect-dispatch-address-outside-memory", cmdDispatchIndirect2KHR}}) {
            p.push_back({name, addressed, {},
                [command](
                    Stream& s, const Call& call) { encodeAddressDraw(s, command, wideOf(call)); },
                addressesOutside, VK_ERROR_VALIDATION_FAILED_EXT});
        }
        // The buffers a shader writes: a range no memory holds fails the
        // command buffer, as a counter does. A buffer that is bound, whole or
        // by its last four bytes, is memory.
        p.push_back({"transform-feedback-bind-buffers-outside-memory", ranges, {},
            [](Stream& s, const Call& call) {
                s.command(cmdBindTransformFeedbackBuffers2EXT);
                s.u64(cmdBufId);
                s.u32(0);
                s.u32(1);
                s.arraySize(1);
                encodeAddressRange(s, wideOf(call), 0x1000);
            },
            {{0, 0x10000}, {0x80000000, 0}, {0xffffffff, 0xfffffffc}},
            VK_ERROR_VALIDATION_FAILED_EXT});
        p.push_back({"transform-feedback-bind-buffers-in-the-buffer", feedback, encodeBoundBuffer,
            [](Stream& s, const Call& call) {
                s.command(cmdBindTransformFeedbackBuffersEXT);
                s.u64(cmdBufId);
                s.u32(0);
                s.u32(1);
                s.arraySize(1);
                s.u64(bufferId);
                s.arraySize(1);
                s.u64(call.first);
                s.arraySize(1);
                s.u64(call.count == 0 ? ~0ull : call.count);   // 0 is the whole buffer
            },
            {{0, 0}, {0, 4096}, {boundBufferSize - 4, 4}}});
        // The same buffers by the address the host gives the bound buffer, which
        // a lookup of memory has to find: the buffer, its words, and the rest of
        // the 64 KiB of memory it lies in are memory, and the command buffer ends
        // as it did before the check. A range that starts or ends outside the
        // memory fails it (a driver without the check ends it VK_SUCCESS).
        using Range = std::pair<std::uint64_t, std::uint64_t>;
        const auto bindsAt = [](std::vector<Range> ranges) {
            return [ranges](Session& session) {
                const std::uint64_t base = askBufferAddress(session);
                for (const auto& [offset, size] : ranges) {
                    Stream s;
                    encodeBindFeedbackByAddress(s, base + offset, size);
                    require(session.send(s), "the context was lost on a binding by address");
                }
            };
        };
        p.push_back({.name = "transform-feedback-bind-by-address-in-the-memory",
            .device = ranges,
            .objects = encodeBoundBuffer,
            .script = bindsAt({{0, boundBufferSize}, {0, 4}, {boundBufferSize - 4, 4},
                {boundBufferSize, boundBufferSize}, {64 * 1024 - 4, 4}, {0, 64 * 1024}})});
        // Each of these has one range, as the command buffer fails for the first
        // that is outside the memory and a second could not be told.
        for (const auto& [name, range] :
            {std::pair{"transform-feedback-bind-by-address-at-the-end-of-the-memory",
                 Range{64 * 1024, 4}},
                std::pair{"transform-feedback-bind-by-address-across-the-end-of-the-memory",
                    Range{64 * 1024 - 4, 8}},
                std::pair{
                    "transform-feedback-bind-by-address-before-the-memory", Range{~0ull - 3, 4}}}) {
            p.push_back({.name = name,
                .device = ranges,
                .objects = encodeBoundBuffer,
                .end = VK_ERROR_VALIDATION_FAILED_EXT,
                .script = bindsAt({range})});
        }
        // The memory is freed after a binding found it: the lookup must not
        // answer from what it found (a driver whose lookup is not undone by the
        // free ends the command buffer VK_SUCCESS).
        p.push_back({.name = "transform-feedback-bind-by-address-after-the-memory-is-freed",
            .device = ranges,
            .objects = encodeBoundBuffer,
            .end = VK_ERROR_VALIDATION_FAILED_EXT,
            .script = [](Session& session) {
                const std::uint64_t base = askBufferAddress(session);
                Stream before;
                encodeBindFeedbackByAddress(before, base, boundBufferSize);
                require(session.send(before), "the context was lost on a binding by address");
                Stream freed;
                encodeFreeBoundMemory(freed);
                require(session.send(freed), "the context was lost on the free of the memory");
                Stream after;
                encodeBindFeedbackByAddress(after, base, boundBufferSize);
                require(session.send(after), "the context was lost on a binding after the free");
            }});
        // A range of no bytes reaches nothing, so it lies anywhere: at no
        // memory at all, and at the top of the address space.
        p.push_back({"transform-feedback-bind-empty-range-outside-memory", ranges, {},
            [](Stream& s, const Call& call) {
                s.command(cmdBindTransformFeedbackBuffers2EXT);
                s.u64(cmdBufId);
                s.u32(0);
                s.u32(1);
                s.arraySize(1);
                encodeAddressRange(s, wideOf(call), 0);
            },
            {{0, 0}, {0, 0x10000}, {0x80000000, 0}, {0xffffffff, 0xfffffffc}}});

        // The count forms by address: the count is read at an address in
        // memory, and the commands at one where none fits (the end of the
        // memory, or a place with less than a command before it) leave the
        // command out with no error. A maximum of zero needs no address.
        const auto countDrawsAt = [](Cmd command, std::uint64_t element) {
            return [command, element](Session& session) {
                const std::uint64_t base = askBufferAddress(session);
                for (const std::uint64_t distance : {std::uint64_t{0}, element - 1}) {
                    Stream s;
                    encodeCountDrawByAddress(s, command, base + 64 * 1024 - distance, base, 5, 16);
                    require(session.send(s), "the context was lost on a count draw by address");
                }
                Stream none;
                encodeCountDrawByAddress(none, command, 0, base, 0, 16);
                require(session.send(none), "the context was lost on a count draw of none");
            };
        };
        p.push_back({.name = "indirect-draw-count-address-no-room-in-the-memory",
            .device = addressed,
            .objects = encodeBoundBuffer,
            .script = countDrawsAt(cmdDrawIndirectCount2KHR, 16)});
        p.push_back({.name = "indirect-draw-indexed-count-address-no-room-in-the-memory",
            .device = addressed,
            .objects = encodeBoundBuffer,
            .script = countDrawsAt(cmdDrawIndexedIndirectCount2KHR, 20)});

        // The count word at an address no memory holds, with the commands at one
        // that does: the GPU reads the count whatever the commands are.
        for (const auto& [name, command] :
            {std::pair{
                 "indirect-draw-count-address-count-outside-memory", cmdDrawIndirectCount2KHR},
                std::pair{"indirect-draw-indexed-count-address-count-outside-memory",
                    cmdDrawIndexedIndirectCount2KHR}}) {
            p.push_back({.name = name,
                .device = addressed,
                .objects = encodeBoundBuffer,
                .end = VK_ERROR_VALIDATION_FAILED_EXT,
                .script = [command](Session& session) {
                    const std::uint64_t base = askBufferAddress(session);
                    for (const std::uint64_t count : {std::uint64_t{0}, std::uint64_t{0x10},
                             std::uint64_t{0x80000000}, std::uint64_t{0xfffffffffffffffc}}) {
                        Stream s;
                        encodeCountDrawByAddress(s, command, base, count, 1, 16);
                        require(session.send(s), "the context was lost on a count draw by address");
                    }
                }});
        }

        // The index buffer and the vertex buffers by address are fetched from on
        // the GPU, so each range lies inside memory, or has no bytes.
        const auto indexAt = [](Stream& s, std::uint64_t address, std::uint64_t size) {
            encodeBindIndexByAddress(s, address, size);
        };
        const auto vertexAt = [](Stream& s, std::uint64_t address, std::uint64_t size) {
            encodeBindVertexByAddress(s, address, size);
        };
        using Binder = void (*)(Stream&, std::uint64_t, std::uint64_t);
        for (const auto& [kind, binder] : {std::pair<const char*, Binder>{"index", indexAt},
                 std::pair<const char*, Binder>{"vertex", vertexAt}}) {
            const std::string name = std::string(kind) + "-buffer-bind-";
            p.push_back({.name = strings().emplace_back(name + "by-address-outside-memory").c_str(),
                .device = addressed,
                .command = [binder = binder](
                               Stream& s, const Call& call) { binder(s, wideOf(call), 0x1000); },
                .calls = {{0, 0x10000}, {0x80000000, 0}, {0xffffffff, 0xfffffffc}},
                .end = VK_ERROR_VALIDATION_FAILED_EXT});
            p.push_back(
                {.name = strings().emplace_back(name + "empty-range-outside-memory").c_str(),
                    .device = addressed,
                    .command = [binder = binder](
                                   Stream& s, const Call& call) { binder(s, wideOf(call), 0); },
                    .calls = {{0, 0}, {0, 0x10000}, {0x80000000, 0}, {0xffffffff, 0xfffffffc}}});
            p.push_back({.name = strings().emplace_back(name + "by-address-in-the-memory").c_str(),
                .device = addressed,
                .objects = encodeBoundBuffer,
                .script = [binder = binder](Session& session) {
                    const std::uint64_t base = askBufferAddress(session);
                    for (const auto& [offset, size] :
                        {Range{0, boundBufferSize}, Range{0, 4}, Range{boundBufferSize - 4, 4},
                            Range{64 * 1024 - 4, 4}, Range{0, 64 * 1024}, Range{64 * 1024, 0}}) {
                        Stream s;
                        binder(s, base + offset, size);
                        require(session.send(s), "the context was lost on a binding by address");
                    }
                }});
            p.push_back({.name = strings()
                             .emplace_back(name + "by-address-across-the-end-of-the-memory")
                             .c_str(),
                .device = addressed,
                .objects = encodeBoundBuffer,
                .end = VK_ERROR_VALIDATION_FAILED_EXT,
                .script = [binder = binder](Session& session) {
                    Stream s;
                    binder(s, askBufferAddress(session) + 64 * 1024 - 4, 8);
                    require(session.send(s), "the context was lost on a binding by address");
                }});
        }

        // The update and the copy of memory write as many bytes as the data and
        // the source have, whatever size the destination's range claims.
        p.push_back({.name = "memory-update-past-the-memory",
            .device = addressed,
            .objects = encodeBoundBuffer,
            .end = VK_ERROR_VALIDATION_FAILED_EXT,
            .script = [](Session& session) {
                Stream s;
                encodeUpdateMemory(s, askBufferAddress(session) + 64 * 1024 - 8, 8, 16);
                require(session.send(s), "the context was lost on an update of memory");
            }});
        p.push_back({.name = "memory-update-in-the-memory",
            .device = addressed,
            .objects = encodeBoundBuffer,
            .script = [](Session& session) {
                const std::uint64_t base = askBufferAddress(session);
                for (const auto& [offset, claim, data] :
                    {std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>{
                         64 * 1024 - 16, 16, 16},
                        {0, 4, 4}, {0, 4, 16}}) {
                    Stream s;
                    encodeUpdateMemory(s, base + offset, claim, data);
                    require(session.send(s), "the context was lost on an update of memory");
                }
                // No bytes, at no memory.
                Stream none;
                encodeUpdateMemory(none, 0x10000, 0, 0);
                require(session.send(none), "the context was lost on an update of no bytes");
            }});
        p.push_back({.name = "memory-copy-destination-claims-less-than-the-source",
            .device = addressed,
            .objects = encodeBoundBuffer,
            .end = VK_ERROR_VALIDATION_FAILED_EXT,
            .script = [](Session& session) {
                const std::uint64_t base = askBufferAddress(session);
                Stream s;
                encodeCopyMemory(s, base, 16, base + 64 * 1024 - 8, 8);
                require(session.send(s), "the context was lost on a copy of memory");
            }});
        p.push_back({.name = "memory-copy-in-the-memory",
            .device = addressed,
            .objects = encodeBoundBuffer,
            .script = [](Session& session) {
                const std::uint64_t base = askBufferAddress(session);
                for (const std::uint64_t destination : {std::uint64_t{256}, 64 * 1024 - 16ull}) {
                    Stream s;
                    encodeCopyMemory(s, base, 16, base + destination, 16);
                    require(session.send(s), "the context was lost on a copy of memory");
                }
                // A source of no bytes, anywhere.
                Stream none;
                encodeCopyMemory(none, 0x10000, 0, 0x20000, 0);
                require(session.send(none), "the context was lost on a copy of no bytes");
            }});

        // The regions of the copies between a buffer, or memory, and an image
        // take the bytes of the specification: a row of the blocks of the
        // extent, in rows of the row length and slices of the image height. The
        // footprint is held to the buffer, and for memory to the range the
        // application claims and to the memory object. 64 by 64 RGBA8, or
        // BC1 (4 by 4 blocks of 8 bytes).
        struct CopyCase {
            const char* name;
            VkFormat format;
            std::uint32_t layers;
            ImageRegion region;
            std::uint64_t footprint;
        };
        const std::vector<CopyCase> copyCases = {
            {"rgba8", VK_FORMAT_R8G8B8A8_UNORM, 1, {0, 0, 1, 8, 8}, 7 * 32 + 32},
            // The row length is larger than the extent: rows of 64 bytes, and
            // the last row needs only the 32 of the extent.
            {"rgba8-row-length", VK_FORMAT_R8G8B8A8_UNORM, 1, {16, 0, 1, 8, 8}, 7 * 64 + 32},
            // The image height is larger than the extent, with two layers.
            {"rgba8-image-height", VK_FORMAT_R8G8B8A8_UNORM, 2, {0, 16, 2, 8, 8},
                16 * 32 + 7 * 32 + 32},
            {"bc1", VK_FORMAT_BC1_RGB_UNORM_BLOCK, 1, {0, 0, 1, 8, 8}, 16 + 16},
            // 16 texels of row length are 4 blocks of 32 bytes, and 16 rows of
            // image height are 4 rows of blocks.
            {"bc1-row-length-and-image-height", VK_FORMAT_BC1_RGB_UNORM_BLOCK, 2, {16, 16, 2, 8, 8},
                4 * 32 + 32 + 16},
        };
        for (const CopyCase& copy : copyCases) {
            const auto objects = [copy](Stream& s) {
                encodeBufferAndImage(s, copy.format, copy.layers);
            };
            const auto copyAt = [copy](Stream& s, const Call& call) {
                // The call's first is the direction, and its count the offset
                // the row chooses: the last bytes of the buffer, one before them,
                // the end, and the top of 64 bits.
                const std::uint64_t offsets[] = {boundBufferSize - copy.footprint,
                    boundBufferSize - copy.footprint + 1, boundBufferSize, ~0ull};
                encodeBufferImageCopy(s, call.first ? cmdCopyImageToBuffer2 : cmdCopyBufferToImage2,
                    copy.region, offsets[call.count]);
            };
            p.push_back({.name = strings()
                             .emplace_back(
                                 std::string("buffer-image-copy-") + copy.name + "-in-the-buffer")
                             .c_str(),
                .objects = objects,
                .command = copyAt,
                .calls = {{0, 0}, {1, 0}}});
            p.push_back({.name = strings()
                             .emplace_back(
                                 std::string("buffer-image-copy-") + copy.name + "-past-the-buffer")
                             .c_str(),
                .objects = objects,
                .command = copyAt,
                .calls = {{0, 2}, {1, 2}, {0, 3}, {1, 3}},
                .end = VK_ERROR_VALIDATION_FAILED_EXT});
            // A region one byte past the end of the buffer is refused only by
            // the footprint of the format, the row length and the image height,
            // and a command buffer that has one copy refused fails whatever
            // else it holds: each direction is a row of its own, alone.
            for (const bool toTheBuffer : {false, true}) {
                p.push_back({.name = strings()
                                 .emplace_back(std::string("buffer-image-copy-") + copy.name +
                                     "-one-byte-past-the-buffer-" +
                                     (toTheBuffer ? "to-the-buffer" : "to-the-image"))
                                 .c_str(),
                    .objects = objects,
                    .command = copyAt,
                    .calls = {{toTheBuffer ? 1u : 0u, 1}},
                    .end = VK_ERROR_VALIDATION_FAILED_EXT});
            }
        }
        // By address, the footprint is held to the claimed range and to memory.
        for (const CopyCase& copy : copyCases) {
            if (std::string(copy.name) == "rgba8-image-height" || std::string(copy.name) == "bc1")
                continue;
            const auto objects = [copy](Stream& s) {
                encodeBufferAndImage(s, copy.format, copy.layers);
            };
            // The range of exactly the footprint at the start of the memory,
            // and at the end of it.
            p.push_back({.name = strings()
                             .emplace_back(
                                 std::string("memory-image-copy-") + copy.name + "-in-the-memory")
                             .c_str(),
                .device = addressed,
                .objects = objects,
                .script = [copy](Session& session) {
                    const std::uint64_t base = askBufferAddress(session);
                    for (const Cmd command : {cmdCopyMemoryToImageKHR, cmdCopyImageToMemoryKHR}) {
                        for (const std::uint64_t at :
                            {std::uint64_t{0}, 64 * 1024 - copy.footprint}) {
                            Stream s;
                            encodeMemoryImageCopy(
                                s, command, copy.region, base + at, copy.footprint);
                            require(session.send(s), "the context was lost on a copy of memory");
                        }
                    }
                }});
            // The range claims a byte less than the footprint; or claims a great
            // deal, from an address that leaves less than the footprint in the
            // memory (the claim alone would let it run past the memory).
            for (const auto& [suffix, fromEnd, claim] :
                {std::tuple<const char*, std::uint64_t, std::uint64_t>{
                     "claims-too-little", 64 * 1024, copy.footprint - 1},
                    {"runs-past-the-memory", copy.footprint - 1, 0x10000}}) {
                p.push_back({.name = strings()
                                 .emplace_back(
                                     std::string("memory-image-copy-") + copy.name + "-" + suffix)
                                 .c_str(),
                    .device = addressed,
                    .objects = objects,
                    .end = VK_ERROR_VALIDATION_FAILED_EXT,
                    .script = [copy, fromEnd = fromEnd, claim = claim](Session& session) {
                        const std::uint64_t base = askBufferAddress(session);
                        Stream s;
                        encodeMemoryImageCopy(s, cmdCopyMemoryToImageKHR, copy.region,
                            base + 64 * 1024 - fromEnd, claim);
                        require(session.send(s), "the context was lost on a copy of memory");
                    }});
            }
        }

        // The image side of the same copies: the mip level, the texels and the
        // layers a region names lie in the image, and one that does not leaves
        // the command out and fails the command buffer. The unfixed driver
        // takes the region: the command buffer ends well, or Metal's own
        // validation ends the process. The buffer has room for all of them
        // (4096 bytes; 8 by 8 RGBA8 is 256 bytes a layer).
        struct ImageCase {
            const char* name;
            std::uint32_t layers;  // of the image
            std::uint32_t mips;
            ImageRegion region;
        };
        constexpr std::uint32_t remaining = 0xffffffff;
        const std::vector<ImageCase> imageInside = {
            // The last mip level of three (64, 32 and 16 texels wide).
            {"last-mip-level", 1, 3, {0, 0, 1, 16, 16, 2}},
            {"second-mip-level-whole", 1, 3, {0, 0, 1, 32, 32, 1}},
            {"corner-of-the-image", 1, 1, {0, 0, 1, 8, 8, 0, 0, 56, 56}},
            {"corner-of-a-mip-level", 1, 3, {0, 0, 1, 8, 8, 1, 0, 24, 24}},
            {"all-the-remaining-layers", 2, 1, {0, 0, remaining, 8, 8}},
            {"the-remaining-layers-from-the-second", 3, 1, {0, 0, remaining, 8, 8, 0, 1}},
            {"the-last-layer", 3, 1, {0, 0, 1, 8, 8, 0, 2}},
            {"every-layer", 3, 1, {0, 0, 3, 8, 8}},
        };
        const std::vector<ImageCase> imageOutside = {
            {"mip-level-at-the-count", 1, 1, {0, 0, 1, 8, 8, 1}},
            {"mip-level-past-the-count", 1, 3, {0, 0, 1, 8, 8, 3}},
            {"mip-level-far-past-the-count", 1, 3, {0, 0, 1, 8, 8, 0xffffffff}},
            // 17 texels are in the image but not in its third mip level.
            {"extent-past-the-mip-level", 1, 3, {0, 0, 1, 17, 17, 2}},
            {"extent-past-the-image", 1, 1, {0, 0, 1, 65, 8}},
            {"offset-past-the-image", 1, 1, {0, 0, 1, 8, 8, 0, 0, 57, 0}},
            {"offset-below-the-image", 1, 1, {0, 0, 1, 8, 8, 0, 0, -1, 0}},
            {"offset-below-the-image-by-a-lot", 1, 1, {0, 0, 1, 8, 8, 0, 0, INT32_MIN, 0}},
            {"offset-past-the-mip-level", 1, 3, {0, 0, 1, 8, 8, 1, 0, 25, 0}},
            {"offset-far-past-the-image", 1, 1, {0, 0, 1, 8, 8, 0, 0, INT32_MAX, 0}},
            {"layer-count-past-the-image", 2, 1, {0, 0, 3, 8, 8}},
            {"first-layer-at-the-count", 2, 1, {0, 0, 1, 8, 8, 0, 2}},
            {"layers-past-the-image-from-the-second", 2, 1, {0, 0, 2, 8, 8, 0, 1}},
            // The sum of the first layer and the count wraps in 32 bits.
            {"layers-wrap", 2, 1, {0, 0, 2, 8, 8, 0, 0xffffffff}},
            {"first-layer-past-the-remaining", 2, 1, {0, 0, remaining, 8, 8, 0, 3}},
        };
        for (const bool inside : {true, false}) {
            std::uint32_t at = 0;
            for (const ImageCase& image : inside ? imageInside : imageOutside) {
                const auto objects = [image](Stream& s) {
                    encodeBufferAndMippedImage(
                        s, VK_FORMAT_R8G8B8A8_UNORM, image.layers, image.mips);
                };
                // The direction alternates, so that each of the two commands is
                // tried with cases of every kind.
                const std::uint32_t direction = at++ & 1;
                const auto copyHere = [image](Stream& s, const Call& call) {
                    encodeBufferImageCopy(s,
                        call.first ? cmdCopyImageToBuffer2 : cmdCopyBufferToImage2, image.region,
                        0);
                };
                p.push_back({.name = strings()
                                 .emplace_back(std::string("buffer-image-copy-") +
                                     (inside ? "inside-" : "outside-") + image.name)
                                 .c_str(),
                    .objects = objects,
                    .command = copyHere,
                    .calls = {{direction, 0}},
                    .end = inside ? VK_SUCCESS : VK_ERROR_VALIDATION_FAILED_EXT});
            }
        }
        // By address the same checks stand: a mip level, a texel and a layer.
        for (const bool inside : {true, false}) {
            for (const char* name : inside
                    ? std::vector<const char*>{"last-mip-level", "corner-of-the-image",
                          "all-the-remaining-layers"}
                    : std::vector<const char*>{"mip-level-at-the-count",
                          "extent-past-the-mip-level", "offset-below-the-image",
                          "layer-count-past-the-image", "layers-wrap"}) {
                const ImageCase image = [&] {
                    for (const ImageCase& candidate : inside ? imageInside : imageOutside)
                        if (std::string(candidate.name) == name)
                            return candidate;
                    require(false, "a memory image row names a case that is not there");
                    return imageInside[0];
                }();
                p.push_back({.name = strings()
                                 .emplace_back(std::string("memory-image-copy-") +
                                     (inside ? "inside-" : "outside-") + image.name)
                                 .c_str(),
                    .device = addressed,
                    .objects =
                        [image](Stream& s) {
                            encodeBufferAndMippedImage(
                                s, VK_FORMAT_R8G8B8A8_UNORM, image.layers, image.mips);
                        },
                    .end = inside ? VK_SUCCESS : VK_ERROR_VALIDATION_FAILED_EXT,
                    .script =
                        [image](Session& session) {
                            const std::uint64_t base = askBufferAddress(session);
                            for (const Cmd command :
                                {cmdCopyMemoryToImageKHR, cmdCopyImageToMemoryKHR}) {
                                Stream s;
                                encodeMemoryImageCopy(s, command, image.region, base, 4096);
                                require(
                                    session.send(s), "the context was lost on a copy of memory");
                            }
                        }});
            }
        }

        // A 3D image made to be seen as an array has one layer for a copy
        // with a buffer: its slices are the depth of the region, and the layers
        // of its depth are not layers (a driver that took them hands Metal a
        // slice of a 3D texture that has none).
        for (const auto& [name, region, valid] :
            {std::tuple<const char*, ImageRegion, bool>{
                 "inside-3d-first-layer", {0, 0, 1, 8, 8}, true},
                {"outside-3d-layers-of-the-depth", {0, 0, 2, 8, 8}, false},
                {"outside-3d-second-layer", {0, 0, 1, 8, 8, 0, 1}, false}}) {
            for (const bool toImage : {true, false}) {
                p.push_back({.name = strings()
                                 .emplace_back(std::string("buffer-image-copy-") + name +
                                     (toImage ? "-to-the-image" : "-to-the-buffer"))
                                 .c_str(),
                    .objects = encodeBufferAndVolume,
                    .command =
                        [region = region](Stream& s, const Call& call) {
                            encodeBufferImageCopy(s,
                                call.first ? cmdCopyImageToBuffer2 : cmdCopyBufferToImage2, region,
                                0);
                        },
                    .calls = {{toImage ? 0u : 1u, 0}},
                    .end = valid ? VK_SUCCESS : VK_ERROR_VALIDATION_FAILED_EXT});
            }
        }

        // A region the conversion refuses fails the command buffer: a row
        // length below the extent, one the stride of a row cannot hold, and an
        // image height below the extent. The unfixed driver leaves the region
        // out and ends the command buffer well.
        for (const auto& [name, region] :
            {std::pair<const char*, ImageRegion>{"row-length-below-the-extent", {7, 0, 1, 8, 8}},
                {"image-height-below-the-extent", {0, 7, 1, 8, 8}},
                {"row-length-too-wide-for-a-row", {0xffffffff, 0, 1, 8, 8}},
                {"row-length-and-image-height-both-below", {1, 1, 1, 8, 8}}}) {
            for (const bool toImage : {true, false}) {
                p.push_back({.name = strings()
                                 .emplace_back(std::string("buffer-image-copy-") + name +
                                     (toImage ? "-to-the-image" : "-to-the-buffer"))
                                 .c_str(),
                    .objects =
                        [](Stream& s) { encodeBufferAndImage(s, VK_FORMAT_R8G8B8A8_UNORM, 1); },
                    .command =
                        [region = region](Stream& s, const Call& call) {
                            encodeBufferImageCopy(s,
                                call.first ? cmdCopyImageToBuffer2 : cmdCopyBufferToImage2, region,
                                0);
                        },
                    .calls = {{toImage ? 0u : 1u, 0}},
                    .end = VK_ERROR_VALIDATION_FAILED_EXT});
            }
        }
        p.push_back({.name = "memory-image-copy-row-length-below-the-extent",
            .device = addressed,
            .objects = [](Stream& s) { encodeBufferAndImage(s, VK_FORMAT_R8G8B8A8_UNORM, 1); },
            .end = VK_ERROR_VALIDATION_FAILED_EXT,
            .script =
                [](Session& session) {
                    const std::uint64_t base = askBufferAddress(session);
                    Stream s;
                    encodeMemoryImageCopy(s, cmdCopyMemoryToImageKHR, {7, 0, 1, 8, 8}, base, 4096);
                    require(session.send(s), "the context was lost on a copy of memory");
                }});

        // What a bind does with an offset that leaves the buffer or the image
        // past the memory: it is refused, which the renderer answers by ending
        // the context that sent it (every failed bind does), and another
        // context is served as before. Heap memory is refused by Metal as
        // well, so these rows show the refusal and the isolation, and cannot
        // tell the check from Metal's; the check is for a memory object that
        // is a host pointer, which the model in the tooling test covers.
        p.push_back({.name = "bind-buffer-memory-at-the-end",
            .objects = [](Stream& s) { encodeBoundBufferAt(s, 64 * 1024 - boundBufferSize); },
            .command = [](Stream& s, const Call&) { encodeFillBoundBuffer(s); },
            .calls = {{0, 0}}});
        for (const auto& [name, offset] :
            {std::pair<const char*, std::uint64_t>{
                 "bind-buffer-memory-past-the-end", 64 * 1024 - boundBufferSize / 2},
                {"bind-buffer-memory-at-the-size", 64 * 1024},
                {"bind-buffer-memory-offset-wraps", 0xfffffffffffff000ull},
                {"bind-buffer-memory-offset-at-the-top", ~0ull}}) {
            p.push_back({.name = name,
                .objects = [offset = offset](Stream& s) { encodeBoundBufferAt(s, offset); },
                .command = [](Stream& s, const Call&) { encodeFillBoundBuffer(s); },
                .calls = {{0, 0}},
                .endsContext = true});
        }
        // The image is 64 by 64 RGBA8 (16 KiB) in 64 KiB of memory.
        const auto copyToImage = [](Stream& s, const Call&) {
            encodeBufferImageCopy(s, cmdCopyBufferToImage2, {0, 0, 1, 8, 8}, 0);
        };
        p.push_back({.name = "bind-image-memory-in-the-memory",
            .objects =
                [](Stream& s) {
                    encodeBoundBuffer(s);
                    encodeTransferImageAt(s, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 32 * 1024);
                },
            .command = copyToImage,
            .calls = {{0, 0}}});
        for (const auto& [name, offset] :
            {std::pair<const char*, std::uint64_t>{"bind-image-memory-past-the-end", 56 * 1024},
                {"bind-image-memory-at-the-size", 64 * 1024},
                {"bind-image-memory-offset-wraps", 0xfffffffffffff000ull},
                {"bind-image-memory-offset-at-the-top", ~0ull - 0xfffull}}) {
            p.push_back({.name = name,
                .objects =
                    [offset = offset](Stream& s) {
                        encodeBoundBuffer(s);
                        encodeTransferImageAt(s, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, offset);
                    },
                .command = copyToImage,
                .calls = {{0, 0}},
                .endsContext = true});
        }

        // The stream of an indexed query.
        p.push_back({"transform-feedback-query-stream", feedback, encodeStreamQueryPool,
            [](Stream& s, const Call& call) {
                s.command(cmdBeginQueryIndexedEXT);
                s.u64(cmdBufId);
                s.u64(queryPoolId);
                s.u32(0);
                s.u32(0);
                s.u32(call.first);
                s.command(cmdEndQueryIndexedEXT);
                s.u64(cmdBufId);
                s.u64(queryPoolId);
                s.u32(0);
                s.u32(call.first);
            },
            indexCalls(4)});

        // The blend of each colour attachment.
        const DeviceExtras blend = deviceWith({VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME});
        p.push_back(rangeRow("blend-enable", blend, cmdSetColorBlendEnableEXT, 1, 8, 1));
        p.push_back(rangeRow("blend-equation", blend, cmdSetColorBlendEquationEXT, 6, 8));
        p.push_back(rangeRow("blend-write-mask", blend, cmdSetColorWriteMaskEXT, 1, 8, 0xf));
        p.push_back(rangeRow("blend-advanced",
            deviceWith({VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME,
                VK_EXT_BLEND_OPERATION_ADVANCED_EXTENSION_NAME}),
            cmdSetColorBlendAdvancedEXT, 5, 8));

        // The viewports and the scissors.
        p.push_back(rangeRow("viewport", {}, cmdSetViewport, 6, 16, floatOne));
        p.push_back(countRow("viewport-with-count", cmdSetViewportWithCount, 6, 16, floatOne));
        p.push_back(rangeRow("scissor", {}, cmdSetScissor, 4, 16, 1));
        p.push_back(countRow("scissor-with-count", cmdSetScissorWithCount, 4, 16, 1));

        // The sample locations: a grid of side `count` holds count * count of
        // them, and the state holds 32.
        p.push_back({"sample-locations", deviceWith({VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME}), {},
            encodeSampleLocations, {{0, 1}, {0, 2}, {0, 4}, {0, 8}, {0, 256}, {0, 1}}});

        // The vertex input: a binding or a location the state has no slot for.
        const DeviceExtras input = deviceWith({VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME});
        p.push_back({"vertex-input-binding", input, {},
            [](Stream& s, const Call& call) { encodeVertexInput(s, call, true); }, indexCalls(32)});
        p.push_back({"vertex-input-location", input, {},
            [](Stream& s, const Call& call) { encodeVertexInput(s, call, false); },
            indexCalls(32)});

        // The vertex buffers, and the strides the same command may set.
        p.push_back({"bind-vertex-buffers", {}, {},
            [](Stream& s, const Call& call) {
                encodeFirstCountHandles(s, cmdBindVertexBuffers, call, 2);
            },
            rangeCalls(32)});
        // The ranges are empty, which lie anywhere; a vertex buffer that no
        // memory holds is a row of its own.
        p.push_back({"bind-vertex-buffers-with-strides", addressCommandsWith({}), {},
            [](Stream& s, const Call& call) { encodeBindVertexBuffers3(s, call, 0); },
            rangeCalls(32)});

        // The colour attachments of a rendering, where their locations go and
        // which input attachment reads them.
        p.push_back({"begin-rendering-colour-attachments", {}, {}, encodeRendering,
            {{0, 0}, {0, 1}, {0, 8}, {0, 9}, {0, 4096}, {0, 1}}});
        p.push_back(
            {"clear-attachments-colour-attachment", {}, {}, encodeClearAttachment, indexCalls(8)});
        const DeviceExtras localRead =
            deviceWith({VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME});
        p.push_back({"rendering-attachment-locations", localRead, {},
            encodeRenderingAttachmentLocations,
            {{0, 1}, {0, 8}, {0, 9}, {0, 4096}, {0, 1 << 18}, {200, 1}, {topIndex, 2}, {0, 1}}});
        p.push_back({"rendering-input-attachment-indices", localRead, {},
            encodeRenderingInputAttachmentIndices,
            {{0, 1}, {0, 8}, {0, 9}, {0, 4096}, {0, 1 << 18}, {0, 1}}});

        // The descriptor sets, the push descriptor set, and the push constants.
        p.push_back({"bind-descriptor-sets", {}, encodeEmptyPipelineLayout,
            encodeBindDescriptorSets, rangeCalls(32)});
        p.push_back({"push-descriptor-set", deviceWith({VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME}),
            encodePushDescriptorLayout, encodePushDescriptorSet, indexCalls(32)});

        // The dynamic offsets of the descriptor sets bound, and the dynamic
        // buffers they come with. A set layout of 32 dynamic uniform buffers
        // is what the device allows a set; the call's first is the number of
        // sets bound, and its count the number of offsets.
        const auto dynamicSet = [](Stream& s) {
            encodeSetLayout(s, setLayoutId, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 32);
            encodePipelineLayoutOf(s, {setLayoutId});
            encodeDescriptorSet(s, setLayoutId, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 32);
        };
        p.push_back({"bind-descriptor-sets-dynamic-offsets", {}, dynamicSet,
            encodeBindSetsWithZeroOffsets, {{1, 32}, {1, 0}, {1, 1}, {1, 16}, {1, 33}, {1, 32}}});
        // A set of a layout that has no dynamic buffer, bound with a pipeline
        // layout that has 32.
        p.push_back({"bind-descriptor-sets-of-another-layout", {},
            [](Stream& s) {
                encodeSetLayout(s, setLayoutId, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 32);
                encodeSetLayout(s, otherSetLayoutId, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1);
                encodePipelineLayoutOf(s, {setLayoutId});
                encodeDescriptorSet(s, otherSetLayoutId, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1);
            },
            encodeBindSetsWithZeroOffsets, {{1, 32}, {1, 1}, {1, 32}}});
        // More dynamic buffers than the 64 the state holds: sets of 32 from the
        // first, a sum that passes 255 and 64, in pipeline layouts of up to 32
        // such sets. The offsets are not zero, so that the unfixed driver
        // fills the state that follows the 64 with values: a graphics state is
        // followed by the pointers of the push descriptor sets, which the
        // command buffer frees when it is freed, and a compute state by the
        // end of the command buffer's block.
        const auto manySets = [](Stream& s) {
            encodeSetLayout(s, setLayoutId, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 32);
            encodePipelineLayoutOf(s, std::vector<std::uint64_t>(32, setLayoutId));
            encodeDescriptorSet(s, setLayoutId, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 32);
        };
        constexpr std::uint32_t someOffset = 0x5a5a5a5a;
        // The pipeline layout of 32 such sets holds more dynamic uniform buffers than the
        // device allows a pipeline layout, and the renderer's input check refuses it.
        p.push_back({.name = "bind-descriptor-sets-more-dynamic-buffers-than-the-state-has",
            .objects = manySets,
            .command =
                [](Stream& s, const Call& call) {
                    encodeBindSetsWithOffsets(s, call, VK_PIPELINE_BIND_POINT_GRAPHICS, someOffset);
                },
            .calls = {{1, 32}, {2, 64}, {3, 96}, {4, 128}, {9, 288}, {32, 1024}, {1, 32}},
            .endsContext = true});
        p.push_back(
            {.name = "bind-descriptor-sets-more-dynamic-buffers-than-the-compute-state-has",
                .objects = manySets,
                .command =
                    [](Stream& s, const Call& call) {
                        encodeBindSetsWithOffsets(
                            s, call, VK_PIPELINE_BIND_POINT_COMPUTE, someOffset);
                    },
                .calls = {{1, 32}, {4, 128}, {9, 288}, {32, 1024}, {1, 32}},
                .endsContext = true});

        // A push descriptor update that writes: to a binding of a layout that
        // has one, or a number past it; from an element of the one descriptor
        // the binding has, or past the set's 2048 bytes; and into a set number
        // whose set layout the pipeline layout leaves out.
        const DeviceExtras pushDescriptor = deviceWith({VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME});
        p.push_back(
            {"push-descriptor-set-write-binding", pushDescriptor, encodePushDescriptorLayout,
                [](Stream& s, const Call& call) {
                    encodePushDescriptorWrite(s, call, PushWrite::binding, 0);
                },
                {{0, 1}, {1, 1}, {31, 1}, {farIndex, 1}, {topIndex, 1}, {0, 1}}});
        // The same write of a vkUpdateDescriptorSets to a binding past the one
        // the set layout has: a write of buffers has no check of its own for
        // the binding, which the lookup of the descriptor makes.
        p.push_back({"update-descriptor-sets-write-binding", {},
            [](Stream& s) {
                encodeSetLayout(s, setLayoutId, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1);
                encodeDescriptorSet(s, setLayoutId, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1);
            },
            [](Stream& s, const Call& call) {
                encodeUpdateWrite(s, call, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, Infos::buffer, true);
            },
            {{0, 1}, {1, 1}, {31, 1}, {farIndex, 1}, {topIndex, 1}, {0, 1}}});
        // The element of a write sums with the index of each of its descriptors
        // in 32 bits: the calls from the top of the element numbers carry the
        // sum past it, to element zero and the ones after it. A push descriptor
        // set cannot be read back through Venus, so this row sends the wrap and
        // the driver must still end the command buffer; that element zero keeps
        // its buffer is read back by gpu-kosmickrisp-descriptor-writes.
        p.push_back(
            {"push-descriptor-set-write-element", pushDescriptor, encodePushDescriptorLayout,
                [](Stream& s, const Call& call) {
                    encodePushDescriptorWrite(s, call, PushWrite::element, 0);
                },
                {{0, 1}, {0, 128}, {0, 129}, {0, 1 << 16}, {127, 2}, {farIndex, 1}, {topIndex, 2},
                    {topIndex - 1, 3}, {0, 1}}});
        p.push_back({"push-descriptor-set-write-to-an-empty-set-number", pushDescriptor,
            [](Stream& s) {
                encodeSetLayout(s, setLayoutId, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
                    VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT);
                encodePipelineLayoutOf(s, {setLayoutId, 0});
            },
            [](Stream& s, const Call& call) {
                encodePushDescriptorWrite(s, call, PushWrite::binding, 1);
            },
            {{0, 1}, {0, 1}}});

        // A write of images to a binding that has an immutable sampler for its
        // one element: the element, one that lies in the set but past the
        // array of the binding, and one that lies far past the set. The sampler
        // of the write is the null handle, which the driver ignores for an
        // element of the binding and has nothing to ignore for another.
        const std::vector<Call> pastTheArray = {
            {0, 1}, {1, 1}, {2, 1}, {farIndex, 1}, {topIndex, 2}, {topIndex - 1, 3}, {0, 1}};
        const auto immutablePush = [](Stream& s) {
            encodeSampler(s);
            encodeImmutableSamplerLayout(
                s, setLayoutId, VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT);
            encodePipelineLayoutOf(s, {setLayoutId});
        };
        for (const auto& [name, type] :
            {std::pair{"push-descriptor-set-write-image-past-immutable-samplers",
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER},
                std::pair{"push-descriptor-set-write-sampler-past-immutable-samplers",
                    VK_DESCRIPTOR_TYPE_SAMPLER}}) {
            p.push_back({name, pushDescriptor, immutablePush,
                [type](
                    Stream& s, const Call& call) { encodePushWrite(s, call, type, Infos::image); },
                pastTheArray});
        }
        p.push_back({"update-descriptor-sets-write-image-past-immutable-samplers", {},
            [](Stream& s) {
                encodeSampler(s);
                encodeImmutableSamplerLayout(s, setLayoutId, 0);
                encodeDescriptorSet(s, setLayoutId, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1);
            },
            [](Stream& s, const Call& call) {
                encodeUpdateWrite(s, call, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, Infos::image);
            },
            pastTheArray});
        // A write of a combined image sampler whose sampler is the null handle,
        // to a binding that has no immutable sampler to take its place.
        p.push_back({"push-descriptor-set-write-sampler-handle-null", pushDescriptor,
            encodePushDescriptorLayout,
            [](Stream& s, const Call& call) {
                encodePushWrite(s, call, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, Infos::image);
            },
            {{0, 1}, {0, 2}, {1, 1}}});
        // A write that has no array of the infos it needs.
        p.push_back({"push-descriptor-set-write-without-image-infos", pushDescriptor, immutablePush,
            [](Stream& s, const Call& call) {
                encodePushWrite(s, call, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, Infos::none);
            },
            {{0, 1}, {0, 2}, {1, 1}}});
        p.push_back({"update-descriptor-sets-write-without-image-infos", {},
            [](Stream& s) {
                encodeSampler(s);
                encodeImmutableSamplerLayout(s, setLayoutId, 0);
                encodeDescriptorSet(s, setLayoutId, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1);
            },
            [](Stream& s, const Call& call) {
                encodeUpdateWrite(s, call, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, Infos::none);
            },
            {{0, 1}, {0, 2}, {1, 1}}});
        // The same write to a binding of two elements and no immutable sampler:
        // the second descriptor of a write of two is inside the set, and a driver
        // that read the array it has not been given would read the second
        // element of it, an address no pointer to the infos holds.
        p.push_back({"update-descriptor-sets-write-two-elements-without-image-infos", {},
            [](Stream& s) {
                encodeSetLayout(s, setLayoutId, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2);
                encodeDescriptorSet(s, setLayoutId, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2);
            },
            [](Stream& s, const Call& call) {
                encodeUpdateWrite(s, call, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, Infos::none);
            },
            {{0, 2}, {0, 1}, {1, 1}}});
        p.push_back({"push-descriptor-set-write-without-buffer-infos", pushDescriptor,
            encodePushDescriptorLayout,
            [](Stream& s, const Call& call) {
                encodePushWrite(s, call, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, Infos::none);
            },
            {{0, 1}, {0, 2}}});

        // The layers of the rectangles a clear covers: one rectangle of many
        // layers, and two that add up to a count that wraps to one.
        // A count of layers that is not clipped is a loop of billions of draws,
        // so the row is given the seconds a clear takes and no more.
        p.push_back({.name = "clear-attachments-layers",
            .command = encodeClearLayers,
            .calls = {{1, 0}, {3, 0}, {topIndex, 0}, {0x80000000, 0x80000001}, {1, 1},
                {0x7fffffff, 0x7fffffff}, {1, 0}},
            .budgetSeconds = 40});

        // The queries of a pool: begun and ended, reset, written a timestamp, and
        // copied to a buffer. A query past the pool, a range that ends past it, a
        // stride or an offset that breaks the alignment of the results and a
        // stride of zero for more than one query are refused by the renderer
        // (refusals() below) before the host driver sees them. The reset and the copy of a command buffer only
        // record a dispatch over the queries: the fault of an unfixed driver
        // is the access of that dispatch, which a recording does not run and
        // no row sends, so these two rows reach the clip of the range and
        // cannot fail without it. The tooling test of vk_clipped_count covers
        // the clip, and the reset by the host below the access that the CPU
        // makes.
        const auto occlusion = [](Stream& s) { encodeQueryPoolOf(s, VK_QUERY_TYPE_OCCLUSION, 4); };
        p.push_back({"query-begin-end", {}, occlusion, encodeBeginEndQuery, indexCalls(4)});
        p.push_back({"query-reset-records", {}, occlusion, encodeResetQueries, rangeCalls(4)});
        DeviceExtras synchronization = {};
        synchronization.vulkan13Synchronization2 = true;
        p.push_back({"query-write-timestamp", synchronization,
            [](Stream& s) { encodeQueryPoolOf(s, VK_QUERY_TYPE_TIMESTAMP, 4); },
            encodeWriteTimestamp, indexCalls(4)});
        // A pool of one query has one sample for the stages of a rendering to
        // share; a second stage waits for the end of the pass.
        p.push_back({"query-write-timestamp-at-two-stages", synchronization,
            [](Stream& s) {
                encodeQueryPoolOf(s, VK_QUERY_TYPE_TIMESTAMP, 1);
                encodeColourImageView(s);
            },
            encodeWriteStageTimestamps, {{0, 0}, {0, 0}}});
        // The host zeroes the queries of vkResetQueryPool itself, which an
        // unfixed driver does at the address of every query it was given.
        DeviceExtras hostReset = {};
        hostReset.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES};
        p.push_back({"query-reset-by-the-host", hostReset, occlusion, encodeResetQueriesByTheHost,
            rangeCalls(4)});
        p.push_back({"query-reset-by-the-host-timestamps", hostReset,
            [](Stream& s) { encodeQueryPoolOf(s, VK_QUERY_TYPE_TIMESTAMP, 4); },
            encodeResetQueriesByTheHost, rangeCalls(4)});
        // vkGetQueryPoolResults reads and writes on the host, so a fault shows
        // on the host and not on the GPU: a first or a count that reaches past
        // the pool reads the host mapping of the pool far beyond its end, and
        // a stride that reaches past the data writes far beyond the reply. On
        // a driver without the check the host process faults on either; with
        // it, the queries outside the pool and the ones whose results do not
        // fit are left out, and the others are written. The results are asked
        // for with VK_QUERY_RESULT_PARTIAL_BIT, which writes a query that is
        // not available and answers VK_SUCCESS.
        const Reply success{getQueryPoolResults, VK_SUCCESS};
        p.push_back({"query-results-past-the-pool", {}, occlusion,
            [](Stream& s, const Call& call) {
                encodeGetQueryResults(
                    s, call.first, call.count, 1024, 4, VK_QUERY_RESULT_PARTIAL_BIT);
            },
            {{4, 1}, {0xfffffff0, 8}, {0x7fffffff, 4}, {0xffffffff, 2}, {2, 100}, {0, 4}},
            VK_SUCCESS, success});
        // The call's first is the stride, which no data of 16 bytes holds
        // more than the first query of.
        p.push_back({"query-results-stride-past-the-data", {}, occlusion,
            [](Stream& s, const Call& call) {
                encodeGetQueryResults(
                    s, 0, call.count, 16, call.first, VK_QUERY_RESULT_PARTIAL_BIT);
            },
            {{0x40000000, 4}, {0xffffffff, 2}, {4, 4}}, VK_SUCCESS, success});
        // The calls that fit exactly, which the check does not change.
        p.push_back({"query-results-in-the-pool", {}, occlusion,
            [](Stream& s, const Call& call) {
                encodeGetQueryResults(
                    s, call.first, call.count, 16, 4, VK_QUERY_RESULT_PARTIAL_BIT);
            },
            {{0, 4}, {3, 1}, {1, 3}}, VK_SUCCESS, success});
        p.push_back({"query-results-in-the-pool-64-bit-with-availability", {}, occlusion,
            [](Stream& s, const Call& call) {
                encodeGetQueryResults(s, call.first, call.count, 64, 16,
                    VK_QUERY_RESULT_PARTIAL_BIT | VK_QUERY_RESULT_64_BIT |
                        VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            },
            {{0, 4}, {3, 1}, {1, 3}}, VK_SUCCESS, success});
        // A copy of results is a write of the GPU, a stride apart from the
        // offset, which the buffer must hold to the last (8-byte) result. A
        // destination whose results end past the buffer fails the command
        // buffer; a driver without the check records the address, and the
        // command buffer ends VK_SUCCESS, with nothing submitted.
        const auto poolAndBuffer = [](Stream& s) {
            encodeQueryPoolOf(s, VK_QUERY_TYPE_OCCLUSION, 4);
            encodeBoundBuffer(s);
        };
        // The queries of the call that lie in the pool are copied to the
        // start of a buffer that holds all four.
        p.push_back({"query-copy-results-in-the-pool", {}, poolAndBuffer, encodeCopyQueryResults,
            rangeCalls(4)});
        const std::vector<CopyOfResults> insideTheBuffer = {{0, 8, 4}, {boundBufferSize - 32, 8, 4},
            {boundBufferSize - 8, 8, 1}, {0, 1000, 4}};
        p.push_back({"query-copy-results-in-the-buffer", {}, poolAndBuffer,
            [insideTheBuffer](Stream& s, const Call& call) {
                encodeCopyQueryResultsTo(s, insideTheBuffer[call.first]);
            },
            {{0, 0}, {1, 0}, {2, 0}, {3, 0}}});
        // Three of the rows below are refused before the size of the buffer is
        // asked, for an offset or a stride that breaks the alignment of the
        // results; the one that wraps to the start has a pool that holds its
        // five queries, so that it reaches the size of the buffer.
        // From the end, seven bytes short of one result, a stride that puts the
        // second result a page and far on, and sums that wrap to a small one.
        // Each is a row of its own, for a command buffer that has one copy
        // refused fails whatever else it holds: the cases that lie in the 64 KiB
        // memory behind the 4 KiB buffer are refused by the size of the buffer
        // alone, and the ones that wrap are refused by the check of the sum alone.
        const std::vector<std::pair<const char*, CopyOfResults>> pastTheBuffer = {
            {"at-the-end", {boundBufferSize, 8, 1}},
            {"one-result-seven-bytes-short", {boundBufferSize - 7, 8, 1}},
            {"stride-of-the-buffer", {0, boundBufferSize, 2}},
            {"stride-far-on", {0, 0x10000000000ull, 2}},
            {"stride-that-wraps-to-eight-bytes", {0, 0x8000000000000000ull, 3}},
            {"stride-at-the-top", {0, ~0ull, 2}},
            {"offset-at-the-top-less-seven", {~0ull - 7, 8, 1}},
            {"offset-at-the-top", {~0ull, 8, 1}},
            {"stride-that-wraps-to-the-start", {0, 0x4000000000000000ull, 5}}};
        const auto poolOfFiveAndBuffer = [](Stream& s) {
            encodeQueryPoolOf(s, VK_QUERY_TYPE_OCCLUSION, 5);
            encodeBoundBuffer(s);
        };
        for (const auto& [tag, copy] : pastTheBuffer) {
            p.push_back({.name = strings()
                             .emplace_back(std::string("query-copy-results-past-the-buffer-") + tag)
                             .c_str(),
                .objects = copy.count > 4 ? poolOfFiveAndBuffer : poolAndBuffer,
                .command = [copy = copy](
                               Stream& s, const Call&) { encodeCopyQueryResultsTo(s, copy); },
                .calls = {{0, 0}},
                .end = VK_ERROR_VALIDATION_FAILED_EXT});
        }

        // A copy to an unbound buffer, which has no memory to write.
        p.push_back({"query-copy-results-unbound-buffer", {},
            [](Stream& s) {
                encodeQueryPoolOf(s, VK_QUERY_TYPE_OCCLUSION, 4);
                encodeUnboundBuffer(s);
            },
            [](Stream& s, const Call&) { encodeCopyQueryResultsTo(s, {0, 8, 1}); }, {{0, 0}},
            VK_ERROR_VALIDATION_FAILED_EXT});
        // The copy that names its destination by address: one no memory holds
        // fails the command buffer (the driver without the check records it with
        // that address), and one the host gave the bound buffer does not.
        // The results are 64 bits wide, so the addresses are multiples of 8.
        p.push_back({"query-copy-results-address-outside-memory", addressed,
            [](Stream& s) { encodeQueryPoolOf(s, VK_QUERY_TYPE_OCCLUSION, 4); },
            [](Stream& s, const Call& call) {
                encodeCopyQueryResultsToAddress(s, wideOf(call), 8, 4);
            },
            {{0, 0}, {0, 0x10000}, {0x80000000, 0}, {0xffffffff, 0xfffffff8}},
            VK_ERROR_VALIDATION_FAILED_EXT});
        p.push_back({.name = "query-copy-results-address-in-the-memory",
            .device = addressed,
            .objects = poolAndBuffer,
            .script = [](Session& session) {
                const std::uint64_t base = askBufferAddress(session);
                for (const std::uint64_t offset :
                    {std::uint64_t{0}, boundBufferSize - 32, std::uint64_t{64 * 1024 - 32}}) {
                    Stream s;
                    encodeCopyQueryResultsToAddress(s, base + offset, 8, 4);
                    require(session.send(s), "the context was lost on a copy by address");
                }
            }});

        // The render pass of a subpass that has no attachment: the sample
        // locations of an attachment it does not have, a next subpass past its
        // only one, and the next and the end of one that was not begun.
        p.push_back(
            {"render-pass-sample-locations", deviceWith({VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME}),
                encodeEmptyRenderPass, encodeBeginRenderPassSampleLocations,
                {{0, 0}, {0, 1}, {7, 1}, {8, 1}, {farIndex, 1}, {topIndex, 1}, {0, 0}}});
        p.push_back({"render-pass-next-subpass", {}, encodeEmptyRenderPass, encodeNextSubpasses,
            {{0, 0}, {0, 1}, {0, 8}, {0, 0}}});
        p.push_back({"render-pass-subpasses-outside-a-render-pass", {}, {},
            encodeSubpassesOutsideRenderPass, {{0, 0}, {0, 0}}});

        // A buffer that is the null handle, which no command allows. The driver
        // leaves the command out and fails the command buffer.
        const auto nullBuffer = [&p](const char* name, std::function<void(Stream&)> command) {
            p.push_back({name, {}, {}, [command](Stream& s, const Call&) { command(s); },
                {{0, 0}, {0, 0}}, VK_ERROR_VALIDATION_FAILED_EXT});
        };
        nullBuffer("null-buffer-draw-indirect",
            [](Stream& s) { encodeNullDrawIndirect(s, cmdDrawIndirect); });
        nullBuffer("null-buffer-draw-indexed-indirect",
            [](Stream& s) { encodeNullDrawIndirect(s, cmdDrawIndexedIndirect); });
        nullBuffer("null-buffers-draw-indirect-count", encodeNullDrawIndirectCount);
        nullBuffer("null-buffer-dispatch-indirect", encodeNullDispatchIndirect);
        nullBuffer("null-buffer-fill", encodeNullFillBuffer);
        nullBuffer("null-buffer-update", encodeNullUpdateBuffer);
        nullBuffer("null-buffers-copy", encodeNullCopyBuffer);
        p.push_back({"null-buffer-copy-query-results", {},
            [](Stream& s) { encodeQueryPoolOf(s, VK_QUERY_TYPE_OCCLUSION, 4); },
            [](Stream& s, const Call&) {
                s.command(cmdCopyQueryPoolResults);
                s.u64(cmdBufId);
                s.u64(queryPoolId);
                s.u32(0);
                s.u32(1);
                s.u64(0);
                s.u64(0);
                s.u64(8);
                s.u32(VK_QUERY_RESULT_64_BIT);
            },
            {{0, 0}, {0, 0}}, VK_ERROR_VALIDATION_FAILED_EXT});
        p.push_back({"push-constants", {}, encodeEmptyPipelineLayout, encodePushConstants,
            {{0, 16}, {248, 16}, {256, 4}, {farIndex, 16}, {topIndex, 16}, {0, 1 << 20}, {0, 16}}});
        return p;
    }();
    return all;
}

// The instance and the device a row, and the second context of a row, bring up.
void encodeDevice(Stream& s, const DeviceExtras& device) {
    encodeInstanceAndDevice(s, VK_API_VERSION_1_3, instanceId, physDevId, deviceId, device);
}

// The id of the context a row checks after its calls; the row's own is 1.
constexpr std::uint32_t freshContextId = 2;

// A context of its own, on a device of its own, is served as before: what the
// first context sent reached nothing it shares.
void checkAnotherContext(const char* name, const DeviceExtras& device) {
    Session fresh(
        freshContextId, [device](Stream& s) { encodeDevice(s, device); }, replyResourceId + 1);
    Stream buffer;
    encodeUnboundBuffer(buffer, true);
    const std::string lost =
        std::string(name) + ": a second context was not served after the calls";
    requireAnswered(fresh.ask(buffer), createBuffer, VK_SUCCESS, lost.c_str());
}

// The rows whose calls lie past a limit of the device, and the line the
// renderer logs when its input check refuses the call by the valid-usage
// statement it breaks. A row names its refusal here and not in its plan, so
// that the plans stay what they were when the driver alone clipped the call.
struct Refusal {
    const char* row;
    const char* line;
};

const std::vector<Refusal>& refusals() {
    static const std::vector<Refusal> all = {
        {"viewport", "vkCmdSetViewport refused: VUID-vkCmdSetViewport-firstViewport-01223"},
        {"viewport-with-count",
            "vkCmdSetViewportWithCount refused: VUID-vkCmdSetViewportWithCount-viewportCount-03394"},
        {"scissor", "vkCmdSetScissor refused: VUID-vkCmdSetScissor-firstScissor-00592"},
        {"scissor-with-count",
            "vkCmdSetScissorWithCount refused: VUID-vkCmdSetScissorWithCount-scissorCount-03397"},
        {"vertex-input-binding",
            "vkCmdSetVertexInputEXT refused: VUID-VkVertexInputBindingDescription2EXT-binding-04796"},
        {"vertex-input-location",
            "vkCmdSetVertexInputEXT refused: "
            "VUID-VkVertexInputAttributeDescription2EXT-location-06228"},
        {"bind-vertex-buffers",
            "vkCmdBindVertexBuffers refused: VUID-vkCmdBindVertexBuffers-firstBinding-00625"},
        {"bind-vertex-buffers-with-strides",
            "vkCmdBindVertexBuffers3KHR refused: "
            "VUID-vkCmdBindVertexBuffers3KHR-firstBinding-13071"},
        {"begin-rendering-colour-attachments",
            "vkCmdBeginRendering refused: VUID-VkRenderingInfo-colorAttachmentCount-06106"},
        {"clear-attachments-colour-attachment",
            "vkCmdClearAttachments refused: VUID-vkCmdClearAttachments-aspectMask-07271"},
        {"rendering-attachment-locations",
            "vkCmdSetRenderingAttachmentLocations refused: "
            "VUID-VkRenderingAttachmentLocationInfo-colorAttachmentCount-09514"},
        {"rendering-input-attachment-indices",
            "vkCmdSetRenderingInputAttachmentIndices refused: "
            "VUID-VkRenderingInputAttachmentIndexInfo-colorAttachmentCount-09525"},
        {"bind-descriptor-sets",
            "vkCmdBindDescriptorSets refused: VUID-vkCmdBindDescriptorSets-firstSet-00360"},
        {"push-descriptor-set",
            "vkCmdPushDescriptorSet refused: VUID-vkCmdPushDescriptorSet-set-00364"},
        {"bind-descriptor-sets-dynamic-offsets",
            "vkCmdBindDescriptorSets refused: VUID-vkCmdBindDescriptorSets-dynamicOffsetCount-00359"},
        {"bind-descriptor-sets-of-another-layout",
            "vkCmdBindDescriptorSets refused: VUID-vkCmdBindDescriptorSets-pDescriptorSets-00358"},
        {"push-descriptor-set-write-binding",
            "vkCmdPushDescriptorSet refused: VUID-VkWriteDescriptorSet-dstBinding-00316"},
        {"update-descriptor-sets-write-binding",
            "vkUpdateDescriptorSets refused: VUID-VkWriteDescriptorSet-dstBinding-00316"},
        {"push-descriptor-set-write-element",
            "vkCmdPushDescriptorSet refused: VUID-VkWriteDescriptorSet-dstArrayElement-00321"},
        {"push-descriptor-set-write-to-an-empty-set-number",
            "vkCmdPushDescriptorSet refused: VUID-vkCmdPushDescriptorSet-set-00365"},
        {"push-descriptor-set-write-image-past-immutable-samplers",
            "vkCmdPushDescriptorSet refused: VUID-VkWriteDescriptorSet-dstArrayElement-00321"},
        {"push-descriptor-set-write-sampler-past-immutable-samplers",
            "vkCmdPushDescriptorSet refused: VUID-VkWriteDescriptorSet-descriptorType-00319"},
        {"update-descriptor-sets-write-image-past-immutable-samplers",
            "vkUpdateDescriptorSets refused: VUID-VkWriteDescriptorSet-dstArrayElement-00321"},
        {"push-descriptor-set-write-sampler-handle-null",
            "vkCmdPushDescriptorSet refused: VUID-VkWriteDescriptorSet-descriptorType-00319"},
        {"push-descriptor-set-write-without-image-infos",
            "vkCmdPushDescriptorSet refused: VUID-vkCmdPushDescriptorSet-pDescriptorWrites-06494"},
        {"update-descriptor-sets-write-without-image-infos",
            "vkUpdateDescriptorSets refused: VUID-vkUpdateDescriptorSets-pDescriptorWrites-06493"},
        {"update-descriptor-sets-write-two-elements-without-image-infos",
            "vkUpdateDescriptorSets refused: VUID-vkUpdateDescriptorSets-pDescriptorWrites-06493"},
        {"push-descriptor-set-write-without-buffer-infos",
            "vkCmdPushDescriptorSet refused: VUID-VkWriteDescriptorSet-descriptorType-00324"},
        {"clear-attachments-layers",
            "vkCmdClearAttachments refused: VUID-vkCmdClearAttachments-pRects-06937"},
        {"render-pass-sample-locations",
            "vkCmdBeginRenderPass2 refused: "
            "VUID-VkAttachmentSampleLocationsEXT-attachmentIndex-01531"},
        {"push-constants", "vkCmdPushConstants refused: VUID-vkCmdPushConstants-size-00371"},
        {"query-begin-end", "vkCmdBeginQuery refused: VUID-vkCmdBeginQuery-query-00802"},
        {"query-reset-records",
            "vkCmdResetQueryPool refused: VUID-vkCmdResetQueryPool-firstQuery-09437"},
        {"query-write-timestamp",
            "vkCmdWriteTimestamp2 refused: VUID-vkCmdWriteTimestamp2-query-04903"},
        {"query-reset-by-the-host",
            "vkResetQueryPool refused: VUID-vkResetQueryPool-firstQuery-09437"},
        {"query-reset-by-the-host-timestamps",
            "vkResetQueryPool refused: VUID-vkResetQueryPool-firstQuery-09437"},
        {"query-results-past-the-pool",
            "vkGetQueryPoolResults refused: VUID-vkGetQueryPoolResults-firstQuery-09437"},
        {"query-results-stride-past-the-data",
            "vkGetQueryPoolResults refused: VUID-vkGetQueryPoolResults-dataSize-00817"},
        {"query-copy-results-in-the-pool",
            "vkCmdCopyQueryPoolResults refused: VUID-vkCmdCopyQueryPoolResults-firstQuery-09437"},
        {"query-copy-results-past-the-buffer-one-result-seven-bytes-short",
            "vkCmdCopyQueryPoolResults refused: VUID-vkCmdCopyQueryPoolResults-flags-00823"},
        {"query-copy-results-past-the-buffer-stride-at-the-top",
            "vkCmdCopyQueryPoolResults refused: VUID-vkCmdCopyQueryPoolResults-queryCount-12255"},
        {"query-copy-results-past-the-buffer-offset-at-the-top",
            "vkCmdCopyQueryPoolResults refused: VUID-vkCmdCopyQueryPoolResults-flags-00823"},
        {"transform-feedback-query-stream",
            "vkCmdBeginQueryIndexedEXT refused: VUID-vkCmdBeginQueryIndexedEXT-queryType-02339"},
        {"render-pass-next-subpass",
            "vkCmdNextSubpass refused: VUID-vkCmdNextSubpass-None-00909"},
        {"render-pass-subpasses-outside-a-render-pass",
            "vkCmdNextSubpass refused: VUID-vkCmdNextSubpass-renderpass"},
    };
    return all;
}

// The refusal a row may take for one of its calls, or null for a row whose
// calls the host serves throughout.
const char* refusalOf(const char* row) {
    for (const Refusal& refusal : refusals())
        if (std::strcmp(refusal.row, row) == 0)
            return refusal.line;
    return nullptr;
}

// A call the renderer did not serve was refused by the row's valid-usage
// statement and by that alone: its line is in the log once, and the context of
// another guest is served after it.
void requireRefused(const char* name, const char* line, const DeviceExtras& device) {
    const std::string row = std::string(name) + ": ";
    if (!rendererSaidWithin(line))
        std::fprintf(stderr, "  expected: %s\n", line);
    require(rendererSaid(line), row + "the call was not refused by the valid-usage statement");
    require(refusalsLogged() == 1, row + "the renderer did not log the refusal once");
    checkAnotherContext(name, device);
    std::fprintf(stderr, "  refused by the input check, another context served\n");
}

// A row: the plan's device, a recording command buffer, the objects, the calls,
// and a command buffer that ends. A call that lies past a limit of the device
// is refused by the renderer's input check, which ends the context (refusals()
// above): the row of such calls ends there, after the check that another
// context is served. The calls that are served go on as before.
Row rowOf(const Plan& plan) {
    const DeviceExtras device = plan.device;
    Row row{plan.name,
        [plan, device](Session& session) {
            recordCommandBuffer(session);
            if (plan.objects) {
                Stream objects;
                plan.objects(objects);
                const bool served = session.send(objects);
                if (plan.endsContext) {
                    require(!served, std::string(plan.name) + ": the bind was not refused");
                    checkAnotherContext(plan.name, device);
                    return;
                }
                require(served, std::string(plan.name) + ": an object of the row was refused");
            }
            if (plan.script)
                plan.script(session);
            for (const Call& call : plan.calls) {
                Stream stream;
                plan.command(stream, call);
                const std::string where = std::string(plan.name) +
                    ": the context was lost on a call of first " + std::to_string(call.first) +
                    " and count " + std::to_string(call.count);
                if (plan.answers) {
                    const Answer answer = session.ask(stream);
                    if (!answer.submitted) {
                        const char* const line = refusalOf(plan.name);
                        require(line != nullptr, where);
                        requireRefused(plan.name, line, device);
                        return;
                    }
                    requireAnswered(answer, plan.answers->command, plan.answers->result,
                        (where + ", or the command did not answer as the row expects").c_str());
                } else if (!session.send(stream)) {
                    const char* const line = refusalOf(plan.name);
                    require(line != nullptr, where);
                    requireRefused(plan.name, line, device);
                    return;
                }
            }
            Stream end;
            end.command(endCommandBuffer, true);
            end.u64(cmdBufId);
            requireAnswered(session.ask(end), endCommandBuffer, plan.end,
                "the command buffer did not end as the row expects after the calls");

            // The command buffer is freed, which walks the state that the
            // calls filled: a pointer the unfixed driver overwrote with a
            // guest's value ends the process here.
            Stream release;
            release.command(freeCommandBuffers);
            release.u64(deviceId);
            release.u64(poolId);
            release.u32(1);
            release.arraySize(1);
            release.u64(cmdBufId);
            require(session.send(release),
                std::string(plan.name) + ": the command buffer could not be freed");

            checkAnotherContext(plan.name, device);
        },
        false, [device](Stream& s) { encodeDevice(s, device); }};
    row.budgetSeconds = plan.budgetSeconds;
    return row;
}

const std::vector<Row>& rows() {
    static const std::vector<Row> all = [] {
        std::vector<Row> table;
        for (const Plan& plan : plans())
            table.push_back(rowOf(plan));
        return table;
    }();
    return all;
}

void bringUp(Stream& s) {
    encodeInstanceAndDevice(s, VK_API_VERSION_1_3, instanceId, physDevId, deviceId);
}

} // namespace

int main(int argc, char** argv) {
    const row_runner::Suite suite{rows(), bringUp, "guest index bound"};
    return row_runner::main(argc, argv, suite);
}
