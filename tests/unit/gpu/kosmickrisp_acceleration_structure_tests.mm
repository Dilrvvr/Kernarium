// SPDX-License-Identifier: GPL-2.0-or-later

// Acceleration structures of the host Vulkan driver, through the Vulkan
// interface alone, with Metal's validation layer on.
//
// "on", which is also what no argument means, sets the switch that is off by
// default, then builds, updates, compacts, copies and serializes bottom- and
// top-level structures on a device that advertises ray tracing, and traces
// each result with a compute kernel of Metal's own: the structure's memory is a
// placement heap the driver hands out, so the test makes a Metal object over
// the same bytes and gives its resource id to the kernel. Nothing here needs
// a Vulkan shader stage that traces.
//
// "off" is the same device without the switch: it must advertise nothing and
// keep the one memory type every other device has.
//
// The process exits with 77 when the GPU has no ray tracing hardware.

#include "kosmickrisp_ray_tracing_support.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

namespace {

using namespace uml::gpu::test::rt;

// ---- Metal side ----------------------------------------------------------

struct RayIn {
    float origin[4]; // w is the minimum distance
    float direction[4]; // w is the maximum distance
    uint32_t params[4]; // mask, cull mode (0 none, 1 back, 2 front)
};

struct HitOut {
    float distance_barycentrics[4];
    uint32_t type_primitive_instance_user[4];
    uint32_t front_geometry[4];
};

constexpr const char* kTraceSource = R"(
#include <metal_stdlib>
#include <metal_raytracing>
using namespace metal;
using namespace metal::raytracing;
struct Handle { instance_acceleration_structure tlas; };
struct RayIn { float4 o; float4 d; uint4 p; };
struct HitOut { float4 a; uint4 b; uint4 c; };
kernel void trace(const device Handle *h [[buffer(0)]], const device RayIn *rays [[buffer(1)]],
                  device HitOut *out [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    RayIn in = rays[i];
    ray r;
    r.origin = in.o.xyz; r.min_distance = in.o.w;
    r.direction = in.d.xyz; r.max_distance = in.d.w;
    intersection_params p;
    if (in.p.y == 1) p.set_triangle_cull_mode(triangle_cull_mode::back);
    if (in.p.y == 2) p.set_triangle_cull_mode(triangle_cull_mode::front);
    intersection_query<triangle_data, instancing> q;
    q.reset(r, h->tlas, in.p.x, p);
    while (q.next()) {
        if (q.get_candidate_intersection_type() == intersection_type::triangle) q.commit_triangle_intersection();
    }
    HitOut o;
    o.a = float4(-1.0f); o.b = uint4(0); o.c = uint4(0);
    if (q.get_committed_intersection_type() == intersection_type::triangle) {
        float2 bary = q.get_committed_triangle_barycentric_coord();
        o.a = float4(q.get_committed_distance(), bary.x, bary.y, 0.0f);
        o.b = uint4(1, q.get_committed_primitive_id(), q.get_committed_instance_id(), q.get_committed_user_instance_id());
        o.c = uint4(q.is_committed_triangle_front_facing() ? 1 : 0, q.get_committed_geometry_id(), 0, 0);
    }
    out[i] = o;
}
)";

// The Metal heap behind a Vulkan allocation.
id<MTLHeap> heap_object(Device& d, const Buffer& buffer) {
    auto info = structure<VkMemoryGetMetalHandleInfoEXT>(
        VK_STRUCTURE_TYPE_MEMORY_GET_METAL_HANDLE_INFO_EXT);
    info.memory = buffer.memory;
    info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLHEAP_BIT_EXT;
    void* handle = nullptr;
    check(d.GetMemoryMetalHandleEXT(d.device, &info, &handle), "vkGetMemoryMetalHandleEXT");
    require(handle != nullptr, "no heap handle");
    return (__bridge id<MTLHeap>)handle;
}

struct Metal {
    id<MTLDevice> device;
    id<MTL4CommandQueue> queue;
    id<MTL4CommandAllocator> allocator;
    id<MTL4ArgumentTable> table;
    id<MTLResidencySet> residency;
    id<MTLComputePipelineState> pipeline;
    NSMutableArray* objects = [NSMutableArray array];
    std::vector<void*> heaps;
    uint64_t pad = 0;
    uint64_t heap_alignment = 256;

    explicit Metal(id<MTLDevice> metal_device) : device(metal_device) {
        NSError* error = nil;
        id<MTL4Compiler> compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new]
                                                                error:&error];
        require(compiler != nil, "no Metal compiler");
        queue = [device newMTL4CommandQueue];
        allocator = [device newCommandAllocator];
        auto* arguments = [MTL4ArgumentTableDescriptor new];
        arguments.maxBufferBindCount = 8;
        table = [device newArgumentTableWithDescriptor:arguments error:&error];
        auto* set_descriptor = [MTLResidencySetDescriptor new];
        set_descriptor.initialCapacity = 64;
        residency = [device newResidencySetWithDescriptor:set_descriptor error:&error];
        require(residency != nil, "no residency set");
        [queue addResidencySet:residency];

