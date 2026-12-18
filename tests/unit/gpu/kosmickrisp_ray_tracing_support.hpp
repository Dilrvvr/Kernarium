// SPDX-License-Identifier: GPL-2.0-or-later

// What the ray tracing regressions of the host Vulkan driver share: a device
// with the ray tracing extensions, buffers with addresses, one-shot command
// submission, and the building of acceleration structures.

#pragma once

#include "vulkan_draw_test.hpp"
#include "require.hpp"

#include <vulkan/vulkan_core.h>
#include <vulkan/vulkan_metal.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace uml::gpu::test::rt {

using uml::gpu::test::check;
using uml::gpu::test::instance_function;
using uml::gpu::test::structure;
using uml::testing::require;

constexpr int kSkip = 77;
constexpr uint64_t kScratchAlignment = 256;
constexpr uint32_t kMaxInstanceCount = (1u << 24) - 1u;

#define DEVICE_FUNCTIONS(X) \
    X(AllocateMemory) \
    X(FreeMemory) \
    X(MapMemory) \
    X(UnmapMemory) \
    X(CreateBuffer) \
    X(DestroyBuffer) \
    X(GetBufferMemoryRequirements) \
    X(BindBufferMemory) \
    X(GetBufferDeviceAddress) \
    X(CreateCommandPool) \
    X(DestroyCommandPool) \
    X(AllocateCommandBuffers) \
    X(FreeCommandBuffers) \
    X(BeginCommandBuffer) \
    X(EndCommandBuffer) \
    X(QueueSubmit) \
    X(CreateFence) \
    X(DestroyFence) \
    X(GetFenceStatus) \
    X(WaitForFences) \
    X(CreateImage) \
    X(DestroyImage) \
    X(GetImageMemoryRequirements) \
    X(QueueWaitIdle) \
    X(DeviceWaitIdle) \
    X(GetDeviceQueue) \
    X(CmdPipelineBarrier2) \
    X(CmdCopyBuffer) \
    X(CreateQueryPool) \
    X(DestroyQueryPool) \
    X(CmdResetQueryPool) \
    X(GetQueryPoolResults) \
    X(DestroyDevice) \
    X(CreateAccelerationStructureKHR) \
    X(DestroyAccelerationStructureKHR) \
    X(GetAccelerationStructureBuildSizesKHR) \
    X(GetAccelerationStructureDeviceAddressKHR) \
    X(CmdBuildAccelerationStructuresKHR) \
    X(CmdCopyAccelerationStructureKHR) \
    X(CmdCopyAccelerationStructureToMemoryKHR) \
    X(CmdCopyMemoryToAccelerationStructureKHR) \
    X(CmdWriteAccelerationStructuresPropertiesKHR) \
    X(GetDeviceAccelerationStructureCompatibilityKHR) \
    X(GetMemoryMetalHandleEXT) \
    X(CreateShaderModule) \
    X(DestroyShaderModule) \
    X(CreateDescriptorSetLayout) \
    X(DestroyDescriptorSetLayout) \
    X(CreatePipelineLayout) \
    X(DestroyPipelineLayout) \
    X(CreateComputePipelines) \
    X(DestroyPipeline) \
    X(CreateDescriptorPool) \
    X(DestroyDescriptorPool) \
    X(AllocateDescriptorSets) \
    X(UpdateDescriptorSets) \
    X(CreateDescriptorUpdateTemplate) \
    X(DestroyDescriptorUpdateTemplate) \
    X(UpdateDescriptorSetWithTemplate) \
    X(CmdPushDescriptorSetKHR) \
    X(CmdPushDescriptorSetWithTemplateKHR) \
    X(CmdBindPipeline) \
    X(CmdBindDescriptorSets) \
    X(CmdPushConstants) \
    X(CmdDispatch) \
    X(CreateGraphicsPipelines) \
    X(CmdBeginRendering) \
    X(CmdEndRendering) \
    X(CmdDraw) \
    X(CreateSemaphore) \
    X(DestroySemaphore) \
    X(SignalSemaphore) \
    X(GetSemaphoreCounterValue) \
    X(WaitSemaphores)

