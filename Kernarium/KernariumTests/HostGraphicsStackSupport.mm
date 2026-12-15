// SPDX-License-Identifier: GPL-2.0-or-later

#import "HostGraphicsStackSupport.h"

#include <TargetConditionals.h>

#if TARGET_OS_SIMULATOR

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include "../../tests/unit/gpu/shaders/partial_position_spirv.hpp"

#include <dlfcn.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

struct Failure : std::runtime_error {
    using std::runtime_error::runtime_error;
};

void require(bool condition, const std::string &what)
{
    if (!condition) {
        throw Failure(what);
    }
}

std::string number(uint64_t value)
{
    return std::to_string(value);
}

NSString *_Nullable report(const std::function<void()> &check)
{
    try {
        check();
    } catch (const Failure &failure) {
        return [NSString stringWithUTF8String:failure.what()];
    }
    return nil;
}

constexpr uint64_t linearModifier = 0;
/* A modifier no driver of this stack lists: vendor 1, value 1. */
constexpr uint64_t otherModifier = (UINT64_C(1) << 56) | 1;
constexpr VkFormat imageFormat = VK_FORMAT_R8G8B8A8_UNORM;
constexpr VkFormat planarFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
constexpr uint32_t texelBytes = 4;
constexpr uint8_t untouched = 0x5A;
constexpr std::array<uint8_t, 4> drawnTexel{0xFF, 0x00, 0x00, 0xFF};

/* One Vulkan instance and device of the linked driver, and everything a
 * check made with them. Each function is resolved by name through the
 * driver's vkGetInstanceProcAddr. */
class Vulkan {
public:
    Vulkan()
    {
        get_ = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            dlsym(RTLD_DEFAULT, "vkGetInstanceProcAddr"));
        require(get_ != nullptr, "the process has no vkGetInstanceProcAddr");
        Dl_info image{};
        require(dladdr(reinterpret_cast<const void *>(get_), &image) != 0 &&
                    image.dli_fname != nullptr &&
                    std::strstr(image.dli_fname, "/Lavapipe.framework/") != nullptr,
                "vkGetInstanceProcAddr is not Lavapipe's");

        VkApplicationInfo application{};
        application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        application.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo instanceInfo{};
        instanceInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        instanceInfo.pApplicationInfo = &application;
        const auto createInstance = reinterpret_cast<PFN_vkCreateInstance>(
            get_(VK_NULL_HANDLE, "vkCreateInstance"));
        require(createInstance != nullptr, "Lavapipe has no vkCreateInstance");
        const VkResult created = createInstance(&instanceInfo, nullptr, &instance_);
        require(created == VK_SUCCESS,
                "vkCreateInstance failed: " + std::to_string(created));

