// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// The creation and recording commands that the guest-validation rows of the
// Venus renderer send, in the Venus driver's layout. Each is built from a spec
// whose defaults are a valid call, so that a row makes its command invalid by
// changing one field of the spec.
//
// A structure encodes as its sType, the chain of the structures after it, the
// fields of those from the last to the first, and then its own fields; a
// counted array is its size and its elements, and an array that is absent is
// the size zero. The renderer's generated decoder reads every array with its
// count, so a spec that names a count carries that many elements.

#include "venus_pipeline_wire.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace uml::gpu::testing::venus {

// ---------------------------------------------------------------- chains

// One structure chained after another: its type, and what it encodes after
// the whole chain.
struct Link {
    std::uint32_t type;
    std::function<void(Stream&)> fields;
};
using Chain = std::vector<Link>;

// A structure's type and the chain of the structures after it. The caller
// writes the fields of the structure itself next.
inline void encodeHead(Stream& s, std::uint32_t type, const Chain& chain = {})
{
    s.u32(type);
    for (const Link& link : chain) {
        s.ptr(true);
        s.u32(link.type);
    }
    s.ptr(false);
    for (std::size_t i = chain.size(); i-- > 0;)
        chain[i].fields(s);
}

// A counted array of 32-bit values, with its count.
inline void encodeCountedU32(Stream& s, const std::vector<std::uint32_t>& values)
{
    s.u32(static_cast<std::uint32_t>(values.size()));
    s.arraySize(values.size());
    for (const std::uint32_t value : values)
        s.u32(value);
}

// ---------------------------------------------------------------- shared structures

inline void encodeRect(Stream& s, std::uint32_t width, std::uint32_t height)
{
    s.u32(0); s.u32(0);                         // offset
    s.u32(width); s.u32(height);
}

inline void encodeViewport(Stream& s)
{
    s.f32(0.0F); s.f32(0.0F); s.f32(16.0F); s.f32(16.0F); s.f32(0.0F); s.f32(1.0F);
}

// A VkClearValue of four zero words.
inline void encodeClearValue(Stream& s)
{
    s.u32(0);                                   // the union's member: the colour
    s.u32(2);                                   // the colour's: unsigned integers
    s.arraySize(4);
    for (int word = 0; word < 4; ++word)
        s.u32(0);
}

// A vertex shader whose main does nothing.
inline constexpr std::uint32_t emptyVertexSpirv[] = {
    0x07230203, 0x00010300, 0, 5, 0,   // SPIR-V 1.3, ids below 5
    0x00020011, 1,                     // OpCapability Shader
    0x0003000e, 0, 1,                  // OpMemoryModel Logical GLSL450
    0x0005000f, 0, 4, 0x6e69616d, 0,   // OpEntryPoint Vertex %4 "main"
    0x00020013, 2,                     // %2 = OpTypeVoid
    0x00030021, 3, 2,                  // %3 = OpTypeFunction %2
    0x00050036, 2, 4, 0, 3,            // %4 = OpFunction %2 None %3
    0x000200f8, 1,                     // %1 = OpLabel
    0x000100fd,                        // OpReturn
    0x00010038,                        // OpFunctionEnd
};
inline constexpr std::size_t emptyVertexSpirvWords = sizeof(emptyVertexSpirv) / 4;

// ---------------------------------------------------------------- pipeline layout, descriptor set layout

struct PushRange {
    std::uint32_t stages = VK_SHADER_STAGE_VERTEX_BIT;
    std::uint32_t offset = 0;
    std::uint32_t size = 4;
};

struct PipelineLayoutSpec {
    std::vector<std::uint64_t> setLayouts;
    std::vector<PushRange> ranges;
};

inline void encodePipelineLayout(Stream& s, std::uint64_t deviceId, const PipelineLayoutSpec& spec,
    std::uint64_t id, bool reply = false)
{
    s.command(createPipelineLayout, reply);
    s.u64(deviceId);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    s.u32(0);                                   // flags
    s.u32(static_cast<std::uint32_t>(spec.setLayouts.size()));
    s.arraySize(spec.setLayouts.size());
    for (const std::uint64_t layout : spec.setLayouts)
        s.u64(layout);
    s.u32(static_cast<std::uint32_t>(spec.ranges.size()));
    s.arraySize(spec.ranges.size());
    for (const PushRange& range : spec.ranges) {
        s.u32(range.stages); s.u32(range.offset); s.u32(range.size);
    }
    s.ptr(false);                               // pAllocator
    s.ptr(true); s.u64(id);
}

struct Binding {
    std::uint32_t binding = 0;
    VkDescriptorType type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    std::uint32_t count = 1;
    std::uint32_t stages = VK_SHADER_STAGE_ALL;
};

