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
//     submission that reads it is still waiting to run, waiting for the
//     one it replaces to be read, and not growing past what it can hold;
//   - a structure outliving the buffer it was made in, and the heap a
//     structure in host-visible memory lives in staying resident, with
//     its bytes, until the last submission that uses it has finished;
//   - destroying thousands of buffers that no structure was made over
//     costing nothing for the ones that were;
//   - sums that wrap (build scratch, strides times counts) being refused;
//   - layouts with a mutable binding that may hold a structure, which a
//     driver with ray tracing makes the table for, and lists of types that
//     are missing, which it refuses;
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
// "off" is the same device without the switch: its memory types are alike,
// and no layout (a mutable one included) makes a table, a control block or
// any allocation of this work. A structure created through
// VK_KHR_device_address_commands, and a shader that declares the ray query
// capability, are refused there and make nothing either.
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
#include <thread>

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
VkAccelerationStructureKHR create_one(Device& d, const Many& many, uint32_t index) {
    auto info = structure<VkAccelerationStructureCreateInfoKHR>(
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR);
    info.buffer = many.storage->buffer;
    info.offset = many.size * index;
    info.size = many.size;
    info.type = kBottom;
    VkAccelerationStructureKHR handle{};
    check(d.CreateAccelerationStructureKHR(d.device, &info, nullptr, &handle),
        "vkCreateAccelerationStructureKHR");
    return handle;
}

