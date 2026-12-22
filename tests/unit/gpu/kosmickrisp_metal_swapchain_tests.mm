// SPDX-License-Identifier: GPL-2.0-or-later

/* The driver's swapchain over a CAMetalLayer draws each present into the
 * drawable's texture, which no memory object of the device holds. Every frame
 * is cleared, presented and waited for, and none may lose the device. The layer
 * belongs to no window; skips on a host that gives it no drawable. */

#include "vulkan_draw_test.hpp"

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#define VK_USE_PLATFORM_METAL_EXT 1
#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>

namespace {

using uml::gpu::test::check;
using uml::gpu::test::instance_function;
using uml::gpu::test::structure;
using uml::testing::require;

constexpr std::uint32_t kFrames = 8;
constexpr std::uint64_t kSecond = 1'000'000'000ULL;

void present(CAMetalLayer* layer) {
    const std::array<const char*, 2> instanceExtensions{
        VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_METAL_SURFACE_EXTENSION_NAME};
    auto app = structure<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
    app.apiVersion = VK_API_VERSION_1_3;
    auto instanceInfo = structure<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
    instanceInfo.pApplicationInfo = &app;
    instanceInfo.enabledExtensionCount = instanceExtensions.size();
    instanceInfo.ppEnabledExtensionNames = instanceExtensions.data();
    VkInstance instance{};
    check(instance_function<PFN_vkCreateInstance>(nullptr, "vkCreateInstance")(
              &instanceInfo, nullptr, &instance),
        "create instance");

#define UML_FUNCTION(name) const auto name = instance_function<PFN_##name>(instance, #name)
    UML_FUNCTION(vkEnumeratePhysicalDevices);
    UML_FUNCTION(vkCreateDevice);
    UML_FUNCTION(vkDestroyDevice);
    UML_FUNCTION(vkDestroyInstance);
    UML_FUNCTION(vkGetDeviceQueue);
    UML_FUNCTION(vkCreateMetalSurfaceEXT);
    UML_FUNCTION(vkDestroySurfaceKHR);
    UML_FUNCTION(vkCreateSwapchainKHR);
    UML_FUNCTION(vkDestroySwapchainKHR);
    UML_FUNCTION(vkGetSwapchainImagesKHR);
    UML_FUNCTION(vkAcquireNextImageKHR);
    UML_FUNCTION(vkQueuePresentKHR);
    UML_FUNCTION(vkCreateFence);
    UML_FUNCTION(vkDestroyFence);
    UML_FUNCTION(vkWaitForFences);
    UML_FUNCTION(vkCreateCommandPool);
    UML_FUNCTION(vkDestroyCommandPool);
    UML_FUNCTION(vkAllocateCommandBuffers);
    UML_FUNCTION(vkBeginCommandBuffer);
    UML_FUNCTION(vkEndCommandBuffer);
    UML_FUNCTION(vkCmdPipelineBarrier);
    UML_FUNCTION(vkCmdClearColorImage);
    UML_FUNCTION(vkQueueSubmit);
    UML_FUNCTION(vkQueueWaitIdle);
#undef UML_FUNCTION

    std::uint32_t count = 1;
    VkPhysicalDevice physical{};
    vkEnumeratePhysicalDevices(instance, &count, &physical);
    require(physical != VK_NULL_HANDLE, "no physical device");
    const float priority = 1;
    auto queueInfo = structure<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &priority;
    const char* const swapchainExtension = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    auto deviceInfo = structure<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    deviceInfo.queueCreateInfoCount = 1;
    deviceInfo.pQueueCreateInfos = &queueInfo;
    deviceInfo.enabledExtensionCount = 1;
    deviceInfo.ppEnabledExtensionNames = &swapchainExtension;
    VkDevice device{};
    check(vkCreateDevice(physical, &deviceInfo, nullptr, &device), "create device");
    VkQueue queue{};
    vkGetDeviceQueue(device, 0, 0, &queue);

    auto surfaceInfo =
        structure<VkMetalSurfaceCreateInfoEXT>(VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT);
    surfaceInfo.pLayer = layer;
    VkSurfaceKHR surface{};
    check(vkCreateMetalSurfaceEXT(instance, &surfaceInfo, nullptr, &surface), "create surface");
    auto swapchainInfo =
        structure<VkSwapchainCreateInfoKHR>(VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR);
    swapchainInfo.surface = surface;
    swapchainInfo.minImageCount = 3;
    swapchainInfo.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    swapchainInfo.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    swapchainInfo.imageExtent = {64, 64};
    swapchainInfo.imageArrayLayers = 1;
    swapchainInfo.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    swapchainInfo.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    swapchainInfo.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    swapchainInfo.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    VkSwapchainKHR swapchain{};
    check(vkCreateSwapchainKHR(device, &swapchainInfo, nullptr, &swapchain), "create swapchain");
    std::array<VkImage, 8> images{};
    count = images.size();
    check(vkGetSwapchainImagesKHR(device, swapchain, &count, images.data()), "get images");

    auto poolInfo = structure<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    VkCommandPool pool{};
    check(vkCreateCommandPool(device, &poolInfo, nullptr, &pool), "create command pool");
    auto fenceInfo = structure<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);