struct DescriptorSetLayoutSpec {
    std::vector<Binding> bindings;
    // A VkDescriptorSetLayoutBindingFlagsCreateInfo of this many flags.
    std::optional<std::uint32_t> bindingFlags;
    // A VkMutableDescriptorTypeCreateInfoEXT whose lists are these types.
    std::optional<std::vector<std::vector<VkDescriptorType>>> mutableLists;
};

inline void encodeDescriptorSetLayoutInfo(Stream& s, const DescriptorSetLayoutSpec& spec)
{
    Chain chain;
    if (spec.bindingFlags) {
        const std::uint32_t count = *spec.bindingFlags;
        chain.push_back({VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
            [count](Stream& f) {
                f.u32(count);
                f.arraySize(count);
                for (std::uint32_t i = 0; i < count; ++i)
                    f.u32(0);
            }});
    }
    if (spec.mutableLists) {
        const auto lists = *spec.mutableLists;
        chain.push_back({VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT,
            [lists](Stream& f) {
                f.u32(static_cast<std::uint32_t>(lists.size()));
                f.arraySize(lists.size());
                for (const auto& list : lists) {
                    f.u32(static_cast<std::uint32_t>(list.size()));
                    f.arraySize(list.size());
                    for (const VkDescriptorType type : list)
                        f.u32(type);
                }
            }});
    }
    encodeHead(s, VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, chain);
    s.u32(0);                                   // flags
    s.u32(static_cast<std::uint32_t>(spec.bindings.size()));
    s.arraySize(spec.bindings.size());
    for (const Binding& binding : spec.bindings) {
        s.u32(binding.binding); s.u32(binding.type); s.u32(binding.count);
        s.u32(binding.stages);
        s.arraySize(0);                         // no immutable samplers
    }
}

inline void encodeCreateDescriptorSetLayout(Stream& s, std::uint64_t deviceId,
    const DescriptorSetLayoutSpec& spec, std::uint64_t id, bool reply = false)
{
    s.command(createDescriptorSetLayout, reply);
    s.u64(deviceId);
    s.ptr(true);
    encodeDescriptorSetLayoutInfo(s, spec);
    s.ptr(false);
    s.ptr(true); s.u64(id);
}

inline void encodeGetDescriptorSetLayoutSupport(Stream& s, std::uint64_t deviceId,
    const DescriptorSetLayoutSpec& spec, bool reply = false)
{
    s.command(getDescriptorSetLayoutSupport, reply);
    s.u64(deviceId);
    s.ptr(true);
    encodeDescriptorSetLayoutInfo(s, spec);
    s.ptr(true);                                // pSupport: the host's answer
    s.u32(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_SUPPORT); s.ptr(false);
}

inline void encodeDescriptorPool(Stream& s, std::uint64_t deviceId, std::uint64_t id,
    std::uint32_t maxSets, VkDescriptorType type, std::uint32_t descriptorCount)
{
    s.command(createDescriptorPool);
    s.u64(deviceId);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
    s.u32(0);                                   // flags
    s.u32(maxSets);
    s.u32(1); s.arraySize(1);
    s.u32(type); s.u32(descriptorCount);
    s.ptr(false);
    s.ptr(true); s.u64(id);
}

struct AllocateSpec {
    std::uint64_t pool = 0;
    std::vector<std::uint64_t> layouts;
    // A VkDescriptorSetVariableDescriptorCountAllocateInfo of this many counts.
    std::optional<std::uint32_t> variableCounts;
};

inline void encodeAllocateDescriptorSets(Stream& s, std::uint64_t deviceId,
    const AllocateSpec& spec, std::uint64_t firstSet, bool reply = false)
{
    Chain chain;
    if (spec.variableCounts) {
        const std::uint32_t count = *spec.variableCounts;
        chain.push_back({VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO,
            [count](Stream& f) {
                f.u32(count);
                f.arraySize(count);
                for (std::uint32_t i = 0; i < count; ++i)
                    f.u32(0);
            }});
    }
    s.command(allocateDescriptorSets, reply);
    s.u64(deviceId);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, chain);
    s.u64(spec.pool);
    s.u32(static_cast<std::uint32_t>(spec.layouts.size()));
    s.arraySize(spec.layouts.size());
    for (const std::uint64_t layout : spec.layouts)
        s.u64(layout);
    s.arraySize(spec.layouts.size());           // the sets
    for (std::size_t i = 0; i < spec.layouts.size(); ++i)
        s.u64(firstSet + i);
}

// ---------------------------------------------------------------- graphics and compute pipelines

struct VertexBinding {
    std::uint32_t binding = 0;
    std::uint32_t stride = 16;
};
struct VertexAttribute {
    std::uint32_t location = 0;
    std::uint32_t binding = 0;
    std::uint32_t offset = 0;
};
struct VertexDivisor {
    std::uint32_t binding = 0;
    std::uint32_t divisor = 1;
};

