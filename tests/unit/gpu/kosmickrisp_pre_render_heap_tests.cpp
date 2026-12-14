// SPDX-License-Identifier: GPL-2.0-or-later

// A layered or multiview pass whose draw reads from the geometry heap: a strip
// that needs the last provoking vertex has its indices unrolled there, and an
// indirect draw of a vertex stage the driver runs as compute has its vertices
// there. A later draw of the same Vulkan command buffer whose unroll may run
// ahead of its encoder resets that heap in a command buffer it places in front
// of the current one, which must not be the one that still holds the layered
// draw: the layered draw would read the later draw's indices and leave pixels
// unwritten. A later pass that only loads its attachment begins its encoder
// after its first unroll is recorded.

#include "vulkan_draw_test.hpp"
#include "shaders/pre_render_heap_spirv.hpp"
#include "require.hpp"

#include <vulkan/vulkan_core.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>

namespace {

using uml::gpu::test::check;
using uml::gpu::test::instance_function;
using uml::gpu::test::memory_type;
using uml::gpu::test::structure;
using uml::testing::require;

constexpr std::uint32_t side = 64;
constexpr std::uint32_t layers = 6;
constexpr std::uint32_t layeredPixels = side * side * layers;
constexpr std::uint32_t pixels = side * side;

constexpr std::uint32_t viewMask = 3;
constexpr std::uint32_t views = 2;

// The first pass draws into the layers of one image, the second copies layer 0
// into another.
struct Scenario {
    const char* name;
    // Whether each pass's draws have a topology the driver unrolls.
    bool layeredUnrolls = true;
    bool laterUnrolls = true;
    bool multiview = false;
    // Two entries in one multi-draw, over the two halves of the target.
    bool multiDraw = false;
    // An indirect draw of a list, by a vertex stage that writes memory.
    bool indirectStore = false;
    // A pass before the layered one, so that the command buffer it begins in
    // already has an encoder.
    bool behindPass = false;
    std::uint32_t laterDraws = 1;
    VkAttachmentLoadOp layeredLoad = VK_ATTACHMENT_LOAD_OP_CLEAR;
    VkAttachmentLoadOp laterLoad = VK_ATTACHMENT_LOAD_OP_CLEAR;
};

struct Dependency {
    VkPipelineStageFlags2 stage;
    VkAccessFlags2 access;
};

// None of these lets an index or indirect read see earlier writes, which would
// keep a later unroll in order.
constexpr Dependency nothing{VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE};
constexpr Dependency transferWrite{
    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT};
constexpr Dependency transferRead{VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT};
constexpr Dependency colorWrite{
    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
constexpr Dependency sampledRead{
    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};

struct Image {
    VkImage image{};
    VkImageView view{};
};

struct Buffer {
    VkBuffer buffer{};
    void* mapped{};
};

struct Device {
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkQueue queue{};
    VkCommandPool pool{};
    VkCommandBuffer commands{};
    VkPhysicalDeviceMemoryProperties memory{};
    PFN_vkGetDeviceProcAddr getDevice{};
    VkDescriptorSetLayout setLayout{};
    VkDescriptorSet set{};
    VkPipelineLayout uploadLayout{};
    VkPipelineLayout sampleLayout{};
    Image layered;
    Image output;
    Buffer layeredRead;
    Buffer outputRead;
    Buffer indices;
    Buffer indirect;
    Buffer sums;
    VkDescriptorSetLayout storeSetLayout{};
    VkDescriptorSet storeSet{};
    VkPipelineLayout storeLayout{};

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
        createDevice();
        createImages();
        createSet();
        layeredRead = createBuffer(layeredPixels * sizeof(std::uint16_t));
        outputRead = createBuffer(pixels * sizeof(std::uint32_t));
        // A fan over the whole target, then its two halves. The halves name the
        // repeated corners, so that a layered draw that reads their indices in
        // place of its own, which count from its first vertex, picks others.
        constexpr std::array<std::uint16_t, 10> fan{0, 1, 2, 3, 4, 1, 5, 4, 5, 3};
        indices = createBuffer(sizeof(fan), VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
        std::memcpy(indices.mapped, fan.data(), sizeof(fan));
        constexpr VkDrawIndirectCommand list{6, layers, 0, 0};
        indirect = createBuffer(sizeof(list), VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
        std::memcpy(indirect.mapped, &list, sizeof(list));
        createStoreSet();

        auto poolInfo =
            structure<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        CHECK(CreateCommandPool, device, &poolInfo, nullptr, &pool);
        auto allocate =
            structure<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        allocate.commandPool = pool;
        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate.commandBufferCount = 1;
        CHECK(AllocateCommandBuffers, device, &allocate, &commands);
    }

    void createDevice() {
        auto multiDraw = structure<VkPhysicalDeviceMultiDrawFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTI_DRAW_FEATURES_EXT);
        multiDraw.multiDraw = VK_TRUE;
        auto provoking = structure<VkPhysicalDeviceProvokingVertexFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT);
        provoking.provokingVertexLast = VK_TRUE;
        provoking.pNext = &multiDraw;
        auto vulkan11 = structure<VkPhysicalDeviceVulkan11Features>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES);
        vulkan11.multiview = VK_TRUE;
        vulkan11.pNext = &provoking;
        auto vulkan12 = structure<VkPhysicalDeviceVulkan12Features>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
        vulkan12.shaderOutputLayer = VK_TRUE;
        vulkan12.pNext = &vulkan11;
        auto vulkan13 = structure<VkPhysicalDeviceVulkan13Features>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
        vulkan13.dynamicRendering = VK_TRUE;
        vulkan13.synchronization2 = VK_TRUE;
        vulkan13.pNext = &vulkan12;

        const std::array<const char*, 2> extensions{
            VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME, VK_EXT_MULTI_DRAW_EXTENSION_NAME};
        const float priority = 1.0f;
        auto queueInfo =
            structure<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        auto info = structure<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
        VkPhysicalDeviceFeatures features{};
        features.vertexPipelineStoresAndAtomics = VK_TRUE;
        info.pNext = &vulkan13;
        info.pEnabledFeatures = &features;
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

    VkDeviceMemory allocateMemory(
        const VkMemoryRequirements& requirements, VkMemoryPropertyFlags properties) {
        const auto type = memory_type(memory, requirements.memoryTypeBits, properties);
        require(type.has_value(), "no memory type");
        auto info = structure<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        info.allocationSize = requirements.size;
        info.memoryTypeIndex = *type;
        VkDeviceMemory result{};
        CHECK(AllocateMemory, device, &info, nullptr, &result);
        return result;
    }

    Image createImage(VkFormat format, std::uint32_t arrayLayers, VkImageUsageFlags usage) {
        Image result;
        auto info = structure<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {side, side, 1};
        info.mipLevels = 1;
        info.arrayLayers = arrayLayers;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = usage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
            VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        CHECK(CreateImage, device, &info, nullptr, &result.image);
        VkMemoryRequirements requirements{};
        CALL(GetImageMemoryRequirements, device, result.image, &requirements);
        CHECK(BindImageMemory, device, result.image,
            allocateMemory(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), 0);
        auto view = structure<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        view.image = result.image;
        view.viewType = arrayLayers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        view.format = format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, arrayLayers};
        CHECK(CreateImageView, device, &view, nullptr, &result.view);
        return result;
    }

