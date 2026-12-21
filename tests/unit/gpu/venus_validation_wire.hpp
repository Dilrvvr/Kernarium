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
#include <cstring>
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

// A hand-made command can send one of its arrays empty while the count beside
// it says the array has elements, which the generated decoder fails. The
// encoders name each array of a command by the structure and field the
// valid-usage statement names (`VkPipelineLayoutCreateInfo.pSetLayouts`), and
// the one named here goes out empty. `reached` says the command had it.
struct EmptiedArray {
    static inline const char* name = nullptr;
    static inline bool reached = false;
};

// The size of the array that `field` names, and whether its elements follow.
inline bool encodeArraySize(Stream& s, const char* field, std::size_t count)
{
    if (count != 0 && EmptiedArray::name != nullptr && std::strcmp(EmptiedArray::name, field) == 0) {
        EmptiedArray::reached = true;
        s.arraySize(0);
        return false;
    }
    s.arraySize(count);
    return true;
}

// A counted array of 32-bit values, with its count; the pointer to the array
// is null when `null` is true, and the count is what the values would be.
inline void encodeCountedU32(Stream& s, const std::vector<std::uint32_t>& values, bool null = false,
    const char* field = "")
{
    s.u32(static_cast<std::uint32_t>(values.size()));
    if (null) {
        s.arraySize(0);
        return;
    }
    if (!encodeArraySize(s, field, values.size()))
        return;
    for (const std::uint32_t value : values)
        s.u32(value);
}

// The chain with its last structure named twice, which no chain does.
inline Chain repeatedLast(Chain chain, bool repeat)
{
    if (repeat && !chain.empty())
        chain.push_back(chain.back());
    return chain;
}

// A VkMutableDescriptorTypeCreateInfoEXT whose lists are these types.
inline Link mutableLink(const std::vector<std::vector<VkDescriptorType>>& lists)
{
    return {VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT, [lists](Stream& f) {
        f.u32(static_cast<std::uint32_t>(lists.size()));
        f.arraySize(lists.size());
        for (const auto& list : lists) {
            f.u32(static_cast<std::uint32_t>(list.size()));
            if (encodeArraySize(f, "VkMutableDescriptorTypeListEXT.pDescriptorTypes", list.size()))
                for (const VkDescriptorType type : list)
                    f.u32(type);
        }
    }};
}

// The structures of rendering that reads attachments back: the locations of the
// colour attachments, and the attachments the shaders read as inputs.
inline Link attachmentLocationsLink(std::vector<std::uint32_t> locations)
{
    return {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO,
        [locations = std::move(locations)](Stream& f) { encodeCountedU32(f, locations); }};
}

inline Link inputIndicesLink(std::vector<std::uint32_t> indices, std::optional<std::uint32_t> depth,
    std::optional<std::uint32_t> stencil)
{
    return {VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO,
        [indices = std::move(indices), depth, stencil](Stream& f) {
            encodeCountedU32(f, indices);
            f.ptr(depth.has_value());
            if (depth)
                f.u32(*depth);
            f.ptr(stencil.has_value());
            if (stencil)
                f.u32(*stencil);
        }};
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
    VkPipelineLayoutCreateFlags flags = 0;
};

inline void encodePipelineLayout(Stream& s, std::uint64_t deviceId, const PipelineLayoutSpec& spec,
    std::uint64_t id, bool reply = false)
{
    s.command(createPipelineLayout, reply);
    s.u64(deviceId);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    s.u32(spec.flags);
    s.u32(static_cast<std::uint32_t>(spec.setLayouts.size()));
    if (encodeArraySize(s, "VkPipelineLayoutCreateInfo.pSetLayouts", spec.setLayouts.size()))
        for (const std::uint64_t layout : spec.setLayouts)
            s.u64(layout);
    s.u32(static_cast<std::uint32_t>(spec.ranges.size()));
    if (encodeArraySize(s, "VkPipelineLayoutCreateInfo.pPushConstantRanges", spec.ranges.size()))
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
    std::uint32_t flags = 0;
    // A VkDescriptorSetLayoutBindingFlagsCreateInfo of this many flags.
    std::optional<std::uint32_t> bindingFlags;
    // A VkMutableDescriptorTypeCreateInfoEXT whose lists are these types.
    std::optional<std::vector<std::vector<VkDescriptorType>>> mutableLists;
    // The last structure of the chain, twice.
    bool repeatLast = false;
    // A VkDescriptorSetLayoutBindingFlagsCreateInfo of these flags, one for each
    // binding in the order of the array, in place of `bindingFlags`.
    std::vector<std::uint32_t> flagValues = {};
};

