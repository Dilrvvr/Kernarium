// SPDX-License-Identifier: GPL-2.0-or-later

// Each guest context renders on a driver thread of its own, and the guest
// orders what one context reads after what another wrote only by submission
// order: it sends the writer's commands, then the reader's, and the host used
// to run them one after the other on one thread. A context's fence and its
// release no longer wait for the context's work to run, so a reader's first
// use of what another context wrote waits, on its own driver thread, until
// the writer's work has been handed to the GPU.
//
// The contract under test: what a context wrote and flushed is what another
// context reads, whichever way the reader reads it, with the writer's work
// still compiling when the reader's commands arrive. The writer's draw is
// the first use of a fresh fragment shader, which takes the writer's driver
// thread a hundred milliseconds or more, and the reader's commands, already
// compiled, would run ahead of it without the wait. A texture's own zero
// fill belongs to the same contract: it runs on whichever context the
// renderer had current when the texture was created, so the picture another
// context uploads into it must not be overwritten by a fill that is still
// queued behind that context's compile.
//
// The other half of the contract is that nothing waits that need not: a
// context's fence retires with that context's own work, whatever another
// context still has queued, and the copy of a texture to the shared-memory
// segment of its importer is carried by the fence of the context that wrote it,
// so one application's export is never queued behind another's work. Naming
// the Metal texture of a resource the writer's queued draw still has to write
// answers "not yet" at once, because it comes from the thread that serves every
// context. A case that leaves the writer's fence busy first requires it to be
// busy when the reader submits, or it would order nothing.

#include "host_gl_child_stats.hpp"
#include "host_gl_stream_support.hpp"
#include "host_gl_test_support.hpp"
#include "watchdog.hpp"

#include <libproc.h>
#include <mach/vm_region.h>
#include <sys/mman.h>
#include <sys/proc_info.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <memory>
#include <string>
#include <thread>
#include <vector>

/* The renderer's count of the host pages that a driver may still read after
 * their resource is gone, which the case of the trim drives directly. */
extern "C" {
void virgl_host_memory_retire_bytes(std::uint64_t bytes);
void virgl_host_memory_unretire_bytes(std::uint64_t bytes);
bool virgl_host_memory_may_pin(std::uint64_t bytes);
bool virgl_host_memory_claim_trim(void);
}

namespace {

using namespace uml::gpu::testing::stream;
using uml::gpu::testing::skipWithoutRenderer;
using uml::testing::Watchdog;

constexpr std::uint32_t commandBlit = 16;
constexpr std::uint32_t commandResourceCopyRegion = 17;
constexpr std::uint32_t commandClear = 7;
constexpr std::uint32_t writerContext = contextId;
constexpr std::uint32_t readerContext = 2;
constexpr std::uint32_t readerVertexBuffer = 3;
constexpr std::uint32_t size = 16;
constexpr std::size_t imageBytes = static_cast<std::size_t>(size) * size * 4U;
constexpr std::uint32_t renderAndSample =
    virglBindRenderTarget | virglBindSamplerView;
constexpr auto caseLimit = std::chrono::seconds {90};

/* The shader of a draw that has not been compiled yet: it shows the texel it
 * samples, and the constant it adds to alpha, which saturates, is the
 * variant's own. */
[[nodiscard]] std::string freshFragment(unsigned variant)
{
    char constant[32];
    std::snprintf(constant, sizeof(constant), "%.7f", (variant + 1U) * 1.0e-6);
    return std::string(
               "FRAG\n"
               "DCL IN[0], GENERIC[0], PERSPECTIVE\n"
               "DCL OUT[0], COLOR\n"
               "DCL SAMP[0]\n"
               "DCL SVIEW[0], 2D, FLOAT\n"
               "DCL TEMP[0]\n"
               "IMM[0] FLT32 {0.0, 0.0, 0.0, ") +
        constant +
        "}\n"
        "  0: TEX TEMP[0], IN[0], SAMP[0], 2D\n"
        "  1: ADD OUT[0], TEMP[0], IMM[0]\n"
        "  2: END\n";
}

[[nodiscard]] std::vector<std::uint8_t> picture(unsigned seed)
{
    std::vector<std::uint8_t> bytes(imageBytes);
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        bytes[index] = index % 4U == 3U
            ? 0xff
            : static_cast<std::uint8_t>(index * 37U + seed * 11U + 5U);
    }
    return bytes;
}

struct Env {
    VirglRenderer& renderer;
    Pipeline& writer;
    Pipeline& reader;
    unsigned variant {};
    std::uint64_t fences {};
};

/* A context's fences retire in the order they were made and the renderer
 * reports only the latest of those that retire together, so the numbers rise
 * with every fence the test makes, whichever way it waits for it. */
[[nodiscard]] std::uint64_t fenceId(Env& env)
{
    return 5000 + ++env.fences;
}

/* The fence a context creates after its commands: it does not wait. */
[[nodiscard]] std::uint64_t asyncFence(Env& env, std::uint32_t context)
{
    const std::uint64_t cookie = fenceId(env);
    require(env.renderer.createContextFence(context, 0, cookie) == 0,
        "the fence could not be created");
    return cookie;
}

/* Whether the context's fence is still waiting for work, as of a poll. */
[[nodiscard]] bool fenceBusy(Env& env, std::uint32_t context, std::uint64_t cookie)
{
    (void)env.renderer.pollContextFences(context);
    return env.renderer.contextFenceStatus(context, 0, cookie) == EBUSY;
}

void awaitFence(Env& env, std::uint32_t context, std::uint64_t cookie)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds {30};
    for (;;) {
        (void)env.renderer.pollContextFences(context);
        const int status = env.renderer.contextFenceStatus(context, 0, cookie);
        if (status == 0)
            return;
        require(status == EBUSY && std::chrono::steady_clock::now() < end,
            "the fence did not retire");
        std::this_thread::sleep_for(std::chrono::milliseconds {1});
    }
}

void waitFor(Env& env, std::uint32_t context)
{
    require(env.renderer.createFenceAndWait(context, 0, fenceId(env), nullptr) == 0,
        "the context's commands did not complete");
}

