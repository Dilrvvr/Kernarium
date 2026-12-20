// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// The objects the Venus validation tests make before they send a command of
// their own: the ids a guest assigns, a buffer and its memory, and a command
// pool with a command buffer that is recording. The rows
// (venus_guest_validation_tests.cpp) and the paired measurement
// (venus_validation_bench.cpp) share them.

#include "venus_row_runner.hpp"

#include <cstdint>
#include <cstring>
#include <functional>

namespace uml::gpu::testing::venus {

// The object ids the guest assigns.
enum Id : std::uint64_t {
    instanceId = 1, physDevId = 2, deviceId = 3,
    imageId = 10, memoryId = 11, viewId = 12, conversionId = 13, accelerationStructureId = 14,
    bufferId = 20, bufferMemoryId = 21, bufferViewId = 22,
    poolId = 40, commandBufferId = 41, secondaryCommandBufferId = 42,
    otherSecondaryCommandBufferId = 43, otherCommandBufferId = 44,
    setLayoutId = 50, layoutId = 51, descriptorPoolId = 52,
    emptySetLayoutId = 53, pushSetLayoutId = 54, dynamicSetLayoutId = 55, narrowLayoutId = 56,
    updateLayoutId = 57, secondPushSetLayoutId = 58, secondDynamicSetLayoutId = 59,
    inlineSetLayoutId = 62, secondDescriptorPoolId = 63,
    renderPassId = 60, framebufferId = 61,
    libraryId = 70,
    queryPoolId = 80, timestampPoolId = 81, otherQueryPoolId = 82,
    probePoolId = 99, validId = 100, invalidId = 101, validSetId = 110, invalidSetId = 111,
    dynamicSetId = 112, updateSetId = 120, copySetId = 121, inlineSetId = 122,
    pipelineCacheId = 130,
};
constexpr std::uint32_t extent = 16;
constexpr std::uint64_t memorySize = 64 * 1024;

// ---------------------------------------------------------------- objects

inline void encodeBuffer(Stream& s, std::uint64_t id, VkBufferUsageFlags usage, bool reply = false)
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

inline void encodeMemory(Stream& s, std::uint64_t id, std::uint32_t type,
    std::uint64_t size = memorySize)
{
    s.command(allocateMemory);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO); s.u64(0);
    s.u64(size); s.u32(type);
    s.ptr(false);
    s.ptr(true); s.u64(id);
}

// The lowest memory type an object may be bound to, from the memory type bits
// of its requirements.
inline std::uint32_t memoryTypeOf(Session& session, Cmd requirements, std::uint64_t object)
{
    Stream s;
    s.command(requirements, true);
    s.u64(deviceId); s.u64(object); s.ptr(true);
    // The pointer to the requirements is the reply's, so the command names it
    // as a pointer and nothing else.
    const Answer answer = session.ask(s);
    uml::testing::require(answer.submitted && answer.command == static_cast<std::int32_t>(requirements),
        "the memory type bits were not answered");
    std::uint32_t bits = 0;
    std::memcpy(&bits, session.replyData() + 28, sizeof(bits));
    uml::testing::require(bits != 0, "an object has no memory type");
    return static_cast<std::uint32_t>(__builtin_ctz(bits));
}

// The bytes an object needs, from the size of its requirements.
inline std::uint64_t memorySizeOf(Session& session, Cmd requirements, std::uint64_t object)
{
    Stream s;
    s.command(requirements, true);
    s.u64(deviceId); s.u64(object); s.ptr(true);
    const Answer answer = session.ask(s);
    uml::testing::require(answer.submitted && answer.command == static_cast<std::int32_t>(requirements),
        "the memory size was not answered");
    std::uint64_t size = 0;
    std::memcpy(&size, session.replyData() + 12, sizeof(size));
    return size;
}

inline void send(Session& session, const std::function<void(Stream&)>& encode)
{
    Stream s;
    encode(s);
    uml::testing::require(session.send(s), "a fixture object was refused");
}

inline void encodePool(Stream& s)
{
    s.command(createCommandPool);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO); s.u64(0);
    s.u32(0); s.u32(0);
    s.ptr(false);
    s.ptr(true); s.u64(poolId);
}

// A command buffer of the pool, not yet recording.
inline void encodeAllocateCommandBuffer(Stream& s, std::uint64_t id, VkCommandBufferLevel level)
{
    s.command(allocateCommandBuffers);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO); s.u64(0);
    s.u64(poolId); s.u32(level); s.u32(1);
    s.arraySize(1); s.u64(id);
}

// A primary command buffer of the pool, in the recording state.
inline void encodeRecordingCommandBuffer(Stream& s)
{
    encodeAllocateCommandBuffer(s, commandBufferId, VK_COMMAND_BUFFER_LEVEL_PRIMARY);

    s.command(beginCommandBuffer);
    s.u64(commandBufferId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO); s.u64(0);
    s.u32(0); s.ptr(false);
}

} // namespace uml::gpu::testing::venus
