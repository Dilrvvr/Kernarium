// SPDX-License-Identifier: GPL-2.0-or-later

#include "pipeline_prewarm.hpp"

#include "host_gl_provider.hpp"

#include <epoxy/gl.h>

extern "C" {
#include <virglrenderer.h>
}

#import <Foundation/Foundation.h>
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#import <UIKit/UIKit.h>
#endif

#include <malloc/malloc.h>
#include <pthread.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <utility>
#include <vector>

namespace uml::gpu {
namespace {

constexpr GLsizei kTargetSize = 64;
/* Covers the longest draw at the widest stride and offset a recording holds. */
constexpr GLsizeiptr kVertexBytes = 128 * 1024;

constexpr std::array<GLenum, kRecordedCapabilities> kCapabilities{GL_CULL_FACE, GL_DEPTH_TEST,
    GL_STENCIL_TEST, GL_POLYGON_OFFSET_FILL, GL_POLYGON_OFFSET_LINE, GL_POLYGON_OFFSET_POINT,
    GL_LINE_SMOOTH, GL_MULTISAMPLE, GL_SAMPLE_ALPHA_TO_COVERAGE, GL_SAMPLE_ALPHA_TO_ONE,
    GL_SAMPLE_COVERAGE, GL_SAMPLE_MASK, GL_DEPTH_CLAMP, GL_RASTERIZER_DISCARD, GL_COLOR_LOGIC_OP,
    GL_PROGRAM_POINT_SIZE, GL_PRIMITIVE_RESTART, GL_SAMPLE_SHADING, GL_SCISSOR_TEST, GL_DITHER,
    GL_POLYGON_SMOOTH, GL_TEXTURE_CUBE_MAP_SEAMLESS, GL_CLIP_DISTANCE0, GL_CLIP_DISTANCE1,
    GL_CLIP_DISTANCE2, GL_CLIP_DISTANCE3, GL_CLIP_DISTANCE4, GL_CLIP_DISTANCE5, GL_CLIP_DISTANCE6,
    GL_CLIP_DISTANCE7};

constexpr std::array<GLenum, kRecordedStages> kStageTypes{GL_VERTEX_SHADER, GL_TESS_CONTROL_SHADER,
    GL_TESS_EVALUATION_SHADER, GL_GEOMETRY_SHADER, GL_FRAGMENT_SHADER};
constexpr std::array<GLbitfield, kRecordedStages> kStageBits{GL_VERTEX_SHADER_BIT,
    GL_TESS_CONTROL_SHADER_BIT, GL_TESS_EVALUATION_SHADER_BIT, GL_GEOMETRY_SHADER_BIT,
    GL_FRAGMENT_SHADER_BIT};

void clearErrors() noexcept {
    while (glGetError() != GL_NO_ERROR) {
    }
}

/* The objects one replayed pipeline makes, deleted with it. */
struct Objects {
    std::vector<GLuint> shaders;
    std::vector<GLuint> programs;
    std::vector<GLuint> textures;
    std::vector<GLuint> renderbuffers;
    GLuint programPipeline{};
    GLuint framebuffer{};
    GLuint vertexArray{};

    Objects() = default;
    Objects(const Objects&) = delete;
    Objects& operator=(const Objects&) = delete;