struct Device {
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkQueue queue{};
    uint32_t family{};
    VkCommandPool pool{};
    VkPhysicalDeviceMemoryProperties memory{};
    VkPhysicalDeviceAccelerationStructurePropertiesKHR as_properties{};
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as_features{};
    bool address_commands = false;
    bool ray_query = false;
    PFN_vkGetDeviceProcAddr get_device_proc_addr{};
#define MEMBER(name) PFN_vk##name name{};
    DEVICE_FUNCTIONS(MEMBER)
#undef MEMBER
    PFN_vkCreateAccelerationStructure2KHR CreateAccelerationStructure2KHR{};
};

// What a device is asked for beyond the ray tracing extensions.
struct DeviceExtras {
    // VK_EXT_mutable_descriptor_type, which layouts of mutable bindings need.
    bool mutable_descriptors = false;
    // Timeline semaphores, which a submission can wait on until the host
    // signals them.
    bool timeline_semaphores = false;
    // Dynamic rendering and the stores a vertex and a fragment shader make.
    bool graphics = false;
    // Descriptors that name nothing (VK_EXT_robustness2).
    bool null_descriptors = false;
    // Structures in descriptors that are written after the set is bound.
    bool update_after_bind = false;
    // VK_KHR_device_address_commands on a device that has no ray tracing,
    // whose vkCreateAccelerationStructure2KHR the Vulkan runtime still hands
    // out. Ignored with ray tracing, which enables it when it is offered.
    bool address_commands = false;
};

struct Buffer {
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    VkDeviceAddress address{};
    VkDeviceSize size{};
    uint8_t* mapped{};
};

enum class Placement { Device, Host };

