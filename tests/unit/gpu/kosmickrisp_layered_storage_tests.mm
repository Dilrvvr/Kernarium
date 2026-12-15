// SPDX-License-Identifier: GPL-2.0-or-later
#include "vulkan_draw_test.hpp"
#include "require.hpp"
#include "shaders/layered_storage_spirv.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>

#include <mach/mach.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

/* A pass that draws into a layer the vertex shader selects makes KosmicKrisp
 * restart the render encoder for each draw, and each restart takes a Metal
 * command buffer of its own. A render command buffer holds a few MiB of its
 * allocator's storage, which the allocator keeps until every command buffer
 * begun on it has completed, so one allocator for the whole recording held
 * gigabytes for a pass of a couple of thousand draws.
 *
 * The guard counts what that costs through the Metal selectors the driver
 * uses:
 *
 *  - a recording of thousands of such draws gives no allocator more than a
 *    bounded size, and hands storage back before its last part has completed;
 *  - the draws of a multiview pass with a single view all go to the same
 *    layer, so they restart nothing, though the multiview lowering writes that
 *    layer;
 *  - vkCmdClearAttachments in such a pass still restarts, because its shader
 *    selects the layer;
 *  - a recording that Metal refuses an allocator late in the pass fails, gives
 *    back what it took, and the next one succeeds.
 *
 * Each check also holds the image to the pixels the API defines. */

