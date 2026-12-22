// SPDX-License-Identifier: GPL-2.0-or-later

// The vertex and index ranges a command names by address. Beside a range inside
// a memory object, zink binds one that starts in front of the memory object it
// ends in (a client array with a signed offset) and one that starts past the end
// of a buffer and claims nearly 4 GiB (an offset past the end). Neither fails the
// command buffer, no vertex outside the memory object is fetched, and every
// range that would leave memory in another way is still refused by
// vkEndCommandBuffer. Neither a stride that the shader rounds down nor a sum
// that 32 bits do not hold moves a fetch out of the memory object. A load
// outside the memory object reads zero on this GPU like a vertex that is not
// fetched, so the test also runs under Metal's shader validation, which reports
// the load.

#include "shaders/legacy_vertex_input_spirv.hpp"
#include "vulkan_draw_test.hpp"

#include <vulkan/vulkan_core.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace {

using uml::gpu::test::check;
using uml::gpu::test::instance_function;
using uml::gpu::test::memory_type;
using uml::gpu::test::structure;
using uml::testing::require;

constexpr VkDeviceSize kObject = 65536;
// The words of a vertex buffer: word i is kFirstWord + i.
constexpr std::uint32_t kFirstWord = 0x1000;
constexpr std::uint32_t kWords = kObject / 4;
constexpr std::uint32_t kVertices = 4;

using Captured = std::array<std::uint32_t, kVertices>;

struct Binding {
    std::int64_t offset; // of the range from the start of the memory object
    VkDeviceSize size;
    std::uint32_t stride = 4;
    std::uint32_t attribute = 0;
};

// Zink's binding of a client array whose first vertex drawn is `first`.
constexpr Binding signedOffset(std::uint32_t first) {
    return {-4 * std::int64_t{first}, kObject + 4 * VkDeviceSize{first}};
}

// Zink's binding of a buffer at an offset `past` bytes beyond its end: what is
// left of the buffer, taken as a 32-bit number.
constexpr Binding pastEnd(std::uint32_t past) {
    return {static_cast<std::int64_t>(kObject + past), VkDeviceSize{0u - past}};
}

enum class Pipeline { robust, plain, fixed };