        auto* options = [MTLCompileOptions new];
        options.languageVersion = MTLLanguageVersion4_1;
        auto* library_descriptor = [MTL4LibraryDescriptor new];
        library_descriptor.source = @(kTraceSource);
        library_descriptor.options = options;
        id<MTLLibrary> library = [compiler newLibraryWithDescriptor:library_descriptor
                                                              error:&error];
        if (!library)
            uml::testing::fail(
                std::string("trace kernel: ") + error.localizedDescription.UTF8String);
        auto* function = [MTL4LibraryFunctionDescriptor new];
        function.library = library;
        function.name = @"trace";
        auto* pipeline_descriptor = [MTL4ComputePipelineDescriptor new];
        pipeline_descriptor.computeFunctionDescriptor = function;
        pipeline = [compiler newComputePipelineStateWithDescriptor:pipeline_descriptor
                                               compilerTaskOptions:nil
                                                             error:&error];
        require(pipeline != nil, "no trace pipeline");
        // What the device places a structure at, which the driver reads from
        // the device as well: a constant of one GPU is not another's.
        heap_alignment = [device heapAccelerationStructureSizeAndAlignWithSize:1024].align;
        pad = heap_alignment > 256 ? heap_alignment - 256 : 0;
    }

    id<MTLBuffer> shared(size_t length) {
        id<MTLBuffer> buffer = [device newBufferWithLength:std::max<size_t>(length, 16)
                                                   options:MTLResourceStorageModeShared];
        [residency addAllocation:buffer];
        return buffer;
    }

    // The heap of a Vulkan allocation, made resident for this queue.
    id<MTLHeap> heap_of(Device& d, const Buffer& buffer) {
        id<MTLHeap> heap = heap_object(d, buffer);
        void* handle = (__bridge void*)heap;
        if (std::find(heaps.begin(), heaps.end(), handle) == heaps.end()) {
            heaps.push_back(handle);
            [residency addAllocation:heap];
        }
        return heap;
    }

    // A Metal object over a structure the driver placed, which is how the
    // test gets the id a kernel traces through.
    uint64_t resource_id(Device& d, const As& as) {
        id<MTLHeap> heap = heap_of(d, *as.storage);
        const uint64_t offset = align_up(as.address - as.storage->address, heap_alignment);
        require(as.size > pad, "a structure is bigger than its padding");
        id<MTLAccelerationStructure> object = [heap newAccelerationStructureWithSize:as.size - pad
                                                                              offset:offset];
        require(object != nil, "no Metal object over the structure");
        [objects addObject:object];
        return object.gpuResourceID._impl;
    }

    std::vector<HitOut> trace(uint64_t tlas, std::span<const RayIn> rays) {
        require(!rays.empty() && rays.size() <= 64, "ray count");
        id<MTLBuffer> handle = shared(8);
        id<MTLBuffer> ray_buffer = shared(rays.size_bytes());
        id<MTLBuffer> hit_buffer = shared(rays.size() * sizeof(HitOut));
        std::memcpy(handle.contents, &tlas, sizeof tlas);
        std::memcpy(ray_buffer.contents, rays.data(), rays.size_bytes());
        std::memset(hit_buffer.contents, 0xee, rays.size() * sizeof(HitOut));
        [residency commit];

        [allocator reset];
        id<MTL4CommandBuffer> cmd = [device newCommandBuffer];
        [cmd beginCommandBufferWithAllocator:allocator];
        id<MTL4ComputeCommandEncoder> encoder = [cmd computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [table setAddress:handle.gpuAddress atIndex:0];
        [table setAddress:ray_buffer.gpuAddress atIndex:1];
        [table setAddress:hit_buffer.gpuAddress atIndex:2];
        [encoder setArgumentTable:table];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1)
                threadsPerThreadgroup:MTLSizeMake(rays.size(), 1, 1)];
        [encoder endEncoding];
        [cmd endCommandBuffer];

        auto* options = [MTL4CommitOptions new];
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block NSError* failure = nil;
        [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
          failure = feedback.error;
          dispatch_semaphore_signal(done);
        }];
        id<MTL4CommandBuffer> commands[1] = {cmd};
        [queue commit:commands count:1 options:options];
        require(
            dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) == 0,
            "the trace did not finish");
        require(failure == nil, "the trace failed");

        std::vector<HitOut> hits(rays.size());
        std::memcpy(hits.data(), hit_buffer.contents, hits.size() * sizeof(HitOut));
        [residency removeAllocation:handle];
        [residency removeAllocation:ray_buffer];
        [residency removeAllocation:hit_buffer];
        return hits;
    }
};

RayIn ray_down(float x, float y, uint32_t mask = 0xff, uint32_t cull = 0) {
    // From behind the plane the triangles lie in, towards +z.
    return {{x, y, -1.0f, 0.0f}, {0.0f, 0.0f, 1.0f, 100.0f}, {mask, cull, 0, 0}};
}

void expect_hit(
    const HitOut& hit, uint32_t instance, uint32_t user, uint32_t primitive, const char* what) {
    const std::string label = what;
    require(hit.type_primitive_instance_user[0] == 1, label + ": expected a hit");
    require(hit.type_primitive_instance_user[2] == instance, label + ": instance");
    require(hit.type_primitive_instance_user[3] == user, label + ": custom index");
    require(hit.type_primitive_instance_user[1] == primitive, label + ": primitive");
    require(hit.distance_barycentrics[0] > 0.99f && hit.distance_barycentrics[0] < 1.01f,
        label + ": distance");
}

void expect_miss(const HitOut& hit, const char* what) {
    require(hit.type_primitive_instance_user[0] == 0, std::string(what) + ": expected a miss");
}

// ---- Scene ---------------------------------------------------------------

