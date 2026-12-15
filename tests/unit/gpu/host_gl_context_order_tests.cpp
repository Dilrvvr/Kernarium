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

#include "host_gl_stream_support.hpp"
#include "host_gl_test_support.hpp"
#include "watchdog.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace uml::gpu::testing::stream;
using uml::gpu::testing::skipWithoutRenderer;
using uml::testing::Watchdog;

constexpr std::uint32_t commandBlit = 16;
constexpr std::uint32_t commandResourceCopyRegion = 17;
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
     * run, and returns the fence of the context's work. */
    [[nodiscard]] std::uint64_t draw()
    {
        const auto view =
            drawer_.createView(base() + 0, virglFormatR8g8b8a8Unorm, 0);
        const auto shader = drawer_.newHandle();
        const auto surface = drawer_.newHandle();
        Commands commands;
        commands.addShader(shader, shaderFragment, freshFragment(seed_));
        commands.add(commandBindShader, 0, {shader, shaderFragment});
        commands.add(commandCreateObject, objectSurface,
            {surface, target(), virglFormatR8g8b8a8Unorm, 0, 0});
        commands.add(commandSetFramebufferState, 0, {1, 0, surface});
        const float half = static_cast<float>(size) / 2.0F;
        commands.add(commandSetViewportState, 0,
            {0, bits(half), bits(half), bits(0.5F), bits(half), bits(half),
                bits(0.5F)});
        commands.add(commandSetSamplerViews, 0, {shaderFragment, 0, view});
        commands.add(commandDrawVbo, 0,
            {0, 4, primitiveTriangleStrip, 0, 1, 0, 0, 0, 0, 0, 3, 0});
        require(commands.submit(env_.renderer, context_) == 0,
            "the writer's draw failed");
        return asyncFence(env_, context_);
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

/* The writer's context goes away with its draw still compiling. */
void writerDestroyed(Env& env)
{
    Scene scene(env, env.writer, writerContext);
    Output output(env, scene.target() + 100);
    scene.shareWith(readerContext);
    (void)scene.draw();
    env.renderer.destroyContext(writerContext);
    Commands commands;
    commands.add(commandResourceCopyRegion, 0,
        {output.id(), 0, 0, 0, 0, scene.target(), 0, 0, 0, 0, size, size, 1});
    require(commands.submit(env.renderer, readerContext) == 0, "the copy failed");
    waitFor(env, readerContext);
    requirePicture(output.read(), scene.expected(),
        "a copy of what a destroyed context drew did not read it");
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

    const Case cases[] = {
        {"an upload after another context's zero fill", uploadAfterClear},
        {"a copy", copy},
        {"a blit", blit},
        {"a read on the renderer's context", hostRead},
        {"a transfer through the reader", transferFromHost},
        {"a draw with the texture already bound", boundTexture},
        {"each context reading the other's", eachReadsTheOthers},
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
