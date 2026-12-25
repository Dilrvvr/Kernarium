// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uml::gpu {

/*
 * A recording of the graphics pipelines that the system programs of one
 * Android release draw: the GLSL sources and the fixed state of each draw, as
 * the host's GL saw them. It holds no application content. It is text, one
 * JSON object per line:
 *
 *   {"H":<format>,"release":<release id>}        the first line
 *   {"S":<hash>,"stage":"v|c|e|g|f","glsl":...}  a shader source
 *   {"P":<key>,"sep":...,"stages":{...},...}     a pipeline, in draw order
 *
 * A recording is replayed only for the release it names. A line that is not
 * one of these, or that names a shader the file does not have, is left out and
 * counted.
 */
inline constexpr int kPipelineRecordingFormat = 1;

/* The stages of a program, in the order a pipeline lists them. */
inline constexpr std::size_t kRecordedStages = 5;
inline constexpr std::array<std::string_view, kRecordedStages> kRecordedStageNames{
    "v", "c", "e", "g", "f"};
/* The capabilities whose state a pipeline records, one bit each. */
inline constexpr std::size_t kRecordedCapabilities = 30;
inline constexpr std::size_t kRecordedDrawBuffers = 8;

/* What a recording may hold at most; anything past it is left out. */
inline constexpr std::size_t kMaximumRecordingBytes = 16U << 20U;
inline constexpr std::size_t kMaximumRecordingLineBytes = 1U << 20U;
inline constexpr std::size_t kMaximumRecordedSources = 4096;
inline constexpr std::size_t kMaximumRecordedPipelines = 4096;

struct RecordedAttachment {
    std::uint32_t format{};
    std::int32_t samples{};
    std::uint32_t target{};
    std::int32_t layer{};

    bool operator==(const RecordedAttachment&) const = default;
};

struct RecordedBlend {
    bool enabled{};
    /* Source and destination of colour, of alpha, then the two equations. */
    std::array<std::uint32_t, 6> factors{};
    std::uint8_t writeMask{};
};

struct RecordedStencil {
    std::uint32_t function{};
    std::int32_t reference{};
    std::uint32_t valueMask{};
    std::uint32_t fail{};
    std::uint32_t depthFail{};
    std::uint32_t depthPass{};
    std::uint32_t writeMask{};
};

struct RecordedRaster {
    std::uint32_t cullFace{};
    std::uint32_t frontFace{};
    std::uint32_t polygonMode{};
    std::uint32_t provokingVertex{};
    std::uint32_t clipOrigin{};
    std::uint32_t clipDepth{};
    std::uint32_t logicOp{};
    float offsetFactor{};
    float offsetUnits{};
    float lineWidth{};
    float minimumSampleShading{};
};

struct RecordedVertexAttribute {
    std::uint32_t index{};
    std::int32_t size{};
    std::uint32_t type{};
    bool normalized{};
    bool integer{};
    std::uint32_t offset{};
    std::uint32_t binding{};
};

struct RecordedVertexBinding {
    std::uint32_t binding{};
    std::int32_t stride{};
    std::uint32_t divisor{};
};

struct RecordedPipeline {
    std::string key;
    /* Indices into PipelineRecording::sources; -1 for a stage the program
     * does not have. */
    std::array<std::int32_t, kRecordedStages> stages{-1, -1, -1, -1, -1};
    bool separable{};
    std::uint32_t vertexAttributeMask{};
    bool dualSource{};
    std::vector<std::int32_t> fragmentOutputs;
    std::uint32_t mode{};
    std::int32_t patchVertices{};
    bool framebufferSrgb{};
    std::array<std::uint32_t, kRecordedDrawBuffers> drawBuffers{};
    std::array<std::optional<RecordedAttachment>, kRecordedDrawBuffers> color;
    std::optional<RecordedAttachment> depth;
    std::optional<RecordedAttachment> stencil;
    std::array<RecordedBlend, kRecordedDrawBuffers> blend{};
    std::uint32_t capabilities{};
    RecordedRaster raster;
    std::uint32_t depthFunction{};
    bool depthMask{};
    RecordedStencil front;
    RecordedStencil back;
    std::vector<RecordedVertexAttribute> attributes;
    std::vector<RecordedVertexBinding> bindings;
};

struct PipelineRecording {
    std::vector<std::string> sources;
    std::vector<RecordedPipeline> pipelines;
    std::size_t damagedLines{};
};

/* Nothing when `text` is not a recording of this format for `releaseId`: it
 * has nothing to replay. */
[[nodiscard]] std::optional<PipelineRecording> parsePipelineRecording(
    std::string_view text, std::string_view releaseId) noexcept;

} // namespace uml::gpu
