// SPDX-License-Identifier: GPL-2.0-or-later

// Ray queries of the host Vulkan driver in the shapes the grid test
// (kosmickrisp_ray_query_tests.mm) does not reach, through the Vulkan
// interface alone, with Metal's validation layer on:
//
//   null_and_mutable   a descriptor of a structure that names nothing, and a
//                      binding of type VK_DESCRIPTOR_TYPE_MUTABLE_EXT that
//                      holds a structure, a null one, and a buffer in turn;
//   update_after_bind  a structure written into a set after the command
//                      buffer that uses it is recorded, and again between two
//                      submissions of one command buffer;
//   copies             queries that a function takes and passes on, chosen at
//                      run time;
//   too_many_queries   a shader that holds more queries than the driver
//                      makes room for: its pipeline is refused every time,
//                      and a refusal leaves no memory behind;
//   graphics_stages    a vertex shader and a fragment shader that trace, the
//                      fragment shader also in invocations that discard and in
//                      the helper invocations of a quad.
//
// "on", which is also what no argument means, sets the switch that is off by
// default. "off" is a device without it: bindings that may hold a structure
// are made and written with a buffer and with nothing. A second argument
// names one case to run alone.
//
// The process exits with 77 when the GPU has no ray tracing hardware.

#include "kosmickrisp_ray_query_pipeline.hpp"

#import <Foundation/Foundation.h>

#include <malloc/malloc.h>

#include <cmath>
#include <span>

namespace {

using namespace uml::gpu::test::rt;

// ---- The scene --------------------------------------------------------------

// The quad of two triangles at x in 0..1, y in 0..1 and the unit box, which the
// instances of a top-level structure place.
struct Scene {
    Buffer vertices, indices, box;
    As quad_as, box_as;
};

struct Top {
    Buffer instance_buffer;
    As as;
};

constexpr VkBufferUsageFlags kInput =
    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;

Scene make_scene(Device& d) {
    const float square[4][4] = {{0, 0, 0, 0}, {1, 0, 0, 0}, {0, 1, 0, 0}, {1, 1, 0, 0}};
    const uint32_t indices[6] = {0, 1, 2, 2, 1, 3};
    const float box[6] = {0, 0, 0, 1, 1, 1};
    Scene scene;
    scene.vertices = make_host_buffer(d, square, sizeof square, kInput);
    scene.indices = make_host_buffer(d, indices, sizeof indices, kInput);
    scene.box = make_host_buffer(d, box, sizeof box, kInput);
    Geometry quad;
    quad.add(triangles(VK_FORMAT_R32G32B32_SFLOAT, scene.vertices.address, 16, 3,
                 VK_INDEX_TYPE_UINT32, scene.indices.address),
        range(2));
    Geometry boxes;
    boxes.add(aabbs(scene.box.address, 24), range(1));
    scene.quad_as = build_as(d, quad);
    scene.box_as = build_as(d, boxes);
    return scene;
}

void destroy_scene(Device& d, Scene& scene) {
    destroy_as(d, scene.quad_as);
    destroy_as(d, scene.box_as);
    destroy_buffer(d, scene.box);
    destroy_buffer(d, scene.indices);
    destroy_buffer(d, scene.vertices);
}

Top make_top(Device& d, std::span<const Instance> list) {
    Top top;
    top.instance_buffer = make_buffer(d, list.size() * sizeof(VkAccelerationStructureInstanceKHR),
        kInput, Placement::Host);
    write_instances(top.instance_buffer, list);
    top.as = build_as(d,
        tlas_geometry(top.instance_buffer.address, static_cast<uint32_t>(list.size()),
            VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR));
    return top;
}

void destroy_top(Device& d, Top& top) {
    destroy_as(d, top.as);
    destroy_buffer(d, top.instance_buffer);
}

// Four instances: the quad at x in 0..1, the quad at 2..3, the quad mirrored
// onto 4..5, and the box at x in 0..1, y in 2..3.
Top make_top_a(Device& d, const Scene& scene) {
    const Instance list[4] = {
        {translation(0), 10, 0x1, 0, 0, scene.quad_as.address},
        {translation(2), 11, 0x2, 0, 0, scene.quad_as.address},
        {{{{-1, 0, 0, 5}, {0, 1, 0, 0}, {0, 0, 1, 0}}}, 12, 0x1, 0, 0, scene.quad_as.address},
        {translation(0, 2), 13, 0x1, 0, 0, scene.box_as.address},
    };
    return make_top(d, list);
}

// One instance: the quad at x in 2..3, which only that one of the two shows.
Top make_top_b(Device& d, const Scene& scene) {
    const Instance list[1] = {{translation(2), 21, 0xff, 0, 0, scene.quad_as.address}};
    return make_top(d, list);
}

// The point of the grid of a column and of a row.
float point_x(uint32_t column) {
    return kMinX + (static_cast<float>(column) + 0.5f) * kStep;
}
float point_y(uint32_t row) {
    return kMinY + (static_cast<float>(row) + 0.5f) * kStep;
}

// Whether a ray along +z through (x, y) meets a triangle of the first
// scene's quads, and whether it meets its box.
bool meets_quad(float x, float y) {
    return y >= 0.0f && y <= 1.0f &&
        ((x >= 0.0f && x <= 1.0f) || (x >= 2.0f && x <= 3.0f) || (x >= 4.0f && x <= 5.0f));
}
bool meets_box(float x, float y) {
    return x >= 0.0f && x <= 1.0f && y >= 2.0f && y <= 3.0f;
}

size_t count_found(const std::vector<Hit>& hits) {
    return static_cast<size_t>(std::count_if(
        hits.begin(), hits.end(), [](const Hit& hit) { return hit.type != 0 || hit.candidates != 0; }));
}

bool same(const std::vector<Hit>& a, const std::vector<Hit>& b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(Hit)) == 0;
}

