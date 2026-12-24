// SPDX-License-Identifier: GPL-2.0-or-later

#include "pipeline_recording.hpp"

#import <Foundation/Foundation.h>

#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <utility>

namespace uml::gpu {
namespace {

/* The strides and offsets a replayed draw's vertex buffer covers. */
constexpr long long kMaximumVertexStride = 2048;
constexpr long long kMaximumPatchVertices = 32;
constexpr long long kMaximumLayer = 63;
constexpr long long kMaximumSamples = 16;
constexpr long long kMaximumUint32 = std::numeric_limits<std::uint32_t>::max();
constexpr long long kMinimumInt32 = std::numeric_limits<std::int32_t>::min();
constexpr long long kMaximumInt32 = std::numeric_limits<std::int32_t>::max();

bool isNumber(id value) noexcept {
    return [value isKindOfClass:NSNumber.class] &&
        CFGetTypeID((__bridge CFTypeRef)value) != CFBooleanGetTypeID();
}

/* A whole number in [low, high] into `out`. */
template <typename T> bool integer(id value, long long low, long long high, T& out) noexcept {
    if (!isNumber(value))
        return false;
    const double number = [value doubleValue];
    if (!(number >= static_cast<double>(low) && number <= static_cast<double>(high)) ||
        number != std::floor(number))
        return false;
    out = static_cast<T>(static_cast<long long>(number));
    return true;
}

bool flag(id value, bool& out) noexcept {
    int number = 0;
    if (!integer(value, 0, 1, number))
        return false;
    out = number != 0;
    return true;
}

bool enumerant(id value, std::uint32_t& out) noexcept {
    return integer(value, 0, 0xffff, out);
}

/* Masks are written as the signed words GL returns them as. */
bool mask(id value, std::uint32_t& out) noexcept {
    long long number = 0;
    if (!integer(value, kMinimumInt32, kMaximumUint32, number))
        return false;
    out = static_cast<std::uint32_t>(number);
    return true;
}

bool real(id value, float& out) noexcept {
    if (!isNumber(value))
        return false;
    out = [value floatValue];
    return std::isfinite(out);
}

NSArray* array(id value, NSUInteger count) noexcept {
    if (![value isKindOfClass:NSArray.class] || [value count] != count)
        return nil;
    return value;
}

std::optional<std::string> text(id value, std::size_t maximum) {
    if (![value isKindOfClass:NSString.class])
        return std::nullopt;
    const char* bytes = [value UTF8String];
    if (bytes == nullptr)
        return std::nullopt;
    std::string result(bytes);
    if (result.empty() || result.size() > maximum)
        return std::nullopt;
    return result;
}

bool attachment(id value, std::optional<RecordedAttachment>& out) noexcept {
    out.reset();
    if (value == nil || value == NSNull.null)
        return true;
    if (![value isKindOfClass:NSDictionary.class])
        return false;
    RecordedAttachment result;
    if (!enumerant(value[@"fmt"], result.format) ||
        !integer(value[@"smp"], 0, kMaximumSamples, result.samples) ||
        !enumerant(value[@"tgt"], result.target) ||
        !integer(value[@"layer"], 0, kMaximumLayer, result.layer))
        return false;
    out = result;
    return true;
}

bool stencil(NSArray* values, NSUInteger first, RecordedStencil& out) noexcept {
    return enumerant(values[first], out.function) &&
        integer(values[first + 1], kMinimumInt32, kMaximumInt32, out.reference) &&
        mask(values[first + 2], out.valueMask) && enumerant(values[first + 3], out.fail) &&
        enumerant(values[first + 4], out.depthFail) &&
        enumerant(values[first + 5], out.depthPass) && mask(values[first + 6], out.writeMask);
}

bool state(NSDictionary* line, RecordedPipeline& out) noexcept {
    NSArray* draw = array(line[@"draw"], kRecordedDrawBuffers);
    NSArray* color = array(line[@"color"], kRecordedDrawBuffers);
    NSArray* blend = array(line[@"blend"], kRecordedDrawBuffers);
    NSArray* raster = array(line[@"rs"], 12);
    NSArray* depth = array(line[@"ds"], 16);
    NSDictionary* depthStencil = line[@"zs"];
    NSString* capabilities = line[@"caps"];
    if (draw == nil || color == nil || blend == nil || raster == nil || depth == nil ||
        ![depthStencil isKindOfClass:NSDictionary.class] ||
        ![capabilities isKindOfClass:NSString.class] ||
        capabilities.length != kRecordedCapabilities)
        return false;
    for (NSUInteger i = 0; i < kRecordedDrawBuffers; ++i) {
        NSArray* target = array(blend[i], 8);
        if (target == nil || !enumerant(draw[i], out.drawBuffers[i]) ||
            !attachment(color[i], out.color[i]) || !flag(target[0], out.blend[i].enabled) ||
            !integer(target[7], 0, 15, out.blend[i].writeMask))
            return false;
        for (NSUInteger factor = 0; factor < 6; ++factor) {
            if (!enumerant(target[factor + 1], out.blend[i].factors[factor]))
                return false;
        }
    }
    for (NSUInteger i = 0; i < kRecordedCapabilities; ++i) {
        const unichar bit = [capabilities characterAtIndex:i];
        if (bit != '0' && bit != '1')
            return false;
        if (bit == '1')
            out.capabilities |= 1U << i;
    }
    auto& r = out.raster;
    return attachment(depthStencil[@"d"], out.depth) &&
        attachment(depthStencil[@"s"], out.stencil) && enumerant(raster[0], r.cullFace) &&
        enumerant(raster[1], r.frontFace) && enumerant(raster[2], r.polygonMode) &&
        enumerant(raster[4], r.provokingVertex) && enumerant(raster[5], r.clipOrigin) &&
        enumerant(raster[6], r.clipDepth) && enumerant(raster[7], r.logicOp) &&
        real(raster[8], r.offsetFactor) && real(raster[9], r.offsetUnits) &&
        real(raster[10], r.lineWidth) && real(raster[11], r.minimumSampleShading) &&
        enumerant(depth[0], out.depthFunction) && flag(depth[1], out.depthMask) &&
        stencil(depth, 2, out.front) && stencil(depth, 9, out.back);
}

bool vertices(NSDictionary* line, RecordedPipeline& out) {
    NSArray* attributes = line[@"va"];
    NSArray* bindings = line[@"vb"];
    if (![attributes isKindOfClass:NSArray.class] || attributes.count > 16 ||
        ![bindings isKindOfClass:NSArray.class] || bindings.count > 16)
        return false;
    for (id entry in attributes) {
        NSArray* values = array(entry, 7);
        RecordedVertexAttribute attribute;
        if (values == nil || !integer(values[0], 0, 15, attribute.index) ||
            !integer(values[1], 1, 0xffff, attribute.size) ||
            !enumerant(values[2], attribute.type) || !flag(values[3], attribute.normalized) ||
            !flag(values[4], attribute.integer) ||
            !integer(values[5], 0, kMaximumVertexStride, attribute.offset) ||
            !integer(values[6], 0, 15, attribute.binding))
            return false;
        out.attributes.push_back(attribute);
    }
    for (id entry in bindings) {
        NSArray* values = array(entry, 3);
        RecordedVertexBinding binding;
        if (values == nil || !integer(values[0], 0, 15, binding.binding) ||
            !integer(values[1], 0, kMaximumVertexStride, binding.stride) ||
            !integer(values[2], 0, kMaximumInt32, binding.divisor))
            return false;
        out.bindings.push_back(binding);
    }
    return true;
}

struct Sources {
    /* A source's index and stage, by its hash. */
    std::map<std::string, std::pair<std::int32_t, std::size_t>> byHash;
};

bool program(NSDictionary* line, const Sources& sources, RecordedPipeline& out) {
    NSDictionary* stages = line[@"stages"];
    NSArray* outputs = line[@"fsout"];
    int count = 0;
    if (![stages isKindOfClass:NSDictionary.class] || !flag(line[@"sep"], out.separable) ||
        !mask(line[@"vattr"], out.vertexAttributeMask) || !flag(line[@"dual"], out.dualSource) ||
        !integer(line[@"nout"], 0, kRecordedDrawBuffers, count) ||
        !integer(line[@"mode"], 0, 14, out.mode) ||
        !integer(line[@"ppv"], 0, kMaximumPatchVertices, out.patchVertices) ||
        !flag(line[@"srgb"], out.framebufferSrgb) ||
        array(outputs, static_cast<NSUInteger>(count)) == nil)
        return false;
    for (id value in outputs) {
        std::int32_t location = 0;
        if (!integer(value, -1, kRecordedDrawBuffers - 1, location))
            return false;
        out.fragmentOutputs.push_back(location);
    }
    std::size_t listed = 0;
    for (std::size_t stage = 0; stage < kRecordedStages; ++stage) {
        id hash = stages[@(kRecordedStageNames[stage].data())];
        if (hash == nil)
            continue;
        const auto name = text(hash, 64);
        if (!name)
            return false;
        const auto found = sources.byHash.find(*name);
        if (found == sources.byHash.end() || found->second.second != stage)
            return false;
        out.stages[stage] = found->second.first;
        ++listed;
    }
    return listed == stages.count && out.stages[0] >= 0;
}

bool source(NSDictionary* line, Sources& sources, PipelineRecording& out) {
    const auto hash = text(line[@"S"], 64);
    const auto stage = text(line[@"stage"], 1);
    auto glsl = text(line[@"glsl"], kMaximumRecordingLineBytes);
    if (!hash || !stage || !glsl || out.sources.size() >= kMaximumRecordedSources)
        return false;
    for (std::size_t index = 0; index < kRecordedStages; ++index) {
        if (*stage != kRecordedStageNames[index])
            continue;
        const auto [entry, added] =
            sources.byHash.try_emplace(*hash, static_cast<std::int32_t>(out.sources.size()), index);
        if (added)
            out.sources.push_back(std::move(*glsl));
        return entry->second.second == index;
    }
    return false;
}

NSDictionary* object(std::string_view line) noexcept {
    if (line.size() > kMaximumRecordingLineBytes)
        return nil;
    NSData* data = [NSData dataWithBytesNoCopy:const_cast<char*>(line.data())
                                        length:line.size()
                                  freeWhenDone:NO];
    id value = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    return [value isKindOfClass:NSDictionary.class] ? value : nil;
}

} // namespace

std::optional<PipelineRecording> parsePipelineRecording(
    std::string_view recording, std::string_view releaseId) noexcept {
    if (recording.size() > kMaximumRecordingBytes || releaseId.empty())
        return std::nullopt;
    try {
        PipelineRecording result;
        Sources sources;
        std::set<std::string> keys;
        bool header = true;
        for (std::size_t begin = 0; begin < recording.size();) {
            const auto end = recording.find('\n', begin);
            const auto line =
                recording.substr(begin, end == std::string_view::npos ? end : end - begin);
            begin = end == std::string_view::npos ? recording.size() : end + 1;
            if (line.empty())
                continue;
            @autoreleasepool {
                NSDictionary* json = object(line);
                if (header) {
                    header = false;
                    int format = 0;
                    const auto release = text(json[@"release"], 64);
                    if (!integer(json[@"H"], kPipelineRecordingFormat, kPipelineRecordingFormat,
                            format) ||
                        !release || *release != releaseId)
                        return std::nullopt;
                    continue;
                }
                if (json[@"S"] != nil) {
                    if (!source(json, sources, result))
                        ++result.damagedLines;
                    continue;
                }
                RecordedPipeline pipeline;
                const auto key = text(json[@"P"], 64);
                if (!key || !program(json, sources, pipeline) || !state(json, pipeline) ||
                    !vertices(json, pipeline) ||
                    result.pipelines.size() >= kMaximumRecordedPipelines) {
                    ++result.damagedLines;
                    continue;
                }
                if (!keys.insert(*key).second)
                    continue;
                pipeline.key = *key;
                result.pipelines.push_back(std::move(pipeline));
            }
        }
        if (header)
            return std::nullopt;
        return result;
    } catch (...) {
        return std::nullopt;
    }
}

} // namespace uml::gpu
