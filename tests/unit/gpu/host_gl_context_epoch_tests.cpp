// SPDX-License-Identifier: GPL-2.0-or-later

// Each host GL context runs its calls on a driver thread of its own, so the
// work a context queued on a buffer or a texture runs only when that thread
// reaches it, which can be a compile later. Another context that works on the
// same object orders its own driver thread, and a caller that touches the
// object itself, after the work that is still queued, behind what the first
// context has handed to the GPU.
//
// The contract under test is that wait, observed as time: a fresh fragment
// shader holds the writer's driver thread for a hundred milliseconds or more,
// so a call that has to wait for the writer's work takes that long and one that
// does not returns at once. Each row names the call that must wait, and the
// work that the wait was missing for.
//
//  - a context that queued a copy of the object after another context's work,
//    and then maps it itself without synchronizing, waits for that work too:
//    its own queued copy does not hide it;
//  - a buffer range the writer flushed explicitly, and a buffer it unmapped
//    without synchronization, are the writer's work on the buffer, which
//    another context's copy of the buffer waits for; and
//  - a host-pointer image over the caller's own pages does not make the
//    contexts of its share group hand their work to the GPU synchronously: a
//    fence and a switch of context stay asynchronous.

#include "host_gl_test_support.hpp"
#include "require.hpp"
#include "watchdog.hpp"

#include <epoxy/egl.h>
#include <epoxy/gl.h>

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifndef EGL_HOST_POINTER_MESA
#define EGL_HOST_POINTER_MESA 0x3293
#define EGL_HOST_POINTER_PITCH_MESA 0x3294
#define EGL_HOST_POINTER_OFFSET_MESA 0x3295
#endif
#ifndef EGL_HOST_POINTER_SIZE_MESA
#define EGL_HOST_POINTER_SIZE_MESA 0x3296
#endif

namespace {

using Clock = std::chrono::steady_clock;
using uml::gpu::testing::colourTarget;
using uml::gpu::testing::compileShader;
using uml::gpu::testing::glContextParameters;
using uml::gpu::testing::linkProgram;
using uml::gpu::testing::skip;
using uml::gpu::testing::TextureStorage;
using uml::testing::require;
using namespace std::chrono_literals;

constexpr GLsizei side = 64;
constexpr GLsizeiptr bufferBytes = 4096;
constexpr std::int32_t fourccAbgr8888 = 0x34324241;
// A draw that is the first use of its fragment shader must hold the driver
// thread this long, or the case would order nothing.
constexpr auto compileAtLeast = 40ms;
constexpr auto caseLimit = 90s;

[[nodiscard]] double milliseconds(Clock::duration span) noexcept
{
    return std::chrono::duration<double, std::milli>(span).count();
}

/* One context's way to occupy its driver thread: a draw with a fragment shader
 * that has never run. The program and the target are made in the context that
 * draws. */
class SlowDraw final {
public:
    SlowDraw()
    {
        target_ = colourTarget(side, side, TextureStorage::immutable);
        require(target_.complete, "the target is not complete");
        glGenVertexArrays(1, &array_);
        glBindVertexArray(array_);
        glViewport(0, 0, side, side);
    }

    SlowDraw(const SlowDraw&) = delete;
    SlowDraw& operator=(const SlowDraw&) = delete;

    /* Queues the draw; what the driver thread does with it is its own. */
    void queue()
    {
        char constant[32];
        std::snprintf(constant, sizeof(constant), "%.7f", ++variant_ * 1.0e-6);
        // Long enough that the driver's compiler takes its time over it, and
        // different from every earlier one in a constant it cannot fold away.
        std::string body;
        for (unsigned step = 0; step < 240; ++step) {
            body += "   v = fract(sin(v * 12.9898 + " +
                std::to_string(step % 17) + ".37) * 43758.5453) + c;\n";
        }
        const std::string fragment =
            std::string("#version 460 core\n"
                        "out vec4 colour;\n"
                        "void main(void) {\n"
                        "   float c = ") +
            constant +
            ";\n   float v = gl_FragCoord.x * c;\n" + body +
            "   colour = vec4(v, 0.70, 0.15, 1.0);\n}\n";
        const GLuint program = linkProgram({
            compileShader(
                GL_VERTEX_SHADER,
                "#version 460 core\n"
                "void main(void) {\n"
                "   vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
                "   gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
                "}\n"),
            compileShader(GL_FRAGMENT_SHADER, fragment.c_str())});
        glBindFramebuffer(GL_FRAMEBUFFER, target_.framebuffer);
        glUseProgram(program);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        require(glGetError() == GL_NO_ERROR, "the draw failed");
        glDeleteProgram(program);
    }