Push resolving() {
    Push push{};
    push.ray_flags = 0;
    push.cull_mask = 0xff;
    push.mode = kResolve;
    push.tmin = 0.0f;
    push.tmax = 100.0f;
    return push;
}

// ---- Command buffers that outlive a submission ---------------------------------

template <typename Record> VkCommandBuffer record_kept(Device& d, Record&& record) {
    auto allocate =
        structure<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    allocate.commandPool = d.pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer cmd{};
    check(d.AllocateCommandBuffers(d.device, &allocate, &cmd), "vkAllocateCommandBuffers");
    auto begin = structure<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    check(d.BeginCommandBuffer(cmd, &begin), "vkBeginCommandBuffer");
    record(cmd);
    check(d.EndCommandBuffer(cmd), "vkEndCommandBuffer");
    return cmd;
}

void submit_kept(Device& d, VkCommandBuffer cmd) {
    auto submit_info = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &cmd;
    check(d.QueueSubmit(d.queue, 1, &submit_info, VK_NULL_HANDLE), "vkQueueSubmit");
    check(d.QueueWaitIdle(d.queue), "vkQueueWaitIdle");
}

// ---- A structure that names nothing, and a binding of a mutable type ---------

void check_null_and_mutable(const Device& base) {
    Device d = base;
    DeviceExtras extras;
    extras.mutable_descriptors = true;
    extras.null_descriptors = true;
    open_device(d, true, true, extras);

    Scene scene = make_scene(d);
    Top top = make_top_a(d, scene);
    Buffer hits = make_buffer(
        d, kWidth * kHeight * sizeof(Hit), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);

    // What the scene gives through the ordinary binding of a structure.
    Pipeline plain = make_pipeline(d);
    bind_structure(d, plain, top.as.handle, hits);
    const auto reference = trace(d, plain, hits, resolving());
    require(count_found(reference) == 400, "the scene is found through an ordinary binding");

    // Nothing in the descriptor finds nothing, and does not hurt the device.
    bind_structure(d, plain, VK_NULL_HANDLE, hits);
    const auto empty = trace(d, plain, hits, resolving());
    require(count_found(empty) == 0, "a descriptor that names no structure finds nothing");
    bind_structure(d, plain, top.as.handle, hits);
    require(same(trace(d, plain, hits, resolving()), reference),
        "a structure written over one that names nothing is found");

    // The same through a binding that may hold a structure or a buffer.
    PipelineKind kind;
    kind.mutable_structure = true;
    Pipeline mutable_pipeline = make_pipeline(d, false, kind);
    bind_structure(d, mutable_pipeline, top.as.handle, hits);
    require(same(trace(d, mutable_pipeline, hits, resolving()), reference),
        "a mutable binding that holds a structure finds what the ordinary one does");
    bind_structure(d, mutable_pipeline, VK_NULL_HANDLE, hits);
    require(count_found(trace(d, mutable_pipeline, hits, resolving())) == 0,
        "a mutable binding that holds no structure finds nothing");

    // A buffer in the binding, then a structure over it.
    VkDescriptorBufferInfo buffer_info{hits.buffer, 0, VK_WHOLE_SIZE};
    auto write = structure<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
    write.dstSet = mutable_pipeline.set;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo = &buffer_info;
    d.UpdateDescriptorSets(d.device, 1, &write, 0, nullptr);
    bind_structure(d, mutable_pipeline, top.as.handle, hits);
    require(same(trace(d, mutable_pipeline, hits, resolving()), reference),
        "a structure written over a buffer in a mutable binding is found");

    // A structure that was found and then replaced by nothing is not still
    // found: the null descriptor is what the shader reads.
    bind_structure(d, mutable_pipeline, VK_NULL_HANDLE, hits);
    require(count_found(trace(d, mutable_pipeline, hits, resolving())) == 0,
        "a structure replaced by nothing in a mutable binding is not found");

    destroy_pipeline(d, mutable_pipeline);
    destroy_pipeline(d, plain);
    destroy_buffer(d, hits);
    destroy_top(d, top);
    destroy_scene(d, scene);
    check(d.DeviceWaitIdle(d.device), "vkDeviceWaitIdle");
    d.DestroyCommandPool(d.device, d.pool, nullptr);
    d.DestroyDevice(d.device, nullptr);
}