namespace {

using uml::gpu::test::check;
using uml::gpu::test::instance_function;
using uml::gpu::test::memory_type;
using uml::gpu::test::structure;
using uml::testing::require;

constexpr uint32_t kWidth = 64;
constexpr uint32_t kHeight = 32;
constexpr uint32_t kLayers = 4;
/* One pixel per draw in an image of this size. */
constexpr uint32_t kDraws = kWidth * kHeight;
constexpr uint32_t kSingleViewDraws = 256;
constexpr uint32_t kSingleView = 1u << 1;
/* The layer count of the multiview passes. A view mask ignores it, and
 * KosmicKrisp takes a count above one for a layered pass. */
constexpr uint32_t kViewPassLayers = 2;
constexpr uint32_t kClearDraws = 8;
/* The rows vkCmdClearAttachments paints, which no draw of that pass covers. */
constexpr uint32_t kClearRow = 16;
constexpr uint32_t kClearRows = 8;
/* The most storage one command allocator may hold: the driver moves to another
 * well below this, and one that does not holds gigabytes on one. */
constexpr uint64_t kAllocatorLimit = 40ull << 20;
/* The allocators a refused recording may still create: fewer than the pass
 * needs beyond the ones the driver has kept from earlier recordings. */
constexpr int kAllocatorsBeforeRefusal = 3;
constexpr uint64_t kTimeoutNanoseconds = 120'000'000'000ull;

/* ---- Metal counting ---------------------------------------------------- */

std::atomic<uint32_t> command_buffers{0};
std::atomic<uint32_t> allocator_resets{0};
/* The feedback handlers that have returned. */
std::atomic<uint32_t> handlers_run{0};
/* Refuse to make an allocator after this many more have been made (negative:
 * never). */
std::atomic<int> allocators_before_refusal{-1};

std::mutex counter_mutex;
NSMutableSet* recording_allocators = nil;
uint32_t feedback_handlers = 0;
/* The resets seen when the latest-added feedback handler that has run was
 * called: for the last part of a submission, what had been handed back before
 * it completed. */
uint32_t latest_handler = 0;
uint32_t resets_at_latest_handler = 0;

IMP begin_implementation = nullptr;
IMP reset_implementation = nullptr;
IMP new_allocator_implementation = nullptr;
IMP add_handler_implementation = nullptr;

void counted_begin(id receiver, SEL command, void* allocator) {
    command_buffers.fetch_add(1);
    {
        std::lock_guard lock(counter_mutex);
        [recording_allocators addObject:(__bridge id)allocator];
    }
    reinterpret_cast<void (*)(id, SEL, void*)>(begin_implementation)(receiver, command, allocator);
}

void counted_reset(id receiver, SEL command) {
    reinterpret_cast<void (*)(id, SEL)>(reset_implementation)(receiver, command);
    allocator_resets.fetch_add(1);
}

/* The object comes back as it was made, so ownership passes on unchanged. */
void* refusable_new_allocator(id receiver, SEL command) {
    const int left = allocators_before_refusal.load();
    if (left == 0)
        return nullptr;
    if (left > 0)
        allocators_before_refusal.store(left - 1);
    return reinterpret_cast<void* (*)(id, SEL)>(new_allocator_implementation)(receiver, command);
}

void counted_add_handler(id receiver, SEL command, void (^handler)(id)) {
    uint32_t index = 0;
    {
        std::lock_guard lock(counter_mutex);
        index = ++feedback_handlers;
    }
    void (^counted)(id) = ^(id feedback) {
      {
          std::lock_guard lock(counter_mutex);
          if (index > latest_handler) {
              latest_handler = index;
              resets_at_latest_handler = allocator_resets.load();
          }
      }
      handler(feedback);
      handlers_run.fetch_add(1);
    };
    reinterpret_cast<void (*)(id, SEL, id)>(add_handler_implementation)(receiver, command, counted);
}

IMP replace(Class type, SEL selector, IMP replacement, const char* what) {
    Method method = class_getInstanceMethod(type, selector);
    require(method != nullptr, std::string("Metal lacks ") + what);
    return method_setImplementation(method, replacement);
}

void count_metal() {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    require(device != nil, "no Metal device");
    id<MTL4CommandBuffer> buffer = [device newCommandBuffer];
    id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
    require(buffer != nil && allocator != nil, "the device made no Metal 4 command storage");
    recording_allocators = [NSMutableSet set];
    begin_implementation = replace(object_getClass(buffer),
        @selector(beginCommandBufferWithAllocator:), reinterpret_cast<IMP>(counted_begin), "begin");
    reset_implementation = replace(object_getClass(allocator), @selector(reset),
        reinterpret_cast<IMP>(counted_reset), "allocator reset");
    new_allocator_implementation = replace(object_getClass(device), @selector(newCommandAllocator),
        reinterpret_cast<IMP>(refusable_new_allocator), "allocators");
    id<NSObject> options = [MTL4CommitOptions new];
    add_handler_implementation = replace(object_getClass(options), @selector(addFeedbackHandler:),
        reinterpret_cast<IMP>(counted_add_handler), "commit feedback");
}

/* Blocks until every commit added so far has had its feedback handled, which
 * may be after the fence of its submission has signalled. */
void await_handlers() {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    for (;;) {
        {
            std::lock_guard lock(counter_mutex);
            if (handlers_run.load() == feedback_handlers)
                return;
        }
        require(std::chrono::steady_clock::now() < deadline, "a commit was not reported");
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
}

/* The process's physical footprint, which counts command storage. */
uint64_t footprint() {
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    require(task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info),
                &count) == KERN_SUCCESS,
        "footprint");
    return info.phys_footprint;
}

/* The growth of the footprint's peak while it is in scope, sampled. */
class Footprint {
public:
    Footprint()
        : before_(footprint()), peak_(before_), sampler_([this] {
              while (!done_.load()) {
                  peak_ = std::max(peak_, footprint());
                  std::this_thread::sleep_for(std::chrono::microseconds(500));
              }
          }) {}
    uint64_t finish() {
        done_ = true;
        sampler_.join();
        return peak_ - before_;
    }

private:
    uint64_t before_, peak_;
    std::atomic<bool> done_{false};
    std::thread sampler_;
};

/* ---- the scene --------------------------------------------------------- */

struct Scene {
    /* 0 selects the layer in the vertex shader; otherwise the view mask of a
     * multiview pass. */
    uint32_t view_mask = 0;
    uint32_t draws = 0;
    /* vkCmdClearAttachments after the draws, and as many draws again. */
    bool clear = false;
};

struct Recording {
    VkResult result = VK_SUCCESS;
    uint32_t command_buffers = 0;
    uint32_t allocators = 0;
    uint64_t largest_allocator = 0;
};

/* The device entry point of the enclosing Fixture member. */
#define DEVICE_CALL(name) device_function<PFN_##name>(#name)