    /* How long the driver thread takes over a fresh draw. */
    [[nodiscard]] Clock::duration compile()
    {
        queue();
        const auto begin = Clock::now();
        glFinish();
        return Clock::now() - begin;
    }

private:
    static inline unsigned variant_ {};
    uml::gpu::testing::ColourTarget target_;
    GLuint array_ {};
};

/* Two contexts of one share group, driven by this thread one at a time. */
class Rig final {
public:
    Rig()
    {
        if (provider_.display() == nullptr)
            return;
        auto parameters = glContextParameters(4, 6);
        first_ = provider_.createContext(parameters);
        parameters.shared = true;
        second_ = first_ != nullptr ? provider_.createContext(parameters) : nullptr;
    }

    ~Rig()
    {
        (void)provider_.makeCurrent(nullptr);
        if (second_ != nullptr)
            provider_.destroyContext(second_);
        if (first_ != nullptr)
            provider_.destroyContext(first_);
    }

    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    [[nodiscard]] bool ready() const noexcept { return second_ != nullptr; }
    [[nodiscard]] uml::gpu::HostGlProvider& provider() noexcept { return provider_; }
    [[nodiscard]] void* display() noexcept { return provider_.display(); }

    void useFirst() { require(provider_.makeCurrent(first_) == 0, "no first context"); }
    void useSecond() { require(provider_.makeCurrent(second_) == 0, "no second context"); }

private:
    uml::gpu::HostGlProvider provider_;
    void* first_ {};
    void* second_ {};
};

/* The shader the first draw compiles is the slowest, so the case begins with
 * one nobody times. Returns what a fresh draw costs this driver thread. */
[[nodiscard]] Clock::duration warmedCompile(SlowDraw& draw)
{
    (void)draw.compile();
    auto best = draw.compile();
    best = std::min(best, draw.compile());
    std::fprintf(stderr, "a fresh draw holds the driver thread for %.0f ms\n",
        milliseconds(best));
    require(best >= compileAtLeast,
        "a fresh draw was too quick for the case to order anything");
    return best;
}

[[nodiscard]] std::array<std::uint8_t, bufferBytes> contents(std::uint8_t seed)
{
    std::array<std::uint8_t, bufferBytes> bytes {};
    for (std::size_t index = 0; index < bytes.size(); ++index)
        bytes[index] = static_cast<std::uint8_t>(index * 7U + seed);
    return bytes;
}

[[nodiscard]] GLuint pattern(GLenum target, std::uint8_t seed)
{
    const auto bytes = contents(seed);
    GLuint buffer = 0;
    glGenBuffers(1, &buffer);
    glBindBuffer(target, buffer);
    glBufferData(target, bufferBytes, bytes.data(), GL_DYNAMIC_COPY);
    return buffer;
}

[[nodiscard]] GLuint emptyBuffer()
{
    GLuint buffer = 0;
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_COPY_WRITE_BUFFER, buffer);
    glBufferData(GL_COPY_WRITE_BUFFER, bufferBytes, nullptr, GL_DYNAMIC_COPY);
    return buffer;
}

void requireSame(GLuint buffer, const std::uint8_t* expected, const char* what)
{
    std::array<std::uint8_t, bufferBytes> bytes {};
    glBindBuffer(GL_COPY_READ_BUFFER, buffer);
    glGetBufferSubData(GL_COPY_READ_BUFFER, 0, bufferBytes, bytes.data());
    require(std::memcmp(bytes.data(), expected, bytes.size()) == 0, what);
}

/* The first context's copy into a buffer is queued behind a compile and its
 * context is left; the second context queues a copy of the buffer, which
 * stamps the buffer with its own work, and then maps the buffer itself
 * without synchronizing. The map is the caller's own work on the buffer, so it
 * has to wait for what the first context handed to the GPU. */