// ---- Descriptors written after they are bound ----------------------------------------

void check_update_after_bind(const Device& base) {
    Device d = base;
    DeviceExtras extras;
    extras.update_after_bind = true;
    open_device(d, true, true, extras);

    Scene scene = make_scene(d);
    Top first = make_top_a(d, scene);
    Top second = make_top_b(d, scene);
    Buffer hits = make_buffer(
        d, kWidth * kHeight * sizeof(Hit), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);

    Pipeline plain = make_pipeline(d);
    bind_structure(d, plain, first.as.handle, hits);
    const auto reference_first = trace(d, plain, hits, resolving());
    bind_structure(d, plain, second.as.handle, hits);
    const auto reference_second = trace(d, plain, hits, resolving());
    require(count_found(reference_first) == 400 && count_found(reference_second) == 100,
        "both structures are found through an ordinary binding");
    require(!same(reference_first, reference_second), "the two structures are told apart");

    PipelineKind kind;
    kind.update_after_bind = true;
    Pipeline late = make_pipeline(d, false, kind);

    // The structure is the first one when the buffer is recorded, and that
    // one is traced; then the second is written without recording again.
    bind_structure(d, late, first.as.handle, hits);
    const VkCommandBuffer kept = record_kept(
        d, [&](VkCommandBuffer cmd) { record_trace(d, cmd, late, resolving()); });
    std::memset(hits.mapped, 0xAA, hits.size);
    submit_kept(d, kept);
    require(same(read_hits(hits), reference_first),
        "the structure written before recording is the one traced");
    bind_structure(d, late, second.as.handle, hits);
    std::memset(hits.mapped, 0xAA, hits.size);
    submit_kept(d, kept);
    require(same(read_hits(hits), reference_second),
        "the structure written between two submissions is the one traced");
    bind_structure(d, late, first.as.handle, hits);
    std::memset(hits.mapped, 0xAA, hits.size);
    submit_kept(d, kept);
    require(same(read_hits(hits), reference_first),
        "the structure written back is the one traced");
    d.FreeCommandBuffers(d.device, d.pool, 1, &kept);

    // Written between recording and the first submission, over the one that
    // was there when recording.
    bind_structure(d, late, first.as.handle, hits);
    const VkCommandBuffer fresh = record_kept(
        d, [&](VkCommandBuffer cmd) { record_trace(d, cmd, late, resolving()); });
    bind_structure(d, late, second.as.handle, hits);
    std::memset(hits.mapped, 0xAA, hits.size);
    submit_kept(d, fresh);
    require(same(read_hits(hits), reference_second),
        "the structure written after recording is the one traced");
    d.FreeCommandBuffers(d.device, d.pool, 1, &fresh);

    destroy_pipeline(d, late);
    destroy_pipeline(d, plain);
    destroy_buffer(d, hits);
    destroy_top(d, second);
    destroy_top(d, first);
    destroy_scene(d, scene);
    check(d.DeviceWaitIdle(d.device), "vkDeviceWaitIdle");
    d.DestroyCommandPool(d.device, d.pool, nullptr);
    d.DestroyDevice(d.device, nullptr);
}