inline void encodeDescriptorSetLayoutInfo(Stream& s, const DescriptorSetLayoutSpec& spec)
{
    Chain chain;
    if (spec.bindingFlags || !spec.flagValues.empty()) {
        const std::vector<std::uint32_t> values = spec.flagValues.empty()
            ? std::vector<std::uint32_t>(*spec.bindingFlags, 0) : spec.flagValues;
        chain.push_back({VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
            [values](Stream& f) {
                f.u32(static_cast<std::uint32_t>(values.size()));
                if (encodeArraySize(f, "VkDescriptorSetLayoutBindingFlagsCreateInfo.pBindingFlags", values.size()))
                    for (const std::uint32_t value : values)
                        f.u32(value);
            }});
    }
    if (spec.mutableLists)
        chain.push_back(mutableLink(*spec.mutableLists));
    encodeHead(s, VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        repeatedLast(chain, spec.repeatLast));
    s.u32(spec.flags);
    s.u32(static_cast<std::uint32_t>(spec.bindings.size()));
    if (encodeArraySize(s, "VkDescriptorSetLayoutCreateInfo.pBindings", spec.bindings.size()))
        for (const Binding& binding : spec.bindings) {
            s.u32(binding.binding); s.u32(binding.type); s.u32(binding.count);
            s.u32(binding.stages);
            s.arraySize(0);                     // no immutable samplers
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

struct PoolSize {
    VkDescriptorType type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    std::uint32_t count = 8;
};

struct DescriptorPoolSpec {
    std::uint32_t maxSets = 8;
    std::vector<PoolSize> sizes = {PoolSize {}};
    // A VkMutableDescriptorTypeCreateInfoEXT whose lists are these types, the
    // list of each pool size at its own index.
    std::optional<std::vector<std::vector<VkDescriptorType>>> mutableLists;
    // The structure of the chain, twice.
    bool repeatLast = false;
    // A VkDescriptorPoolInlineUniformBlockCreateInfo of this many bindings.
    std::optional<std::uint32_t> inlineBindings;
};

inline void encodeCreateDescriptorPool(Stream& s, std::uint64_t deviceId, const DescriptorPoolSpec& spec,
    std::uint64_t id, bool reply = false)
{
    Chain chain;
    if (spec.mutableLists)
        chain.push_back(mutableLink(*spec.mutableLists));
    if (spec.inlineBindings) {
        const std::uint32_t bindings = *spec.inlineBindings;
        chain.push_back({VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_INLINE_UNIFORM_BLOCK_CREATE_INFO,
            [bindings](Stream& f) { f.u32(bindings); }});
    }
    s.command(createDescriptorPool, reply);
    s.u64(deviceId);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, repeatedLast(chain, spec.repeatLast));
    s.u32(0);                                   // flags
    s.u32(spec.maxSets);
    s.u32(static_cast<std::uint32_t>(spec.sizes.size()));
    s.arraySize(spec.sizes.size());
    for (const PoolSize& size : spec.sizes) {
        s.u32(size.type); s.u32(size.count);
    }
    s.ptr(false);
    s.ptr(true); s.u64(id);
}

inline void encodeDescriptorPool(Stream& s, std::uint64_t deviceId, std::uint64_t id,
    std::uint32_t maxSets, VkDescriptorType type, std::uint32_t descriptorCount)
{
    encodeCreateDescriptorPool(s, deviceId, {maxSets, {{type, descriptorCount}}, std::nullopt, false, std::nullopt}, id);
}

struct AllocateSpec {
    std::uint64_t pool = 0;
    std::vector<std::uint64_t> layouts;
    // A VkDescriptorSetVariableDescriptorCountAllocateInfo of this many counts.
    std::optional<std::uint32_t> variableCounts;
    // The structure of the chain, twice.
    bool repeatChain = false;
    // A VkDescriptorSetVariableDescriptorCountAllocateInfo of these counts, one
    // for each set, in place of `variableCounts`.
    std::vector<std::uint32_t> variableValues = {};
};

inline void encodeAllocateDescriptorSets(Stream& s, std::uint64_t deviceId,
    const AllocateSpec& spec, std::uint64_t firstSet, bool reply = false)
{
    Chain chain;
    if (spec.variableCounts || !spec.variableValues.empty()) {
        const std::vector<std::uint32_t> values = spec.variableValues.empty()
            ? std::vector<std::uint32_t>(*spec.variableCounts, 0) : spec.variableValues;
        chain.push_back({VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO,
            [values](Stream& f) {
                f.u32(static_cast<std::uint32_t>(values.size()));
                if (encodeArraySize(f, "VkDescriptorSetVariableDescriptorCountAllocateInfo.pDescriptorCounts",
                        values.size()))
                    for (const std::uint32_t value : values)
                        f.u32(value);
            }});
    }
    s.command(allocateDescriptorSets, reply);
    s.u64(deviceId);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, repeatedLast(chain, spec.repeatChain));
    s.u64(spec.pool);
    s.u32(static_cast<std::uint32_t>(spec.layouts.size()));
    if (encodeArraySize(s, "VkDescriptorSetAllocateInfo.pSetLayouts", spec.layouts.size()))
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
    std::uint32_t inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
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
    // The vertex input state, with its divisors when there are any: it names
    // nothing unless the spec gives bindings and attributes, and the pipeline
    // has none when this is false.
    bool vertexInput = true;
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
    // A VkPipelineCreateFlags2CreateInfo of these flags.
    std::optional<std::uint64_t> flags2;
    // A VkPipelineLibraryCreateInfoKHR of these libraries, and the stage the
    // pipeline has of its own unless it has none.
    std::vector<std::uint64_t> linkedLibraries;
    bool noStages = false;
    // The stage the pipeline has of its own is a mesh stage.
    bool meshStage = false;
    // The rasterization is discarded, and the state of the fragment output
    // there is when it is not.
    bool rasterizerDiscard = true;
    bool multisample = false;
    // The vertex stage's specialization.
    std::optional<SpecializationSpec> specialization;
    // The last structure of these chains, twice.
    bool repeatRendering = false;
    bool repeatDivisors = false;
    bool repeatColorWrite = false;
    // The render pass the pipeline is made for, and its subpass.
    std::uint64_t renderPass = 0;
    std::uint32_t subpass = 0;
};

