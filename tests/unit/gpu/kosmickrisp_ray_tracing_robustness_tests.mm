// SPDX-License-Identifier: GPL-2.0-or-later

// What the host Vulkan driver does when ray tracing is used in an order
// nobody planned or with numbers nobody checked, through the Vulkan interface
// alone with Metal's validation layer on. A guest that is not a well-behaved
// application reaches the same calls, so every refusal below must be an error
// the caller sees and never a fault of the host.
//
// "on", which is also what no argument means, sets the switch that is off by
// default and covers:
//   - the table that names every structure by address growing while a
//     submission that reads it is still waiting to run, and not growing past
//     what it can hold;
//   - a structure outliving the buffer it was made in;
//   - memory types for what may be exported, and the property that says all
//     of them are alike;
//   - the entry points of the extension that this device refuses, being
//     there to refuse;
//   - calls with null handles, null arrays, ranges that leave their buffer,
//     counts and strides Metal is not given, and queries that are not there;
//   - a degenerate stride, and a structure in host-visible memory that is
//     serialized and restored;
//   - the memory pool that counts what a structure in host-visible memory
//     holds while it lives and what it frees;
//   - a top-level structure that is reported as not restorable.
//
// "off" is the same device without the switch: its memory types are alike.
//
// A third argument names one case to run alone.
//
// The process exits with 77 when the GPU has no ray tracing hardware.

#include "kosmickrisp_ray_query_pipeline.hpp"

#import <Foundation/Foundation.h>

#include <dlfcn.h>

#include <atomic>
#include <chrono>
#include <cstdint>