class Fixture {
public:
    Fixture();
    ~Fixture();
    Fixture(const Fixture&) = delete;

    Recording record(const Scene& scene);
    /* Runs what record() recorded and returns the layers' pixels, with every
     * commit's feedback handled: a late handler would give allocators back
     * during the next check, or run after main has returned. */
    std::vector<uint32_t> run(uint64_t* footprint_growth = nullptr);
    void discard() {
        check(DEVICE_CALL(vkResetCommandPool)(device_, pool_, 0), "reset pool");
    }

private:
    template <typename Function> Function device_function(const char* name) const {
        auto result = reinterpret_cast<Function>(get_device_(device_, name));
        require(result != nullptr, std::string("missing ") + name);
        return result;
    }
    VkDeviceMemory allocate(const VkMemoryRequirements& requirements, VkMemoryPropertyFlags flags);
    VkShaderModule shader(std::span<const uint32_t> code);
    VkPipeline pipeline(std::span<const uint32_t> vertex, uint32_t view_mask);
    void layout(VkImageLayout from, VkImageLayout to);

    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    PFN_vkGetDeviceProcAddr get_device_ = nullptr;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory_{};
    VkImage image_ = VK_NULL_HANDLE;
    VkDeviceMemory image_memory_ = VK_NULL_HANDLE;
    VkImageView view_ = VK_NULL_HANDLE;
    VkBuffer readback_ = VK_NULL_HANDLE;
    VkDeviceMemory readback_memory_ = VK_NULL_HANDLE;
    const uint32_t* pixels_ = nullptr;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline layer_pipeline_ = VK_NULL_HANDLE;
    VkPipeline view_pipeline_ = VK_NULL_HANDLE;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer command_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
};

VkDeviceMemory Fixture::allocate(
    const VkMemoryRequirements& requirements, VkMemoryPropertyFlags flags) {
    auto info = structure<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    info.allocationSize = requirements.size;
    const auto type = memory_type(memory_, requirements.memoryTypeBits, flags);
    require(type.has_value(), "no memory type");
    info.memoryTypeIndex = *type;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    check(DEVICE_CALL(vkAllocateMemory)(device_, &info, nullptr, &memory), "memory");
    return memory;
}

VkShaderModule Fixture::shader(std::span<const uint32_t> code) {
    auto info = structure<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    info.codeSize = code.size_bytes();
    info.pCode = code.data();
    VkShaderModule module = VK_NULL_HANDLE;
    check(DEVICE_CALL(vkCreateShaderModule)(device_, &info, nullptr, &module), "shader");
    return module;
}