// The two query forms a title reads back.
uint64_t query_property(Device& d, const As& as, VkQueryType type) {
    auto pool_info = structure<VkQueryPoolCreateInfo>(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
    pool_info.queryType = type;
    pool_info.queryCount = 1;
    VkQueryPool pool{};
    check(d.CreateQueryPool(d.device, &pool_info, nullptr, &pool), "vkCreateQueryPool");
    submit(d, [&](VkCommandBuffer cmd) {
        d.CmdResetQueryPool(cmd, pool, 0, 1);
        d.CmdWriteAccelerationStructuresPropertiesKHR(cmd, 1, &as.handle, type, pool, 0);
    });
    uint64_t value = 0;
    check(d.GetQueryPoolResults(d.device, pool, 0, 1, sizeof value, &value, sizeof value,
              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT),
        "vkGetQueryPoolResults");
    d.DestroyQueryPool(d.device, pool, nullptr);
    return value;
}

struct Header {
    uint8_t driver_uuid[16];
    uint8_t compatibility_uuid[16];
    uint64_t serialized_size;
    uint64_t deserialized_size;
    uint64_t handle_count;
};
static_assert(sizeof(Header) == 56);

// ---- The scenarios -------------------------------------------------------

// The buffer features of a format.
VkFormatFeatureFlags2 buffer_features(Device& d, VkFormat format) {
    auto properties3 = structure<VkFormatProperties3>(VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3);
    auto properties2 = structure<VkFormatProperties2>(VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2);
    properties2.pNext = &properties3;
    instance_function<PFN_vkGetPhysicalDeviceFormatProperties2>(
        d.instance, "vkGetPhysicalDeviceFormatProperties2")(d.physical, format, &properties2);
    return properties3.bufferFeatures;
}

void check_off(Device& d) {
    const auto available = device_extensions(d);
    require(!has_extension(available, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME),
        "the extension is advertised without the switch");
    require(d.memory.memoryTypeCount == 1, "one memory type without the switch");
    require(d.memory.memoryTypes[0].propertyFlags ==
            (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT),
        "the one memory type is the host-visible one");
    require((buffer_features(d, VK_FORMAT_R32G32B32_SFLOAT) &
                VK_FORMAT_FEATURE_2_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR) == 0,
        "a vertex format for builds is advertised without the switch");
    open_device(d, false);
    // The device works as it did: a buffer maps.
    Buffer buffer = make_buffer(d, 4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);
    buffer.mapped[0] = 1;
    destroy_buffer(d, buffer);
    check(d.DeviceWaitIdle(d.device), "vkDeviceWaitIdle");
    d.DestroyDevice(d.device, nullptr);
}

void check_capabilities(Device& d) {
    const auto available = device_extensions(d);
    require(has_extension(available, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME), "extension");
    require(has_extension(available, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME),
        "deferred operations");

    auto features2 =
        structure<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
    d.as_features = structure<VkPhysicalDeviceAccelerationStructureFeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR);
    features2.pNext = &d.as_features;
    instance_function<PFN_vkGetPhysicalDeviceFeatures2>(d.instance, "vkGetPhysicalDeviceFeatures2")(
        d.physical, &features2);
    require(d.as_features.accelerationStructure == VK_TRUE, "accelerationStructure");
    for (VkFormat format :
        {VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT,
            VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_A2B10G10R10_UNORM_PACK32}) {
        require((buffer_features(d, format) &
                    VK_FORMAT_FEATURE_2_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR) != 0,
            "a vertex format for builds is not advertised");
    }
    require((buffer_features(d, VK_FORMAT_R8_UNORM) &
                VK_FORMAT_FEATURE_2_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR) == 0,
        "a format builds cannot read is advertised");
    require(d.as_features.accelerationStructureIndirectBuild == VK_FALSE, "no indirect build");
    require(d.as_features.accelerationStructureHostCommands == VK_FALSE, "no host commands");
    require(d.as_features.accelerationStructureCaptureReplay == VK_FALSE, "no capture and replay");
    // Vulkan requires it of every device with acceleration structures; a
    // descriptor holds the structure's address, which a shader reads when it runs.
    require(d.as_features.descriptorBindingAccelerationStructureUpdateAfterBind == VK_TRUE,
        "update after bind");

    auto properties2 =
        structure<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
    d.as_properties = structure<VkPhysicalDeviceAccelerationStructurePropertiesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR);
    properties2.pNext = &d.as_properties;
    instance_function<PFN_vkGetPhysicalDeviceProperties2>(
        d.instance, "vkGetPhysicalDeviceProperties2")(d.physical, &properties2);
    require(d.as_properties.minAccelerationStructureScratchOffsetAlignment == kScratchAlignment,
        "scratch alignment");
    require(d.as_properties.maxInstanceCount == kMaxInstanceCount, "instance limit");
    require(d.as_properties.maxPrimitiveCount >= (1ull << 29) - 1, "primitive limit");
    require(d.as_properties.maxGeometryCount >= (1ull << 24) - 1, "geometry limit");

    // The device-only type is first, and both types are in the one heap.
    require(d.memory.memoryTypeCount == 2, "two memory types");
    require(d.memory.memoryTypes[0].propertyFlags == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        "type 0 is device only");
    require((d.memory.memoryTypes[1].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0,
        "type 1 is host visible");
    require(d.memory.memoryTypes[0].heapIndex == d.memory.memoryTypes[1].heapIndex, "one heap");
}