    ~Objects() {
        glBindProgramPipeline(0);
        glUseProgram(0);
        glBindVertexArray(0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteProgramPipelines(1, &programPipeline);
        for (const auto program : programs)
            glDeleteProgram(program);
        for (const auto shader : shaders)
            glDeleteShader(shader);
        glDeleteFramebuffers(1, &framebuffer);
        glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
        glDeleteRenderbuffers(static_cast<GLsizei>(renderbuffers.size()), renderbuffers.data());
        glDeleteVertexArrays(1, &vertexArray);
    }
};

void attach(GLenum attachment, const RecordedAttachment& recorded, Objects& objects) {
    const auto format = static_cast<GLenum>(recorded.format);
    if (recorded.target == GL_RENDERBUFFER) {
        GLuint buffer = 0;
        glGenRenderbuffers(1, &buffer);
        objects.renderbuffers.push_back(buffer);
        glBindRenderbuffer(GL_RENDERBUFFER, buffer);
        glRenderbufferStorageMultisample(
            GL_RENDERBUFFER, recorded.samples, format, kTargetSize, kTargetSize);
        glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, attachment, GL_RENDERBUFFER, buffer);
        return;
    }
    GLuint texture = 0;
    glGenTextures(1, &texture);
    objects.textures.push_back(texture);
    if (recorded.target == GL_TEXTURE_2D_MULTISAMPLE || recorded.samples > 1) {
        glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, texture);
        glTexStorage2DMultisample(
            GL_TEXTURE_2D_MULTISAMPLE, recorded.samples, format, kTargetSize, kTargetSize, GL_TRUE);
        glFramebufferTexture2D(
            GL_DRAW_FRAMEBUFFER, attachment, GL_TEXTURE_2D_MULTISAMPLE, texture, 0);
    } else if (recorded.target == GL_TEXTURE_2D_ARRAY) {
        glBindTexture(GL_TEXTURE_2D_ARRAY, texture);
        glTexStorage3D(
            GL_TEXTURE_2D_ARRAY, 1, format, kTargetSize, kTargetSize, recorded.layer + 1);
        glFramebufferTextureLayer(GL_DRAW_FRAMEBUFFER, attachment, texture, 0, recorded.layer);
    } else if (recorded.target == GL_TEXTURE_CUBE_MAP) {
        glBindTexture(GL_TEXTURE_CUBE_MAP, texture);
        glTexStorage2D(GL_TEXTURE_CUBE_MAP, 1, format, kTargetSize, kTargetSize);
        glFramebufferTextureLayer(GL_DRAW_FRAMEBUFFER, attachment, texture, 0, recorded.layer);
    } else {
        const GLenum target =
            recorded.target == GL_TEXTURE_RECTANGLE ? GL_TEXTURE_RECTANGLE : GL_TEXTURE_2D;
        glBindTexture(target, texture);
        glTexStorage2D(target, 1, format, kTargetSize, kTargetSize);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, attachment, target, texture, 0);
    }
}

bool packedDepthStencil(std::uint32_t format) noexcept {
    return format == GL_DEPTH24_STENCIL8 || format == GL_DEPTH32F_STENCIL8;
}

bool framebuffer(const RecordedPipeline& pipeline, Objects& objects) {
    glGenFramebuffers(1, &objects.framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, objects.framebuffer);
    for (std::size_t i = 0; i < kRecordedDrawBuffers; ++i) {
        if (pipeline.color[i])
            attach(GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(i), *pipeline.color[i], objects);
    }
    if (pipeline.depth && pipeline.depth == pipeline.stencil &&
        packedDepthStencil(pipeline.depth->format)) {
        attach(GL_DEPTH_STENCIL_ATTACHMENT, *pipeline.depth, objects);
    } else {
        if (pipeline.depth)
            attach(GL_DEPTH_ATTACHMENT, *pipeline.depth, objects);
        if (pipeline.stencil)
            attach(GL_STENCIL_ATTACHMENT, *pipeline.stencil, objects);
    }
    std::array<GLenum, kRecordedDrawBuffers> buffers{};
    std::ranges::copy(pipeline.drawBuffers, buffers.begin());
    glDrawBuffers(static_cast<GLsizei>(buffers.size()), buffers.data());
    return glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

/* The names the guest's translated shaders give their inputs and outputs. */
void bindInputs(GLuint program, std::uint32_t mask) {
    for (std::uint32_t i = 0; i < 32; ++i) {
        if ((mask & (1U << i)) == 0)
            continue;
        char name[16];
        std::snprintf(name, sizeof(name), "in_%u", i);
        glBindAttribLocation(program, i, name);
    }
}

void bindOutputs(GLuint program, const RecordedPipeline& pipeline) {
    if (pipeline.fragmentOutputs.size() <= 1)
        return;
    if (pipeline.dualSource) {
        glBindFragDataLocationIndexed(program, 0, 0, "fsout_c0");
        glBindFragDataLocationIndexed(program, 0, 1, "fsout_c1");
        return;
    }
    for (const auto location : pipeline.fragmentOutputs) {
        if (location < 0)
            continue;
        char name[16];
        std::snprintf(name, sizeof(name), "fsout_c%d", location);
        glBindFragDataLocationIndexed(program, static_cast<GLuint>(location), 0, name);
    }
}

GLuint compile(GLenum type, const std::string& source, Objects& objects) {
    const GLuint shader = glCreateShader(type);
    objects.shaders.push_back(shader);
    const char* text = source.c_str();
    glShaderSource(shader, 1, &text, nullptr);
    glCompileShader(shader);
    GLint status = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
    return status == GL_TRUE ? shader : 0;
}

bool linked(GLuint program) {
    glLinkProgram(program);
    GLint status = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &status);
    return status == GL_TRUE;
}