[[nodiscard]] std::vector<std::uint8_t> readImage(Env& env, std::uint32_t image)
{
    std::vector<std::uint8_t> texels(imageBytes);
    require(env.renderer.readResourceRectangle(image, texels, 0, 0, size, size) == 0,
        "the image could not be read");
    return texels;
}

/* A picture the writer draws into a texture it shares with the reader: the
 * writer's draw is sent and fenced without waiting. */
class Scene final {
public:
    Scene(Env& env, Pipeline& drawer, std::uint32_t drawingContext)
        : env_ {env}
        , drawer_ {drawer}
        , context_ {drawingContext}
        , seed_ {env.variant}
        , picture_ {picture(env.variant)}
        , source_(env.renderer, base() + 0, pipeTexture2d,
              virglFormatR8g8b8a8Unorm, renderAndSample, size, size, 0,
              imageBytes, drawingContext)
        , target_(env.renderer, base() + 1, pipeTexture2d,
              virglFormatR8g8b8a8Unorm, renderAndSample, size, size, 0,
              imageBytes, drawingContext)
    {
        std::copy(picture_.begin(), picture_.end(), source_.bytes().begin());
        source_.writeBox(size * 4U, 0, 0, size, size);
    }

    Scene(const Scene&) = delete;
    Scene& operator=(const Scene&) = delete;

    ~Scene()
    {
        for (const auto context : shared_)
            (void)env_.renderer.detachResource(context, target());
    }

    [[nodiscard]] std::uint32_t target() const noexcept { return base() + 1; }
    [[nodiscard]] std::uint32_t source() const noexcept { return base(); }
    [[nodiscard]] const std::vector<std::uint8_t>& expected() const noexcept
    {
        return picture_;
    }

    /* The target is also the reader's. */
    void shareWith(std::uint32_t context)
    {
        require(env_.renderer.attachResource(context, target()) == 0,
            "the target could not be attached to the reader");
        shared_.push_back(context);
    }

    /* Draws the source into the target with a fragment shader that has never
     * run, and returns the fence of the context's work. A draw of a later
     * `shaderOffset` has a shader of its own to compile; `draws` of them go in
     * one command buffer, so that they take one batch of the context's queue
     * and not one each. Without `check` the test does not look at the fence,
     * which leaves the drawing context the renderer's current one, as a
     * guest's draw does. */
    [[nodiscard]] std::uint64_t draw(bool check = true, unsigned shaderOffset = 0,
        unsigned draws = 1)
    {
        const auto view =
            drawer_.createView(base() + 0, virglFormatR8g8b8a8Unorm, 0);
        const auto surface = drawer_.newHandle();
        Commands commands;
        for (unsigned index = 0; index < draws; ++index) {
            const auto shader = drawer_.newHandle();
            commands.addShader(shader, shaderFragment,
                freshFragment(seed_ + shaderOffset + 100U * index));
            commands.add(commandBindShader, 0, {shader, shaderFragment});
            if (index == 0) {
                commands.add(commandCreateObject, objectSurface,
                    {surface, target(), virglFormatR8g8b8a8Unorm, 0, 0});
                commands.add(commandSetFramebufferState, 0, {1, 0, surface});
                const float half = static_cast<float>(size) / 2.0F;
                commands.add(commandSetViewportState, 0,
                    {0, bits(half), bits(half), bits(0.5F), bits(half),
                        bits(half), bits(0.5F)});
                commands.add(commandSetSamplerViews, 0, {shaderFragment, 0, view});
            }
            commands.add(commandDrawVbo, 0,
                {0, 4, primitiveTriangleStrip, 0, 1, 0, 0, 0, 0, 0, 3, 0});
        }
        require(commands.submit(env_.renderer, context_) == 0,
            "the writer's draw failed");
        const auto cookie = asyncFence(env_, context_);
        if (!check)
            return cookie;
        // The case orders something only while the draw is still queued
        // behind its compile when the reader's commands arrive.
        require(fenceBusy(env_, context_, cookie),
            "the writer's fence had retired before the reader submitted, so "
            "the case orders nothing");
        return cookie;
    }

    /* A fence the guest would wait on for the writer's draw to be done. */
    void finish(std::uint64_t cookie)
    {
        awaitFence(env_, context_, cookie);
    }

    [[nodiscard]] Image& targetImage() noexcept { return target_; }

private:
    [[nodiscard]] std::uint32_t base() const noexcept
    {
        return 1000 + 10 * env_.variant + (context_ == readerContext ? 5 : 0);
    }

    Env& env_;
    Pipeline& drawer_;
    std::uint32_t context_;
    unsigned seed_;
    std::vector<std::uint8_t> picture_;
    Image source_;
    Image target_;
    std::vector<std::uint32_t> shared_;
};

/* An image the reader writes. */
class Output final {
public:
    Output(Env& env, std::uint32_t id, std::uint32_t context = readerContext)
        : env_ {env}
        , id_ {id}
        , image_(env.renderer, id, pipeTexture2d, virglFormatR8g8b8a8Unorm,
              renderAndSample, size, size, 0, imageBytes, context)
    {
    }

    [[nodiscard]] std::uint32_t id() const noexcept { return id_; }
    [[nodiscard]] std::vector<std::uint8_t> read() { return readImage(env_, id_); }

private:
    Env& env_;
    std::uint32_t id_;
    Image image_;
};

void requirePicture(
    const std::vector<std::uint8_t>& got,
    const std::vector<std::uint8_t>& expected,
    const char* what)
{
    if (got == expected)
        return;
    const auto [first, other] =
        std::mismatch(got.begin(), got.end(), expected.begin(), expected.end());
    std::fprintf(stderr,
        "first difference at byte %zu: got %u, expected %u; %zu of %zu bytes "
        "differ\n",
        static_cast<std::size_t>(first - got.begin()),
        first == got.end() ? 0U : *first, other == expected.end() ? 0U : *other,
        static_cast<std::size_t>(
            got.size() - static_cast<std::size_t>(std::count_if(
                             got.begin(), got.end(),
                             [&, index = std::size_t {}](std::uint8_t byte) mutable {
                                 return byte == expected[index++];
                             }))),
        got.size());
    require(false, what);
}

/* This case runs first, while the reader's context, just set up, is the one
 * the renderer has current: the textures are zero filled on the reader's
 * driver thread, the writer uploads its picture to them at once, and the host
 * reads it back. */
