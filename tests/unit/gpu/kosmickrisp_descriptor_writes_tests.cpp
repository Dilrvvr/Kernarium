// SPDX-License-Identifier: GPL-2.0-or-later

// A descriptor write names the descriptors it writes by the element of a
// binding it starts at and a count, and an application chooses both. A guest
// that sends an element near the top of 32 bits and a count that carries the
// sum past it must not have the descriptors that lie past the top written to
// the first elements of the binding: the sum an unguarded driver forms wraps to
// zero and names element zero.
//
// The binding here holds two storage buffers, each with a word of its own. A
// shader writes the word each element points at to a third buffer. Two writes
// that start at the top of 32 bits name a fourth buffer for every descriptor
// they reach. Element zero and element one must still point at their own
// buffers when the shader reads them; the faults of the unfixed driver are
// reads of a descriptor the write replaced, which only a dispatch shows.
//
// The writes go to a descriptor set with vkUpdateDescriptorSets, and to a push
// descriptor set with vkCmdPushDescriptorSet, which the driver writes through
// the same code. A device without push descriptors has the first case only.

#include "vulkan_draw_test.hpp"
#include "shaders/descriptor_writes_spirv.hpp"
#include "require.hpp"

#include <vulkan/vulkan_core.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

namespace {

using uml::gpu::test::check;
using uml::gpu::test::instance_function;
using uml::gpu::test::memory_type;
using uml::gpu::test::structure;
using uml::testing::require;

// What the two elements of the binding point at, and what the writes past the
// top of the element numbers would put in them.
constexpr std::array<std::uint32_t, 2> ownWords{0xa0a0a0a0, 0xa1a1a1a1};
constexpr std::uint32_t hostileWord = 0xbbbbbbbb;

// The two writes that start at the top of the element numbers: one whose third
// descriptor wraps to element zero, and one whose second does.
constexpr std::uint32_t topElement = 0xfffffffe;

struct Buffer {
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    std::uint32_t* words{};
};

class Device {
public:
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkQueue queue{};
    VkPhysicalDeviceMemoryProperties memory{};
    PFN_vkGetDeviceProcAddr getDevice{};
    bool hasPushDescriptor = false;

    template <typename T> T function(const char* name) const {
        const auto result = reinterpret_cast<T>(getDevice(device, name));
        require(result != nullptr, name);
        return result;
    }

#define CALL(name, ...) function<PFN_vk##name>("vk" #name)(__VA_ARGS__)
#define CHECK(name, ...) check(CALL(name, __VA_ARGS__), "vk" #name)

    Device() {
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

        std::uint32_t extensionCount = 0;
        const auto enumerate = instance_function<PFN_vkEnumerateDeviceExtensionProperties>(
            instance, "vkEnumerateDeviceExtensionProperties");
        check(enumerate(physical, nullptr, &extensionCount, nullptr), "device extensions");
        std::vector<VkExtensionProperties> extensions(extensionCount);
        check(
            enumerate(physical, nullptr, &extensionCount, extensions.data()), "device extensions");
        for (const VkExtensionProperties& extension : extensions)
            hasPushDescriptor = hasPushDescriptor ||
                std::strcmp(extension.extensionName, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) == 0;

        const float priority = 1;
        auto queueInfo =
            structure<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        const char* pushExtension = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
        auto deviceInfo = structure<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
        deviceInfo.queueCreateInfoCount = 1;
        deviceInfo.pQueueCreateInfos = &queueInfo;
        deviceInfo.enabledExtensionCount = hasPushDescriptor ? 1 : 0;
        deviceInfo.ppEnabledExtensionNames = &pushExtension;
        check(instance_function<PFN_vkCreateDevice>(instance, "vkCreateDevice")(
                  physical, &deviceInfo, nullptr, &device),
            "create device");
        getDevice = instance_function<PFN_vkGetDeviceProcAddr>(instance, "vkGetDeviceProcAddr");
        CALL(GetDeviceQueue, device, 0, 0, &queue);
    }

