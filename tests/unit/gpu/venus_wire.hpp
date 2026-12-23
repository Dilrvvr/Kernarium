// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// What the tests that drive the Venus renderer in-process share: the
// renderer's entry points, and a little-endian encoder for the guest's command
// stream in the Venus driver's layout. The guest chooses every object id, so a
// test needs no reply stream to use an object.

#include <cstdint>
#include <cstring>
#include <vector>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

// vkr_renderer.h's public entry points, declared here to avoid its internal
// include web. The renderer runs the Venus dispatch synchronously on the
// calling thread and returns false once the context is lost.
extern "C" {
constexpr std::uint32_t vkrRendererThreadSync = 1u << 0;
constexpr std::uint32_t vkrRendererAsyncFenceCb = 1u << 1;
constexpr std::uint32_t virtgpuDrmCapsetVenus = 4;
constexpr std::uint32_t blobFlagUseMappable = 1;
struct vkr_renderer_callbacks {
    void (*debug_logger)(int, const char*, void*);
    void (*retire_fence)(std::uint32_t, std::uint32_t, std::uint64_t);
    void (*context_fatal)(std::uint32_t);
};
bool vkr_renderer_init(std::uint32_t flags, const vkr_renderer_callbacks* cbs);
void vkr_renderer_fini();
// What a host that allows ray tracing says before it starts the renderer.
void vkr_renderer_set_ray_tracing_allowed(bool allowed);
bool vkr_renderer_create_context(
    std::uint32_t ctxId, std::uint32_t ctxFlags, std::uint32_t nlen, const char* name);
void vkr_renderer_destroy_context(std::uint32_t ctxId);
bool vkr_renderer_submit_cmd(std::uint32_t ctxId, void* cmd, std::uint32_t size);
// vulkanInfo is a struct virgl_resource_vulkan_info the renderer fills only
// for an opaque resource; the shared-memory reply stream leaves it alone.
bool vkr_renderer_create_resource(std::uint32_t ctxId, std::uint32_t resId,
    std::uint64_t blobId, std::uint64_t blobSize, std::uint32_t blobFlags,
    int* fdType, int* fd, std::uint32_t* mapInfo, void* vulkanInfo);
void vkr_renderer_destroy_resource(std::uint32_t ctxId, std::uint32_t resId);
}