void uploadAfterClear(Env& env)
{
    Scene scene(env, env.writer, writerContext);
    requirePicture(readImage(env, scene.source()), scene.expected(),
        "an upload was overwritten by the zero fill another context queued");
}

/* The reader copies the target into its own image. */
void copy(Env& env)
{
    Scene scene(env, env.writer, writerContext);
    Output output(env, scene.target() + 100);
    scene.shareWith(readerContext);
    const auto fence = scene.draw();
    Commands commands;
    commands.add(commandResourceCopyRegion, 0,
        {output.id(), 0, 0, 0, 0, scene.target(), 0, 0, 0, 0, size, size, 1});
    require(commands.submit(env.renderer, readerContext) == 0, "the copy failed");
    waitFor(env, readerContext);
    requirePicture(output.read(), scene.expected(),
        "a copy read the texture before the writer's draw reached the GPU");
    scene.finish(fence);
}

/* The reader blits the target into its own image. */
void blit(Env& env)
{
    Scene scene(env, env.writer, writerContext);
    Output output(env, scene.target() + 100);
    scene.shareWith(readerContext);
    const auto fence = scene.draw();
    constexpr std::uint32_t maskRgba = 0xf;
    Commands commands;
    commands.add(commandBlit, 0,
        {maskRgba, 0, 0, output.id(), 0, virglFormatR8g8b8a8Unorm, 0, 0, 0,
            size, size, 1, scene.target(), 0, virglFormatR8g8b8a8Unorm, 0, 0, 0,
            size, size, 1});
    require(commands.submit(env.renderer, readerContext) == 0, "the blit failed");
    waitFor(env, readerContext);
    requirePicture(output.read(), scene.expected(),
        "a blit read the texture before the writer's draw reached the GPU");
    scene.finish(fence);
}

/* The host reads the target on the renderer's own context, as it does for a
 * scanout or a readback the guest did not name a context for. */
void hostRead(Env& env)
{
    Scene scene(env, env.writer, writerContext);
    const auto fence = scene.draw();
    requirePicture(readImage(env, scene.target()), scene.expected(),
        "a read of the texture came before the writer's draw reached the GPU");
    scene.finish(fence);
}

/* The guest fetches the target through the reader's context. */
void transferFromHost(Env& env)
{
    Scene scene(env, env.writer, writerContext);
    scene.shareWith(readerContext);
    const auto fence = scene.draw();
    const VirglRenderer::Box box {.width = size, .height = size, .depth = 1};
    require(env.renderer.transferResource(
                false, scene.target(), readerContext, 0, size * 4U, 0, box, 0) == 0,
        "the transfer failed");
    requirePicture(scene.targetImage().bytes(), scene.expected(),
        "a transfer read the texture before the writer's draw reached the GPU");
    scene.finish(fence);
}

/* The reader bound the texture before the writer drew into it, and draws
 * again without binding it anew. */
void boundTexture(Env& env)
{
    Scene scene(env, env.writer, writerContext);
    Output output(env, scene.target() + 100);
    scene.shareWith(readerContext);
    const auto view =
        env.reader.createView(scene.target(), virglFormatR8g8b8a8Unorm, 0);
    const auto surface = env.reader.newHandle();
    Commands bind;
    bind.add(commandCreateObject, objectSurface,
        {surface, output.id(), virglFormatR8g8b8a8Unorm, 0, 0});
    bind.add(commandSetFramebufferState, 0, {1, 0, surface});
    const float half = static_cast<float>(size) / 2.0F;
    bind.add(commandSetViewportState, 0,
        {0, bits(half), bits(half), bits(0.5F), bits(half), bits(half),
            bits(0.5F)});
    bind.add(commandSetSamplerViews, 0, {shaderFragment, 0, view});
    bind.add(commandDrawVbo, 0,
        {0, 4, primitiveTriangleStrip, 0, 1, 0, 0, 0, 0, 0, 3, 0});
    require(bind.submit(env.renderer, readerContext) == 0, "the first draw failed");
    waitFor(env, readerContext);

    const auto fence = scene.draw();
    Commands again;
    again.add(commandDrawVbo, 0,
        {0, 4, primitiveTriangleStrip, 0, 1, 0, 0, 0, 0, 0, 3, 0});
    require(again.submit(env.renderer, readerContext) == 0, "the second draw failed");
    waitFor(env, readerContext);
    requirePicture(output.read(), scene.expected(),
        "a draw with the texture already bound read it before the writer's "
        "draw reached the GPU");
    scene.finish(fence);
}

/* Two contexts each write a texture and read the other's: neither read waits
 * for work that is itself waiting. */
void eachReadsTheOthers(Env& env)
{
    Scene first(env, env.writer, writerContext);
    Scene second(env, env.reader, readerContext);
    Output firstCopy(env, first.target() + 100, writerContext);
    Output secondCopy(env, second.target() + 100, readerContext);
    first.shareWith(readerContext);
    second.shareWith(writerContext);
    const auto firstFence = first.draw();
    const auto secondFence = second.draw();
    Commands writerCommands;
    writerCommands.add(commandResourceCopyRegion, 0,
        {firstCopy.id(), 0, 0, 0, 0, second.target(), 0, 0, 0, 0, size, size, 1});
    require(writerCommands.submit(env.renderer, writerContext) == 0,
        "the writer's copy failed");
    Commands readerCommands;
    readerCommands.add(commandResourceCopyRegion, 0,
        {secondCopy.id(), 0, 0, 0, 0, first.target(), 0, 0, 0, 0, size, size, 1});
    require(readerCommands.submit(env.renderer, readerContext) == 0,
        "the reader's copy failed");
    waitFor(env, writerContext);
    waitFor(env, readerContext);
    requirePicture(firstCopy.read(), second.expected(),
        "the first context did not read what the second drew");
    requirePicture(secondCopy.read(), first.expected(),
        "the second context did not read what the first drew");
    first.finish(firstFence);
    second.finish(secondFence);
}