VkPipeline Fixture::pipeline(std::span<const uint32_t> vertex, uint32_t view_mask) {
    const std::array<VkShaderModule, 2> modules{shader(vertex), shader(layered_storage_fragment)};
    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    for (uint32_t i = 0; i < stages.size(); ++i) {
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
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    const VkViewport viewport{0, 0, float(kWidth), float(kHeight), 0, 1};
    const VkRect2D scissor{{0, 0}, {kWidth, kHeight}};
    auto viewports = structure<VkPipelineViewportStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    viewports.viewportCount = 1;
    viewports.pViewports = &viewport;
    viewports.scissorCount = 1;
    viewports.pScissors = &scissor;
    auto raster = structure<VkPipelineRasterizationStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.0f;
    auto multisample = structure<VkPipelineMultisampleStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    auto blend = structure<VkPipelineColorBlendStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    auto rendering =
        structure<VkPipelineRenderingCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
    rendering.viewMask = view_mask;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &format;
    auto info =
        structure<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    info.pNext = &rendering;
    info.stageCount = uint32_t(stages.size());
    info.pStages = stages.data();
    info.pVertexInputState = &input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewports;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pColorBlendState = &blend;
    info.layout = layout_;
    VkPipeline pipeline = VK_NULL_HANDLE;
    check(DEVICE_CALL(vkCreateGraphicsPipelines)(
              device_, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline),
        "pipeline");
    for (VkShaderModule module : modules)
        DEVICE_CALL(vkDestroyShaderModule)(device_, module, nullptr);
    return pipeline;
}

Fixture::Fixture() {
    auto application = structure<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
    application.apiVersion = VK_API_VERSION_1_3;
    auto instance_info = structure<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
    instance_info.pApplicationInfo = &application;
    check(instance_function<PFN_vkCreateInstance>(nullptr, "vkCreateInstance")(
              &instance_info, nullptr, &instance_),
        "vkCreateInstance");
    uint32_t count = 1;
    const VkResult enumerated = instance_function<PFN_vkEnumeratePhysicalDevices>(
        instance_, "vkEnumeratePhysicalDevices")(instance_, &count, &physical_);
    require(enumerated == VK_SUCCESS || enumerated == VK_INCOMPLETE, "physical device");
    instance_function<PFN_vkGetPhysicalDeviceMemoryProperties>(
        instance_, "vkGetPhysicalDeviceMemoryProperties")(physical_, &memory_);

    const float priority = 1.0f;
    auto queue_info =
        structure<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
    queue_info.queueCount = 1;
    queue_info.pQueuePriorities = &priority;
    auto vulkan13 = structure<VkPhysicalDeviceVulkan13Features>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
    vulkan13.dynamicRendering = VK_TRUE;
    auto vulkan12 = structure<VkPhysicalDeviceVulkan12Features>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    vulkan12.pNext = &vulkan13;
    vulkan12.shaderOutputLayer = VK_TRUE;
    auto multiview = structure<VkPhysicalDeviceMultiviewFeatures>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES);
    multiview.pNext = &vulkan12;
    multiview.multiview = VK_TRUE;
    auto device_info = structure<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    device_info.pNext = &multiview;
    device_info.queueCreateInfoCount = 1;
    device_info.pQueueCreateInfos = &queue_info;
    check(instance_function<PFN_vkCreateDevice>(instance_, "vkCreateDevice")(
              physical_, &device_info, nullptr, &device_),
        "vkCreateDevice");
    get_device_ = instance_function<PFN_vkGetDeviceProcAddr>(instance_, "vkGetDeviceProcAddr");
    DEVICE_CALL(vkGetDeviceQueue)(device_, 0, 0, &queue_);

    auto image_info = structure<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = VK_FORMAT_R8G8B8A8_UNORM;
    image_info.extent = {kWidth, kHeight, 1};
    image_info.mipLevels = 1;
    image_info.arrayLayers = kLayers;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    check(DEVICE_CALL(vkCreateImage)(device_, &image_info, nullptr, &image_), "image");
    VkMemoryRequirements requirements{};
    DEVICE_CALL(vkGetImageMemoryRequirements)(device_, image_, &requirements);
    image_memory_ = allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(DEVICE_CALL(vkBindImageMemory)(device_, image_, image_memory_, 0), "bind image");
    auto view_info = structure<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    view_info.image = image_;
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    view_info.format = VK_FORMAT_R8G8B8A8_UNORM;
    view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, kLayers};
    check(DEVICE_CALL(vkCreateImageView)(device_, &view_info, nullptr, &view_), "view");

    auto buffer_info = structure<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    buffer_info.size = VkDeviceSize(kWidth) * kHeight * kLayers * sizeof(uint32_t);
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    check(DEVICE_CALL(vkCreateBuffer)(device_, &buffer_info, nullptr, &readback_), "buffer");
    DEVICE_CALL(vkGetBufferMemoryRequirements)(device_, readback_, &requirements);
    readback_memory_ = allocate(
        requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    check(DEVICE_CALL(vkBindBufferMemory)(device_, readback_, readback_memory_, 0), "bind buffer");
    void* mapped = nullptr;
    check(DEVICE_CALL(vkMapMemory)(device_, readback_memory_, 0, VK_WHOLE_SIZE, 0, &mapped), "map");
    pixels_ = static_cast<const uint32_t*>(mapped);

    auto layout_info =
        structure<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    check(DEVICE_CALL(vkCreatePipelineLayout)(device_, &layout_info, nullptr, &layout_), "layout");
    layer_pipeline_ = pipeline(layered_storage_layer_vertex, 0);
    view_pipeline_ = pipeline(layered_storage_vertex, kSingleView);

    auto pool_info = structure<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    check(DEVICE_CALL(vkCreateCommandPool)(device_, &pool_info, nullptr, &pool_), "pool");
    auto command_info =
        structure<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    command_info.commandPool = pool_;
    command_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    command_info.commandBufferCount = 1;
    check(DEVICE_CALL(vkAllocateCommandBuffers)(device_, &command_info, &command_), "commands");
    auto fence_info = structure<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
    check(DEVICE_CALL(vkCreateFence)(device_, &fence_info, nullptr, &fence_), "fence");
}