namespace {

using namespace uml::gpu::test::rt;

constexpr VkAccelerationStructureTypeKHR kBottom = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
constexpr VkAccelerationStructureTypeKHR kTop = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
constexpr VkBufferUsageFlags kInput =
    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;

// The cells of the grid that the quad of the scene covers.
constexpr size_t kCovered = 100;

struct Header {
    uint8_t driver_uuid[16];
    uint8_t compatibility_uuid[16];
    uint64_t serialized_size;
    uint64_t deserialized_size;
    uint64_t handle_count;
};
static_assert(sizeof(Header) == 56);

size_t hit_count(const std::vector<Hit>& list) {
    return static_cast<size_t>(
        std::count_if(list.begin(), list.end(), [](const Hit& hit) { return hit.type != 0; }));
}

// A quad of two triangles on the unit square, its bottom-level structure and
// a top-level structure of one instance of it.
struct Scene {
    Buffer vertices;
    Buffer indices;
    Buffer instance_buffer;
    Geometry quad;
    As bottom;
    As top;
};

Geometry quad_geometry(Device& d, Scene& scene, VkDeviceSize vertex_stride) {
    const float square[4][4] = {{0, 0, 0, 0}, {1, 0, 0, 0}, {0, 1, 0, 0}, {1, 1, 0, 0}};
    const uint32_t indices[6] = {0, 1, 2, 2, 1, 3};
    scene.vertices = make_host_buffer(d, square, sizeof square, kInput);
    scene.indices = make_host_buffer(d, indices, sizeof indices, kInput);
    Geometry quad;
    quad.add(triangles(VK_FORMAT_R32G32B32_SFLOAT, scene.vertices.address, vertex_stride, 3,
                 VK_INDEX_TYPE_UINT32, scene.indices.address),
        range(2));
    return quad;
}

As make_top(Device& d, Scene& scene, const As& bottom) {
    scene.instance_buffer =
        make_buffer(d, sizeof(VkAccelerationStructureInstanceKHR), kInput, Placement::Host);
    const Instance list[1] = {{translation(0), 10, 0x1, 0, 0, bottom.address}};
    write_instances(scene.instance_buffer, list);
    return build_as(d, tlas_geometry(scene.instance_buffer.address, 1, 0));
}

Scene make_scene(
    Device& d, VkDeviceSize vertex_stride = 16, Placement bottom_placement = Placement::Device) {
    Scene scene;
    scene.quad = quad_geometry(d, scene, vertex_stride);
    scene.bottom = build_as(d, scene.quad, false, bottom_placement);
    scene.top = make_top(d, scene, scene.bottom);
    return scene;
}

void destroy_scene(Device& d, Scene& scene) {
    destroy_as(d, scene.top);
    destroy_as(d, scene.bottom);
    destroy_buffer(d, scene.instance_buffer);
    destroy_buffer(d, scene.indices);
    destroy_buffer(d, scene.vertices);
}

Push plain_ray() {
    Push push{};
    push.cull_mask = 0xff;
    push.mode = kTake;
    push.tmax = 100.0f;
    return push;
}

struct Tracer {
    Device& d;
    Buffer hits;
    Pipeline pipeline;
    explicit Tracer(Device& device) : d(device) {
        hits = make_buffer(
            d, kWidth * kHeight * sizeof(Hit), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);
        pipeline = make_pipeline(d);
    }
    ~Tracer() {
        destroy_pipeline(d, pipeline);
        destroy_buffer(d, hits);
    }
    size_t covered(const As& top) {
        bind_scene(d, pipeline, top, hits);
        return hit_count(trace(d, pipeline, hits, plain_ray()));
    }
};

VkCommandBuffer allocate_recording(Device& d, bool one_time_submit = true) {
    auto allocate =
        structure<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    allocate.commandPool = d.pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer cmd{};
    check(d.AllocateCommandBuffers(d.device, &allocate, &cmd), "vkAllocateCommandBuffers");
    auto begin = structure<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    begin.flags = one_time_submit ? VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT : 0;
    check(d.BeginCommandBuffer(cmd, &begin), "vkBeginCommandBuffer");
    return cmd;
}

// A command buffer that the GPU is working on, and the fence that says when
// it is done.
struct Submission {
    VkCommandBuffer cmd{};
    VkFence fence{};
};

Submission submit_with_fence(Device& d, VkCommandBuffer cmd) {
    Submission submission{cmd, {}};
    auto fence_info = structure<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
    check(d.CreateFence(d.device, &fence_info, nullptr, &submission.fence), "vkCreateFence");
    auto submit_info = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &cmd;
    check(d.QueueSubmit(d.queue, 1, &submit_info, submission.fence), "vkQueueSubmit");
    return submission;
}

bool still_running(Device& d, const Submission& submission) {
    const VkResult status = d.GetFenceStatus(d.device, submission.fence);
    require(status == VK_SUCCESS || status == VK_NOT_READY, "vkGetFenceStatus");
    return status == VK_NOT_READY;
}

void finish(Device& d, Submission& submission) {
    check(d.WaitForFences(d.device, 1, &submission.fence, VK_TRUE, 30ull * 1000000000ull),
        "vkWaitForFences");
    d.DestroyFence(d.device, submission.fence, nullptr);
    d.FreeCommandBuffers(d.device, d.pool, 1, &submission.cmd);
    submission = {};
}

// `rounds` traces of the scene in one submission: the GPU is busy with them
// for as long as it takes to run them.
Submission submit_traces(Device& d, Tracer& tracer, uint32_t rounds) {
    VkCommandBuffer cmd = allocate_recording(d);
    for (uint32_t i = 0; i < rounds; ++i)
        record_trace(d, cmd, tracer.pipeline, plain_ray());
    check(d.EndCommandBuffer(cmd), "vkEndCommandBuffer");
    return submit_with_fence(d, cmd);
}

// How many traces keep the GPU busy for about `seconds`, as long as the GPU
// takes to run a probe after it was submitted.
uint32_t rounds_for(Device& d, Tracer& tracer, double seconds) {
    constexpr uint32_t kProbe = 20000;
    Submission probe = submit_traces(d, tracer, kProbe);
    const auto begin = std::chrono::steady_clock::now();
    finish(d, probe);
    const double each =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count() / kProbe;
    return static_cast<uint32_t>(std::clamp(seconds / each, 1000.0, 2000000.0));
}

// Many bottom-level structures of one quad each, in one buffer, with the
// scratch to build them.
struct Many {
    std::shared_ptr<Buffer> storage;
    Buffer scratch;
    std::vector<VkAccelerationStructureKHR> handles;
    VkDeviceSize size{};
    VkDeviceSize scratch_stride{};
};

Many make_many(Device& d, const Scene& scene, uint32_t capacity) {
    Many many;
    const auto sizes = build_sizes(d, scene.quad);
    many.size = sizes.accelerationStructureSize;
    many.scratch_stride = align_up(sizes.buildScratchSize, kScratchAlignment);
    many.storage = std::make_shared<Buffer>(make_buffer(d, many.size * capacity,
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, Placement::Device));
    many.scratch = make_scratch(d, many.scratch_stride * capacity);
    many.handles.reserve(capacity);
    return many;
}

// Makes the structures that are not made yet up to `count` of them, and
// builds the ones from `first` on in one command buffer, which is submitted
// when it ends well. A structure takes its place in the table when it is
// first used, so it is the builds that fill the table. Returns what ending the
// command buffer returned.
void create_many(Device& d, Many& many, uint32_t count) {
    while (many.handles.size() < count) {
        auto info = structure<VkAccelerationStructureCreateInfoKHR>(
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR);
        info.buffer = many.storage->buffer;
        info.offset = many.size * many.handles.size();
        info.size = many.size;
        info.type = kBottom;
        VkAccelerationStructureKHR handle{};
        check(d.CreateAccelerationStructureKHR(d.device, &info, nullptr, &handle),
            "vkCreateAccelerationStructureKHR");
        many.handles.push_back(handle);
    }
}

VkResult build_many(Device& d, const Scene& scene, Many& many, uint32_t first, uint32_t count,
    std::vector<Submission>& submissions) {
    create_many(d, many, count);
    VkCommandBuffer cmd = allocate_recording(d);
    for (uint32_t i = first; i < count; ++i) {
        auto build = scene.quad.info();
        build.dstAccelerationStructure = many.handles[i];
        build.scratchData.deviceAddress = many.scratch.address + many.scratch_stride * i;
        const VkAccelerationStructureBuildRangeInfoKHR* ranges = scene.quad.ranges.data();
        d.CmdBuildAccelerationStructuresKHR(cmd, 1, &build, &ranges);
    }
    const VkResult result = d.EndCommandBuffer(cmd);
    if (result == VK_SUCCESS)
        submissions.push_back(submit_with_fence(d, cmd));
    else
        d.FreeCommandBuffers(d.device, d.pool, 1, &cmd);
    return result;
}

void finish_all(Device& d, std::vector<Submission>& submissions) {
    for (Submission& submission : submissions)
        finish(d, submission);
    submissions.clear();
}

void destroy_many(Device& d, Many& many) {
    for (VkAccelerationStructureKHR handle : many.handles)
        d.DestroyAccelerationStructureKHR(d.device, handle, nullptr);
    many.handles.clear();
    destroy_buffer(d, many.scratch);
    destroy_buffer(d, *many.storage);
}

// ---- The table of structures -------------------------------------------------

// The GPU is busy tracing a scene while structures are built, until the table
// that names them has to be replaced. What it traces after the table was
// replaced must still find the scene: a replacement the trace could not read
// that was published before the trace ran reads as no structure at all.
void check_table_growth_while_in_flight(Device& d) {
    Scene scene = make_scene(d);
    Tracer tracer(d);
    bind_scene(d, tracer.pipeline, scene.top, tracer.hits);
    require(hit_count(trace(d, tracer.pipeline, tracer.hits, plain_ray())) == kCovered,
        "the scene is traced before anything is in flight");

    // More structures than a fourth of the table's 1024 places, which is when
    // it is replaced, and fewer than three fourths, which is when what is made
    // has to wait for the replacement.
    constexpr uint32_t kMany = 700;
    uint32_t rounds = rounds_for(d, tracer, 1.0);
    for (;; rounds *= 4) {
        require(rounds < 4000000, "the GPU could not be kept busy while structures were made");
        std::memset(tracer.hits.mapped, 0xAA, tracer.hits.size);
        std::vector<Submission> submissions;
        submissions.push_back(submit_traces(d, tracer, rounds));
        Many many = make_many(d, scene, kMany);
        check(build_many(d, scene, many, 0, kMany, submissions), "building structures");
        const bool in_flight = still_running(d, submissions.front());
        std::printf("  %u traces, %s while %u structures were built\n", rounds,
            in_flight ? "still running" : "already done", kMany);
        finish_all(d, submissions);
        if (in_flight) {
            require(hit_count(read_hits(tracer.hits)) == kCovered,
                "a trace that was running while the table was replaced still finds its scene");
        }
        destroy_many(d, many);
        if (in_flight)
            break;
    }

    // And the scene is found by what runs after.
    require(hit_count(trace(d, tracer.pipeline, tracer.hits, plain_ray())) == kCovered,
        "the scene is traced after the table was replaced");
    destroy_scene(d, scene);
}

// The table is replaced while the GPU is busy and the work that follows is
// never submitted: structures that are only created make the table grow, and
// what the replacement is made of must reach the GPU without a submission to
// carry it. The work that was running still finds its scene.
void check_creating_while_running(Device& d) {
    Scene scene = make_scene(d);
    Tracer tracer(d);
    bind_scene(d, tracer.pipeline, scene.top, tracer.hits);
    uint32_t rounds = rounds_for(d, tracer, 1.0);
    for (;; rounds *= 4) {
        require(rounds < 4000000, "the GPU could not be kept busy while structures were made");
        std::memset(tracer.hits.mapped, 0xAA, tracer.hits.size);
        Submission busy = submit_traces(d, tracer, rounds);
        Many many = make_many(d, scene, 513);
        create_many(d, many, 513);
        const bool in_flight = still_running(d, busy);
        finish(d, busy);
        if (in_flight) {
            require(hit_count(read_hits(tracer.hits)) == kCovered,
                "a trace that was running while structures were created still finds its scene");
        }
        destroy_many(d, many);
        if (in_flight)
            break;
    }
    destroy_scene(d, scene);
}

// Past the room the table in use has, while the table that replaces it waits
// for the work in flight, building a structure waits for that work, without
// holding up anything else, and fails only after a bounded time, with the
// error for memory. Nothing is lost: what failed works once the work has run.
// It needs the table a device starts with, which is why it is the first case.
void check_table_limit_while_in_flight(Device& d) {
    Scene scene = make_scene(d);
    Tracer tracer(d);
    bind_scene(d, tracer.pipeline, scene.top, tracer.hits);

    // Work that takes a while, but not so long that the GPU is taken for hung.
    const uint32_t rounds = rounds_for(d, tracer, 1.0);
    constexpr uint32_t kMany = 1200;
    std::vector<Submission> submissions;
    submissions.push_back(submit_traces(d, tracer, rounds));
    Many many = make_many(d, scene, kMany);
    const auto begin = std::chrono::steady_clock::now();
    const VkResult built = build_many(d, scene, many, 0, kMany, submissions);
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    std::printf("  %u structures built in %.2f s: %s\n", kMany, seconds,
        built == VK_SUCCESS ? "all" : "refused");
    require(built == VK_SUCCESS || built == VK_ERROR_OUT_OF_DEVICE_MEMORY,
        "a table that cannot be replaced is the error for memory");
    require(seconds < 30.0, "a table that cannot be replaced fails in bounded time");
    if (built == VK_SUCCESS) {
        // What made room for the structures was the work that was running
        // having run: the replacement that is named only then is the one that
        // takes the structures past what the table in use holds.
        require(d.WaitForFences(d.device, 1, &submissions.front().fence, VK_TRUE,
                    100ull * 1000000ull) == VK_SUCCESS,
            "structures past the table's room are not made before the work that was running");
    }

    // What was refused is built once the work has run.
    finish_all(d, submissions);
    check(build_many(d, scene, many, 0, kMany, submissions), "building the structures again");
    finish_all(d, submissions);
    require(hit_count(trace(d, tracer.pipeline, tracer.hits, plain_ray())) == kCovered,
        "the scene is traced once the table has settled");
    destroy_many(d, many);
    destroy_scene(d, scene);
}

// ---- Lifetimes -----------------------------------------------------------------

// The application destroys the buffer a structure was made in before the
// structure. The structure keeps the address it was given, and destroying it
// reads nothing of the buffer (the process runs with freed memory scribbled).
void check_buffer_destroyed_first(Device& d) {
    Scene scene = make_scene(d);
    const VkDeviceSize size = build_sizes(d, scene.quad).accelerationStructureSize;
    As as = make_as(d, kBottom, size);
    const VkDeviceAddress before = as.address;
    d.DestroyBuffer(d.device, as.storage->buffer, nullptr);
    as.storage->buffer = VK_NULL_HANDLE;
    auto info = structure<VkAccelerationStructureDeviceAddressInfoKHR>(
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR);
    info.accelerationStructure = as.handle;
    require(d.GetAccelerationStructureDeviceAddressKHR(d.device, &info) == before,
        "a structure keeps its address after its buffer is destroyed");
    d.DestroyAccelerationStructureKHR(d.device, as.handle, nullptr);
    as.handle = VK_NULL_HANDLE;
    destroy_buffer(d, *as.storage);
    destroy_scene(d, scene);
}

// A structure recorded in a command buffer and destroyed before the buffer
// is submitted: the recording keeps what it needs, whether its commands run
// as they are recorded or are kept to be run at the submission.
void check_destroyed_before_submission(Device& d) {
    for (const bool one_time : {true, false}) {
        Scene scene = make_scene(d);
        const auto sizes = build_sizes(d, scene.quad);
        As as = make_as(d, kBottom, sizes.accelerationStructureSize);
        Buffer scratch = make_scratch(d, sizes.buildScratchSize);
        VkCommandBuffer cmd = allocate_recording(d, one_time);
        record_build(d, cmd, scene.quad, as, scratch);
        check(d.EndCommandBuffer(cmd), "vkEndCommandBuffer");
        d.DestroyAccelerationStructureKHR(d.device, as.handle, nullptr);
        as.handle = VK_NULL_HANDLE;
        auto submit_info = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        submit_info.commandBufferCount = 1;
        submit_info.pCommandBuffers = &cmd;
        check(d.QueueSubmit(d.queue, 1, &submit_info, VK_NULL_HANDLE), "vkQueueSubmit");
        check(d.QueueWaitIdle(d.queue), "vkQueueWaitIdle");
        d.FreeCommandBuffers(d.device, d.pool, 1, &cmd);
        destroy_buffer(d, scratch);
        destroy_as(d, as);
        destroy_scene(d, scene);
    }
}

// A structure in host-visible memory that is serialized, and destroyed before
// the command buffer that serializes it is submitted, as a guest may: the heap
// it lives in and the memory the copy reads stay until the work has run. Only
// the first submission is covered: a buffer that may be submitted again
// re-records its commands from the queue, which names the destroyed handle as
// it does for every object a command names, and the specification makes such
// a buffer invalid.
void check_host_visible_destroyed_before_submission(Device& d) {
    for (const bool one_time : {true, false}) {
        Scene scene = make_scene(d, 16, Placement::Host);
        Buffer blob = make_buffer(d, 1 << 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);
        VkCommandBuffer cmd = allocate_recording(d, one_time);
        auto copy = structure<VkCopyAccelerationStructureToMemoryInfoKHR>(
            VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_TO_MEMORY_INFO_KHR);
        copy.src = scene.bottom.handle;
        copy.dst.deviceAddress = blob.address;
        copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_SERIALIZE_KHR;
        d.CmdCopyAccelerationStructureToMemoryKHR(cmd, &copy);
        check(d.EndCommandBuffer(cmd), "vkEndCommandBuffer");
        destroy_as(d, scene.top);
        d.DestroyAccelerationStructureKHR(d.device, scene.bottom.handle, nullptr);
        scene.bottom.handle = VK_NULL_HANDLE;
        auto submit_info = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        submit_info.commandBufferCount = 1;
        submit_info.pCommandBuffers = &cmd;
        check(d.QueueSubmit(d.queue, 1, &submit_info, VK_NULL_HANDLE), "vkQueueSubmit");
        check(d.QueueWaitIdle(d.queue), "vkQueueWaitIdle");
        Header header;
        std::memcpy(&header, blob.mapped, sizeof header);
        require(header.serialized_size > sizeof header && header.serialized_size < blob.size,
            "a structure destroyed before the submission is still serialized");
        d.FreeCommandBuffers(d.device, d.pool, 1, &cmd);
        destroy_buffer(d, blob);
        destroy_as(d, scene.bottom);
        destroy_buffer(d, scene.instance_buffer);
        destroy_buffer(d, scene.indices);
        destroy_buffer(d, scene.vertices);
    }
}

// Structures destroyed while the work that reads them is running, which a
// well-behaved application does not do and a guest may: Metal's objects stay
// until the work is done with them, and the work finishes as it was recorded.
void check_destroyed_while_running(Device& d) {
    Scene scene = make_scene(d);
    Tracer tracer(d);
    bind_scene(d, tracer.pipeline, scene.top, tracer.hits);
    const uint32_t rounds = rounds_for(d, tracer, 0.5);
    std::memset(tracer.hits.mapped, 0xAA, tracer.hits.size);
    Submission busy = submit_traces(d, tracer, rounds);
    const bool in_flight = still_running(d, busy);
    destroy_as(d, scene.top);
    destroy_as(d, scene.bottom);
    destroy_buffer(d, scene.instance_buffer);
    destroy_buffer(d, scene.indices);
    destroy_buffer(d, scene.vertices);
    finish(d, busy);
    std::printf(
        "  structures destroyed while the work was %s\n", in_flight ? "running" : "already done");
    require(in_flight, "the work was running when the structures were destroyed");
    check(d.QueueWaitIdle(d.queue), "vkQueueWaitIdle");
}

// ---- Memory types ------------------------------------------------------------------

void check_memory_types(Device& d) {
    require(d.memory.memoryTypeCount == 2 &&
            d.memory.memoryTypes[0].propertyFlags == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        "type 0 is the device-only type");

    // A buffer that may be exported stays in memory a host and a guest share.
    const auto buffer_types = [&](VkExternalMemoryHandleTypeFlags handles) {
        auto external = structure<VkExternalMemoryBufferCreateInfo>(
            VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO);
        external.handleTypes = handles;
        auto info = structure<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        info.pNext = handles ? &external : nullptr;
        info.size = 65536;
        info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VkBuffer buffer{};
        check(d.CreateBuffer(d.device, &info, nullptr, &buffer), "vkCreateBuffer");
        VkMemoryRequirements requirements;
        d.GetBufferMemoryRequirements(d.device, buffer, &requirements);
        d.DestroyBuffer(d.device, buffer, nullptr);
        return requirements.memoryTypeBits;
    };
    require((buffer_types(0) & 1u) != 0, "a buffer may be in device-only memory");
    require((buffer_types(VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLHEAP_BIT_EXT) & 1u) == 0,
        "a buffer that may be exported is not in device-only memory");

    // So does an image.
    const auto image_types = [&](VkExternalMemoryHandleTypeFlags handles, VkImageTiling tiling) {
        auto external = structure<VkExternalMemoryImageCreateInfo>(
            VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO);
        external.handleTypes = handles;
        auto info = structure<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
        info.pNext = handles ? &external : nullptr;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = VK_FORMAT_R8G8B8A8_UNORM;
        info.extent = {64, 64, 1};
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = tiling;
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage image{};
        check(d.CreateImage(d.device, &info, nullptr, &image), "vkCreateImage");
        VkMemoryRequirements requirements;
        d.GetImageMemoryRequirements(d.device, image, &requirements);
        d.DestroyImage(d.device, image, nullptr);
        return requirements.memoryTypeBits;
    };
    require((image_types(0, VK_IMAGE_TILING_OPTIMAL) & 1u) != 0,
        "an image may be in device-only memory");
    require((image_types(VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLHEAP_BIT_EXT, VK_IMAGE_TILING_OPTIMAL) &
                1u) == 0,
        "an image that may be exported is not in device-only memory");
    require((image_types(0, VK_IMAGE_TILING_LINEAR) & 1u) == 0,
        "a linear image is not in device-only memory");
}

// The property that says every image has the same memory types is false when
// there are two kinds of memory and an image may be in only one of them.
void check_identical_memory_types(Device& d, bool expected) {
    auto copy = structure<VkPhysicalDeviceHostImageCopyProperties>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_PROPERTIES);
    auto properties2 =
        structure<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
    properties2.pNext = &copy;
    instance_function<PFN_vkGetPhysicalDeviceProperties2>(
        d.instance, "vkGetPhysicalDeviceProperties2")(d.physical, &properties2);
    require((copy.identicalMemoryTypeRequirements == VK_TRUE) == expected,
        expected ? "memory types are alike with one kind of memory"
                 : "memory types are not alike with two kinds of memory");
}

