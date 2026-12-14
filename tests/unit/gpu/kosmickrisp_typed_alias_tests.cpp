// SPDX-License-Identifier: GPL-2.0-or-later

// Shader memory has no type: a word stored as a float is read back as an
// unsigned integer. The driver translates both to Metal pointer casts, and
// Metal's language lets its compiler assume that a float store leaves an
// unsigned integer alone. A word is loaded through one type, stored through
// the other and loaded again, in both directions, and the second load must see
// the store. Without the may_alias types the second load returns the value the
// first one read, which in an application is a lost component of a vector that
// the driver stores one component at a time, such as a tessellation control
// shader's output.

#include "vulkan_draw_test.hpp"
#include "shaders/typed_alias_spirv.hpp"
#include "require.hpp"

#include <vulkan/vulkan_core.h>

#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <string>

namespace {

using uml::gpu::test::check;
using uml::gpu::test::instance_function;
using uml::gpu::test::memory_type;
using uml::gpu::test::structure;
using uml::testing::require;

constexpr std::uint32_t wordCount = 64;
constexpr std::uint32_t first = 10;
constexpr float stored = 3.3f;
constexpr float bias = 0.5f;

struct Push {
    std::uint32_t first;
    float value;
    float bias;
};

struct Device {
    VkInstance instance {};
    VkPhysicalDevice physical {};
    VkDevice device {};
    VkQueue queue {};
    VkPhysicalDeviceMemoryProperties memory {};
    PFN_vkGetDeviceProcAddr getDevice {};

    template <typename T>
    T function(const char* name) const
    {
        const auto result = reinterpret_cast<T>(getDevice(device, name));
        require(result != nullptr, name);
        return result;
    }

#define CALL(name, ...) function<PFN_vk##name>("vk" #name)(__VA_ARGS__)
#define CHECK(name, ...) check(CALL(name, __VA_ARGS__), "vk" #name)

