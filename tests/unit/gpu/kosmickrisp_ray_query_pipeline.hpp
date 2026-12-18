// SPDX-License-Identifier: GPL-2.0-or-later

// The compute shader of the ray query regressions (shaders/ray_query.comp) and
// what it takes to run it: the pipeline with its one descriptor set, the
// binding of a top-level structure and of the buffer that receives each ray's
// record, and the dispatch of the grid of rays.

#pragma once

#include "kosmickrisp_ray_tracing_support.hpp"
#include "shaders/ray_query_spirv.hpp"

#include <cstddef>

namespace uml::gpu::test::rt {

constexpr uint32_t kWidth = 64;
constexpr uint32_t kHeight = 40;
constexpr float kMinX = -0.2517f;
constexpr float kMinY = -0.2379f;
constexpr float kStep = 0.1f;
constexpr float kBoxHit = 1.5f;

// What the shader writes for each ray (shaders/ray_query.comp).
struct Hit {
    float t, u, v;
    uint32_t type;
    int32_t instance, custom, geometry, primitive;
    uint32_t front, candidates, ray_flags;
    float tmin;
    uint32_t candidate_type;
    float candidate_t;
    int32_t candidate_custom;
    uint32_t other_type;
    // What the shader is told of the first candidate that is a box: 1 for
    // opaque, 0 for not, 2 when no candidate was a box.
    uint32_t candidate_opaque;
    uint32_t reserved[3];
    float world_origin[4];
    float world_direction[4];
    float object_origin[4];
    float object_direction[4];
    float object_to_world[4][4];
    float world_to_object[4][4];
};
static_assert(sizeof(Hit) == 272);

struct Push {
    float min_x, min_y, step_x, step_y;
    uint32_t width, height, ray_flags, cull_mask, mode;
    float tmin, tmax;
};
static_assert(sizeof(Push) == 44);

// The values of VkRayFlags the shader is given.
constexpr uint32_t kOpaque = 0x1;
constexpr uint32_t kNoOpaque = 0x2;
constexpr uint32_t kTerminateOnFirstHit = 0x4;
constexpr uint32_t kCullBack = 0x10;
constexpr uint32_t kCullFront = 0x20;
constexpr uint32_t kCullOpaque = 0x40;
constexpr uint32_t kCullNoOpaque = 0x80;
constexpr uint32_t kSkipTriangles = 0x100;
constexpr uint32_t kSkipBoxes = 0x200;

enum Mode : uint32_t { kTake = 0, kResolve = 1, kStopAtFirst = 2 };

// The compute pipeline of the shader and the one descriptor set it uses, which
// has no memory of its own when the commands push it.
struct Pipeline {
    VkShaderModule module{};
    VkDescriptorSetLayout set_layout{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};
    VkDescriptorPool pool{};
    VkDescriptorSet set{};
    // What creating the pipeline returned, which is a failure only for a
    // pipeline that was asked for with `may_fail`.
    VkResult result{};
};

// What makes one pipeline of the tests differ from another: the shader, which
// has to use the same two bindings and push constants, and what the binding of
// the structure is.
struct PipelineKind {
    // The words of a compute shader; ray_query.comp's when there are none.
    const uint32_t* code = nullptr;
    size_t code_bytes = 0;
    // The binding of the structure is a mutable one that may hold a structure
    // or a storage buffer (VK_EXT_mutable_descriptor_type).
    bool mutable_structure = false;
    // The binding of the structure may be written after the set is bound.
    bool update_after_bind = false;
    // The shader may be one the device refuses: creating the pipeline is then
    // allowed to fail, and says what it returned in `result`.
    bool may_fail = false;
};

inline Pipeline make_pipeline(
    Device& d, bool push_descriptors = false, const PipelineKind& kind = {}) {
    Pipeline p;
    auto module_info =
        structure<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    module_info.codeSize = kind.code != nullptr ? kind.code_bytes : sizeof(ray_query::ray_query_compute);
    module_info.pCode = kind.code != nullptr ? kind.code : ray_query::ray_query_compute.data();
    check(d.CreateShaderModule(d.device, &module_info, nullptr, &p.module), "vkCreateShaderModule");

    // The types the binding of a mutable structure may hold.
    const VkDescriptorType mutable_types[2] = {
        VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
    const VkMutableDescriptorTypeListEXT mutable_lists[2] = {{2, mutable_types}, {0, nullptr}};
    auto mutable_info = structure<VkMutableDescriptorTypeCreateInfoEXT>(
        VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT);
    mutable_info.mutableDescriptorTypeListCount = 2;
    mutable_info.pMutableDescriptorTypeLists = mutable_lists;
    const VkDescriptorBindingFlags binding_flags[2] = {
        VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT, 0};
    auto binding_flags_info = structure<VkDescriptorSetLayoutBindingFlagsCreateInfo>(
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO);
    binding_flags_info.bindingCount = 2;
    binding_flags_info.pBindingFlags = binding_flags;
    if (kind.mutable_structure)
        binding_flags_info.pNext = &mutable_info;

    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = kind.mutable_structure
        ? VK_DESCRIPTOR_TYPE_MUTABLE_EXT
        : VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    auto set_info = structure<VkDescriptorSetLayoutCreateInfo>(
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    set_info.bindingCount = 2;
    set_info.pBindings = bindings;
    if (kind.update_after_bind) {
        set_info.pNext = &binding_flags_info;
        set_info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    } else if (kind.mutable_structure) {
        set_info.pNext = &mutable_info;
    }
    if (push_descriptors)
        set_info.flags |= VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    check(d.CreateDescriptorSetLayout(d.device, &set_info, nullptr, &p.set_layout),
        "vkCreateDescriptorSetLayout");

    VkPushConstantRange push_range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    auto layout_info =
        structure<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &p.set_layout;
    layout_info.pushConstantRangeCount = 1;
    layout_info.pPushConstantRanges = &push_range;
    check(d.CreatePipelineLayout(d.device, &layout_info, nullptr, &p.layout),
        "vkCreatePipelineLayout");

    auto pipeline_info =
        structure<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
    pipeline_info.stage = structure<VkPipelineShaderStageCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    pipeline_info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeline_info.stage.module = p.module;
    pipeline_info.stage.pName = "main";
    pipeline_info.layout = p.layout;
    p.result =
        d.CreateComputePipelines(d.device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &p.pipeline);
    if (!kind.may_fail)
        check(p.result, "vkCreateComputePipelines");
    if (p.result != VK_SUCCESS)
        p.pipeline = VK_NULL_HANDLE;

    if (push_descriptors || p.result != VK_SUCCESS)
        return p;
    VkDescriptorPoolSize sizes[2] = {{kind.mutable_structure
                                             ? VK_DESCRIPTOR_TYPE_MUTABLE_EXT
                                             : VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
                                         1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    auto pool_info =
        structure<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
    if (kind.mutable_structure)
        pool_info.pNext = &mutable_info;
    if (kind.update_after_bind)
        pool_info.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    pool_info.maxSets = 1;
    pool_info.poolSizeCount = 2;
    pool_info.pPoolSizes = sizes;
    check(d.CreateDescriptorPool(d.device, &pool_info, nullptr, &p.pool), "vkCreateDescriptorPool");
    auto allocate =
        structure<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    allocate.descriptorPool = p.pool;
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts = &p.set_layout;
    check(d.AllocateDescriptorSets(d.device, &allocate, &p.set), "vkAllocateDescriptorSets");
    return p;
}

inline void destroy_pipeline(Device& d, Pipeline& p) {
    if (p.pool != VK_NULL_HANDLE)
        d.DestroyDescriptorPool(d.device, p.pool, nullptr);
    if (p.pipeline != VK_NULL_HANDLE)
        d.DestroyPipeline(d.device, p.pipeline, nullptr);
    d.DestroyPipelineLayout(d.device, p.layout, nullptr);
    d.DestroyDescriptorSetLayout(d.device, p.set_layout, nullptr);
    d.DestroyShaderModule(d.device, p.module, nullptr);
    p = {};
}

// Writes the structure `top`, which may be VK_NULL_HANDLE where the device
// takes a descriptor that names nothing, and the buffer of the records.
inline void bind_structure(
    Device& d, const Pipeline& p, VkAccelerationStructureKHR top, const Buffer& hits) {
    auto as_write = structure<VkWriteDescriptorSetAccelerationStructureKHR>(
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR);
    as_write.accelerationStructureCount = 1;
    as_write.pAccelerationStructures = &top;
    VkDescriptorBufferInfo buffer_info{hits.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet writes[2]{};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].pNext = &as_write;
    writes[0].dstSet = p.set;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = p.set;
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[1].pBufferInfo = &buffer_info;
    d.UpdateDescriptorSets(d.device, 2, writes, 0, nullptr);
}

inline void bind_scene(Device& d, const Pipeline& p, const As& top, const Buffer& hits) {
    bind_structure(d, p, top.handle, hits);
}

// The two descriptors of the scene as a descriptor update template reads them.
struct SceneData {
    VkAccelerationStructureKHR structure;
    VkDescriptorBufferInfo hits;
};

inline VkDescriptorUpdateTemplate make_scene_template(
    Device& d, const Pipeline& p, VkDescriptorUpdateTemplateType type) {
    VkDescriptorUpdateTemplateEntry entries[2]{};
    entries[0].dstBinding = 0;
    entries[0].descriptorCount = 1;
    entries[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    entries[0].offset = offsetof(SceneData, structure);
    entries[0].stride = sizeof(SceneData);
    entries[1].dstBinding = 1;
    entries[1].descriptorCount = 1;
    entries[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    entries[1].offset = offsetof(SceneData, hits);
    entries[1].stride = sizeof(SceneData);
    auto info = structure<VkDescriptorUpdateTemplateCreateInfo>(
        VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO);
    info.descriptorUpdateEntryCount = 2;
    info.pDescriptorUpdateEntries = entries;
    info.templateType = type;
    info.descriptorSetLayout = p.set_layout;
    info.pipelineBindPoint = VK_PIPELINE_BIND_POINT_COMPUTE;
    info.pipelineLayout = p.layout;
    info.set = 0;
    VkDescriptorUpdateTemplate created{};
    check(d.CreateDescriptorUpdateTemplate(d.device, &info, nullptr, &created),
        "vkCreateDescriptorUpdateTemplate");
    return created;
}

// Records the dispatch that shoots the grid: the one at kMinX, kMinY and kStep
// unless the push constants give another.
inline void record_trace(Device& d, VkCommandBuffer cmd, const Pipeline& p, Push push) {
    if (push.step_x == 0.0f) {
        push.min_x = kMinX;
        push.min_y = kMinY;
        push.step_x = kStep;
        push.step_y = kStep;
    }
    push.width = kWidth;
    push.height = kHeight;
    d.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipeline);
    if (p.set != VK_NULL_HANDLE)
        d.CmdBindDescriptorSets(
            cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.layout, 0, 1, &p.set, 0, nullptr);
    d.CmdPushConstants(cmd, p.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
    d.CmdDispatch(cmd, (kWidth + 7) / 8, (kHeight + 7) / 8, 1);
}

// What each thread of a dispatch wrote.
inline std::vector<Hit> read_hits(const Buffer& hits) {
    std::vector<Hit> list(kWidth * kHeight);
    std::memcpy(list.data(), hits.mapped, list.size() * sizeof(Hit));
    for (const Hit& hit : list)
        require(hit.candidates != 0xAAAAAAAAu, "a thread did not write its result");
    return list;
}

// Shoots the grid and returns what each thread wrote.
inline std::vector<Hit> trace(Device& d, const Pipeline& p, Buffer& hits, Push push) {
    std::memset(hits.mapped, 0xAA, hits.size);
    submit(d, [&](VkCommandBuffer cmd) { record_trace(d, cmd, p, push); });
    return read_hits(hits);
}

} // namespace uml::gpu::test::rt