inline void encodeSpecialization(Stream& s, const SpecializationSpec& spec)
{
    s.u32(static_cast<std::uint32_t>(spec.entries.size()));
    if (encodeArraySize(s, "VkSpecializationInfo.pMapEntries", spec.entries.size())) {
        std::uint32_t constant = 0;
        for (const auto& [offset, size] : spec.entries) {
            s.u32(constant++); s.u32(offset); s.u64(size);
        }
    }
    s.u64(spec.dataSize);
    if (encodeArraySize(s, "VkSpecializationInfo.pData", spec.dataSize)) {
        const std::vector<std::uint8_t> data(spec.dataSize);
        s.blob(data.data(), data.size());
    }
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
    if (!spec.linkedLibraries.empty()) {
        const auto libraries = spec.linkedLibraries;
        chain.push_back({VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, [libraries](Stream& f) {
            f.u32(static_cast<std::uint32_t>(libraries.size()));
            f.arraySize(libraries.size());
            for (const std::uint64_t library : libraries)
                f.u64(library);
        }});
    }
    if (spec.flags2) {
        const std::uint64_t flags = *spec.flags2;
        chain.push_back({VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO,
            [flags](Stream& f) { f.u64(flags); }});
    }
    if (spec.renderingColorCount) {
        const std::uint32_t count = *spec.renderingColorCount;
        Chain rendering = {{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, [count](Stream& f) {
            f.u32(0);                           // viewMask
            f.u32(count);
            f.arraySize(count);
            for (std::uint32_t i = 0; i < count; ++i)
                f.u32(VK_FORMAT_UNDEFINED);
            f.u32(VK_FORMAT_UNDEFINED); f.u32(VK_FORMAT_UNDEFINED);
        }}};
        for (const Link& link : repeatedLast(rendering, spec.repeatRendering))
            chain.push_back(link);
    }
    if (spec.attachmentLocations)
        chain.push_back(attachmentLocationsLink(*spec.attachmentLocations));
    if (spec.inputIndices)
        chain.push_back(inputIndicesLink(*spec.inputIndices, spec.depthInputIndex, spec.stencilInputIndex));

    s.command(createGraphicsPipelines, reply);
    s.u64(deviceId);
    s.u64(0);                                   // pipelineCache
    s.u32(1); s.arraySize(1);
    encodeHead(s, VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, chain);
    s.u32(spec.flags);
    if (spec.noStages) {
        s.u32(0); s.arraySize(0);
    } else {
        s.u32(1); s.arraySize(1);
        encodeShaderStage(s, spec.meshStage ? VK_SHADER_STAGE_MESH_BIT_EXT : VK_SHADER_STAGE_VERTEX_BIT,
            emptyVertexSpirv, emptyVertexSpirvWords, spec.specialization);
    }

    s.ptr(spec.vertexInput);
    if (spec.vertexInput) {
        Chain input;
        if (!spec.divisors.empty()) {
            const auto divisors = spec.divisors;
            input.push_back({VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO,
                [divisors](Stream& f) {
                    f.u32(static_cast<std::uint32_t>(divisors.size()));
                    if (encodeArraySize(f, "VkPipelineVertexInputDivisorStateCreateInfo.pVertexBindingDivisors",
                            divisors.size()))
                        for (const VertexDivisor& divisor : divisors) {
                            f.u32(divisor.binding); f.u32(divisor.divisor);
                        }
                }});
        }
        encodeHead(s, VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
            repeatedLast(input, spec.repeatDivisors));
        s.u32(0);                               // flags
        s.u32(static_cast<std::uint32_t>(spec.bindings.size()));
        if (encodeArraySize(s, "VkPipelineVertexInputStateCreateInfo.pVertexBindingDescriptions", spec.bindings.size()))
            for (const VertexBinding& binding : spec.bindings) {
                s.u32(binding.binding); s.u32(binding.stride); s.u32(binding.inputRate);
            }
        s.u32(static_cast<std::uint32_t>(spec.attributes.size()));
        if (encodeArraySize(s, "VkPipelineVertexInputStateCreateInfo.pVertexAttributeDescriptions", spec.attributes.size()))
            for (const VertexAttribute& attribute : spec.attributes) {
                s.u32(attribute.location); s.u32(attribute.binding);
                s.u32(VK_FORMAT_R32_SFLOAT); s.u32(attribute.offset);
            }
    }
    s.ptr(true);                                // pInputAssemblyState
    encodeHead(s, VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
    s.u32(0); s.u32(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST); s.u32(VK_FALSE);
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
    s.ptr(true);                                // pRasterizationState
    encodeHead(s, VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    s.u32(0); s.u32(VK_FALSE); s.u32(spec.rasterizerDiscard ? VK_TRUE : VK_FALSE);
    s.u32(VK_POLYGON_MODE_FILL); s.u32(VK_CULL_MODE_NONE);
    s.u32(VK_FRONT_FACE_COUNTER_CLOCKWISE); s.u32(VK_FALSE);
    s.f32(0.0F); s.f32(0.0F); s.f32(0.0F); s.f32(1.0F);
    s.ptr(spec.multisample);
    if (spec.multisample) {
        encodeHead(s, VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
        s.u32(0); s.u32(VK_SAMPLE_COUNT_1_BIT); s.u32(VK_FALSE); s.f32(0.0F);
        s.arraySize(0);                         // no sample mask
        s.u32(VK_FALSE); s.u32(VK_FALSE);
    }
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
        encodeHead(s, VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            repeatedLast(blend, spec.repeatColorWrite));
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
    s.u64(spec.renderPass);
    s.u32(spec.subpass);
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

// A ray generation shader whose main does nothing.
inline constexpr std::uint32_t emptyRayGenerationSpirv[] = {
    0x07230203, 0x00010400, 0, 5, 0,   // SPIR-V 1.4, ids below 5
    0x00020011, 4479,                  // OpCapability RayTracingKHR
    0x0006000a, 0x5f565053, 0x5f52484b, 0x5f796172, 0x63617274, 0x00676e69,
                                       // OpExtension "SPV_KHR_ray_tracing"
    0x0003000e, 0, 1,                  // OpMemoryModel Logical GLSL450
    0x0005000f, 5313, 4, 0x6e69616d, 0, // OpEntryPoint RayGenerationKHR %4 "main"
    0x00020013, 2,                     // %2 = OpTypeVoid
    0x00030021, 3, 2,                  // %3 = OpTypeFunction %2
    0x00050036, 2, 4, 0, 3,            // %4 = OpFunction %2 None %3
    0x000200f8, 1,                     // %1 = OpLabel
    0x000100fd,                        // OpReturn
    0x00010038,                        // OpFunctionEnd
};
inline constexpr std::size_t emptyRayGenerationSpirvWords = sizeof(emptyRayGenerationSpirv) / 4;

// A ray tracing pipeline of one general group, whose one stage has this
// specialization.
inline void encodeCreateRayTracingPipeline(Stream& s, std::uint64_t deviceId,
    const SpecializationSpec& spec, std::uint64_t layout, std::uint64_t id, bool reply = false)
{
    s.command(createRayTracingPipelinesKHR, reply);
    s.u64(deviceId);
    s.u64(0);                                   // deferredOperation
    s.u64(0);                                   // pipelineCache
    s.u32(1); s.arraySize(1);
    encodeHead(s, VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR);
    s.u32(0);                                   // flags
    s.u32(1); s.arraySize(1);
    encodeShaderStage(s, VK_SHADER_STAGE_RAYGEN_BIT_KHR, emptyRayGenerationSpirv,
        emptyRayGenerationSpirvWords, spec);
    s.u32(1); s.arraySize(1);
    encodeHead(s, VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR);
    s.u32(VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR);
    s.u32(0);                                   // generalShader
    s.u32(VK_SHADER_UNUSED_KHR); s.u32(VK_SHADER_UNUSED_KHR); s.u32(VK_SHADER_UNUSED_KHR);
    s.ptr(false);                               // pShaderGroupCaptureReplayHandle
    s.u32(1);                                   // maxPipelineRayRecursionDepth
    s.ptr(false); s.ptr(false); s.ptr(false);   // library info, interface, dynamic state
    s.u64(layout);
    s.u64(0); s.u32(0xffffffffU);               // base pipeline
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
    // A VkSubpassDescriptionDepthStencilResolve naming this attachment (version
    // 2 only), and a VkFragmentShadingRateAttachmentInfoKHR naming this one.
    std::optional<std::uint32_t> depthResolve;
    std::optional<std::uint32_t> shadingRate;
    // The shading rate structure that names no attachment.
    bool shadingRateNone = false;
    // The depth and stencil resolve, twice.
    bool repeatDepthResolve = false;
    // The views of the subpass (the multiview structure of a version 1 pass names them by subpass).
    std::uint32_t viewMask = 0;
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
    // The multiview structure, twice.
    bool repeatMultiview = false;
    // The correlation masks of the multiview structure (version 1) and the
    // correlated view masks of the pass (version 2): this many, all empty.
    std::uint32_t correlationMasks = 0;
    // The format and the sample count of each attachment, where they are not
    // the colour format and one sample.
    std::vector<VkFormat> formats;
    std::vector<VkSampleCountFlagBits> samples;
};

inline void encodeAttachmentReferences(Stream& s, const std::vector<std::uint32_t>& refs,
    bool version2, const char* field = "")
{
    if (!encodeArraySize(s, field, refs.size()))
        return;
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
        Chain resolveChain = {{VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE,
            [resolve](Stream& f) {
                f.u32(VK_RESOLVE_MODE_SAMPLE_ZERO_BIT); f.u32(VK_RESOLVE_MODE_NONE);
                f.ptr(true);
                encodeHead(f, VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2);
                f.u32(resolve); f.u32(VK_IMAGE_LAYOUT_GENERAL);
                f.u32(VK_IMAGE_ASPECT_DEPTH_BIT);
            }}};
        for (const Link& link : repeatedLast(resolveChain, subpass.repeatDepthResolve))
            chain.push_back(link);
    }
    if (version2 && subpass.shadingRate) {
        const std::uint32_t attachment = *subpass.shadingRate;
        chain.push_back({VK_STRUCTURE_TYPE_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR,
            [attachment](Stream& f) {
                f.ptr(true);
                encodeHead(f, VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2);
                f.u32(attachment); f.u32(VK_IMAGE_LAYOUT_GENERAL);
                f.u32(VK_IMAGE_ASPECT_COLOR_BIT);
                f.u32(8); f.u32(8);             // the texel size
            }});
    } else if (version2 && subpass.shadingRateNone) {
        chain.push_back({VK_STRUCTURE_TYPE_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR,
            [](Stream& f) {
                f.ptr(false);
                f.u32(0); f.u32(0);             // the texel size
            }});
    }
    if (version2)
        encodeHead(s, VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2, chain);
    s.u32(0);                                   // flags
    s.u32(VK_PIPELINE_BIND_POINT_GRAPHICS);
    if (version2)
        s.u32(subpass.viewMask);
    s.u32(static_cast<std::uint32_t>(subpass.inputs.size()));
    encodeAttachmentReferences(s, subpass.inputs, version2,
        version2 ? "VkSubpassDescription2.pInputAttachments" : "VkSubpassDescription.pInputAttachments");
    s.u32(static_cast<std::uint32_t>(subpass.colors.size()));
    encodeAttachmentReferences(s, subpass.colors, version2,
        version2 ? "VkSubpassDescription2.pColorAttachments" : "VkSubpassDescription.pColorAttachments");
    encodeAttachmentReferences(s, subpass.resolves, version2);
    s.ptr(subpass.depth.has_value());
    if (subpass.depth) {
        if (version2)
            encodeHead(s, VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2);
        s.u32(*subpass.depth); s.u32(VK_IMAGE_LAYOUT_GENERAL);
        if (version2)
            s.u32(VK_IMAGE_ASPECT_DEPTH_BIT);
    }
    encodeCountedU32(s, subpass.preserves, false,
        version2 ? "VkSubpassDescription2.pPreserveAttachments" : "VkSubpassDescription.pPreserveAttachments");
}

inline void encodeCreateRenderPass(Stream& s, std::uint64_t deviceId, const RenderPassSpec& spec,
    bool version2, std::uint64_t id, bool reply = false)
{
    Chain chain;
    if (!version2 && spec.multiview) {
        const std::uint32_t subpasses = spec.multiview->first;
        const std::uint32_t dependencies = spec.multiview->second;
        const std::uint32_t correlations = spec.correlationMasks;
        std::vector<std::uint32_t> masks;
        for (const SubpassSpec& subpass : spec.subpasses)
            masks.push_back(subpass.viewMask);
        Chain multiview = {{VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO,
            [subpasses, dependencies, correlations, masks](Stream& f) {
                f.u32(subpasses);
                if (encodeArraySize(f, "VkRenderPassMultiviewCreateInfo.pViewMasks", subpasses))
                    for (std::uint32_t i = 0; i < subpasses; ++i)
                        f.u32(i < masks.size() ? masks[i] : 0);
                f.u32(dependencies);
                if (encodeArraySize(f, "VkRenderPassMultiviewCreateInfo.pViewOffsets", dependencies))
                    for (std::uint32_t i = 0; i < dependencies; ++i)
                        f.u32(0);
                f.u32(correlations);
                if (encodeArraySize(f, "VkRenderPassMultiviewCreateInfo.pCorrelationMasks", correlations))
                    for (std::uint32_t i = 0; i < correlations; ++i)
                        f.u32(0);
            }}};
        for (const Link& link : repeatedLast(multiview, spec.repeatMultiview))
            chain.push_back(link);
    }
    if (!version2 && spec.aspect) {
        const std::uint32_t subpass = spec.aspect->first;
        const std::uint32_t index = spec.aspect->second;
        chain.push_back({VK_STRUCTURE_TYPE_RENDER_PASS_INPUT_ATTACHMENT_ASPECT_CREATE_INFO,
            [subpass, index](Stream& f) {
                f.u32(1);
                if (encodeArraySize(f, "VkRenderPassInputAttachmentAspectCreateInfo.pAspectReferences", 1)) {
                    f.u32(subpass); f.u32(index); f.u32(VK_IMAGE_ASPECT_COLOR_BIT);
                }
            }});
    }

    s.command(version2 ? createRenderPass2 : createRenderPass, reply);
    s.u64(deviceId);
    s.ptr(true);
    encodeHead(s, version2 ? VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2
                           : VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, chain);
    s.u32(0);                                   // flags
    s.u32(spec.attachments);
    if (encodeArraySize(s, version2 ? "VkRenderPassCreateInfo2.pAttachments" : "VkRenderPassCreateInfo.pAttachments",
            spec.attachments))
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
    if (encodeArraySize(s, version2 ? "VkRenderPassCreateInfo2.pSubpasses" : "VkRenderPassCreateInfo.pSubpasses",
            spec.subpasses.size()))
        for (const SubpassSpec& subpass : spec.subpasses)
            encodeSubpass(s, subpass, version2);
    s.u32(static_cast<std::uint32_t>(spec.dependencies.size()));
    if (encodeArraySize(s, version2 ? "VkRenderPassCreateInfo2.pDependencies" : "VkRenderPassCreateInfo.pDependencies",
            spec.dependencies.size()))
        for (const DependencySpec& dependency : spec.dependencies) {
            if (version2)
                encodeHead(s, VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2);
            s.u32(dependency.src); s.u32(dependency.dst);
            s.u32(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT); s.u32(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
            s.u32(0); s.u32(0);
            s.u32(dependency.flags);
            if (version2)
                s.u32(0);                       // viewOffset
        }
    if (version2) {
        s.u32(spec.correlationMasks);
        if (encodeArraySize(s, "VkRenderPassCreateInfo2.pCorrelatedViewMasks", spec.correlationMasks))
            for (std::uint32_t i = 0; i < spec.correlationMasks; ++i)
                s.u32(0);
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
    // A VkImageViewSlicedCreateInfoEXT of these slices, which may be twice.
    std::optional<std::pair<std::uint32_t, std::uint32_t>> sliced;
    bool repeatSliced = false;
    // A VkSamplerYcbcrConversionInfo of this conversion, when it is not 0.
    std::uint64_t conversion = 0;
};

inline void encodeCreateImageView(Stream& s, std::uint64_t deviceId, std::uint64_t image,
    const ViewSpec& spec, std::uint64_t id, bool reply = false)
{
    Chain chain;
    if (spec.sliced) {
        const std::uint32_t offset = spec.sliced->first;
        const std::uint32_t count = spec.sliced->second;
        chain.push_back({VK_STRUCTURE_TYPE_IMAGE_VIEW_SLICED_CREATE_INFO_EXT,
            [offset, count](Stream& f) { f.u32(offset); f.u32(count); }});
    }
    if (spec.conversion) {
        const std::uint64_t conversion = spec.conversion;
        chain.push_back({VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO,
            [conversion](Stream& f) { f.u64(conversion); }});
    }
    s.command(createImageView, reply);
    s.u64(deviceId);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, repeatedLast(chain, spec.repeatSliced));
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
// sizes, and strides when `stride` is given) and vkCmdBindVertexBuffers3KHR (3,
// which binds device address ranges, of the null address, and sets the stride
// of each when `stride` is given and `setStride` is true) of `count` bindings
// from `first`, all of the one buffer.
inline void encodeBindVertexBuffers(Stream& s, std::uint64_t commandBuffer, int form,
    std::uint32_t first, std::uint32_t count, std::uint64_t buffer,
    std::optional<std::uint64_t> stride = std::nullopt, bool setStride = true)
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
            s.u32(stride && setStride ? VK_TRUE : VK_FALSE);
            s.u64(0); s.u64(0); s.u64(stride.value_or(0));  // the address range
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
        s.arraySize(stride ? count : 0);        // strides
        if (stride) {
            for (std::uint32_t i = 0; i < count; ++i)
                s.u64(*stride);
        }
    }
}

// vkCmdBindDescriptorSets (version 1) or vkCmdBindDescriptorSets2 of these sets
// from the set `first`, to the graphics bind point, with no dynamic offsets.
inline void encodeBindDescriptorSets(Stream& s, std::uint64_t commandBuffer, bool version2,
    std::uint64_t layout, std::uint32_t first, const std::vector<std::uint64_t>& sets,
    std::uint32_t dynamicOffsets = 0, bool offsetsAbsent = false)
{
    s.command(version2 ? cmdBindDescriptorSets2 : cmdBindDescriptorSets);
    s.u64(commandBuffer);
    if (version2) {
        s.ptr(true);
        encodeHead(s, VK_STRUCTURE_TYPE_BIND_DESCRIPTOR_SETS_INFO);
        s.u32(VK_SHADER_STAGE_VERTEX_BIT);
    } else {
        s.u32(VK_PIPELINE_BIND_POINT_GRAPHICS);
    }
    s.u64(layout);
    s.u32(first);
    s.u32(static_cast<std::uint32_t>(sets.size()));
    s.arraySize(sets.size());
    for (const std::uint64_t set : sets)
        s.u64(set);
    s.u32(dynamicOffsets);
    // The offsets, all zero, or the array left out whatever the count says.
    s.arraySize(offsetsAbsent ? 0 : dynamicOffsets);
    for (std::uint32_t i = 0; !offsetsAbsent && i < dynamicOffsets; ++i)
        s.u32(0);
}

// vkCmdPushDescriptorSet (version 1) or vkCmdPushDescriptorSet2 of one write of
// the first 256 bytes of the buffer to the uniform buffer at binding 0 of the
// set, to the graphics bind point.
inline void encodePushDescriptorSet(Stream& s, std::uint64_t commandBuffer, bool version2,
    std::uint64_t layout, std::uint32_t set, std::uint64_t buffer)
{
    s.command(version2 ? cmdPushDescriptorSet2 : cmdPushDescriptorSet);
    s.u64(commandBuffer);
    if (version2) {
        s.ptr(true);
        encodeHead(s, VK_STRUCTURE_TYPE_PUSH_DESCRIPTOR_SET_INFO);
        s.u32(VK_SHADER_STAGE_VERTEX_BIT);
    } else {
        s.u32(VK_PIPELINE_BIND_POINT_GRAPHICS);
    }
    s.u64(layout);
    s.u32(set);
    s.u32(1); s.arraySize(1);
    encodeHead(s, VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
    s.u64(0);                                   // dstSet, which a push ignores
    s.u32(0); s.u32(0);                         // binding and array element
    s.u32(1);                                   // descriptorCount
    s.u32(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
    s.arraySize(0);                             // pImageInfo
    s.arraySize(1);                             // pBufferInfo
    s.u64(buffer); s.u64(0); s.u64(256);
    s.arraySize(0);                             // pTexelBufferView
}

// One VkWriteDescriptorSet. The array of the type is the one a valid write
// carries; `arrays` names how many elements each of the three arrays holds, the
// count of the write being independent of them, so that a row can send a write
// with the array of its type absent.
struct WriteSpec {
    std::uint64_t set = 0;
    std::uint32_t binding = 0;
    std::uint32_t element = 0;
    std::uint32_t count = 1;
    VkDescriptorType type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    // What the write names: a buffer, an image view, a texel buffer view.
    std::uint64_t object = 0;
    // The array of the type is absent.
    bool absent = false;
    // A VkWriteDescriptorSetInlineUniformBlock of this many bytes (a multiple
    // of four), with the data absent when `inlineAbsent` says so.
    std::optional<std::uint32_t> inlineBytes;
    bool inlineAbsent = false;
    // The inline structure of the chain, twice.
    bool inlineRepeated = false;
    // A VkWriteDescriptorSetAccelerationStructureKHR naming these structures,
    // twice when `structuresRepeated` says so.
    std::optional<std::vector<std::uint64_t>> structures;
    bool structuresRepeated = false;
};

inline bool isImageDescriptor(VkDescriptorType type)
{
    return type == VK_DESCRIPTOR_TYPE_SAMPLER || type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
        type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
        type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
}

inline void encodeWriteDescriptorSet(Stream& s, const WriteSpec& write)
{
    Chain chain;
    if (write.inlineBytes) {
        const std::uint32_t bytes = *write.inlineBytes;
        const bool absent = write.inlineAbsent;
        chain.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK, [bytes, absent](Stream& f) {
            f.u32(bytes);
            if (absent) {
                f.arraySize(0);
                return;
            }
            f.arraySize(bytes);
            const std::vector<std::uint8_t> data(bytes, 0);
            f.blob(data.data(), data.size());
        }});
    }
    if (write.structures) {
        const std::vector<std::uint64_t> structures = *write.structures;
        chain.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR, [structures](Stream& f) {
            f.u32(static_cast<std::uint32_t>(structures.size()));
            f.arraySize(structures.size());
            for (const std::uint64_t structure : structures)
                f.u64(structure);
        }});
    }
    if (write.inlineRepeated || write.structuresRepeated)
        chain = repeatedLast(chain, true);
    encodeHead(s, VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, chain);
    s.u64(write.set);
    s.u32(write.binding); s.u32(write.element);
    s.u32(write.count);
    s.u32(write.type);
    const bool images = isImageDescriptor(write.type);
    const bool texels = write.type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||
        write.type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
    const bool buffers = write.type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
        write.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
        write.type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
        write.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
    // pImageInfo
    if (images && !write.absent) {
        s.arraySize(write.count);
        for (std::uint32_t i = 0; i < write.count; ++i) {
            s.u64(0); s.u64(write.object); s.u32(VK_IMAGE_LAYOUT_GENERAL);
        }
    } else {
        s.arraySize(0);
    }
    // pBufferInfo
    if (buffers && !write.absent) {
        s.arraySize(write.count);
        for (std::uint32_t i = 0; i < write.count; ++i) {
            s.u64(write.object); s.u64(0); s.u64(256);
        }
    } else {
        s.arraySize(0);
    }
    // pTexelBufferView
    if (texels && !write.absent) {
        s.arraySize(write.count);
        for (std::uint32_t i = 0; i < write.count; ++i)
            s.u64(write.object);
    } else {
        s.arraySize(0);
    }
}

// vkCmdPushDescriptorSet (version 1) or vkCmdPushDescriptorSet2 of these writes
// to the set `set` of the layout, to the graphics bind point.
inline void encodePushDescriptorWrites(Stream& s, std::uint64_t commandBuffer, bool version2,
    std::uint64_t layout, std::uint32_t set, const std::vector<WriteSpec>& writes)
{
    s.command(version2 ? cmdPushDescriptorSet2 : cmdPushDescriptorSet);
    s.u64(commandBuffer);
    if (version2) {
        s.ptr(true);
        encodeHead(s, VK_STRUCTURE_TYPE_PUSH_DESCRIPTOR_SET_INFO);
        s.u32(VK_SHADER_STAGE_VERTEX_BIT);
    } else {
        s.u32(VK_PIPELINE_BIND_POINT_GRAPHICS);
    }
    s.u64(layout);
    s.u32(set);
    s.u32(static_cast<std::uint32_t>(writes.size()));
    s.arraySize(writes.size());
    for (const WriteSpec& write : writes)
        encodeWriteDescriptorSet(s, write);
}

// One VkCopyDescriptorSet.
struct CopySpec {
    std::uint64_t srcSet = 0;
    std::uint32_t srcBinding = 0;
    std::uint32_t srcElement = 0;
    std::uint64_t dstSet = 0;
    std::uint32_t dstBinding = 0;
    std::uint32_t dstElement = 0;
    std::uint32_t count = 1;
};

// vkUpdateDescriptorSets of these writes and copies.
inline void encodeUpdateDescriptorSets(Stream& s, std::uint64_t deviceId,
    const std::vector<WriteSpec>& writes, const std::vector<CopySpec>& copies = {},
    bool copiesAbsent = false)
{
    s.command(updateDescriptorSets);
    s.u64(deviceId);
    s.u32(static_cast<std::uint32_t>(writes.size()));
    s.arraySize(writes.size());
    for (const WriteSpec& write : writes)
        encodeWriteDescriptorSet(s, write);
    s.u32(static_cast<std::uint32_t>(copies.size()));
    // The copies, or the array left out whatever the count says.
    s.arraySize(copiesAbsent ? 0 : copies.size());
    for (const CopySpec& copy : copiesAbsent ? std::vector<CopySpec> {} : copies) {
        encodeHead(s, VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET);
        s.u64(copy.srcSet); s.u32(copy.srcBinding); s.u32(copy.srcElement);
        s.u64(copy.dstSet); s.u32(copy.dstBinding); s.u32(copy.dstElement);
        s.u32(copy.count);
    }
}

// A view of the whole of the buffer, as a texel buffer of one float.
inline void encodeCreateBufferView(Stream& s, std::uint64_t deviceId, std::uint64_t buffer, std::uint64_t id)
{
    s.command(createBufferView);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO); s.u64(0);
    s.u32(0); s.u64(buffer);
    s.u32(VK_FORMAT_R32_SFLOAT); s.u64(0); s.u64(256);
    s.ptr(false);
    s.ptr(true); s.u64(id);
}

