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

#include "host_gl_context_rig.hpp"
#include "host_gl_test_support.hpp"
#include "require.hpp"
#include "watchdog.hpp"

#include <epoxy/egl.h>
#include <epoxy/gl.h>

#include <GL/mesa_glinterop.h>
#include <GL/zink_interop_public.h>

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
#include <thread>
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

using namespace uml::gpu::testing::rig;
using uml::gpu::testing::skip;
using uml::testing::require;

constexpr GLsizeiptr bufferBytes = 4096;
constexpr std::int32_t fourccAbgr8888 = 0x34324241;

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

struct Exported {
    bool offered {};
    bool busy {};
    void* texture {};
};

/* What the current context's export of `texture` to Metal answers: whether
 * the driver offers the export at all, whether it says the texture is busy,
 * and the Metal texture. */
[[nodiscard]] Exported exportMetalTexture(Rig& rig, GLuint texture, std::uint32_t flags)
{
    using ExportObject = PFNMESAGLINTEROPEGLEXPORTOBJECTPROC;
    const auto exportObject = reinterpret_cast<ExportObject>(
        eglGetProcAddress("eglGLInteropExportObjectMESA"));
    if (exportObject == nullptr)
        return {};
    zink_interop_metal_texture metal {.flags = flags};
    mesa_glinterop_export_in in {};
    in.version = 2;
    in.target = GL_TEXTURE_2D;
    in.obj = texture;
    in.access = MESA_GLINTEROP_ACCESS_READ_ONLY;
    in.out_driver_data_size = sizeof(metal);
    in.out_driver_data = &metal;
    mesa_glinterop_export_out out {};
    out.version = 1;
    out.dmabuf_fd = -1;
    const int result = exportObject(
        static_cast<EGLDisplay>(rig.display()), eglGetCurrentContext(), &in, &out);
    if (out.dmabuf_fd >= 0)
        ::close(out.dmabuf_fd);
    if (result != MESA_GLINTEROP_SUCCESS ||
        out.out_driver_data_written < sizeof(metal) || metal.version < 1) {
        return {};
    }
    return {
        .offered = true,
        .busy = (metal.flags & ZINK_INTEROP_METAL_TEXTURE_FLAG_BUSY) != 0,
        .texture = metal.texture,
    };
}

/* The first context's draw into a texture is queued behind a compile and its
 * context is left; the second context exports the texture to Metal. An export
 * that may not wait answers BUSY at once, with no texture, for as long as the
 * work is queued or running, and then names the texture. One that does not
 * say so waits until the first context has handed the work to the GPU, and
 * then names it. */
void anExportThatMayNotWaitSaysBusy(Rig& rig)
{
    rig.useFirst();
    auto* const display = static_cast<EGLDisplay>(rig.display());
    const char* const extensions = eglQueryString(display, EGL_EXTENSIONS);
    if (extensions == nullptr ||
        std::strstr(extensions, "EGL_MESA_gl_interop") == nullptr) {
        std::fputs("the Metal texture export is not offered on this host\n", stderr);
        return;
    }
    SlowDraw draw;
    const auto compile = warmedCompile(draw);
    glFinish();

    draw.queue();
    glFlush();
    rig.useSecond();
    const auto begin = Clock::now();
    const auto first = exportMetalTexture(rig, draw.texture(), ZINK_INTEROP_METAL_TEXTURE_FLAG_NONBLOCKING);
    const auto asked = Clock::now() - begin;
    if (!first.offered) {
        std::fputs("the driver offers no Metal texture export\n", stderr);
        return;
    }
    std::fprintf(stderr, "a non-blocking export answered in %.0f ms of %.0f ms\n",
        milliseconds(asked), milliseconds(compile));
    require(first.busy && first.texture == nullptr,
        "an export that may not wait did not say the texture was busy while "
        "the first context's draw was behind a compile");
    require(asked < compile / 3,
        "an export that may not wait waited for the first context's work");

    auto exported = first;
    const auto limit = Clock::now() + 30s;
    while (exported.busy && Clock::now() < limit) {
        std::this_thread::sleep_for(2ms);
        exported = exportMetalTexture(rig, draw.texture(), ZINK_INTEROP_METAL_TEXTURE_FLAG_NONBLOCKING);
    }
    require(!exported.busy && exported.texture != nullptr,
        "the texture stayed busy after the first context's work was done");
    std::fprintf(stderr, "the texture was named after %.0f ms\n",
        milliseconds(Clock::now() - begin));

    // The same draw, asked for with no flag: the export waits for it.
    rig.useFirst();
    draw.queue();
    glFlush();
    rig.useSecond();
    const auto blockingBegin = Clock::now();
    const auto blocking = exportMetalTexture(rig, draw.texture(), 0);
    const auto waited = Clock::now() - blockingBegin;
    std::fprintf(stderr, "a blocking export waited %.0f ms of %.0f ms\n",
        milliseconds(waited), milliseconds(compile));
    require(!blocking.busy && blocking.texture != nullptr,
        "an export with no flag did not name the texture");
    require(waited >= compile / 3,
        "an export with no flag did not wait for the work queued on the texture");

    rig.useFirst();
    glFinish();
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
        {"an export that may not wait says busy", anExportThatMayNotWaitSaysBusy},
    };
    for (const auto& test : cases) {
        uml::testing::Watchdog watchdog {test.name, caseLimit};
        test.run(rig);
        std::fprintf(stderr, "context epoch: %s: ok\n", test.name);
    }
    return 0;
}
