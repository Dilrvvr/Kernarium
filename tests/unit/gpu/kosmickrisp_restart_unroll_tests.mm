// SPDX-License-Identifier: GPL-2.0-or-later
#include "vulkan_draw_test.hpp"
#include "require.hpp"
#include "shaders/restart_unroll_spirv.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/* A GL application on a virtualized stack draws a scene as hundreds of
 * indexed triangle lists with primitive restart. Metal has no restart for
 * lists, so KosmicKrisp unrolls each such draw by a compute dispatch on a
 * geometry heap and draws the result indirectly. A compute encoder cannot
 * follow a render encoder in one Metal command buffer without ending it, so a
 * driver that launches each unroll where the draw is recorded ends the render
 * pass at every draw: hundreds of load and store passes per frame.
 *
 * Metal also draws no triangle fan, no 8-bit indices and no last provoking
 * vertex, so those draws are rewritten by the same compute, whether they have
 * indices or restart or not.
 *
 * The driver instead records a pass's unrolls into one compute encoder, in a
 * command buffer that runs before the one holding the pass. When something in
 * that command buffer could have written what the unrolls read, it splits the
 * command buffer first, which only a long pass repays. The guard counts what
 * that costs and what it must not change:
 *
 *  - a pass of hundreds of restart draws, or of other draws it rewrites, takes
 *    a bounded number of render and compute encoders, not one of each per
 *    draw, while a draw it rewrites nothing of takes no compute at all;
 *  - a draw without indices ignores primitive restart;
 *  - a short pass costs no split, and a recording splits a bounded number of
 *    times;
 *  - the image is that of the same triangles drawn without restart, whatever
 *    the index type, however many draws a pass has, whether the index data
 *    was written just before the pass, by a transfer or by a shader of an
 *    earlier pass, and when the heap the unrolls share overflows;
 *  - an occlusion query spanning the pass counts the same samples;
 *  - a barrier of addresses inside a render pass lets a later draw read what an
 *    earlier one stored, as a memory barrier does;
 *  - a command buffer submitted again replays with the index data it finds;
 *  - Metal refusing a command buffer or an encoder fails the recording, the
 *    encoder that resumes a split pass included, and the next one succeeds.
 *
 * It counts Metal calls by replacing selectors of the command buffer class and
 * of the device, so the counts depend on what the driver records, not on how
 * busy the host is. */

namespace {

using uml::gpu::test::check;
using uml::gpu::test::instance_function;
using uml::gpu::test::memory_type;
using uml::gpu::test::structure;
using uml::testing::require;

constexpr uint32_t kExtent = 256;
constexpr uint32_t kCell = 8;
constexpr uint32_t kColumns = kExtent / kCell;
constexpr uint32_t kCells = kColumns * kColumns;
/* The vertices a draw indexes: two triangles, and a vertex between them that
 * the restart sentinel leaves out of both. */
constexpr uint32_t kDrawVertices = 8;
constexpr uint64_t kTimeoutNanoseconds = 30'000'000'000ull;
/* The geometry heap starts at 1 MiB for the whole run, so that a pass of large
 * draws overflows it. */
constexpr const char* kHeapMiB = "1";

/* ---- Metal counting ---------------------------------------------------- */

std::atomic<uint32_t> command_buffers{0};
std::atomic<uint32_t> render_encoders{0};
std::atomic<uint32_t> compute_encoders{0};
/* The largest Metal heap made since it was last cleared. */
std::atomic<uint64_t> largest_heap{0};
/* Refuse to make a compute encoder, or a command buffer after this many more
 * have been made (negative: never). */
std::atomic<bool> refuse_compute{false};
std::atomic<int> buffers_before_refusal{-1};
/* Refuse the first render encoder asked for once this many more command
 * buffers have been begun (negative: never). */
std::atomic<int> begins_before_render_refusal{-1};

std::mutex allocator_mutex;
NSMutableSet* recording_allocators = nil;

IMP begin_implementation = nullptr;
IMP render_implementation = nullptr;
IMP compute_implementation = nullptr;
IMP new_buffer_implementation = nullptr;
IMP new_heap_implementation = nullptr;

/* The replacements forward to the originals through untyped function
 * pointers, with the objects that cross the call as plain pointers. The
 * make-selectors return their object as it came, so that ownership passes on
 * unchanged. */
void counted_begin(id receiver, SEL command, void* allocator) {
    command_buffers.fetch_add(1, std::memory_order_relaxed);
    if (const int left = begins_before_render_refusal.load(); left > 0)
        begins_before_render_refusal.store(left - 1);
    {
        std::lock_guard lock(allocator_mutex);
        [recording_allocators addObject:(__bridge id)allocator];
    }
    reinterpret_cast<void (*)(id, SEL, void*)>(begin_implementation)(receiver, command, allocator);
}

void* counted_render(id receiver, SEL command, void* descriptor) {
    render_encoders.fetch_add(1, std::memory_order_relaxed);
    if (begins_before_render_refusal.load() == 0) {
        begins_before_render_refusal.store(-1);
        return nullptr;
    }
    return reinterpret_cast<void* (*)(id, SEL, void*)>(render_implementation)(
        receiver, command, descriptor);
}

void* counted_compute(id receiver, SEL command) {
    compute_encoders.fetch_add(1, std::memory_order_relaxed);
    if (refuse_compute.load())
        return nullptr;
    return reinterpret_cast<void* (*)(id, SEL)>(compute_implementation)(receiver, command);
}

void* refusable_new_buffer(id receiver, SEL command) {
    const int left = buffers_before_refusal.load();
    if (left == 0)
        return nullptr;
    if (left > 0)
        buffers_before_refusal.store(left - 1);
    return reinterpret_cast<void* (*)(id, SEL)>(new_buffer_implementation)(receiver, command);
}

void* sized_new_heap(id receiver, SEL command, void* descriptor) {
    const uint64_t size = [(__bridge MTLHeapDescriptor*)descriptor size];
    uint64_t largest = largest_heap.load();
    while (largest < size && !largest_heap.compare_exchange_weak(largest, size)) {
    }
    return reinterpret_cast<void* (*)(id, SEL, void*)>(new_heap_implementation)(
        receiver, command, descriptor);
}

IMP replace(id object, SEL selector, IMP replacement, const char* what) {
    Method method = class_getInstanceMethod(object_getClass(object), selector);
    require(method != nullptr, std::string("the Metal object lacks ") + what);
    return method_setImplementation(method, replacement);
}

void count_metal() {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    require(device != nil, "no Metal device");
    id<MTL4CommandBuffer> buffer = [device newCommandBuffer];
    require(buffer != nil, "the device made no Metal 4 command buffer");
    recording_allocators = [NSMutableSet set];
    begin_implementation = replace(buffer, @selector(beginCommandBufferWithAllocator:),
        reinterpret_cast<IMP>(counted_begin), "begin");
    render_implementation = replace(buffer, @selector(renderCommandEncoderWithDescriptor:),
        reinterpret_cast<IMP>(counted_render), "render encoders");
    compute_implementation = replace(buffer, @selector(computeCommandEncoder),
        reinterpret_cast<IMP>(counted_compute), "compute encoders");
    new_buffer_implementation = replace(device, @selector(newCommandBuffer),
        reinterpret_cast<IMP>(refusable_new_buffer), "command buffers");
    new_heap_implementation = replace(
        device, @selector(newHeapWithDescriptor:), reinterpret_cast<IMP>(sized_new_heap), "heaps");
}

struct Cost {
    uint32_t command_buffers = 0;
    uint32_t render_encoders = 0;
    uint32_t compute_encoders = 0;
    uint64_t allocator_bytes = 0;
    uint64_t largest_heap = 0;
};

/* What Metal is asked for from here on, until the recording ends. */
class Counting {
public:
    Counting() : buffers_(command_buffers), renders_(render_encoders), computes_(compute_encoders) {
        largest_heap = 0;
        std::lock_guard lock(allocator_mutex);
        [recording_allocators removeAllObjects];
    }
    Cost cost() const {
        Cost cost;
        cost.command_buffers = command_buffers - buffers_;
        cost.render_encoders = render_encoders - renders_;
        cost.compute_encoders = compute_encoders - computes_;
        cost.largest_heap = largest_heap;
        std::lock_guard lock(allocator_mutex);
        for (id<MTL4CommandAllocator> allocator in recording_allocators)
            cost.allocator_bytes += [allocator allocatedSize];
        return cost;
    }

private:
    uint32_t buffers_, renders_, computes_;
};

/* ---- the scene --------------------------------------------------------- */

struct Vertex {
    float x, y;
    uint8_t r, g, b, a;
};

struct Draw {
    /* The cells its two triangles paint. */
    uint32_t first_cell = 0;
    uint32_t second_cell = 1;
    /* No indices at all, or only sentinels: nothing is drawn. */
    bool empty = false;
    bool only_restarts = false;
    /* The first triangle only, in indices of the same length. */
    bool half = false;
    /* Triangles appended beyond the two, over the same cells, so that the
     * unroll needs more of the geometry heap. */
    uint32_t repeats = 0;
    /* Read from a buffer, which the driver cannot unroll ahead of time. */
    bool indirect = false;
};

struct Pass {
    bool clear = false;
    std::vector<Draw> draws;
};

struct Scene {
    std::vector<Pass> passes;
    bool uint32_indices = false;
    /* Write each pass's indices to a device-local buffer with a transfer just
     * before the pass, behind a barrier of this destination access. */
    bool upload = false;
    /* The same with a render pass whose fragment shader copies them. */
    bool shader_write = false;
    /* The barrier behind the shader's copy names the index buffer's addresses
     * (VK_KHR_device_address_commands). */
    bool range_barrier = false;
    VkAccessFlags2 upload_access = VK_ACCESS_2_INDEX_READ_BIT;
    bool occlusion_query = false;
    /* A pass's draws as one multi-draw. */
    bool multi = false;
};

/* A draw of one cell's triangles in any topology, which the driver rewrites
 * when Metal draws the topology, index type or provoking vertex not at all. */
enum class Indices { none, u8, u16, u32 };

struct Shape {
    VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    Indices indices = Indices::none;
    /* The dynamic state: a list's indices then carry a sentinel between its
     * triangles, and a draw without indices ignores it. */
    bool restart = false;
    bool indirect = false;
    /* The fan's rim, walked again this many more times. */
    uint32_t repeats = 0;
    /* How many of its indices the bound range holds: all of them, the first
     * few, or none, with no index buffer at all. */
    int held = -1;
    /* Under conditional rendering of this value, if not negative. */
    int predicate = -1;
};

/* A clearing pass of shapes, one a cell, their colors flat. */
struct Shapes {
    std::vector<Shape> shapes;
    bool last_provoking = false;
    /* Runs of shapes alike as one multi-draw. */
    bool multi = false;
    /* Through a geometry shader that passes triangles on. */
    bool geometry = false;
    /* Index data written by a transfer just before the pass. */
    bool upload = false;
    /* Count the input assembly's primitives over the pass. */
    bool statistics = false;
    /* The reference draws its triangles in this mode too. Lines take the
     * last provoking vertex, which the driver draws by a stage of its own. */
    VkPolygonMode polygon = VK_POLYGON_MODE_FILL;
    /* A pass of one view, or over two layers of which the draws paint the
     * first. */
    bool multiview = false;
    bool layered = false;
    /* Through a vertex shader the driver runs as compute. */
    bool counted = false;
};

/* Whether the index data reaches the draws through a staging buffer. */
bool staged(const Scene& scene) {
    return scene.upload || scene.shader_write;
}

/* A cell's vertices: a triangle in the lower left half, the poison vertex far
 * to the side and a second triangle's vertices in the next cell. */
std::array<Vertex, kDrawVertices> vertices_of(const Draw& draw) {
    const auto corner = [](uint32_t cell, float dx, float dy, uint32_t shade) {
        const float column = float(cell % kColumns) + dx;
        const float row = float(cell / kColumns) + dy;
        const uint32_t hue = cell * 37u + shade;
        return Vertex{column / kColumns * 2.0f - 1.0f, row / kColumns * 2.0f - 1.0f,
            uint8_t(40u + hue % 215u), uint8_t(40u + (hue / 3u) % 215u),
            uint8_t(40u + (hue / 7u) % 215u), 255};
    };
    return {corner(draw.first_cell, 0.1f, 0.1f, 0), corner(draw.first_cell, 0.9f, 0.1f, 0),
        corner(draw.first_cell, 0.1f, 0.9f, 0),
            /* Taken into a triangle only if the sentinel is not honoured. */
        corner(draw.first_cell, 3.0f, 3.0f, 111), corner(draw.second_cell, 0.1f, 0.1f, 5),
        corner(draw.second_cell, 0.9f, 0.1f, 5), corner(draw.second_cell, 0.1f, 0.9f, 5),
        corner(draw.second_cell, 0.9f, 0.9f, 5)};
}

/* The indices of a draw as the application writes them, with the sentinel. */
std::vector<uint32_t> restart_indices(const Draw& draw, uint32_t sentinel) {
    if (draw.empty)
        return {};
    if (draw.only_restarts)
        return {sentinel, sentinel, sentinel};
    std::vector<uint32_t> indices;
    for (uint32_t repeat = 0; repeat <= draw.repeats; ++repeat) {
        uint32_t block[] = {0, 1, 2, 3, sentinel, 4, 5, 6, sentinel};
        if (draw.half)
            std::fill(std::begin(block) + 4, std::end(block), sentinel);
        indices.insert(indices.end(), std::begin(block), std::end(block));
    }
    return indices;
}

/* The triangles those indices assemble with restart: each run between
 * sentinels makes floor(length / 3) triangles. */
std::vector<uint32_t> expanded_indices(const std::vector<uint32_t>& indices, uint32_t sentinel) {
    std::vector<uint32_t> out, run;
    const auto flush = [&] {
        for (size_t i = 0; i + 3 <= run.size(); i += 3)
            out.insert(out.end(), run.begin() + long(i), run.begin() + long(i + 3));
        run.clear();
    };
    for (uint32_t index : indices) {
        if (index == sentinel)
            flush();
        else
            run.push_back(index);
    }
    flush();
    return out;
}

/* A cell's corners for a topology: the fan's center and rim, the strip's
 * zigzag, the list's two halves, and adjacent vertices far to the side. Each
 * has its own color, so that a triangle's flat color names its provoking
 * vertex. */
constexpr uint32_t kShapeVertices = 12;

std::array<Vertex, kShapeVertices> corners_of(uint32_t cell, VkPrimitiveTopology topology) {
    using Point = std::pair<float, float>;
    std::array<Point, kShapeVertices> at{};
    at.fill({3.0f, 3.0f});
    const auto set = [&](std::initializer_list<Point> points) {
        std::copy(points.begin(), points.end(), at.begin());
    };
    if (topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN)
        set({{0.5f, 0.5f}, {0.05f, 0.05f}, {0.95f, 0.05f}, {0.95f, 0.95f}, {0.05f, 0.95f},
            {0.05f, 0.05f}});
    else if (topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP)
        set({{0.05f, 0.05f}, {0.05f, 0.95f}, {0.5f, 0.05f}, {0.5f, 0.95f}, {0.95f, 0.05f},
            {0.95f, 0.95f}});
    else if (topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
        set({{0.05f, 0.05f}, {0.85f, 0.05f}, {0.05f, 0.85f}, {0.95f, 0.15f}, {0.95f, 0.95f},
            {0.15f, 0.95f}});
    else {
        /* A list with adjacency: the triangles are the even vertices. */
        const std::array<Point, 6> corners{{{0.05f, 0.05f}, {0.85f, 0.05f}, {0.05f, 0.85f},
            {0.95f, 0.15f}, {0.95f, 0.95f}, {0.15f, 0.95f}}};
        for (size_t i = 0; i < corners.size(); ++i)
            at[2 * i] = corners[i];
    }
    std::array<Vertex, kShapeVertices> result{};
    for (uint32_t i = 0; i < kShapeVertices; ++i) {
        const float column = float(cell % kColumns) + at[i].first;
        const float row = float(cell / kColumns) + at[i].second;
        result[i] = Vertex{column / kColumns * 2.0f - 1.0f, row / kColumns * 2.0f - 1.0f,
            uint8_t(30u + (cell * 37u + i * 41u) % 220u),
            uint8_t(30u + (cell * 11u + i * 97u) % 220u),
            uint8_t(30u + (cell * 5u + i * 151u) % 220u), 255};
    }
    return result;
}

constexpr uint32_t kSentinel = UINT32_MAX;

/* The corners a draw walks, in order, with the sentinel of a list whose
 * restart is enabled. */
std::vector<uint32_t> walk_of(const Shape& shape) {
    const bool adjacency = shape.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY;
    std::vector<uint32_t> walk;
    for (uint32_t i = 0; i < (adjacency ? kShapeVertices : 6u); ++i)
        walk.push_back(i);
    if (shape.restart && shape.indices != Indices::none &&
        shape.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST) {
        walk.insert(walk.begin() + 3, kSentinel);
        walk.push_back(kSentinel);
    }
    for (uint32_t repeat = 0; repeat < shape.repeats; ++repeat)
        for (uint32_t i = 1; i < 6; ++i)
            walk.push_back(i);
    return walk;
}

/* The corners of the triangles the draw assembles, each triangle turned so that
 * its provoking vertex comes first. */
std::vector<uint32_t> triangles_of(const Shape& shape, bool last) {
    const auto walk = walk_of(shape);
    std::vector<uint32_t> out, run;
    const auto triangle = [&](size_t a, size_t b, size_t c, size_t provoking) {
        const std::array<size_t, 3> at{a, b, c};
        for (size_t i = 0; i < 3; ++i)
            out.push_back(run[at[(provoking + i) % 3]]);
    };
    const auto flush = [&] {
        const size_t n = run.size();
        switch (shape.topology) {
        case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN:
            for (size_t i = 0; i + 2 < n; ++i)
                triangle(i + 1, i + 2, 0, last ? 1 : 0);
            break;
        case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP:
            /* The provoking vertex is the i-th or the (i + 2)-th. */
            for (size_t i = 0; i + 2 < n; ++i)
                triangle(i, i + 1, i + 2, last ? 2 : 0);
            break;
        case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST:
            for (size_t i = 0; i + 2 < n; i += 3)
                triangle(i, i + 1, i + 2, last ? 2 : 0);
            break;
        default:
            for (size_t i = 0; i + 5 < n; i += 6)
                triangle(i, i + 2, i + 4, last ? 2 : 0);
            break;
        }
        run.clear();
    };
    for (size_t i = 0; i < walk.size(); ++i) {
        if (walk[i] == kSentinel) {
            flush();
            continue;
        }
        /* Past the bound range, a robust draw reads index zero. */
        run.push_back(shape.held >= 0 && i >= size_t(shape.held) ? 0 : walk[i]);
    }
    flush();
    if (shape.held == 0)
        out.clear();
    return out;
}

/* ---- the fixture ------------------------------------------------------- */

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize size = 0;
};

class Fixture {
public:
    /* A robust device also bounds what its draws read. */
    explicit Fixture(bool robust = false);
    ~Fixture();
    Fixture(const Fixture&) = delete;