/* A texture's segment, mapped for reading by the importer. */
class Segment final {
public:
    explicit Segment(int descriptor)
    {
        struct stat info {};
        require(::fstat(descriptor, &info) == 0, "the segment has no size");
        size_ = static_cast<std::size_t>(info.st_size);
        mapping_ = ::mmap(nullptr, size_, PROT_READ, MAP_SHARED, descriptor, 0);
        require(mapping_ != MAP_FAILED, "the segment could not be mapped");
        ::close(descriptor);
    }

    ~Segment() { ::munmap(mapping_, size_); }
    Segment(const Segment&) = delete;
    Segment& operator=(const Segment&) = delete;

    /* The first texel of a row; the rows are `size` texels apart. */
    [[nodiscard]] const std::uint8_t* row(std::uint32_t index) const
    {
        require(static_cast<std::size_t>(index + 1U) * size * 4U <= size_,
            "the segment is smaller than the texture");
        return static_cast<const std::uint8_t*>(mapping_) +
            static_cast<std::size_t>(index) * size * 4U;
    }

private:
    void* mapping_ = nullptr;
    std::size_t size_ = 0;
};

/* The segment of a texture exported to its importer; null where the host does
 * not export a texture this way. */
[[nodiscard]] std::unique_ptr<Segment> exportOf(Env& env, std::uint32_t id)
{
    std::uint32_t type = 0;
    int descriptor = -1;
    if (env.renderer.exportResourceBlob(id, type, descriptor) != 0 ||
        descriptor < 0)
        return nullptr;
    return std::make_unique<Segment>(descriptor);
}

/* A context's fence retires with that context's own work: the reader's, made
 * after the writer's draw, does not wait behind the compile. */
void fencesRetireByContext(Env& env)
{
    Scene scene(env, env.writer, writerContext);
    const auto slow = scene.draw();
    const auto quick = asyncFence(env, readerContext);
    awaitFence(env, readerContext, quick);
    require(fenceBusy(env, writerContext, slow),
        "the reader's fence retired only after the writer's draw had run");
    scene.finish(slow);
}

/* A context clears a texture it has attached; the call does not fence. */
void clear(Env& env, Pipeline& pipeline, std::uint32_t context,
    std::uint32_t texture, std::uint8_t red, std::uint8_t green,
    std::uint8_t blue)
{
    const auto surface = pipeline.newHandle();
    Commands commands;
    commands.add(commandCreateObject, objectSurface,
        {surface, texture, virglFormatR8g8b8a8Unorm, 0, 0});
    commands.add(commandSetFramebufferState, 0, {1, 0, surface});
    commands.add(commandClear, 0,
        {4U, bits(red / 255.0F), bits(green / 255.0F), bits(blue / 255.0F),
            bits(1.0F), 0, 0, 0});
    require(commands.submit(env.renderer, context) == 0, "the clear failed");
}

/* The reader clears its texture and fences, without waiting for the fence. */
[[nodiscard]] std::uint64_t clearAndFence(
    Env& env, std::uint32_t texture, std::uint8_t red, std::uint8_t green,
    std::uint8_t blue)
{
    clear(env, env.reader, readerContext, texture, red, green, blue);
    return asyncFence(env, readerContext);
}

[[nodiscard]] bool hasColour(
    const Segment& segment, std::uint8_t red, std::uint8_t green,
    std::uint8_t blue)
{
    const std::uint8_t* const texel = segment.row(0);
    return std::abs(texel[0] - red) <= 1 && std::abs(texel[1] - green) <= 1 &&
        std::abs(texel[2] - blue) <= 1;
}

/* Each context writes a texture its importer reads from a segment. The
 * writer's draw is queued behind a compile, and the writer then clears its
 * texture again and has no fence yet, so the texture's copy to the segment is
 * owed. The reader's fence carries the reader's copy and retires with the
 * reader's own work, without the writer's; the writer's fence, when it comes,
 * carries the writer's copy. The reader's first copy compiles what it needs,
 * which takes as long as the writer's draw, so it runs once before the
 * writer's. */
void exportsOfOthers(Env& env)
{
    Scene scene(env, env.writer, writerContext);
    Output own(env, scene.target() + 100);
    const auto writerSegment = exportOf(env, scene.target());
    const auto ownSegment = exportOf(env, own.id());
    if (!writerSegment || !ownSegment) {
        std::fputs("shared-memory export: textures are not exported on this "
                   "host\n",
            stderr);
        return;
    }
    awaitFence(env, readerContext, clearAndFence(env, own.id(), 255, 0, 0));
    require(hasColour(*ownSegment, 255, 0, 0),
        "the reader's fence did not carry the copy of its texture");

    const auto slow = scene.draw();
    clear(env, env.writer, writerContext, scene.target(), 10, 200, 30);

    awaitFence(env, readerContext, clearAndFence(env, own.id(), 64, 128, 191));
    require(fenceBusy(env, writerContext, slow),
        "the reader's fence waited for the writer's draw: the copy of the "
        "writer's texture to its segment was carried by the reader's fence");
    require(hasColour(*ownSegment, 64, 128, 191),
        "the reader's fence did not carry the copy of its texture");

    awaitFence(env, writerContext, asyncFence(env, writerContext));
    require(hasColour(*writerSegment, 10, 200, 30),
        "the writer's fence did not carry the copy of its texture");
}

/* The display asks for the Metal texture of a scanout while the writer's draw
 * is still queued behind its compile. The answer is "not yet", at once: the
 * request comes from the one thread that serves every guest context, so
 * waiting for the compile would hold up all of them. Once the writer's fence
 * has retired the texture is named. */
void aTextureTheWriterHasNotSubmittedIsNotReady(Env& env)
{
    Scene scene(env, env.writer, writerContext);
    const auto slow = scene.draw();
    VirglRenderer::NativeTexture native;
    const auto begin = std::chrono::steady_clock::now();
    const int busy = env.renderer.resourceMetalTexture(scene.target(), native);
    const auto asked = std::chrono::steady_clock::now() - begin;
    std::fprintf(stderr, "a texture queued behind a compile answered %d in %lld ms\n",
        busy,
        static_cast<long long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(asked).count()));
    if (busy == ENOTSUP || busy == EINVAL) {
        std::fputs("resource Metal texture: not named on this host\n", stderr);
        scene.finish(slow);
        return;
    }
    require(busy == EAGAIN,
        "a texture the writer's queued draw would write was named or refused "
        "for another reason");
    require(asked < std::chrono::milliseconds {10},
        "naming a texture waited for the writer's compile");
    require(native.texture == nullptr, "a texture that is not ready was named");
    require(fenceBusy(env, writerContext, slow),
        "the writer's draw had run, so the case orders nothing");

    scene.finish(slow);
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds {5};
    int named = EAGAIN;
    while (named == EAGAIN && std::chrono::steady_clock::now() < end) {
        named = env.renderer.resourceMetalTexture(scene.target(), native);
        if (named == EAGAIN)
            std::this_thread::sleep_for(std::chrono::milliseconds {1});
    }
    require(named == 0 && native.texture != nullptr,
        "the texture was not named after the writer's fence retired");
}

