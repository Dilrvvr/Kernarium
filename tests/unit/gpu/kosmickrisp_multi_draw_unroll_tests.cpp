// SPDX-License-Identifier: GPL-2.0-or-later

// A multi-draw of 8-bit indices under transform feedback: the driver unrolls
// the indices into its geometry heap, and every draw's capture runs as compute
// between the draws, which ends a heap segment. Every draw must still capture
// the vertices its own indices name. A driver that unrolls all the draws into
// the first segment lets each later draw's capture overwrite the indices of the
// draws after it, and those capture other vertices or none. Each draw also
// keeps its gl_DrawID, and an indirect count that leaves the last draw out
// still does. The same draws as separate calls are the control.

#include "vulkan_draw_test.hpp"
#include "shaders/multi_draw_unroll_spirv.hpp"
#include "require.hpp"

#include <vulkan/vulkan_core.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using uml::gpu::test::check;
using uml::gpu::test::instance_function;
using uml::gpu::test::memory_type;
using uml::gpu::test::structure;
using uml::testing::require;

constexpr std::uint32_t draws = 4;
constexpr std::uint32_t verticesPerDraw = 64;
constexpr std::uint32_t vertices = draws * verticesPerDraw;
constexpr std::int32_t vertexStep = 1000;
constexpr std::uint32_t countedDraws = draws - 1;
constexpr std::uint32_t untouched = 0xffffffffu;

enum class Form { Separate, Multi, Indirect, IndirectCount };

struct Device {
    VkInstance instance {};
    VkPhysicalDevice physical {};
    VkDevice device {};
    VkQueue queue {};
    VkCommandPool pool {};
    VkPipelineLayout layout {};
    VkPipeline pipeline {};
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
        createDevice();
        createPipeline();
        auto poolInfo = structure<VkCommandPoolCreateInfo>(
            VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
        CHECK(CreateCommandPool, device, &poolInfo, nullptr, &pool);
    }