bool program(
    const PipelineRecording& recording, const RecordedPipeline& pipeline, Objects& objects) {
    GLuint whole = 0;
    if (pipeline.separable) {
        glGenProgramPipelines(1, &objects.programPipeline);
    } else {
        whole = glCreateProgram();
        objects.programs.push_back(whole);
    }
    for (std::size_t stage = 0; stage < kRecordedStages; ++stage) {
        const auto index = pipeline.stages[stage];
        if (index < 0)
            continue;
        const GLuint shader = compile(
            kStageTypes[stage], recording.sources[static_cast<std::size_t>(index)], objects);
        if (shader == 0)
            return false;
        if (!pipeline.separable) {
            glAttachShader(whole, shader);
            continue;
        }
        const GLuint part = glCreateProgram();
        objects.programs.push_back(part);
        glProgramParameteri(part, GL_PROGRAM_SEPARABLE, GL_TRUE);
        glAttachShader(part, shader);
        if (kStageTypes[stage] == GL_VERTEX_SHADER)
            bindInputs(part, pipeline.vertexAttributeMask);
        if (kStageTypes[stage] == GL_FRAGMENT_SHADER)
            bindOutputs(part, pipeline);
        if (!linked(part))
            return false;
        glUseProgramStages(objects.programPipeline, kStageBits[stage], part);
    }
    if (pipeline.separable)
        return true;
    bindInputs(whole, pipeline.vertexAttributeMask);
    bindOutputs(whole, pipeline);
    return linked(whole);
}

void capability(GLenum name, bool enabled) noexcept {
    if (enabled)
        glEnable(name);
    else
        glDisable(name);
}

void stencil(GLenum face, const RecordedStencil& recorded) noexcept {
    glStencilFuncSeparate(face, recorded.function, recorded.reference, recorded.valueMask);
    glStencilOpSeparate(face, recorded.fail, recorded.depthFail, recorded.depthPass);
    glStencilMaskSeparate(face, recorded.writeMask);
}

void fixedState(const RecordedPipeline& pipeline) noexcept {
    capability(GL_FRAMEBUFFER_SRGB, pipeline.framebufferSrgb);
    for (GLuint i = 0; i < kRecordedDrawBuffers; ++i) {
        const auto& blend = pipeline.blend[i];
        if (blend.enabled)
            glEnablei(GL_BLEND, i);
        else
            glDisablei(GL_BLEND, i);
        glBlendFuncSeparatei(
            i, blend.factors[0], blend.factors[1], blend.factors[2], blend.factors[3]);
        glBlendEquationSeparatei(i, blend.factors[4], blend.factors[5]);
        glColorMaski(i, blend.writeMask & 1U, blend.writeMask & 2U, blend.writeMask & 4U,
            blend.writeMask & 8U);
    }
    for (std::size_t i = 0; i < kRecordedCapabilities; ++i)
        capability(kCapabilities[i], (pipeline.capabilities & (1U << i)) != 0);
    const auto& raster = pipeline.raster;
    glCullFace(raster.cullFace);
    glFrontFace(raster.frontFace);
    glPolygonMode(GL_FRONT_AND_BACK, raster.polygonMode);
    glProvokingVertex(raster.provokingVertex);
    glClipControl(raster.clipOrigin, raster.clipDepth);
    glLogicOp(raster.logicOp);
    glPolygonOffset(raster.offsetFactor, raster.offsetUnits);
    if (raster.lineWidth > 0)
        glLineWidth(raster.lineWidth);
    if (raster.minimumSampleShading > 0)
        glMinSampleShading(raster.minimumSampleShading);
    glDepthFunc(pipeline.depthFunction);
    glDepthMask(pipeline.depthMask ? GL_TRUE : GL_FALSE);
    stencil(GL_FRONT, pipeline.front);
    stencil(GL_BACK, pipeline.back);
    glViewport(0, 0, kTargetSize, kTargetSize);
    glScissor(0, 0, 1, 1);
}