        uint32_t count = 0;
        call<PFN_vkEnumeratePhysicalDevices>("vkEnumeratePhysicalDevices")(
            instance_, &count, nullptr);
        require(count == 1, "physical devices: " + number(count));
        call<PFN_vkEnumeratePhysicalDevices>("vkEnumeratePhysicalDevices")(
            instance_, &count, &physical_);
        require(count == 1 && physical_ != VK_NULL_HANDLE,
                "the physical device was not returned");
    }

    Vulkan(const Vulkan &) = delete;
    Vulkan &operator=(const Vulkan &) = delete;

    ~Vulkan()
    {
        if (device_ != VK_NULL_HANDLE) {
            call<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle")(device_);
            for (const VkPipeline pipeline : pipelines_) {
                call<PFN_vkDestroyPipeline>("vkDestroyPipeline")(device_, pipeline, nullptr);
            }
            for (const VkPipelineLayout layout : layouts_) {
                call<PFN_vkDestroyPipelineLayout>("vkDestroyPipelineLayout")(
                    device_, layout, nullptr);
            }
            for (const VkShaderModule module : modules_) {
                call<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(
                    device_, module, nullptr);
            }
            for (const VkImageView view : views_) {
                call<PFN_vkDestroyImageView>("vkDestroyImageView")(device_, view, nullptr);
            }
            for (const VkImage image : images_) {
                call<PFN_vkDestroyImage>("vkDestroyImage")(device_, image, nullptr);
            }
            for (const VkDeviceMemory memory : memories_) {
                call<PFN_vkFreeMemory>("vkFreeMemory")(device_, memory, nullptr);
            }
            if (pool_ != VK_NULL_HANDLE) {
                call<PFN_vkDestroyCommandPool>("vkDestroyCommandPool")(device_, pool_, nullptr);
            }
            call<PFN_vkDestroyDevice>("vkDestroyDevice")(device_, nullptr);
        }
        if (instance_ != VK_NULL_HANDLE) {
            call<PFN_vkDestroyInstance>("vkDestroyInstance")(instance_, nullptr);
        }
    }

    VkPhysicalDeviceProperties properties() const
    {
        VkPhysicalDeviceProperties found{};
        call<PFN_vkGetPhysicalDeviceProperties>("vkGetPhysicalDeviceProperties")(
            physical_, &found);
        return found;
    }

    bool hasExtension(const char *name) const
    {
        const auto enumerate = call<PFN_vkEnumerateDeviceExtensionProperties>(
            "vkEnumerateDeviceExtensionProperties");
        uint32_t count = 0;
        require(enumerate(physical_, nullptr, &count, nullptr) == VK_SUCCESS,
                "the device extensions could not be counted");
        std::vector<VkExtensionProperties> extensions(count);
        require(enumerate(physical_, nullptr, &count, extensions.data()) == VK_SUCCESS,
                "the device extensions could not be listed");
        require(count > 0, "the device lists no extension");
        for (uint32_t index = 0; index < count; ++index) {
            if (std::strcmp(extensions[index].extensionName, name) == 0) {
                return true;
            }
        }
        return false;
    }

    /* The DRM format modifiers the device lists for a format. */
    std::vector<uint64_t> modifiers(VkFormat format) const
    {
        const auto query = call<PFN_vkGetPhysicalDeviceFormatProperties2>(
            "vkGetPhysicalDeviceFormatProperties2");
        VkDrmFormatModifierPropertiesListEXT list{};
        list.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
        VkFormatProperties2 found{};
        found.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
        found.pNext = &list;
        query(physical_, format, &found);
        std::vector<VkDrmFormatModifierPropertiesEXT> listed(list.drmFormatModifierCount);
        list.pDrmFormatModifierProperties = listed.data();
        query(physical_, format, &found);
        std::vector<uint64_t> values;
        for (uint32_t index = 0; index < list.drmFormatModifierCount; ++index) {
            values.push_back(listed[index].drmFormatModifier);
        }
        return values;
    }

    /* The image format query for a colour attachment with a modifier. */
    VkResult queryImageFormat(uint64_t modifier) const
    {
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifierInfo{};
        modifierInfo.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT;
        modifierInfo.drmFormatModifier = modifier;
        modifierInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VkPhysicalDeviceImageFormatInfo2 info{};
        info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
        info.pNext = &modifierInfo;
        info.format = imageFormat;
        info.type = VK_IMAGE_TYPE_2D;
        info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        info.usage = imageUsage;
        VkImageFormatProperties2 found{};
        found.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
        return call<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
            "vkGetPhysicalDeviceImageFormatProperties2")(physical_, &info, &found);
    }

    void createDevice()
    {
        uint32_t families = 0;
        const auto queryFamilies = call<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
            "vkGetPhysicalDeviceQueueFamilyProperties");
        queryFamilies(physical_, &families, nullptr);
        std::vector<VkQueueFamilyProperties> family(families);
        queryFamilies(physical_, &families, family.data());
        uint32_t graphics = families;
        for (uint32_t index = 0; index < families; ++index) {
            if ((family[index].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0) {
                graphics = index;
                break;
            }
        }
        require(graphics < families, "the device has no graphics queue");

        VkPhysicalDeviceMemoryProperties memory{};
        call<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties")(
            physical_, &memory);
        memoryType_ = memory.memoryTypeCount;
        for (uint32_t index = 0; index < memory.memoryTypeCount; ++index) {
            if ((memory.memoryTypes[index].propertyFlags &
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0) {
                memoryType_ = index;
                break;
            }
        }
        require(memoryType_ < memory.memoryTypeCount,
                "the device has no host-visible memory");

        const float priority = 1.0F;
        VkDeviceQueueCreateInfo queueInfo{};
        queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        queueInfo.queueFamilyIndex = graphics;
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        VkPhysicalDeviceVulkan13Features features{};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        features.dynamicRendering = VK_TRUE;
        const std::array<const char *, 2> extensions{
            VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
            VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
        };
        VkDeviceCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        info.pNext = &features;
        info.queueCreateInfoCount = 1;
        info.pQueueCreateInfos = &queueInfo;
        info.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
        info.ppEnabledExtensionNames = extensions.data();
        const VkResult created =
            call<PFN_vkCreateDevice>("vkCreateDevice")(physical_, &info, nullptr, &device_);
        require(created == VK_SUCCESS, "vkCreateDevice failed: " + std::to_string(created));
        call<PFN_vkGetDeviceQueue>("vkGetDeviceQueue")(device_, graphics, 0, &queue_);

        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.queueFamilyIndex = graphics;
        require(call<PFN_vkCreateCommandPool>("vkCreateCommandPool")(
                    device_, &poolInfo, nullptr, &pool_) == VK_SUCCESS,
                "vkCreateCommandPool failed");
    }

    /* An image whose one plane has the guest's layout; `planes` layouts are
     * passed, each the same. */
    VkResult createImage(uint32_t width, uint32_t height, uint64_t rowPitch,
                         uint64_t offset, VkImage *image,
                         uint64_t modifier = linearModifier, uint32_t planes = 1)
    {
        VkSubresourceLayout layout{};
        layout.offset = offset;
        layout.rowPitch = rowPitch;
        const std::vector<VkSubresourceLayout> layouts(planes, layout);
        VkImageDrmFormatModifierExplicitCreateInfoEXT explicitInfo{};
        explicitInfo.sType =
            VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
        explicitInfo.drmFormatModifier = modifier;
        explicitInfo.drmFormatModifierPlaneCount = planes;
        explicitInfo.pPlaneLayouts = layouts.data();
        VkImageCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        info.pNext = &explicitInfo;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = imageFormat;
        info.extent = {width, height, 1};
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        info.usage = imageUsage;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        *image = VK_NULL_HANDLE;
        const VkResult created =
            call<PFN_vkCreateImage>("vkCreateImage")(device_, &info, nullptr, image);
        if (created == VK_SUCCESS) {
            images_.push_back(*image);
        }
        return created;
    }

    VkImage requireImage(uint32_t width, uint32_t height, uint64_t rowPitch,
                         uint64_t offset)
    {
        VkImage image = VK_NULL_HANDLE;
        const VkResult created = createImage(width, height, rowPitch, offset, &image);
        require(created == VK_SUCCESS,
                "the image was not created: " + std::to_string(created));
        return image;
    }

    /* A 64x64 image of a two-plane 4:2:0 format whose planes the guest laid
     * at `offsets`, each with the row pitch `rowPitch`. */
    VkImage requirePlanarImage(const std::array<uint64_t, 2> &offsets, uint64_t rowPitch)
    {
        std::array<VkSubresourceLayout, 2> layouts{};
        for (size_t plane = 0; plane < layouts.size(); ++plane) {
            layouts[plane].offset = offsets[plane];
            layouts[plane].rowPitch = rowPitch;
        }
        VkImageDrmFormatModifierExplicitCreateInfoEXT explicitInfo{};
        explicitInfo.sType =
            VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
        explicitInfo.drmFormatModifier = linearModifier;
        explicitInfo.drmFormatModifierPlaneCount = layouts.size();
        explicitInfo.pPlaneLayouts = layouts.data();
        VkImageCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        info.pNext = &explicitInfo;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = planarFormat;
        info.extent = {64, 64, 1};
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage image = VK_NULL_HANDLE;
        const VkResult created =
            call<PFN_vkCreateImage>("vkCreateImage")(device_, &info, nullptr, &image);
        require(created == VK_SUCCESS,
                "the two-plane image was not created: " + std::to_string(created));
        images_.push_back(image);
        return image;
    }

    /* The layout the driver reports for one memory plane of an image. */
    VkSubresourceLayout memoryPlaneLayout(VkImage image, VkImageAspectFlagBits aspect) const
    {
        VkImageSubresource subresource{};
        subresource.aspectMask = aspect;
        VkSubresourceLayout layout{};
        call<PFN_vkGetImageSubresourceLayout>("vkGetImageSubresourceLayout")(
            device_, image, &subresource, &layout);
        return layout;
    }

    uint64_t requiredBytes(VkImage image) const
    {
        VkMemoryRequirements found{};
        call<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements")(
            device_, image, &found);
        require((found.memoryTypeBits & (1U << memoryType_)) != 0,
                "the image does not take host-visible memory");
        return found.size;
    }

    /* Mapped memory of exactly `bytes`, every byte `untouched`. */
    struct Memory {
        VkDeviceMemory handle = VK_NULL_HANDLE;
        uint8_t *bytes = nullptr;
    };
    Memory allocate(uint64_t bytes)
    {
        VkMemoryAllocateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        info.allocationSize = bytes;
        info.memoryTypeIndex = memoryType_;
        Memory memory;
        require(call<PFN_vkAllocateMemory>("vkAllocateMemory")(
                    device_, &info, nullptr, &memory.handle) == VK_SUCCESS,
                "vkAllocateMemory failed for " + number(bytes) + " bytes");
        memories_.push_back(memory.handle);
        void *mapped = nullptr;
        require(call<PFN_vkMapMemory>("vkMapMemory")(
                    device_, memory.handle, 0, bytes, 0, &mapped) == VK_SUCCESS &&
                    mapped != nullptr,
                "vkMapMemory failed");
        memory.bytes = static_cast<uint8_t *>(mapped);
        std::memset(memory.bytes, untouched, bytes);
        return memory;
    }

    VkResult bind(VkImage image, const Memory &memory)
    {
        return call<PFN_vkBindImageMemory>("vkBindImageMemory")(
            device_, image, memory.handle, 0);
    }

    /* Runs the recorded commands and waits for them. */
    void submit(const std::function<void(VkCommandBuffer)> &record)
    {
        VkCommandBufferAllocateInfo allocation{};
        allocation.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocation.commandPool = pool_;
        allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocation.commandBufferCount = 1;
        VkCommandBuffer commands = VK_NULL_HANDLE;
        require(call<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers")(
                    device_, &allocation, &commands) == VK_SUCCESS,
                "vkAllocateCommandBuffers failed");
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        require(call<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer")(commands, &begin) ==
                    VK_SUCCESS,
                "vkBeginCommandBuffer failed");
        record(commands);
        require(call<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(commands) == VK_SUCCESS,
                "vkEndCommandBuffer failed");
        VkSubmitInfo submission{};
        submission.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submission.commandBufferCount = 1;
        submission.pCommandBuffers = &commands;
        require(call<PFN_vkQueueSubmit>("vkQueueSubmit")(
                    queue_, 1, &submission, VK_NULL_HANDLE) == VK_SUCCESS,
                "vkQueueSubmit failed");
        require(call<PFN_vkQueueWaitIdle>("vkQueueWaitIdle")(queue_) == VK_SUCCESS,
                "vkQueueWaitIdle failed");
    }

    void transition(VkCommandBuffer commands, VkImage image, VkImageLayout from,
                    VkImageLayout to) const
    {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.dstAccessMask =
            VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        barrier.oldLayout = from;
        barrier.newLayout = to;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = colorRange;
        call<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier")(
            commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    /* Clears the whole image to the colour of `drawnTexel`. */
    void clear(VkImage image)
    {
        submit([&](VkCommandBuffer commands) {
            transition(commands, image, VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            const VkClearColorValue colour{{1.0F, 0.0F, 0.0F, 1.0F}};
            call<PFN_vkCmdClearColorImage>("vkCmdClearColorImage")(
                commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &colour, 1,
                &colorRange);
        });
    }

    /* Draws one triangle that covers the image, with the fragment shader that
     * writes the colour of `drawnTexel`, over a clear to another colour. */
    void draw(VkImage image, uint32_t width, uint32_t height)
    {
        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = image;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = imageFormat;
        viewInfo.subresourceRange = colorRange;
        VkImageView view = VK_NULL_HANDLE;
        require(call<PFN_vkCreateImageView>("vkCreateImageView")(
                    device_, &viewInfo, nullptr, &view) == VK_SUCCESS,
                "vkCreateImageView failed");
        views_.push_back(view);

        const VkShaderModule vertex = shaderModule(pp_vertex_split.data(),
                                                   pp_vertex_split.size());
        const VkShaderModule fragment = shaderModule(pp_fragment.data(),
                                                     pp_fragment.size());
        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        require(call<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout")(
                    device_, &layoutInfo, nullptr, &layout) == VK_SUCCESS,
                "vkCreatePipelineLayout failed");
        layouts_.push_back(layout);

        std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vertex;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = fragment;
        stages[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        VkPipelineInputAssemblyStateCreateInfo assembly{};
        assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        const VkViewport viewport{
            0.0F, 0.0F, static_cast<float>(width), static_cast<float>(height), 0.0F, 1.0F,
        };
        const VkRect2D area{{0, 0}, {width, height}};
        VkPipelineViewportStateCreateInfo viewportState{};
        viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        viewportState.viewportCount = 1;
        viewportState.pViewports = &viewport;
        viewportState.scissorCount = 1;
        viewportState.pScissors = &area;
        VkPipelineRasterizationStateCreateInfo rasterization{};
        rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rasterization.polygonMode = VK_POLYGON_MODE_FILL;
        rasterization.cullMode = VK_CULL_MODE_NONE;
        rasterization.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rasterization.lineWidth = 1.0F;
        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState blendAttachment{};
        blendAttachment.colorWriteMask =
            VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
            VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo blend{};
        blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        blend.attachmentCount = 1;
        blend.pAttachments = &blendAttachment;
        VkPipelineRenderingCreateInfo rendering{};
        rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &imageFormat;
        VkGraphicsPipelineCreateInfo pipelineInfo{};
        pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        pipelineInfo.pNext = &rendering;
        pipelineInfo.stageCount = static_cast<uint32_t>(stages.size());
        pipelineInfo.pStages = stages.data();
        pipelineInfo.pVertexInputState = &vertexInput;
        pipelineInfo.pInputAssemblyState = &assembly;
        pipelineInfo.pViewportState = &viewportState;
        pipelineInfo.pRasterizationState = &rasterization;
        pipelineInfo.pMultisampleState = &multisample;
        pipelineInfo.pColorBlendState = &blend;
        pipelineInfo.layout = layout;
        VkPipeline pipeline = VK_NULL_HANDLE;
        const VkResult built =
            call<PFN_vkCreateGraphicsPipelines>("vkCreateGraphicsPipelines")(
                device_, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline);
        require(built == VK_SUCCESS,
                "vkCreateGraphicsPipelines failed: " + std::to_string(built));
        pipelines_.push_back(pipeline);

        submit([&](VkCommandBuffer commands) {
            transition(commands, image, VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            VkRenderingAttachmentInfo attachment{};
            attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            attachment.imageView = view;
            attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            attachment.clearValue.color = {{0.0F, 0.0F, 1.0F, 1.0F}};
            VkRenderingInfo pass{};
            pass.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
            pass.renderArea = area;
            pass.layerCount = 1;
            pass.colorAttachmentCount = 1;
            pass.pColorAttachments = &attachment;
            call<PFN_vkCmdBeginRendering>("vkCmdBeginRendering")(commands, &pass);
            call<PFN_vkCmdBindPipeline>("vkCmdBindPipeline")(
                commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            call<PFN_vkCmdDraw>("vkCmdDraw")(commands, 3, 1, 0, 0);
            call<PFN_vkCmdEndRendering>("vkCmdEndRendering")(commands);
        });
    }

private:
    static constexpr VkImageUsageFlags imageUsage =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    static constexpr VkImageSubresourceRange colorRange{
        VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1,
    };

    template <typename Function>
    Function call(const char *name) const
    {
        const PFN_vkVoidFunction found = get_(instance_, name);
        require(found != nullptr, std::string("Lavapipe does not provide ") + name);
        return reinterpret_cast<Function>(found);
    }

    VkShaderModule shaderModule(const uint32_t *words, size_t count)
    {
        VkShaderModuleCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        info.codeSize = count * sizeof(uint32_t);
        info.pCode = words;
        VkShaderModule module = VK_NULL_HANDLE;
        require(call<PFN_vkCreateShaderModule>("vkCreateShaderModule")(
                    device_, &info, nullptr, &module) == VK_SUCCESS,
                "vkCreateShaderModule failed");
        modules_.push_back(module);
        return module;
    }

    PFN_vkGetInstanceProcAddr get_ = nullptr;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    uint32_t memoryType_ = 0;
    std::vector<VkImage> images_;
    std::vector<VkDeviceMemory> memories_;
    std::vector<VkImageView> views_;
    std::vector<VkShaderModule> modules_;
    std::vector<VkPipelineLayout> layouts_;
    std::vector<VkPipeline> pipelines_;
};

bool texelIs(const uint8_t *bytes, uint64_t offset, const std::array<uint8_t, 4> &expected)
{
    return std::memcmp(bytes + offset, expected.data(), expected.size()) == 0;
}

void requireTexel(const uint8_t *bytes, uint64_t offset, const std::string &name)
{
    require(texelIs(bytes, offset, drawnTexel),
            name + " at byte " + number(offset) + " is " + number(bytes[offset]) + " " +
                number(bytes[offset + 1]) + " " + number(bytes[offset + 2]) + " " +
                number(bytes[offset + 3]));
}

void requireUntouched(const uint8_t *bytes, uint64_t begin, uint64_t end,
                      const std::string &name)
{
    for (uint64_t offset = begin; offset < end; ++offset) {
        require(bytes[offset] == untouched,
                name + ": byte " + number(offset) + " was written");
    }
}

void checkDevice()
{
    Vulkan vulkan;
    const VkPhysicalDeviceProperties properties = vulkan.properties();
    const std::string name = properties.deviceName;
    require(name.rfind("lavapipe", 0) == 0, "the device is named " + name);
    require(name.find("llvmpipe") == std::string::npos, "the device is named " + name);
    require(properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU,
            "the device type is " + number(properties.deviceType));
    for (const char *extension : {
             VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
             VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
         }) {
        require(vulkan.hasExtension(extension),
                std::string("the device lacks ") + extension);
    }
    for (const char *extension : {
             "VK_KHR_acceleration_structure",
             "VK_KHR_ray_query",
             "VK_KHR_ray_tracing_maintenance1",
             "VK_KHR_ray_tracing_pipeline",
             "VK_KHR_ray_tracing_position_fetch",
             "VK_EXT_pipeline_library_group_handles",
         }) {
        require(!vulkan.hasExtension(extension),
                std::string("the device offers ") + extension);
    }
    for (const VkFormat format : {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM}) {
        const std::vector<uint64_t> listed = vulkan.modifiers(format);
        bool linear = false;
        for (const uint64_t modifier : listed) {
            linear = linear || modifier == linearModifier;
        }
        require(linear, "format " + number(format) + " does not list the linear modifier");
    }
}

void checkLinearImage(KernariumLinearImageRow row)
{
    Vulkan vulkan;
    vulkan.createDevice();
    VkImage image = VK_NULL_HANDLE;
    switch (row) {
    case KernariumLinearImageRowOffsetAndPitch: {
        const uint64_t pitch = 512;
        const uint64_t offset = 4096;
        image = vulkan.requireImage(64, 64, pitch, offset);
        const uint64_t bytes = vulkan.requiredBytes(image);
        require(bytes == offset + pitch * 64,
                "the image requires " + number(bytes) + " bytes");
        const Vulkan::Memory memory = vulkan.allocate(bytes);
        const VkResult bound = vulkan.bind(image, memory);
        require(bound == VK_SUCCESS, "the image did not bind: " + std::to_string(bound));
        vulkan.clear(image);
        requireTexel(memory.bytes, offset, "the first texel");
        requireTexel(memory.bytes, offset + 63 * pitch + 63 * texelBytes, "the last texel");
        requireUntouched(memory.bytes, 0, offset, "the bytes before the offset");
        requireUntouched(memory.bytes, offset + 64 * texelBytes, offset + pitch,
                         "the bytes between two rows");
        break;
    }
    case KernariumLinearImageRowShortMemory: {
        const uint64_t pitch = 512;
        const uint64_t offset = 4096;
        image = vulkan.requireImage(64, 64, pitch, offset);
        const Vulkan::Memory memory = vulkan.allocate(offset + pitch * 63);
        require(vulkan.bind(image, memory) != VK_SUCCESS,
                "the image bound to memory that ends before its last row");
        break;
    }
    case KernariumLinearImageRowOtherModifier:
        require(vulkan.queryImageFormat(linearModifier) == VK_SUCCESS,
                "the format query refuses the linear modifier");
        require(vulkan.queryImageFormat(otherModifier) == VK_ERROR_FORMAT_NOT_SUPPORTED,
                "the format query accepts another modifier");
        require(vulkan.createImage(64, 64, 256, 0, &image, otherModifier) != VK_SUCCESS,
                "an image with another modifier was created");
        break;
    case KernariumLinearImageRowPlaneCount:
        require(vulkan.createImage(64, 64, 256, 0, &image, linearModifier, 2) != VK_SUCCESS,
                "an image with two plane layouts was created");
        break;
    case KernariumLinearImageRowPlaneLayouts: {
        const uint64_t pitch = 64;
        const uint64_t chromaOffset = 4096;
        image = vulkan.requirePlanarImage({0, chromaOffset}, pitch);
        const VkSubresourceLayout luma =
            vulkan.memoryPlaneLayout(image, VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT);
        require(luma.offset == 0 && luma.rowPitch == pitch,
                "memory plane 0 is at " + number(luma.offset) + " with pitch " +
                    number(luma.rowPitch));
        const VkSubresourceLayout chroma =
            vulkan.memoryPlaneLayout(image, VK_IMAGE_ASPECT_MEMORY_PLANE_1_BIT_EXT);
        require(chroma.offset == chromaOffset && chroma.rowPitch == pitch,
                "memory plane 1 is at " + number(chroma.offset) + " with pitch " +
                    number(chroma.rowPitch));
        break;
    }
    case KernariumLinearImageRowPitchAndOffset:
        require(vulkan.createImage(64, 64, 256, 0, &image) == VK_SUCCESS,
                "the row pitch of the row's bytes was refused");
        require(vulkan.createImage(64, 64, 252, 0, &image) != VK_SUCCESS,
                "a row pitch below the row's bytes was accepted");
        require(vulkan.createImage(64, 64, 256, UINT64_MAX - 3, &image) != VK_SUCCESS,
                "an offset whose sum with the image wraps was accepted");
        break;
    case KernariumLinearImageRowPaddedRows: {
        const uint32_t height = 1025;
        const uint64_t pitch = 256;
        const uint64_t unpadded = pitch * height;
        const uint64_t padded = pitch * 1028;
        image = vulkan.requireImage(64, height, pitch, 0);
        const uint64_t bytes = vulkan.requiredBytes(image);
        require(bytes >= padded && bytes < padded + pitch,
                "the image requires " + number(bytes) + " bytes");
        const Vulkan::Memory shortMemory = vulkan.allocate(unpadded);
        require(vulkan.bind(image, shortMemory) != VK_SUCCESS,
                "the image bound to memory that ends at its last row");

        const VkImage drawn = vulkan.requireImage(64, height, pitch, 0);
        const uint64_t guard = 4096;
        const Vulkan::Memory memory = vulkan.allocate(padded + guard);
        const VkResult bound = vulkan.bind(drawn, memory);
        require(bound == VK_SUCCESS, "the image did not bind: " + std::to_string(bound));
        vulkan.draw(drawn, 64, height);
        requireTexel(memory.bytes, 0, "the first texel");
        requireTexel(memory.bytes, 1024 * pitch, "row 1024, first texel");
        requireTexel(memory.bytes, 1024 * pitch + 63 * texelBytes, "row 1024, last texel");
        requireUntouched(memory.bytes, padded, padded + guard,
                         "the bytes past the requirement");
        break;
    }
    case KernariumLinearImageRowWidthLimit: {
        const uint64_t limit = vulkan.properties().limits.maxImageDimension2D;
        require(limit >= 64 && limit < (UINT64_C(1) << 30),
                "the 2D limit is " + number(limit));
        const uint64_t rowBytes = (limit + 1) * texelBytes;
        require(vulkan.createImage(static_cast<uint32_t>(limit), 4, limit * texelBytes, 0,
                                   &image) == VK_SUCCESS,
                "an image at the 2D limit was refused");
        require(vulkan.createImage(static_cast<uint32_t>(limit + 1), 4,
                                   (rowBytes + 255) / 256 * 256, 0, &image) != VK_SUCCESS,
                "a width past the 2D limit was accepted");
        require(vulkan.createImage((UINT32_C(1) << 30) + 1, 4, 512, 0, &image) !=
                    VK_SUCCESS,
                "a width whose row bytes wrap in 32 bits was accepted");
        break;
    }
    }
}

void checkDraw()
{
    Vulkan vulkan;
    vulkan.createDevice();
    const uint64_t pitch = 256;
    const VkImage image = vulkan.requireImage(64, 64, pitch, 0);
    const Vulkan::Memory memory = vulkan.allocate(vulkan.requiredBytes(image));
    const VkResult bound = vulkan.bind(image, memory);
    require(bound == VK_SUCCESS, "the image did not bind: " + std::to_string(bound));
    vulkan.draw(image, 64, 64);
    requireTexel(memory.bytes, 0, "the first texel");
    requireTexel(memory.bytes, 63 * pitch + 63 * texelBytes, "the last texel");
}

/* The OpenGL entry points the draw uses, by their C types. */
using GetProcAddress = void *(*)(const char *);

template <typename Function>
Function openGL(GetProcAddress get, const char *name)
{
    void *found = get(name);
    require(found != nullptr, std::string("the context does not provide ") + name);
    return reinterpret_cast<Function>(found);
}

void checkOpenGLDraw(uint8_t red, uint8_t green, uint8_t blue)
{
    constexpr unsigned vertexShader = 0x8B31;
    constexpr unsigned fragmentShader = 0x8B30;
    constexpr unsigned compileStatus = 0x8B81;
    constexpr unsigned linkStatus = 0x8B82;
    constexpr unsigned framebuffer = 0x8D40;
    constexpr unsigned colorAttachment0 = 0x8CE0;
    constexpr unsigned framebufferComplete = 0x8CD5;
    constexpr unsigned texture2D = 0x0DE1;
    constexpr unsigned rgba8 = 0x8058;
    constexpr unsigned rgba = 0x1908;
    constexpr unsigned unsignedByte = 0x1401;
    constexpr unsigned triangles = 0x0004;
    constexpr int size = 16;

    const auto get = reinterpret_cast<GetProcAddress>(dlsym(RTLD_DEFAULT, "eglGetProcAddress"));
    require(get != nullptr, "the process has no eglGetProcAddress");
    const auto createShader = openGL<unsigned (*)(unsigned)>(get, "glCreateShader");
    const auto shaderSource =
        openGL<void (*)(unsigned, int, const char *const *, const int *)>(
            get, "glShaderSource");
    const auto compileShader = openGL<void (*)(unsigned)>(get, "glCompileShader");
    const auto getShader = openGL<void (*)(unsigned, unsigned, int *)>(get, "glGetShaderiv");
    const auto deleteShader = openGL<void (*)(unsigned)>(get, "glDeleteShader");
    const auto createProgram = openGL<unsigned (*)()>(get, "glCreateProgram");
    const auto attachShader = openGL<void (*)(unsigned, unsigned)>(get, "glAttachShader");
    const auto linkProgram = openGL<void (*)(unsigned)>(get, "glLinkProgram");
    const auto getProgram = openGL<void (*)(unsigned, unsigned, int *)>(get, "glGetProgramiv");
    const auto useProgram = openGL<void (*)(unsigned)>(get, "glUseProgram");
    const auto deleteProgram = openGL<void (*)(unsigned)>(get, "glDeleteProgram");
    const auto genVertexArrays = openGL<void (*)(int, unsigned *)>(get, "glGenVertexArrays");
    const auto bindVertexArray = openGL<void (*)(unsigned)>(get, "glBindVertexArray");
    const auto deleteVertexArrays =
        openGL<void (*)(int, const unsigned *)>(get, "glDeleteVertexArrays");
    const auto genTextures = openGL<void (*)(int, unsigned *)>(get, "glGenTextures");
    const auto bindTexture = openGL<void (*)(unsigned, unsigned)>(get, "glBindTexture");
    const auto texStorage =
        openGL<void (*)(unsigned, int, unsigned, int, int)>(get, "glTexStorage2D");
    const auto deleteTextures =
        openGL<void (*)(int, const unsigned *)>(get, "glDeleteTextures");
    const auto genFramebuffers = openGL<void (*)(int, unsigned *)>(get, "glGenFramebuffers");
    const auto bindFramebuffer =
        openGL<void (*)(unsigned, unsigned)>(get, "glBindFramebuffer");
    const auto framebufferTexture =
        openGL<void (*)(unsigned, unsigned, unsigned, unsigned, int)>(
            get, "glFramebufferTexture2D");
    const auto checkFramebuffer =
        openGL<unsigned (*)(unsigned)>(get, "glCheckFramebufferStatus");
    const auto deleteFramebuffers =
        openGL<void (*)(int, const unsigned *)>(get, "glDeleteFramebuffers");
    const auto viewport = openGL<void (*)(int, int, int, int)>(get, "glViewport");
    const auto drawArrays = openGL<void (*)(unsigned, int, int)>(get, "glDrawArrays");
    const auto readPixels =
        openGL<void (*)(int, int, int, int, unsigned, unsigned, void *)>(
            get, "glReadPixels");
    const auto getError = openGL<unsigned (*)()>(get, "glGetError");

    const auto compile = [&](unsigned kind, const std::string &source) {
        const unsigned shader = createShader(kind);
        const char *text = source.c_str();
        shaderSource(shader, 1, &text, nullptr);
        compileShader(shader);
        int compiled = 0;
        getShader(shader, compileStatus, &compiled);
        require(compiled != 0, "a shader did not compile");
        return shader;
    };
    const unsigned vertex = compile(
        vertexShader,
        "#version 330 core\n"
        "void main() {\n"
        "    vec2 corner = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
        "    gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);\n"
        "}\n");
    const unsigned fragment = compile(
        fragmentShader,
        "#version 330 core\n"
        "out vec4 colour;\n"
        "void main() {\n"
        "    colour = vec4(" + number(red) + ".0, " + number(green) + ".0, " + number(blue) +
            ".0, 255.0) / 255.0;\n"
        "}\n");
    const unsigned program = createProgram();
    attachShader(program, vertex);
    attachShader(program, fragment);
    linkProgram(program);
    int linked = 0;
    getProgram(program, linkStatus, &linked);
    require(linked != 0, "the program did not link");

    unsigned vertexArray = 0;
    genVertexArrays(1, &vertexArray);
    bindVertexArray(vertexArray);
    unsigned texture = 0;
    genTextures(1, &texture);
    bindTexture(texture2D, texture);
    texStorage(texture2D, 1, rgba8, size, size);
    unsigned target = 0;
    genFramebuffers(1, &target);
    bindFramebuffer(framebuffer, target);
    framebufferTexture(framebuffer, colorAttachment0, texture2D, texture, 0);
    require(checkFramebuffer(framebuffer) == framebufferComplete,
            "the framebuffer is not complete");
    viewport(0, 0, size, size);
    useProgram(program);
    drawArrays(triangles, 0, 3);
    std::array<uint8_t, 4> texel{};
    readPixels(size / 2, size / 2, 1, 1, rgba, unsignedByte, texel.data());
    const unsigned error = getError();

    bindFramebuffer(framebuffer, 0);
    deleteFramebuffers(1, &target);
    deleteTextures(1, &texture);
    bindVertexArray(0);
    deleteVertexArrays(1, &vertexArray);
    useProgram(0);
    deleteProgram(program);
    deleteShader(vertex);
    deleteShader(fragment);

    require(error == 0, "OpenGL reported error " + number(error));
    const std::array<uint8_t, 4> expected{red, green, blue, 0xFF};
    require(texel == expected,
            "the texel is " + number(texel[0]) + " " + number(texel[1]) + " " +
                number(texel[2]) + " " + number(texel[3]));
}

}  // namespace

NSString *_Nullable KernariumSimulatorVulkanDevice(void)
{
    return report([] { checkDevice(); });
}

NSString *_Nullable KernariumSimulatorVulkanLinearImage(KernariumLinearImageRow row)
{
    return report([row] { checkLinearImage(row); });
}

NSString *_Nullable KernariumSimulatorVulkanDraw(void)
{
    return report([] { checkDraw(); });
}

NSString *_Nullable KernariumSimulatorOpenGLDraw(uint8_t red, uint8_t green, uint8_t blue)
{
    return report([=] { checkOpenGLDraw(red, green, blue); });
}

#endif  // TARGET_OS_SIMULATOR