inline uint64_t align_up(uint64_t value, uint64_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

inline std::vector<VkExtensionProperties> device_extensions(const Device& d) {
    auto enumerate = instance_function<PFN_vkEnumerateDeviceExtensionProperties>(
        d.instance, "vkEnumerateDeviceExtensionProperties");
    uint32_t count = 0;
    check(enumerate(d.physical, nullptr, &count, nullptr), "extension count");
    std::vector<VkExtensionProperties> list(count);
    check(enumerate(d.physical, nullptr, &count, list.data()), "extensions");
    return list;
}

inline bool has_extension(const std::vector<VkExtensionProperties>& list, const char* name) {
    return std::any_of(list.begin(), list.end(),
        [&](const VkExtensionProperties& p) { return std::strcmp(p.extensionName, name) == 0; });
}

// Instance, physical device and memory properties; no logical device yet.
inline Device open_instance() {
    Device d;
    auto application = structure<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
    application.pApplicationName = "acceleration structure regression";
    application.apiVersion = VK_API_VERSION_1_3;
    auto info = structure<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
    info.pApplicationInfo = &application;
    check(instance_function<PFN_vkCreateInstance>(nullptr, "vkCreateInstance")(
              &info, nullptr, &d.instance),
        "vkCreateInstance");
    auto enumerate =
        instance_function<PFN_vkEnumeratePhysicalDevices>(d.instance, "vkEnumeratePhysicalDevices");
    uint32_t count = 1;
    const VkResult result = enumerate(d.instance, &count, &d.physical);
    require(result == VK_SUCCESS || result == VK_INCOMPLETE, "no Vulkan physical device");
    require(count == 1, "no Vulkan physical device");
    instance_function<PFN_vkGetPhysicalDeviceMemoryProperties>(
        d.instance, "vkGetPhysicalDeviceMemoryProperties")(d.physical, &d.memory);
    return d;
}

inline void open_device(
    Device& d, bool ray_tracing, bool ray_query = false, const DeviceExtras& extras = {}) {
    auto properties = instance_function<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        d.instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    uint32_t family_count = 0;
    properties(d.physical, &family_count, nullptr);
    std::vector<VkQueueFamilyProperties> families(family_count);
    properties(d.physical, &family_count, families.data());
    for (; d.family < family_count; ++d.family) {
        if (families[d.family].queueFlags & VK_QUEUE_COMPUTE_BIT)
            break;
    }
    require(d.family < family_count, "no compute queue");

    const auto available = device_extensions(d);
    std::vector<const char*> extensions;
    if (ray_tracing) {
        extensions = {VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
            VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
            VK_EXT_EXTERNAL_MEMORY_METAL_EXTENSION_NAME};
        d.address_commands =
            has_extension(available, VK_KHR_DEVICE_ADDRESS_COMMANDS_EXTENSION_NAME);
        if (d.address_commands)
            extensions.push_back(VK_KHR_DEVICE_ADDRESS_COMMANDS_EXTENSION_NAME);
        d.ray_query = ray_query;
        if (ray_query)
            extensions.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);
    }

    if (!ray_tracing && extras.address_commands) {
        d.address_commands =
            has_extension(available, VK_KHR_DEVICE_ADDRESS_COMMANDS_EXTENSION_NAME);
        if (d.address_commands)
            extensions.push_back(VK_KHR_DEVICE_ADDRESS_COMMANDS_EXTENSION_NAME);
    }
    if (extras.mutable_descriptors)
        extensions.push_back(VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME);
    if (extras.null_descriptors)
        extensions.push_back(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);

    auto vulkan12 = structure<VkPhysicalDeviceVulkan12Features>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    vulkan12.bufferDeviceAddress = VK_TRUE;
    vulkan12.timelineSemaphore = extras.timeline_semaphores ? VK_TRUE : VK_FALSE;
    auto vulkan13 = structure<VkPhysicalDeviceVulkan13Features>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
    vulkan13.synchronization2 = VK_TRUE;
    vulkan13.dynamicRendering = extras.graphics ? VK_TRUE : VK_FALSE;
    vulkan12.pNext = &vulkan13;
    auto mutable_features = structure<VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT);
    mutable_features.mutableDescriptorType = VK_TRUE;
    if (extras.mutable_descriptors)
        vulkan13.pNext = &mutable_features;
    auto as_features = structure<VkPhysicalDeviceAccelerationStructureFeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR);
    as_features.accelerationStructure = VK_TRUE;
    as_features.descriptorBindingAccelerationStructureUpdateAfterBind =
        extras.update_after_bind ? VK_TRUE : VK_FALSE;
    if (extras.update_after_bind)
        vulkan12.descriptorIndexing = VK_TRUE;
    auto robustness = structure<VkPhysicalDeviceRobustness2FeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT);
    robustness.nullDescriptor = VK_TRUE;
    if (ray_tracing) {
        as_features.pNext = nullptr;
        if (extras.mutable_descriptors)
            mutable_features.pNext = &as_features;
        else
            vulkan13.pNext = &as_features;
    }
    auto address_commands = structure<VkPhysicalDeviceDeviceAddressCommandsFeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_ADDRESS_COMMANDS_FEATURES_KHR);
    address_commands.deviceAddressCommands = VK_TRUE;
    if (d.address_commands)
        as_features.pNext = &address_commands;
    if (!ray_tracing && d.address_commands) {
        address_commands.pNext = vulkan13.pNext;
        vulkan13.pNext = &address_commands;
    }
    auto ray_query_features = structure<VkPhysicalDeviceRayQueryFeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR);
    ray_query_features.rayQuery = VK_TRUE;
    if (d.ray_query) {
        ray_query_features.pNext = as_features.pNext;
        as_features.pNext = &ray_query_features;
    }

    if (extras.null_descriptors) {
        robustness.pNext = vulkan12.pNext;
        vulkan12.pNext = &robustness;
    }

    const float priority = 1.0f;
    auto queue_info =
        structure<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
    queue_info.queueFamilyIndex = d.family;
    queue_info.queueCount = 1;
    queue_info.pQueuePriorities = &priority;
    auto device_info = structure<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    device_info.pNext = &vulkan12;
    VkPhysicalDeviceFeatures base_features{};
    base_features.vertexPipelineStoresAndAtomics = VK_TRUE;
    base_features.fragmentStoresAndAtomics = VK_TRUE;
    if (extras.graphics)
        device_info.pEnabledFeatures = &base_features;
    device_info.queueCreateInfoCount = 1;
    device_info.pQueueCreateInfos = &queue_info;
    device_info.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
    device_info.ppEnabledExtensionNames = extensions.data();
    check(instance_function<PFN_vkCreateDevice>(d.instance, "vkCreateDevice")(
              d.physical, &device_info, nullptr, &d.device),
        "vkCreateDevice");

    d.get_device_proc_addr =
        instance_function<PFN_vkGetDeviceProcAddr>(d.instance, "vkGetDeviceProcAddr");