void vertexState(const RecordedPipeline& pipeline, GLuint vertices, Objects& objects) {
    glGenVertexArrays(1, &objects.vertexArray);
    glBindVertexArray(objects.vertexArray);
    for (const auto& binding : pipeline.bindings) {
        glBindVertexBuffer(binding.binding, vertices, 0, binding.stride);
        glVertexBindingDivisor(binding.binding, binding.divisor);
    }
    for (const auto& attribute : pipeline.attributes) {
        glEnableVertexAttribArray(attribute.index);
        if (attribute.integer) {
            glVertexAttribIFormat(
                attribute.index, attribute.size, attribute.type, attribute.offset);
        } else {
            glVertexAttribFormat(attribute.index, attribute.size, attribute.type,
                attribute.normalized ? GL_TRUE : GL_FALSE, attribute.offset);
        }
        glVertexAttribBinding(attribute.index, attribute.binding);
    }
}

/* Draws the pipeline once, over one pixel, so that the driver makes it. */
bool replayPipeline(const PipelineRecording& recording, const RecordedPipeline& pipeline,
    GLuint vertices, PrewarmGate& gate) {
    Objects objects;
    clearErrors();
    if (!program(recording, pipeline, objects) || !framebuffer(pipeline, objects))
        return false;
    fixedState(pipeline);
    vertexState(pipeline, vertices, objects);
    if (pipeline.separable) {
        glUseProgram(0);
        glBindProgramPipeline(objects.programPipeline);
    } else {
        glUseProgram(objects.programs.front());
    }
    const auto mode = static_cast<GLenum>(pipeline.mode);
    GLsizei count = 3;
    if (mode == GL_POINTS) {
        count = 1;
    } else if (mode == GL_LINES || mode == GL_LINE_STRIP || mode == GL_LINE_LOOP) {
        count = 2;
    } else if (mode == GL_PATCHES) {
        if (pipeline.patchVertices > 0)
            count = pipeline.patchVertices;
        glPatchParameteri(GL_PATCH_VERTICES, count);
    }
    gate.pass();
    clearErrors();
    glDrawArrays(mode, 0, count);
    glFinish();
    return glGetError() == GL_NO_ERROR;
}

std::optional<std::string> readRecording(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file)
        return std::nullopt;
    const auto size = file.tellg();
    if (size <= 0 || static_cast<std::size_t>(size) > kMaximumRecordingBytes)
        return std::nullopt;
    std::string text(static_cast<std::size_t>(size), '\0');
    file.seekg(0);
    if (!file.read(text.data(), size))
        return std::nullopt;
    return text;
}

/* Outlives the thread and the observers that hold it. */
PrewarmGate& applicationGate() {
    static PrewarmGate* const gate = new PrewarmGate(false);
    return *gate;
}

/* Opens the gate while the application is in front. */
void followApplication(PrewarmGate& gate) {
#if TARGET_OS_IPHONE
    PrewarmGate* const target = &gate;
    NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
    for (NSNotificationName name in @[
             UIApplicationWillResignActiveNotification, UIApplicationDidEnterBackgroundNotification
         ]) {
        [center addObserverForName:name
                            object:nil
                             queue:nil
                        usingBlock:^(NSNotification*) {
                          target->set(false);
                        }];
    }
    [center addObserverForName:UIApplicationDidBecomeActiveNotification
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification*) {
                      target->set(true);
                    }];
    /* A launch is not yet in front; a later change is posted. */
    dispatch_async(dispatch_get_main_queue(), ^{
      if (UIApplication.sharedApplication.applicationState == UIApplicationStateActive)
          target->set(true);
    });
#else
    gate.set(true);
#endif
}

struct Request {
    std::filesystem::path path;
    std::string releaseId;
};