/* The host segments of `bytes` bytes that this process holds mapped: untagged
 * regions of exactly that size that are shared memory. A segment the renderer made for
 * a coherent buffer or an exported texture is one for as long as the renderer
 * keeps its pages mapped, which is until the last reference to it is dropped
 * (its descriptor is closed with its resource, long before that); the case
 * that counts them picks a size that nothing else in the process uses. */
[[nodiscard]] unsigned segmentsOfSize(std::uint64_t bytes)
{
    unsigned count = 0;
    std::uint64_t address = 0;
    for (;;) {
        proc_regioninfo region {};
        const int got = ::proc_pidinfo(::getpid(), PROC_PIDREGIONINFO, address,
            &region, static_cast<int>(sizeof(region)));
        if (got != static_cast<int>(sizeof(region)))
            return count;
        /* A mapping of a segment carries no memory tag; the drivers' own
         * allocations of the same size do. */
        if (region.pri_size == bytes && region.pri_user_tag == 0 &&
            (region.pri_share_mode == SM_SHARED ||
                region.pri_share_mode == SM_TRUESHARED))
            ++count;
        address = region.pri_address + region.pri_size;
    }
}

/* Gives back what the host drivers hold for finished work until the process
 * holds no segment of `bytes` bytes: a driver releases what it made over host
 * memory when it destroys it, and does so when a context next goes over its
 * finished batches. */
void awaitReleased(std::uint64_t bytes)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds {30};
    while (segmentsOfSize(bytes) != 0) {
        (void)VirglRenderer::reclaimCachedMemory();
        require(std::chrono::steady_clock::now() < end,
            "the memory of a released resource was never freed");
        std::this_thread::sleep_for(std::chrono::milliseconds {5});
    }
}

/* A persistent, coherent buffer of `bytes` bytes that the blob id names. */
[[nodiscard]] int createCoherentBuffer(
    Env& env, std::uint32_t context, std::uint32_t blobId, std::uint64_t bytes)
{
    constexpr std::uint32_t commandPipeResourceCreate = 48;
    constexpr std::uint32_t pipeBuffer = 0;
    constexpr std::uint32_t virglFormatR8Unorm = 64;
    constexpr std::uint32_t virglBindVertexBuffer = 1U << 4U;
    constexpr std::uint32_t mapPersistentCoherent = (1U << 1U) | (1U << 2U);
    const std::vector<std::uint32_t> words {
        (11U << 16U) | commandPipeResourceCreate, pipeBuffer,
        virglFormatR8Unorm, virglBindVertexBuffer,
        static_cast<std::uint32_t>(bytes), 1, 1, 1, 0, 0,
        mapPersistentCoherent, blobId,
    };
    return env.renderer.submit(context,
        {reinterpret_cast<const std::uint8_t*>(words.data()),
            words.size() * sizeof(std::uint32_t)});
}

/* What a guest GL application does to map a coherent buffer: creates it, takes
 * it as a blob, and gets the host pages behind it as shared memory. Returns
 * whether the pages were the host's (the buffer was pinned); the buffer is
 * left to the caller to release. */
[[nodiscard]] bool pinnedBuffer(Env& env, std::uint32_t context,
    std::uint32_t id, std::uint64_t bytes)
{
    if (createCoherentBuffer(env, context, id, bytes) != 0)
        return false;
    if (env.renderer.createResourceBlob(VirglRenderer::ResourceBlob {
            .resourceId = id,
            .contextId = context,
            .memory = uml::gpu::protocol::blobMemoryHost3d,
            .flags = uml::gpu::protocol::blobFlagMappable,
            .blobId = id,
            .size = bytes,
        }) != 0)
        return false;
    int fd = -1;
    std::uint32_t type = 0;
    const bool pinned = env.renderer.exportResourceBlob(id, type, fd) == 0 &&
        fd >= 0 && type == VirglRenderer::sharedMemoryBlobDescriptor;
    if (fd >= 0)
        ::close(fd);
    return pinned;
}

/* A coherent buffer is created, taken as a blob and released. */
[[nodiscard]] bool pinnedBufferRoundTrip(Env& env, std::uint32_t context,
    std::uint32_t id, std::uint64_t bytes)
{
    const bool pinned = pinnedBuffer(env, context, id, bytes);
    env.renderer.unrefResource(id);
    return pinned;
}

/* The host memory of a buffer that is released while a command that reads it
 * is still queued behind another context's compile, in the context that
 * queued it, stays mapped until that command has run, and is released after
 * it: the driver's own count of what it reads, with nothing to wait for.
 * Mutants: the memory is unmapped when the resource is destroyed, or when the
 * driver is told to release it only, or it is never released. */
void releasedMemoryOutlivesTheReadersQueue(Env& env)
{
    Scene scene(env, env.writer, writerContext);
    /* Five host pages: no other segment of the process is this big. */
    constexpr std::uint64_t bytes = 5U * 16384U;
    constexpr std::uint32_t source = 41000;
    constexpr std::uint32_t copy = 41001;
    awaitReleased(bytes);
    if (!pinnedBuffer(env, writerContext, source, bytes) ||
        !pinnedBuffer(env, writerContext, copy, bytes)) {
        std::fputs("pinned buffers: this host does not pin coherent buffers\n",
            stderr);
        env.renderer.unrefResource(source);
        env.renderer.unrefResource(copy);
        return;
    }
    require(segmentsOfSize(bytes) == 2,
        "the two pinned buffers did not each hold a segment");

    const auto slow = scene.draw();
    Commands commands;
    commands.add(commandResourceCopyRegion, 0,
        {copy, 0, 0, 0, 0, source, 0, 0, 0, 0, static_cast<std::uint32_t>(bytes),
            1, 1});
    require(commands.submit(env.renderer, writerContext) == 0,
        "the copy of the pinned buffer failed");
    env.renderer.unrefResource(source);
    env.renderer.unrefResource(copy);
    require(fenceBusy(env, writerContext, slow),
        "the writer's draw had run, so the case orders nothing");
    std::this_thread::sleep_for(std::chrono::milliseconds {20});
    require(segmentsOfSize(bytes) == 2,
        "the host memory of a released resource was freed while a command "
        "that reads it was queued");
    scene.finish(slow);
    awaitReleased(bytes);
}