inline void encodeResetDescriptorPool(Stream& s, std::uint64_t deviceId, std::uint64_t pool)
{
    s.command(resetDescriptorPool);
    s.u64(deviceId); s.u64(pool);
    s.u32(0);
}

inline void encodeDestroy(Stream& s, Cmd command, std::uint64_t deviceId, std::uint64_t object)
{
    s.command(command);
    s.u64(deviceId); s.u64(object);
    s.ptr(false);                               // pAllocator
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
    if (encodeArraySize(s, "vkCmdSetVertexInputEXT.pVertexBindingDescriptions", spec.bindings.size()))
        for (const VertexBinding& binding : spec.bindings) {
            encodeHead(s, VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT);
            s.u32(binding.binding); s.u32(binding.stride);
            s.u32(VK_VERTEX_INPUT_RATE_VERTEX); s.u32(1);
        }
    s.u32(static_cast<std::uint32_t>(spec.attributes.size()));
    if (encodeArraySize(s, "vkCmdSetVertexInputEXT.pVertexAttributeDescriptions", spec.attributes.size()))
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
    std::uint64_t depthView = 0;                // a depth attachment of this view, when not 0
    std::uint32_t viewMask = 0;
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
    s.u32(spec.viewMask);
    s.u32(spec.colorCount);
    s.arraySize(spec.colorCount);
    const auto attachment = [&s](std::uint64_t view) {
        encodeHead(s, VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        s.u64(view);
        s.u32(VK_IMAGE_LAYOUT_GENERAL);
        s.u32(VK_RESOLVE_MODE_NONE);
        s.u64(0);                               // resolveImageView
        s.u32(VK_IMAGE_LAYOUT_UNDEFINED);
        s.u32(VK_ATTACHMENT_LOAD_OP_CLEAR); s.u32(VK_ATTACHMENT_STORE_OP_STORE);
        encodeClearValue(s);
    };
    for (std::uint32_t i = 0; i < spec.colorCount; ++i)
        attachment(i == 0 ? spec.view : 0);
    s.ptr(spec.depthView != 0);                 // pDepthAttachment
    if (spec.depthView)
        attachment(spec.depthView);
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
    if (encodeArraySize(s, "vkCmdClearAttachments.pAttachments", attachments.size()))
        for (const ClearAttachment& attachment : attachments) {
            s.u32(attachment.aspects); s.u32(attachment.colorAttachment);
            encodeClearValue(s);
        }
    s.u32(static_cast<std::uint32_t>(rects.size()));
    if (encodeArraySize(s, "vkCmdClearAttachments.pRects", rects.size()))
        for (const ClearRect& rect : rects) {
            encodeRect(s, 16, 16);
            s.u32(rect.baseLayer); s.u32(rect.layerCount);
        }
}

inline void encodeSetAttachmentLocations(Stream& s, std::uint64_t commandBuffer,
    const std::vector<std::uint32_t>& locations, bool nullArray = false)
{
    s.command(cmdSetRenderingAttachmentLocations);
    s.u64(commandBuffer);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO);
    encodeCountedU32(s, locations, nullArray);
}