// ---- Queries that a function takes and passes on --------------------------------------

void check_copies(const Device& base) {
    Device d = base;
    open_device(d, true, true);

    Scene scene = make_scene(d);
    Top top = make_top_a(d, scene);
    Buffer hits = make_buffer(
        d, kWidth * kHeight * sizeof(Hit), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);
    PipelineKind kind;
    kind.code = ray_query::ray_query_copies_compute.data();
    kind.code_bytes = sizeof ray_query::ray_query_copies_compute;
    Pipeline pipeline = make_pipeline(d, false, kind);
    bind_structure(d, pipeline, top.as.handle, hits);

    for (const uint32_t flags : {0u, kNoOpaque}) {
        Push push = resolving();
        push.ray_flags = flags;
        const auto result = trace(d, pipeline, hits, push);
        for (uint32_t row = 0; row < kHeight; ++row) {
            for (uint32_t column = 0; column < kWidth; ++column) {
                const Hit& hit = result[row * kWidth + column];
                const float x = point_x(column);
                const float y = point_y(row);
                const bool quad = meets_quad(x, y);
                const bool box = meets_box(x, y);
                const bool even = column % 2 == 0;
                // Even columns pass the ray of the push constants, the others
                // a ray that stops short of the scene.
                const uint32_t type = even && quad ? 1u : 0u;
                const uint32_t proceeded = !even
                    ? 0u
                    : (box ? 1u : 0u) + ((flags & kNoOpaque) != 0 && quad ? 1u : 0u);
                const std::string where = " at column " + std::to_string(column) + ", row " +
                    std::to_string(row) + ", ray flags " + std::to_string(flags);
                require(hit.type == type, "type a copy of a query ends with" + where);
                require(hit.candidates == proceeded, "candidates a copy of a query yields" + where);
                // The third query skips triangles, so a box is all it meets,
                // and never takes it.
                require(hit.ray_flags == (box ? 1u : 0u),
                    "candidates of the query that skips triangles" + where);
                require(hit.other_type == 0u, "type the query that skips triangles ends with" + where);
            }
        }
    }

    destroy_pipeline(d, pipeline);
    destroy_buffer(d, hits);
    destroy_top(d, top);
    destroy_scene(d, scene);
    check(d.DeviceWaitIdle(d.device), "vkDeviceWaitIdle");
    d.DestroyCommandPool(d.device, d.pool, nullptr);
    d.DestroyDevice(d.device, nullptr);
}

// ---- More queries than the driver makes room for -------------------------------------------

size_t malloc_in_use() {
    malloc_statistics_t statistics{};
    malloc_zone_statistics(nullptr, &statistics);
    return statistics.size_in_use;
}