Fixture::~Fixture() {
    DEVICE_CALL(vkDestroyFence)(device_, fence_, nullptr);
    DEVICE_CALL(vkDestroyCommandPool)(device_, pool_, nullptr);
    DEVICE_CALL(vkDestroyPipeline)(device_, view_pipeline_, nullptr);
    DEVICE_CALL(vkDestroyPipeline)(device_, layer_pipeline_, nullptr);
    DEVICE_CALL(vkDestroyPipelineLayout)(device_, layout_, nullptr);
    DEVICE_CALL(vkDestroyBuffer)(device_, readback_, nullptr);
    DEVICE_CALL(vkFreeMemory)(device_, readback_memory_, nullptr);
    DEVICE_CALL(vkDestroyImageView)(device_, view_, nullptr);
    DEVICE_CALL(vkDestroyImage)(device_, image_, nullptr);
    DEVICE_CALL(vkFreeMemory)(device_, image_memory_, nullptr);
    DEVICE_CALL(vkDestroyDevice)(device_, nullptr);
    instance_function<PFN_vkDestroyInstance>(instance_, "vkDestroyInstance")(instance_, nullptr);
}

void Fixture::layout(VkImageLayout from, VkImageLayout to) {
    auto barrier = structure<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image_;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, kLayers};
    DEVICE_CALL(vkCmdPipelineBarrier)(command_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

Recording Fixture::record(const Scene& scene) {
    discard();
    const uint32_t buffers = command_buffers.load();
    {
        std::lock_guard lock(counter_mutex);
        [recording_allocators removeAllObjects];
    }

    auto begin = structure<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    check(DEVICE_CALL(vkBeginCommandBuffer)(command_, &begin), "begin");
    /* A multiview pass clears the layers of its views only. */
    layout(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkClearColorValue black{};
    const VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, kLayers};
    DEVICE_CALL(vkCmdClearColorImage)(
        command_, image_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &whole);
    layout(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    auto color = structure<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
    color.imageView = view_;
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    auto rendering = structure<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
    rendering.renderArea = {{0, 0}, {kWidth, kHeight}};
    rendering.layerCount = scene.view_mask != 0 ? kViewPassLayers : kLayers;
    rendering.viewMask = scene.view_mask;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &color;
    DEVICE_CALL(vkCmdBeginRendering)(command_, &rendering);
    DEVICE_CALL(vkCmdBindPipeline)(command_, VK_PIPELINE_BIND_POINT_GRAPHICS,
        scene.view_mask != 0 ? view_pipeline_ : layer_pipeline_);
    const auto draw = DEVICE_CALL(vkCmdDraw);
    for (uint32_t i = 0; i < scene.draws; ++i)
        draw(command_, 3, 1, 0, i);
    if (scene.clear) {
        VkClearAttachment red{};
        red.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        red.clearValue.color = {{1.0f, 0.0f, 0.0f, 1.0f}};
        const VkClearRect rectangle{{{0, int32_t(kClearRow)}, {kWidth, kClearRows}}, 0, 1};
        DEVICE_CALL(vkCmdClearAttachments)(command_, 1, &red, 1, &rectangle);
        DEVICE_CALL(vkCmdBindPipeline)(command_, VK_PIPELINE_BIND_POINT_GRAPHICS, view_pipeline_);
        for (uint32_t i = 0; i < scene.draws; ++i)
            draw(command_, 3, 1, 0, scene.draws + i);
    }
    DEVICE_CALL(vkCmdEndRendering)(command_);
    layout(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, kLayers};
    copy.imageExtent = {kWidth, kHeight, 1};
    DEVICE_CALL(vkCmdCopyImageToBuffer)(
        command_, image_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback_, 1, &copy);
    auto barrier = structure<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    DEVICE_CALL(vkCmdPipelineBarrier)(command_, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);

    Recording recording;
    recording.result = DEVICE_CALL(vkEndCommandBuffer)(command_);
    recording.command_buffers = command_buffers.load() - buffers;
    std::lock_guard lock(counter_mutex);
    recording.allocators = uint32_t(recording_allocators.count);
    for (id<MTL4CommandAllocator> allocator in recording_allocators)
        recording.largest_allocator =
            std::max(recording.largest_allocator, uint64_t([allocator allocatedSize]));
    /* Holding them would keep the driver's releases from freeing anything. */
    [recording_allocators removeAllObjects];
    return recording;
}

std::vector<uint32_t> Fixture::run(uint64_t* footprint_growth) {
    check(DEVICE_CALL(vkResetFences)(device_, 1, &fence_), "reset fence");
    auto submit = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &command_;
    Footprint sample;
    const VkResult submitted = DEVICE_CALL(vkQueueSubmit)(queue_, 1, &submit, fence_);
    const VkResult waited = submitted != VK_SUCCESS
        ? submitted
        : DEVICE_CALL(vkWaitForFences)(device_, 1, &fence_, VK_TRUE, kTimeoutNanoseconds);
    const uint64_t growth = sample.finish();
    check(waited, "submit");
    await_handlers();
    if (footprint_growth != nullptr)
        *footprint_growth = growth;
    return {pixels_, pixels_ + kWidth * kHeight * kLayers};
}

/* ---- the checks -------------------------------------------------------- */

uint32_t pixel_of(uint32_t cell) {
    return (cell & 255u) | ((cell >> 8) << 8) | (128u << 16) | (255u << 24);
}

/* The pixels a scene's pass leaves in the image's layers. */
std::vector<uint32_t> expected(const Scene& scene) {
    std::vector<uint32_t> pixels(kWidth * kHeight * kLayers, 0u);
    const uint32_t draws = scene.clear ? 2 * scene.draws : scene.draws;
    for (uint32_t cell = 0; cell < draws; ++cell) {
        const uint32_t layer = scene.view_mask != 0 ? 1u : cell % kLayers;
        pixels[layer * kWidth * kHeight + cell] = pixel_of(cell);
    }
    if (scene.clear) {
        const auto first = pixels.begin() + kWidth * kHeight + kClearRow * kWidth;
        std::fill(first, first + kClearRows * kWidth, 0xff0000ffu);
    }
    return pixels;
}

uint32_t failures = 0;

/* Records a failure and goes on, so that one run reports every guard. */
void expect(bool condition, const std::string& what) {
    if (condition)
        return;
    std::printf("FAIL layered storage: %s\n", what.c_str());
    ++failures;
}

void image(const std::string& name, const std::vector<uint32_t>& pixels, const Scene& scene) {
    const auto want = expected(scene);
    size_t differing = 0;
    for (size_t i = 0; i < want.size(); ++i)
        differing += pixels[i] != want[i];
    expect(differing == 0, name + ": " + std::to_string(differing) + " pixels differ");
}

void layer_selecting(Fixture& fixture) {
    const Scene scene{0, kDraws, false};
    const Recording recording = fixture.record(scene);
    check(recording.result, "record");
    require(recording.command_buffers >= kDraws,
        "the layered draws did not restart: the test would guard nothing");
    uint32_t handlers = 0;
    uint32_t resets = 0;
    {
        std::lock_guard lock(counter_mutex);
        handlers = feedback_handlers;
        resets = allocator_resets.load();
    }
    uint64_t growth = 0;
    const auto pixels = fixture.run(&growth);
    uint32_t handed_back = 0;
    {
        std::lock_guard lock(counter_mutex);
        /* One part for each draw. */
        require(latest_handler >= handlers + kDraws, "the parts' completions were not counted");
        handed_back = resets_at_latest_handler - resets;
    }
    std::printf("layered storage: %u layer-selecting draws took %u command buffers on %u "
                "allocators of at most %llu KiB; %u handed back before the last part completed; "
                "footprint peak +%llu MiB\n",
        kDraws, recording.command_buffers, recording.allocators,
        static_cast<unsigned long long>(recording.largest_allocator >> 10), handed_back,
        static_cast<unsigned long long>(growth >> 20));
    expect(recording.largest_allocator <= kAllocatorLimit,
        "a command allocator holds " + std::to_string(recording.largest_allocator >> 20) + " MiB");
    /* The parts complete in order, so all but the last few allocators are
     * done with long before the last one. */
    expect(handed_back >= recording.allocators / 2 && handed_back != 0,
        "only " + std::to_string(handed_back) + " of " + std::to_string(recording.allocators) +
            " allocators were handed back before the last part completed");
    image("layer-selecting draws", pixels, scene);
}

/* Returns the command buffers the draws took. */
uint32_t single_view(Fixture& fixture) {
    const Scene scene{kSingleView, kSingleViewDraws, false};
    const Recording recording = fixture.record(scene);
    check(recording.result, "record");
    std::printf("layered storage: %u single-view multiview draws took %u command buffers on %u "
                "allocators of at most %llu KiB\n",
        kSingleViewDraws, recording.command_buffers, recording.allocators,
        static_cast<unsigned long long>(recording.largest_allocator >> 10));
    /* The recording's own, and the one a multiview pass begins. */
    expect(recording.command_buffers <= 2,
        "a single-view multiview pass restarts per draw: " +
            std::to_string(recording.command_buffers) + " command buffers");
    /* The driver keeps allocators of the pass before, with their storage; a
     * recording uses that storage and moves on only once it has grown one. */
    expect(recording.allocators == 1,
        "a small recording left a kept allocator: " + std::to_string(recording.allocators) +
            " allocators");
    image("single-view draws", fixture.run(), scene);
    return recording.command_buffers;
}

void clear_in_view(Fixture& fixture, uint32_t draws_alone) {
    const Scene scene{kSingleView, kClearDraws, true};
    const Recording recording = fixture.record(scene);
    check(recording.result, "record");
    std::printf("layered storage: a clear of attachments between %u single-view draws took %u "
                "command buffers\n",
        2 * kClearDraws, recording.command_buffers);
    /* The clear restarts, or its layer is lost; the draws around it do not. */
    expect(recording.command_buffers == draws_alone + 1,
        "a clear of attachments in a single-view multiview pass took " +
            std::to_string(recording.command_buffers) + " command buffers, " +
            std::to_string(draws_alone) + " without it");
    image("clear of attachments", fixture.run(), scene);
}

void refused_allocator(Fixture& fixture) {
    const Scene scene{0, kDraws, false};
    fixture.discard();
    allocators_before_refusal = kAllocatorsBeforeRefusal;
    const uint32_t resets = allocator_resets.load();
    const Recording refused = fixture.record(scene);
    allocators_before_refusal = -1;
    fixture.discard();
    const uint32_t given_back = allocator_resets.load() - resets;
    std::printf("layered storage: a refused allocator gave result %d after %u command buffers on "
                "%u allocators, %u given back\n",
        int(refused.result), refused.command_buffers, refused.allocators, given_back);
    expect(refused.result == VK_ERROR_OUT_OF_DEVICE_MEMORY,
        "a recording refused an allocator late in a pass did not fail");
    /* The driver resets every allocator it is handed back. */
    expect(given_back >= refused.allocators,
        "a failed recording kept command allocators: " + std::to_string(given_back) + " of " +
            std::to_string(refused.allocators) + " given back");
    const Recording again = fixture.record(scene);
    check(again.result, "record after a refusal");
    image("draws after a refused recording", fixture.run(), scene);
}

} // namespace

int main() {
    try {
        count_metal();
        Fixture fixture;
        layer_selecting(fixture);
        clear_in_view(fixture, single_view(fixture));
        refused_allocator(fixture);
        if (failures != 0)
            return 1;
        std::puts("PASS layered storage");
        return 0;
    } catch (const std::exception& error) {
        std::printf("FAIL layered storage: %s\n", error.what());
        return 1;
    }
}