    ~Device() {
        if (device != VK_NULL_HANDLE)
            CALL(DestroyDevice, device, nullptr);
        if (instance != VK_NULL_HANDLE)
            instance_function<PFN_vkDestroyInstance>(instance, "vkDestroyInstance")(
                instance, nullptr);
    }

    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    // A host-visible storage buffer of `count` words, each `fill`.
    Buffer buffer(std::uint32_t count, std::uint32_t fill) {
        Buffer result;
        auto bufferInfo = structure<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        bufferInfo.size = count * sizeof(std::uint32_t);
        bufferInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        CHECK(CreateBuffer, device, &bufferInfo, nullptr, &result.buffer);
        VkMemoryRequirements requirements{};
        CALL(GetBufferMemoryRequirements, device, result.buffer, &requirements);
        auto allocation = structure<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        allocation.allocationSize = requirements.size;
        const auto type = memory_type(memory, requirements.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        require(type.has_value(), "no host memory type");
        allocation.memoryTypeIndex = *type;
        CHECK(AllocateMemory, device, &allocation, nullptr, &result.memory);
        CHECK(BindBufferMemory, device, result.buffer, result.memory, 0);
        void* mapped = nullptr;
        CHECK(MapMemory, device, result.memory, 0, VK_WHOLE_SIZE, 0, &mapped);
        result.words = static_cast<std::uint32_t*>(mapped);
        for (std::uint32_t i = 0; i < count; ++i)
            result.words[i] = fill;
        return result;
    }

    void release(const Buffer& buffer) {
        CALL(DestroyBuffer, device, buffer.buffer, nullptr);
        CALL(FreeMemory, device, buffer.memory, nullptr);
    }

    // Writes the descriptors with the writes of a set or of a push, runs the
    // shader and returns the words it saw. The set is the null handle for a
    // push.
    std::array<std::uint32_t, 2> run(bool push) {
        const Buffer own[2] = {buffer(1, ownWords[0]), buffer(1, ownWords[1])};
        const Buffer hostile = buffer(1, hostileWord);
        const Buffer seen = buffer(2, 0);

        std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
        bindings[0] = {
            0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        bindings[1] = {
            1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        auto setLayoutInfo = structure<VkDescriptorSetLayoutCreateInfo>(
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        if (push)
            setLayoutInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
        setLayoutInfo.bindingCount = std::uint32_t(bindings.size());
        setLayoutInfo.pBindings = bindings.data();
        VkDescriptorSetLayout setLayout{};
        CHECK(CreateDescriptorSetLayout, device, &setLayoutInfo, nullptr, &setLayout);
        auto layoutInfo =
            structure<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        layoutInfo.setLayoutCount = 1;
        layoutInfo.pSetLayouts = &setLayout;
        VkPipelineLayout layout{};
        CHECK(CreatePipelineLayout, device, &layoutInfo, nullptr, &layout);

        auto moduleInfo =
            structure<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        moduleInfo.codeSize = descriptor_writes_compute.size() * sizeof(std::uint32_t);
        moduleInfo.pCode = descriptor_writes_compute.data();
        VkShaderModule module{};
        CHECK(CreateShaderModule, device, &moduleInfo, nullptr, &module);
        auto pipelineInfo =
            structure<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
        pipelineInfo.stage = structure<VkPipelineShaderStageCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
        pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipelineInfo.stage.module = module;
        pipelineInfo.stage.pName = "main";
        pipelineInfo.layout = layout;
        VkPipeline pipeline{};
        CHECK(CreateComputePipelines, device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline);

        VkDescriptorPool descriptorPool{};
        VkDescriptorSet set{};
        if (!push) {
            const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3};
            auto poolInfo = structure<VkDescriptorPoolCreateInfo>(
                VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
            poolInfo.maxSets = 1;
            poolInfo.poolSizeCount = 1;
            poolInfo.pPoolSizes = &size;
            CHECK(CreateDescriptorPool, device, &poolInfo, nullptr, &descriptorPool);
            auto setInfo = structure<VkDescriptorSetAllocateInfo>(
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
            setInfo.descriptorPool = descriptorPool;
            setInfo.descriptorSetCount = 1;
            setInfo.pSetLayouts = &setLayout;
            CHECK(AllocateDescriptorSets, device, &setInfo, &set);
        }

        // The writes: the elements of binding zero and the buffer the shader
        // writes to, then the two that reach past the top of the element
        // numbers.
        const VkDescriptorBufferInfo ownInfos[2] = {
            {own[0].buffer, 0, VK_WHOLE_SIZE}, {own[1].buffer, 0, VK_WHOLE_SIZE}};
        const VkDescriptorBufferInfo seenInfo{seen.buffer, 0, VK_WHOLE_SIZE};
        const VkDescriptorBufferInfo hostileInfos[3] = {{hostile.buffer, 0, VK_WHOLE_SIZE},
            {hostile.buffer, 0, VK_WHOLE_SIZE}, {hostile.buffer, 0, VK_WHOLE_SIZE}};
        const struct {
            std::uint32_t binding;
            std::uint32_t element;
            std::uint32_t count;
            const VkDescriptorBufferInfo* infos;
        } plan[] = {
            {0, 0, 2, ownInfos},
            {1, 0, 1, &seenInfo},
            {0, topElement, 3, hostileInfos},
            {0, topElement + 1, 2, hostileInfos},
        };
        std::array<VkWriteDescriptorSet, std::size(plan)> writes{};
        for (std::size_t i = 0; i < writes.size(); ++i) {
            writes[i] = structure<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
            writes[i].dstSet = set;
            writes[i].dstBinding = plan[i].binding;
            writes[i].dstArrayElement = plan[i].element;
            writes[i].descriptorCount = plan[i].count;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].pBufferInfo = plan[i].infos;
        }
        if (!push)
            CALL(UpdateDescriptorSets, device, std::uint32_t(writes.size()), writes.data(), 0,
                nullptr);

        auto commandPoolInfo =
            structure<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
        VkCommandPool pool{};
        CHECK(CreateCommandPool, device, &commandPoolInfo, nullptr, &pool);
        auto commandInfo =
            structure<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        commandInfo.commandPool = pool;
        commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        commandInfo.commandBufferCount = 1;
        VkCommandBuffer command{};
        CHECK(AllocateCommandBuffers, device, &commandInfo, &command);
        auto begin =
            structure<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
        CHECK(BeginCommandBuffer, command, &begin);
        CALL(CmdBindPipeline, command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        if (push) {
            CALL(CmdPushDescriptorSetKHR, command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0,
                std::uint32_t(writes.size()), writes.data());
        } else {
            CALL(CmdBindDescriptorSets, command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set,
                0, nullptr);
        }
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
        const std::array<std::uint32_t, 2> found{seen.words[0], seen.words[1]};

        CALL(DestroyCommandPool, device, pool, nullptr);
        if (!push)
            CALL(DestroyDescriptorPool, device, descriptorPool, nullptr);
        CALL(DestroyPipeline, device, pipeline, nullptr);
        CALL(DestroyShaderModule, device, module, nullptr);
        CALL(DestroyPipelineLayout, device, layout, nullptr);
        CALL(DestroyDescriptorSetLayout, device, setLayout, nullptr);
        for (const Buffer& each : {own[0], own[1], hostile, seen})
            release(each);
        return found;
    }
};

// Runs one case and says whether its elements kept their buffers.
void expectOwnWords(Device& device, bool push, const char* name) {
    const std::array<std::uint32_t, 2> found = device.run(push);
    for (std::size_t element = 0; element < found.size(); ++element)
        std::printf("%s: element %zu holds the buffer of word %08x, expected %08x\n", name, element,
            found[element], ownWords[element]);
    require(found == ownWords,
        std::string(name) +
            ": a descriptor written past the top of the element numbers "
            "replaced an element of the binding");
}

} // namespace

int main() {
    Device device;
    expectOwnWords(device, false, "update descriptor sets");
    std::printf("descriptor writes PASS update descriptor sets\n");
    if (!device.hasPushDescriptor) {
        std::printf("descriptor writes SKIPPED push descriptor set: the device has no %s\n",
            VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
        std::fflush(stdout);
        return 0;
    }
    expectOwnWords(device, true, "push descriptor set");
    std::printf("descriptor writes PASS push descriptor set\n");
    return 0;
}