namespace uml::gpu::testing::venus {

// The Venus command type numbers the tests use.
enum Cmd : std::uint32_t {
    createInstance = 0, enumeratePhysicalDevices = 2, getPhysicalDeviceProperties = 6,
    getPhysicalDeviceMemoryProperties = 8,
    createDevice = 11, enumerateDeviceExtensionProperties = 14,
    allocateMemory = 21, freeMemory = 22, bindBufferMemory = 28, bindImageMemory = 29,
    getBufferMemoryRequirements = 30, getImageMemoryRequirements = 31,
    getQueryPoolResults = 49,
    createFence = 35, waitForFences = 39,
    createSemaphore = 40, createQueryPool = 47, createBuffer = 50, destroyBuffer = 51,
    createImage = 54, destroyImage = 55, createImageView = 57,
    destroyImageView = 58, createShaderModule = 59, createPipelineCache = 61,
    destroyPipelineCache = 62, getPipelineCacheData = 63, mergePipelineCaches = 64,
    createGraphicsPipelines = 65,
    createComputePipelines = 66, createPipelineLayout = 68,
    freeDescriptorSets = 78, updateDescriptorSets = 79, createFramebuffer = 80,
    createRenderPass = 82,
    createCommandPool = 85, resetCommandPool = 87, allocateCommandBuffers = 88,
    freeCommandBuffers = 89, beginCommandBuffer = 90, endCommandBuffer = 91, resetCommandBuffer = 92,
    createAccelerationStructureKHR = 304, cmdEndRendering2KHR = 346,
    cmdCopyBuffer = 112,
    cmdCopyBufferToImage = 115, cmdBeginRenderPass = 133,
    cmdEndRenderPass = 135, bindBufferMemory2 = 138, bindImageMemory2 = 139,
    getImageMemoryRequirements2 = 144, getBufferMemoryRequirements2 = 145,
    enumerateInstanceVersion = 137, getPhysicalDeviceFeatures2 = 147, getDeviceQueue2 = 155,
    createSamplerYcbcrConversion = 156,
    getDescriptorSetLayoutSupport = 164, createRenderPass2 = 167,
    cmdBeginRenderPass2 = 168, queueSubmit2 = 206,
    cmdBindVertexBuffers2 = 220,
    cmdSetColorWriteEnableEXT = 254,
    cmdSetDepthClampEnableEXT = 257,
    cmdBindDescriptorSets2 = 289, cmdPushConstants2 = 290, cmdPushDescriptorSet2 = 291,
    createRayTracingPipelinesKHR = 321,
    getRenderingAreaGranularity = 280,
    getPhysicalDeviceCalibrateableTimeDomainsKHR = 235, getCalibratedTimestampsKHR = 236,
    getPhysicalDeviceFragmentShadingRatesKHR = 277, getPhysicalDeviceMultisamplePropertiesEXT = 284,
    getPhysicalDeviceCooperativeMatrixPropertiesKHR = 331, getPhysicalDeviceDescriptorSizeEXT = 343,
    setReplyCommandStream = 178, getImageDrmFormatModifierProperties = 187,
    createRing = 188, destroyRing = 189, notifyRing = 190,
    submitVirtqueueSeqno = 251, waitVirtqueueSeqno = 252, waitRingSeqno = 253,
    getSemaphoreCounterValue = 172, waitSemaphores = 173, signalSemaphore = 174,
    resetFenceResource = 244, waitSemaphoreResource = 245,
    importSemaphoreResource = 246, copyImageToImage = 295, transitionImageLayout = 296,
    copyImageToMemory = 297, copyMemoryToImage = 298,
    cmdCopyMemoryToImage = 356, cmdCopyImageToMemory = 357,
    cmdCopyQueryPoolResultsToMemory = 360,
    createAccelerationStructure = 304, cmdBuildAccelerationStructuresIndirect = 307,
    cmdCopyAccelerationStructure = 313, cmdCopyAccelerationStructureToMemory = 314,
    cmdCopyMemoryToAccelerationStructure = 315, getAccelerationStructureDeviceAddress = 316,
    getDeviceAccelerationStructureCompatibility = 318, getAccelerationStructureBuildSizes = 319,
    createAccelerationStructure2 = 370,
    cmdDrawMeshTasksIndirect2EXT = 368, cmdDrawMeshTasksIndirectCount2EXT = 369,
    createPipelineBinaries = 371, destroyPipelineBinary = 372, getPipelineKey = 373,
    getPipelineBinaryData = 374, releaseCapturedPipelineData = 375,
    // The commands of a command buffer that carry an index, a first and a count,
    // or an attachment or set number, which a guest chooses.
    createDescriptorSetLayout = 72, createDescriptorPool = 74, allocateDescriptorSets = 77,
    createBufferView = 52, getPhysicalDeviceProperties2 = 148, destroyPipelineLayout = 69,
    destroyDescriptorSetLayout = 73,
    destroyDescriptorPool = 75, resetDescriptorPool = 76,
    createSampler = 70, resetQueryPool = 171,
    cmdSetViewport = 94, cmdSetScissor = 95, cmdBindDescriptorSets = 103,
    cmdBindVertexBuffers = 105, cmdClearAttachments = 121, cmdPushConstants = 132,
    cmdBindTransformFeedbackBuffersEXT = 181, cmdBeginTransformFeedbackEXT = 182,
    cmdBeginQueryIndexedEXT = 184, cmdEndQueryIndexedEXT = 185,
    cmdEndTransformFeedbackEXT = 183, cmdDrawIndirectByteCountEXT = 186,
    cmdDrawIndirectByteCount2EXT = 367,
    cmdBeginRendering = 213, cmdEndRendering = 214,
    cmdSetViewportWithCount = 218, cmdSetScissorWithCount = 219,
    cmdPushDescriptorSet = 249, cmdSetVertexInputEXT = 255,
    cmdBeginConditionalRenderingEXT = 240, cmdBeginConditionalRendering2EXT = 363,
    destroyQueryPool = 48, cmdWriteTimestamp = 130, cmdNextSubpass2 = 169, cmdEndRenderPass2 = 170,
    cmdWriteAccelerationStructuresPropertiesKHR = 317,
    cmdBeginQuery = 127, cmdEndQuery = 128, cmdResetQueryPool = 129,
    cmdCopyQueryPoolResults = 131, cmdNextSubpass = 134, cmdWriteTimestamp2 = 205,
    cmdDrawIndirect = 108, cmdDrawIndexedIndirect = 109, cmdDispatchIndirect = 111,
    getBufferDeviceAddress = 175,
    cmdCopyQueryPoolResultsToMemoryKHR = 360,
    cmdDrawIndirect2KHR = 352, cmdDrawIndexedIndirect2KHR = 353, cmdDispatchIndirect2KHR = 354,
    cmdDrawIndirectCount2KHR = 361, cmdDrawIndexedIndirectCount2KHR = 362,
    cmdUpdateBuffer = 117, cmdFillBuffer = 118, cmdDrawIndirectCount = 165,
    cmdDrawIndexedIndirectCount = 166,
    cmdCopyBuffer2 = 207, cmdCopyBufferToImage2 = 209, cmdCopyImageToBuffer2 = 210,
    cmdBindIndexBuffer3KHR = 350, cmdCopyMemoryKHR = 355, cmdCopyMemoryToImageKHR = 356,
    cmdCopyImageToMemoryKHR = 357, cmdUpdateMemoryKHR = 358,
    cmdSetColorBlendEnableEXT = 264, cmdSetColorBlendEquationEXT = 265,
    cmdSetColorWriteMaskEXT = 266, cmdSetColorBlendAdvancedEXT = 272,
    cmdSetSampleLocationsEXT = 283, cmdSetRenderingAttachmentLocations = 287,
    cmdSetRenderingInputAttachmentIndices = 288, cmdBindVertexBuffers3KHR = 351,
    cmdBindTransformFeedbackBuffers2EXT = 364, cmdBeginTransformFeedback2EXT = 365,
    cmdEndTransformFeedback2EXT = 366,
};

// A little-endian Venus wire encoder in the driver's layout.
class Stream {
public:
    void u32(std::uint32_t v) { append(&v, 4); }
    void u64(std::uint64_t v) { append(&v, 8); }
    void ptr(bool present) { u64(present ? 1 : 0); }
    void arraySize(std::uint64_t n) { u64(n); }
    void f32(float v) { std::uint32_t b; std::memcpy(&b, &v, 4); u32(b); }
    // A blob array of `size` bytes, padded to a multiple of four.
    void blob(const void* data, std::size_t size)
    {
        append(data, size);
        static constexpr std::uint8_t pad[4] = {};
        append(pad, (4 - size % 4) % 4);
    }
    // A string in an array of strings: its size with the terminator, then its
    // characters.
    void string(const char* text)
    {
        const std::size_t size = std::strlen(text) + 1;
        arraySize(size);
        blob(text, size);
    }
    void command(Cmd type, bool reply = false)
    {
        u32(type);
        u32(reply ? 1 : 0 /* VK_COMMAND_GENERATE_REPLY_BIT_EXT */);
    }
    [[nodiscard]] std::vector<std::uint8_t>& bytes() { return bytes_; }
    [[nodiscard]] std::uint32_t size() const
    {
        return static_cast<std::uint32_t>(bytes_.size());
    }

private:
    void append(const void* data, std::size_t n)
    {
        const auto* p = static_cast<const std::uint8_t*>(data);
        bytes_.insert(bytes_.end(), p, p + n);
    }
    std::vector<std::uint8_t> bytes_;
};

// What a device enables beyond its one queue.
struct DeviceExtras {
    std::vector<const char*> extensions;   // device extension names
    bool pipelineBinaries = false;         // VkPhysicalDevicePipelineBinaryFeaturesKHR, on
    // The type of every other feature structure to chain, each a single
    // VkBool32 that is on.
    std::vector<std::uint32_t> features;
    // A VkDeviceGroupDeviceCreateInfo of one physical device, which is the null
    // handle.
    bool groupOfTheNullPhysicalDevice = false;
    // A VkPhysicalDeviceVulkan13Features with synchronization2, dynamicRendering
    // or both on and every other feature off.
    bool vulkan13Synchronization2 = false;
    bool vulkan13DynamicRendering = false;
    // A VkPhysicalDeviceVulkan14Features with maintenance5 on and every other
    // feature off.
    bool vulkan14Maintenance5 = false;
    // A VkPhysicalDeviceFeatures2 with multiViewport on and every other
    // feature off.
    bool multiViewport = false;
};

// What the fields of one chained structure of a device's create info encode.
inline void encodeChainedFields(Stream& s, std::uint32_t type, const DeviceExtras& extras = {})
{
    if (type == VK_STRUCTURE_TYPE_DEVICE_GROUP_DEVICE_CREATE_INFO) {
        s.u32(1); s.arraySize(1); s.u64(0);
    } else if (type == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) {
        // robustImageAccess to maintenance4, in the order the structure has them;
        // synchronization2 is the tenth and dynamicRendering the thirteenth.
        for (std::uint32_t feature = 0; feature < 15; ++feature)
            s.u32((feature == 9 && extras.vulkan13Synchronization2) ||
                    (feature == 12 && extras.vulkan13DynamicRendering)
                    ? VK_TRUE : VK_FALSE);
    } else if (type == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
        // The 55 features of VkPhysicalDeviceFeatures, in the order it has
        // them; multiViewport is the nineteenth.
        for (std::uint32_t feature = 0; feature < 55; ++feature)
            s.u32(feature == 18 ? VK_TRUE : VK_FALSE);
    } else if (type == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR) {
        // accelerationStructure on, and capture and replay, indirect build, host
        // commands and update after bind off.
        for (const VkBool32 feature : {1, 0, 0, 0, 0})
            s.u32(feature);
    } else if (type == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR) {
        // attachmentFragmentShadingRate on, and the pipeline and primitive rates off.
        for (const VkBool32 feature : {0, 0, 1})
            s.u32(feature);
    } else if (type == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT) {
        // meshShader on, and the task shader, multiview, primitive rate and
        // queries off.
        for (const VkBool32 feature : {0, 1, 0, 0, 0})
            s.u32(feature);
    } else if (type == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR) {
        // rayTracingPipeline on, and capture and replay, mixed use, indirect
        // trace and primitive culling off.
        for (const VkBool32 feature : {1, 0, 0, 0, 0})
            s.u32(feature);
    } else if (type == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_2D_VIEW_OF_3D_FEATURES_EXT) {
        // image2DViewOf3D and sampler2DViewOf3D, both on.
        for (const VkBool32 feature : {1, 1})
            s.u32(feature);
    } else if (type == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES) {
        // The twenty features in the order the structure has them; the partially
        // bound and the variable descriptor count are the eighteenth and the
        // nineteenth.
        for (std::uint32_t feature = 0; feature < 20; ++feature)
            s.u32(feature == 17 || feature == 18 ? VK_TRUE : VK_FALSE);
    } else if (type == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES) {
        // inlineUniformBlock on, and its update after bind off.
        for (const VkBool32 feature : {1, 0})
            s.u32(feature);
    } else if (type == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES) {
        // multiview on, and in geometry and tessellation shaders off.
        for (const VkBool32 feature : {1, 0, 0})
            s.u32(feature);
    } else if (type == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES) {
        // globalPriorityQuery to pushDescriptor, in the order the structure has
        // them; maintenance5 is the sixteenth.
        for (std::uint32_t feature = 0; feature < 21; ++feature)
            s.u32(feature == 15 ? VK_TRUE : VK_FALSE);
    } else {
        s.u32(VK_TRUE);
    }
}

// vkCreateDevice of the physical device physDevId, a device with one queue and
// the extensions and features `extras` names, under the guest's id deviceId.
inline void encodeCreateDevice(Stream& s, std::uint64_t physDevId, std::uint64_t deviceId,
    const DeviceExtras& extras = {}, bool reply = false)
{
    s.command(createDevice, reply);
    s.u64(physDevId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    // Each chained structure encodes its type, then the rest of the chain, then
    // its own fields, so the fields follow the chain in reverse.
    std::vector<std::uint32_t> chain = extras.features;
    if (extras.pipelineBinaries)
        chain.push_back(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR);
    if (extras.vulkan13Synchronization2 || extras.vulkan13DynamicRendering)
        chain.push_back(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
    if (extras.vulkan14Maintenance5)
        chain.push_back(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES);
    if (extras.multiViewport)
        chain.push_back(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
    if (extras.groupOfTheNullPhysicalDevice)
        chain.push_back(VK_STRUCTURE_TYPE_DEVICE_GROUP_DEVICE_CREATE_INFO);
    for (const std::uint32_t type : chain) {
        s.ptr(true);
        s.u32(type);
    }
    s.ptr(false);
    for (std::size_t i = chain.size(); i-- > 0;)
        encodeChainedFields(s, chain[i], extras);
    s.u32(0);                       // flags
    s.u32(1); s.arraySize(1);       // one queue family
    s.u32(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO); s.u64(0);
    s.u32(0); s.u32(0); s.u32(1);
    s.arraySize(1); s.f32(1.0F);
    s.u32(0); s.arraySize(0);       // layers
    s.u32(static_cast<std::uint32_t>(extras.extensions.size()));
    s.arraySize(extras.extensions.size());
    for (const char* extension : extras.extensions)
        s.string(extension);
    s.ptr(false);                   // pEnabledFeatures
    s.ptr(false);                   // pAllocator
    s.ptr(true); s.u64(deviceId);
}

// An instance of the given API version and its one physical device, under the
// ids the caller chooses.
inline void encodeInstance(Stream& s, std::uint32_t apiVersion,
    std::uint64_t instanceId, std::uint64_t physDevId)
{
    s.command(createInstance);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO); s.u64(0);
    s.u32(0);                       // flags
    s.ptr(true);                    // pApplicationInfo
    s.u32(VK_STRUCTURE_TYPE_APPLICATION_INFO); s.u64(0);
    s.arraySize(0); s.u32(0); s.arraySize(0); s.u32(0);
    s.u32(apiVersion);
    s.u32(0); s.arraySize(0);       // layers
    s.u32(0); s.arraySize(0);       // extensions
    s.ptr(false);                   // pAllocator
    s.ptr(true); s.u64(instanceId);

    s.command(enumeratePhysicalDevices);
    s.u64(instanceId);
    s.ptr(true); s.u32(1);
    s.arraySize(1); s.u64(physDevId);
}

// An instance of the given API version, its one physical device, and a device
// with one queue and the extensions and features `extras` names (none by
// default), under the ids the caller chooses.
inline void encodeInstanceAndDevice(Stream& s, std::uint32_t apiVersion,
    std::uint64_t instanceId, std::uint64_t physDevId, std::uint64_t deviceId,
    const DeviceExtras& extras = {})
{
    encodeInstance(s, apiVersion, instanceId, physDevId);
    encodeCreateDevice(s, physDevId, deviceId, extras);
}

} // namespace uml::gpu::testing::venus