#define LOAD(name) \
    if (ray_tracing || \
        (std::strstr(#name, "KHR") == nullptr && std::strstr(#name, "EXT") == nullptr)) { \
        d.name = reinterpret_cast<PFN_vk##name>(d.get_device_proc_addr(d.device, "vk" #name)); \
        require(d.name != nullptr, "missing vk" #name); \
    }
    DEVICE_FUNCTIONS(LOAD)
#undef LOAD
    if (d.address_commands) {
        d.CreateAccelerationStructure2KHR = reinterpret_cast<PFN_vkCreateAccelerationStructure2KHR>(
            d.get_device_proc_addr(d.device, "vkCreateAccelerationStructure2KHR"));
        // Without ray tracing the runtime may or may not hand the entry point
        // out, and a test that asks for it checks which.
        require(d.CreateAccelerationStructure2KHR != nullptr || !ray_tracing,
            "missing vkCreateAccelerationStructure2KHR");
    }

    d.GetDeviceQueue(d.device, d.family, 0, &d.queue);
    auto pool_info = structure<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    pool_info.queueFamilyIndex = d.family;
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    check(d.CreateCommandPool(d.device, &pool_info, nullptr, &d.pool), "vkCreateCommandPool");
}

// A type of the buffer's mask that has all of `with` and none of `without`.
inline uint32_t find_type(
    const Device& d, uint32_t mask, VkMemoryPropertyFlags with, VkMemoryPropertyFlags without) {
    for (uint32_t type = 0; type < d.memory.memoryTypeCount; ++type) {
        const auto flags = d.memory.memoryTypes[type].propertyFlags;
        if ((mask & (1u << type)) && (flags & with) == with && (flags & without) == 0)
            return type;
    }
    uml::testing::fail("no memory type of the required kind");
}

// A buffer with no memory yet: the application may create a structure in it
// and bind its memory afterwards.
inline Buffer create_buffer(Device& d, VkDeviceSize size, VkBufferUsageFlags usage) {
    Buffer b;
    b.size = size;
    auto info = structure<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    info.size = size;
    info.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(d.CreateBuffer(d.device, &info, nullptr, &b.buffer), "vkCreateBuffer");
    return b;
}

inline void bind_buffer(Device& d, Buffer& b, Placement placement) {
    VkMemoryRequirements requirements;
    d.GetBufferMemoryRequirements(d.device, b.buffer, &requirements);
    const uint32_t type = placement == Placement::Host
        ? find_type(d, requirements.memoryTypeBits,
              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0)
        : find_type(d, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    auto flags = structure<VkMemoryAllocateFlagsInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO);
    flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    auto allocate = structure<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    allocate.pNext = &flags;
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = type;
    check(d.AllocateMemory(d.device, &allocate, nullptr, &b.memory), "vkAllocateMemory");
    check(d.BindBufferMemory(d.device, b.buffer, b.memory, 0), "vkBindBufferMemory");
    auto address =
        structure<VkBufferDeviceAddressInfo>(VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO);
    address.buffer = b.buffer;
    b.address = d.GetBufferDeviceAddress(d.device, &address);
    require(b.address % requirements.alignment == 0, "buffer address misses its alignment");
    if (placement == Placement::Host) {
        void* mapped = nullptr;
        check(d.MapMemory(d.device, b.memory, 0, VK_WHOLE_SIZE, 0, &mapped), "vkMapMemory");
        b.mapped = static_cast<uint8_t*>(mapped);
        std::memset(b.mapped, 0, b.size);
    }
}

inline Buffer make_buffer(
    Device& d, VkDeviceSize size, VkBufferUsageFlags usage, Placement placement) {
    Buffer b = create_buffer(d, size, usage);
    bind_buffer(d, b, placement);
    return b;
}

inline void destroy_buffer(Device& d, Buffer& b) {
    if (b.buffer)
        d.DestroyBuffer(d.device, b.buffer, nullptr);
    if (b.memory)
        d.FreeMemory(d.device, b.memory, nullptr);
    b = {};
}

inline Buffer make_host_buffer(Device& d, const void* data, size_t size, VkBufferUsageFlags usage) {
    Buffer b = make_buffer(d, std::max<VkDeviceSize>(size, 16), usage, Placement::Host);
    std::memcpy(b.mapped, data, size);
    return b;
}

template <typename Record> void submit(Device& d, Record&& record) {
    auto allocate =
        structure<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    allocate.commandPool = d.pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer cmd{};
    check(d.AllocateCommandBuffers(d.device, &allocate, &cmd), "vkAllocateCommandBuffers");
    auto begin = structure<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(d.BeginCommandBuffer(cmd, &begin), "vkBeginCommandBuffer");
    record(cmd);
    check(d.EndCommandBuffer(cmd), "vkEndCommandBuffer");
    auto submit_info = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &cmd;
    check(d.QueueSubmit(d.queue, 1, &submit_info, VK_NULL_HANDLE), "vkQueueSubmit");
    check(d.QueueWaitIdle(d.queue), "vkQueueWaitIdle");
    d.FreeCommandBuffers(d.device, d.pool, 1, &cmd);
}

// Records one command buffer without submitting it and returns what ending it
// says: a command the device refuses ends the recording with its error. The
// commands of a one-time-submit buffer run as they are recorded; those of
// another are kept and run at submission.
template <typename Record>
VkResult record_result(Device& d, Record&& record, bool one_time_submit = true) {
    auto allocate =
        structure<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    allocate.commandPool = d.pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer cmd{};
    check(d.AllocateCommandBuffers(d.device, &allocate, &cmd), "vkAllocateCommandBuffers");
    auto begin = structure<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    begin.flags = one_time_submit ? VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT : 0;
    check(d.BeginCommandBuffer(cmd, &begin), "vkBeginCommandBuffer");
    record(cmd);
    const VkResult result = d.EndCommandBuffer(cmd);
    d.FreeCommandBuffers(d.device, d.pool, 1, &cmd);
    return result;
}

// What a build leaves for a later build, a copy or a trace to read.
inline void structure_barrier(Device& d, VkCommandBuffer cmd) {
    auto barrier = structure<VkMemoryBarrier2>(VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
    const VkPipelineStageFlags2 stages = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR |
        VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_COPY_BIT_KHR | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    barrier.srcStageMask = stages;
    barrier.dstStageMask = stages;
    barrier.srcAccessMask =
        VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_2_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR |
        VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_2_TRANSFER_READ_BIT;
    auto dependency = structure<VkDependencyInfo>(VK_STRUCTURE_TYPE_DEPENDENCY_INFO);
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &barrier;
    d.CmdPipelineBarrier2(cmd, &dependency);
}

struct As {
    VkAccelerationStructureKHR handle{};
    std::shared_ptr<Buffer> storage;
    VkDeviceSize offset{};
    VkDeviceSize size{};
    VkDeviceAddress address{};
    VkAccelerationStructureTypeKHR type{};
};

// An acceleration structure of `size` at `offset` of `storage`; the second
// creation entry point when `v2`.
inline As create_as(Device& d, std::shared_ptr<Buffer> storage, VkAccelerationStructureTypeKHR type,
    VkDeviceSize offset, VkDeviceSize size, bool v2 = false) {
    As as;
    as.storage = std::move(storage);
    as.offset = offset;
    as.size = size;
    as.type = type;
    if (v2) {
        require(
            d.CreateAccelerationStructure2KHR != nullptr, "no vkCreateAccelerationStructure2KHR");
        auto info = structure<VkAccelerationStructureCreateInfo2KHR>(
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_2_KHR);
        info.addressRange = {as.storage->address + offset, size};
        info.type = type;
        check(d.CreateAccelerationStructure2KHR(d.device, &info, nullptr, &as.handle),
            "vkCreateAccelerationStructure2KHR");
    } else {
        auto info = structure<VkAccelerationStructureCreateInfoKHR>(
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR);
        info.buffer = as.storage->buffer;
        info.offset = offset;
        info.size = size;
        info.type = type;
        check(d.CreateAccelerationStructureKHR(d.device, &info, nullptr, &as.handle),
            "vkCreateAccelerationStructureKHR");
    }
    auto address = structure<VkAccelerationStructureDeviceAddressInfoKHR>(
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR);
    address.accelerationStructure = as.handle;
    as.address = d.GetAccelerationStructureDeviceAddressKHR(d.device, &address);
    require(
        as.address == as.storage->address + offset, "the address is the buffer's plus the offset");
    return as;
}

inline As make_as(Device& d, VkAccelerationStructureTypeKHR type, VkDeviceSize size,
    Placement placement = Placement::Device, VkDeviceSize offset = 0, bool v2 = false) {
    auto storage = std::make_shared<Buffer>(make_buffer(
        d, offset + size, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, placement));
    return create_as(d, storage, type, offset, size, v2);
}

inline void destroy_as(Device& d, As& as) {
    if (as.handle)
        d.DestroyAccelerationStructureKHR(d.device, as.handle, nullptr);
    as.handle = VK_NULL_HANDLE;
    if (as.storage && as.storage.use_count() == 1)
        destroy_buffer(d, *as.storage);
    as.storage.reset();
}

// One build input, the way a title records it.
struct Geometry {
    std::vector<VkAccelerationStructureGeometryKHR> geometries;
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
    std::vector<uint32_t> counts;
    VkAccelerationStructureTypeKHR type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    VkBuildAccelerationStructureFlagsKHR flags = 0;

    void add(const VkAccelerationStructureGeometryKHR& geometry,
        const VkAccelerationStructureBuildRangeInfoKHR& range) {
        geometries.push_back(geometry);
        ranges.push_back(range);
        counts.push_back(range.primitiveCount);
    }

    VkAccelerationStructureBuildGeometryInfoKHR info() const {
        auto build = structure<VkAccelerationStructureBuildGeometryInfoKHR>(
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR);
        build.type = type;
        build.flags = flags;
        build.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        build.geometryCount = static_cast<uint32_t>(geometries.size());
        build.pGeometries = geometries.data();
        return build;
    }
};

inline VkAccelerationStructureBuildSizesInfoKHR build_sizes(Device& d, const Geometry& geometry) {
    auto sizes = structure<VkAccelerationStructureBuildSizesInfoKHR>(
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR);
    const auto info = geometry.info();
    d.GetAccelerationStructureBuildSizesKHR(d.device,
        VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, geometry.counts.data(), &sizes);
    return sizes;
}

inline VkAccelerationStructureGeometryKHR triangles(VkFormat format, VkDeviceAddress vertices,
    VkDeviceSize stride, uint32_t max_vertex, VkIndexType index_type, VkDeviceAddress indices,
    VkDeviceAddress transform = 0) {
    auto g = structure<VkAccelerationStructureGeometryKHR>(
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR);
    g.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    g.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    g.geometry.triangles = structure<VkAccelerationStructureGeometryTrianglesDataKHR>(
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR);
    g.geometry.triangles.vertexFormat = format;
    g.geometry.triangles.vertexData.deviceAddress = vertices;
    g.geometry.triangles.vertexStride = stride;
    g.geometry.triangles.maxVertex = max_vertex;
    g.geometry.triangles.indexType = index_type;
    g.geometry.triangles.indexData.deviceAddress = indices;
    g.geometry.triangles.transformData.deviceAddress = transform;
    return g;
}

inline VkAccelerationStructureGeometryKHR aabbs(VkDeviceAddress data, VkDeviceSize stride) {
    auto g = structure<VkAccelerationStructureGeometryKHR>(
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR);
    g.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
    g.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    g.geometry.aabbs = structure<VkAccelerationStructureGeometryAabbsDataKHR>(
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR);
    g.geometry.aabbs.data.deviceAddress = data;
    g.geometry.aabbs.stride = stride;
    return g;
}

inline VkAccelerationStructureGeometryKHR instances(
    VkDeviceAddress data, bool array_of_pointers = false) {
    auto g = structure<VkAccelerationStructureGeometryKHR>(
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR);
    g.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    g.geometry.instances = structure<VkAccelerationStructureGeometryInstancesDataKHR>(
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR);
    g.geometry.instances.arrayOfPointers = array_of_pointers ? VK_TRUE : VK_FALSE;
    g.geometry.instances.data.deviceAddress = data;
    return g;
}

inline VkAccelerationStructureBuildRangeInfoKHR range(uint32_t primitives,
    uint32_t primitive_offset = 0, uint32_t first_vertex = 0, uint32_t transform_offset = 0) {
    return {primitives, primitive_offset, first_vertex, transform_offset};
}

inline Buffer make_scratch(Device& d, VkDeviceSize size) {
    Buffer scratch = make_buffer(d, std::max<VkDeviceSize>(size, 256) + kScratchAlignment,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Device);
    require(scratch.address % kScratchAlignment == 0, "scratch is aligned");
    return scratch;
}

// Records a build (or an update, when `src` is set) of `dst`.
inline void record_build(Device& d, VkCommandBuffer cmd, const Geometry& geometry, const As& dst,
    const Buffer& scratch, const As* src = nullptr) {
    auto info = geometry.info();
    info.dstAccelerationStructure = dst.handle;
    if (src) {
        info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
        info.srcAccelerationStructure = src->handle;
    }
    info.scratchData.deviceAddress = scratch.address;
    const VkAccelerationStructureBuildRangeInfoKHR* ranges = geometry.ranges.data();
    d.CmdBuildAccelerationStructuresKHR(cmd, 1, &info, &ranges);
}

// Sizes, creates and builds one structure in its own storage buffer.
inline As build_as(
    Device& d, const Geometry& geometry, bool v2 = false, Placement placement = Placement::Device) {
    const auto sizes = build_sizes(d, geometry);
    As as = make_as(d, geometry.type, sizes.accelerationStructureSize, placement, 0, v2);
    Buffer scratch = make_scratch(d, sizes.buildScratchSize);
    submit(d, [&](VkCommandBuffer cmd) { record_build(d, cmd, geometry, as, scratch); });
    destroy_buffer(d, scratch);
    return as;
}

// ---- Scenes ----------------------------------------------------------------

// One instance of a top-level structure, the way a title records it.
struct Instance {
    VkTransformMatrixKHR transform;
    uint32_t custom_index;
    uint32_t mask;
    uint32_t record_offset;
    uint32_t flags;
    VkDeviceAddress reference;
};

inline VkTransformMatrixKHR translation(float x, float y = 0.0f) {
    return {{{1, 0, 0, x}, {0, 1, 0, y}, {0, 0, 1, 0}}};
}

inline void write_instances(Buffer& buffer, std::span<const Instance> list) {
    auto* records = reinterpret_cast<VkAccelerationStructureInstanceKHR*>(buffer.mapped);
    for (size_t i = 0; i < list.size(); ++i) {
        VkAccelerationStructureInstanceKHR record{};
        record.transform = list[i].transform;
        record.instanceCustomIndex = list[i].custom_index;
        record.mask = list[i].mask;
        record.instanceShaderBindingTableRecordOffset = list[i].record_offset;
        record.flags = list[i].flags;
        record.accelerationStructureReference = list[i].reference;
        records[i] = record;
    }
}

inline Geometry tlas_geometry(
    VkDeviceAddress data, uint32_t count, VkBuildAccelerationStructureFlagsKHR flags) {
    Geometry geometry;
    geometry.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    geometry.flags = flags;
    geometry.add(instances(data), range(count));
    return geometry;
}

} // namespace uml::gpu::test::rt