struct SpecializationSpec {
    // The map entries, as (offset, size) pairs, over dataSize bytes of data.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> entries;
    std::uint32_t dataSize = 16;
};

struct GraphicsSpec {
    std::uint64_t layout = 0;
    // The vertex input state, with its divisors when there are any.
    bool vertexInput = false;
    std::vector<VertexBinding> bindings;
    std::vector<VertexAttribute> attributes;
    std::vector<VertexDivisor> divisors;
    // The viewport state, with its counts.
    bool viewportState = false;
    std::uint32_t viewportCount = 1;
    std::uint32_t scissorCount = 1;
    // The colour blend state, with this many attachments that blend nothing,
    // and when given a VkPipelineColorWriteCreateInfoEXT of this many enables.
    bool blendState = false;
    std::uint32_t blendAttachments = 0;
    std::optional<std::uint32_t> colorWriteCount;
    std::vector<VkDynamicState> dynamic;
    // The structures of rendering without a render pass.
    std::optional<std::uint32_t> renderingColorCount;
    std::optional<std::vector<std::uint32_t>> attachmentLocations;
    std::optional<std::vector<std::uint32_t>> inputIndices;
    std::optional<std::uint32_t> depthInputIndex;
    std::optional<std::uint32_t> stencilInputIndex;
    // A VkGraphicsPipelineLibraryCreateInfoEXT of these flags, and the library
    // bit among the pipeline's own.
    std::optional<std::uint32_t> libraryFlags;
    std::uint32_t flags = 0;
    // The vertex stage's specialization.
    std::optional<SpecializationSpec> specialization;
};

inline void encodeSpecialization(Stream& s, const SpecializationSpec& spec)
{
    s.u32(static_cast<std::uint32_t>(spec.entries.size()));
    s.arraySize(spec.entries.size());
    std::uint32_t constant = 0;
    for (const auto& [offset, size] : spec.entries) {
        s.u32(constant++); s.u32(offset); s.u64(size);
    }
    s.u64(spec.dataSize);
    s.arraySize(spec.dataSize);
    const std::vector<std::uint8_t> data(spec.dataSize);
    s.blob(data.data(), data.size());
}