// ---- Entry points ----------------------------------------------------------------------

void check_entry_points(Device& d) {
    for (const char* name : {"vkBuildAccelerationStructuresKHR", "vkCopyAccelerationStructureKHR",
             "vkCopyAccelerationStructureToMemoryKHR", "vkCopyMemoryToAccelerationStructureKHR",
             "vkWriteAccelerationStructuresPropertiesKHR",
             "vkCmdBuildAccelerationStructuresIndirectKHR"}) {
        require(d.get_device_proc_addr(d.device, name) != nullptr,
            (std::string(name) + " is not an entry point of the device").c_str());
    }
    const auto proc = [&](const char* name) { return d.get_device_proc_addr(d.device, name); };
    require(reinterpret_cast<PFN_vkBuildAccelerationStructuresKHR>(
                proc("vkBuildAccelerationStructuresKHR"))(
                d.device, VK_NULL_HANDLE, 0, nullptr, nullptr) == VK_ERROR_FEATURE_NOT_PRESENT,
        "building on the host is refused");
    require(reinterpret_cast<PFN_vkCopyAccelerationStructureKHR>(
                proc("vkCopyAccelerationStructureKHR"))(d.device, VK_NULL_HANDLE, nullptr) ==
            VK_ERROR_FEATURE_NOT_PRESENT,
        "copying on the host is refused");
    require(reinterpret_cast<PFN_vkCopyAccelerationStructureToMemoryKHR>(
                proc("vkCopyAccelerationStructureToMemoryKHR"))(
                d.device, VK_NULL_HANDLE, nullptr) == VK_ERROR_FEATURE_NOT_PRESENT,
        "serializing on the host is refused");
    require(reinterpret_cast<PFN_vkCopyMemoryToAccelerationStructureKHR>(
                proc("vkCopyMemoryToAccelerationStructureKHR"))(
                d.device, VK_NULL_HANDLE, nullptr) == VK_ERROR_FEATURE_NOT_PRESENT,
        "deserializing on the host is refused");
    require(reinterpret_cast<PFN_vkWriteAccelerationStructuresPropertiesKHR>(
                proc("vkWriteAccelerationStructuresPropertiesKHR"))(d.device, 0, nullptr,
                VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, 0, nullptr,
                0) == VK_ERROR_FEATURE_NOT_PRESENT,
        "querying on the host is refused");

    // A build whose counts come from the GPU is not offered, and recording
    // one ends the recording with that error; it is no call through nothing.
    const auto indirect = reinterpret_cast<PFN_vkCmdBuildAccelerationStructuresIndirectKHR>(
        proc("vkCmdBuildAccelerationStructuresIndirectKHR"));
    require(record_result(d,
                [&](VkCommandBuffer cmd) {
                    indirect(cmd, 0, nullptr, nullptr, nullptr, nullptr);
                }) == VK_ERROR_FEATURE_NOT_PRESENT,
        "an indirect build is refused");
}