class Device {
public:
    // With `legacy`, the device takes legacy vertex attributes, and a stride
    // that is no multiple of the component is counted in bytes.
    explicit Device(bool legacy = false) {
        auto app = structure<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
        app.apiVersion = VK_API_VERSION_1_4;
        auto info = structure<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
        info.pApplicationInfo = &app;
        check(instance_function<PFN_vkCreateInstance>(nullptr, "vkCreateInstance")(
                  &info, nullptr, &instance_),
            "create instance");
        std::uint32_t count = 1;
        check(instance_function<PFN_vkEnumeratePhysicalDevices>(
                  instance_, "vkEnumeratePhysicalDevices")(instance_, &count, &physical_),
            "physical device");
        instance_function<PFN_vkGetPhysicalDeviceMemoryProperties>(
            instance_, "vkGetPhysicalDeviceMemoryProperties")(physical_, &memory_);

        auto robustness2 = structure<VkPhysicalDeviceRobustness2FeaturesKHR>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_KHR);
        robustness2.robustBufferAccess2 = VK_TRUE;
        auto vertexInput = structure<VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT);
        vertexInput.pNext = &robustness2;
        vertexInput.vertexInputDynamicState = VK_TRUE;
        auto feedback = structure<VkPhysicalDeviceTransformFeedbackFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT);
        feedback.pNext = &vertexInput;
        feedback.transformFeedback = VK_TRUE;
        auto legacyAttributes = structure<VkPhysicalDeviceLegacyVertexAttributesFeaturesEXT>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LEGACY_VERTEX_ATTRIBUTES_FEATURES_EXT);
        legacyAttributes.pNext = &feedback;
        legacyAttributes.legacyVertexAttributes = VK_TRUE;
        auto commands = structure<VkPhysicalDeviceDeviceAddressCommandsFeaturesKHR>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_ADDRESS_COMMANDS_FEATURES_KHR);
        commands.pNext = legacy ? static_cast<void*>(&legacyAttributes) : &feedback;
        commands.deviceAddressCommands = VK_TRUE;
        auto vulkan14 = structure<VkPhysicalDeviceVulkan14Features>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES);
        vulkan14.pNext = &commands;
        vulkan14.pipelineRobustness = VK_TRUE;
        auto vulkan13 = structure<VkPhysicalDeviceVulkan13Features>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
        vulkan13.pNext = &vulkan14;
        vulkan13.dynamicRendering = VK_TRUE;
        auto vulkan12 = structure<VkPhysicalDeviceVulkan12Features>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
        vulkan12.pNext = &vulkan13;
        vulkan12.bufferDeviceAddress = VK_TRUE;
        auto features =
            structure<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
        features.pNext = &vulkan12;
        features.features.robustBufferAccess = VK_TRUE;

        std::vector<const char*> extensions{VK_KHR_DEVICE_ADDRESS_COMMANDS_EXTENSION_NAME,
            VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME,
            VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME, VK_KHR_ROBUSTNESS_2_EXTENSION_NAME};
        if (legacy)
            extensions.push_back(VK_EXT_LEGACY_VERTEX_ATTRIBUTES_EXTENSION_NAME);
        const float priority = 1;
        auto queueInfo =
            structure<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        auto deviceInfo = structure<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
        deviceInfo.pNext = &features;
        deviceInfo.queueCreateInfoCount = 1;
        deviceInfo.pQueueCreateInfos = &queueInfo;
        deviceInfo.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
        deviceInfo.ppEnabledExtensionNames = extensions.data();
        check(instance_function<PFN_vkCreateDevice>(instance_, "vkCreateDevice")(
                  physical_, &deviceInfo, nullptr, &device_),
            "create device");
        getDevice_ = instance_function<PFN_vkGetDeviceProcAddr>(instance_, "vkGetDeviceProcAddr");
        function<PFN_vkGetDeviceQueue>("vkGetDeviceQueue")(device_, 0, 0, &queue_);
        auto poolInfo =
            structure<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        check(function<PFN_vkCreateCommandPool>("vkCreateCommandPool")(
                  device_, &poolInfo, nullptr, &pool_),
            "create command pool");
        auto allocate =
            structure<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        allocate.commandPool = pool_;
        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate.commandBufferCount = 1;
        check(function<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers")(
                  device_, &allocate, &command_),
            "allocate command buffer");
        makeBuffers();
        view_ = makeAttachment(4, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT).view;
        makePipelines();
    }

    // Draws kVertices points from `first` (by the indices of `indices`, when one
    // is named) with the binding and returns the vertex shader's inputs.
    Captured draws(Pipeline pipeline, const Binding& binding, std::uint32_t first,
        const std::string& what, const Binding* indices = nullptr, bool clear = false) {
        std::memset(feedbackWords_, 0xaa, sizeof(Captured));
        const VkResult ended = record([&](VkCommandBuffer cmd) {
            auto color =
                structure<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
            color.imageView = view_;
            color.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            color.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            auto rendering = structure<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
            rendering.renderArea.extent = {4, 4};
            rendering.layerCount = 1;
            rendering.colorAttachmentCount = 1;
            rendering.pColorAttachments = &color;
            function<PFN_vkCmdBeginRendering>("vkCmdBeginRendering")(cmd, &rendering);
            function<PFN_vkCmdBindPipeline>("vkCmdBindPipeline")(
                cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_[static_cast<int>(pipeline)]);
            if (pipeline != Pipeline::fixed) {
                auto description = structure<VkVertexInputBindingDescription2EXT>(
                    VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT);
                description.stride = binding.stride;
                description.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
                description.divisor = 1;
                auto attribute = structure<VkVertexInputAttributeDescription2EXT>(
                    VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT);
                attribute.format = VK_FORMAT_R32_UINT;
                attribute.offset = binding.attribute;
                function<PFN_vkCmdSetVertexInputEXT>("vkCmdSetVertexInputEXT")(
                    cmd, 1, &description, 1, &attribute);
            }
            bindVertices(cmd, binding);
            if (indices)
                bindIndices(cmd, *indices);
            if (clear) {
                // A draw of the driver's own replaces the binding and puts it
                // back.
                VkClearAttachment attachment{};
                attachment.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                const VkClearRect rectangle{{{0, 0}, {4, 4}}, 0, 1};
                function<PFN_vkCmdClearAttachments>("vkCmdClearAttachments")(
                    cmd, 1, &attachment, 1, &rectangle);
            }
            const VkDeviceSize zero = 0;
            const VkDeviceSize captured = sizeof(Captured);
            function<PFN_vkCmdBindTransformFeedbackBuffersEXT>(
                "vkCmdBindTransformFeedbackBuffersEXT")(cmd, 0, 1, &feedback_, &zero, &captured);
            function<PFN_vkCmdBeginTransformFeedbackEXT>("vkCmdBeginTransformFeedbackEXT")(
                cmd, 0, 0, nullptr, nullptr);
            if (indices)
                function<PFN_vkCmdDrawIndexed>("vkCmdDrawIndexed")(cmd, kVertices, 1, 0, 0, 0);
            else
                function<PFN_vkCmdDraw>("vkCmdDraw")(cmd, kVertices, 1, first, 0);
            function<PFN_vkCmdEndTransformFeedbackEXT>("vkCmdEndTransformFeedbackEXT")(
                cmd, 0, 0, nullptr, nullptr);
            function<PFN_vkCmdEndRendering>("vkCmdEndRendering")(cmd);
            auto done = structure<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
            done.srcAccessMask = VK_ACCESS_TRANSFORM_FEEDBACK_WRITE_BIT_EXT;
            done.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            function<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier")(cmd,
                VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                &done, 0, nullptr, 0, nullptr);
        });
        require(ended == VK_SUCCESS,
            what + ": the command buffer failed (" + std::to_string(ended) + ")");
        submit();
        Captured result{};
        std::memcpy(result.data(), feedbackWords_, sizeof(result));
        return result;
    }

    void expects(Pipeline pipeline, const Binding& binding, std::uint32_t first,
        const Captured& expected, const std::string& what, const Binding* indices = nullptr,
        bool clear = false) {
        const Captured result = draws(pipeline, binding, first, what, indices, clear);
        std::string found;
        for (const std::uint32_t word : result)
            found += " " + std::to_string(word);
        require(result == expected, what + ": fetched" + found);
        ++drawn_;
    }

    // A binding that would leave memory fails the command buffer.
    void refuses(
        const Binding& binding, bool index, const std::string& what, VkDeviceAddress base = 0) {
        const VkResult ended = record([&](VkCommandBuffer cmd) {
            if (index)
                bindIndices(cmd, binding, base);
            else
                bindVertices(cmd, binding, base);
        });
        require(ended != VK_SUCCESS, what + ": a range that leaves memory was accepted");
        ++refused_;
    }

    // The same kind of signed offset through Metal's own vertex fetch, which
    // a pipeline with a static input state and no robustness takes when nothing
    // is captured. The shader colours the point of vertex 1 by the word it
    // reads, which is here the first one of the memory object.
    void fetchesByMetal() {
        const Buffer source = makeBuffer(kObject, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
        source.words[0] = 65535;
        for (std::uint32_t i = 1; i < kWords; ++i)
            source.words[i] = kFirstWord + i;
        constexpr std::uint32_t side = 64;
        const Buffer pixels = makeBuffer(side * side * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const Attachment target = makeAttachment(
            side, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        const VkPipeline pipeline = makeMetalPipeline(side);

        const VkResult ended = record([&](VkCommandBuffer cmd) {
            auto color =
                structure<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
            color.imageView = target.view;
            color.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            auto rendering = structure<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
            rendering.renderArea.extent = {side, side};
            rendering.layerCount = 1;
            rendering.colorAttachmentCount = 1;
            rendering.pColorAttachments = &color;
            function<PFN_vkCmdBeginRendering>("vkCmdBeginRendering")(cmd, &rendering);
            function<PFN_vkCmdBindPipeline>("vkCmdBindPipeline")(
                cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            bindVertices(cmd, {-4, kObject + 4}, source.address);
            function<PFN_vkCmdDraw>("vkCmdDraw")(cmd, 1, 1, 1, 0);
            function<PFN_vkCmdEndRendering>("vkCmdEndRendering")(cmd);
            auto drawn = structure<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
            drawn.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            drawn.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            function<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier")(cmd,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1,
                &drawn, 0, nullptr, 0, nullptr);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {side, side, 1};
            function<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(
                cmd, target.image, VK_IMAGE_LAYOUT_GENERAL, pixels.buffer, 1, &region);
            auto copied = structure<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
            copied.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            copied.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            function<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier")(cmd,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &copied, 0,
                nullptr, 0, nullptr);
        });
        require(ended == VK_SUCCESS, "Metal's fetch: the command buffer failed");
        submit();
        // The point is at (56, 4), and red says which word the shader read.
        std::uint32_t pixel = 0;
        std::memcpy(&pixel, pixels.words + 4 * side + 56, sizeof(pixel));
        require(pixel == 0xff80bfbfu, "Metal's fetch: the pixel is " + std::to_string(pixel));
        ++drawn_;
    }

    [[nodiscard]] VkDeviceAddress address() const {
        return address_;
    }
    [[nodiscard]] std::uint32_t drawn() const {
        return drawn_;
    }
    [[nodiscard]] std::uint32_t refused() const {
        return refused_;
    }

private:
    template <typename T> T function(const char* name) const {
        const auto result = reinterpret_cast<T>(getDevice_(device_, name));
        require(result != nullptr, name);
        return result;
    }

    void bindVertices(VkCommandBuffer cmd, const Binding& binding, VkDeviceAddress base = 0) {
        auto info =
            structure<VkBindVertexBuffer3InfoKHR>(VK_STRUCTURE_TYPE_BIND_VERTEX_BUFFER_3_INFO_KHR);
        info.addressRange = {
            (base ? base : address_) + static_cast<VkDeviceAddress>(binding.offset), binding.size,
            binding.stride};
        function<PFN_vkCmdBindVertexBuffers3KHR>("vkCmdBindVertexBuffers3KHR")(cmd, 0, 1, &info);
    }

    void bindIndices(VkCommandBuffer cmd, const Binding& binding, VkDeviceAddress base = 0) {
        auto info =
            structure<VkBindIndexBuffer3InfoKHR>(VK_STRUCTURE_TYPE_BIND_INDEX_BUFFER_3_INFO_KHR);
        info.addressRange = {
            (base ? base : address_) + static_cast<VkDeviceAddress>(binding.offset), binding.size};
        info.indexType = VK_INDEX_TYPE_UINT32;
        function<PFN_vkCmdBindIndexBuffer3KHR>("vkCmdBindIndexBuffer3KHR")(cmd, &info);
    }

    struct Attachment {
        VkImage image{};
        VkImageView view{};
    };

    struct Buffer {
        VkBuffer buffer{};
        VkDeviceMemory memory{};
        VkDeviceAddress address{};
        std::uint32_t* words{};
    };

    Buffer makeBuffer(VkDeviceSize size, VkBufferUsageFlags usage) {
        Buffer result;
        auto info = structure<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        info.size = size;
        info.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        check(
            function<PFN_vkCreateBuffer>("vkCreateBuffer")(device_, &info, nullptr, &result.buffer),
            "create buffer");
        VkMemoryRequirements requirements{};
        function<PFN_vkGetBufferMemoryRequirements>("vkGetBufferMemoryRequirements")(
            device_, result.buffer, &requirements);
        auto flags =
            structure<VkMemoryAllocateFlagsInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO);
        flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
        auto allocation = structure<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        allocation.pNext = &flags;
        allocation.allocationSize = requirements.size;
        const auto type = memory_type(memory_, requirements.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        require(type.has_value(), "no host memory");
        allocation.memoryTypeIndex = *type;
        check(function<PFN_vkAllocateMemory>("vkAllocateMemory")(
                  device_, &allocation, nullptr, &result.memory),
            "allocate memory");
        check(function<PFN_vkBindBufferMemory>("vkBindBufferMemory")(
                  device_, result.buffer, result.memory, 0),
            "bind buffer memory");
        auto address =
            structure<VkBufferDeviceAddressInfo>(VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO);
        address.buffer = result.buffer;
        result.address =
            function<PFN_vkGetBufferDeviceAddress>("vkGetBufferDeviceAddress")(device_, &address);
        void* mapped = nullptr;
        check(function<PFN_vkMapMemory>("vkMapMemory")(
                  device_, result.memory, 0, VK_WHOLE_SIZE, 0, &mapped),
            "map memory");
        result.words = static_cast<std::uint32_t*>(mapped);
        return result;
    }

    void makeBuffers() {
        const Buffer vertices = makeBuffer(
            kObject, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
        for (std::uint32_t i = 0; i < kWords; ++i)
            vertices.words[i] = kFirstWord + i;
        address_ = vertices.address;

        const Buffer captured = makeBuffer(4096, VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT);
        feedback_ = captured.buffer;
        feedbackWords_ = captured.words;
    }

    Attachment makeAttachment(std::uint32_t side, VkImageUsageFlags usage) {
        Attachment result;
        auto info = structure<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = VK_FORMAT_R8G8B8A8_UNORM;
        info.extent = {side, side, 1};
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.usage = usage;
        check(function<PFN_vkCreateImage>("vkCreateImage")(device_, &info, nullptr, &result.image),
            "create image");
        VkMemoryRequirements requirements{};
        function<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements")(
            device_, result.image, &requirements);
        auto allocation = structure<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        allocation.allocationSize = requirements.size;
        const auto type = memory_type(memory_, requirements.memoryTypeBits, 0);
        require(type.has_value(), "no image memory");
        allocation.memoryTypeIndex = *type;
        VkDeviceMemory memory{};
        check(function<PFN_vkAllocateMemory>("vkAllocateMemory")(
                  device_, &allocation, nullptr, &memory),
            "allocate image memory");
        check(
            function<PFN_vkBindImageMemory>("vkBindImageMemory")(device_, result.image, memory, 0),
            "bind image memory");
        auto view = structure<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        view.image = result.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = info.format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        check(function<PFN_vkCreateImageView>("vkCreateImageView")(
                  device_, &view, nullptr, &result.view),
            "create image view");
        return result;
    }

    VkShaderModule makeShader(std::span<const std::uint32_t> code) {
        auto info =
            structure<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        info.codeSize = code.size_bytes();
        info.pCode = code.data();
        VkShaderModule module{};
        check(function<PFN_vkCreateShaderModule>("vkCreateShaderModule")(
                  device_, &info, nullptr, &module),
            "create shader");
        return module;
    }

    // Draws into a `side` by `side` image, with a static input state and no
    // robustness.
    VkPipeline makeMetalPipeline(std::uint32_t side) {
        std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
        for (auto& stage : stages) {
            stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stage.pName = "main";
        }
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = makeShader(legacy_vertex);
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = makeShader(legacy_fragment);
        const VkVertexInputBindingDescription binding{0, 4, VK_VERTEX_INPUT_RATE_VERTEX};
        const VkVertexInputAttributeDescription attribute{0, 0, VK_FORMAT_R32_UINT, 0};
        auto vertex = structure<VkPipelineVertexInputStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
        vertex.vertexBindingDescriptionCount = 1;
        vertex.pVertexBindingDescriptions = &binding;
        vertex.vertexAttributeDescriptionCount = 1;
        vertex.pVertexAttributeDescriptions = &attribute;
        auto assembly = structure<VkPipelineInputAssemblyStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        // The height puts the shader's point in the middle of row 4.
        const VkViewport viewport{0, 0, static_cast<float>(side), 8, 0, 1};
        const VkRect2D scissor{{0, 0}, {side, side}};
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
        VkPipelineColorBlendAttachmentState written{};
        written.colorWriteMask = 0xf;
        auto blend = structure<VkPipelineColorBlendStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
        blend.attachmentCount = 1;
        blend.pAttachments = &written;
        auto robustness = structure<VkPipelineRobustnessCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO);
        robustness.vertexInputs = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED;
        const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
        auto rendering = structure<VkPipelineRenderingCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &format;
        robustness.pNext = &rendering;
        auto info = structure<VkGraphicsPipelineCreateInfo>(
            VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
        info.pNext = &robustness;
        info.stageCount = stages.size();
        info.pStages = stages.data();
        info.pVertexInputState = &vertex;
        info.pInputAssemblyState = &assembly;
        info.pViewportState = &viewports;
        info.pRasterizationState = &raster;
        info.pMultisampleState = &samples;
        info.pColorBlendState = &blend;
        info.layout = layout_;
        VkPipeline pipeline{};
        check(function<PFN_vkCreateGraphicsPipelines>("vkCreateGraphicsPipelines")(
                  device_, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline),
            "create pipeline");
        return pipeline;
    }

    void makePipelines() {
        const VkShaderModule shader = makeShader(legacy_capture);
        auto layoutInfo =
            structure<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        check(function<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout")(
                  device_, &layoutInfo, nullptr, &layout_),
            "create layout");

        for (const Pipeline pipeline : {Pipeline::robust, Pipeline::plain, Pipeline::fixed}) {
            auto stage = structure<VkPipelineShaderStageCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
            stage.stage = VK_SHADER_STAGE_VERTEX_BIT;
            stage.module = shader;
            stage.pName = "main";
            const VkVertexInputBindingDescription binding{0, 4, VK_VERTEX_INPUT_RATE_VERTEX};
            const VkVertexInputAttributeDescription attribute{0, 0, VK_FORMAT_R32_UINT, 0};
            auto vertex = structure<VkPipelineVertexInputStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
            vertex.vertexBindingDescriptionCount = 1;
            vertex.pVertexBindingDescriptions = &binding;
            vertex.vertexAttributeDescriptionCount = 1;
            vertex.pVertexAttributeDescriptions = &attribute;
            auto assembly = structure<VkPipelineInputAssemblyStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
            assembly.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
            auto raster = structure<VkPipelineRasterizationStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
            raster.rasterizerDiscardEnable = VK_TRUE;
            raster.lineWidth = 1;
            const VkDynamicState dynamic = VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;
            auto dynamicInfo = structure<VkPipelineDynamicStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
            dynamicInfo.dynamicStateCount = pipeline == Pipeline::fixed ? 0 : 1;
            dynamicInfo.pDynamicStates = &dynamic;
            auto robustness = structure<VkPipelineRobustnessCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO);
            robustness.vertexInputs = pipeline == Pipeline::robust
                ? VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DEVICE_DEFAULT
                : VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED;
            const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
            auto rendering = structure<VkPipelineRenderingCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
            rendering.colorAttachmentCount = 1;
            rendering.pColorAttachmentFormats = &format;
            robustness.pNext = &rendering;
            auto info = structure<VkGraphicsPipelineCreateInfo>(
                VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
            info.pNext = &robustness;
            info.stageCount = 1;
            info.pStages = &stage;
            info.pVertexInputState = &vertex;
            info.pInputAssemblyState = &assembly;
            info.pRasterizationState = &raster;
            info.pDynamicState = &dynamicInfo;
            info.layout = layout_;
            check(function<PFN_vkCreateGraphicsPipelines>("vkCreateGraphicsPipelines")(device_,
                      VK_NULL_HANDLE, 1, &info, nullptr, &pipelines_[static_cast<int>(pipeline)]),
                "create pipeline");
        }
    }

    VkResult record(const std::function<void(VkCommandBuffer)>& commands) {
        auto begin =
            structure<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
        check(function<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer")(command_, &begin),
            "begin command buffer");
        commands(command_);
        return function<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(command_);
    }

    void submit() {
        auto submission = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        submission.commandBufferCount = 1;
        submission.pCommandBuffers = &command_;
        check(function<PFN_vkQueueSubmit>("vkQueueSubmit")(queue_, 1, &submission, VK_NULL_HANDLE),
            "submit");
        check(function<PFN_vkQueueWaitIdle>("vkQueueWaitIdle")(queue_), "wait");
    }

    // The process ends with the objects: a failed check throws past them.
    VkInstance instance_{};
    VkPhysicalDevice physical_{};
    VkPhysicalDeviceMemoryProperties memory_{};
    VkDevice device_{};
    PFN_vkGetDeviceProcAddr getDevice_{};
    VkQueue queue_{};
    VkCommandPool pool_{};
    VkCommandBuffer command_{};
    VkDeviceAddress address_{};
    VkBuffer feedback_{};
    std::uint32_t* feedbackWords_{};
    VkImageView view_{};
    VkPipelineLayout layout_{};
    std::array<VkPipeline, 3> pipelines_{};
    std::uint32_t drawn_ = 0;
    std::uint32_t refused_ = 0;
};