void aMapWaitsForWhatTheSecondContextWaitsFor(Rig& rig)
{
    rig.useFirst();
    SlowDraw draw;
    const auto compile = warmedCompile(draw);
    const GLuint source = pattern(GL_COPY_READ_BUFFER, 3);
    const GLuint data = emptyBuffer();
    const GLuint copy = emptyBuffer();
    glFinish();

    draw.queue();
    glBindBuffer(GL_COPY_READ_BUFFER, source);
    glBindBuffer(GL_COPY_WRITE_BUFFER, data);
    glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bufferBytes);
    glFlush();

    rig.useSecond();
    glBindBuffer(GL_COPY_READ_BUFFER, data);
    glBindBuffer(GL_COPY_WRITE_BUFFER, copy);
    glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bufferBytes);
    const auto begin = Clock::now();
    void* const mapped = glMapBufferRange(
        GL_COPY_READ_BUFFER, 0, bufferBytes, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
    const auto waited = Clock::now() - begin;
    require(mapped != nullptr, "the map failed");
    std::fprintf(stderr, "an unsynchronized map waited %.0f ms of %.0f ms\n",
        milliseconds(waited), milliseconds(compile));
    require(waited >= compile / 3,
        "a map of a buffer the second context had copied did not wait for the "
        "first context's work on it");
    (void)glUnmapBuffer(GL_COPY_READ_BUFFER);
    glFinish();
    const auto expected = contents(3);
    requireSame(copy, expected.data(), "the copy did not read what the first context wrote");

    const GLuint names[] = {source, data, copy};
    glDeleteBuffers(3, names);
}

/* The first context fills a buffer through a mapping that stays mapped, flushes
 * the range explicitly after a draw that holds its driver thread, and leaves.
 * The explicit flush is the context's work on the buffer, queued behind the
 * draw, so the second context's copy of the buffer waits for it. */
void aCopyWaitsForAnExplicitlyFlushedRange(Rig& rig)
{
    rig.useFirst();
    SlowDraw draw;
    const auto compile = warmedCompile(draw);
    GLuint data = 0;
    glGenBuffers(1, &data);
    glBindBuffer(GL_COPY_READ_BUFFER, data);
    constexpr GLbitfield storage = GL_MAP_WRITE_BIT | GL_MAP_READ_BIT |
        GL_MAP_PERSISTENT_BIT | GL_DYNAMIC_STORAGE_BIT;
    glBufferStorage(GL_COPY_READ_BUFFER, bufferBytes, nullptr, storage);
    const GLuint copy = emptyBuffer();
    auto* const bytes = static_cast<std::uint8_t*>(glMapBufferRange(
        GL_COPY_READ_BUFFER, 0, bufferBytes,
        GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_FLUSH_EXPLICIT_BIT));
    require(bytes != nullptr, "the persistent map failed");
    const auto expected = contents(9);
    std::memcpy(bytes, expected.data(), expected.size());
    // The mapping is older than the draw: it is in an epoch that has been
    // handed over by the time the draw is queued.
    glFinish();

    draw.queue();
    glFlushMappedBufferRange(GL_COPY_READ_BUFFER, 0, bufferBytes);
    glFlush();

    rig.useSecond();
    glBindBuffer(GL_COPY_READ_BUFFER, data);
    glBindBuffer(GL_COPY_WRITE_BUFFER, copy);
    glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bufferBytes);
    const auto begin = Clock::now();
    glFinish();
    const auto waited = Clock::now() - begin;
    std::fprintf(stderr, "a copy after an explicit flush finished in %.0f ms of %.0f ms\n",
        milliseconds(waited), milliseconds(compile));
    require(waited >= compile / 3,
        "a copy of a buffer range the first context flushed explicitly did not "
        "wait for the first context's work");
    requireSame(copy, expected.data(), "the copy did not read the flushed range");

    rig.useFirst();
    glBindBuffer(GL_COPY_READ_BUFFER, data);
    (void)glUnmapBuffer(GL_COPY_READ_BUFFER);
    const GLuint names[] = {data, copy};
    glDeleteBuffers(2, names);
}

/* The same through a map the writer promised no conflict about: the unmap is
 * the writer's work on the buffer all the same. */
void aCopyWaitsForAnUnsynchronizedUnmap(Rig& rig)
{
    rig.useFirst();
    SlowDraw draw;
    const auto compile = warmedCompile(draw);
    const GLuint data = emptyBuffer();
    const GLuint copy = emptyBuffer();
    glBindBuffer(GL_COPY_READ_BUFFER, data);
    auto* const bytes = static_cast<std::uint8_t*>(glMapBufferRange(
        GL_COPY_READ_BUFFER, 0, bufferBytes,
        GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT));
    require(bytes != nullptr, "the unsynchronized map failed");
    const auto expected = contents(21);
    std::memcpy(bytes, expected.data(), expected.size());
    glFinish();

    draw.queue();
    require(glUnmapBuffer(GL_COPY_READ_BUFFER) == GL_TRUE, "the unmap failed");
    glFlush();

    rig.useSecond();
    glBindBuffer(GL_COPY_READ_BUFFER, data);
    glBindBuffer(GL_COPY_WRITE_BUFFER, copy);
    glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bufferBytes);
    const auto begin = Clock::now();
    glFinish();
    const auto waited = Clock::now() - begin;
    std::fprintf(stderr, "a copy after an unsynchronized unmap finished in %.0f ms of %.0f ms\n",
        milliseconds(waited), milliseconds(compile));
    require(waited >= compile / 3,
        "a copy of a buffer the first context unmapped without synchronization "
        "did not wait for the first context's work");
    requireSame(copy, expected.data(), "the copy did not read what was mapped");

    const GLuint names[] = {data, copy};
    glDeleteBuffers(2, names);
}