/* The writer's context goes away with its draw still compiling and the reader
 * already waiting behind it: the reader is not left waiting for a draw that no
 * context will submit, and reads what the writer drew, as does a reader that
 * comes after the writer is gone. */
void writerDestroyed(Env& env)
{
    Scene scene(env, env.writer, writerContext);
    Output output(env, scene.target() + 100);
    Output later(env, scene.target() + 101);
    scene.shareWith(readerContext);
    (void)scene.draw();
    Commands commands;
    commands.add(commandResourceCopyRegion, 0,
        {output.id(), 0, 0, 0, 0, scene.target(), 0, 0, 0, 0, size, size, 1});
    require(commands.submit(env.renderer, readerContext) == 0, "the copy failed");
    env.renderer.destroyContext(writerContext);
    waitFor(env, readerContext);
    requirePicture(output.read(), scene.expected(),
        "a copy queued behind a context that was then destroyed did not read "
        "what it drew");

    Commands after;
    after.add(commandResourceCopyRegion, 0,
        {later.id(), 0, 0, 0, 0, scene.target(), 0, 0, 0, 0, size, size, 1});
    require(after.submit(env.renderer, readerContext) == 0,
        "the second copy failed");
    waitFor(env, readerContext);
    requirePicture(later.read(), scene.expected(),
        "a copy of what a destroyed context drew did not read it");
}

/* The time a hold gives the renderer to settle is the most it waits, also
 * when the context with the work is the one that is current: the writer's
 * draws are three compiles in one batch, a timed wait on its fence would last
 * for all of them, and a quiesce of 50 ms is back in about that, with the work
 * still there and the renderer's promise that nothing it holds is freed
 * early. A quiesce whose time is over has put a fence nowhere. Once the work
 * is done a quiesce succeeds.
 * (One batch: leaving a context flushes it, and a flush into a queue with no
 * batch left waits for the driver thread, which every switch of the renderer
 * does; the case is about the quiesce's own waiting.)
 * Mutants: the quiesce waits for the current context's fence with the
 * driver's own timed wait, or walks the contexts after its time. */
void quiesceEndsAtItsTime(Env& env)
{
    Scene scene(env, env.writer, writerContext);
    using Clock = std::chrono::steady_clock;
    const auto began = Clock::now();
    const std::uint64_t last = scene.draw(false, 0, 3);
    const auto asked = Clock::now();
    const int result = env.renderer.quiesce(std::chrono::milliseconds {50});
    const auto took = Clock::now() - asked;
    scene.finish(last);
    const auto total = Clock::now() - began;
    require(total > std::chrono::milliseconds {250},
        "the writer's draws were done too soon to order anything");
    require(result == ETIMEDOUT,
        "a quiesce of work that was still compiling did not say it timed out");
    require(took < std::chrono::milliseconds {200} && took * 2 < total,
        "a quiesce ran on after its time while the current context compiled");
    require(env.renderer.quiesce(std::chrono::milliseconds {0}) == ETIMEDOUT,
        "a quiesce with no time left did not say so");
    require(env.renderer.quiesce(std::chrono::milliseconds {5000}) == 0,
        "a quiesce of work that had finished did not succeed");
}

using Clock = std::chrono::steady_clock;

[[nodiscard]] long long milliseconds(Clock::duration time)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(time).count();
}

struct Churn {
    unsigned pinned {};
    Clock::duration longest {};
    /* The writer's draws were still behind their compile when the churn was
     * done, which is what lets the case order anything. */
    bool behind {};
};

constexpr const char* ordersNothing =
    "the writer's draws were done before the churn was, so the case orders nothing";

struct Step {
    unsigned rounds {};
    std::uint64_t bytes {};
};

/* Creates, takes as a blob and releases `rounds` buffers of `bytes` bytes, for
 * each step, that the guest maps, while the writer's six fresh draws compile.
 * With `held` the buffers are the compiling context's own: their release is
 * queued behind its compile, and the host memory stays retired until that is
 * over, which only the bound of the kind allows for. With `settle` the memory
 * the driver has finished with is given back around the churn, as a guest's
 * idle time does; without it the churn is all the host is asked. */
[[nodiscard]] Churn churn(Env& env, Scene& scene, std::uint32_t& next,
    std::initializer_list<Step> steps, bool held, bool settle)
{
    if (settle) {
        for (const Step& step : steps)
            awaitReleased(step.bytes);
    }
    const std::uint32_t context = held ? writerContext : readerContext;
    std::uint64_t last = 0;
    for (unsigned draw = 0; draw < 6; ++draw)
        last = scene.draw(false, 1000U + 100U * draw + static_cast<unsigned>(next));
    Churn result;
    unsigned rounds = 0;
    const auto started = Clock::now();
    for (const Step& step : steps) {
        for (unsigned round = 0; round < step.rounds; ++round, ++rounds) {
            const auto began = Clock::now();
            if (pinnedBufferRoundTrip(env, context, next++, step.bytes))
                ++result.pinned;
            /* The first round is the first command of the reader after the
             * writer's draws, which waits for them to reach the GPU, as the
             * ordering of the contexts requires. */
            if (rounds != 0)
                result.longest = std::max(result.longest, Clock::now() - began);
        }
    }
    result.behind = fenceBusy(env, writerContext, last);
    std::fprintf(stderr, "pinned memory: %u rounds took %lld ms, the writer %s\n", rounds,
        milliseconds(Clock::now() - started),
        result.behind ? "was still behind its compile" : "was done");
    scene.finish(last);
    if (settle) {
        for (const Step& step : steps)
            awaitReleased(step.bytes);
    }
    return result;
}