constexpr std::uint32_t word(std::uint32_t index) {
    return kFirstWord + index;
}

// Zink's client arrays: the vertices a draw reads are in the memory object, the
// ones before the first are not fetched.
void signedOffsets(Device& device) {
    const Binding binding = signedOffset(4);
    for (const Pipeline pipeline : {Pipeline::robust, Pipeline::plain, Pipeline::fixed}) {
        device.expects(pipeline, binding, 4, {word(0), word(1), word(2), word(3)},
            "a signed offset, pipeline " + std::to_string(static_cast<int>(pipeline)));
    }
    device.expects(Pipeline::robust, binding, 0, {0, 0, 0, 0}, "vertices in front of the memory");
    device.expects(Pipeline::robust, binding, 2, {0, 0, word(0), word(1)}, "the first one inside");
    device.expects(Pipeline::robust, binding, kWords + 2,
        {word(kWords - 2), word(kWords - 1), 0, 0}, "past the end of a signed offset");
    // The first element in memory counts the attribute's offset, and is
    // rounded up to a whole one.
    Binding offset = binding;
    offset.attribute = 8;
    device.expects(Pipeline::robust, offset, 0, {0, 0, word(0), word(1)}, "an attribute offset");
    const Binding wide{-24, kObject + 24, 16};
    device.expects(
        Pipeline::robust, wide, 0, {0, 0, word(2), word(6)}, "a stride that the bytes split");
    // A stride of zero reads one element, in memory or not.
    const Binding one{-16, kObject + 16, 0, 32};
    for (const Pipeline pipeline : {Pipeline::robust, Pipeline::plain}) {
        device.expects(pipeline, one, 0, {word(4), word(4), word(4), word(4)},
            "a stride of zero, pipeline " + std::to_string(static_cast<int>(pipeline)));
    }
    const Binding none{-16, kObject + 16, 0, 8};
    device.expects(Pipeline::robust, none, 0, {0, 0, 0, 0}, "a stride of zero in front");
    // A range that the memory object holds no element of.
    const Binding ahead{-64, 66};
    device.expects(Pipeline::robust, ahead, 0, {0, 0, 0, 0}, "no element in memory");
    // The driver's own draws put the binding back as it was.
    device.expects(Pipeline::robust, binding, 2, {0, 0, word(0), word(1)},
        "a signed offset after a clear", nullptr, true);
}