class HostPages final {
public:
    HostPages(std::size_t pitch, std::size_t rows)
        : bytes_ {pitch * rows}
    {
        base_ = static_cast<std::uint8_t*>(::mmap(nullptr, bytes_,
            PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0));
        require(base_ != MAP_FAILED, "the pages could not be mapped");
        std::memset(base_, 0x5a, bytes_);
    }
    ~HostPages() { ::munmap(base_, bytes_); }
    HostPages(const HostPages&) = delete;
    HostPages& operator=(const HostPages&) = delete;

    [[nodiscard]] std::uint8_t* base() const noexcept { return base_; }
    [[nodiscard]] std::size_t size() const noexcept { return bytes_; }

private:
    std::size_t bytes_;
    std::uint8_t* base_ {};
};

/* A texture over the caller's own pages is not another context's shared
 * allocation: a fence after a draw that holds the driver thread, and the
 * switch to another context, hand the work over without waiting for it. */
void aHostPointerImageKeepsTheHandOverAsynchronous(Rig& rig)
{
    rig.useFirst();
    auto* const display = static_cast<EGLDisplay>(rig.display());
    const char* const extensions = eglQueryString(display, EGL_EXTENSIONS);
    if (extensions == nullptr ||
        std::strstr(extensions, "EGL_MESA_image_host_pointer") == nullptr) {
        std::fputs("host-pointer images are not offered on this host\n", stderr);
        return;
    }
    SlowDraw draw;
    const auto compile = warmedCompile(draw);

    constexpr std::size_t width = 256;
    constexpr std::size_t height = 256;
    const HostPages pages {width * 4, height};
    const EGLint attributes[] = {
        EGL_WIDTH, static_cast<EGLint>(width),
        EGL_HEIGHT, static_cast<EGLint>(height),
        EGL_LINUX_DRM_FOURCC_EXT, fourccAbgr8888,
        EGL_HOST_POINTER_PITCH_MESA, static_cast<EGLint>(width * 4),
        EGL_HOST_POINTER_SIZE_MESA, static_cast<EGLint>(pages.size()),
        EGL_NONE};
    const EGLImageKHR image = eglCreateImageKHR(display, EGL_NO_CONTEXT,
        EGL_HOST_POINTER_MESA, static_cast<EGLClientBuffer>(pages.base()),
        attributes);
    require(image != EGL_NO_IMAGE_KHR, "the host-pointer image was refused");
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);
    require(glGetError() == GL_NO_ERROR, "the image could not be bound");
    glFinish();

    draw.queue();
    const auto begin = Clock::now();
    const GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    rig.useSecond();
    const auto handed = Clock::now() - begin;
    std::fprintf(stderr, "a fence and a switch took %.0f ms of %.0f ms\n",
        milliseconds(handed), milliseconds(compile));
    require(handed < compile / 3,
        "a fence and a switch of context waited for the work they hand over "
        "once a host-pointer image existed");

    rig.useFirst();
    glDeleteSync(fence);
    glFinish();
    glDeleteTextures(1, &texture);
    (void)eglDestroyImageKHR(display, image);
}

struct Case {
    const char* name;
    void (*run)(Rig&);
};

} // namespace

int main()
{
    Rig rig;
    if (!rig.ready())
        return skip("no host GL contexts that share objects");
    const Case cases[] = {
        {"a map waits for the work its copy waited for",
            aMapWaitsForWhatTheSecondContextWaitsFor},
        {"a copy waits for an explicitly flushed range",
            aCopyWaitsForAnExplicitlyFlushedRange},
        {"a copy waits for an unsynchronized unmap",
            aCopyWaitsForAnUnsynchronizedUnmap},
        {"a host-pointer image keeps the hand-over asynchronous",
            aHostPointerImageKeepsTheHandOverAsynchronous},
    };
    for (const auto& test : cases) {
        uml::testing::Watchdog watchdog {test.name, caseLimit};
        test.run(rig);
        std::fprintf(stderr, "context epoch: %s: ok\n", test.name);
    }
    return 0;
}