void run_on(Device& d) {
    check_capabilities(d);
    open_device(d, true);

    // ---- Geometry -----------------------------------------------------
    // Two triangles on the unit square, counter-clockwise seen from +z, with
    // vertices 16 bytes apart.
    const float square[4][4] = {{0, 0, 0, 0}, {1, 0, 0, 0}, {0, 1, 0, 0}, {1, 1, 0, 0}};
    const uint32_t indices[6] = {0, 1, 2, 2, 1, 3};
    Buffer vertices = make_host_buffer(d, square, sizeof square,
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR);
    Buffer index_buffer = make_host_buffer(d, indices, sizeof indices,
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR);

    // One triangle after a decoy, two components a vertex, moved by 2 in x.
    const float flat[6][2] = {{50, 50}, {51, 50}, {50, 51}, {0, 0}, {1, 0}, {0, 1}};
    Buffer flat_buffer = make_host_buffer(
        d, flat, sizeof flat, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR);
    const VkTransformMatrixKHR shift = translation(2.0f);
    Buffer transform_buffer = make_host_buffer(d, &shift, sizeof shift,
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR);

    const float box[6] = {0, 0, 0, 1, 1, 1};
    Buffer box_buffer = make_host_buffer(
        d, box, sizeof box, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR);

    Geometry quad;
    quad.flags = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR |
        VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR |
        VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    quad.add(triangles(VK_FORMAT_R32G32B32_SFLOAT, vertices.address, 16, 3, VK_INDEX_TYPE_UINT32,
                 index_buffer.address),
        range(2));
    Geometry moved;
    moved.add(triangles(VK_FORMAT_R32G32_SFLOAT, flat_buffer.address, 8, 5, VK_INDEX_TYPE_NONE_KHR,
                  0, transform_buffer.address),
        range(1, 3 * 8));

    // ---- Both bottom levels and the top level in ONE storage buffer, at
    // offsets that are not the heap's alignment. -------------------------
    const auto quad_sizes = build_sizes(d, quad);
    const auto moved_sizes = build_sizes(d, moved);
    require(quad_sizes.accelerationStructureSize % 256 == 0, "sizes are multiples of 256");
    const VkDeviceSize quad_offset = 0;
    const VkDeviceSize moved_offset =
        align_up(quad_offset + quad_sizes.accelerationStructureSize, 256);

    Instance list[7] = {};
    const auto instance_flags_none = 0u;
    const auto flip = static_cast<uint32_t>(VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR);
    Buffer instance_buffer = make_buffer(d, 7 * sizeof(VkAccelerationStructureInstanceKHR),
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, Placement::Host);
    Geometry top = tlas_geometry(instance_buffer.address, 7,
        VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR |
            VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR);
    const auto top_sizes = build_sizes(d, top);
    const VkDeviceSize top_offset =
        align_up(moved_offset + moved_sizes.accelerationStructureSize, 256);
    auto shared_storage =
        std::make_shared<Buffer>(make_buffer(d, top_offset + top_sizes.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, Placement::Device));
    As quad_as = create_as(d, shared_storage, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        quad_offset, quad_sizes.accelerationStructureSize);
    As moved_as = create_as(d, shared_storage, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        moved_offset, moved_sizes.accelerationStructureSize);
    As top_as = create_as(d, shared_storage, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
        top_offset, top_sizes.accelerationStructureSize);
    shared_storage.reset();

    // Seven instances: plain, plain, mirrored in x, face-flipped, masked 2,
    // an empty reference, and the moved triangle.
    list[0] = {translation(0), 7, 0xff, 0, instance_flags_none, quad_as.address};
    list[1] = {translation(4), 9, 0xff, 0, instance_flags_none, quad_as.address};
    list[2] = {{{{-1, 0, 0, 9}, {0, 1, 0, 0}, {0, 0, 1, 0}}}, 11, 0xff, 0, instance_flags_none,
        quad_as.address};
    list[3] = {translation(12), 13, 0xff, 0, flip, quad_as.address};
    list[4] = {translation(16), 15, 0x02, 0, instance_flags_none, quad_as.address};
    list[5] = {translation(20), 17, 0xff, 0, instance_flags_none, 0};
    list[6] = {translation(24), 19, 0xff, 0, instance_flags_none, moved_as.address};
    write_instances(instance_buffer, list);

    const VkDeviceSize scratch_size = std::max(
        {quad_sizes.buildScratchSize, moved_sizes.buildScratchSize, top_sizes.buildScratchSize});
    Buffer scratch = make_scratch(d, scratch_size);
    // All three in one command buffer: the barrier makes the bottom levels
    // visible to the instance conversion and the build of the top level.
    submit(d, [&](VkCommandBuffer cmd) {
        record_build(d, cmd, quad, quad_as, scratch);
        structure_barrier(d, cmd);
        record_build(d, cmd, moved, moved_as, scratch);
        structure_barrier(d, cmd);
        record_build(d, cmd, top, top_as, scratch);
    });

    destroy_buffer(d, scratch);

    Metal metal(heap_object(d, *top_as.storage).device);
    const uint64_t top_id = metal.resource_id(d, top_as);

    // ---- Trace the built top level -------------------------------------
    const auto trace_set = [&](uint64_t id, std::initializer_list<RayIn> rays) {
        const std::vector<RayIn> list_of_rays(rays);
        return metal.trace(id, list_of_rays);
    };
    {
        const auto hits = trace_set(top_id,
            {
                ray_down(0.25f, 0.25f),
                ray_down(0.75f, 0.75f),           // 0, 1: instance 0
                ray_down(4.25f, 0.25f),
                ray_down(4.75f, 0.75f),           // 2, 3: instance 1
                ray_down(8.75f, 0.25f),
                ray_down(8.25f, 0.75f),           // 4, 5: mirrored instance 2
                ray_down(12.25f, 0.25f),                                  // 6: flipped instance 3
                ray_down(16.25f, 0.25f, 0xff),
                ray_down(16.25f, 0.25f, 0x01),
                ray_down(16.25f, 0.25f, 0x02),                            // 7, 8, 9: masks
                ray_down(20.25f, 0.25f),                                  // 10: no reference
                ray_down(26.25f, 0.25f),
                ray_down(24.25f, 0.25f),         // 11, 12: the moved triangle
                ray_down(100.25f, 0.25f),                                 // 13: nothing there
                ray_down(0.25f, 0.25f, 0xff, 1),
                ray_down(12.25f, 0.25f, 0xff, 1),
                ray_down(8.75f, 0.25f, 0xff, 1), // 14, 15, 16: back faces culled
                ray_down(0.25f, 0.25f, 0xff, 2),
                ray_down(12.25f, 0.25f, 0xff, 2), // 17, 18: front faces culled
            });
        expect_hit(hits[0], 0, 7, 0, "instance 0 first triangle");
        expect_hit(hits[1], 0, 7, 1, "instance 0 second triangle");
        expect_hit(hits[2], 1, 9, 0, "instance 1 first triangle");
        expect_hit(hits[3], 1, 9, 1, "instance 1 second triangle");
        expect_hit(hits[4], 2, 11, 0, "mirrored instance, first triangle");
        expect_hit(hits[5], 2, 11, 1, "mirrored instance, second triangle");
        expect_hit(hits[6], 3, 13, 0, "flipped instance");
        expect_hit(hits[7], 4, 15, 0, "mask 0xff against 0x02");
        expect_miss(hits[8], "mask 0x01 against 0x02");
        expect_hit(hits[9], 4, 15, 0, "mask 0x02 against 0x02");
        expect_miss(hits[10], "instance without a bottom level");
        expect_hit(hits[11], 6, 19, 0, "the transformed triangle");
        expect_miss(hits[12], "where the transformed triangle is not");
        expect_miss(hits[13], "nothing there");

        // Facing is decided in object space, so a mirroring transform does
        // not change it, and the flip flag does. Which side is the front is
        // Metal's own default, which is Vulkan's: the same side for the plain
        // and the mirrored instance, the other for the flipped one.
        const bool front = hits[0].front_geometry[0] != 0;
        require((hits[4].front_geometry[0] != 0) == front, "mirroring does not change facing");
        require((hits[6].front_geometry[0] != 0) != front, "the flip flag changes facing");
        require((hits[14].type_primitive_instance_user[0] == 1) == front, "cull back, plain");
        require((hits[15].type_primitive_instance_user[0] == 1) != front, "cull back, flipped");
        require((hits[16].type_primitive_instance_user[0] == 1) == front, "cull back, mirrored");
        require((hits[17].type_primitive_instance_user[0] == 1) != front, "cull front, plain");
        require((hits[18].type_primitive_instance_user[0] == 1) == front, "cull front, flipped");
    }

    // ---- Update of the top level: a transform changes ------------------
    {
        list[1].transform = translation(100);
        write_instances(instance_buffer, list);
        Buffer update_scratch = make_scratch(d, top_sizes.updateScratchSize);
        top.flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
        submit(d, [&](VkCommandBuffer cmd) {
            record_build(d, cmd, top, top_as, update_scratch, &top_as);
        });
        destroy_buffer(d, update_scratch);
        const auto hits = trace_set(
            top_id, {ray_down(4.25f, 0.25f), ray_down(100.25f, 0.25f), ray_down(0.25f, 0.25f)});
        expect_miss(hits[0], "the old place of the moved instance");
        expect_hit(hits[1], 1, 9, 0, "the new place of the moved instance");
        expect_hit(hits[2], 0, 7, 0, "an instance that did not move");
    }

    // ---- Update of a bottom level, then of the top level ---------------
    {
        float doubled[4][4];
        for (int v = 0; v < 4; ++v)
            for (int c = 0; c < 4; ++c)
                doubled[v][c] = square[v][c] * 2.0f;
        std::memcpy(vertices.mapped, doubled, sizeof doubled);
        Buffer quad_scratch = make_scratch(d, quad_sizes.updateScratchSize);
        Buffer top_scratch = make_scratch(d, top_sizes.updateScratchSize);
        submit(d, [&](VkCommandBuffer cmd) {
            record_build(d, cmd, quad, quad_as, quad_scratch, &quad_as);
            structure_barrier(d, cmd);
            record_build(d, cmd, top, top_as, top_scratch, &top_as);
        });
        destroy_buffer(d, quad_scratch);
        destroy_buffer(d, top_scratch);
        const auto hits = trace_set(
            top_id, {ray_down(1.25f, 0.25f), ray_down(1.75f, 1.75f), ray_down(2.25f, 0.25f)});
        expect_hit(hits[0], 0, 7, 0, "inside the enlarged first triangle");
        expect_hit(hits[1], 0, 7, 1, "inside the enlarged second triangle");
        expect_miss(hits[2], "outside the enlarged triangles");
    }

    // ---- Compaction, a clone, serialization -----------------------------
    // The enlarged triangles are what the vertex buffer holds now.
    As fresh = build_as(d, quad);
    const uint64_t fresh_compact =
        query_property(d, fresh, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR);
    require(fresh_compact > 0 && fresh_compact <= fresh.size,
        "compacted size is no more than the size");

    Buffer one_instance = make_buffer(d, sizeof(VkAccelerationStructureInstanceKHR),
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, Placement::Host);
    // A top level over `bottom`, traced with a ray at the enlarged triangle.
    const auto trace_over = [&](const As& bottom, const char* what) {
        const Instance one[1] = {{translation(0), 3, 0xff, 0, 0, bottom.address}};
        write_instances(one_instance, one);
        Geometry over = tlas_geometry(one_instance.address, 1, 0);
        As over_as = build_as(d, over);
        const uint64_t id = metal.resource_id(d, over_as);
        const auto hits = trace_set(id, {ray_down(1.25f, 0.25f), ray_down(2.25f, 0.25f)});
        expect_hit(hits[0], 0, 3, 0, what);
        expect_miss(hits[1], what);
        destroy_as(d, over_as);
    };
    trace_over(fresh, "fresh bottom level");

    {
        As compact = create_as(d,
            std::make_shared<Buffer>(make_buffer(d, fresh_compact,
                VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, Placement::Device)),
            VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, 0, fresh_compact, d.address_commands);
        submit(d, [&](VkCommandBuffer cmd) {
            auto copy = structure<VkCopyAccelerationStructureInfoKHR>(
                VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR);
            copy.src = fresh.handle;
            copy.dst = compact.handle;
            copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR;
            d.CmdCopyAccelerationStructureKHR(cmd, &copy);
        });
        trace_over(compact, "compacted bottom level");
        destroy_as(d, compact);

        As clone = make_as(d, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, fresh.size);
        submit(d, [&](VkCommandBuffer cmd) {
            auto copy = structure<VkCopyAccelerationStructureInfoKHR>(
                VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR);
            copy.src = fresh.handle;
            copy.dst = clone.handle;
            copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR;
            d.CmdCopyAccelerationStructureKHR(cmd, &copy);
        });
        trace_over(clone, "cloned bottom level");
        destroy_as(d, clone);
    }

    {
        // Serialized and deserialized in the one process.
        const uint64_t serialized_size =
            query_property(d, fresh, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SERIALIZATION_SIZE_KHR);
        require(serialized_size > sizeof(Header), "serialization size covers the header");
        Buffer blob =
            make_buffer(d, serialized_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);
        submit(d, [&](VkCommandBuffer cmd) {
            auto copy = structure<VkCopyAccelerationStructureToMemoryInfoKHR>(
                VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_TO_MEMORY_INFO_KHR);
            copy.src = fresh.handle;
            copy.dst.deviceAddress = blob.address;
            copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_SERIALIZE_KHR;
            d.CmdCopyAccelerationStructureToMemoryKHR(cmd, &copy);
        });
        Header header;
        std::memcpy(&header, blob.mapped, sizeof header);
        require(header.serialized_size == serialized_size, "the header names the serialized size");
        require(header.deserialized_size == fresh.size,
            "the header names the size to deserialize into");
        require(header.handle_count == 0, "a bottom level has no handles");

        auto version = structure<VkAccelerationStructureVersionInfoKHR>(
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_VERSION_INFO_KHR);
        version.pVersionData = blob.mapped;
        VkAccelerationStructureCompatibilityKHR compatibility{};
        d.GetDeviceAccelerationStructureCompatibilityKHR(d.device, &version, &compatibility);
        require(compatibility == VK_ACCELERATION_STRUCTURE_COMPATIBILITY_COMPATIBLE_KHR,
            "the blob is compatible here");
        uint8_t foreign[2 * VK_UUID_SIZE];
        std::memcpy(foreign, blob.mapped, sizeof foreign);
        foreign[VK_UUID_SIZE + 3] ^= 0x5a;
        version.pVersionData = foreign;
        d.GetDeviceAccelerationStructureCompatibilityKHR(d.device, &version, &compatibility);
        require(compatibility == VK_ACCELERATION_STRUCTURE_COMPATIBILITY_INCOMPATIBLE_KHR,
            "a changed uuid is incompatible");

        As restored =
            make_as(d, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, header.deserialized_size);
        submit(d, [&](VkCommandBuffer cmd) {
            auto copy = structure<VkCopyMemoryToAccelerationStructureInfoKHR>(
                VK_STRUCTURE_TYPE_COPY_MEMORY_TO_ACCELERATION_STRUCTURE_INFO_KHR);
            copy.src.deviceAddress = blob.address;
            copy.dst = restored.handle;
            copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_DESERIALIZE_KHR;
            d.CmdCopyMemoryToAccelerationStructureKHR(cmd, &copy);
        });
        trace_over(restored, "deserialized bottom level");
        destroy_as(d, restored);
        destroy_buffer(d, blob);
    }

    {
        // A top level does not serialize to something this device takes back:
        // what Metal keeps of the structures it holds is not a handle that a
        // new place can replace, which Vulkan's serialization of one asks
        // for. The blob says so, and restoring one ends the recording.
        const uint64_t serialized_size =
            query_property(d, top_as, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SERIALIZATION_SIZE_KHR);
        Buffer blob =
            make_buffer(d, serialized_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);
        submit(d, [&](VkCommandBuffer cmd) {
            auto copy = structure<VkCopyAccelerationStructureToMemoryInfoKHR>(
                VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_TO_MEMORY_INFO_KHR);
            copy.src = top_as.handle;
            copy.dst.deviceAddress = blob.address;
            copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_SERIALIZE_KHR;
            d.CmdCopyAccelerationStructureToMemoryKHR(cmd, &copy);
        });
        Header header;
        std::memcpy(&header, blob.mapped, sizeof header);
        auto version = structure<VkAccelerationStructureVersionInfoKHR>(
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_VERSION_INFO_KHR);
        version.pVersionData = blob.mapped;
        VkAccelerationStructureCompatibilityKHR compatibility{};
        d.GetDeviceAccelerationStructureCompatibilityKHR(d.device, &version, &compatibility);
        require(compatibility == VK_ACCELERATION_STRUCTURE_COMPATIBILITY_INCOMPATIBLE_KHR,
            "a serialized top level is reported as incompatible");
        As restored =
            make_as(d, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, header.deserialized_size);
        const VkResult refused = record_result(d, [&](VkCommandBuffer cmd) {
            auto copy = structure<VkCopyMemoryToAccelerationStructureInfoKHR>(
                VK_STRUCTURE_TYPE_COPY_MEMORY_TO_ACCELERATION_STRUCTURE_INFO_KHR);
            copy.src.deviceAddress = blob.address;
            copy.dst = restored.handle;
            copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_DESERIALIZE_KHR;
            d.CmdCopyMemoryToAccelerationStructureKHR(cmd, &copy);
        });
        require(refused == VK_ERROR_FEATURE_NOT_PRESENT, "restoring a top level is refused");
        destroy_as(d, restored);
        destroy_buffer(d, blob);
    }

    {
        // A clone of the top level traces the same.
        As clone = make_as(d, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, top_as.size);
        submit(d, [&](VkCommandBuffer cmd) {
            auto copy = structure<VkCopyAccelerationStructureInfoKHR>(
                VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR);
            copy.src = top_as.handle;
            copy.dst = clone.handle;
            copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR;
            d.CmdCopyAccelerationStructureKHR(cmd, &copy);
        });
        const auto clone_hits = trace_set(metal.resource_id(d, clone),
            {ray_down(1.25f, 0.25f), ray_down(100.25f, 0.25f), ray_down(4.25f, 0.25f)});
        expect_hit(clone_hits[0], 0, 7, 0, "cloned top level, first instance");
        expect_hit(clone_hits[1], 1, 9, 0, "cloned top level, moved instance");
        expect_miss(clone_hits[2], "cloned top level, the old place");
        destroy_as(d, clone);
    }

    // ---- A top level of no instances ------------------------------------
    {
        Geometry none = tlas_geometry(instance_buffer.address, 0, 0);
        As empty = build_as(d, none);
        const auto hits = trace_set(metal.resource_id(d, empty), {ray_down(0.25f, 0.25f)});
        expect_miss(hits[0], "an empty top level");
        destroy_as(d, empty);
    }

    // ---- Boxes build, and a structure in host-visible memory ------------
    {
        Geometry boxes;
        boxes.add(aabbs(box_buffer.address, 24), range(1));
        As box_as = build_as(d, boxes);
        Geometry host_geometry = quad;
        const auto sizes = build_sizes(d, host_geometry);
        As host_as = make_as(d, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
            sizes.accelerationStructureSize, Placement::Host, 256);
        Buffer host_scratch = make_scratch(d, sizes.buildScratchSize);
        submit(d, [&](VkCommandBuffer cmd) {
            record_build(d, cmd, host_geometry, host_as, host_scratch);
        });
        destroy_buffer(d, host_scratch);

        const Instance both[2] = {{translation(0), 1, 0xff, 0, 0, box_as.address},
            {translation(4), 2, 0xff, 0, 0, host_as.address}};
        Buffer two_instances = make_buffer(d, 2 * sizeof(VkAccelerationStructureInstanceKHR),
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, Placement::Host);
        write_instances(two_instances, both);
        Geometry mixed = tlas_geometry(two_instances.address, 2, 0);
        As mixed_as = build_as(d, mixed);
        destroy_as(d, mixed_as);
        destroy_buffer(d, two_instances);
        destroy_as(d, host_as);
        destroy_as(d, box_as);
    }

    // ---- Many structures: the address table grows and reuses slots ------
    {
        constexpr size_t count = 1500;
        const VkDeviceSize stride = 4096;
        const auto sizes = build_sizes(d, quad);
        require(sizes.accelerationStructureSize <= stride, "a quad fits its slot");
        auto storage = std::make_shared<Buffer>(make_buffer(d, count * stride,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, Placement::Device));
        std::vector<As> many;
        for (size_t i = 0; i < count; ++i)
            many.push_back(create_as(d, storage, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
                i * stride, sizes.accelerationStructureSize));
        // Remove and recreate a third of them: the table reuses its slots.
        for (size_t i = 0; i < count; i += 3) {
            d.DestroyAccelerationStructureKHR(d.device, many[i].handle, nullptr);
            many[i].handle = VK_NULL_HANDLE;
        }
        for (size_t i = 0; i < count; i += 3)
            many[i] =
                create_as(d, storage, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, i * stride,
                    sizes.accelerationStructureSize, d.CreateAccelerationStructure2KHR != nullptr);
        Buffer many_scratch = make_scratch(d, sizes.buildScratchSize);
        const size_t picks[2] = {7, 1403};
        for (size_t pick : picks) {
            submit(d,
                [&](VkCommandBuffer cmd) { record_build(d, cmd, quad, many[pick], many_scratch); });
        }
        destroy_buffer(d, many_scratch);
        const Instance pair[2] = {{translation(0), 5, 0xff, 0, 0, many[picks[0]].address},
            {translation(4), 6, 0xff, 0, 0, many[picks[1]].address}};
        Buffer pair_instances = make_buffer(d, 2 * sizeof(VkAccelerationStructureInstanceKHR),
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, Placement::Host);
        write_instances(pair_instances, pair);
        Geometry pair_geometry = tlas_geometry(pair_instances.address, 2, 0);
        As pair_as = build_as(d, pair_geometry);
        const auto hits = trace_set(
            metal.resource_id(d, pair_as), {ray_down(1.25f, 0.25f), ray_down(5.25f, 0.25f)});
        expect_hit(hits[0], 0, 5, 0, "a structure made before the table grew");
        expect_hit(hits[1], 1, 6, 0, "a structure made after the table grew");
        destroy_as(d, pair_as);
        destroy_buffer(d, pair_instances);
        for (As& as : many) {
            as.storage.reset();
            d.DestroyAccelerationStructureKHR(d.device, as.handle, nullptr);
        }
        destroy_buffer(d, *storage);
    }

    // ---- A structure made before its buffer has memory ------------------
    // The runtime's address of a structure follows its buffer, so a structure
    // made first is placed when its memory is bound and a command needs it.
    for (const Placement placement : {Placement::Device, Placement::Host}) {
        const auto sizes = build_sizes(d, quad);
        auto late = std::make_shared<Buffer>(create_buffer(d, sizes.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR));
        As early;
        early.storage = late;
        early.size = sizes.accelerationStructureSize;
        early.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        auto info = structure<VkAccelerationStructureCreateInfoKHR>(
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR);
        info.buffer = late->buffer;
        info.size = early.size;
        info.type = early.type;
        check(d.CreateAccelerationStructureKHR(d.device, &info, nullptr, &early.handle),
            "vkCreateAccelerationStructureKHR before binding");
        bind_buffer(d, *late, placement);
        early.address = late->address;

        Buffer late_scratch = make_scratch(d, sizes.buildScratchSize);
        submit(d, [&](VkCommandBuffer cmd) { record_build(d, cmd, quad, early, late_scratch); });
        destroy_buffer(d, late_scratch);
        const Instance one[1] = {{translation(0), 9, 0xff, 0, 0, early.address}};
        Buffer one_late = make_buffer(d, sizeof(VkAccelerationStructureInstanceKHR),
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, Placement::Host);
        write_instances(one_late, one);
        Geometry one_top = tlas_geometry(one_late.address, 1, 0);
        As one_as = build_as(d, one_top);
        const auto hits = trace_set(metal.resource_id(d, one_as), {ray_down(0.25f, 0.25f)});
        expect_hit(hits[0], 0, 9, 0, "a structure made before its memory was bound");
        destroy_as(d, one_as);
        destroy_buffer(d, one_late);
        late.reset();
        destroy_as(d, early);
    }

    // ---- A buffer destroyed before it has memory ----------------------------
    // A structure made over a buffer with no memory names the buffer until it
    // has an address; destroying the buffer first leaves the structure with
    // none, and nothing that reads the buffer afterwards.
    {
        const auto sizes = build_sizes(d, quad);
        Buffer gone = create_buffer(d, sizes.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR);
        auto info = structure<VkAccelerationStructureCreateInfoKHR>(
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR);
        info.buffer = gone.buffer;
        info.size = sizes.accelerationStructureSize;
        info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        VkAccelerationStructureKHR orphan = VK_NULL_HANDLE;
        check(d.CreateAccelerationStructureKHR(d.device, &info, nullptr, &orphan),
            "vkCreateAccelerationStructureKHR before binding");
        destroy_buffer(d, gone);
        auto address = structure<VkAccelerationStructureDeviceAddressInfoKHR>(
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR);
        address.accelerationStructure = orphan;
        require(d.GetAccelerationStructureDeviceAddressKHR(d.device, &address) == 0,
            "a structure whose buffer died before it had memory has no address");
        d.DestroyAccelerationStructureKHR(d.device, orphan, nullptr);
    }

    // ---- Everything goes away -------------------------------------------
    destroy_as(d, fresh);
    destroy_as(d, top_as);
    destroy_as(d, moved_as);
    destroy_as(d, quad_as);
    destroy_buffer(d, one_instance);
    destroy_buffer(d, instance_buffer);
    destroy_buffer(d, box_buffer);
    destroy_buffer(d, transform_buffer);
    destroy_buffer(d, flat_buffer);
    destroy_buffer(d, index_buffer);
    destroy_buffer(d, vertices);
    check(d.DeviceWaitIdle(d.device), "vkDeviceWaitIdle");
    d.DestroyCommandPool(d.device, d.pool, nullptr);
    d.DestroyDevice(d.device, nullptr);
}

} // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        const bool on = argc < 2 || std::strcmp(argv[1], "off") != 0;
        setenv("MTL_DEBUG_LAYER", "1", 1);
        setenv("MTL_DEBUG_LAYER_ERROR_MODE", "assert", 1);
        if (on)
            setenv("MESA_KK_EXPERIMENTAL", "ray_tracing", 1);
        else
            unsetenv("MESA_KK_EXPERIMENTAL");
        Device d = open_instance();
        if (!on) {
            check_off(d);
            std::puts("PASS off");
            return 0;
        }
        const auto available = device_extensions(d);
        if (!has_extension(available, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME)) {
            std::puts("SKIP: this GPU has no ray tracing hardware");
            return kSkip;
        }
        run_on(d);
        std::puts("PASS on");
    }
    return 0;
}