    for (std::uint32_t frame = 0; frame < kFrames; ++frame) {
        const std::string tag = "frame " + std::to_string(frame) + ": ";
        VkFence fence{};
        check(vkCreateFence(device, &fenceInfo, nullptr, &fence), "create fence");
        std::uint32_t index = 0;
        const VkResult acquired =
            vkAcquireNextImageKHR(device, swapchain, kSecond, VK_NULL_HANDLE, fence, &index);
        require(acquired == VK_SUCCESS || acquired == VK_SUBOPTIMAL_KHR,
            tag + "acquire: " + std::to_string(acquired));
        check(vkWaitForFences(device, 1, &fence, VK_TRUE, kSecond), "wait for the image");

        auto allocate =
            structure<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        allocate.commandPool = pool;
        allocate.commandBufferCount = 1;
        VkCommandBuffer cmd{};
        check(vkAllocateCommandBuffers(device, &allocate, &cmd), "allocate command buffer");
        auto begin =
            structure<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
        check(vkBeginCommandBuffer(cmd, &begin), "begin");
        auto barrier = structure<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = images[index];
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        const VkClearColorValue red{{1.0F, 0.0F, 0.0F, 1.0F}};
        vkCmdClearColorImage(
            cmd, images[index], VK_IMAGE_LAYOUT_GENERAL, &red, 1, &barrier.subresourceRange);
        barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        check(vkEndCommandBuffer(cmd), "end");
        auto submit = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        check(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE), "submit");

        auto presentInfo = structure<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
        presentInfo.swapchainCount = 1;
        presentInfo.pSwapchains = &swapchain;
        presentInfo.pImageIndices = &index;
        const VkResult presented = vkQueuePresentKHR(queue, &presentInfo);
        require(presented == VK_SUCCESS || presented == VK_SUBOPTIMAL_KHR,
            tag + "present: " + std::to_string(presented));
        check(vkQueueWaitIdle(queue), (tag + "wait after the present").c_str());
        vkDestroyFence(device, fence, nullptr);
    }

    vkDestroyCommandPool(device, pool, nullptr);
    vkDestroySwapchainKHR(device, swapchain, nullptr);
    vkDestroySurfaceKHR(instance, surface, nullptr);
    vkDestroyDevice(device, nullptr);
    vkDestroyInstance(instance, nullptr);
}

} // namespace

int main() {
    @autoreleasepool {
        CAMetalLayer* layer = [CAMetalLayer layer];
        layer.device = MTLCreateSystemDefaultDevice();
        layer.drawableSize = CGSizeMake(64, 64);
        if (layer.device == nil || [layer nextDrawable] == nil) {
            std::fprintf(stderr, "SKIP: the host gives the layer no drawable\n");
            return 77;
        }
        present(layer);
    }
    return 0;
}