    Device()
    {
        auto app = structure<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
        app.apiVersion = VK_API_VERSION_1_3;
        auto info = structure<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
        info.pApplicationInfo = &app;
        check(instance_function<PFN_vkCreateInstance>(nullptr, "vkCreateInstance")(
                  &info, nullptr, &instance),
            "create instance");
        std::uint32_t count = 1;
        check(instance_function<PFN_vkEnumeratePhysicalDevices>(
                  instance, "vkEnumeratePhysicalDevices")(instance, &count, &physical),
            "physical device");
        instance_function<PFN_vkGetPhysicalDeviceMemoryProperties>(
            instance, "vkGetPhysicalDeviceMemoryProperties")(physical, &memory);
        const float priority = 1;
        auto queueInfo = structure<VkDeviceQueueCreateInfo>(
            VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        auto deviceInfo = structure<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
        deviceInfo.queueCreateInfoCount = 1;
        deviceInfo.pQueueCreateInfos = &queueInfo;
        check(instance_function<PFN_vkCreateDevice>(instance, "vkCreateDevice")(
                  physical, &deviceInfo, nullptr, &device),
            "create device");
        getDevice = instance_function<PFN_vkGetDeviceProcAddr>(instance, "vkGetDeviceProcAddr");
        CALL(GetDeviceQueue, device, 0, 0, &queue);
    }

    ~Device()
    {
        if (device != VK_NULL_HANDLE)
            CALL(DestroyDevice, device, nullptr);
        if (instance != VK_NULL_HANDLE)
            instance_function<PFN_vkDestroyInstance>(instance, "vkDestroyInstance")(
                instance, nullptr);
    }

    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    // Runs the shader over `words`, whose two descriptors are one buffer.
    void run(std::array<std::uint32_t, wordCount>& words)
    {
        auto bufferInfo = structure<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        bufferInfo.size = sizeof(words);
        bufferInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VkBuffer buffer {};
        CHECK(CreateBuffer, device, &bufferInfo, nullptr, &buffer);
        VkMemoryRequirements requirements {};
        CALL(GetBufferMemoryRequirements, device, buffer, &requirements);
        auto allocation = structure<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        allocation.allocationSize = requirements.size;
        const auto type = memory_type(memory, requirements.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        require(type.has_value(), "no host memory type");
        allocation.memoryTypeIndex = *type;
        VkDeviceMemory bufferMemory {};
        CHECK(AllocateMemory, device, &allocation, nullptr, &bufferMemory);
        CHECK(BindBufferMemory, device, buffer, bufferMemory, 0);
        void* mapped = nullptr;
        CHECK(MapMemory, device, bufferMemory, 0, VK_WHOLE_SIZE, 0, &mapped);
        std::memcpy(mapped, words.data(), sizeof(words));

        std::array<VkDescriptorSetLayoutBinding, 2> bindings {};
        for (std::uint32_t i = 0; i < bindings.size(); ++i)
            bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
                nullptr};
        auto setLayoutInfo = structure<VkDescriptorSetLayoutCreateInfo>(
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        setLayoutInfo.bindingCount = std::uint32_t(bindings.size());
        setLayoutInfo.pBindings = bindings.data();
        VkDescriptorSetLayout setLayout {};
        CHECK(CreateDescriptorSetLayout, device, &setLayoutInfo, nullptr, &setLayout);
        const VkPushConstantRange range {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
        auto layoutInfo = structure<VkPipelineLayoutCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        layoutInfo.setLayoutCount = 1;
        layoutInfo.pSetLayouts = &setLayout;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &range;
        VkPipelineLayout layout {};
        CHECK(CreatePipelineLayout, device, &layoutInfo, nullptr, &layout);

        auto moduleInfo = structure<VkShaderModuleCreateInfo>(
            VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        moduleInfo.codeSize = typed_alias_compute.size() * sizeof(std::uint32_t);
        moduleInfo.pCode = typed_alias_compute.data();
        VkShaderModule module {};
        CHECK(CreateShaderModule, device, &moduleInfo, nullptr, &module);
        auto pipelineInfo = structure<VkComputePipelineCreateInfo>(
            VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
        pipelineInfo.stage = structure<VkPipelineShaderStageCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
        pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipelineInfo.stage.module = module;
        pipelineInfo.stage.pName = "main";
        pipelineInfo.layout = layout;
        VkPipeline pipeline {};
        CHECK(CreateComputePipelines, device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr,
            &pipeline);

        const VkDescriptorPoolSize size {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
        auto poolInfo = structure<VkDescriptorPoolCreateInfo>(
            VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &size;
        VkDescriptorPool descriptorPool {};
        CHECK(CreateDescriptorPool, device, &poolInfo, nullptr, &descriptorPool);
        auto setInfo = structure<VkDescriptorSetAllocateInfo>(
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
        setInfo.descriptorPool = descriptorPool;
        setInfo.descriptorSetCount = 1;
        setInfo.pSetLayouts = &setLayout;
        VkDescriptorSet set {};
        CHECK(AllocateDescriptorSets, device, &setInfo, &set);
        const VkDescriptorBufferInfo both {buffer, 0, VK_WHOLE_SIZE};
        std::array<VkWriteDescriptorSet, 2> writes {};
        for (std::uint32_t i = 0; i < writes.size(); ++i) {
            writes[i] = structure<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
            writes[i].dstSet = set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].pBufferInfo = &both;
        }
        CALL(UpdateDescriptorSets, device, std::uint32_t(writes.size()), writes.data(), 0,
            nullptr);

        auto commandPoolInfo = structure<VkCommandPoolCreateInfo>(
            VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
        VkCommandPool pool {};
        CHECK(CreateCommandPool, device, &commandPoolInfo, nullptr, &pool);
        auto commandInfo = structure<VkCommandBufferAllocateInfo>(
            VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        commandInfo.commandPool = pool;
        commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        commandInfo.commandBufferCount = 1;
        VkCommandBuffer command {};
        CHECK(AllocateCommandBuffers, device, &commandInfo, &command);
        auto begin = structure<VkCommandBufferBeginInfo>(
            VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
        CHECK(BeginCommandBuffer, command, &begin);
        CALL(CmdBindPipeline, command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        CALL(CmdBindDescriptorSets, command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set,
            0, nullptr);
        const Push push {first, stored, bias};
        CALL(CmdPushConstants, command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push),
            &push);
        CALL(CmdDispatch, command, 1, 1, 1);
        auto barrier = structure<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
        barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        CALL(CmdPipelineBarrier, command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
        CHECK(EndCommandBuffer, command);
        auto submit = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &command;
        CHECK(QueueSubmit, queue, 1, &submit, VK_NULL_HANDLE);
        CHECK(QueueWaitIdle, queue);
        std::memcpy(words.data(), mapped, sizeof(words));

        CALL(DestroyCommandPool, device, pool, nullptr);
        CALL(DestroyDescriptorPool, device, descriptorPool, nullptr);
        CALL(DestroyPipeline, device, pipeline, nullptr);
        CALL(DestroyShaderModule, device, module, nullptr);
        CALL(DestroyPipelineLayout, device, layout, nullptr);
        CALL(DestroyDescriptorSetLayout, device, setLayout, nullptr);
        CALL(DestroyBuffer, device, buffer, nullptr);
        CALL(FreeMemory, device, bufferMemory, nullptr);
    }
};

} // namespace

int main()
{
    Device device;
    std::array<std::uint32_t, wordCount> words {};
    words[first] = std::bit_cast<std::uint32_t>(1.0f);
    words[first + 1] = std::bit_cast<std::uint32_t>(2.0f);
    device.run(words);

    // What the float store and the uint store leave in their words.
    const std::uint32_t added = std::bit_cast<std::uint32_t>(stored + bias);
    const std::uint32_t next = std::bit_cast<std::uint32_t>(stored) + 1u;
    struct Expect {
        std::uint32_t word;
        std::uint32_t expected;
        const char* what;
    };
    const Expect expected[] = {
        {0, std::bit_cast<std::uint32_t>(1.0f), "uint load before the float store"},
        {1, added, "uint load after the float store"},
        {2, std::bit_cast<std::uint32_t>(2.0f + bias), "float load before the uint store"},
        {3, std::bit_cast<std::uint32_t>(std::bit_cast<float>(next) + bias),
            "float load after the uint store"},
        {first, added, "word the float store wrote"},
        {first + 1, next, "word the uint store wrote"},
    };
    bool same = true;
    for (const Expect& row : expected) {
        std::printf("%s: %08x, expected %08x\n", row.what, words[row.word], row.expected);
        same = same && words[row.word] == row.expected;
    }
    require(same, "a load did not see the store of another type before it");
    return 0;
}