void create_many(Device& d, Many& many, uint32_t count) {
    while (many.handles.size() < count)
        many.handles.push_back(create_one(d, many, static_cast<uint32_t>(many.handles.size())));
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

void destroy_handles(Device& d, Many& many) {
    for (VkAccelerationStructureKHR handle : many.handles)
        d.DestroyAccelerationStructureKHR(d.device, handle, nullptr);
    many.handles.clear();
}

void destroy_many(Device& d, Many& many) {
    destroy_handles(d, many);
    destroy_buffer(d, many.scratch);
    destroy_buffer(d, *many.storage);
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
    require(dladdr(reinterpret_cast<void*>(d.DestroyBuffer), &where) != 0 &&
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

// The pool, installed for as long as this lives.
struct CountedPool {
    CountingPool pool;
    PoolInfo info;
    DriverCounts counts;
    explicit CountedPool(Device& d)
        : info{static_cast<VkStructureType>(1000237900), nullptr, &pool, &CountingPool::reserve,
              &CountingPool::release, &CountingPool::headroom},
          counts(find_driver_counts(d)) {
        counts.set_pool(&info);
    }
    ~CountedPool() {
        counts.set_pool(nullptr);
    }
    CountedPool(const CountedPool&) = delete;
    CountedPool& operator=(const CountedPool&) = delete;
};

// ---- The table of structures -------------------------------------------------

// A device starts with a table of 8192 places. It is replaced when a fourth
// of them are taken, and what is made while the replacement waits for work
// in flight goes in both, up to fifteen sixteenths of the table in use.
constexpr uint32_t kTableSlots = 8192;
constexpr uint32_t kTableGrow = kTableSlots / 4;
constexpr uint32_t kTableFull = kTableSlots / 16 * 15;
// What one of the tables the device makes next holds in bytes, at least.
constexpr uint64_t kNextTableBytes = 16ull * 4 * kTableSlots;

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

    // More structures than the fourth of the table that makes it be replaced,
    // and fewer than what has to wait for the replacement. The structures are
    // made again by every round, in the storage the first made.
    constexpr uint32_t kMany = kTableGrow + 400;
    Many many = make_many(d, scene, kMany);
    CountedPool counted(d);
    uint32_t rounds = rounds_for(d, tracer, 1.0);
    for (;; rounds *= 4) {
        require(rounds < 4000000, "the GPU could not be kept busy while structures were made");
        std::memset(tracer.hits.mapped, 0xAA, tracer.hits.size);
        std::vector<Submission> submissions;
        submissions.push_back(submit_traces(d, tracer, rounds));
        check(build_many(d, scene, many, 0, kMany, submissions), "building structures");
        const bool in_flight = still_running(d, submissions.front());
        std::printf("  %u traces, %s while %u structures were built\n", rounds,
            in_flight ? "still running" : "already done", kMany);
        finish_all(d, submissions);
        if (in_flight) {
            require(hit_count(read_hits(tracer.hits)) == kCovered,
                "a trace that was running while the table was replaced still finds its scene");
        }
        destroy_handles(d, many);
        if (in_flight)
            break;
    }
    require(counted.pool.largest.load() >= kNextTableBytes,
        "the table was replaced by one with more places");
    destroy_many(d, many);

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
    constexpr uint32_t kMany = kTableGrow + 100;
    uint32_t rounds = rounds_for(d, tracer, 1.0);
    for (;; rounds *= 4) {
        require(rounds < 4000000, "the GPU could not be kept busy while structures were made");
        std::memset(tracer.hits.mapped, 0xAA, tracer.hits.size);
        Submission busy = submit_traces(d, tracer, rounds);
        Many many = make_many(d, scene, kMany);
        create_many(d, many, kMany);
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
// It needs the table a device starts with.
void check_table_limit_while_in_flight(Device& d) {
    Scene scene = make_scene(d);
    Tracer tracer(d);
    bind_scene(d, tracer.pipeline, scene.top, tracer.hits);

    // Work that takes a while, but not so long that the GPU is taken for hung.
    const uint32_t rounds = rounds_for(d, tracer, 1.0);
    constexpr uint32_t kMany = kTableFull + 120;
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

// A submission that waits for the host to signal a semaphore before it traces
// the scene `rounds` times: work in flight that does not finish until the
// host that makes the structures says so.
struct HostWait {
    VkSemaphore semaphore{};
    Submission submission;
};

HostWait submit_host_wait(Device& d, Tracer& tracer, uint32_t rounds) {
    HostWait wait;
    auto type = structure<VkSemaphoreTypeCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    auto info = structure<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
    info.pNext = &type;
    check(d.CreateSemaphore(d.device, &info, nullptr, &wait.semaphore), "vkCreateSemaphore");

    VkCommandBuffer cmd = allocate_recording(d);
    for (uint32_t i = 0; i < rounds; ++i)
        record_trace(d, cmd, tracer.pipeline, plain_ray());
    check(d.EndCommandBuffer(cmd), "vkEndCommandBuffer");
    wait.submission.cmd = cmd;
    auto fence_info = structure<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
    check(d.CreateFence(d.device, &fence_info, nullptr, &wait.submission.fence), "vkCreateFence");

    const uint64_t value = 1;
    auto timeline =
        structure<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
    timeline.waitSemaphoreValueCount = 1;
    timeline.pWaitSemaphoreValues = &value;
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    auto submit_info = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    submit_info.pNext = &timeline;
    submit_info.waitSemaphoreCount = 1;
    submit_info.pWaitSemaphores = &wait.semaphore;
    submit_info.pWaitDstStageMask = &stage;
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &cmd;
    check(d.QueueSubmit(d.queue, 1, &submit_info, wait.submission.fence), "vkQueueSubmit");
    return wait;
}

// Signals the semaphore and waits for the submission.
void release_host_wait(Device& d, HostWait& wait) {
    auto signal = structure<VkSemaphoreSignalInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO);
    signal.semaphore = wait.semaphore;
    signal.value = 1;
    check(d.SignalSemaphore(d.device, &signal), "vkSignalSemaphore");
    finish(d, wait.submission);
    d.DestroySemaphore(d.device, wait.semaphore, nullptr);
    wait = {};
}

// Work in flight that waits for the thread that makes the structures is work
// the table cannot wait for: the structures a device is asked for before the
// host signals it, up to what the table in use holds, are made at once, and
// the work that waited finds its scene once it runs.
void check_table_waiting_for_host(Device& d) {
    Scene scene = make_scene(d);
    Tracer tracer(d);
    bind_scene(d, tracer.pipeline, scene.top, tracer.hits);
    std::memset(tracer.hits.mapped, 0xAA, tracer.hits.size);
    HostWait wait = submit_host_wait(d, tracer, 1);
    require(still_running(d, wait.submission), "the submission waits for the host");

    constexpr uint32_t kMany = kTableFull - 600;
    Many many = make_many(d, scene, kMany);
    const auto begin = std::chrono::steady_clock::now();
    create_many(d, many, kMany);
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    std::printf("  %u structures made in %.2f s behind a submission that waits for the host\n",
        kMany, seconds);
    require(seconds < 1.5, "structures are made while a submission waits for the host");
    require(still_running(d, wait.submission), "the submission still waits for the host");

    release_host_wait(d, wait);
    require(hit_count(read_hits(tracer.hits)) == kCovered,
        "the work that waited for the host finds its scene after the table grew");

    // The structures that were made are built and found.
    std::vector<Submission> submissions;
    check(build_many(d, scene, many, 0, kMany, submissions), "building the structures");
    finish_all(d, submissions);
    require(hit_count(trace(d, tracer.pipeline, tracer.hits, plain_ray())) == kCovered,
        "the scene is traced once the table has settled");
    destroy_many(d, many);
    destroy_scene(d, scene);
}

// Structures made and destroyed, each at an address of its own, while the
// table waits to be replaced: the places of those that are gone count as
// taken, and it is the structures that are there that are named by the
// table that takes over. A table full of them waits for the work in flight
// and is no reason for an error once that has run.
void check_table_churn(Device& d) {
    Scene scene = make_scene(d);
    Tracer tracer(d);
    bind_scene(d, tracer.pipeline, scene.top, tracer.hits);
    constexpr uint32_t kChurn = kTableFull + 2000;
    Many many = make_many(d, scene, kChurn);
    const uint32_t rounds = rounds_for(d, tracer, 1.0);
    std::memset(tracer.hits.mapped, 0xAA, tracer.hits.size);
    Submission busy = submit_traces(d, tracer, rounds);
    const auto begin = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < kChurn; ++i) {
        VkAccelerationStructureKHR handle = create_one(d, many, i);
        d.DestroyAccelerationStructureKHR(d.device, handle, nullptr);
    }
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    std::printf("  %u structures made and destroyed in %.2f s, the work was %s\n", kChurn, seconds,
        still_running(d, busy) ? "still running" : "already done");
    finish(d, busy);
    require(hit_count(read_hits(tracer.hits)) == kCovered,
        "work that was running while structures came and went finds its scene");

    // What is made last is found.
    const uint32_t last = kChurn - 1;
    As built;
    built.storage = many.storage;
    built.offset = many.size * last;
    built.size = many.size;
    built.type = kBottom;
    built.handle = create_one(d, many, last);
    auto address = structure<VkAccelerationStructureDeviceAddressInfoKHR>(
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR);
    address.accelerationStructure = built.handle;
    built.address = d.GetAccelerationStructureDeviceAddressKHR(d.device, &address);
    Buffer scratch = many.scratch;
    scratch.address += many.scratch_stride * last;
    submit(d, [&](VkCommandBuffer cmd) { record_build(d, cmd, scene.quad, built, scratch); });
    Scene again;
    again.top = make_top(d, again, built);
    require(tracer.covered(again.top) == kCovered,
        "a structure made after many that came and went is traced");
    destroy_as(d, again.top);
    destroy_buffer(d, again.instance_buffer);
    d.DestroyAccelerationStructureKHR(d.device, built.handle, nullptr);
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

// Records the serialization of `as` into `address`.
void record_serialize(Device& d, VkCommandBuffer cmd, VkAccelerationStructureKHR as,
    VkDeviceAddress address) {
    auto copy = structure<VkCopyAccelerationStructureToMemoryInfoKHR>(
        VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_TO_MEMORY_INFO_KHR);
    copy.src = as;
    copy.dst.deviceAddress = address;
    copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_SERIALIZE_KHR;
    d.CmdCopyAccelerationStructureToMemoryKHR(cmd, &copy);
}

// A structure in host-visible memory that is serialized, and destroyed before
// the command buffer that serializes it is submitted, as a guest may: the heap
// it lives in and the memory the copy reads stay until the work has run, and
// the copy holds every byte the structure held. Only the first submission is
// covered: a buffer that may be submitted again re-records its commands from
// the queue, which names the destroyed handle as it does for every object a
// command names, and the specification makes such a buffer invalid.
void check_host_visible_destroyed_before_submission(Device& d) {
    CountedPool counted(d);
    const DriverCounts& counts = counted.counts;
    for (const bool one_time : {true, false}) {
        Scene scene = make_scene(d, 16, Placement::Host);
        Buffer reference =
            make_buffer(d, 1 << 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);
        Buffer blob = make_buffer(d, 1 << 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);

        // What the structure serializes to while it is there.
        submit(d, [&](VkCommandBuffer cmd) {
            record_serialize(d, cmd, scene.bottom.handle, reference.address);
        });
        Header expected;
        std::memcpy(&expected, reference.mapped, sizeof expected);
        require(expected.serialized_size > sizeof expected && expected.serialized_size < blob.size,
            "a structure has a serialization");
        std::memset(blob.mapped, 0xCD, blob.size);

        VkCommandBuffer cmd = allocate_recording(d, one_time);
        record_serialize(d, cmd, scene.bottom.handle, blob.address);
        check(d.EndCommandBuffer(cmd), "vkEndCommandBuffer");
        destroy_as(d, scene.top);
        const uint64_t resident_with_heap = counts.resident();
        d.DestroyAccelerationStructureKHR(d.device, scene.bottom.handle, nullptr);
        scene.bottom.handle = VK_NULL_HANDLE;
        require(counts.resident() >= resident_with_heap,
            "the heap of a structure destroyed before the work that reads it stays resident");
        auto submit_info = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        submit_info.commandBufferCount = 1;
        submit_info.pCommandBuffers = &cmd;
        check(d.QueueSubmit(d.queue, 1, &submit_info, VK_NULL_HANDLE), "vkQueueSubmit");
        check(d.QueueWaitIdle(d.queue), "vkQueueWaitIdle");
        require(std::memcmp(blob.mapped, reference.mapped, expected.serialized_size) == 0,
            "a structure destroyed before the submission is serialized with all it held");
        d.FreeCommandBuffers(d.device, d.pool, 1, &cmd);

        // And goes once nothing can read it any more, which the device
        // notices when it is next asked for a structure.
        const VkDeviceSize nudge_size = build_sizes(d, scene.quad).accelerationStructureSize;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (counts.resident() >= resident_with_heap &&
            std::chrono::steady_clock::now() < deadline) {
            As nudge = make_as(d, kBottom, nudge_size);
            destroy_as(d, nudge);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        require(counts.resident() < resident_with_heap,
            "the heap of a structure that was destroyed goes when the work that read it is done");
        destroy_buffer(d, blob);
        destroy_buffer(d, reference);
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

// ---- Sums that wrap and pointers that are not there ----------------------------

// A scratch address near the end of the address space: the end of what a build
// uses of it wraps, and the build is refused with the recording, in a buffer
// that runs as it is recorded and in one that is kept.
void check_wrapping_scratch(Device& d) {
    const float box[6] = {0, 0, 0, 1, 1, 1};
    Buffer box_buffer = make_host_buffer(d, box, sizeof box, kInput);
    Geometry boxes;
    boxes.add(aabbs(box_buffer.address, 24), range(1));
    const auto box_sizes = build_sizes(d, boxes);
    As box_as = make_as(d, kBottom, box_sizes.accelerationStructureSize);

    Scene scene = make_scene(d);
    const Geometry top = tlas_geometry(scene.instance_buffer.address, 1, 0);
    const auto top_sizes = build_sizes(d, top);
    As top_as = make_as(d, kTop, top_sizes.accelerationStructureSize);

    for (const bool one_time : {true, false}) {
        for (const VkDeviceAddress scratch : {UINT64_MAX - 16, UINT64_MAX - 255}) {
            const auto build_with = [&](const Geometry& geometry, const As& dst) {
                return record_result(
                    d,
                    [&](VkCommandBuffer cmd) {
                        auto info = geometry.info();
                        info.dstAccelerationStructure = dst.handle;
                        info.scratchData.deviceAddress = scratch;
                        const VkAccelerationStructureBuildRangeInfoKHR* ranges =
                            geometry.ranges.data();
                        d.CmdBuildAccelerationStructuresKHR(cmd, 1, &info, &ranges);
                    },
                    one_time);
            };
            const std::string kind = std::string(one_time ? " run as recorded" : " kept") +
                ", scratch at " + std::to_string(UINT64_MAX - scratch) + " from the end";
            require(build_with(boxes, box_as) != VK_SUCCESS,
                ("a build of boxes with a scratch that wraps is refused" + kind).c_str());
            require(build_with(top, top_as) != VK_SUCCESS,
                ("a build of instances with a scratch that wraps is refused" + kind).c_str());
        }
    }
    destroy_as(d, top_as);
    destroy_as(d, box_as);
    destroy_buffer(d, box_buffer);
    destroy_scene(d, scene);
}

// Instances given as a list of pointers are not built: ending the recording
// says so, the structure is not made, and the device builds and traces what
// is given the usual way afterwards. A list with a pointer that is not there
// is refused for the same reason, and not read.
void check_instance_pointers_refused(Device& d) {
    Scene scene = make_scene(d);
    Buffer pointers = make_buffer(d, 64, kInput, Placement::Host);
    const uint64_t lists[2][4] = {
        {scene.instance_buffer.address, 0, 0, 0}, {0, scene.instance_buffer.address, 0, 0}};
    Geometry top;
    top.type = kTop;
    top.add(instances(pointers.address, true), range(4));
    const auto sizes = build_sizes(d, top);
    As target = make_as(d, kTop, std::max<VkDeviceSize>(sizes.accelerationStructureSize, 4096));
    Buffer scratch = make_scratch(d, sizes.buildScratchSize);
    for (const auto& list : lists) {
        std::memcpy(pointers.mapped, list, sizeof list);
        for (int again = 0; again < 2; ++again) {
            require(record_result(d,
                        [&](VkCommandBuffer cmd) { record_build(d, cmd, top, target, scratch); }) !=
                    VK_SUCCESS,
                "a build of instances given as a list of pointers is refused");
        }
    }
    destroy_buffer(d, scratch);
    destroy_as(d, target);
    destroy_buffer(d, pointers);

    Tracer tracer(d);
    require(tracer.covered(scene.top) == kCovered,
        "instances given the usual way are built and traced after the refusals");
    destroy_scene(d, scene);
}

// ---- What destroying a buffer costs -----------------------------------------------

// Milliseconds to destroy `count` buffers made for it, by `threads` threads.
double time_buffer_destruction(Device& d, uint32_t count, uint32_t threads) {
    auto info = structure<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    info.size = 256;
    info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    std::vector<VkBuffer> buffers(count);
    for (VkBuffer& buffer : buffers)
        check(d.CreateBuffer(d.device, &info, nullptr, &buffer), "vkCreateBuffer");
    const auto begin = std::chrono::steady_clock::now();
    std::vector<std::thread> workers;
    for (uint32_t t = 0; t < threads; ++t) {
        workers.emplace_back([&, t] {
            for (uint32_t i = t; i < count; i += threads)
                d.DestroyBuffer(d.device, buffers[i], nullptr);
        });
    }
    for (std::thread& worker : workers)
        worker.join();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin)
        .count();
}

// ---- Layouts of descriptors that may be structures -------------------------------------

// A layout of one mutable binding, with what its lists say; the layout is
// destroyed when there is one. Returns what creating it returned.
VkResult make_mutable_layout(Device& d, const VkMutableDescriptorTypeCreateInfoEXT* lists) {
    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_MUTABLE_EXT;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_ALL;
    auto info = structure<VkDescriptorSetLayoutCreateInfo>(
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    info.pNext = lists;
    info.bindingCount = 1;
    info.pBindings = &binding;
    VkDescriptorSetLayout layout{};
    const VkResult result = d.CreateDescriptorSetLayout(d.device, &info, nullptr, &layout);
    if (result == VK_SUCCESS)
        d.DestroyDescriptorSetLayout(d.device, layout, nullptr);
    return result;
}

VkResult make_structure_layout(Device& d) {
    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_ALL;
    auto info = structure<VkDescriptorSetLayoutCreateInfo>(
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    info.bindingCount = 1;
    info.pBindings = &binding;
    VkDescriptorSetLayout layout{};
    const VkResult result = d.CreateDescriptorSetLayout(d.device, &info, nullptr, &layout);
    if (result == VK_SUCCESS)
        d.DestroyDescriptorSetLayout(d.device, layout, nullptr);
    return result;
}

// The lists of a mutable binding are the caller's: a guest names no list, or
// a list with no types, and the layout is refused with an error where it is
// not valid.
void check_mutable_layouts_refused(Device& d) {
    auto lists = structure<VkMutableDescriptorTypeCreateInfoEXT>(
        VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT);
    lists.mutableDescriptorTypeListCount = 1;
    lists.pMutableDescriptorTypeLists = nullptr;
    require(make_mutable_layout(d, &lists) != VK_SUCCESS,
        "a mutable binding with no list of types is refused");

    const VkDescriptorType types[2] = {
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR};
    VkMutableDescriptorTypeListEXT list{2, nullptr};
    lists.pMutableDescriptorTypeLists = &list;
    require(make_mutable_layout(d, &lists) != VK_SUCCESS,
        "a list of two types that are not there is refused");

    list = {2, types};
    check(make_mutable_layout(d, &lists), "a mutable binding that may hold a structure");
    list = {0, nullptr};
    check(make_mutable_layout(d, &lists), "a mutable binding with an empty list");
}

// Without the switch, or on a GPU that has no ray tracing, a layout whose
// bindings may hold a structure asks the driver for nothing and runs
// nothing: the table and the programs that structures need are made with the
// first structure only.
void check_off_layouts(Device& d) {
    DeviceExtras extras;
    extras.mutable_descriptors = true;
    open_device(d, false, false, extras);
    {
        CountedPool counted(d);
        const uint64_t resident_before = counted.counts.resident();
        const VkDescriptorType types[2] = {
            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR};
        auto lists = structure<VkMutableDescriptorTypeCreateInfoEXT>(
            VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT);
        const VkMutableDescriptorTypeListEXT list{2, types};
        lists.mutableDescriptorTypeListCount = 1;
        lists.pMutableDescriptorTypeLists = &list;
        check(make_mutable_layout(d, &lists), "a mutable binding that may hold a structure");
        const VkMutableDescriptorTypeListEXT empty{0, nullptr};
        lists.pMutableDescriptorTypeLists = &empty;
        check(make_mutable_layout(d, &lists), "a mutable binding with an empty list");
        check(make_structure_layout(d), "a binding of a structure");
        require(counted.pool.reserved.load() == 0,
            "layouts of descriptors that may be structures ask the pool for nothing");
        require(counted.counts.resident() == resident_before,
            "layouts of descriptors that may be structures make nothing resident");
    }
    check_mutable_layouts_refused(d);
    std::printf("  without the switch, 10000 buffers destroyed in %.1f ms by one thread, %.1f ms by "
                "four\n",
        time_buffer_destruction(d, 10000, 1), time_buffer_destruction(d, 10000, 4));
    check(d.DeviceWaitIdle(d.device), "vkDeviceWaitIdle");
    d.DestroyCommandPool(d.device, d.pool, nullptr);
    d.DestroyDevice(d.device, nullptr);
}

// What a stream that no application of the interface could send asks of a
// device that was not offered ray tracing. The Vulkan runtime hands out
// vkCreateAccelerationStructure2KHR whenever VK_KHR_device_address_commands is
// enabled, and the shader reader takes the ray query capability whatever the
// device offers. Each is refused, with a result and with nothing made: no
// table, no control block, no heap.
void check_off_hand_made(const Device& base) {
    {
        Device d = base;
        DeviceExtras extras;
        extras.address_commands = true;
        open_device(d, false, false, extras);
        if (d.CreateAccelerationStructure2KHR == nullptr) {
            std::puts("  vkCreateAccelerationStructure2KHR is not handed out without ray tracing");
        } else {
            // The buffer is made before the pool counts, which it would count.
            Buffer storage =
                make_buffer(d, 1 << 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);
            CountedPool counted(d);
            const uint64_t resident_before = counted.counts.resident();
            // A range inside a buffer, and one that ends just below the top of
            // the address space, which no structure has.
            const VkDeviceAddressRangeKHR ranges[2] = {
                {storage.address, storage.size}, {1, 0xffffffffffffff01ull}};
            for (const VkDeviceAddressRangeKHR& range : ranges) {
                auto info = structure<VkAccelerationStructureCreateInfo2KHR>(
                    VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_2_KHR);
                info.addressRange = range;
                info.type = kBottom;
                VkAccelerationStructureKHR handle = VK_NULL_HANDLE;
                const VkResult result =
                    d.CreateAccelerationStructure2KHR(d.device, &info, nullptr, &handle);
                require(result == VK_ERROR_FEATURE_NOT_PRESENT && handle == VK_NULL_HANDLE,
                    "a structure is made on a device that was not offered ray tracing");
            }
            require(counted.pool.reserved.load() == 0,
                "refusing a structure on a device without ray tracing asks the pool for nothing");
            require(counted.counts.resident() == resident_before,
                "refusing a structure on a device without ray tracing makes nothing resident");
            destroy_buffer(d, storage);
        }
        check(d.DeviceWaitIdle(d.device), "vkDeviceWaitIdle");
        d.DestroyCommandPool(d.device, d.pool, nullptr);
        d.DestroyDevice(d.device, nullptr);
    }
    {
        Device d = base;
        open_device(d, false);
        CountedPool counted(d);
        const uint64_t resident_before = counted.counts.resident();
        PipelineKind kind;
        kind.may_fail = true;
        for (uint32_t i = 0; i < 2; ++i) {
            Pipeline refused = make_pipeline(d, false, kind);
            require(refused.result != VK_SUCCESS,
                "a shader of ray queries is compiled on a device that was not offered ray "
                "tracing");
            std::printf("  a shader of ray queries was refused with result %d\n",
                static_cast<int>(refused.result));
            destroy_pipeline(d, refused);
        }
        require(counted.pool.reserved.load() == 0,
            "refusing a shader of ray queries without ray tracing asks the pool for nothing");
        require(counted.counts.resident() == resident_before,
            "refusing a shader of ray queries without ray tracing makes nothing resident");
        check(d.DeviceWaitIdle(d.device), "vkDeviceWaitIdle");
        d.DestroyCommandPool(d.device, d.pool, nullptr);
        d.DestroyDevice(d.device, nullptr);
    }
}

// Destroying ordinary buffers, with no structure waiting for memory and with
// many, by one thread and by four: what it costs is printed, and it is no
// more than a few seconds, which a lock held across every buffer destroyed
// while the structures that wait are looked through would exceed.
void check_buffer_destruction(Device& d) {
    constexpr uint32_t kBuffers = 10000;
    for (const uint32_t waiting : {0u, 4000u}) {
        Scene scene = make_scene(d);
        const VkDeviceSize size = build_sizes(d, scene.quad).accelerationStructureSize;
        Buffer storage = create_buffer(
            d, size * std::max(waiting, 1u), VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR);
        std::vector<VkAccelerationStructureKHR> handles;
        for (uint32_t i = 0; i < waiting; ++i) {
            auto info = structure<VkAccelerationStructureCreateInfoKHR>(
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR);
            info.buffer = storage.buffer;
            info.offset = size * i;
            info.size = size;
            info.type = kBottom;
            VkAccelerationStructureKHR handle{};
            check(d.CreateAccelerationStructureKHR(d.device, &info, nullptr, &handle),
                "vkCreateAccelerationStructureKHR");
            handles.push_back(handle);
        }
        const double one = time_buffer_destruction(d, kBuffers, 1);
        const double four = time_buffer_destruction(d, kBuffers, 4);
        std::printf("  %u buffers destroyed with %u structures waiting for memory: %.1f ms by one "
                    "thread, %.1f ms by four\n",
            kBuffers, waiting, one, four);
        require(one < 5000.0 && four < 5000.0, "destroying ordinary buffers is not slow");
        for (VkAccelerationStructureKHR handle : handles)
            d.DestroyAccelerationStructureKHR(d.device, handle, nullptr);
        destroy_buffer(d, storage);
        destroy_scene(d, scene);
    }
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
    {"table_limit_while_in_flight", check_table_limit_while_in_flight},
    {"table_waiting_for_host", check_table_waiting_for_host},
    {"table_churn", check_table_churn},
    {"creating_while_running", check_creating_while_running},
    {"table_growth_while_in_flight", check_table_growth_while_in_flight},
    {"memory_types", check_memory_types},
    {"identical_memory_types", [](Device& d) { check_identical_memory_types(d, false); }},
    {"entry_points", check_entry_points},
    {"null_and_ranges", check_null_and_ranges},
    {"wrapping_scratch", check_wrapping_scratch},
    {"instance_pointers_refused", check_instance_pointers_refused},
    {"mutable_layouts_refused", check_mutable_layouts_refused},
    {"buffer_destruction", check_buffer_destruction},
    {"zero_stride", check_zero_stride},
    {"host_visible_serialization", check_host_visible_serialization},
    {"standalone_structure_accounting", check_standalone_structure_accounting},
    {"top_level_serialization", check_top_level_serialization},
    {"buffer_destroyed_first", check_buffer_destroyed_first},
    {"destroyed_before_submission", check_destroyed_before_submission},
    {"host_visible_destroyed_before_submission", check_host_visible_destroyed_before_submission},
    {"destroyed_while_running", check_destroyed_while_running},
};

// All the cases, or the one that is named, each on a device of its own: what
// a case makes the table of structures grow to is not what the next starts
// with.
void run_on(const Device& instance, const char* only) {
    DeviceExtras extras;
    extras.mutable_descriptors = true;
    extras.timeline_semaphores = true;
    for (const Case& test : kCases) {
        if (only != nullptr && std::strcmp(only, test.name) != 0)
            continue;
        Device d = instance;
        open_device(d, true, true, extras);
        test.run(d);
        check(d.DeviceWaitIdle(d.device), "vkDeviceWaitIdle");
        d.DestroyCommandPool(d.device, d.pool, nullptr);
        d.DestroyDevice(d.device, nullptr);
        std::printf("ok %s\n", test.name);
    }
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
            check_off_layouts(d);
            check_off_hand_made(d);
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