/* While one context compiles for a long time and another keeps creating and
 * releasing buffers the guest maps, buffers are pinned and no creation
 * waits for the compile: the host memory the compiling context may still
 * read is kept by the driver's own count, and what the reader's own finished
 * batches hold is given back before a buffer that the guest maps is refused
 * a pin. A buffer the guest maps cannot be copied, so none of them loses its
 * map when the memory released behind the compile (160 MiB, past the ceiling
 * of 128 MiB that the other pages stop at and within the bound of this kind)
 * is more than a trim can give back; once the work is done the memory is all
 * released and buffers are pinned again.
 * Mutants: a creation waits for the GPU (glFinish), a buffer is bound by the
 * ceiling of the other pages (the 160 MiB case, with the renderer relinked),
 * or the memory is not released. */
void pinnedMemoryIsNotRefusedWhileAnotherContextCompiles(Env& env)
{
    Scene scene(env, env.writer, writerContext);
    constexpr std::uint32_t firstId = 40000;
    std::uint32_t next = firstId;
    if (!pinnedBufferRoundTrip(env, readerContext, next++, 16384)) {
        std::fputs("pinned buffers: this host does not pin coherent buffers\n",
            stderr);
        return;
    }

    /* Three host pages at a time, many of them. */
    const auto small = churn(env, scene, next, {{120, 3U * 16384U}}, false, true);
    std::fprintf(stderr, "pinned memory: %u of 120 buffers of 48 KiB pinned, longest creation %lld ms\n",
        small.pinned, milliseconds(small.longest));
    require(small.longest < std::chrono::milliseconds {250},
        "a buffer's creation waited for the other context's work");
    require(small.pinned == 120, "a buffer was not pinned while another context compiled");
    require(small.behind, ordersNothing);
    /* Eight MiB at a time, twenty of them, the compiling context's own:
     * 160 MiB, which is past the ceiling of the others and within this kind's
     * own. Every one of them is mapped by the guest, and every map has a
     * buffer to be made over. */
    const auto large = churn(env, scene, next, {{20, 8U << 20U}}, true, true);
    std::fprintf(stderr, "pinned memory: %u of 20 buffers of 8 MiB pinned, longest creation %lld ms\n",
        large.pinned, milliseconds(large.longest));
    require(large.longest < std::chrono::milliseconds {250},
        "a large buffer's creation waited for the other context's work");
    require(large.pinned == 20,
        "a large buffer was not pinned while another context compiled and the "
        "retired memory was below the ceiling of its own kind");
    require(large.behind, ordersNothing);
    require(pinnedBufferRoundTrip(env, readerContext, next++, 4U << 20U),
        "a buffer was not pinned again once the memory had come back");
}

/* The compiling context releases more buffers than the bound of their kind
 * holds (80 of 4 MiB, 320 MiB, behind the compile): the creations past the
 * ceiling ask its driver thread to give back what its finished batches hold,
 * and a creation past the bound of the kind is refused, but none of them waits
 * for the compile. Each of those asks takes one slot of a queue of 24 batches
 * that the compile fills, so one ask per creation would stand a creation behind
 * the whole compile.
 * Mutant: every creation above the ceiling asks. */
void creationsAboveTheCeilingDoNotWaitForTheCompile(Env& env)
{
    Scene scene(env, env.writer, writerContext);
    std::uint32_t next = 41000;
    if (!pinnedBufferRoundTrip(env, readerContext, next++, 16384)) {
        std::fputs("pinned buffers: this host does not pin coherent buffers\n",
            stderr);
        return;
    }
    const auto many = churn(env, scene, next, {{80, 4U << 20U}}, true, true);
    std::fprintf(stderr, "pinned memory: %u of 80 buffers of 4 MiB pinned, longest creation %lld ms\n",
        many.pinned, milliseconds(many.longest));
    require(many.longest < std::chrono::milliseconds {250},
        "a creation above the ceiling waited for the other context's work");
    require(many.behind, ordersNothing);
    /* The bound of the kind, 256 MiB, holds 64 of them. */
    require(many.pinned >= 64,
        "buffers within the bound of their kind were not pinned");
}

/* A trim is asked for once for as long as the retired pages stand above the
 * ceiling, and again for the next time they do: the first creation that finds
 * the ceiling passed is the one to ask, those after it find that it has been
 * asked, and the ask comes back when the pages are at the ceiling or below it
 * again, however they got there.
 * Mutants: every creation asks; the ask is never given back; the ask is given
 * back before the pages are at the ceiling. */
void theTrimIsAskedOncePerExcursion(Env&)
{
    constexpr std::uint64_t step = 16ULL << 20U;
    std::uint64_t added = 0;
    const auto retire = [&added](std::uint64_t bytes) {
        virgl_host_memory_retire_bytes(bytes);
        added += bytes;
    };
    const auto unretire = [&added](std::uint64_t bytes) {
        virgl_host_memory_unretire_bytes(bytes);
        added -= bytes;
    };
    require(virgl_host_memory_may_pin(0), "the pages were above the ceiling to begin with");
    // Past the ceiling, and by more than one step.
    while (virgl_host_memory_may_pin(0))
        retire(step);
    retire(step);
    require(virgl_host_memory_claim_trim(), "the first creation past the ceiling did not ask");
    for (unsigned creation = 0; creation < 5; ++creation)
        require(!virgl_host_memory_claim_trim(),
            "a creation past the ceiling asked again before the pages were back at it");
    // Some of the pages come back, and the rest are still above the ceiling.
    unretire(step);
    require(!virgl_host_memory_may_pin(0), "the pages were not above the ceiling");
    require(!virgl_host_memory_claim_trim(),
        "the ask came back while the pages were still above the ceiling");
    // The rest of the excursion ends at the ceiling.
    unretire(step);
    require(virgl_host_memory_may_pin(0), "the pages were not back at the ceiling");
    require(virgl_host_memory_claim_trim(),
        "the ask did not come back when the pages were at the ceiling again");
    require(!virgl_host_memory_claim_trim(), "the ask came back twice for one excursion");
    // A second excursion begins from the ceiling, whatever was asked before.
    retire(step);
    require(virgl_host_memory_claim_trim(),
        "the next excursion above the ceiling did not ask");
    unretire(added);
}