    struct Result {
        std::vector<uint8_t> pixels;
        uint64_t samples = 0;
        Cost cost;
        VkResult record = VK_SUCCESS;
    };

    /* Records the scene, with restart or as its expanded triangles, and runs
     * it, unless recording fails. */
    Result render(const Scene& scene, bool restart);
    /* One render pass: a draw's fragments store the source words, and after a
     * barrier, of the target's addresses or of all memory, a second draw shows
     * each fragment the word of its position. */
    Result render_stored(const std::vector<uint32_t>& words, bool addresses);
    /* Records the shapes, or the triangles they assemble as one list drawn
     * with the first provoking vertex, and runs it. */
    Result render_shapes(const Shapes& scene, bool reference);
    /* Records the scene once and submits it twice, rewriting the index data
     * between; returns the two images. */
    std::pair<std::vector<uint8_t>, std::vector<uint8_t>> render_twice(
        const Scene& first, const Scene& second, bool restart);
    /* Called once, just before the next recording ends. */
    std::function<void()> before_end;

private:
    struct Recorded {
        Buffer vertices, indices, staging, readback, commands_buffer;
        std::vector<VkDeviceSize> pass_offsets;
        std::vector<std::vector<VkDrawIndexedIndirectCommand>> commands;
        VkQueryPool queries = VK_NULL_HANDLE;
        /* The copy a shader makes, of a scene that writes by one. */
        VkDescriptorPool descriptors = VK_NULL_HANDLE;
        VkDescriptorSet copy = VK_NULL_HANDLE;
    };
    Buffer make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, bool device_local);
    void drop(Buffer& buffer);
    /* Lays out the scene's vertex and index data: host-visible for the draws,
     * or a staging copy of each pass's indices when it uploads them. */
    Recorded prepare(const Scene& scene, bool restart);
    void fill(const Scene& scene, bool restart, Recorded& data);
    VkResult record(const Scene& scene, bool restart, VkCommandBuffer command, Recorded& data,
        VkCommandBufferUsageFlags usage);
    void submit(VkCommandBuffer command);
    void memory_barrier(VkCommandBuffer command, VkPipelineStageFlags2 from,
        VkAccessFlags2 from_access, VkPipelineStageFlags2 to, VkAccessFlags2 to_access,
        VkDependencyFlags dependency = 0);
    /* The color image's layout, behind and ahead of all other work. */
    void transition(VkCommandBuffer command, VkImageLayout from, VkImageLayout to);
    /* The image, in the readback buffer the host reads. */
    void read_back(VkCommandBuffer command, const Buffer& readback);
    /* A barrier of a storage buffer's addresses alone. */
    void address_barrier(VkCommandBuffer command, const Buffer& buffer, VkPipelineStageFlags2 from,
        VkAccessFlags2 from_access, VkPipelineStageFlags2 to, VkAccessFlags2 to_access,
        VkDependencyFlags dependency);
    /* The set of a shader's copy from one storage buffer to another, in a pool
     * of its own. */
    VkDescriptorSet make_copy_set(VkBuffer source, VkBuffer target, VkDescriptorPool& pool);
    std::vector<uint8_t> pixels_of(const Recorded& data) const;
    void release(Recorded& data);

    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    PFN_vkGetDeviceProcAddr get_device_ = nullptr;
    VkQueue queue_ = VK_NULL_HANDLE;
    uint32_t family_ = 0;
    VkPhysicalDeviceMemoryProperties memory_{};
    VkImage image_ = VK_NULL_HANDLE;
    VkDeviceMemory image_memory_ = VK_NULL_HANDLE;
    VkImageView view_ = VK_NULL_HANDLE;
    VkImageView layers_view_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline restart_pipeline_ = VK_NULL_HANDLE;
    VkPipeline list_pipeline_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout copy_set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout copy_layout_ = VK_NULL_HANDLE;
    VkPipeline copy_pipeline_ = VK_NULL_HANDLE;
    VkPipeline store_pipeline_ = VK_NULL_HANDLE;
    VkPipeline show_pipeline_ = VK_NULL_HANDLE;
    /* Flat colors, the topology and restart dynamic. */
    VkPipeline first_pipeline_ = VK_NULL_HANDLE;
    VkPipeline lines_pipeline_ = VK_NULL_HANDLE;
    VkPipeline points_pipeline_ = VK_NULL_HANDLE;
    VkPipeline view_pipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout counted_layout_ = VK_NULL_HANDLE;
    VkPipeline counted_pipeline_ = VK_NULL_HANDLE;
    VkPipeline last_pipeline_ = VK_NULL_HANDLE;
    VkPipeline geometry_pipeline_ = VK_NULL_HANDLE;

    template <typename Function> Function device_function(const char* name) const {
        auto result = reinterpret_cast<Function>(get_device_(device_, name));
        require(result != nullptr, std::string("missing ") + name);
        return result;
    }
    enum class Draws {
        restart,
        list,
        copy,
        store,
        show,
        first,
        last,
        geometry,
        lines,
        points,
        view,
        counted
    };
    VkPipeline make_pipeline(Draws draws);
    void make_copy_layout();
    void copy_by_shader(
        VkCommandBuffer command, const Recorded& data, uint32_t base, uint32_t words);
    VkCommandPool make_pool();
};

#define DEVICE_CALL(name) device_function<PFN_##name>(#name)