// ---- Calls that name what is not there ------------------------------------------------------

void check_null_and_ranges(Device& d) {
    Scene scene = make_scene(d);
    const auto sizes = build_sizes(d, scene.quad);
    const VkDeviceSize as_size = sizes.accelerationStructureSize;

    // A null handle has no address, and no structure is made in no buffer.
    auto address_info = structure<VkAccelerationStructureDeviceAddressInfoKHR>(
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR);
    require(d.GetAccelerationStructureDeviceAddressKHR(d.device, &address_info) == 0,
        "a null structure has no address");
    auto create = structure<VkAccelerationStructureCreateInfoKHR>(
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR);
    create.size = as_size;
    create.type = kBottom;
    VkAccelerationStructureKHR handle{};
    require(d.CreateAccelerationStructureKHR(d.device, &create, nullptr, &handle) != VK_SUCCESS,
        "a structure is not made in no buffer");

    // A range that leaves its buffer, or wraps around the address space.
    Buffer storage = make_buffer(
        d, as_size * 2, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, Placement::Device);
    create.buffer = storage.buffer;
    create.offset = as_size + 256;
    create.size = as_size;
    require(d.CreateAccelerationStructureKHR(d.device, &create, nullptr, &handle) != VK_SUCCESS,
        "a structure is not made past the end of its buffer");
    create.offset = UINT64_MAX - 255;
    require(d.CreateAccelerationStructureKHR(d.device, &create, nullptr, &handle) != VK_SUCCESS,
        "a structure is not made at an offset that wraps");
    create.offset = 0;
    create.size = UINT64_MAX - 100;
    require(d.CreateAccelerationStructureKHR(d.device, &create, nullptr, &handle) != VK_SUCCESS,
        "a structure is not made of a size that wraps");
    if (d.address_commands) {
        auto create2 = structure<VkAccelerationStructureCreateInfo2KHR>(
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_2_KHR);
        create2.type = kBottom;
        create2.addressRange = {0, as_size};
        require(
            d.CreateAccelerationStructure2KHR(d.device, &create2, nullptr, &handle) != VK_SUCCESS,
            "a structure is not made at address 0");
        create2.addressRange = {UINT64_MAX - 255, as_size};
        require(
            d.CreateAccelerationStructure2KHR(d.device, &create2, nullptr, &handle) != VK_SUCCESS,
            "a structure is not made over an address range that wraps");
    }

    // A blob with no bytes is not compatible with anything.
    auto version = structure<VkAccelerationStructureVersionInfoKHR>(
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_VERSION_INFO_KHR);
    VkAccelerationStructureCompatibilityKHR compatibility =
        VK_ACCELERATION_STRUCTURE_COMPATIBILITY_COMPATIBLE_KHR;
    d.GetDeviceAccelerationStructureCompatibilityKHR(d.device, &version, &compatibility);
    require(compatibility == VK_ACCELERATION_STRUCTURE_COMPATIBILITY_INCOMPATIBLE_KHR,
        "no blob is incompatible");

    // Sizes of what cannot be built are none, and Metal is not asked.
    const auto expect_none = [&](const VkAccelerationStructureBuildGeometryInfoKHR& info,
                                 const uint32_t* counts, const char* what) {
        auto result = structure<VkAccelerationStructureBuildSizesInfoKHR>(
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR);
        result.accelerationStructureSize = 1;
        result.buildScratchSize = 1;
        result.updateScratchSize = 1;
        d.GetAccelerationStructureBuildSizesKHR(
            d.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, counts, &result);
        require(result.accelerationStructureSize == 0 && result.buildScratchSize == 0 &&
                result.updateScratchSize == 0,
            what);
    };
    const auto info = scene.quad.info();
    expect_none(info, nullptr, "sizes of a build with no counts are none");

    Geometry top;
    top.type = kTop;
    top.add(instances(scene.instance_buffer.address), range(1));
    const uint32_t too_many_instances[1] = {UINT32_MAX};
    expect_none(top.info(), too_many_instances, "sizes of more instances than a structure holds");
    const uint32_t too_many_primitives[1] = {UINT32_MAX};
    expect_none(
        scene.quad.info(), too_many_primitives, "sizes of more triangles than a structure holds");
    auto many_geometries = scene.quad.info();
    many_geometries.geometryCount = 1u << 30;
    expect_none(many_geometries, scene.quad.counts.data(),
        "sizes of more geometries than a structure holds");
    Geometry odd_stride = scene.quad;
    odd_stride.geometries[0].geometry.triangles.vertexStride = 1;
    expect_none(odd_stride.info(), odd_stride.counts.data(), "sizes of a stride of 1 byte");
    Geometry beyond_stride = scene.quad;
    beyond_stride.geometries[0].geometry.triangles.vertexStride = 1ull << 33;
    expect_none(
        beyond_stride.info(), beyond_stride.counts.data(), "sizes of a stride past 32 bits");
    const float box[6] = {0, 0, 0, 1, 1, 1};
    Buffer box_buffer = make_host_buffer(d, box, sizeof box, kInput);
    Geometry short_box;
    short_box.add(aabbs(box_buffer.address, 4), range(1));
    expect_none(short_box.info(), short_box.counts.data(), "sizes of boxes 4 bytes apart");

    // A build into a structure too small for it ends the recording.
    As small = make_as(d, kBottom, as_size - 256);
    Buffer scratch = make_scratch(d, sizes.buildScratchSize);
    require(record_result(d,
                [&](VkCommandBuffer cmd) { record_build(d, cmd, scene.quad, small, scratch); }) !=
            VK_SUCCESS,
        "a build into a structure too small is refused");

    // Ranges and geometries that are not there, in a recording that runs as
    // it is made and in one that is kept to be run.
    for (const bool one_time : {true, false}) {
        auto build = scene.quad.info();
        build.dstAccelerationStructure = small.handle;
        build.scratchData.deviceAddress = scratch.address;
        const VkAccelerationStructureBuildRangeInfoKHR* no_range = nullptr;
        require(record_result(
                    d,
                    [&](VkCommandBuffer cmd) {
                        d.CmdBuildAccelerationStructuresKHR(cmd, 1, &build, &no_range);
                    },
                    one_time) != VK_SUCCESS,
            "a build with no range is refused");
        auto no_geometries = build;
        no_geometries.pGeometries = nullptr;
        no_geometries.ppGeometries = nullptr;
        const VkAccelerationStructureBuildRangeInfoKHR* ranges = scene.quad.ranges.data();
        require(record_result(
                    d,
                    [&](VkCommandBuffer cmd) {
                        d.CmdBuildAccelerationStructuresKHR(cmd, 1, &no_geometries, &ranges);
                    },
                    one_time) != VK_SUCCESS,
            "a build with no geometries is refused");
        auto missing_geometry = build;
        missing_geometry.pGeometries = nullptr;
        const VkAccelerationStructureGeometryKHR* none[1] = {nullptr};
        missing_geometry.ppGeometries = none;
        require(record_result(
                    d,
                    [&](VkCommandBuffer cmd) {
                        d.CmdBuildAccelerationStructuresKHR(cmd, 1, &missing_geometry, &ranges);
                    },
                    one_time) != VK_SUCCESS,
            "a build with a geometry that is not there is refused");
    }

    // No source, no destination, no pool.
    require(record_result(d,
                [&](VkCommandBuffer cmd) {
                    auto copy = structure<VkCopyAccelerationStructureInfoKHR>(
                        VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR);
                    copy.dst = small.handle;
                    copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR;
                    d.CmdCopyAccelerationStructureKHR(cmd, &copy);
                }) != VK_SUCCESS,
        "a copy from no structure is refused");

    // Queries: where they are, and what kind.
    auto pool_info = structure<VkQueryPoolCreateInfo>(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
    pool_info.queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SIZE_KHR;
    pool_info.queryCount = 2;
    VkQueryPool pool{};
    check(d.CreateQueryPool(d.device, &pool_info, nullptr, &pool), "vkCreateQueryPool");
    const auto write = [&](VkQueryType type, VkQueryPool target, uint32_t first, uint32_t count) {
        return record_result(d, [&](VkCommandBuffer cmd) {
            d.CmdResetQueryPool(cmd, pool, 0, 2);
            const VkAccelerationStructureKHR list[3] = {
                scene.bottom.handle, scene.bottom.handle, scene.bottom.handle};
            d.CmdWriteAccelerationStructuresPropertiesKHR(cmd, count, list, type, target, first);
        });
    };
    constexpr VkQueryType kSize = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SIZE_KHR;
    require(write(kSize, pool, 1, 2) != VK_SUCCESS, "queries past the end of the pool are refused");
    require(write(kSize, pool, UINT32_MAX, 2) != VK_SUCCESS,
        "queries that wrap around the pool are refused");
    require(
        write(VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, pool, 0, 1) != VK_SUCCESS,
        "queries of another type than the pool's are refused");
    require(write(VK_QUERY_TYPE_OCCLUSION, pool, 0, 1) != VK_SUCCESS,
        "queries of a type that is not a structure's are refused");
    require(write(kSize, VK_NULL_HANDLE, 0, 1) != VK_SUCCESS, "queries in no pool are refused");
    require(write(kSize, pool, 0, 2) == VK_SUCCESS, "queries inside the pool are made");
    d.DestroyQueryPool(d.device, pool, nullptr);

    destroy_buffer(d, box_buffer);
    destroy_buffer(d, scratch);
    destroy_as(d, small);
    destroy_buffer(d, storage);
    destroy_scene(d, scene);
}

// ---- A degenerate stride ----------------------------------------------------------------------

// Vertices 0 bytes apart are all one point, so every triangle is a point and
// nothing is hit; it is not vertices packed one after another.
void check_zero_stride(Device& d) {
    Scene scene = make_scene(d, 0);
    Tracer tracer(d);
    require(tracer.covered(scene.top) == 0, "triangles of vertices 0 bytes apart hit nothing");
    destroy_scene(d, scene);
}

// ---- Serialization -------------------------------------------------------------------------------

// A bottom-level structure in host-visible memory is serialized and restored
// into another there, and the restored one is traced.
void check_host_visible_serialization(Device& d) {
    Scene scene = make_scene(d, 16, Placement::Host);
    Tracer tracer(d);
    require(
        tracer.covered(scene.top) == kCovered, "the structure in host-visible memory is traced");

    Buffer blob = make_buffer(d, 1 << 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);
    submit(d, [&](VkCommandBuffer cmd) {
        auto copy = structure<VkCopyAccelerationStructureToMemoryInfoKHR>(
            VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_TO_MEMORY_INFO_KHR);
        copy.src = scene.bottom.handle;
        copy.dst.deviceAddress = blob.address;
        copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_SERIALIZE_KHR;
        d.CmdCopyAccelerationStructureToMemoryKHR(cmd, &copy);
    });
    Header header;
    std::memcpy(&header, blob.mapped, sizeof header);
    require(header.serialized_size > sizeof header && header.serialized_size < blob.size,
        "the blob has a size");
    auto version = structure<VkAccelerationStructureVersionInfoKHR>(
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_VERSION_INFO_KHR);
    version.pVersionData = blob.mapped;
    VkAccelerationStructureCompatibilityKHR compatibility{};
    d.GetDeviceAccelerationStructureCompatibilityKHR(d.device, &version, &compatibility);
    require(compatibility == VK_ACCELERATION_STRUCTURE_COMPATIBILITY_COMPATIBLE_KHR,
        "a bottom level is compatible");

    As restored = make_as(d, kBottom, header.deserialized_size, Placement::Host);
    submit(d, [&](VkCommandBuffer cmd) {
        auto copy = structure<VkCopyMemoryToAccelerationStructureInfoKHR>(
            VK_STRUCTURE_TYPE_COPY_MEMORY_TO_ACCELERATION_STRUCTURE_INFO_KHR);
        copy.src.deviceAddress = blob.address;
        copy.dst = restored.handle;
        copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_DESERIALIZE_KHR;
        d.CmdCopyMemoryToAccelerationStructureKHR(cmd, &copy);
    });
    Scene again;
    again.top = make_top(d, again, restored);
    require(tracer.covered(again.top) == kCovered,
        "the structure restored in host-visible memory is traced");
    destroy_as(d, again.top);
    destroy_buffer(d, again.instance_buffer);
    destroy_as(d, restored);
    destroy_buffer(d, blob);
    destroy_scene(d, scene);
}

// ---- The memory pool -------------------------------------------------------------------------------

// The pool a host hands the driver, as KosmicKrisp's kk_device_memory_pool.h
// declares it: an interface between two libraries of the prefix that is not
// installed with it. This one admits everything and counts what it is asked.
struct PoolInfo {
    VkStructureType sType;
    const void* pNext;
    void* pUserData;
    VkBool32(VKAPI_PTR* pfnReserve)(void* userData, VkDeviceSize size);
    void(VKAPI_PTR* pfnRelease)(void* userData, VkDeviceSize size);
    VkDeviceSize(VKAPI_PTR* pfnHeadroom)(void* userData);
};

struct CountingPool {
    std::atomic<uint64_t> reserved{0};
    std::atomic<uint64_t> released{0};
    std::atomic<uint64_t> largest{0};

    static VkBool32 VKAPI_CALL reserve(void* self, VkDeviceSize size) {
        auto& pool = *static_cast<CountingPool*>(self);
        pool.reserved += size;
        uint64_t seen = pool.largest.load();
        while (size > seen && !pool.largest.compare_exchange_weak(seen, size)) {
        }
        return VK_TRUE;
    }
    static void VKAPI_CALL release(void* self, VkDeviceSize size) {
        static_cast<CountingPool*>(self)->released += size;
    }
    static VkDeviceSize VKAPI_CALL headroom(void*) {
        return UINT64_MAX;
    }
};

// The entry points of the driver's library that the pool and its counts are
// read through. The library is the one the structure functions come from.
struct DriverCounts {
    void (*set_pool)(const PoolInfo*) = nullptr;
    uint64_t (*resident)(void) = nullptr;
    uint64_t (*freed)(void) = nullptr;
};

DriverCounts find_driver_counts(Device& d) {
    Dl_info where{};
    require(dladdr(reinterpret_cast<void*>(d.DestroyAccelerationStructureKHR), &where) != 0 &&
            where.dli_fname != nullptr,
        "the library of the driver is known");
    void* library = dlopen(where.dli_fname, RTLD_NOLOAD | RTLD_LAZY);
    require(library != nullptr, "the library of the driver is loaded");
    DriverCounts counts;
    counts.set_pool =
        reinterpret_cast<void (*)(const PoolInfo*)>(dlsym(library, "kk_set_device_memory_pool"));
    counts.resident = reinterpret_cast<uint64_t (*)()>(dlsym(library, "kk_resident_heap_bytes"));
    counts.freed = reinterpret_cast<uint64_t (*)()>(dlsym(library, "kk_freed_memory_bytes"));
    dlclose(library);
    require(counts.set_pool != nullptr && counts.resident != nullptr && counts.freed != nullptr,
        "the driver counts the memory it holds");
    return counts;
}

// A structure in host-visible memory lives in a heap of the driver's own,
// made with the structure once its buffer has memory. The pool is asked for
// the heap and gets back every byte it was asked for once the heap is there;
// the heap counts as resident for as long as the structure lives, and as
// freed when the structure is gone.
void check_standalone_structure_accounting(Device& d) {
    const DriverCounts counts = find_driver_counts(d);

    // The table of structures and its kin are the device's, not the
    // structure's, and are made with the first structure.
    Scene warm = make_scene(d);
    destroy_scene(d, warm);

    // The memory of the structure's own buffer is made before the pool counts:
    // what is asked of it afterwards is the heap of the structure.
    Scene scene;
    scene.quad = quad_geometry(d, scene, 16);
    const VkDeviceSize size = build_sizes(d, scene.quad).accelerationStructureSize;
    require(size > 0, "the structure has a size");
    auto storage = std::make_shared<Buffer>(make_buffer(
        d, size, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, Placement::Host));

    CountingPool pool;
    const PoolInfo info{static_cast<VkStructureType>(1000237900), nullptr, &pool,
        &CountingPool::reserve, &CountingPool::release, &CountingPool::headroom};
    counts.set_pool(&info);
    const uint64_t resident_before = counts.resident();
    const uint64_t freed_before = counts.freed();

    As structure = create_as(d, storage, kBottom, 0, size);
    const uint64_t reserved = pool.reserved.load();
    require(reserved > 0, "the pool is asked for the heap of the structure");
    require(pool.released.load() == reserved,
        "the pool gets back what it reserved once the heap is made");
    require(counts.resident() >= resident_before + reserved,
        "the heap of the structure counts as resident while it lives");

    destroy_as(d, structure);
    require(counts.resident() <= resident_before,
        "the heap of the structure is no longer resident when it is gone");
    require(counts.freed() >= freed_before + reserved,
        "the memory of the structure counts as freed when it is gone");
    counts.set_pool(nullptr);

    destroy_buffer(d, *storage);
    destroy_buffer(d, scene.indices);
    destroy_buffer(d, scene.vertices);
}

// A top-level structure is not restorable here, and its blob says so.
void check_top_level_serialization(Device& d) {
    Scene scene = make_scene(d);
    Buffer blob = make_buffer(d, 1 << 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);
    submit(d, [&](VkCommandBuffer cmd) {
        auto copy = structure<VkCopyAccelerationStructureToMemoryInfoKHR>(
            VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_TO_MEMORY_INFO_KHR);
        copy.src = scene.top.handle;
        copy.dst.deviceAddress = blob.address;
        copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_SERIALIZE_KHR;
        d.CmdCopyAccelerationStructureToMemoryKHR(cmd, &copy);
    });
    auto version = structure<VkAccelerationStructureVersionInfoKHR>(
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_VERSION_INFO_KHR);
    version.pVersionData = blob.mapped;
    VkAccelerationStructureCompatibilityKHR compatibility{};
    d.GetDeviceAccelerationStructureCompatibilityKHR(d.device, &version, &compatibility);
    require(compatibility == VK_ACCELERATION_STRUCTURE_COMPATIBILITY_INCOMPATIBLE_KHR,
        "a top level is not compatible");
    destroy_buffer(d, blob);
    destroy_scene(d, scene);
}

void check_off(Device& d) {
    require(!has_extension(device_extensions(d), VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME),
        "the extension is advertised without the switch");
    check_identical_memory_types(d, true);
}

struct Case {
    const char* name;
    void (*run)(Device&);
};

constexpr Case kCases[] = {
    // First, while the table is the size a device starts with: what the limit
    // case needs is a table with no more room than that.
    {"table_limit_while_in_flight", check_table_limit_while_in_flight},
    {"creating_while_running", check_creating_while_running},
    {"memory_types", check_memory_types},
    {"identical_memory_types", [](Device& d) { check_identical_memory_types(d, false); }},
    {"entry_points", check_entry_points},
    {"null_and_ranges", check_null_and_ranges},
    {"zero_stride", check_zero_stride},
    {"host_visible_serialization", check_host_visible_serialization},
    {"standalone_structure_accounting", check_standalone_structure_accounting},
    {"top_level_serialization", check_top_level_serialization},
    {"buffer_destroyed_first", check_buffer_destroyed_first},
    {"destroyed_before_submission", check_destroyed_before_submission},
    {"host_visible_destroyed_before_submission", check_host_visible_destroyed_before_submission},
    {"destroyed_while_running", check_destroyed_while_running},
    {"table_growth_while_in_flight", check_table_growth_while_in_flight},
};

// All the cases, or the one that is named.
void run_on(Device& d, const char* only) {
    open_device(d, true, true);
    for (const Case& test : kCases) {
        if (only != nullptr && std::strcmp(only, test.name) != 0)
            continue;
        test.run(d);
        std::printf("ok %s\n", test.name);
    }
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
        if (!has_extension(device_extensions(d), VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME)) {
            std::puts("SKIP: this GPU has no ray tracing hardware");
            return kSkip;
        }
        run_on(d, argc > 2 ? argv[2] : nullptr);
        std::puts("PASS on");
    }
    return 0;
}
