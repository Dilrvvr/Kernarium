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
//  - the descriptor sets bound, the set of a push descriptor update, and the
//    range of the push constants.
//
// A call lies inside the array it indexes, starts inside it and ends outside,
// starts at its end, starts far past it, starts so near the top of 32 bits that
// the sum of first and count wraps, or holds more elements than any array of
// the driver. The driver uses what lies inside the array and ignores the
// rest, so the command buffer ends, and the renderer and the host live on. The
// faults of the unfixed driver lie past the end of a heap block, at an
// unmapped address or beyond the stack, so each row runs in a child process
// under Guard Malloc, as venus_row_runner.hpp describes. What a call that lies
// inside the arrays does is the business of the tests that draw with it.
//
// The test drives the real vkr renderer in-process against the real host
// Vulkan driver, with hand-encoded Venus command streams.

#include "require.hpp"
#include "venus_row_runner.hpp"

#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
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
    queryPoolId = 80,
};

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

// A row: the device it needs, the objects it makes once the command buffer is
// recording, and the calls it makes.
struct Plan {
    const char* name;
    DeviceExtras device;
    std::function<void(Stream&)> objects;
    std::function<void(Stream&, const Call&)> command;
    std::vector<Call> calls;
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

// ---------------------------------------------------------------- one command

void words(Stream& s, std::uint64_t count, std::uint32_t word) {
    for (std::uint64_t i = 0; i < count; ++i)
        s.u32(word);
}

// `count` VkBindTransformFeedbackBuffer2InfoEXT, each a range at an address no
// memory holds, which the driver only records.
void encodeAddressRanges(Stream& s, std::uint32_t count) {
    s.arraySize(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        s.u32(VK_STRUCTURE_TYPE_BIND_TRANSFORM_FEEDBACK_BUFFER_2_INFO_EXT);
        s.u64(0);
        s.u64(0x10000ull * (i + 1));
        s.u64(0x1000);
        s.u32(0);
    }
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

void encodeBindVertexBuffers3(Stream& s, const Call& call) {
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
        s.u64(0x1000);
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

// vkCmdBeginRendering of `count` colour attachments that have no image view.
void encodeBeginRendering(Stream& s, std::uint32_t count) {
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
        s.u64(0);
        s.u32(VK_IMAGE_LAYOUT_UNDEFINED);           // imageView, imageLayout
        s.u32(VK_RESOLVE_MODE_NONE);
        s.u64(0);
        s.u32(VK_IMAGE_LAYOUT_UNDEFINED);
        s.u32(VK_ATTACHMENT_LOAD_OP_DONT_CARE);
        s.u32(VK_ATTACHMENT_STORE_OP_DONT_CARE);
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
        // A draw whose counter buffer is the null handle, which the
        // specification does not allow; the instance count of zero draws
        // nothing.
        p.push_back({"transform-feedback-draw-by-null-counter-buffer", feedback, {},
            [](Stream& s, const Call&) {
                s.command(cmdDrawIndirectByteCountEXT);
                s.u64(cmdBufId);
                s.u32(0);
                s.u32(0);                   // no instance, the first
                s.u64(0);
                s.u64(0);                   // counter buffer, offset
                s.u32(0);
                s.u32(16);
            },
            {{0, 0}}});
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
        p.push_back({"bind-vertex-buffers-with-strides", addressCommandsWith({}), {},
            encodeBindVertexBuffers3, rangeCalls(32)});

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
        p.push_back({"push-constants", {}, encodeEmptyPipelineLayout, encodePushConstants,
            {{0, 16}, {248, 16}, {256, 4}, {farIndex, 16}, {topIndex, 16}, {0, 1 << 20}, {0, 16}}});
        return p;
    }();
    return all;
}

// A row: the plan's device, a recording command buffer, the objects, the calls,
// and a command buffer that ends.
Row rowOf(const Plan& plan) {
    const DeviceExtras device = plan.device;
    return {plan.name,
        [plan](Session& session) {
            recordCommandBuffer(session);
            if (plan.objects) {
                Stream objects;
                plan.objects(objects);
                require(session.send(objects),
                    std::string(plan.name) + ": an object of the row was refused");
            }
            for (const Call& call : plan.calls) {
                Stream stream;
                plan.command(stream, call);
                require(session.send(stream),
                    std::string(plan.name) + ": the context was lost on a call of first " +
                        std::to_string(call.first) + " and count " + std::to_string(call.count));
            }
            Stream end;
            end.command(endCommandBuffer, true);
            end.u64(cmdBufId);
            requireAnswered(session.ask(end), endCommandBuffer, VK_SUCCESS,
                "the command buffer did not end after the calls");
        },
        false,
        [device](Stream& s) {
            encodeInstanceAndDevice(s, VK_API_VERSION_1_3, instanceId, physDevId, deviceId, device);
        }};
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