// Zink's offsets past the end of a buffer: nothing is fetched.
void pastTheEnd(Device& device) {
    for (const std::uint32_t past : {0u + 4, 32u, 4096u}) {
        device.expects(Pipeline::robust, pastEnd(past), 0, {0, 0, 0, 0},
            "vertices " + std::to_string(past) + " bytes past the end");
    }
    // The draws here are put together by compute shaders, which read the first
    // index of a range that holds none at address 0. Nothing is there, and
    // Metal's shader validation reports the load, so this draw is left to the
    // run without it.
    if (std::getenv("MTL_SHADER_VALIDATION") == nullptr) {
        const Binding indices = pastEnd(16);
        device.expects(Pipeline::robust, {0, kObject}, 0, {word(0), word(0), word(0), word(0)},
            "indices past the end", &indices);
    }
}

// A stride that is no multiple of the component is rounded down by the shader,
// and the first element in memory is counted with what it rounds to.
void unalignedStrides(Device& device) {
    // Every element is then the first one, which lies in front of the memory.
    device.expects(Pipeline::robust, {-65536, kObject + 65536, 2}, 32768, {0, 0, 0, 0},
        "a stride that rounds to nothing");
    const Binding split{-16, kObject + 16, 6};
    device.expects(
        Pipeline::robust, split, 3, {0, word(0), word(1), word(2)}, "a stride that rounds down");
    // Counted with the stride as given, the first element would be one far in
    // front of the memory, where nothing is.
    constexpr std::int64_t four = std::int64_t{1} << 32;
    require(device.address() > static_cast<VkDeviceAddress>(four),
        "no room in front of the memory object");
    device.expects(Pipeline::robust, {64 - four, VkDeviceSize{four}, 6},
        static_cast<std::uint32_t>((four - 64) / 6) + 1, {0, 0, 0, 0},
        "a stride that rounds down, far in front");
    // Legacy attributes count the bytes of the stride.
    Device bytes(true);
    bytes.expects(Pipeline::robust, split, 2, {0, 0x10010000u, word(2), 0x10040000u},
        "a stride counted in bytes");
}