void check_too_many_queries(const Device& base) {
    Device d = base;
    open_device(d, true, true);

    PipelineKind kind;
    kind.code = ray_query::ray_query_many_compute.data();
    kind.code_bytes = sizeof ray_query::ray_query_many_compute;
    kind.may_fail = true;
    {
        Pipeline refused = make_pipeline(d, false, kind);
        require(refused.result != VK_SUCCESS, "a shader of 65 queries is refused");
        destroy_pipeline(d, refused);
    }
    // Each refusal frees what compiling the shader made.
    constexpr uint32_t kRefusals = 200;
    const size_t before = malloc_in_use();
    for (uint32_t i = 0; i < kRefusals; ++i) {
        Pipeline refused = make_pipeline(d, false, kind);
        require(refused.result != VK_SUCCESS, "a shader of 65 queries is refused again");
        destroy_pipeline(d, refused);
    }
    const size_t after = malloc_in_use();
    const long growth = static_cast<long>(after) - static_cast<long>(before);
    std::printf("  %u refusals grew the memory in use by %ld bytes\n", kRefusals, growth);
    require(growth < 1 << 20, "refusing a shader of 65 queries leaves memory behind");

    // The device still compiles and runs a shader of queries.
    Scene scene = make_scene(d);
    Top top = make_top_a(d, scene);
    Buffer hits = make_buffer(
        d, kWidth * kHeight * sizeof(Hit), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);
    Pipeline plain = make_pipeline(d);
    bind_structure(d, plain, top.as.handle, hits);
    require(count_found(trace(d, plain, hits, resolving())) == 400,
        "the device traces after it refused a shader");
    destroy_pipeline(d, plain);
    destroy_buffer(d, hits);
    destroy_top(d, top);
    destroy_scene(d, scene);
    check(d.DeviceWaitIdle(d.device), "vkDeviceWaitIdle");
    d.DestroyCommandPool(d.device, d.pool, nullptr);
    d.DestroyDevice(d.device, nullptr);
}

// ---- A vertex shader and a fragment shader that trace -------------------------------------

// The grid the stages trace is 8 by 8; a ray is shot from the centre of each
// cell, at the same place in both stages, so a cell's answer is that of the
// ray of the grid at x = (column + 0.5) / 4 - 0.2, y = (row + 0.5) / 4 - 0.23.
constexpr uint32_t kCells = 8;
constexpr uint32_t kFilled = 0xAAAAAAAAu;

float cell_x(uint32_t column) {
    return (static_cast<float>(column) + 0.5f) * 0.25f - 0.2f;
}
float cell_y(uint32_t row) {
    return (static_cast<float>(row) + 0.5f) * 0.25f - 0.23f;
}

float as_float(uint32_t bits) {
    float value;
    std::memcpy(&value, &bits, sizeof value);
    return value;
}

VkShaderModule make_module(Device& d, const uint32_t* code, size_t bytes) {
    auto info = structure<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    info.codeSize = bytes;
    info.pCode = code;
    VkShaderModule module{};
    check(d.CreateShaderModule(d.device, &info, nullptr, &module), "vkCreateShaderModule");
    return module;
}