// One shader stage whose module is the words, chained to it.
inline void encodeShaderStage(Stream& s, VkShaderStageFlagBits stage, const std::uint32_t* words,
    std::size_t wordCount, const std::optional<SpecializationSpec>& specialization)
{
    s.u32(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    s.ptr(false);
    s.u32(0);                                   // flags
    s.u64(wordCount * 4);                       // codeSize
    s.arraySize(wordCount);
    for (std::size_t i = 0; i < wordCount; ++i)
        s.u32(words[i]);
    s.u32(0);                                   // stage flags
    s.u32(stage);
    s.u64(0);                                   // module
    s.string("main");
    s.ptr(specialization.has_value());
    if (specialization)
        encodeSpecialization(s, *specialization);
}

inline void encodeCreateGraphicsPipeline(Stream& s, std::uint64_t deviceId, const GraphicsSpec& spec,
    std::uint64_t id, bool reply = false)
{
    Chain chain;
    if (spec.libraryFlags) {
        const std::uint32_t flags = *spec.libraryFlags;
        chain.push_back({VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
            [flags](Stream& f) { f.u32(flags); }});
    }
    if (spec.renderingColorCount) {
        const std::uint32_t count = *spec.renderingColorCount;
        chain.push_back({VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, [count](Stream& f) {
            f.u32(0);                           // viewMask
            f.u32(count);
            f.arraySize(count);
            for (std::uint32_t i = 0; i < count; ++i)
                f.u32(VK_FORMAT_UNDEFINED);
            f.u32(VK_FORMAT_UNDEFINED); f.u32(VK_FORMAT_UNDEFINED);
        }});
    }
    if (spec.attachmentLocations) {
        const auto locations = *spec.attachmentLocations;
        chain.push_back({VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO,
            [locations](Stream& f) { encodeCountedU32(f, locations); }});
    }
    if (spec.inputIndices) {
        const auto indices = *spec.inputIndices;
        const auto depth = spec.depthInputIndex;
        const auto stencil = spec.stencilInputIndex;
        chain.push_back({VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO,
            [indices, depth, stencil](Stream& f) {
                encodeCountedU32(f, indices);
                f.ptr(depth.has_value());
                if (depth)
                    f.u32(*depth);
                f.ptr(stencil.has_value());
                if (stencil)
                    f.u32(*stencil);
            }});
    }

    s.command(createGraphicsPipelines, reply);
    s.u64(deviceId);
    s.u64(0);                                   // pipelineCache
    s.u32(1); s.arraySize(1);
    encodeHead(s, VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, chain);
    s.u32(spec.flags);
    s.u32(1); s.arraySize(1);
    encodeShaderStage(s, VK_SHADER_STAGE_VERTEX_BIT, emptyVertexSpirv, emptyVertexSpirvWords,
        spec.specialization);

    s.ptr(spec.vertexInput);
    if (spec.vertexInput) {
        Chain input;
        if (!spec.divisors.empty()) {
            const auto divisors = spec.divisors;
            input.push_back({VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO,
                [divisors](Stream& f) {
                    f.u32(static_cast<std::uint32_t>(divisors.size()));
                    f.arraySize(divisors.size());
                    for (const VertexDivisor& divisor : divisors) {
                        f.u32(divisor.binding); f.u32(divisor.divisor);
                    }
                }});
        }
        encodeHead(s, VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, input);
        s.u32(0);                               // flags
        s.u32(static_cast<std::uint32_t>(spec.bindings.size()));
        s.arraySize(spec.bindings.size());
        for (const VertexBinding& binding : spec.bindings) {
            s.u32(binding.binding); s.u32(binding.stride); s.u32(VK_VERTEX_INPUT_RATE_VERTEX);
        }
        s.u32(static_cast<std::uint32_t>(spec.attributes.size()));
        s.arraySize(spec.attributes.size());
        for (const VertexAttribute& attribute : spec.attributes) {
            s.u32(attribute.location); s.u32(attribute.binding);
            s.u32(VK_FORMAT_R32_SFLOAT); s.u32(attribute.offset);
        }
    }
    s.ptr(false);                               // pInputAssemblyState
    s.ptr(false);                               // pTessellationState
    s.ptr(spec.viewportState);
    if (spec.viewportState) {
        encodeHead(s, VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
        s.u32(0);                               // flags
        s.u32(spec.viewportCount);
        s.arraySize(spec.viewportCount);
        for (std::uint32_t i = 0; i < spec.viewportCount; ++i)
            encodeViewport(s);
        s.u32(spec.scissorCount);
        s.arraySize(spec.scissorCount);
        for (std::uint32_t i = 0; i < spec.scissorCount; ++i)
            encodeRect(s, 16, 16);
    }
    s.ptr(true);                                // pRasterizationState, discarding
    encodeHead(s, VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    s.u32(0); s.u32(VK_FALSE); s.u32(VK_TRUE);
    s.u32(VK_POLYGON_MODE_FILL); s.u32(VK_CULL_MODE_NONE);
    s.u32(VK_FRONT_FACE_COUNTER_CLOCKWISE); s.u32(VK_FALSE);
    s.f32(0.0F); s.f32(0.0F); s.f32(0.0F); s.f32(1.0F);
    s.ptr(false);                               // pMultisampleState
    s.ptr(false);                               // pDepthStencilState
    s.ptr(spec.blendState);
    if (spec.blendState) {
        Chain blend;
        if (spec.colorWriteCount) {
            const std::uint32_t count = *spec.colorWriteCount;
            blend.push_back({VK_STRUCTURE_TYPE_PIPELINE_COLOR_WRITE_CREATE_INFO_EXT,
                [count](Stream& f) {
                    f.u32(count);
                    f.arraySize(count);
                    for (std::uint32_t i = 0; i < count; ++i)
                        f.u32(VK_TRUE);
                }});
        }
        encodeHead(s, VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, blend);
        s.u32(0); s.u32(VK_FALSE); s.u32(VK_LOGIC_OP_COPY);
        s.u32(spec.blendAttachments);
        s.arraySize(spec.blendAttachments);
        for (std::uint32_t i = 0; i < spec.blendAttachments; ++i) {
            s.u32(VK_FALSE);                    // blendEnable
            s.u32(VK_BLEND_FACTOR_ONE); s.u32(VK_BLEND_FACTOR_ZERO); s.u32(VK_BLEND_OP_ADD);
            s.u32(VK_BLEND_FACTOR_ONE); s.u32(VK_BLEND_FACTOR_ZERO); s.u32(VK_BLEND_OP_ADD);
            s.u32(VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT);
        }
        s.arraySize(4);                         // the blend constants
        for (int i = 0; i < 4; ++i)
            s.f32(0.0F);
    }
    s.ptr(!spec.dynamic.empty());
    if (!spec.dynamic.empty()) {
        encodeHead(s, VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
        s.u32(0);                               // flags
        s.u32(static_cast<std::uint32_t>(spec.dynamic.size()));
        s.arraySize(spec.dynamic.size());
        for (const VkDynamicState state : spec.dynamic)
            s.u32(state);
    }
    s.u64(spec.layout);
    s.u64(0);                                   // renderPass
    s.u32(0);                                   // subpass
    s.u64(0); s.u32(0);                         // base pipeline
    s.ptr(false);                               // pAllocator
    s.arraySize(1); s.u64(id);
}

// A compute pipeline whose one stage has this specialization.
inline void encodeCreateComputePipeline(Stream& s, std::uint64_t deviceId,
    const SpecializationSpec& spec, std::uint64_t layout, std::uint64_t id, bool reply = false)
{
    s.command(createComputePipelines, reply);
    s.u64(deviceId);
    s.u64(0);                                   // pipelineCache
    s.u32(1); s.arraySize(1);
    encodeHead(s, VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
    s.u32(0);                                   // flags
    encodeShaderStage(s, VK_SHADER_STAGE_COMPUTE_BIT, emptyComputeSpirv, emptyComputeSpirvWords, spec);
    s.u64(layout);
    s.u64(0); s.u32(0);                         // base pipeline
    s.ptr(false);
    s.arraySize(1); s.u64(id);
}

// ---------------------------------------------------------------- render pass

struct SubpassSpec {
    std::vector<std::uint32_t> inputs;
    std::vector<std::uint32_t> colors = {0};
    std::vector<std::uint32_t> resolves;        // as many as the colours, or none
    std::vector<std::uint32_t> preserves;
    std::optional<std::uint32_t> depth;
    // A VkSubpassDescriptionDepthStencilResolve naming this attachment.
    std::optional<std::uint32_t> depthResolve;
};

struct DependencySpec {
    std::uint32_t src = VK_SUBPASS_EXTERNAL;
    std::uint32_t dst = 0;
    std::uint32_t flags = 0;
};

struct RenderPassSpec {
    std::uint32_t attachments = 1;
    std::vector<SubpassSpec> subpasses = {SubpassSpec {}};
    std::vector<DependencySpec> dependencies;
    // A VkRenderPassMultiviewCreateInfo with these counts of subpasses and
    // dependencies (version 1 only).
    std::optional<std::pair<std::uint32_t, std::uint32_t>> multiview;
    // A VkRenderPassInputAttachmentAspectCreateInfo of one reference, to this
    // subpass and input attachment (version 1 only).
    std::optional<std::pair<std::uint32_t, std::uint32_t>> aspect;
    // The format and the sample count of each attachment, where they are not
    // the colour format and one sample.
    std::vector<VkFormat> formats;
    std::vector<VkSampleCountFlagBits> samples;
};

inline void encodeAttachmentReferences(Stream& s, const std::vector<std::uint32_t>& refs,
    bool version2)
{
    s.arraySize(refs.size());
    for (const std::uint32_t attachment : refs) {
        if (version2)
            encodeHead(s, VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2);
        s.u32(attachment); s.u32(VK_IMAGE_LAYOUT_GENERAL);
        if (version2)
            s.u32(VK_IMAGE_ASPECT_COLOR_BIT);
    }
}

inline void encodeSubpass(Stream& s, const SubpassSpec& subpass, bool version2)
{
    Chain chain;
    if (version2 && subpass.depthResolve) {
        const std::uint32_t resolve = *subpass.depthResolve;
        chain.push_back({VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE,
            [resolve](Stream& f) {
                f.u32(VK_RESOLVE_MODE_SAMPLE_ZERO_BIT); f.u32(VK_RESOLVE_MODE_NONE);
                f.ptr(true);
                encodeHead(f, VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2);
                f.u32(resolve); f.u32(VK_IMAGE_LAYOUT_GENERAL);
                f.u32(VK_IMAGE_ASPECT_DEPTH_BIT);
            }});
    }
    if (version2)
        encodeHead(s, VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2, chain);
    s.u32(0);                                   // flags
    s.u32(VK_PIPELINE_BIND_POINT_GRAPHICS);
    if (version2)
        s.u32(0);                               // viewMask
    s.u32(static_cast<std::uint32_t>(subpass.inputs.size()));
    encodeAttachmentReferences(s, subpass.inputs, version2);
    s.u32(static_cast<std::uint32_t>(subpass.colors.size()));
    encodeAttachmentReferences(s, subpass.colors, version2);
    encodeAttachmentReferences(s, subpass.resolves, version2);
    s.ptr(subpass.depth.has_value());
    if (subpass.depth) {
        if (version2)
            encodeHead(s, VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2);
        s.u32(*subpass.depth); s.u32(VK_IMAGE_LAYOUT_GENERAL);
        if (version2)
            s.u32(VK_IMAGE_ASPECT_DEPTH_BIT);
    }
    encodeCountedU32(s, subpass.preserves);
}

inline void encodeCreateRenderPass(Stream& s, std::uint64_t deviceId, const RenderPassSpec& spec,
    bool version2, std::uint64_t id, bool reply = false)
{
    Chain chain;
    if (!version2 && spec.multiview) {
        const std::uint32_t subpasses = spec.multiview->first;
        const std::uint32_t dependencies = spec.multiview->second;
        chain.push_back({VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO,
            [subpasses, dependencies](Stream& f) {
                f.u32(subpasses); f.arraySize(subpasses);
                for (std::uint32_t i = 0; i < subpasses; ++i)
                    f.u32(0);
                f.u32(dependencies); f.arraySize(dependencies);
                for (std::uint32_t i = 0; i < dependencies; ++i)
                    f.u32(0);
                f.u32(0); f.arraySize(0);       // no correlation masks
            }});
    }
    if (!version2 && spec.aspect) {
        const std::uint32_t subpass = spec.aspect->first;
        const std::uint32_t index = spec.aspect->second;
        chain.push_back({VK_STRUCTURE_TYPE_RENDER_PASS_INPUT_ATTACHMENT_ASPECT_CREATE_INFO,
            [subpass, index](Stream& f) {
                f.u32(1); f.arraySize(1);
                f.u32(subpass); f.u32(index); f.u32(VK_IMAGE_ASPECT_COLOR_BIT);
            }});
    }

    s.command(version2 ? createRenderPass2 : createRenderPass, reply);
    s.u64(deviceId);
    s.ptr(true);
    encodeHead(s, version2 ? VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2
                           : VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, chain);
    s.u32(0);                                   // flags
    s.u32(spec.attachments);
    s.arraySize(spec.attachments);
    for (std::uint32_t i = 0; i < spec.attachments; ++i) {
        if (version2)
            encodeHead(s, VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2);
        s.u32(0);
        s.u32(i < spec.formats.size() ? spec.formats[i] : VK_FORMAT_R8G8B8A8_UNORM);
        s.u32(i < spec.samples.size() ? spec.samples[i] : VK_SAMPLE_COUNT_1_BIT);
        s.u32(VK_ATTACHMENT_LOAD_OP_CLEAR); s.u32(VK_ATTACHMENT_STORE_OP_STORE);
        s.u32(VK_ATTACHMENT_LOAD_OP_DONT_CARE); s.u32(VK_ATTACHMENT_STORE_OP_DONT_CARE);
        s.u32(VK_IMAGE_LAYOUT_UNDEFINED); s.u32(VK_IMAGE_LAYOUT_GENERAL);
    }
    s.u32(static_cast<std::uint32_t>(spec.subpasses.size()));
    s.arraySize(spec.subpasses.size());
    for (const SubpassSpec& subpass : spec.subpasses)
        encodeSubpass(s, subpass, version2);
    s.u32(static_cast<std::uint32_t>(spec.dependencies.size()));
    s.arraySize(spec.dependencies.size());
    for (const DependencySpec& dependency : spec.dependencies) {
        if (version2)
            encodeHead(s, VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2);
        s.u32(dependency.src); s.u32(dependency.dst);
        s.u32(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT); s.u32(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        s.u32(0); s.u32(0);
        s.u32(dependency.flags);
        if (version2)
            s.u32(0);                           // viewOffset
    }
    if (version2) {
        s.u32(0); s.arraySize(0);               // no correlated view masks
    }
    s.ptr(false);
    s.ptr(true); s.u64(id);
}

// ---------------------------------------------------------------- image view

struct ViewSpec {
    VkImageViewType type = VK_IMAGE_VIEW_TYPE_2D;
    VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    std::uint32_t aspects = VK_IMAGE_ASPECT_COLOR_BIT;
    std::uint32_t baseMip = 0;
    std::uint32_t levels = 1;
    std::uint32_t baseLayer = 0;
    std::uint32_t layers = 1;
};

inline void encodeCreateImageView(Stream& s, std::uint64_t deviceId, std::uint64_t image,
    const ViewSpec& spec, std::uint64_t id, bool reply = false)
{
    s.command(createImageView, reply);
    s.u64(deviceId);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    s.u32(0); s.u64(image);
    s.u32(spec.type); s.u32(spec.format);
    for (int component = 0; component < 4; ++component)
        s.u32(VK_COMPONENT_SWIZZLE_IDENTITY);
    s.u32(spec.aspects); s.u32(spec.baseMip); s.u32(spec.levels);
    s.u32(spec.baseLayer); s.u32(spec.layers);
    s.ptr(false);
    s.ptr(true); s.u64(id);
}

// ---------------------------------------------------------------- recording

// vkCmdSetViewport and vkCmdSetScissor, and the forms that count the whole
// state and have no first index.
inline void encodeSetViewports(Stream& s, std::uint64_t commandBuffer, bool withCount,
    std::uint32_t first, std::uint32_t count)
{
    s.command(withCount ? cmdSetViewportWithCount : cmdSetViewport);
    s.u64(commandBuffer);
    if (!withCount)
        s.u32(first);
    s.u32(count);
    s.arraySize(count);
    for (std::uint32_t i = 0; i < count; ++i)
        encodeViewport(s);
}

inline void encodeSetScissors(Stream& s, std::uint64_t commandBuffer, bool withCount,
    std::uint32_t first, std::uint32_t count)
{
    s.command(withCount ? cmdSetScissorWithCount : cmdSetScissor);
    s.u64(commandBuffer);
    if (!withCount)
        s.u32(first);
    s.u32(count);
    s.arraySize(count);
    for (std::uint32_t i = 0; i < count; ++i)
        encodeRect(s, 16, 16);
}

// vkCmdBindVertexBuffers (form 1), vkCmdBindVertexBuffers2 (2, which adds no
// sizes and no strides) and vkCmdBindVertexBuffers3KHR (3, which binds device
// address ranges, of the null address) of `count` bindings from `first`, all of
// the one buffer.
inline void encodeBindVertexBuffers(Stream& s, std::uint64_t commandBuffer, int form,
    std::uint32_t first, std::uint32_t count, std::uint64_t buffer)
{
    s.command(form == 1 ? cmdBindVertexBuffers
                        : form == 2 ? cmdBindVertexBuffers2 : cmdBindVertexBuffers3KHR);
    s.u64(commandBuffer);
    s.u32(first);
    s.u32(count);
    if (form == 3) {
        s.arraySize(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            encodeHead(s, VK_STRUCTURE_TYPE_BIND_VERTEX_BUFFER_3_INFO_KHR);
            s.u32(VK_FALSE);
            s.u64(0); s.u64(0); s.u64(0);       // the address range
            s.u32(0);                           // addressFlags
        }
        return;
    }
    s.arraySize(count);
    for (std::uint32_t i = 0; i < count; ++i)
        s.u64(buffer);
    s.arraySize(count);
    for (std::uint32_t i = 0; i < count; ++i)
        s.u64(0);
    if (form == 2) {
        s.arraySize(0);                         // sizes
        s.arraySize(0);                         // strides
    }
}

inline void encodePushConstants(Stream& s, std::uint64_t commandBuffer, bool version2,
    std::uint64_t layout, std::uint32_t stages, std::uint32_t offset, std::uint32_t size)
{
    s.command(version2 ? cmdPushConstants2 : cmdPushConstants);
    s.u64(commandBuffer);
    if (version2) {
        s.ptr(true);
        encodeHead(s, VK_STRUCTURE_TYPE_PUSH_CONSTANTS_INFO);
    }
    s.u64(layout); s.u32(stages); s.u32(offset); s.u32(size);
    s.arraySize(size);
    const std::vector<std::uint8_t> values(size);
    s.blob(values.data(), values.size());
}

inline void encodeSetColorWriteEnable(Stream& s, std::uint64_t commandBuffer, std::uint32_t count)
{
    s.command(cmdSetColorWriteEnableEXT);
    s.u64(commandBuffer);
    s.u32(count);
    s.arraySize(count);
    for (std::uint32_t i = 0; i < count; ++i)
        s.u32(VK_TRUE);
}

struct VertexInputSpec {
    std::vector<VertexBinding> bindings;
    std::vector<VertexAttribute> attributes;
};

inline void encodeSetVertexInput(Stream& s, std::uint64_t commandBuffer, const VertexInputSpec& spec)
{
    s.command(cmdSetVertexInputEXT);
    s.u64(commandBuffer);
    s.u32(static_cast<std::uint32_t>(spec.bindings.size()));
    s.arraySize(spec.bindings.size());
    for (const VertexBinding& binding : spec.bindings) {
        encodeHead(s, VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT);
        s.u32(binding.binding); s.u32(binding.stride);
        s.u32(VK_VERTEX_INPUT_RATE_VERTEX); s.u32(1);
    }
    s.u32(static_cast<std::uint32_t>(spec.attributes.size()));
    s.arraySize(spec.attributes.size());
    for (const VertexAttribute& attribute : spec.attributes) {
        encodeHead(s, VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT);
        s.u32(attribute.location); s.u32(attribute.binding);
        s.u32(VK_FORMAT_R32_SFLOAT); s.u32(attribute.offset);
    }
}

struct RenderingSpec {
    std::uint32_t colorCount = 1;               // as many attachments, the first of the view
    std::uint32_t layerCount = 1;
    std::uint64_t view = 0;
};

inline void encodeBeginRendering(Stream& s, std::uint64_t commandBuffer, const RenderingSpec& spec)
{
    s.command(cmdBeginRendering);
    s.u64(commandBuffer);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_RENDERING_INFO);
    s.u32(0);                                   // flags
    encodeRect(s, 16, 16);
    s.u32(spec.layerCount);
    s.u32(0);                                   // viewMask
    s.u32(spec.colorCount);
    s.arraySize(spec.colorCount);
    for (std::uint32_t i = 0; i < spec.colorCount; ++i) {
        encodeHead(s, VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        s.u64(i == 0 ? spec.view : 0);
        s.u32(VK_IMAGE_LAYOUT_GENERAL);
        s.u32(VK_RESOLVE_MODE_NONE);
        s.u64(0);                               // resolveImageView
        s.u32(VK_IMAGE_LAYOUT_UNDEFINED);
        s.u32(VK_ATTACHMENT_LOAD_OP_CLEAR); s.u32(VK_ATTACHMENT_STORE_OP_STORE);
        encodeClearValue(s);
    }
    s.ptr(false);                               // pDepthAttachment
    s.ptr(false);                               // pStencilAttachment
}

struct ClearAttachment {
    std::uint32_t aspects = VK_IMAGE_ASPECT_COLOR_BIT;
    std::uint32_t colorAttachment = 0;
};
struct ClearRect {
    std::uint32_t baseLayer = 0;
    std::uint32_t layerCount = 1;
};

inline void encodeClearAttachments(Stream& s, std::uint64_t commandBuffer,
    const std::vector<ClearAttachment>& attachments, const std::vector<ClearRect>& rects)
{
    s.command(cmdClearAttachments);
    s.u64(commandBuffer);
    s.u32(static_cast<std::uint32_t>(attachments.size()));
    s.arraySize(attachments.size());
    for (const ClearAttachment& attachment : attachments) {
        s.u32(attachment.aspects); s.u32(attachment.colorAttachment);
        encodeClearValue(s);
    }
    s.u32(static_cast<std::uint32_t>(rects.size()));
    s.arraySize(rects.size());
    for (const ClearRect& rect : rects) {
        encodeRect(s, 16, 16);
        s.u32(rect.baseLayer); s.u32(rect.layerCount);
    }
}

inline void encodeSetAttachmentLocations(Stream& s, std::uint64_t commandBuffer,
    const std::vector<std::uint32_t>& locations)
{
    s.command(cmdSetRenderingAttachmentLocations);
    s.u64(commandBuffer);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO);
    encodeCountedU32(s, locations);
}

inline void encodeSetInputAttachmentIndices(Stream& s, std::uint64_t commandBuffer,
    const std::vector<std::uint32_t>& colors, std::optional<std::uint32_t> depth,
    std::optional<std::uint32_t> stencil)
{
    s.command(cmdSetRenderingInputAttachmentIndices);
    s.u64(commandBuffer);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO);
    encodeCountedU32(s, colors);
    s.ptr(depth.has_value());
    if (depth)
        s.u32(*depth);
    s.ptr(stencil.has_value());
    if (stencil)
        s.u32(*stencil);
}

// vkCmdBeginRenderPass (version 1) or vkCmdBeginRenderPass2 of the pass and
// framebuffer, with a VkRenderPassSampleLocationsBeginInfoEXT that names one
// attachment's initial sample locations.
inline void encodeBeginRenderPass(Stream& s, std::uint64_t commandBuffer, bool version2,
    std::uint64_t renderPass, std::uint64_t framebuffer, std::uint32_t sampleLocationsAttachment)
{
    s.command(version2 ? cmdBeginRenderPass2 : cmdBeginRenderPass);
    s.u64(commandBuffer);
    s.ptr(true);
    Chain chain;
    chain.push_back({VK_STRUCTURE_TYPE_RENDER_PASS_SAMPLE_LOCATIONS_BEGIN_INFO_EXT,
        [sampleLocationsAttachment](Stream& f) {
            f.u32(1); f.arraySize(1);
            f.u32(sampleLocationsAttachment);
            encodeHead(f, VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT);
            f.u32(VK_SAMPLE_COUNT_1_BIT);
            f.u32(1); f.u32(1);                 // the grid
            f.u32(1); f.arraySize(1);
            f.f32(0.5F); f.f32(0.5F);
            f.u32(0); f.arraySize(0);           // no post-subpass locations
        }});
    encodeHead(s, VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, chain);
    s.u64(renderPass); s.u64(framebuffer);
    encodeRect(s, 16, 16);
    s.u32(1); s.arraySize(1);
    encodeClearValue(s);
    if (version2) {
        s.ptr(true);
        encodeHead(s, VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO);
        s.u32(VK_SUBPASS_CONTENTS_INLINE);
    } else {
        s.u32(VK_SUBPASS_CONTENTS_INLINE);
    }
}

} // namespace uml::gpu::testing::venus