Fixture::Fixture(bool robust) {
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

    uint32_t family_count = 0;
    auto families_of = instance_function<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        instance_, "vkGetPhysicalDeviceQueueFamilyProperties");
    families_of(physical_, &family_count, nullptr);
    std::vector<VkQueueFamilyProperties> families(family_count);
    families_of(physical_, &family_count, families.data());
    while (family_ < family_count && !(families[family_].queueFlags & VK_QUEUE_GRAPHICS_BIT))
        ++family_;
    require(family_ < family_count, "no graphics queue");
    instance_function<PFN_vkGetPhysicalDeviceMemoryProperties>(
        instance_, "vkGetPhysicalDeviceMemoryProperties")(physical_, &memory_);

    const float priority = 1.0f;
    auto queue_info =
        structure<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
    queue_info.queueFamilyIndex = family_;
    queue_info.queueCount = 1;
    queue_info.pQueuePriorities = &priority;
    auto restart = structure<VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVE_TOPOLOGY_LIST_RESTART_FEATURES_EXT);
    restart.primitiveTopologyListRestart = VK_TRUE;
    auto vulkan13 = structure<VkPhysicalDeviceVulkan13Features>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
    vulkan13.pNext = &restart;
    vulkan13.dynamicRendering = VK_TRUE;
    vulkan13.synchronization2 = VK_TRUE;
    auto multiview = structure<VkPhysicalDeviceMultiviewFeatures>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES);
    multiview.multiview = VK_TRUE;
    auto vulkan12 = structure<VkPhysicalDeviceVulkan12Features>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    vulkan12.bufferDeviceAddress = VK_TRUE;
    auto address_commands = structure<VkPhysicalDeviceDeviceAddressCommandsFeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_ADDRESS_COMMANDS_FEATURES_KHR);
    address_commands.pNext = &vulkan12;
    address_commands.deviceAddressCommands = VK_TRUE;
    auto local_read = structure<VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR);
    local_read.dynamicRenderingLocalRead = VK_TRUE;
    vulkan12.pNext = &local_read;
    auto provoking = structure<VkPhysicalDeviceProvokingVertexFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT);
    provoking.provokingVertexLast = VK_TRUE;
    local_read.pNext = &provoking;
    auto uint8 = structure<VkPhysicalDeviceIndexTypeUint8FeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_KHR);
    uint8.indexTypeUint8 = VK_TRUE;
    provoking.pNext = &uint8;
    auto robustness = structure<VkPhysicalDeviceRobustness2FeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_KHR);
    robustness.robustBufferAccess2 = VK_TRUE;
    robustness.nullDescriptor = VK_TRUE;
    auto maintenance6 = structure<VkPhysicalDeviceMaintenance6FeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_6_FEATURES_KHR);
    maintenance6.maintenance6 = VK_TRUE;
    maintenance6.pNext = &robustness;
    auto conditional = structure<VkPhysicalDeviceConditionalRenderingFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT);
    conditional.conditionalRendering = VK_TRUE;
    uint8.pNext = &conditional;
    if (robust)
        conditional.pNext = &maintenance6;
    auto multi = structure<VkPhysicalDeviceMultiDrawFeaturesEXT>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTI_DRAW_FEATURES_EXT);
    multi.multiDraw = VK_TRUE;
    multi.pNext = &address_commands;
    restart.pNext = &multi;
    VkPhysicalDeviceFeatures features{};
    features.occlusionQueryPrecise = VK_TRUE;
    features.fragmentStoresAndAtomics = VK_TRUE;
    features.geometryShader = VK_TRUE;
    features.pipelineStatisticsQuery = VK_TRUE;
    features.fillModeNonSolid = VK_TRUE;
    features.vertexPipelineStoresAndAtomics = VK_TRUE;
    features.robustBufferAccess = robust;
    std::vector<const char*> extensions{VK_EXT_PRIMITIVE_TOPOLOGY_LIST_RESTART_EXTENSION_NAME,
        VK_EXT_MULTI_DRAW_EXTENSION_NAME, VK_KHR_DEVICE_ADDRESS_COMMANDS_EXTENSION_NAME,
        VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME, VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME,
        VK_KHR_INDEX_TYPE_UINT8_EXTENSION_NAME, VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME};
    if (robust) {
        extensions.push_back(VK_KHR_ROBUSTNESS_2_EXTENSION_NAME);
        extensions.push_back(VK_KHR_MAINTENANCE_6_EXTENSION_NAME);
    }
    auto device_info = structure<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    multiview.pNext = &vulkan13;
    device_info.pNext = &multiview;
    device_info.queueCreateInfoCount = 1;
    device_info.pQueueCreateInfos = &queue_info;
    device_info.enabledExtensionCount = uint32_t(extensions.size());
    device_info.ppEnabledExtensionNames = extensions.data();
    device_info.pEnabledFeatures = &features;
    check(instance_function<PFN_vkCreateDevice>(instance_, "vkCreateDevice")(
              physical_, &device_info, nullptr, &device_),
        "vkCreateDevice");
    get_device_ = instance_function<PFN_vkGetDeviceProcAddr>(instance_, "vkGetDeviceProcAddr");
    DEVICE_CALL(vkGetDeviceQueue)(device_, family_, 0, &queue_);

    auto image_info = structure<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = VK_FORMAT_R8G8B8A8_UNORM;
    image_info.extent = {kExtent, kExtent, 1};
    image_info.mipLevels = 1;
    image_info.arrayLayers = 2;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    check(DEVICE_CALL(vkCreateImage)(device_, &image_info, nullptr, &image_), "vkCreateImage");
    VkMemoryRequirements requirements{};
    DEVICE_CALL(vkGetImageMemoryRequirements)(device_, image_, &requirements);
    auto allocation = structure<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    allocation.allocationSize = requirements.size;
    const auto type =
        memory_type(memory_, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    require(type.has_value(), "no device-local memory");
    allocation.memoryTypeIndex = *type;
    check(DEVICE_CALL(vkAllocateMemory)(device_, &allocation, nullptr, &image_memory_),
        "image memory");
    check(DEVICE_CALL(vkBindImageMemory)(device_, image_, image_memory_, 0), "bind image");
    auto view_info = structure<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    view_info.image = image_;
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = VK_FORMAT_R8G8B8A8_UNORM;
    view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    check(DEVICE_CALL(vkCreateImageView)(device_, &view_info, nullptr, &view_), "view");
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    view_info.subresourceRange.layerCount = 2;
    check(DEVICE_CALL(vkCreateImageView)(device_, &view_info, nullptr, &layers_view_), "view");

    auto layout_info =
        structure<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    check(DEVICE_CALL(vkCreatePipelineLayout)(device_, &layout_info, nullptr, &layout_), "layout");
    make_copy_layout();
    const VkPushConstantRange address{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(VkDeviceAddress)};
    layout_info.pushConstantRangeCount = 1;
    layout_info.pPushConstantRanges = &address;
    check(DEVICE_CALL(vkCreatePipelineLayout)(device_, &layout_info, nullptr, &counted_layout_),
        "counted layout");
    counted_pipeline_ = make_pipeline(Draws::counted);
    restart_pipeline_ = make_pipeline(Draws::restart);
    list_pipeline_ = make_pipeline(Draws::list);
    copy_pipeline_ = make_pipeline(Draws::copy);
    store_pipeline_ = make_pipeline(Draws::store);
    show_pipeline_ = make_pipeline(Draws::show);
    first_pipeline_ = make_pipeline(Draws::first);
    last_pipeline_ = make_pipeline(Draws::last);
    geometry_pipeline_ = make_pipeline(Draws::geometry);
    lines_pipeline_ = make_pipeline(Draws::lines);
    points_pipeline_ = make_pipeline(Draws::points);
    view_pipeline_ = make_pipeline(Draws::view);
}