// The begin info of a command buffer: its usage flags, and the inheritance info
// that a secondary command buffer reads, when there is one.
struct BeginSpec {
    std::uint32_t flags = 0;
    bool inheritance = false;
    std::uint64_t renderPass = 0;
    // A VkCommandBufferInheritanceRenderingInfo of this many colour attachments
    // that have no format, and the structures of reading attachments back.
    std::optional<std::uint32_t> colorCount;
    std::optional<std::vector<std::uint32_t>> attachmentLocations;
    std::optional<std::vector<std::uint32_t>> inputIndices;
    // The last structure of the chain, twice.
    bool repeatLast = false;
    // The subpass the inheritance names, and the views of the inherited rendering.
    std::uint32_t subpass = 0;
    std::uint32_t viewMask = 0;
};

inline void encodeBeginCommandBuffer(Stream& s, std::uint64_t commandBuffer, const BeginSpec& spec,
    bool reply = false)
{
    Chain chain;
    if (spec.colorCount) {
        const std::uint32_t count = *spec.colorCount;
        const std::uint32_t viewMask = spec.viewMask;
        chain.push_back({VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO,
            [count, viewMask](Stream& f) {
                f.u32(0);                       // flags
                f.u32(viewMask);
                f.u32(count);
                f.arraySize(count);
                for (std::uint32_t i = 0; i < count; ++i)
                    f.u32(VK_FORMAT_UNDEFINED);
                f.u32(VK_FORMAT_UNDEFINED); f.u32(VK_FORMAT_UNDEFINED);
                f.u32(VK_SAMPLE_COUNT_1_BIT);
            }});
    }
    if (spec.attachmentLocations)
        chain.push_back(attachmentLocationsLink(*spec.attachmentLocations));
    if (spec.inputIndices)
        chain.push_back(inputIndicesLink(*spec.inputIndices, std::nullopt, std::nullopt));

    s.command(beginCommandBuffer, reply);
    s.u64(commandBuffer);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    s.u32(spec.flags);
    s.ptr(spec.inheritance);
    if (spec.inheritance) {
        encodeHead(s, VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
            repeatedLast(chain, spec.repeatLast));
        s.u64(spec.renderPass);
        s.u32(spec.subpass);
        s.u64(0);                               // framebuffer
        s.u32(VK_FALSE); s.u32(0); s.u32(0);    // occlusion queries and statistics
    }
}