// Offsets and sizes whose sums 32 bits do not hold.
void beyond32Bits(Device& device) {
    Binding attribute{0, kObject};
    attribute.attribute = 0xfffffffcu;
    device.expects(Pipeline::robust, attribute, 0, {0, 0, 0, 0}, "an attribute offset near 4 GiB");
    Binding empty = pastEnd(16);
    empty.attribute = 0xfffffffcu;
    device.expects(
        Pipeline::robust, empty, 0, {0, 0, 0, 0}, "an attribute offset near 4 GiB of nothing");

    constexpr std::int64_t four = std::int64_t{1} << 32;
    require(device.address() > static_cast<VkDeviceAddress>(four) + 64,
        "no room in front of the memory object");
    constexpr std::uint32_t giga = 1u << 30; // the elements of 4 GiB
    device.expects(Pipeline::robust, {64 - four, VkDeviceSize{four}}, giga - 16,
        {word(0), word(1), word(2), word(3)}, "a range of 4 GiB");
    device.expects(Pipeline::robust, {-four - 60, VkDeviceSize{four} + 124}, giga + 15,
        {word(0), word(1), word(2), word(3)}, "more than 4 GiB in front");
    // A shader that counts bytes reaches no element so far in, and none of
    // them is fetched.
    Device bytes(true);
    require(bytes.address() > static_cast<VkDeviceAddress>(four) + 60,
        "no room in front of the memory object");
    const auto past = static_cast<std::uint32_t>((four + 60 + 5) / 6);
    bytes.expects(Pipeline::robust, {-four - 60, VkDeviceSize{four} + 124, 6}, past, {0, 0, 0, 0},
        "bytes counted past 32 bits");
}