void Fixture::make_copy_layout() {
    std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
    for (uint32_t i = 0; i < bindings.size(); ++i)
        bindings[i] = {
            i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    auto set_info = structure<VkDescriptorSetLayoutCreateInfo>(
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    set_info.bindingCount = uint32_t(bindings.size());
    set_info.pBindings = bindings.data();
    check(DEVICE_CALL(vkCreateDescriptorSetLayout)(device_, &set_info, nullptr, &copy_set_layout_),
        "set layout");
    const VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 2 * sizeof(uint32_t)};
    auto info =
        structure<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    info.setLayoutCount = 1;
    info.pSetLayouts = &copy_set_layout_;
    info.pushConstantRangeCount = 1;
    info.pPushConstantRanges = &range;
    check(
        DEVICE_CALL(vkCreatePipelineLayout)(device_, &info, nullptr, &copy_layout_), "copy layout");
}

Fixture::~Fixture() {
    DEVICE_CALL(vkDestroyPipeline)(device_, restart_pipeline_, nullptr);
    DEVICE_CALL(vkDestroyPipeline)(device_, list_pipeline_, nullptr);
    DEVICE_CALL(vkDestroyPipeline)(device_, copy_pipeline_, nullptr);
    DEVICE_CALL(vkDestroyPipeline)(device_, store_pipeline_, nullptr);
    DEVICE_CALL(vkDestroyPipeline)(device_, show_pipeline_, nullptr);
    DEVICE_CALL(vkDestroyPipeline)(device_, first_pipeline_, nullptr);
    DEVICE_CALL(vkDestroyPipeline)(device_, last_pipeline_, nullptr);
    DEVICE_CALL(vkDestroyPipeline)(device_, geometry_pipeline_, nullptr);
    DEVICE_CALL(vkDestroyPipeline)(device_, lines_pipeline_, nullptr);
    DEVICE_CALL(vkDestroyPipeline)(device_, points_pipeline_, nullptr);
    DEVICE_CALL(vkDestroyPipeline)(device_, view_pipeline_, nullptr);
    DEVICE_CALL(vkDestroyPipeline)(device_, counted_pipeline_, nullptr);
    DEVICE_CALL(vkDestroyPipelineLayout)(device_, counted_layout_, nullptr);
    DEVICE_CALL(vkDestroyPipelineLayout)(device_, copy_layout_, nullptr);
    DEVICE_CALL(vkDestroyDescriptorSetLayout)(device_, copy_set_layout_, nullptr);
    DEVICE_CALL(vkDestroyPipelineLayout)(device_, layout_, nullptr);
    DEVICE_CALL(vkDestroyImageView)(device_, view_, nullptr);
    DEVICE_CALL(vkDestroyImageView)(device_, layers_view_, nullptr);
    DEVICE_CALL(vkDestroyImage)(device_, image_, nullptr);
    DEVICE_CALL(vkFreeMemory)(device_, image_memory_, nullptr);
    DEVICE_CALL(vkDestroyDevice)(device_, nullptr);
    instance_function<PFN_vkDestroyInstance>(instance_, "vkDestroyInstance")(instance_, nullptr);
}

VkPipeline Fixture::make_pipeline(Draws draws) {
    /* One triangle over the viewport, its vertices from no buffer; the draws
     * that write a buffer write no color. */
    const bool full = draws == Draws::copy || draws == Draws::store || draws == Draws::show;
    const bool colored = draws != Draws::copy && draws != Draws::store;
    const auto module = [&](const auto& words) {
        auto info =
            structure<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        info.codeSize = words.size() * sizeof(uint32_t);
        info.pCode = words.data();
        VkShaderModule result = VK_NULL_HANDLE;
        check(DEVICE_CALL(vkCreateShaderModule)(device_, &info, nullptr, &result), "shader");
        return result;
    };
    const VkShaderModule vertex = full ? module(restart_unroll_copy_vertex)
        : draws == Draws::counted      ? module(restart_unroll_count_vertex)
                                       : module(restart_unroll_vertex);
    const bool shaped = draws == Draws::first || draws == Draws::last || draws == Draws::geometry ||
        draws == Draws::lines || draws == Draws::points || draws == Draws::view ||
        draws == Draws::counted;
    const VkShaderModule fragment = draws == Draws::copy ? module(restart_unroll_copy_fragment)
        : draws == Draws::store                          ? module(restart_unroll_store_fragment)
        : draws == Draws::show                           ? module(restart_unroll_show_fragment)
        : shaped                                         ? module(restart_unroll_flat_fragment)
                                                         : module(restart_unroll_fragment);
    const VkShaderModule geometry =
        draws == Draws::geometry ? module(restart_unroll_through_geometry) : VK_NULL_HANDLE;
    std::array<VkPipelineShaderStageCreateInfo, 3> stages{};
    for (auto& stage : stages) {
        stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stage.pName = "main";
    }
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertex;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragment;
    stages[2].stage = VK_SHADER_STAGE_GEOMETRY_BIT;
    stages[2].module = geometry;
    const VkVertexInputBindingDescription binding{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    const std::array<VkVertexInputAttributeDescription, 2> attributes{
        {{0, 0, VK_FORMAT_R32G32_SFLOAT, 0}, {1, 0, VK_FORMAT_R8G8B8A8_UNORM, 8}}};
    auto input = structure<VkPipelineVertexInputStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    input.vertexBindingDescriptionCount = full ? 0 : 1;
    input.pVertexBindingDescriptions = &binding;
    input.vertexAttributeDescriptionCount = full ? 0 : uint32_t(attributes.size());
    input.pVertexAttributeDescriptions = attributes.data();
    auto assembly = structure<VkPipelineInputAssemblyStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    assembly.primitiveRestartEnable = draws == Draws::restart;
    const VkViewport viewport{0, 0, float(kExtent), float(kExtent), 0, 1};
    const VkRect2D scissor{{0, 0}, {kExtent, kExtent}};
    auto view = structure<VkPipelineViewportStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    view.viewportCount = 1;
    view.pViewports = &viewport;
    view.scissorCount = 1;
    view.pScissors = &scissor;
    auto raster = structure<VkPipelineRasterizationStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    raster.lineWidth = 1.0f;
    raster.polygonMode = draws == Draws::lines ? VK_POLYGON_MODE_LINE
        : draws == Draws::points               ? VK_POLYGON_MODE_POINT
                                               : VK_POLYGON_MODE_FILL;
    auto provoking_state = structure<VkPipelineRasterizationProvokingVertexStateCreateInfoEXT>(
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT);
    provoking_state.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
    if (draws == Draws::last || draws == Draws::lines)
        raster.pNext = &provoking_state;
    const std::array<VkDynamicState, 2> dynamic_states{
        VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
    auto dynamic = structure<VkPipelineDynamicStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
    dynamic.dynamicStateCount = uint32_t(dynamic_states.size());
    dynamic.pDynamicStates = dynamic_states.data();
    auto multisample = structure<VkPipelineMultisampleStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    const VkPipelineColorBlendAttachmentState attachment{
        VK_FALSE, {}, {}, {}, {}, {}, {}, colored ? 0xfu : 0u};
    auto blend = structure<VkPipelineColorBlendStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    auto rendering =
        structure<VkPipelineRenderingCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &format;
    rendering.viewMask = draws == Draws::view ? 1 : 0;
    auto info =
        structure<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    info.pNext = &rendering;
    info.stageCount = geometry ? 3 : 2;
    info.pStages = stages.data();
    if (shaped)
        info.pDynamicState = &dynamic;
    info.pVertexInputState = &input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &view;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pColorBlendState = &blend;
    info.layout = full ? copy_layout_ : draws == Draws::counted ? counted_layout_ : layout_;
    VkPipeline pipeline = VK_NULL_HANDLE;
    check(DEVICE_CALL(vkCreateGraphicsPipelines)(
              device_, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline),
        "pipeline");
    DEVICE_CALL(vkDestroyShaderModule)(device_, vertex, nullptr);
    DEVICE_CALL(vkDestroyShaderModule)(device_, fragment, nullptr);
    if (geometry)
        DEVICE_CALL(vkDestroyShaderModule)(device_, geometry, nullptr);
    return pipeline;
}

Buffer Fixture::make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, bool device_local) {
    Buffer result;
    result.size = std::max<VkDeviceSize>(size, 4);
    auto info = structure<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    info.size = result.size;
    info.usage = usage;
    check(DEVICE_CALL(vkCreateBuffer)(device_, &info, nullptr, &result.buffer), "vkCreateBuffer");
    VkMemoryRequirements requirements{};
    DEVICE_CALL(vkGetBufferMemoryRequirements)(device_, result.buffer, &requirements);
    const auto type = memory_type(memory_, requirements.memoryTypeBits,
        device_local ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT
                     : VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    require(type.has_value(), "no memory type for a buffer");
    auto allocation = structure<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = *type;
    auto flags = structure<VkMemoryAllocateFlagsInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO);
    flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    if (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT)
        allocation.pNext = &flags;
    check(DEVICE_CALL(vkAllocateMemory)(device_, &allocation, nullptr, &result.memory), "memory");
    check(DEVICE_CALL(vkBindBufferMemory)(device_, result.buffer, result.memory, 0), "bind");
    if (!device_local)
        check(DEVICE_CALL(vkMapMemory)(device_, result.memory, 0, VK_WHOLE_SIZE, 0, &result.mapped),
            "map");
    return result;
}

void Fixture::drop(Buffer& buffer) {
    if (buffer.buffer) {
        DEVICE_CALL(vkDestroyBuffer)(device_, buffer.buffer, nullptr);
        DEVICE_CALL(vkFreeMemory)(device_, buffer.memory, nullptr);
        buffer = {};
    }
}

VkDescriptorSet Fixture::make_copy_set(
    VkBuffer source, VkBuffer target, VkDescriptorPool& descriptors) {
    const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    auto pool =
        structure<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
    pool.maxSets = 1;
    pool.poolSizeCount = 1;
    pool.pPoolSizes = &size;
    check(DEVICE_CALL(vkCreateDescriptorPool)(device_, &pool, nullptr, &descriptors),
        "descriptor pool");
    auto allocate =
        structure<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    allocate.descriptorPool = descriptors;
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts = &copy_set_layout_;
    VkDescriptorSet set = VK_NULL_HANDLE;
    check(DEVICE_CALL(vkAllocateDescriptorSets)(device_, &allocate, &set), "set");
    const std::array<VkDescriptorBufferInfo, 2> buffers{
        {{source, 0, VK_WHOLE_SIZE}, {target, 0, VK_WHOLE_SIZE}}};
    std::array<VkWriteDescriptorSet, 2> writes{};
    for (uint32_t i = 0; i < writes.size(); ++i) {
        writes[i] = structure<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &buffers[i];
    }
    DEVICE_CALL(vkUpdateDescriptorSets)(
        device_, uint32_t(writes.size()), writes.data(), 0, nullptr);
    return set;
}

Fixture::Recorded Fixture::prepare(const Scene& scene, bool restart) {
    Recorded data;
    const uint32_t width = scene.uint32_indices ? 4 : 2;
    VkDeviceSize vertex_bytes = 0, index_bytes = 0;
    VkDeviceSize largest_pass = 0;
    for (const Pass& pass : scene.passes) {
        VkDeviceSize pass_bytes = 0;
        for (const Draw& draw : pass.draws) {
            const uint32_t sentinel = scene.uint32_indices ? UINT32_MAX : 0xffffu;
            auto indices = restart_indices(draw, sentinel);
            if (!restart)
                indices = expanded_indices(indices, sentinel);
            pass_bytes += indices.size() * width;
            vertex_bytes += kDrawVertices * sizeof(Vertex);
        }
        /* A transfer writes whole words. */
        pass_bytes = (pass_bytes + 3) & ~VkDeviceSize(3);
        data.pass_offsets.push_back(staged(scene) ? 0 : index_bytes);
        index_bytes += pass_bytes;
        largest_pass = std::max(largest_pass, pass_bytes);
    }
    data.vertices = make_buffer(vertex_bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, false);
    data.indices = make_buffer(staged(scene) ? largest_pass : index_bytes,
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        staged(scene));
    if (staged(scene))
        data.staging = make_buffer(index_bytes,
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
    if (scene.shader_write)
        data.copy = make_copy_set(data.staging.buffer, data.indices.buffer, data.descriptors);
    data.readback = make_buffer(kExtent * kExtent * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
    size_t draw_count = 0;
    for (const Pass& pass : scene.passes)
        draw_count += pass.draws.size();
    data.commands_buffer = make_buffer(draw_count * sizeof(VkDrawIndexedIndirectCommand),
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, false);
    if (scene.occlusion_query) {
        auto info = structure<VkQueryPoolCreateInfo>(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
        info.queryType = VK_QUERY_TYPE_OCCLUSION;
        info.queryCount = 1;
        check(DEVICE_CALL(vkCreateQueryPool)(device_, &info, nullptr, &data.queries), "query pool");
    }
    fill(scene, restart, data);
    return data;
}

void Fixture::fill(const Scene& scene, bool restart, Recorded& data) {
    const uint32_t width = scene.uint32_indices ? 4 : 2;
    const uint32_t sentinel = scene.uint32_indices ? UINT32_MAX : 0xffffu;
    auto* vertices = static_cast<uint8_t*>(data.vertices.mapped);
    auto* indices =
        static_cast<uint8_t*>(staged(scene) ? data.staging.mapped : data.indices.mapped);
    VkDeviceSize staging_offset = 0;
    uint32_t draw_number = 0;
    data.commands.clear();
    for (size_t p = 0; p < scene.passes.size(); ++p) {
        VkDeviceSize at = staged(scene) ? staging_offset : data.pass_offsets[p];
        const VkDeviceSize start = at;
        std::vector<VkDrawIndexedIndirectCommand> commands;
        for (const Draw& draw : scene.passes[p].draws) {
            const auto cell = vertices_of(draw);
            std::memcpy(vertices + size_t(draw_number) * sizeof(cell), cell.data(), sizeof(cell));
            auto list = restart_indices(draw, sentinel);
            if (!restart)
                list = expanded_indices(list, sentinel);
            for (size_t i = 0; i < list.size(); ++i)
                std::memcpy(indices + at + i * width, &list[i], width);
            VkDrawIndexedIndirectCommand command{};
            command.indexCount = uint32_t(list.size());
            command.instanceCount = 1;
            command.firstIndex = uint32_t((at - start) / width);
            command.vertexOffset = int32_t(draw_number * kDrawVertices);
            commands.push_back(command);
            std::memcpy(static_cast<uint8_t*>(data.commands_buffer.mapped) +
                    size_t(draw_number) * sizeof(command),
                &command, sizeof(command));
            at += list.size() * width;
            ++draw_number;
        }
        staging_offset = (at + 3) & ~VkDeviceSize(3);
        data.commands.push_back(std::move(commands));
    }
}

VkResult Fixture::record(const Scene& scene, bool restart, VkCommandBuffer command, Recorded& data,
    VkCommandBufferUsageFlags usage) {
    auto begin = structure<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    begin.flags = usage;
    check(DEVICE_CALL(vkBeginCommandBuffer)(command, &begin), "begin");

    if (data.queries)
        DEVICE_CALL(vkCmdResetQueryPool)(command, data.queries, 0, 1);
    transition(command, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

    VkDeviceSize done = 0;
    size_t drawn = 0;
    for (size_t p = 0; p < scene.passes.size(); ++p) {
        const Pass& pass = scene.passes[p];
        const auto& commands = data.commands[p];
        if (staged(scene)) {
            VkDeviceSize bytes = 0;
            for (const auto& draw : commands)
                bytes += draw.indexCount * (scene.uint32_indices ? 4u : 2u);
            bytes = (bytes + 3) & ~VkDeviceSize(3);
            const VkPipelineStageFlags2 writer = scene.upload
                ? VK_PIPELINE_STAGE_2_TRANSFER_BIT
                : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            const VkAccessFlags2 write = scene.upload ? VK_ACCESS_2_TRANSFER_WRITE_BIT
                                                      : VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            /* The pass before has read the buffer this writes. */
            memory_barrier(command, VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT, VK_ACCESS_2_INDEX_READ_BIT,
                writer, write);
            if (bytes && scene.upload) {
                const VkBufferCopy region{done, 0, bytes};
                DEVICE_CALL(vkCmdCopyBuffer)(
                    command, data.staging.buffer, data.indices.buffer, 1, &region);
            } else if (bytes) {
                copy_by_shader(command, data, uint32_t(done / 4), uint32_t(bytes / 4));
            }
            done += bytes;
            if (scene.range_barrier)
                address_barrier(command, data.indices, writer, write,
                    VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT, scene.upload_access, 0);
            else
                memory_barrier(command, writer, write, VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT,
                    scene.upload_access);
        }
        auto attachment =
            structure<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        attachment.imageView = view_;
        attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        attachment.loadOp = pass.clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachment.clearValue.color = {{0.1f, 0.2f, 0.3f, 1.0f}};
        auto rendering = structure<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
        rendering.renderArea = {{0, 0}, {kExtent, kExtent}};
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &attachment;
        /* Behind the draws of the pass before, or of a shader's copy. */
        if (p != 0 || scene.shader_write)
            memory_barrier(command, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        DEVICE_CALL(vkCmdBeginRendering)(command, &rendering);
        DEVICE_CALL(vkCmdBindPipeline)(
            command, VK_PIPELINE_BIND_POINT_GRAPHICS, restart ? restart_pipeline_ : list_pipeline_);
        const VkDeviceSize zero = 0;
        DEVICE_CALL(vkCmdBindVertexBuffers)(command, 0, 1, &data.vertices.buffer, &zero);
        DEVICE_CALL(vkCmdBindIndexBuffer)(command, data.indices.buffer, data.pass_offsets[p],
            scene.uint32_indices ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        if (data.queries && p == 0)
            DEVICE_CALL(vkCmdBeginQuery)(command, data.queries, 0, VK_QUERY_CONTROL_PRECISE_BIT);
        if (scene.multi) {
            std::vector<VkMultiDrawIndexedInfoEXT> infos;
            for (const auto& draw : commands)
                infos.push_back({draw.firstIndex, draw.indexCount, draw.vertexOffset});
            DEVICE_CALL(vkCmdDrawMultiIndexedEXT)(command, uint32_t(infos.size()), infos.data(), 1,
                0, sizeof(VkMultiDrawIndexedInfoEXT), nullptr);
        } else {
            for (size_t i = 0; i < commands.size(); ++i) {
                const auto& draw = commands[i];
                if (pass.draws[i].indirect) {
                    DEVICE_CALL(vkCmdDrawIndexedIndirect)(command, data.commands_buffer.buffer,
                        (drawn + i) * sizeof(VkDrawIndexedIndirectCommand), 1,
                        sizeof(VkDrawIndexedIndirectCommand));
                } else {
                    DEVICE_CALL(vkCmdDrawIndexed)(command, draw.indexCount, draw.instanceCount,
                        draw.firstIndex, draw.vertexOffset, 0);
                }
            }
        }
        drawn += commands.size();
        if (data.queries && p == 0)
            DEVICE_CALL(vkCmdEndQuery)(command, data.queries, 0);
        DEVICE_CALL(vkCmdEndRendering)(command);
    }

    read_back(command, data.readback);
    if (before_end)
        std::exchange(before_end, nullptr)();
    return DEVICE_CALL(vkEndCommandBuffer)(command);
}

void Fixture::copy_by_shader(
    VkCommandBuffer command, const Recorded& data, uint32_t base, uint32_t words) {
    auto attachment =
        structure<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
    attachment.imageView = view_;
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    auto rendering = structure<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
    rendering.renderArea = {{0, 0}, {kExtent, kExtent}};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &attachment;
    DEVICE_CALL(vkCmdBeginRendering)(command, &rendering);
    DEVICE_CALL(vkCmdBindPipeline)(command, VK_PIPELINE_BIND_POINT_GRAPHICS, copy_pipeline_);
    DEVICE_CALL(vkCmdBindDescriptorSets)(
        command, VK_PIPELINE_BIND_POINT_GRAPHICS, copy_layout_, 0, 1, &data.copy, 0, nullptr);
    const std::array<uint32_t, 2> push{base, words};
    DEVICE_CALL(vkCmdPushConstants)(
        command, copy_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), push.data());
    DEVICE_CALL(vkCmdDraw)(command, 3, 1, 0, 0);
    DEVICE_CALL(vkCmdEndRendering)(command);
}

VkCommandPool Fixture::make_pool() {
    auto info = structure<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    info.queueFamilyIndex = family_;
    info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool = VK_NULL_HANDLE;
    check(DEVICE_CALL(vkCreateCommandPool)(device_, &info, nullptr, &pool), "pool");
    return pool;
}

void Fixture::address_barrier(VkCommandBuffer command, const Buffer& buffer,
    VkPipelineStageFlags2 from, VkAccessFlags2 from_access, VkPipelineStageFlags2 to,
    VkAccessFlags2 to_access, VkDependencyFlags dependency) {
    auto address =
        structure<VkBufferDeviceAddressInfo>(VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO);
    address.buffer = buffer.buffer;
    auto range = structure<VkMemoryRangeBarrierKHR>(VK_STRUCTURE_TYPE_MEMORY_RANGE_BARRIER_KHR);
    range.srcStageMask = from;
    range.srcAccessMask = from_access;
    range.dstStageMask = to;
    range.dstAccessMask = to_access;
    range.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    range.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    range.addressRange = {DEVICE_CALL(vkGetBufferDeviceAddress)(device_, &address), buffer.size};
    range.addressFlags =
        VK_ADDRESS_COMMAND_STORAGE_BUFFER_USAGE_BIT_KHR | VK_ADDRESS_COMMAND_FULLY_BOUND_BIT_KHR;
    auto ranges =
        structure<VkMemoryRangeBarriersInfoKHR>(VK_STRUCTURE_TYPE_MEMORY_RANGE_BARRIERS_INFO_KHR);
    ranges.memoryRangeBarrierCount = 1;
    ranges.pMemoryRangeBarriers = &range;
    auto info = structure<VkDependencyInfo>(VK_STRUCTURE_TYPE_DEPENDENCY_INFO);
    info.pNext = &ranges;
    info.dependencyFlags = dependency;
    DEVICE_CALL(vkCmdPipelineBarrier2)(command, &info);
}

void Fixture::memory_barrier(VkCommandBuffer command, VkPipelineStageFlags2 from,
    VkAccessFlags2 from_access, VkPipelineStageFlags2 to, VkAccessFlags2 to_access,
    VkDependencyFlags dependency) {
    auto memory = structure<VkMemoryBarrier2>(VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
    memory.srcStageMask = from;
    memory.srcAccessMask = from_access;
    memory.dstStageMask = to;
    memory.dstAccessMask = to_access;
    auto info = structure<VkDependencyInfo>(VK_STRUCTURE_TYPE_DEPENDENCY_INFO);
    info.dependencyFlags = dependency;
    info.memoryBarrierCount = 1;
    info.pMemoryBarriers = &memory;
    DEVICE_CALL(vkCmdPipelineBarrier2)(command, &info);
}

void Fixture::transition(VkCommandBuffer command, VkImageLayout from, VkImageLayout to) {
    auto image = structure<VkImageMemoryBarrier2>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2);
    image.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    image.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    image.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    image.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    image.oldLayout = from;
    image.newLayout = to;
    image.image = image_;
    image.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 2};
    auto info = structure<VkDependencyInfo>(VK_STRUCTURE_TYPE_DEPENDENCY_INFO);
    info.imageMemoryBarrierCount = 1;
    info.pImageMemoryBarriers = &image;
    DEVICE_CALL(vkCmdPipelineBarrier2)(command, &info);
}

void Fixture::read_back(VkCommandBuffer command, const Buffer& readback) {
    transition(
        command, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {kExtent, kExtent, 1};
    DEVICE_CALL(vkCmdCopyImageToBuffer)(
        command, image_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &region);
    memory_barrier(command, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
}

void Fixture::submit(VkCommandBuffer command) {
    auto fence_info = structure<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
    VkFence fence = VK_NULL_HANDLE;
    check(DEVICE_CALL(vkCreateFence)(device_, &fence_info, nullptr, &fence), "fence");
    auto info = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    info.commandBufferCount = 1;
    info.pCommandBuffers = &command;
    check(DEVICE_CALL(vkQueueSubmit)(queue_, 1, &info, fence), "submit");
    check(DEVICE_CALL(vkWaitForFences)(device_, 1, &fence, VK_TRUE, kTimeoutNanoseconds),
        "the submission did not complete");
    DEVICE_CALL(vkDestroyFence)(device_, fence, nullptr);
}

std::vector<uint8_t> Fixture::pixels_of(const Recorded& data) const {
    const auto* bytes = static_cast<const uint8_t*>(data.readback.mapped);
    return {bytes, bytes + size_t(kExtent) * kExtent * 4};
}

void Fixture::release(Recorded& data) {
    drop(data.vertices);
    drop(data.indices);
    drop(data.staging);
    drop(data.readback);
    drop(data.commands_buffer);
    if (data.queries)
        DEVICE_CALL(vkDestroyQueryPool)(device_, data.queries, nullptr);
    if (data.descriptors)
        DEVICE_CALL(vkDestroyDescriptorPool)(device_, data.descriptors, nullptr);
}

Fixture::Result Fixture::render(const Scene& scene, bool restart) {
    Recorded data = prepare(scene, restart);
    /* A pool of its own: the driver keeps no command buffers for it. */
    VkCommandPool pool = make_pool();
    auto allocate =
        structure<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    allocate.commandPool = pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer command = VK_NULL_HANDLE;
    check(DEVICE_CALL(vkAllocateCommandBuffers)(device_, &allocate, &command), "command buffer");

    Result result;
    const Counting counting;
    result.record =
        record(scene, restart, command, data, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
    result.cost = counting.cost();
    if (result.record == VK_SUCCESS) {
        submit(command);
        result.pixels = pixels_of(data);
        if (data.queries)
            check(DEVICE_CALL(vkGetQueryPoolResults)(device_, data.queries, 0, 1,
                      sizeof(result.samples), &result.samples, sizeof(result.samples),
                      VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT),
                "query result");
    }
    DEVICE_CALL(vkDestroyCommandPool)(device_, pool, nullptr);
    release(data);
    return result;
}

Fixture::Result Fixture::render_stored(const std::vector<uint32_t>& words, bool addresses) {
    const VkDeviceSize bytes = words.size() * sizeof(uint32_t);
    Buffer source = make_buffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
    /* The words, and behind them room for what the second draw read. */
    Buffer target = make_buffer(2 * bytes,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, false);
    Buffer readback = make_buffer(kExtent * kExtent * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
    std::memcpy(source.mapped, words.data(), size_t(bytes));
    /* Every word the second draw could read too early is another one. */
    for (size_t i = 0; i < words.size(); ++i)
        static_cast<uint32_t*>(target.mapped)[i] = ~words[i];
    VkDescriptorPool descriptors = VK_NULL_HANDLE;
    const VkDescriptorSet set = make_copy_set(source.buffer, target.buffer, descriptors);
    VkCommandPool pool = make_pool();
    auto allocate =
        structure<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    allocate.commandPool = pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer command = VK_NULL_HANDLE;
    check(DEVICE_CALL(vkAllocateCommandBuffers)(device_, &allocate, &command), "command buffer");

    const Counting counting;
    auto begin = structure<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(DEVICE_CALL(vkBeginCommandBuffer)(command, &begin), "begin");
    transition(command, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    auto attachment =
        structure<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
    attachment.imageView = view_;
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    auto rendering = structure<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
    rendering.renderArea = {{0, 0}, {kExtent, kExtent}};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &attachment;
    DEVICE_CALL(vkCmdBeginRendering)(command, &rendering);
    DEVICE_CALL(vkCmdBindPipeline)(command, VK_PIPELINE_BIND_POINT_GRAPHICS, store_pipeline_);
    DEVICE_CALL(vkCmdBindDescriptorSets)(
        command, VK_PIPELINE_BIND_POINT_GRAPHICS, copy_layout_, 0, 1, &set, 0, nullptr);
    DEVICE_CALL(vkCmdDraw)(command, 3, 1, 0, 0);
    /* By region: each fragment reads the word its own position stored. */
    if (addresses)
        address_barrier(command, target, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT);
    else
        memory_barrier(command, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT);
    DEVICE_CALL(vkCmdBindPipeline)(command, VK_PIPELINE_BIND_POINT_GRAPHICS, show_pipeline_);
    DEVICE_CALL(vkCmdDraw)(command, 3, 1, 0, 0);
    DEVICE_CALL(vkCmdEndRendering)(command);
    read_back(command, readback);

    Result result;
    result.record = DEVICE_CALL(vkEndCommandBuffer)(command);
    result.cost = counting.cost();
    if (result.record == VK_SUCCESS) {
        submit(command);
        const auto* shown = static_cast<const uint8_t*>(readback.mapped);
        result.pixels.assign(shown, shown + size_t(kExtent) * kExtent * 4);
    }
    DEVICE_CALL(vkDestroyCommandPool)(device_, pool, nullptr);
    DEVICE_CALL(vkDestroyDescriptorPool)(device_, descriptors, nullptr);
    drop(source);
    drop(target);
    drop(readback);
    return result;
}

Fixture::Result Fixture::render_shapes(const Shapes& scene, bool reference) {
    constexpr std::array<VkIndexType, 3> types{
        VK_INDEX_TYPE_UINT8_KHR, VK_INDEX_TYPE_UINT16, VK_INDEX_TYPE_UINT32};
    constexpr std::array<uint32_t, 3> widths{1, 2, 4};
    struct Laid {
        uint32_t first_vertex = 0;
        uint32_t first_index = 0;
        uint32_t count = 0;
        Buffer own;
    };
    std::vector<Vertex> vertices;
    std::array<std::vector<uint8_t>, 3> regions;
    std::vector<Laid> laid(scene.shapes.size());
    for (size_t i = 0; i < scene.shapes.size(); ++i) {
        const Shape& shape = scene.shapes[i];
        Laid& draw = laid[i];
        const auto corners = corners_of(uint32_t(i), shape.topology);
        draw.first_vertex = uint32_t(vertices.size());
        if (reference) {
            auto triangles = triangles_of(shape, scene.last_provoking);
            /* The line pipeline takes each triangle's last vertex. */
            if (scene.polygon == VK_POLYGON_MODE_LINE)
                for (size_t t = 0; t + 3 <= triangles.size(); t += 3)
                    std::rotate(triangles.begin() + long(t), triangles.begin() + long(t + 1),
                        triangles.begin() + long(t + 3));
            for (uint32_t corner : triangles)
                vertices.push_back(corners[corner]);
            draw.count = uint32_t(vertices.size()) - draw.first_vertex;
            continue;
        }
        const auto walk = walk_of(shape);
        draw.count = uint32_t(walk.size());
        if (shape.indices == Indices::none) {
            for (uint32_t corner : walk)
                vertices.push_back(corners[corner]);
            continue;
        }
        vertices.insert(vertices.end(), corners.begin(), corners.end());
        const size_t type = size_t(shape.indices) - 1;
        const uint32_t width = widths[type];
        std::vector<uint8_t> bytes(walk.size() * width);
        for (size_t j = 0; j < walk.size(); ++j)
            std::memcpy(bytes.data() + j * width, &walk[j], width);
        if (shape.held < 0) {
            draw.first_index = uint32_t(regions[type].size() / width);
            regions[type].insert(regions[type].end(), bytes.begin(), bytes.end());
        } else if (shape.held > 0) {
            draw.own =
                make_buffer(size_t(shape.held) * width, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, false);
            std::memcpy(draw.own.mapped, bytes.data(), size_t(shape.held) * width);
        }
    }
    std::array<VkDeviceSize, 3> offsets{};
    std::vector<uint8_t> index_bytes;
    for (size_t type = 0; type < regions.size(); ++type) {
        offsets[type] = index_bytes.size();
        index_bytes.insert(index_bytes.end(), regions[type].begin(), regions[type].end());
        index_bytes.resize((index_bytes.size() + 3) & ~size_t(3));
    }

    Buffer vertex_buffer =
        make_buffer(vertices.size() * sizeof(Vertex), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, false);
    std::memcpy(vertex_buffer.mapped, vertices.data(), vertices.size() * sizeof(Vertex));
    Buffer indices = make_buffer(index_bytes.size(),
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, scene.upload);
    Buffer staging;
    if (scene.upload)
        staging = make_buffer(index_bytes.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false);
    if (!index_bytes.empty())
        std::memcpy(
            scene.upload ? staging.mapped : indices.mapped, index_bytes.data(), index_bytes.size());
    constexpr VkDeviceSize kRecord = 32;
    Buffer records =
        make_buffer(scene.shapes.size() * kRecord, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, false);
    Buffer readback = make_buffer(kExtent * kExtent * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);

    Buffer counter = make_buffer(sizeof(uint32_t),
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, false);
    Buffer predicates =
        make_buffer(2 * sizeof(uint32_t), VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT, false);
    const std::array<uint32_t, 2> values{0, 1};
    std::memcpy(predicates.mapped, values.data(), sizeof(values));
    VkQueryPool queries = VK_NULL_HANDLE;
    if (scene.statistics) {
        auto info = structure<VkQueryPoolCreateInfo>(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
        info.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
        info.queryCount = 1;
        info.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT;
        check(DEVICE_CALL(vkCreateQueryPool)(device_, &info, nullptr, &queries), "query pool");
    }

    VkCommandPool pool = make_pool();
    auto allocate =
        structure<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    allocate.commandPool = pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer command = VK_NULL_HANDLE;
    check(DEVICE_CALL(vkAllocateCommandBuffers)(device_, &allocate, &command), "command buffer");

    const Counting counting;
    auto begin = structure<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(DEVICE_CALL(vkBeginCommandBuffer)(command, &begin), "begin");
    if (queries)
        DEVICE_CALL(vkCmdResetQueryPool)(command, queries, 0, 1);
    transition(command, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (scene.upload && !index_bytes.empty()) {
        const VkBufferCopy region{0, 0, index_bytes.size()};
        DEVICE_CALL(vkCmdCopyBuffer)(command, staging.buffer, indices.buffer, 1, &region);
        memory_barrier(command, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT, VK_ACCESS_2_INDEX_READ_BIT);
    }
    auto attachment =
        structure<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
    const bool layered = scene.layered && !reference;
    const bool viewed = scene.multiview && !reference;
    attachment.imageView = layered ? layers_view_ : view_;
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.clearValue.color = {{0.1f, 0.2f, 0.3f, 1.0f}};
    auto rendering = structure<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
    rendering.renderArea = {{0, 0}, {kExtent, kExtent}};
    rendering.layerCount = layered ? 2 : 1;
    rendering.viewMask = viewed ? 1 : 0;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &attachment;
    DEVICE_CALL(vkCmdBeginRendering)(command, &rendering);
    DEVICE_CALL(vkCmdBindPipeline)(command, VK_PIPELINE_BIND_POINT_GRAPHICS,
        scene.counted && !reference                  ? counted_pipeline_
            : scene.polygon == VK_POLYGON_MODE_LINE  ? lines_pipeline_
            : scene.polygon == VK_POLYGON_MODE_POINT ? points_pipeline_
            : reference                              ? first_pipeline_
            : viewed                                 ? view_pipeline_
            : scene.geometry                         ? geometry_pipeline_
            : scene.last_provoking                   ? last_pipeline_
                                                     : first_pipeline_);
    const VkDeviceSize zero = 0;
    DEVICE_CALL(vkCmdBindVertexBuffers)(command, 0, 1, &vertex_buffer.buffer, &zero);
    auto counter_info =
        structure<VkBufferDeviceAddressInfo>(VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO);
    counter_info.buffer = counter.buffer;
    const VkDeviceAddress counter_address =
        DEVICE_CALL(vkGetBufferDeviceAddress)(device_, &counter_info);
    if (scene.counted && !reference)
        DEVICE_CALL(vkCmdPushConstants)(command, counted_layout_, VK_SHADER_STAGE_VERTEX_BIT, 0,
            sizeof(counter_address), &counter_address);
    const auto set_topology =
        device_function<PFN_vkCmdSetPrimitiveTopology>("vkCmdSetPrimitiveTopology");
    const auto set_restart =
        device_function<PFN_vkCmdSetPrimitiveRestartEnable>("vkCmdSetPrimitiveRestartEnable");
    if (queries)
        DEVICE_CALL(vkCmdBeginQuery)(command, queries, 0, 0);
    if (reference) {
        set_topology(command, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
        set_restart(command, VK_FALSE);
        for (size_t i = 0; i < laid.size(); ++i)
            if (laid[i].count && scene.shapes[i].predicate != 0)
                DEVICE_CALL(vkCmdDraw)(command, laid[i].count, 1, laid[i].first_vertex, 0);
    }
    size_t type_bound = 0;
    for (size_t i = 0; !reference && i < scene.shapes.size();) {
        const Shape& shape = scene.shapes[i];
        const Laid& draw = laid[i];
        const bool indexed = shape.indices != Indices::none;
        const size_t type = indexed ? size_t(shape.indices) - 1 : 0;
        set_topology(command, shape.topology);
        set_restart(command, shape.restart);
        if (shape.predicate >= 0) {
            auto condition = structure<VkConditionalRenderingBeginInfoEXT>(
                VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT);
            condition.buffer = predicates.buffer;
            condition.offset = VkDeviceSize(shape.predicate) * sizeof(uint32_t);
            DEVICE_CALL(vkCmdBeginConditionalRenderingEXT)(command, &condition);
        }
        if (indexed && shape.held >= 0) {
            DEVICE_CALL(vkCmdBindIndexBuffer)(command, draw.own.buffer, 0, types[type]);
            type_bound = 0;
        } else if (indexed && type_bound != type + 1) {
            DEVICE_CALL(vkCmdBindIndexBuffer)(command, indices.buffer, offsets[type], types[type]);
            type_bound = type + 1;
        }
        size_t next = i + 1;
        const auto alike = [&](const Shape& other) {
            return other.topology == shape.topology && other.indices == shape.indices &&
                other.restart == shape.restart && !other.indirect && other.held < 0 &&
                other.predicate == shape.predicate;
        };
        if (scene.multi && !shape.indirect && shape.held < 0)
            while (next < scene.shapes.size() && alike(scene.shapes[next]))
                ++next;
        const int32_t base = int32_t(draw.first_vertex);
        if (shape.indirect && indexed) {
            const VkDrawIndexedIndirectCommand record{draw.count, 1, draw.first_index, base, 0};
            std::memcpy(
                static_cast<uint8_t*>(records.mapped) + i * kRecord, &record, sizeof(record));
            DEVICE_CALL(vkCmdDrawIndexedIndirect)(command, records.buffer, i * kRecord, 1, kRecord);
        } else if (shape.indirect) {
            const VkDrawIndirectCommand record{draw.count, 1, draw.first_vertex, 0};
            std::memcpy(
                static_cast<uint8_t*>(records.mapped) + i * kRecord, &record, sizeof(record));
            DEVICE_CALL(vkCmdDrawIndirect)(command, records.buffer, i * kRecord, 1, kRecord);
        } else if (scene.multi && indexed) {
            std::vector<VkMultiDrawIndexedInfoEXT> infos;
            for (size_t j = i; j < next; ++j)
                infos.push_back(
                    {laid[j].first_index, laid[j].count, int32_t(laid[j].first_vertex)});
            DEVICE_CALL(vkCmdDrawMultiIndexedEXT)(command, uint32_t(infos.size()), infos.data(), 1,
                0, sizeof(VkMultiDrawIndexedInfoEXT), nullptr);
        } else if (scene.multi) {
            std::vector<VkMultiDrawInfoEXT> infos;
            for (size_t j = i; j < next; ++j)
                infos.push_back({laid[j].first_vertex, laid[j].count});
            DEVICE_CALL(vkCmdDrawMultiEXT)(
                command, uint32_t(infos.size()), infos.data(), 1, 0, sizeof(VkMultiDrawInfoEXT));
        } else if (indexed) {
            DEVICE_CALL(vkCmdDrawIndexed)(command, draw.count, 1, draw.first_index, base, 0);
        } else {
            DEVICE_CALL(vkCmdDraw)(command, draw.count, 1, draw.first_vertex, 0);
        }
        if (shape.predicate >= 0)
            DEVICE_CALL(vkCmdEndConditionalRenderingEXT)(command);
        i = next;
    }
    if (queries)
        DEVICE_CALL(vkCmdEndQuery)(command, queries, 0);
    DEVICE_CALL(vkCmdEndRendering)(command);
    read_back(command, readback);

    Result result;
    result.record = DEVICE_CALL(vkEndCommandBuffer)(command);
    result.cost = counting.cost();
    if (result.record == VK_SUCCESS) {
        submit(command);
        const auto* shown = static_cast<const uint8_t*>(readback.mapped);
        result.pixels.assign(shown, shown + size_t(kExtent) * kExtent * 4);
        if (queries)
            check(DEVICE_CALL(vkGetQueryPoolResults)(device_, queries, 0, 1, sizeof(result.samples),
                      &result.samples, sizeof(result.samples),
                      VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT),
                "query result");
    }
    DEVICE_CALL(vkDestroyCommandPool)(device_, pool, nullptr);
    if (queries)
        DEVICE_CALL(vkDestroyQueryPool)(device_, queries, nullptr);
    drop(counter);
    drop(predicates);
    drop(vertex_buffer);
    drop(indices);
    drop(staging);
    drop(records);
    drop(readback);
    for (Laid& draw : laid)
        drop(draw.own);
    return result;
}

std::pair<std::vector<uint8_t>, std::vector<uint8_t>> Fixture::render_twice(
    const Scene& first, const Scene& second, bool restart) {
    Recorded data = prepare(first, restart);
    VkCommandPool pool = make_pool();
    auto allocate =
        structure<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    allocate.commandPool = pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer command = VK_NULL_HANDLE;
    check(DEVICE_CALL(vkAllocateCommandBuffers)(device_, &allocate, &command), "command buffer");
    check(record(first, restart, command, data, 0), "record for replay");
    submit(command);
    auto before = pixels_of(data);
    /* The same commands, over other vertex and index data of the same size:
     * the driver records them again and must read what is there now. */
    fill(second, restart, data);
    submit(command);
    auto after = pixels_of(data);
    DEVICE_CALL(vkDestroyCommandPool)(device_, pool, nullptr);
    release(data);
    return {std::move(before), std::move(after)};
}

/* ---- scenes ------------------------------------------------------------ */

/* A pass of `count` draws, each painting two cells from `first` on. */
Pass pass_of(
    uint32_t count, uint32_t first, bool clear = false, uint32_t step = 2, uint32_t repeats = 0) {
    Pass pass;
    pass.clear = clear;
    for (uint32_t i = 0; i < count; ++i) {
        Draw draw;
        draw.first_cell = (first + i * step) % kCells;
        draw.second_cell = (first + i * step + 1) % kCells;
        draw.repeats = repeats;
        pass.draws.push_back(draw);
    }
    return pass;
}

Scene single_pass(uint32_t draws, bool clear) {
    Scene scene;
    if (!clear) {
        Pass background;
        background.clear = true;
        scene.passes.push_back(background);
    }
    scene.passes.push_back(pass_of(draws, 0, clear));
    return scene;
}

Scene zero_one_many() {
    Scene scene;
    Pass nothing;
    nothing.clear = true;
    scene.passes.push_back(nothing);
    scene.passes.push_back(pass_of(1, 0));
    Pass odd = pass_of(3, 10);
    odd.draws[0].empty = true;
    odd.draws[1].only_restarts = true;
    scene.passes.push_back(odd);
    scene.passes.push_back(pass_of(40, 100));
    return scene;
}

/* Each pass rewrites the index buffer just before it draws from it, with
 * triangles that differ from the pass before. */
Scene uploads(VkAccessFlags2 access) {
    Scene scene;
    scene.upload = true;
    scene.upload_access = access;
    Pass first = pass_of(5, 0, true);
    scene.passes.push_back(first);
    for (uint32_t p = 1; p < 6; ++p)
        scene.passes.push_back(pass_of(5 + p, p * 40));
    return scene;
}

Scene several_passes() {
    Scene scene;
    scene.passes.push_back(pass_of(30, 0, true));
    for (uint32_t p = 1; p < 20; ++p)
        scene.passes.push_back(pass_of(30, p * 50));
    return scene;
}

/* Long passes, each after a transfer that rewrites what it draws from: more
 * of them than the driver splits a command buffer for. Every other pass draws
 * half its triangles, in indices of the same length, so that one drawn from
 * what the pass before left there shows. */
Scene written_passes(uint32_t passes, uint32_t draws) {
    Scene scene;
    scene.upload = true;
    scene.passes.push_back(pass_of(draws, 0, true));
    for (uint32_t p = 1; p < passes; ++p) {
        Pass pass = pass_of(draws, p * 100);
        for (Draw& draw : pass.draws)
            draw.half = p % 2 != 0;
        scene.passes.push_back(std::move(pass));
    }
    return scene;
}

/* A long pass with, after its first draws, indirect ones between the direct:
 * each of those unrolls in order, in compute that keeps the draw after it from
 * running ahead of the command buffer. */
Scene compute_between(uint32_t first, uint32_t pairs) {
    Scene scene = single_pass(first + 2 * pairs, true);
    for (uint32_t pair = 0; pair < pairs; ++pair)
        scene.passes[0].draws[first + 2 * pair].indirect = true;
    return scene;
}

/* Draws of thousands of triangles, more than the heap holds together. */
Scene heap_overflow() {
    Scene scene;
    scene.passes.push_back(pass_of(48, 0, true, 2, 1500));
    scene.passes.push_back(pass_of(48, 200, false, 2, 1500));
    return scene;
}

/* `count` shapes that take turns among `kinds`. */
Shapes shapes_of(const std::vector<Shape>& kinds, uint32_t count, bool last = false) {
    Shapes scene;
    scene.last_provoking = last;
    for (uint32_t i = 0; i < count; ++i)
        scene.shapes.push_back(kinds[i % kinds.size()]);
    return scene;
}

Shape fan(Indices indices, uint32_t repeats = 0) {
    return {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN, indices, false, false, repeats};
}
Shape strip(Indices indices) {
    return {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, indices};
}
Shape list(Indices indices, bool restart = false) {
    return {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, indices, restart};
}
Shape adjacency(Indices indices) {
    return {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY, indices};
}
Shape with_restart(Shape shape) {
    shape.restart = true;
    return shape;
}
Shape from_buffer(Shape shape) {
    shape.indirect = true;
    return shape;
}
Shape holding(Shape shape, int held) {
    shape.held = held;
    return shape;
}
Shape longer(Shape shape, uint32_t repeats) {
    shape.repeats = repeats;
    return shape;
}
Shape under(Shape shape, int predicate) {
    shape.predicate = predicate;
    return shape;
}

/* ---- checks ------------------------------------------------------------ */

int failures = 0;

void expect(bool condition, const std::string& what) {
    if (!condition) {
        std::printf("FAIL %s\n", what.c_str());
        std::fflush(stdout);
        ++failures;
    }
}

uint64_t hash_of(const std::vector<uint8_t>& pixels) {
    uint64_t hash = 0xcbf29ce484222325ull;
    for (uint8_t byte : pixels)
        hash = (hash ^ byte) * 0x100000001b3ull;
    return hash;
}

void report(const std::string& name, const Fixture::Result& result) {
    std::printf("restart unroll: %s: %u command buffers, %u render and %u compute encoders, "
                "%.2f MiB of command storage, image %016llx\n",
        name.c_str(), result.cost.command_buffers, result.cost.render_encoders,
        result.cost.compute_encoders, double(result.cost.allocator_bytes) / double(1 << 20),
        static_cast<unsigned long long>(hash_of(result.pixels)));
    std::fflush(stdout);
}

size_t differing(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    size_t count = 0;
    for (size_t i = 0; i + 3 < a.size(); i += 4)
        count += std::memcmp(&a[i], &b[i], 4) != 0;
    return count;
}

/* The scene with restart gives the image of its triangles without. */
Fixture::Result compare(Fixture& fixture, const std::string& name, const Scene& scene) {
    const auto reference = fixture.render(scene, false);
    require(reference.record == VK_SUCCESS, name + ": the reference was not recorded");
    auto result = fixture.render(scene, true);
    require(result.record == VK_SUCCESS, name + ": the recording failed");
    report(name, result);
    expect(result.pixels == reference.pixels,
        name + ": " + std::to_string(differing(result.pixels, reference.pixels)) +
            " pixels differ from the same triangles without restart");
    bool drew = false;
    for (size_t i = 4; i + 3 < reference.pixels.size() && !drew; i += 4)
        drew = std::memcmp(reference.pixels.data(), &reference.pixels[i], 4) != 0;
    expect(drew, name + ": the reference drew nothing");
    if (scene.occlusion_query) {
        expect(result.samples == reference.samples && reference.samples != 0,
            name + ": the occlusion query counted " + std::to_string(result.samples) +
                " samples, without restart " + std::to_string(reference.samples));
    }
    return result;
}

/* The shapes give the image of the triangles they assemble. */
Fixture::Result compare_shapes(Fixture& fixture, const std::string& name, const Shapes& scene) {
    const auto reference = fixture.render_shapes(scene, true);
    require(reference.record == VK_SUCCESS, name + ": the reference was not recorded");
    auto result = fixture.render_shapes(scene, false);
    require(result.record == VK_SUCCESS, name + ": the recording failed");
    report(name, result);
    expect(result.pixels == reference.pixels,
        name + ": " + std::to_string(differing(result.pixels, reference.pixels)) +
            " pixels differ from the triangles drawn as a list");
    bool drew = false;
    for (size_t i = 4; i + 3 < reference.pixels.size() && !drew; i += 4)
        drew = std::memcmp(reference.pixels.data(), &reference.pixels[i], 4) != 0;
    expect(drew, name + ": the reference drew nothing");
    return result;
}

void bounded(const std::string& name, const Fixture::Result& result, uint32_t buffers,
    uint32_t renders, uint32_t computes) {
    expect(result.cost.command_buffers <= buffers && result.cost.render_encoders <= renders &&
            result.cost.compute_encoders <= computes,
        name + ": over " + std::to_string(buffers) + " command buffers, " +
            std::to_string(renders) + " render or " + std::to_string(computes) +
            " compute encoders");
}

} // namespace

int main(int argc, char** argv) {
    /* With an argument, only the scenarios whose name contains it run. */
    const auto selected = [&](std::string_view name) {
        return argc < 2 || name.find(argv[1]) != std::string_view::npos;
    };
    setenv("MESA_KK_HEAP_SIZE_MIB", kHeapMiB, 1);
    count_metal();
    Fixture fixture;

    /* Five hundred draws in one pass: the pass takes a few encoders, not one
     * of each per draw. A pass that loads starts its encoder at its first
     * draw, after the compute of that draw; one that clears has it already. */
    if (selected("load-pass")) {
        const auto result = compare(fixture, "load-pass", single_pass(500, false));
        bounded("load-pass", result, 2, 2, 2);
    }
    if (selected("clear-pass")) {
        const auto result = compare(fixture, "clear-pass", single_pass(500, true));
        bounded("clear-pass", result, 2, 1, 2);
    }
    if (selected("uint32")) {
        Scene scene = single_pass(500, false);
        scene.uint32_indices = true;
        const auto result = compare(fixture, "uint32", scene);
        bounded("uint32", result, 2, 2, 2);
    }
    if (selected("zero-one-many")) {
        const auto result = compare(fixture, "zero-one-many", zero_one_many());
        bounded("zero-one-many", result, 2, 4, 2);
    }
    /* A multi-draw unrolls all its draws by one dispatch. */
    if (selected("multi-draw")) {
        Scene scene = single_pass(200, true);
        scene.passes[0].draws[3].empty = true;
        scene.passes[0].draws[5].only_restarts = true;
        scene.multi = true;
        const auto result = compare(fixture, "multi-draw", scene);
        bounded("multi-draw", result, 2, 1, 2);
    }
    /* An unroll that stays in order starts a segment of the geometry heap, over
     * what the ones ahead of the pass left there: none may follow it that
     * way. */
    if (selected("mixed-indirect")) {
        Scene scene = single_pass(12, true);
        scene.passes[0].draws[1].indirect = true;
        scene.passes[0].draws[1].repeats = 200;
        /* One triangle a block: what it would leave over the others differs. */
        scene.passes[0].draws[1].half = true;
        compare(fixture, "mixed-indirect", scene);
    }
    /* Passes with nothing written between them share the one group. */
    if (selected("several-passes")) {
        const auto result = compare(fixture, "several-passes", several_passes());
        bounded("several-passes", result, 2, 20, 2);
    }
    /* A short pass after a write costs no split. */
    for (const auto& [name, access] : {std::pair{"upload-index-read", VK_ACCESS_2_INDEX_READ_BIT},
             std::pair{"upload-memory-read", VK_ACCESS_2_MEMORY_READ_BIT}}) {
        if (!selected(name))
            continue;
        const auto result = compare(fixture, name, uploads(access));
        expect(result.cost.command_buffers == 1,
            std::string(name) + ": a short pass split its command buffer");
    }
    /* A long one splits once, and no recording splits without bound: three
     * passes split three times, twelve only eight. */
    if (selected("upload-long")) {
        const auto result = compare(fixture, "upload-long", written_passes(3, 200));
        bounded("upload-long", result, 7, 3 * 27, 3 * 27);
        expect(result.cost.command_buffers == 7, "upload-long: a long pass did not split");
    }
    if (selected("split-bound")) {
        const auto result = compare(fixture, "split-bound", written_passes(12, 40));
        expect(result.cost.command_buffers == 17,
            "split-bound: a recording did not stop splitting at its limit");
    }
    /* A split is repaid by the draws before it: a pass that has to split
     * again records as many once more first. */
    if (selected("compute-between")) {
        const auto result = compare(fixture, "compute-between", compute_between(30, 12));
        bounded("compute-between", result, 4, 45, 45);
    }
    /* What a shader of an earlier pass wrote is read, not what was there
     * before it ran. */
    if (selected("shader-write")) {
        Scene scene = single_pass(200, true);
        scene.shader_write = true;
        compare(fixture, "shader-write", scene);
    }
    /* So is it behind a barrier of the buffer's addresses. */
    if (selected("range-barrier")) {
        Scene scene = single_pass(200, true);
        scene.shader_write = true;
        scene.range_barrier = true;
        compare(fixture, "range-barrier", scene);
    }
    /* Inside a render pass, a barrier lets a draw read what an earlier one's
     * fragments stored: Metal orders none of it in one encoder, so the pass
     * takes a second, for a barrier of addresses as for one of all memory. */
    for (const auto& [name, addresses] :
        {std::pair{"in-pass-memory", false}, std::pair{"in-pass-addresses", true}}) {
        if (!selected(name))
            continue;
        std::vector<uint32_t> words(size_t(kExtent) * kExtent);
        std::vector<uint8_t> stored(words.size() * 4);
        for (uint32_t i = 0; i < words.size(); ++i)
            words[i] = i * 2654435761u | 0xff000000u;
        std::memcpy(stored.data(), words.data(), stored.size());
        const auto result = fixture.render_stored(words, addresses);
        require(result.record == VK_SUCCESS, std::string(name) + ": the recording failed");
        report(name, result);
        expect(result.pixels == stored,
            std::string(name) + ": " + std::to_string(differing(result.pixels, stored)) +
                " pixels show a word read before it was stored");
        expect(result.cost.render_encoders == 2,
            std::string(name) + ": the pass did not split at the barrier");
    }
    /* The unrolls ahead of a pass share the heap while they fit it: it does
     * not grow to hold a whole pass. */
    if (selected("heap-overflow")) {
        const auto result = compare(fixture, "heap-overflow", heap_overflow());
        expect(result.cost.largest_heap <= (1ull << 20),
            "heap-overflow: a heap of " + std::to_string(result.cost.largest_heap) +
                " bytes was made for draws that fit the first");
    }
    if (selected("query")) {
        Scene scene = single_pass(200, true);
        scene.occlusion_query = true;
        const auto result = compare(fixture, "query", scene);
        bounded("query", result, 3, 26, 28);
    }
    /* Submitted again, over other data, the recording draws that: with the
     * unrolls ahead of the whole pass, and split after a write. */
    for (const bool upload : {false, true}) {
        const char* name = upload ? "replay-written" : "replay";
        if (!selected(name))
            continue;
        Scene first = single_pass(200, true);
        Scene second = single_pass(200, true);
        for (Draw& draw : second.passes[0].draws) {
            draw.first_cell = (draw.first_cell + 512) % kCells;
            draw.second_cell = (draw.second_cell + 512) % kCells;
            draw.half = true;
        }
        first.upload = second.upload = upload;
        const auto expected_first = fixture.render(first, false).pixels;
        const auto expected_second = fixture.render(second, false).pixels;
        const auto [before, after] = fixture.render_twice(first, second, true);
        expect(before == expected_first,
            std::string(name) + ": the first submission's image is wrong");
        expect(after == expected_second,
            std::string(name) + ": the second submission's image is wrong");
        expect(expected_first != expected_second, std::string(name) + ": the scenes draw alike");
    }
    if (selected("refusal")) {
        const Scene scene = single_pass(200, true);
        Scene written = scene;
        written.upload = true;
        const auto reference = fixture.render(scene, false);
        /* Each refusal fails the recording, which is never submitted: the
         * command buffer a pass is split into (the second of the recording,
         * after its first), the render encoder that resumes the pass there,
         * and, at the recording's end, the command buffer and the compute
         * encoder of the pass's unrolls. */
        buffers_before_refusal = 1;
        const auto no_split = fixture.render(written, true);
        buffers_before_refusal = -1;
        expect(no_split.record != VK_SUCCESS, "refusal: a refused split went unseen");
        /* The pass resumes on the split's command buffer, the second the
         * recording begins. */
        begins_before_render_refusal = 2;
        const auto no_render = fixture.render(written, true);
        expect(begins_before_render_refusal.exchange(-1) == -1,
            "refusal: no render encoder followed the split");
        expect(no_render.record != VK_SUCCESS, "refusal: a refused render encoder went unseen");
        fixture.before_end = [] { buffers_before_refusal = 0; };
        const auto no_buffer = fixture.render(scene, true);
        buffers_before_refusal = -1;
        expect(no_buffer.record != VK_SUCCESS, "refusal: a refused command buffer went unseen");
        fixture.before_end = [] { refuse_compute = true; };
        const auto no_compute = fixture.render(scene, true);
        refuse_compute = false;
        expect(no_compute.record != VK_SUCCESS, "refusal: a refused compute encoder went unseen");
        const auto after = fixture.render(scene, true);
        require(after.record == VK_SUCCESS, "refusal: the next recording failed");
        report("after-refusal", after);
        expect(after.pixels == reference.pixels, "refusal: the next recording drew wrong");
    }

    /* Draws the driver rewrites without restart, or with restart beside them,
     * in one pass: no encoder per draw. */
    using I = Indices;
    const std::vector<Shape> fans{fan(I::none), fan(I::u8), fan(I::u16), fan(I::u32)};
    const std::vector<Shape> provoked{list(I::none), list(I::u8), list(I::u16), list(I::u32),
        strip(I::none), strip(I::u8), strip(I::u16), strip(I::u32), fan(I::none), fan(I::u8),
        fan(I::u16), fan(I::u32)};
    /* Strips and short indices are promoted; the rest of these is not. */
    const std::vector<Shape> promoted{strip(I::u16), strip(I::u8), list(I::u8), strip(I::none),
        list(I::u16), strip(I::u32), list(I::none), list(I::u32)};
    const std::vector<Shape> adjacent{adjacency(I::none), adjacency(I::u16), adjacency(I::u32)};
    const std::vector<Shape> mixed{list(I::u16, true), fan(I::u16), strip(I::u16), fan(I::none),
        list(I::u32, true), strip(I::u8)};
    for (const auto& [name, scene] : {std::pair{"rewrite-fans", shapes_of(fans, 40)},
             std::pair{"rewrite-promoted", shapes_of(promoted, 48)},
             std::pair{"rewrite-last", shapes_of(provoked, 48, true)},
             std::pair{"rewrite-adjacency", shapes_of(adjacent, 30)},
             std::pair{"rewrite-adjacency-last", shapes_of(adjacent, 30, true)},
             std::pair{"rewrite-mixed", shapes_of(mixed, 60)},
             std::pair{"rewrite-mixed-last", shapes_of(mixed, 60, true)},
             /* The first fan finds no index buffer ever bound. The bytes bound
              * after it leave a restart index of 255, which the long fans'
              * vertex numbers pass. */
             std::pair{"no-index-restart",
                 shapes_of({with_restart(fan(I::none)), strip(I::u8),
                               longer(with_restart(fan(I::none)), 60), with_restart(strip(I::none)),
                               with_restart(list(I::none))},
                     30, true)}}) {
        if (!selected(name))
            continue;
        const auto result = compare_shapes(fixture, name, scene);
        bounded(name, result, 2, 1, 2);
    }
    if (selected("rewrite-multi")) {
        Shapes scene = shapes_of({fan(I::none)}, 20);
        for (const Shape& shape : {fan(I::u16), strip(I::u16)})
            scene.shapes.insert(scene.shapes.end(), 20, shape);
        scene.multi = true;
        const auto result = compare_shapes(fixture, "rewrite-multi", scene);
        bounded("rewrite-multi", result, 2, 1, 2);
    }
    /* A draw of which nothing is rewritten takes no compute: the one compute
     * encoder is the readback's. */
    if (selected("rewrite-plain")) {
        const auto result = compare_shapes(fixture, "rewrite-plain",
            shapes_of(
                {strip(I::none), list(I::none), list(I::u16), list(I::u32), strip(I::u32)}, 40));
        bounded("rewrite-plain", result, 1, 1, 1);
    }
    /* Indirect draws unroll in order between the others, of sizes the CPU
     * cannot bound. */
    if (selected("rewrite-indirect"))
        compare_shapes(fixture, "rewrite-indirect",
            shapes_of({fan(I::u16), from_buffer(fan(I::u16, 1500)), fan(I::none),
                          from_buffer(fan(I::none))},
                48));
    if (selected("no-index-restart-indirect")) {
        const auto result = compare_shapes(fixture, "no-index-restart-indirect",
            shapes_of({from_buffer(with_restart(fan(I::none)))}, 8));
        expect(result.cost.command_buffers == 1,
            "no-index-restart-indirect: an indirect draw's unroll ran ahead of the pass");
    }
    /* A short pass after a write of the indices keeps its compute in order; a
     * longer one splits once, after the 24 unrolls that repay it. */
    const std::vector<Shape> written{fan(I::u16), fan(I::u32), strip(I::u16), fan(I::u8)};
    for (const auto& [name, draws] :
        {std::pair{"rewrite-upload", 20u}, std::pair{"rewrite-upload-split", 40u}}) {
        if (!selected(name))
            continue;
        Shapes scene = shapes_of(written, draws);
        scene.upload = true;
        const auto result = compare_shapes(fixture, name, scene);
        const bool split = draws > 24;
        expect(result.cost.command_buffers == (split ? 3u : 1u) &&
                (!split || result.cost.render_encoders == 26),
            std::string(name) + ": " + std::to_string(result.cost.command_buffers) +
                " command buffers and " + std::to_string(result.cost.render_encoders) +
                " render encoders");
    }
    if (selected("rewrite-heap")) {
        const auto result =
            compare_shapes(fixture, "rewrite-heap", shapes_of({fan(I::u16, 1500)}, 96));
        expect(result.cost.largest_heap <= (1ull << 20),
            "rewrite-heap: a heap of " + std::to_string(result.cost.largest_heap) +
                " bytes was made for draws that fit the first");
        expect(result.cost.command_buffers > 1 && result.cost.render_encoders < 96,
            "rewrite-heap: the pass did not split when the heap filled");
    }
    /* What a predicate or a query computes, the unrolls must not run ahead
     * of. */
    if (selected("rewrite-predicate")) {
        const auto result = compare_shapes(fixture, "rewrite-predicate",
            shapes_of({under(fan(I::u16), 1), under(fan(I::u16), 0), under(fan(I::none), 1),
                          under(strip(I::u16), 0)},
                60));
        expect(result.cost.command_buffers == 1,
            "rewrite-predicate: a predicated draw's unroll ran ahead of the pass");
    }
    if (selected("rewrite-statistics")) {
        Shapes scene = shapes_of(fans, 60);
        scene.statistics = true;
        const auto reference = fixture.render_shapes(scene, true);
        const auto result = compare_shapes(fixture, "rewrite-statistics", scene);
        expect(result.samples == reference.samples && reference.samples == 60 * 4,
            "rewrite-statistics: " + std::to_string(result.samples) + " primitives, as a list " +
                std::to_string(reference.samples));
        expect(result.cost.command_buffers == 1,
            "rewrite-statistics: a counted draw's unroll ran ahead of the pass");
    }
    /* The geometry stage allocates from the heap after the promotion, so it
     * stays in order with it. */
    if (selected("rewrite-geometry")) {
        Shapes scene = shapes_of({longer(strip(I::u16), 100)}, 40);
        scene.geometry = true;
        const auto result = compare_shapes(fixture, "rewrite-geometry", scene);
        expect(
            result.cost.command_buffers == 1, "rewrite-geometry: an unroll ran ahead of the pass");
    }
    /* The line and point stages allocate from the heap too, the same way. */
    for (const auto& [name, polygon] : {std::pair{"rewrite-lines", VK_POLYGON_MODE_LINE},
             std::pair{"rewrite-points", VK_POLYGON_MODE_POINT}}) {
        if (!selected(name))
            continue;
        Shapes scene = shapes_of({longer(list(I::u8), 500)}, 40);
        scene.polygon = polygon;
        scene.last_provoking = polygon == VK_POLYGON_MODE_LINE;
        const auto result = compare_shapes(fixture, name, scene);
        expect(result.cost.command_buffers == 1,
            std::string(name) + ": an unroll ran ahead of the pass");
    }
    if (selected("rewrite-counted")) {
        Shapes scene = shapes_of({strip(I::u16), list(I::u8)}, 40);
        scene.counted = true;
        const auto result = compare_shapes(fixture, "rewrite-counted", scene);
        expect(
            result.cost.command_buffers == 1, "rewrite-counted: an unroll ran ahead of the pass");
    }
    /* In a multiview or layered pass every unroll stays in order. */
    for (const char* name : {"rewrite-multiview", "rewrite-layered"}) {
        if (!selected(name))
            continue;
        Shapes scene = shapes_of(fans, 40);
        scene.multiview = std::string_view(name) == "rewrite-multiview";
        scene.layered = !scene.multiview;
        const auto result = compare_shapes(fixture, name, scene);
        expect(result.cost.compute_encoders > 40,
            std::string(name) + ": an unroll ran ahead of the pass");
    }
    /* A robust device rewrites a draw that reads past its index buffer, or has
     * none. */
    if (selected("rewrite-robust")) {
        Fixture robust(true);
        const auto result = compare_shapes(robust, "rewrite-robust",
            shapes_of({holding(list(I::u16), 3), holding(list(I::u32), 3), holding(list(I::u16), 0),
                          fan(I::u16)},
                40));
        bounded("rewrite-robust", result, 2, 1, 2);
    }

    if (failures != 0) {
        std::printf("restart unroll: %d failures\n", failures);
        return 1;
    }
    std::printf("restart unroll: PASS\n");
    return 0;
}