inline void encodeSetInputAttachmentIndices(Stream& s, std::uint64_t commandBuffer,
    const std::vector<std::uint32_t>& colors, std::optional<std::uint32_t> depth,
    std::optional<std::uint32_t> stencil, bool nullArray = false)
{
    s.command(cmdSetRenderingInputAttachmentIndices);
    s.u64(commandBuffer);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO);
    encodeCountedU32(s, colors, nullArray);
    s.ptr(depth.has_value());
    if (depth)
        s.u32(*depth);
    s.ptr(stencil.has_value());
    if (stencil)
        s.u32(*stencil);
}

// The sample locations of a render pass begin: those of one attachment's initial
// locations and of one subpass's, when they are given.
struct SampleLocationsSpec {
    std::optional<std::uint32_t> attachment;
    std::optional<std::uint32_t> subpass;
    // The structure of the chain, twice.
    bool repeat = false;
};

// One sample at the middle of the pixel.
inline void encodeSampleLocationsInfo(Stream& f)
{
    encodeHead(f, VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT);
    f.u32(VK_SAMPLE_COUNT_1_BIT);
    f.u32(1); f.u32(1);                         // the grid
    f.u32(1); f.arraySize(1);
    f.f32(0.5F); f.f32(0.5F);
}

// vkCmdBeginRenderPass (version 1) or vkCmdBeginRenderPass2 of the pass and
// framebuffer, with a VkRenderPassSampleLocationsBeginInfoEXT of these sample
// locations.
inline void encodeBeginRenderPass(Stream& s, std::uint64_t commandBuffer, bool version2,
    std::uint64_t renderPass, std::uint64_t framebuffer, const SampleLocationsSpec& locations)
{
    s.command(version2 ? cmdBeginRenderPass2 : cmdBeginRenderPass);
    s.u64(commandBuffer);
    s.ptr(true);
    Chain chain;
    chain.push_back({VK_STRUCTURE_TYPE_RENDER_PASS_SAMPLE_LOCATIONS_BEGIN_INFO_EXT,
        [locations](Stream& f) {
            f.u32(locations.attachment ? 1 : 0);
            if (encodeArraySize(f, "VkRenderPassSampleLocationsBeginInfoEXT.pAttachmentInitialSampleLocations",
                    locations.attachment ? 1 : 0) && locations.attachment) {
                f.u32(*locations.attachment);
                encodeSampleLocationsInfo(f);
            }
            f.u32(locations.subpass ? 1 : 0); f.arraySize(locations.subpass ? 1 : 0);
            if (locations.subpass) {
                f.u32(*locations.subpass);
                encodeSampleLocationsInfo(f);
            }
        }});
    encodeHead(s, VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, repeatedLast(chain, locations.repeat));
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

// vkCmdBeginRenderPass (version 1) or vkCmdBeginRenderPass2 of the pass and framebuffer, and of nothing else.
inline void encodeBeginPass(Stream& s, std::uint64_t commandBuffer, bool version2, std::uint64_t renderPass,
    std::uint64_t framebuffer)
{
    s.command(version2 ? cmdBeginRenderPass2 : cmdBeginRenderPass);
    s.u64(commandBuffer);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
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

// ---------------------------------------------------------------- a pipeline cache

// A cache with no data of its own.
inline void encodeCreatePipelineCache(Stream& s, std::uint64_t deviceId, std::uint64_t id, bool reply = false)
{
    s.command(createPipelineCache, reply);
    s.u64(deviceId);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO);
    s.u32(0);                                   // flags
    s.u64(0);                                   // initialDataSize
    s.arraySize(0);                             // pInitialData
    s.ptr(false);
    s.ptr(true); s.u64(id);
}

// The size of the data of a cache: the call that gives no buffer.
inline void encodeGetPipelineCacheDataSize(Stream& s, std::uint64_t deviceId, std::uint64_t cache, bool reply = true)
{
    s.command(getPipelineCacheData, reply);
    s.u64(deviceId);
    s.u64(cache);
    s.ptr(true); s.u64(0);                      // pDataSize
    s.arraySize(0);                             // pData
}

// ---------------------------------------------------------------- queries and the subpasses of a render pass

struct QueryPoolSpec {
    VkQueryType type = VK_QUERY_TYPE_OCCLUSION;
    std::uint32_t count = 4;
    std::uint32_t statistics = 0;               // pipeline statistics, of a pool of that type
};

inline void encodeCreateQueryPool(Stream& s, std::uint64_t deviceId, const QueryPoolSpec& spec,
    std::uint64_t id, bool reply = false)
{
    s.command(createQueryPool, reply);
    s.u64(deviceId);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
    s.u32(0);                                   // flags
    s.u32(static_cast<std::uint32_t>(spec.type));
    s.u32(spec.count);
    s.u32(spec.statistics);
    s.ptr(false);
    s.ptr(true); s.u64(id);
}

// vkGetQueryPoolResults of `count` queries from `first`, into the `dataSize` bytes of the reply that the
// command is given.
inline void encodeGetQueryPoolResults(Stream& s, std::uint64_t deviceId, std::uint64_t pool, std::uint32_t first,
    std::uint32_t count, std::uint64_t dataSize, std::uint64_t stride, VkQueryResultFlags flags, bool reply = true)
{
    s.command(getQueryPoolResults, reply);
    s.u64(deviceId);
    s.u64(pool);
    s.u32(first); s.u32(count);
    s.u64(dataSize);
    s.arraySize(dataSize);
    s.u64(stride);
    s.u32(flags);
}

inline void encodeResetQueryPool(Stream& s, std::uint64_t deviceId, std::uint64_t pool, std::uint32_t first,
    std::uint32_t count)
{
    s.command(resetQueryPool);
    s.u64(deviceId);
    s.u64(pool);
    s.u32(first); s.u32(count);
}

inline void encodeBeginQuery(Stream& s, std::uint64_t commandBuffer, std::uint64_t pool, std::uint32_t query)
{
    s.command(cmdBeginQuery);
    s.u64(commandBuffer); s.u64(pool);
    s.u32(query); s.u32(0);
}

inline void encodeEndQuery(Stream& s, std::uint64_t commandBuffer, std::uint64_t pool, std::uint32_t query)
{
    s.command(cmdEndQuery);
    s.u64(commandBuffer); s.u64(pool);
    s.u32(query);
}

inline void encodeBeginQueryIndexed(Stream& s, std::uint64_t commandBuffer, std::uint64_t pool, std::uint32_t query,
    std::uint32_t index)
{
    s.command(cmdBeginQueryIndexedEXT);
    s.u64(commandBuffer); s.u64(pool);
    s.u32(query); s.u32(0); s.u32(index);
}

inline void encodeEndQueryIndexed(Stream& s, std::uint64_t commandBuffer, std::uint64_t pool, std::uint32_t query,
    std::uint32_t index)
{
    s.command(cmdEndQueryIndexedEXT);
    s.u64(commandBuffer); s.u64(pool);
    s.u32(query); s.u32(index);
}

inline void encodeResetQueries(Stream& s, std::uint64_t commandBuffer, std::uint64_t pool, std::uint32_t first,
    std::uint32_t count)
{
    s.command(cmdResetQueryPool);
    s.u64(commandBuffer); s.u64(pool);
    s.u32(first); s.u32(count);
}

// vkCmdWriteTimestamp (version 1) or vkCmdWriteTimestamp2 at the top of the pipe.
inline void encodeWriteTimestamp(Stream& s, std::uint64_t commandBuffer, bool version2, std::uint64_t pool,
    std::uint32_t query)
{
    if (version2) {
        s.command(cmdWriteTimestamp2);
        s.u64(commandBuffer);
        s.u64(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    } else {
        s.command(cmdWriteTimestamp);
        s.u64(commandBuffer);
        s.u32(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
    }
    s.u64(pool);
    s.u32(query);
}

inline void encodeCopyQueryPoolResults(Stream& s, std::uint64_t commandBuffer, std::uint64_t pool,
    std::uint32_t first, std::uint32_t count, std::uint64_t buffer, std::uint64_t offset, std::uint64_t stride,
    VkQueryResultFlags flags)
{
    s.command(cmdCopyQueryPoolResults);
    s.u64(commandBuffer); s.u64(pool);
    s.u32(first); s.u32(count);
    s.u64(buffer); s.u64(offset); s.u64(stride);
    s.u32(flags);
}

// The range of device addresses the results go to, and how they are written.
struct ToMemorySpec {
    std::uint64_t address = 0x1000;
    std::uint64_t size = 0x10000;
    std::uint64_t stride = 8;
    VkQueryResultFlags flags = VK_QUERY_RESULT_64_BIT;
};

// vkCmdCopyQueryPoolResultsToMemoryKHR of `count` queries from `first`, to a range of device addresses.
inline void encodeCopyQueryPoolResultsToMemory(Stream& s, std::uint64_t commandBuffer, std::uint64_t pool,
    std::uint32_t first, std::uint32_t count, const ToMemorySpec& range = {})
{
    s.command(cmdCopyQueryPoolResultsToMemoryKHR);
    s.u64(commandBuffer); s.u64(pool);
    s.u32(first); s.u32(count);
    s.ptr(true);
    s.u64(range.address); s.u64(range.size); s.u64(range.stride);
    s.u32(0);                                   // the address flags
    s.u32(range.flags);
}

// vkCmdWriteAccelerationStructuresPropertiesKHR of `count` structures, each the one handle given.
inline void encodeWriteAccelerationStructureProperties(Stream& s, std::uint64_t commandBuffer, std::uint64_t structure,
    std::uint32_t count, std::uint32_t queryType, std::uint64_t pool, std::uint32_t first)
{
    s.command(cmdWriteAccelerationStructuresPropertiesKHR);
    s.u64(commandBuffer);
    s.u32(count);
    s.arraySize(count);
    for (std::uint32_t i = 0; i < count; ++i)
        s.u64(structure);
    s.u32(queryType);
    s.u64(pool);
    s.u32(first);
}

// vkCmdNextSubpass (version 1) or vkCmdNextSubpass2.
inline void encodeNextSubpass(Stream& s, std::uint64_t commandBuffer, bool version2)
{
    s.command(version2 ? cmdNextSubpass2 : cmdNextSubpass);
    s.u64(commandBuffer);
    if (version2) {
        s.ptr(true);
        encodeHead(s, VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO);
        s.u32(VK_SUBPASS_CONTENTS_INLINE);
        s.ptr(true);
        encodeHead(s, VK_STRUCTURE_TYPE_SUBPASS_END_INFO);
    } else {
        s.u32(VK_SUBPASS_CONTENTS_INLINE);
    }
}

// vkCmdEndRenderPass (version 1) or vkCmdEndRenderPass2.
inline void encodeEndRenderPass(Stream& s, std::uint64_t commandBuffer, bool version2)
{
    s.command(version2 ? cmdEndRenderPass2 : cmdEndRenderPass);
    s.u64(commandBuffer);
    if (version2) {
        s.ptr(true);
        encodeHead(s, VK_STRUCTURE_TYPE_SUBPASS_END_INFO);
    }
}

inline void encodeEndRendering(Stream& s, std::uint64_t commandBuffer)
{
    s.command(cmdEndRendering);
    s.u64(commandBuffer);
}

// vkCmdEndRendering2KHR, with the end info the extension's command takes.
inline void encodeEndRendering2(Stream& s, std::uint64_t commandBuffer)
{
    s.command(cmdEndRendering2KHR);
    s.u64(commandBuffer);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_RENDERING_END_INFO_KHR);
}

// vkResetCommandBuffer, vkEndCommandBuffer and vkResetCommandPool.
inline void encodeResetCommandBuffer(Stream& s, std::uint64_t commandBuffer)
{
    s.command(resetCommandBuffer);
    s.u64(commandBuffer);
    s.u32(0);
}

inline void encodeEndCommandBuffer(Stream& s, std::uint64_t commandBuffer)
{
    s.command(endCommandBuffer);
    s.u64(commandBuffer);
}

inline void encodeResetCommandPool(Stream& s, std::uint64_t device, std::uint64_t pool)
{
    s.command(resetCommandPool);
    s.u64(device);
    s.u64(pool);
    s.u32(0);
}

// An acceleration structure of the buffer, which the layer reads nothing of.
inline void encodeCreateAccelerationStructure(Stream& s, std::uint64_t device, std::uint64_t buffer,
    std::uint64_t id)
{
    s.command(createAccelerationStructureKHR);
    s.u64(device);
    s.ptr(true);
    encodeHead(s, VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR);
    s.u32(0);                                   // flags
    s.u64(buffer); s.u64(0); s.u64(256);        // buffer, offset, size
    s.u32(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
    s.u64(0);                                   // device address
    s.ptr(false);
    s.ptr(true); s.u64(id);
}

} // namespace uml::gpu::testing::venus