void check_graphics_stages(const Device& base) {
    Device d = base;
    DeviceExtras extras;
    extras.graphics = true;
    open_device(d, true, true, extras);

    Scene scene = make_scene(d);
    Top top = make_top_a(d, scene);
    Buffer vertices = make_buffer(d, kCells * kCells * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        Placement::Host);
    Buffer fragments = make_buffer(d, kCells * kCells * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        Placement::Host);

    constexpr VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutBinding bindings[3]{};
    bindings[0] = {0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, both, nullptr};
    bindings[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
    bindings[2] = {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    auto set_info = structure<VkDescriptorSetLayoutCreateInfo>(
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    set_info.bindingCount = 3;
    set_info.pBindings = bindings;
    VkDescriptorSetLayout set_layout{};
    check(d.CreateDescriptorSetLayout(d.device, &set_info, nullptr, &set_layout),
        "vkCreateDescriptorSetLayout");
    auto layout_info =
        structure<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &set_layout;
    VkPipelineLayout layout{};
    check(d.CreatePipelineLayout(d.device, &layout_info, nullptr, &layout), "vkCreatePipelineLayout");

    VkShaderModule vertex = make_module(
        d, ray_query::ray_query_stage_vertex.data(), sizeof ray_query::ray_query_stage_vertex);
    VkShaderModule fragment = make_module(
        d, ray_query::ray_query_stage_fragment.data(), sizeof ray_query::ray_query_stage_fragment);
    auto stage = structure<VkPipelineShaderStageCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    VkPipelineShaderStageCreateInfo stages[2] = {stage, stage};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertex;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragment;
    stages[1].pName = "main";
    auto vertex_input = structure<VkPipelineVertexInputStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    auto assembly = structure<VkPipelineInputAssemblyStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    const VkViewport viewport{0.0f, 0.0f, static_cast<float>(kCells), static_cast<float>(kCells),
        0.0f, 1.0f};
    const VkRect2D scissor{{0, 0}, {kCells, kCells}};
    auto viewport_state = structure<VkPipelineViewportStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    viewport_state.viewportCount = 1;
    viewport_state.pViewports = &viewport;
    viewport_state.scissorCount = 1;
    viewport_state.pScissors = &scissor;
    auto raster = structure<VkPipelineRasterizationStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;
    auto multisample = structure<VkPipelineMultisampleStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    auto blend = structure<VkPipelineColorBlendStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    auto rendering = structure<VkPipelineRenderingCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
    auto pipeline_info = structure<VkGraphicsPipelineCreateInfo>(
        VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    pipeline_info.pNext = &rendering;
    pipeline_info.stageCount = 2;
    pipeline_info.pStages = stages;
    pipeline_info.pVertexInputState = &vertex_input;
    pipeline_info.pInputAssemblyState = &assembly;
    pipeline_info.pViewportState = &viewport_state;
    pipeline_info.pRasterizationState = &raster;
    pipeline_info.pMultisampleState = &multisample;
    pipeline_info.pColorBlendState = &blend;
    pipeline_info.layout = layout;
    VkPipeline pipeline{};
    check(d.CreateGraphicsPipelines(d.device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &pipeline),
        "vkCreateGraphicsPipelines");

    const VkDescriptorPoolSize sizes[2] = {
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}};
    auto pool_info =
        structure<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
    pool_info.maxSets = 1;
    pool_info.poolSizeCount = 2;
    pool_info.pPoolSizes = sizes;
    VkDescriptorPool pool{};
    check(d.CreateDescriptorPool(d.device, &pool_info, nullptr, &pool), "vkCreateDescriptorPool");
    auto allocate =
        structure<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    allocate.descriptorPool = pool;
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts = &set_layout;
    VkDescriptorSet set{};
    check(d.AllocateDescriptorSets(d.device, &allocate, &set), "vkAllocateDescriptorSets");

    auto as_write = structure<VkWriteDescriptorSetAccelerationStructureKHR>(
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR);
    as_write.accelerationStructureCount = 1;
    as_write.pAccelerationStructures = &top.as.handle;
    const VkDescriptorBufferInfo vertex_info{vertices.buffer, 0, VK_WHOLE_SIZE};
    const VkDescriptorBufferInfo fragment_info{fragments.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet writes[3]{};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].pNext = &as_write;
    writes[0].dstSet = set;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = set;
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[1].pBufferInfo = &vertex_info;
    writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[2].dstSet = set;
    writes[2].dstBinding = 2;
    writes[2].descriptorCount = 1;
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[2].pBufferInfo = &fragment_info;
    d.UpdateDescriptorSets(d.device, 3, writes, 0, nullptr);

    std::memset(vertices.mapped, 0xAA, vertices.size);
    std::memset(fragments.mapped, 0xAA, fragments.size);
    submit(d, [&](VkCommandBuffer cmd) {
        auto begin = structure<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
        begin.renderArea = {{0, 0}, {kCells, kCells}};
        begin.layerCount = 1;
        d.CmdBeginRendering(cmd, &begin);
        d.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        d.CmdBindDescriptorSets(
            cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
        d.CmdDraw(cmd, kCells * kCells, 1, 0, 0);
        d.CmdEndRendering(cmd);
    });

    struct Record {
        uint32_t type, t, third, fourth;
    };
    const auto* vertex_records = reinterpret_cast<const Record*>(vertices.mapped);
    const auto* fragment_records = reinterpret_cast<const Record*>(fragments.mapped);
    uint32_t found = 0;
    uint32_t kept = 0;
    for (uint32_t row = 0; row < kCells; ++row) {
        for (uint32_t column = 0; column < kCells; ++column) {
            const uint32_t cell = row * kCells + column;
            const bool quad = meets_quad(cell_x(column), cell_y(row));
            const uint32_t type = quad ? 1u : 0u;
            const std::string where =
                " at column " + std::to_string(column) + ", row " + std::to_string(row);
            const Record& v = vertex_records[cell];
            require(v.type == type, "type the vertex shader ends with" + where);
            require(std::fabs(as_float(v.t) - (quad ? 1.0f : -1.0f)) < 1e-3f,
                "distance the vertex shader reads" + where);
            require(v.third == cell && v.fourth == 1u, "what the vertex shader wrote" + where);
            found += quad ? 1u : 0u;

            const Record& f = fragment_records[cell];
            if (column % 2 == 1) {
                // The fragment shader traced and then discarded: nothing of it
                // is stored, and neither is anything of the helper invocations
                // that fill the quad of a point.
                require(f.type == kFilled && f.t == kFilled && f.third == kFilled &&
                        f.fourth == kFilled,
                    "a discarded fragment stored something" + where);
                continue;
            }
            require(f.type == type, "type the fragment shader ends with" + where);
            require(std::fabs(as_float(f.t) - (quad ? 1.0f : -1.0f)) < 1e-3f,
                "distance the fragment shader reads" + where);
            require(f.third == type, "type the fragment shader is passed" + where);
            require(std::fabs(as_float(f.fourth) - 2.0f) < 1e-3f,
                "derivative a fragment shader that traces takes" + where);
            kept += quad ? 1u : 0u;
        }
    }
    require(found == 16, "the vertex shader finds the quad in sixteen cells");
    require(kept == 8, "the fragment shader keeps the quad in eight cells");

    d.DestroyDescriptorPool(d.device, pool, nullptr);
    d.DestroyPipeline(d.device, pipeline, nullptr);
    d.DestroyShaderModule(d.device, fragment, nullptr);
    d.DestroyShaderModule(d.device, vertex, nullptr);
    d.DestroyPipelineLayout(d.device, layout, nullptr);
    d.DestroyDescriptorSetLayout(d.device, set_layout, nullptr);
    destroy_buffer(d, fragments);
    destroy_buffer(d, vertices);
    destroy_top(d, top);
    destroy_scene(d, scene);
    check(d.DeviceWaitIdle(d.device), "vkDeviceWaitIdle");
    d.DestroyCommandPool(d.device, d.pool, nullptr);
    d.DestroyDevice(d.device, nullptr);
}

// ---- Without the switch ------------------------------------------------------------------------

// A binding that may hold a structure is written with a buffer and with
// nothing where no ray tracing is advertised, and the writes need no memory
// the binding was not given.
void check_off_mutable(const Device& base) {
    Device d = base;
    DeviceExtras extras;
    extras.mutable_descriptors = true;
    extras.null_descriptors = true;
    open_device(d, false, false, extras);

    Pipeline pipeline;
    const VkDescriptorType types[2] = {
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR};
    const VkMutableDescriptorTypeListEXT lists[2] = {{2, types}, {0, nullptr}};
    auto mutable_info = structure<VkMutableDescriptorTypeCreateInfoEXT>(
        VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT);
    mutable_info.mutableDescriptorTypeListCount = 2;
    mutable_info.pMutableDescriptorTypeLists = lists;
    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0] = {0, VK_DESCRIPTOR_TYPE_MUTABLE_EXT, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    auto set_info = structure<VkDescriptorSetLayoutCreateInfo>(
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    set_info.pNext = &mutable_info;
    set_info.bindingCount = 2;
    set_info.pBindings = bindings;
    check(d.CreateDescriptorSetLayout(d.device, &set_info, nullptr, &pipeline.set_layout),
        "vkCreateDescriptorSetLayout");
    const VkDescriptorPoolSize sizes[2] = {
        {VK_DESCRIPTOR_TYPE_MUTABLE_EXT, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    auto pool_info =
        structure<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
    pool_info.pNext = &mutable_info;
    pool_info.maxSets = 1;
    pool_info.poolSizeCount = 2;
    pool_info.pPoolSizes = sizes;
    check(d.CreateDescriptorPool(d.device, &pool_info, nullptr, &pipeline.pool),
        "vkCreateDescriptorPool");
    auto allocate =
        structure<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    allocate.descriptorPool = pipeline.pool;
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts = &pipeline.set_layout;
    check(d.AllocateDescriptorSets(d.device, &allocate, &pipeline.set), "vkAllocateDescriptorSets");

    Buffer buffer = make_buffer(d, 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);
    const VkDescriptorBufferInfo real{buffer.buffer, 0, VK_WHOLE_SIZE};
    const VkDescriptorBufferInfo none{VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};
    for (const VkDescriptorBufferInfo* info : {&real, &none, &real}) {
        VkWriteDescriptorSet writes[2]{};
        for (uint32_t i = 0; i < 2; ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = pipeline.set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].pBufferInfo = info;
        }
        d.UpdateDescriptorSets(d.device, 2, writes, 0, nullptr);
    }
    auto copy = structure<VkCopyDescriptorSet>(VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET);
    copy.srcSet = pipeline.set;
    copy.srcBinding = 1;
    copy.dstSet = pipeline.set;
    copy.dstBinding = 0;
    copy.descriptorCount = 1;
    d.UpdateDescriptorSets(d.device, 0, nullptr, 1, &copy);

    d.DestroyDescriptorPool(d.device, pipeline.pool, nullptr);
    d.DestroyDescriptorSetLayout(d.device, pipeline.set_layout, nullptr);
    destroy_buffer(d, buffer);
    check(d.DeviceWaitIdle(d.device), "vkDeviceWaitIdle");
    d.DestroyCommandPool(d.device, d.pool, nullptr);
    d.DestroyDevice(d.device, nullptr);
}

void check_off(const Device& base) {
    check_off_mutable(base);
}

struct Case {
    const char* name;
    void (*run)(const Device&);
};

constexpr Case kCases[] = {
    {"null_and_mutable", check_null_and_mutable},
    {"update_after_bind", check_update_after_bind},
    {"copies", check_copies},
    {"too_many_queries", check_too_many_queries},
    {"graphics_stages", check_graphics_stages},
};

} // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        const bool on = argc < 2 || std::strcmp(argv[1], "off") != 0;
        const char* only = argc > 2 ? argv[2] : nullptr;
        setenv("MTL_DEBUG_LAYER", "1", 1);
        setenv("MTL_DEBUG_LAYER_ERROR_MODE", "assert", 1);
        if (on)
            setenv("MESA_KK_EXPERIMENTAL", "ray_tracing", 1);
        else
            unsetenv("MESA_KK_EXPERIMENTAL");
        const Device base = open_instance();
        if (!on) {
            check_off(base);
            std::puts("PASS off");
            return 0;
        }
        const auto available = device_extensions(base);
        if (!has_extension(available, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME)) {
            std::puts("SKIP: this GPU has no ray tracing hardware");
            return kSkip;
        }
        bool ran = false;
        for (const Case& test : kCases) {
            if (only != nullptr && std::strcmp(only, test.name) != 0)
                continue;
            std::printf("%s\n", test.name);
            std::fflush(stdout);
            test.run(base);
            ran = true;
        }
        require(ran, "no case has that name");
        std::puts("PASS on");
    }
    return 0;
}