    void createImages() {
        layered = createImage(VK_FORMAT_R16_UINT, layers, VK_IMAGE_USAGE_SAMPLED_BIT);
        output = createImage(VK_FORMAT_R32_UINT, 1, 0);
    }

    Buffer createBuffer(
        VkDeviceSize size, VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT) {
        Buffer result;
        auto info = structure<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        info.size = size;
        info.usage = usage;
        CHECK(CreateBuffer, device, &info, nullptr, &result.buffer);
        VkMemoryRequirements requirements{};
        CALL(GetBufferMemoryRequirements, device, result.buffer, &requirements);
        const auto backing = allocateMemory(requirements,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        CHECK(BindBufferMemory, device, result.buffer, backing, 0);
        CHECK(MapMemory, device, backing, 0, size, 0, &result.mapped);
        return result;
    }

    void createSet() {
        const VkDescriptorSetLayoutBinding binding{
            0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        auto layout = structure<VkDescriptorSetLayoutCreateInfo>(
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        layout.bindingCount = 1;
        layout.pBindings = &binding;
        CHECK(CreateDescriptorSetLayout, device, &layout, nullptr, &setLayout);
        const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1};
        auto poolInfo =
            structure<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &size;
        VkDescriptorPool descriptors{};
        CHECK(CreateDescriptorPool, device, &poolInfo, nullptr, &descriptors);
        auto allocate =
            structure<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
        allocate.descriptorPool = descriptors;
        allocate.descriptorSetCount = 1;
        allocate.pSetLayouts = &setLayout;
        CHECK(AllocateDescriptorSets, device, &allocate, &set);
        const VkDescriptorImageInfo image{
            VK_NULL_HANDLE, layered.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        auto write = structure<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        write.dstSet = set;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        write.pImageInfo = &image;
        CALL(UpdateDescriptorSets, device, 1, &write, 0, nullptr);

        auto plain =
            structure<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        CHECK(CreatePipelineLayout, device, &plain, nullptr, &uploadLayout);
        plain.setLayoutCount = 1;
        plain.pSetLayouts = &setLayout;
        CHECK(CreatePipelineLayout, device, &plain, nullptr, &sampleLayout);
    }

    void createStoreSet() {
        sums = createBuffer(64 * sizeof(std::uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        const VkDescriptorSetLayoutBinding binding{
            0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
        auto layout = structure<VkDescriptorSetLayoutCreateInfo>(
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        layout.bindingCount = 1;
        layout.pBindings = &binding;
        CHECK(CreateDescriptorSetLayout, device, &layout, nullptr, &storeSetLayout);
        const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
        auto poolInfo =
            structure<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &size;
        VkDescriptorPool descriptors{};
        CHECK(CreateDescriptorPool, device, &poolInfo, nullptr, &descriptors);
        auto allocate =
            structure<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
        allocate.descriptorPool = descriptors;
        allocate.descriptorSetCount = 1;
        allocate.pSetLayouts = &storeSetLayout;
        CHECK(AllocateDescriptorSets, device, &allocate, &storeSet);
        const VkDescriptorBufferInfo buffer{sums.buffer, 0, VK_WHOLE_SIZE};
        auto write = structure<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        write.dstSet = storeSet;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        write.pBufferInfo = &buffer;
        CALL(UpdateDescriptorSets, device, 1, &write, 0, nullptr);
        auto plain =
            structure<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        plain.setLayoutCount = 1;
        plain.pSetLayouts = &storeSetLayout;
        CHECK(CreatePipelineLayout, device, &plain, nullptr, &storeLayout);
    }

    template <std::size_t VertexWords, std::size_t FragmentWords>
    VkPipeline createPipeline(const std::array<std::uint32_t, VertexWords>& vertex,
        const std::array<std::uint32_t, FragmentWords>& fragment, VkPipelineLayout layout,
        VkFormat format, VkPrimitiveTopology topology, VkProvokingVertexModeEXT provokingMode,
        std::uint32_t pipelineViews = 0) {
        std::array<VkShaderModule, 2> modules{};
        auto module =
            structure<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        module.codeSize = VertexWords * sizeof(std::uint32_t);
        module.pCode = vertex.data();
        CHECK(CreateShaderModule, device, &module, nullptr, &modules[0]);
        module.codeSize = FragmentWords * sizeof(std::uint32_t);
        module.pCode = fragment.data();
        CHECK(CreateShaderModule, device, &module, nullptr, &modules[1]);
        std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
        for (std::size_t i = 0; i < stages.size(); ++i) {
            stages[i] = structure<VkPipelineShaderStageCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
            stages[i].stage = i == 0 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[i].module = modules[i];
            stages[i].pName = "main";
        }
        auto input = structure<VkPipelineVertexInputStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
        auto assembly = structure<VkPipelineInputAssemblyStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
        assembly.topology = topology;
        const VkViewport viewport{0, 0, float(side), float(side), 0, 1};
        const VkRect2D scissor{{0, 0}, {side, side}};
        auto viewports = structure<VkPipelineViewportStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
        viewports.viewportCount = 1;
        viewports.pViewports = &viewport;
        viewports.scissorCount = 1;
        viewports.pScissors = &scissor;
        auto provoking = structure<VkPipelineRasterizationProvokingVertexStateCreateInfoEXT>(
            VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT);
        provoking.provokingVertexMode = provokingMode;
        auto raster = structure<VkPipelineRasterizationStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
        raster.pNext = &provoking;
        raster.lineWidth = 1.0f;
        auto multisample = structure<VkPipelineMultisampleStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState attachment{};
        attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT;
        auto blend = structure<VkPipelineColorBlendStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
        blend.attachmentCount = 1;
        blend.pAttachments = &attachment;
        auto rendering = structure<VkPipelineRenderingCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
        rendering.viewMask = pipelineViews;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &format;
        auto info = structure<VkGraphicsPipelineCreateInfo>(
            VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
        info.pNext = &rendering;
        info.stageCount = std::uint32_t(stages.size());
        info.pStages = stages.data();
        info.pVertexInputState = &input;
        info.pInputAssemblyState = &assembly;
        info.pViewportState = &viewports;
        info.pRasterizationState = &raster;
        info.pMultisampleState = &multisample;
        info.pColorBlendState = &blend;
        info.layout = layout;
        VkPipeline pipeline{};
        CHECK(CreateGraphicsPipelines, device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
        return pipeline;
    }

    void begin() {
        CHECK(ResetCommandBuffer, commands, 0);
        auto info =
            structure<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
        CHECK(BeginCommandBuffer, commands, &info);
    }

    void submit() {
        CHECK(EndCommandBuffer, commands);
        auto info = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        info.commandBufferCount = 1;
        info.pCommandBuffers = &commands;
        CHECK(QueueSubmit, queue, 1, &info, VK_NULL_HANDLE);
        CHECK(QueueWaitIdle, queue);
    }

    void transition(const Image& image, VkImageLayout from, VkImageLayout to, Dependency source,
        Dependency destination) {
        auto barrier = structure<VkImageMemoryBarrier2>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2);
        barrier.srcStageMask = source.stage;
        barrier.srcAccessMask = source.access;
        barrier.dstStageMask = destination.stage;
        barrier.dstAccessMask = destination.access;
        barrier.oldLayout = from;
        barrier.newLayout = to;
        barrier.image = image.image;
        barrier.subresourceRange = {
            VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        auto dependency = structure<VkDependencyInfo>(VK_STRUCTURE_TYPE_DEPENDENCY_INFO);
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        CALL(CmdPipelineBarrier2, commands, &dependency);
    }

    void beginPass(const Image& image, std::uint32_t passLayers, std::uint32_t passViews,
        VkAttachmentLoadOp load, VkPipeline pipeline) {
        auto color =
            structure<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        color.imageView = image.view;
        color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.loadOp = load;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        auto rendering = structure<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
        rendering.renderArea = {{0, 0}, {side, side}};
        rendering.layerCount = passLayers;
        rendering.viewMask = passViews;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &color;
        CALL(CmdBeginRendering, commands, &rendering);
        CALL(CmdBindPipeline, commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    }

    void layeredPass(const Scenario& scenario, VkPipeline pipeline) {
        const std::uint32_t instances = scenario.multiview ? 1 : layers;
        const std::uint32_t vertices = scenario.layeredUnrolls ? 4 : 6;
        beginPass(layered, scenario.multiview ? 1 : layers, scenario.multiview ? viewMask : 0,
            scenario.layeredLoad, pipeline);
        if (scenario.indirectStore) {
            CALL(CmdBindDescriptorSets, commands, VK_PIPELINE_BIND_POINT_GRAPHICS, storeLayout, 0,
                1, &storeSet, 0, nullptr);
            CALL(CmdDrawIndirect, commands, indirect.buffer, 0, 1, sizeof(VkDrawIndirectCommand));
        } else if (scenario.multiDraw) {
            // The strip's two triangles. The second starts at the first vertex,
            // so that the later pass's indices, read in its place, would pick
            // other corners.
            const std::array<VkMultiDrawInfoEXT, 2> entries{{{1, 3}, {0, 3}}};
            CALL(CmdDrawMultiEXT, commands, std::uint32_t(entries.size()), entries.data(),
                instances, 0, sizeof(VkMultiDrawInfoEXT));
        } else {
            CALL(CmdDraw, commands, vertices, instances, 0, 0);
        }
        CALL(CmdEndRendering, commands);
    }

    void laterPass(const Scenario& scenario, VkPipeline pipeline) {
        beginPass(output, 1, 0, scenario.laterLoad, pipeline);
        CALL(CmdBindDescriptorSets, commands, VK_PIPELINE_BIND_POINT_GRAPHICS, sampleLayout, 0, 1,
            &set, 0, nullptr);
        if (scenario.laterUnrolls) {
            CALL(CmdBindIndexBuffer, commands, indices.buffer, 0, VK_INDEX_TYPE_UINT16);
            // One draw covers the target; several take turns at its two halves.
            if (scenario.laterDraws == 1)
                CALL(CmdDrawIndexed, commands, 4, 1, 0, 0, 0);
            else
                for (std::uint32_t i = 0; i < scenario.laterDraws; ++i)
                    CALL(CmdDrawIndexed, commands, 3, 1, i % 2 != 0 ? 7 : 4, 0, 0);
        } else {
            CALL(CmdDraw, commands, 6, 1, 0, 0);
        }
        CALL(CmdEndRendering, commands);
    }

    void copyBack(const Image& image, std::uint32_t arrayLayers, const Buffer& buffer) {
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, arrayLayers};
        region.imageExtent = {side, side, 1};
        CALL(CmdCopyImageToBuffer, commands, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            buffer.buffer, 1, &region);
    }

    // Returns the pixels of both images that differ from what the draws write.
    std::uint32_t run(const Scenario& scenario) {
        const auto topology = scenario.layeredUnrolls ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP
                                                      : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        const auto provokingMode = scenario.layeredUnrolls
            ? VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT
            : VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT;
        const auto first = scenario.indirectStore
            ? createPipeline(pre_render_heap_store_vertex, pre_render_heap_upload_fragment,
                  storeLayout, VK_FORMAT_R16_UINT, topology, provokingMode)
            : scenario.multiview
            ? createPipeline(pre_render_heap_views_vertex, pre_render_heap_upload_fragment,
                  uploadLayout, VK_FORMAT_R16_UINT, topology, provokingMode, viewMask)
            : createPipeline(pre_render_heap_upload_vertex, pre_render_heap_upload_fragment,
                  uploadLayout, VK_FORMAT_R16_UINT, topology, provokingMode);
        const auto second = createPipeline(pre_render_heap_sample_vertex,
            pre_render_heap_sample_fragment, sampleLayout, VK_FORMAT_R32_UINT,
            scenario.laterUnrolls ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN
                                  : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
            VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT);

        // Both images start with values no draw writes.
        begin();
        const VkImageSubresourceRange whole{
            VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
        for (const Image* image : {&layered, &output}) {
            transition(*image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                nothing, transferWrite);
            VkClearColorValue stale{};
            stale.uint32[0] = 0xcafeu;
            CALL(CmdClearColorImage, commands, image->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                &stale, 1, &whole);
            transition(*image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, transferWrite, colorWrite);
        }
        submit();

        begin();
        if (scenario.behindPass) {
            beginPass(output, 1, 0, VK_ATTACHMENT_LOAD_OP_CLEAR, second);
            CALL(CmdEndRendering, commands);
            transition(output, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, colorWrite, colorWrite);
        }
        layeredPass(scenario, first);
        transition(layered, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, colorWrite, sampledRead);
        laterPass(scenario, second);
        transition(layered, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sampledRead, transferRead);
        transition(output, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, colorWrite, transferRead);
        copyBack(layered, layers, layeredRead);
        copyBack(output, 1, outputRead);
        submit();

        const auto* layerValues = static_cast<const std::uint16_t*>(layeredRead.mapped);
        const auto* outputValues = static_cast<const std::uint32_t*>(outputRead.mapped);
        std::uint32_t layerWrong = 0;
        std::uint32_t outputWrong = 0;
        const std::uint32_t drawn = scenario.multiview ? views * pixels : layeredPixels;
        for (std::uint32_t i = 0; i < drawn; ++i) {
            const std::uint32_t expected =
                0x1000u + ((i / pixels) << 8) + (((i / side) % side & 15u) << 4) + (i % side & 15u);
            layerWrong += layerValues[i] != expected;
            if (i < pixels)
                outputWrong += outputValues[i] != expected;
        }
        std::printf("pre-render heap: %s: %u layer pixels and %u sampled pixels wrong\n",
            scenario.name, layerWrong, outputWrong);
        CALL(DestroyPipeline, device, first, nullptr);
        CALL(DestroyPipeline, device, second, nullptr);
        return layerWrong + outputWrong;
    }
};

} // namespace

int main() {
    try {
        constexpr auto load = VK_ATTACHMENT_LOAD_OP_LOAD;
        constexpr auto discard = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        constexpr std::array<Scenario, 13> scenarios{{
            {.name = "both unroll"},
            {.name = "both unroll, the later pass loads", .laterLoad = load},
            {.name = "only the layered pass unrolls", .laterUnrolls = false},
            {.name = "neither unrolls", .layeredUnrolls = false, .laterUnrolls = false},
            {.name = "only the later pass unrolls", .layeredUnrolls = false},
            {.name = "both unroll, the layered pass discards", .layeredLoad = discard},
            {.name = "a plain layered pass, then two loading draws",
                .layeredUnrolls = false,
                .laterDraws = 2,
                .laterLoad = load},
            {.name = "a layered multi-draw over two halves, then loading draws",
                .multiDraw = true,
                .laterDraws = 8,
                .laterLoad = load},
            {.name = "enough loading draws to split", .laterDraws = 30, .laterLoad = load},
            {.name = "both unroll, multiview", .multiview = true},
            {.name = "multiview, the later pass loads", .multiview = true, .laterLoad = load},
            {.name = "a loading layered pass behind another pass",
                .behindPass = true,
                .layeredLoad = load},
            {.name = "an indirect layered draw of a stage that writes memory",
                .layeredUnrolls = false,
                .indirectStore = true},
        }};
        Device device;
        std::uint32_t wrong = 0;
        for (const Scenario& scenario : scenarios)
            wrong += device.run(scenario);
        require(wrong == 0, "a draw read indices a later unroll had overwritten");
        std::puts("PASS pre-render heap");
        return 0;
    } catch (const std::exception& error) {
        std::printf("FAIL pre-render heap: %s\n", error.what());
        return 1;
    }
}