void metalFetch(Device& device) {
    device.fetchesByMetal();
}

void refusedRanges(Device& device) {
    // Far enough from the vertex buffer's memory that no other object is there.
    constexpr VkDeviceSize far = VkDeviceSize{1} << 30;
    const auto away = static_cast<std::int64_t>(far);
    const auto size = static_cast<std::int64_t>(kObject);
    for (const bool index : {false, true}) {
        const std::string kind = index ? "index: " : "vertex: ";
        device.refuses({size - 4, far}, index, kind + "across the end of the memory");
        device.refuses({away, 64}, index, kind + "past every memory object");
        device.refuses({-16, far}, index, kind + "from in front to past the end");
        device.refuses({0, 0x1000}, index, kind + "no memory", 0x10000);
        device.refuses({0, 0xffffffe0u}, index, kind + "4 GiB past no memory", 0x10000);
    }
    // Indices have no signed offset.
    device.refuses({-16, kObject + 16}, true, "index: from in front");
}

} // namespace

// With no argument every scenario runs; with a scenario's name, that one alone.
int main(int argc, char** argv) {
    struct Scenario {
        const char* name;
        void (*run)(Device&);
    };
    constexpr Scenario scenarios[] = {
        {"signed-offsets", signedOffsets},
        {"past-the-end", pastTheEnd},
        {"unaligned-strides", unalignedStrides},
        {"beyond-32-bits", beyond32Bits},
        {"metal-fetch", metalFetch},
        {"refused", refusedRanges},
    };
    Device device;
    bool ran = false;
    for (const Scenario& scenario : scenarios) {
        if (argc > 1 && std::strcmp(argv[1], scenario.name) != 0)
            continue;
        ran = true;
        scenario.run(device);
        std::fprintf(stderr, "%s: ok, %u draws and %u refusals so far\n", scenario.name,
            device.drawn(), device.refused());
    }
    require(ran, "no scenario has the name given");
    return 0;
}