void* prewarm(void* argument) {
    const std::unique_ptr<Request> request(static_cast<Request*>(argument));
    pthread_setname_np("uml-prewarm");
    try {
        const auto begin = std::chrono::steady_clock::now();
        const auto text = readRecording(request->path);
        if (!text)
            return nullptr;
        const auto recording = parsePipelineRecording(*text, request->releaseId);
        if (!recording || recording->pipelines.empty())
            return nullptr;
        std::fprintf(stderr, "Preparing %zu graphics programs\n", recording->pipelines.size());
        const auto counts = replayOnHostGl(*recording, applicationGate());
        if (!counts)
            return nullptr;
        const std::chrono::duration<double> took = std::chrono::steady_clock::now() - begin;
        std::fprintf(stderr,
            "Prepared %zu graphics programs in %.1f s; %zu failed, %zu "
            "recording lines unused\n",
            counts->replayed - counts->failed, took.count(), counts->failed,
            recording->damagedLines);
    } catch (...) {
    }
    return nullptr;
}

} // namespace

void PrewarmGate::set(bool open) noexcept {
    {
        const std::lock_guard lock(mutex_);
        open_ = open;
    }
    changed_.notify_all();
}

void PrewarmGate::pass() noexcept {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this] { return open_; });
}

PrewarmCounts replayPipelines(const PipelineRecording& recording, PrewarmGate& gate,
    const std::function<bool(const RecordedPipeline&)>& replay) {
    PrewarmCounts counts;
    for (const auto& pipeline : recording.pipelines) {
        gate.pass();
        bool made = false;
        try {
            @autoreleasepool {
                made = replay(pipeline);
            }
        } catch (...) {
        }
        ++counts.replayed;
        if (!made)
            ++counts.failed;
    }
    return counts;
}

std::optional<PrewarmCounts> replayOnHostGl(
    const PipelineRecording& recording, PrewarmGate& gate) noexcept try {
    gate.pass();
    HostGlProvider provider;
    virgl_renderer_gl_ctx_param parameters{};
    parameters.version = 2;
    parameters.major_ver = 4;
    parameters.minor_ver = 6;
    void* const context = provider.createContext(parameters);
    if (context == nullptr)
        return std::nullopt;
    if (provider.makeCurrent(context) != 0) {
        provider.destroyContext(context);
        return std::nullopt;
    }
    GLuint vertices = 0;
    glGenBuffers(1, &vertices);
    glBindBuffer(GL_ARRAY_BUFFER, vertices);
    {
        const std::vector<char> zeros(kVertexBytes);
        glBufferData(GL_ARRAY_BUFFER, kVertexBytes, zeros.data(), GL_STATIC_DRAW);
    }
    const auto counts = replayPipelines(recording, gate, [&](const RecordedPipeline& pipeline) {
        return replayPipeline(recording, pipeline, vertices, gate);
    });
    gate.pass();
    glDeleteBuffers(1, &vertices);
    glFinish();
    (void)provider.makeCurrent(nullptr);
    provider.destroyContext(context);
    (void)provider.releaseCachedMemory();
    (void)malloc_zone_pressure_relief(nullptr, 0);
    provider.leaveDisplayToNextUser();
    return counts;
} catch (...) {
    return std::nullopt;
}

void startPipelinePrewarm(std::filesystem::path path, std::string releaseId) noexcept {
    /* The Simulator's provider is a CPU rasterizer: nothing to prepare. */
    if (UML_GPU_SOFTWARE_RENDERER)
        return;
    static std::atomic<bool> started{false};
    if (started.exchange(true))
        return;
    try {
        followApplication(applicationGate());
        auto request = std::make_unique<Request>(Request{std::move(path), std::move(releaseId)});
        pthread_attr_t attributes;
        if (pthread_attr_init(&attributes) != 0)
            return;
        (void)pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        (void)pthread_attr_set_qos_class_np(&attributes, QOS_CLASS_BACKGROUND, 0);
        pthread_t thread{};
        if (pthread_create(&thread, &attributes, prewarm, request.get()) == 0)
            (void)request.release();
        (void)pthread_attr_destroy(&attributes);
    } catch (...) {
    }
}

} // namespace uml::gpu