/* The test binary takes one selector, so the child is told by its
 * environment. */
constexpr const char* selector = "gpu-cross-context-order";
constexpr const char* childVariable = "UML_ORDER_TEST_CHILD";
constexpr const char* trimMode = "trim";
constexpr auto childBudget = std::chrono::seconds {150};
/* Creations of the child past the ceiling, and the most batches one context
 * may flush for them: the first creation past it asks, and the others find
 * that it has been asked. The host's own trims, at the end of a run, come
 * with it. */
constexpr unsigned creationsPastTheCeiling = 4U + 48U;
constexpr unsigned trimsAllowed = 1U + 3U;

/* The body of the child: the creations above the ceiling that the case above
 * makes, and no more of what the host does with its trims. */
void creationsAboveTheCeiling(Env& env)
{
    Scene scene(env, env.writer, writerContext);
    std::uint32_t next = 42000;
    /* 160 MiB, the compiling context's own, then forty-eight more buffers of
     * three pages, all above the ceiling of 128 MiB. */
    const auto made = churn(env, scene, next,
        {{20, 8U << 20U}, {48, 3U * 16384U}}, true, false);
    require(made.pinned == 20 + 48, "a buffer above the ceiling was not pinned");
    require(made.behind, ordersNothing);
    std::fprintf(stderr, "pinned memory: longest creation above the ceiling %lld ms\n",
        milliseconds(made.longest));
}

/* The batches that each context flushed for a trim while the child made its
 * creations above the ceiling, from Mesa's statistics. */
[[nodiscard]] std::vector<unsigned> trimFlushes(const std::string& log)
{
    std::vector<unsigned> counts;
    std::size_t at = 0;
    while ((at = log.find("tc: ", at)) != std::string::npos) {
        unsigned count = 0;
        int matched = 0;
        (void)std::sscanf(log.c_str() + at, "tc: %u batches flushed by a trim%n", &count, &matched);
        if (matched != 0)
            counts.push_back(count);
        at += 4;
    }
    return counts;
}

/* A context that creates buffers past the ceiling of the pages the driver
 * still holds asks its driver thread to give them back once, and not once per
 * creation: a trim is a batch of the context's queue, and a queue that the
 * compile fills stands every later call behind the compile. The child makes
 * 20 buffers of 8 MiB, which pass the ceiling at the seventeenth, and 48
 * more, all the compiling context's own, and Mesa says how many batches each
 * context flushed for a trim.
 * Mutant: every creation above the ceiling asks. */
void creationsAboveTheCeilingAskForOneTrim(Env& env)
{
    std::uint32_t id = 43000;
    if (!pinnedBufferRoundTrip(env, readerContext, id, 16384)) {
        std::fputs("pinned buffers: this host does not pin coherent buffers\n",
            stderr);
        return;
    }
    const auto run = uml::gpu::testing::runChildWithStatistics(
        {selector}, {std::string {childVariable} + "=" + trimMode}, childBudget);
    require(run.code == 0, "the child that creates buffers above the ceiling failed");
    const auto counts = trimFlushes(run.log);
    require(!counts.empty(), "the child's contexts did not report their trims");
    unsigned most = 0;
    for (const unsigned count : counts)
        most = std::max(most, count);
    std::fprintf(stderr,
        "pinned memory: %u creations above the ceiling, a context flushed %u batches for trims\n",
        creationsPastTheCeiling, most);
    require(most <= trimsAllowed,
        "a context flushed a batch for a trim at more than one in every creation "
        "above the ceiling");
}

struct Case {
    const char* name;
    void (*run)(Env&);
};

} // namespace

int main()
{
    std::unique_ptr<VirglRenderer> renderer;
    try {
        renderer = std::make_unique<VirglRenderer>();
    } catch (const std::exception& error) {
        return skipWithoutRenderer(error);
    }
    require(renderer->createContext(writerContext, virgl2CapsetId, "writer") == 0,
        "the writer's context could not be created");
    Pipeline writer(*renderer);
    require(renderer->createContext(readerContext, virgl2CapsetId, "reader") == 0,
        "the reader's context could not be created");
    Pipeline reader(*renderer, copyFragmentShader, readerContext, readerVertexBuffer);
    Env env {*renderer, writer, reader};

    if (const char* const child = std::getenv(childVariable);
        child != nullptr && std::strcmp(child, trimMode) == 0) {
        Watchdog watchdog {child, caseLimit};
        creationsAboveTheCeiling(env);
        return 0;
    }

    const Case cases[] = {
        {"an upload after another context's zero fill", uploadAfterClear},
        {"a copy", copy},
        {"a blit", blit},
        {"a read on the renderer's context", hostRead},
        {"a transfer through the reader", transferFromHost},
        {"a draw with the texture already bound", boundTexture},
        {"each context reading the other's", eachReadsTheOthers},
        {"fences retiring by context", fencesRetireByContext},
        {"exports of other contexts", exportsOfOthers},
        {"a texture queued behind a compile is not ready",
            aTextureTheWriterHasNotSubmittedIsNotReady},
        {"released memory outliving the reader's queue",
            releasedMemoryOutlivesTheReadersQueue},
        {"a quiesce ending at its time", quiesceEndsAtItsTime},
        {"the trim is asked once per excursion above the ceiling",
            theTrimIsAskedOncePerExcursion},
        {"pinned memory not refused while another context compiles",
            pinnedMemoryIsNotRefusedWhileAnotherContextCompiles},
        {"a creation above the ceiling does not wait for the compile",
            creationsAboveTheCeilingDoNotWaitForTheCompile},
        {"creations above the ceiling ask for one trim",
            creationsAboveTheCeilingAskForOneTrim},
        /* Last: it destroys the writer's context. */
        {"a destroyed writer", writerDestroyed},
    };
    for (const auto& test : cases) {
        ++env.variant;
        Watchdog watchdog {test.name, caseLimit};
        test.run(env);
        std::fprintf(stderr, "context order: %s: ok\n", test.name);
    }
    return 0;
}