    void createDevice()
    {
        auto multiDraw = structure<VkPhysicalDeviceMultiDrawFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTI_DRAW_FEATURES_EXT);
        multiDraw.multiDraw = VK_TRUE;
        auto uint8 = structure<VkPhysicalDeviceIndexTypeUint8FeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_EXT);
        uint8.indexTypeUint8 = VK_TRUE;
        uint8.pNext = &multiDraw;
        auto feedback = structure<VkPhysicalDeviceTransformFeedbackFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT);
        feedback.transformFeedback = VK_TRUE;
        feedback.pNext = &uint8;
        auto features11 = structure<VkPhysicalDeviceVulkan11Features>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES);
        features11.shaderDrawParameters = VK_TRUE;
        features11.pNext = &feedback;
        auto features12 = structure<VkPhysicalDeviceVulkan12Features>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
        features12.drawIndirectCount = VK_TRUE;
        features12.pNext = &features11;
        auto features13 = structure<VkPhysicalDeviceVulkan13Features>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
        features13.dynamicRendering = VK_TRUE;
        features13.pNext = &features12;
        auto features = structure<VkPhysicalDeviceFeatures2>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
        features.features.multiDrawIndirect = VK_TRUE;
        features.pNext = &features13;
        const std::array<const char*, 3> extensions {VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME,
            VK_EXT_MULTI_DRAW_EXTENSION_NAME, VK_EXT_INDEX_TYPE_UINT8_EXTENSION_NAME};
        const float priority = 1;
        auto queueInfo = structure<VkDeviceQueueCreateInfo>(
            VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        auto info = structure<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
        info.pNext = &features;
        info.queueCreateInfoCount = 1;
        info.pQueueCreateInfos = &queueInfo;
        info.enabledExtensionCount = std::uint32_t(extensions.size());
        info.ppEnabledExtensionNames = extensions.data();
        check(instance_function<PFN_vkCreateDevice>(instance, "vkCreateDevice")(
                  physical, &info, nullptr, &device),
            "create device");
        getDevice = instance_function<PFN_vkGetDeviceProcAddr>(instance, "vkGetDeviceProcAddr");
        CALL(GetDeviceQueue, device, 0, 0, &queue);
    }

    // Points captured by a vertex stage alone, rasterized into no attachment.
    void createPipeline()
    {
        auto layoutInfo = structure<VkPipelineLayoutCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        CHECK(CreatePipelineLayout, device, &layoutInfo, nullptr, &layout);
        auto moduleInfo = structure<VkShaderModuleCreateInfo>(
            VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        moduleInfo.codeSize = multi_draw_unroll_vertex.size() * sizeof(std::uint32_t);
        moduleInfo.pCode = multi_draw_unroll_vertex.data();
        VkShaderModule module {};
        CHECK(CreateShaderModule, device, &moduleInfo, nullptr, &module);
        auto stage = structure<VkPipelineShaderStageCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
        stage.stage = VK_SHADER_STAGE_VERTEX_BIT;
        stage.module = module;
        stage.pName = "main";
        auto input = structure<VkPipelineVertexInputStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
        auto assembly = structure<VkPipelineInputAssemblyStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        const VkViewport viewport {0, 0, 16, 16, 0, 1};
        const VkRect2D scissor {{0, 0}, {16, 16}};
        auto viewports = structure<VkPipelineViewportStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
        viewports.viewportCount = 1;
        viewports.pViewports = &viewport;
        viewports.scissorCount = 1;
        viewports.pScissors = &scissor;
        auto raster = structure<VkPipelineRasterizationStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
        raster.lineWidth = 1;
        auto samples = structure<VkPipelineMultisampleStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
        samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        auto rendering = structure<VkPipelineRenderingCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
        auto info = structure<VkGraphicsPipelineCreateInfo>(
            VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
        info.pNext = &rendering;
        info.stageCount = 1;
        info.pStages = &stage;
        info.pVertexInputState = &input;
        info.pInputAssemblyState = &assembly;
        info.pViewportState = &viewports;
        info.pRasterizationState = &raster;
        info.pMultisampleState = &samples;
        info.layout = layout;
        CHECK(CreateGraphicsPipelines, device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
        CALL(DestroyShaderModule, device, module, nullptr);
    }

    ~Device()
    {
        if (device != VK_NULL_HANDLE) {
            CALL(DestroyCommandPool, device, pool, nullptr);
            CALL(DestroyPipeline, device, pipeline, nullptr);
            CALL(DestroyPipelineLayout, device, layout, nullptr);
            CALL(DestroyDevice, device, nullptr);
        }
        if (instance != VK_NULL_HANDLE)
            instance_function<PFN_vkDestroyInstance>(instance, "vkDestroyInstance")(
                instance, nullptr);
    }

    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    struct Buffer {
        VkBuffer buffer {};
        VkDeviceMemory memory {};
        void* data = nullptr;
    };

    [[nodiscard]] Buffer makeBuffer(VkDeviceSize size, VkBufferUsageFlags usage)
    {
        Buffer result;
        auto info = structure<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        info.size = size;
        info.usage = usage;
        CHECK(CreateBuffer, device, &info, nullptr, &result.buffer);
        VkMemoryRequirements requirements {};
        CALL(GetBufferMemoryRequirements, device, result.buffer, &requirements);
        auto allocation = structure<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        allocation.allocationSize = requirements.size;
        const auto type = memory_type(memory, requirements.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        require(type.has_value(), "no host memory type");
        allocation.memoryTypeIndex = *type;
        CHECK(AllocateMemory, device, &allocation, nullptr, &result.memory);
        CHECK(BindBufferMemory, device, result.buffer, result.memory, 0);
        CHECK(MapMemory, device, result.memory, 0, VK_WHOLE_SIZE, 0, &result.data);
        return result;
    }

    void destroy(const Buffer& buffer)
    {
        CALL(DestroyBuffer, device, buffer.buffer, nullptr);
        CALL(FreeMemory, device, buffer.memory, nullptr);
    }

    // The records the draws capture, one uvec4 for each vertex in draw order.
    [[nodiscard]] std::vector<std::uint32_t> capture(
        Form form, const std::array<std::uint8_t, vertices>& indices)
    {
        const Buffer index = makeBuffer(sizeof(indices), VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
        std::memcpy(index.data, indices.data(), sizeof(indices));
        const Buffer indirect = makeBuffer(
            draws * sizeof(VkDrawIndexedIndirectCommand), VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
        std::array<VkDrawIndexedIndirectCommand, draws> commands {};
        std::array<VkMultiDrawIndexedInfoEXT, draws> infos {};
        for (std::uint32_t draw = 0; draw < draws; ++draw) {
            const std::int32_t offset = std::int32_t(draw) * vertexStep;
            commands[draw] = {verticesPerDraw, 1, draw * verticesPerDraw, offset, 0};
            infos[draw] = {draw * verticesPerDraw, verticesPerDraw, offset};
        }
        std::memcpy(indirect.data, commands.data(), sizeof(commands));
        const Buffer count = makeBuffer(sizeof(std::uint32_t),
            VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
        std::memcpy(count.data, &countedDraws, sizeof(countedDraws));
        const VkDeviceSize recordBytes = vertices * 4 * sizeof(std::uint32_t);
        const Buffer records = makeBuffer(recordBytes,
            VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT);
        std::memset(records.data, 0xff, recordBytes);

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
        auto rendering = structure<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
        rendering.renderArea = {{0, 0}, {16, 16}};
        rendering.layerCount = 1;
        CALL(CmdBeginRendering, command, &rendering);
        CALL(CmdBindPipeline, command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        CALL(CmdBindIndexBuffer, command, index.buffer, 0, VK_INDEX_TYPE_UINT8_EXT);
        const VkDeviceSize zero = 0;
        CALL(CmdBindTransformFeedbackBuffersEXT, command, 0, 1, &records.buffer, &zero,
            &recordBytes);
        CALL(CmdBeginTransformFeedbackEXT, command, 0, 0, nullptr, nullptr);
        if (form == Form::Multi) {
            CALL(CmdDrawMultiIndexedEXT, command, draws, infos.data(), 1, 0,
                sizeof(VkMultiDrawIndexedInfoEXT), nullptr);
        } else if (form == Form::Indirect) {
            CALL(CmdDrawIndexedIndirect, command, indirect.buffer, 0, draws,
                sizeof(VkDrawIndexedIndirectCommand));
        } else if (form == Form::IndirectCount) {
            CALL(CmdDrawIndexedIndirectCount, command, indirect.buffer, 0, count.buffer, 0,
                draws, sizeof(VkDrawIndexedIndirectCommand));
        } else {
            for (const VkDrawIndexedIndirectCommand& draw : commands)
                CALL(CmdDrawIndexed, command, draw.indexCount, draw.instanceCount,
                    draw.firstIndex, draw.vertexOffset, draw.firstInstance);
        }
        CALL(CmdEndTransformFeedbackEXT, command, 0, 0, nullptr, nullptr);
        CALL(CmdEndRendering, command);
        auto barrier = structure<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
        barrier.srcAccessMask = VK_ACCESS_TRANSFORM_FEEDBACK_WRITE_BIT_EXT;
        barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        CALL(CmdPipelineBarrier, command, VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT,
            VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
        CHECK(EndCommandBuffer, command);
        auto submit = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &command;
        CHECK(QueueSubmit, queue, 1, &submit, VK_NULL_HANDLE);
        CHECK(QueueWaitIdle, queue);

        std::vector<std::uint32_t> words(recordBytes / sizeof(std::uint32_t));
        std::memcpy(words.data(), records.data, recordBytes);
        CALL(FreeCommandBuffers, device, pool, 1, &command);
        destroy(records);
        destroy(count);
        destroy(indirect);
        destroy(index);
        return words;
    }
};

} // namespace

int main()
{
    // Each draw's indices are its own, so that a draw given another's
    // records other vertices.
    std::array<std::uint8_t, vertices> indices {};
    for (std::uint32_t draw = 0; draw < draws; ++draw) {
        for (std::uint32_t vertex = 0; vertex < verticesPerDraw; ++vertex)
            indices[draw * verticesPerDraw + vertex] = std::uint8_t(vertex * 37 + draw * 11);
    }

    Device device;
    bool same = true;
    const struct {
        Form form;
        const char* name;
    } forms[] = {
        {Form::Separate, "separate draws"},
        {Form::Multi, "multi-draw"},
        {Form::Indirect, "indirect multi-draw"},
        {Form::IndirectCount, "indirect count multi-draw"},
    };
    for (const auto& form : forms) {
        const std::vector<std::uint32_t> words = device.capture(form.form, indices);
        std::uint32_t wrong = 0;
        for (std::uint32_t at = 0; at < vertices; ++at) {
            const std::uint32_t draw = at / verticesPerDraw;
            const bool drawn = form.form != Form::IndirectCount || draw < countedDraws;
            const std::uint32_t id = form.form == Form::Separate ? 0 : draw;
            const std::uint32_t expected = drawn ? draw * vertexStep + indices[at] : untouched;
            const std::uint32_t tag = drawn ? 0x5a5a0000u | id : untouched;
            if (words[4 * at] == expected && words[4 * at + 2] == tag)
                continue;
            if (wrong++ == 0)
                std::printf("%s: draw %u vertex %u captured %u tag %08x, expected %u tag %08x\n",
                    form.name, draw, at % verticesPerDraw, words[4 * at], words[4 * at + 2],
                    expected, tag);
        }
        std::printf("%s: %u of %u records wrong\n", form.name, wrong, vertices);
        same = same && wrong == 0;
    }
    require(same, "a draw captured records its indices and draw number do not name");
    return 0;
}
