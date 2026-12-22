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
//    contexts of its share group wait for the work a fence covers: the fence
//    stays asynchronous, while a switch of context waits for the driver thread
//    of the context it leaves, as any switch does; and
//  - a texture whose draw has left its driver thread but has not been
//    submitted by the driver's submit thread is busy for an export that may
//    not wait, and an export that may wait does not answer before the draw is
//    on the GPU;
//  - a texture the GPU is still writing is busy for an export that may not
//    wait, an export that may wait for a frame waits for the GPU for a frame
//    and never for a driver thread, and one that may wait waits for the write
//    to finish; and
//  - what another context's queued draw or copy writes is what a shader image,
//    a uniform block, a storage block and a texture clear of the second
//    context see, which are data and not time.
//
// A switch of context on one thread waits for the driver thread of the context
// it leaves, which would leave nothing queued for a case to order. Where a case
// needs the first context's work still queued, the second context is current on
// a thread of its own while the first stays current on the main one.

#include "host_gl_context_rig.hpp"
#include "host_gl_metal_export.hpp"
#include "host_gl_submit_hold.hpp"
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
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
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

/* The first context's copy into a buffer is queued behind a compile; the second
 * context queues a copy of the buffer, which
 * stamps the buffer with its own work, and then maps the buffer itself
 * without synchronizing. The map is the caller's own work on the buffer, so it
 * has to wait for what the first context handed to the GPU. The second
 * context may have flushed, and copied the buffer again, any number of times
 * before it: each flushed epoch of its own is still behind the first
 * context's work, and a later one stands in for it. */
void mapWaitsForWhatTheSecondContextWaitsFor(Rig& rig, unsigned copies)
{
    rig.useFirst();
    SlowDraw draw;
    const auto compile = warmedCompile(draw);
    const GLuint source = pattern(GL_COPY_READ_BUFFER, 3);
    const GLuint data = emptyBuffer();
    std::vector<GLuint> destinations;
    for (unsigned copy = 0; copy < copies; ++copy)
        destinations.push_back(emptyBuffer());
    glFinish();

    draw.queue();
    glBindBuffer(GL_COPY_READ_BUFFER, source);
    glBindBuffer(GL_COPY_WRITE_BUFFER, data);
    glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bufferBytes);
    glFlush();

    onASecondThread(rig, [&] {
        for (unsigned copy = 0; copy < copies; ++copy) {
            glBindBuffer(GL_COPY_READ_BUFFER, data);
            glBindBuffer(GL_COPY_WRITE_BUFFER, destinations[copy]);
            glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bufferBytes);
            if (copy + 1 < copies)
                glFlush();
        }
        const auto begin = Clock::now();
        void* const mapped = glMapBufferRange(
            GL_COPY_READ_BUFFER, 0, bufferBytes,
            GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
        const auto waited = Clock::now() - begin;
        require(mapped != nullptr, "the map failed");
        std::fprintf(stderr, "an unsynchronized map after %u copies waited %.0f ms of %.0f ms\n",
            copies, milliseconds(waited), milliseconds(compile));
        require(waited >= compile / 3,
            "a map of a buffer the second context had copied did not wait for the "
            "first context's work on it");
        (void)glUnmapBuffer(GL_COPY_READ_BUFFER);
        glFinish();
        const auto expected = contents(3);
        for (const GLuint copy : destinations)
            requireSame(copy, expected.data(),
                "the copy did not read what the first context wrote");
    });

    glDeleteBuffers(1, &source);
    glDeleteBuffers(1, &data);
    glDeleteBuffers(static_cast<GLsizei>(destinations.size()), destinations.data());
}

void aMapWaitsForWhatTheSecondContextWaitsFor(Rig& rig)
{
    mapWaitsForWhatTheSecondContextWaitsFor(rig, 1);
}

/* The second context has flushed its copies of the buffer, each in an epoch of
 * its own and each held behind the first context's work: a map of the buffer
 * from the epoch after them waits for that work as well. The epoch that holds
 * the wait is replaced by the second context's own, once and twice over.
 * Mutants: the wait is not remembered when the second context's own epoch
 * takes the buffer's wait over; it is remembered once but not on the next
 * epoch that takes it over. */
void aMapWaitsAfterTheSecondContextFlushedItsCopies(Rig& rig)
{
    mapWaitsForWhatTheSecondContextWaitsFor(rig, 3);
}

/* Fresh draws in the second context, each a compile of its driver thread's
 * own: `compile` is what one costs. */
constexpr unsigned ownCompiles = 5;

/* The first context writes `data` behind a compile. The second context copies
 * `data` and queues compiles of its own in the same epoch, and
 * then touches `data` again from another epoch, and a map of it waits for the
 * first context's compile and not for its own: the work in its own epochs is
 * its driver thread's order, not something a caller is owed. `privateBuffer`
 * is a buffer that only the second context has had, touched in that epoch
 * too, and a map of it waits for nothing.
 * Mutants: a caller waits for the epoch of its own that stands in front of
 * the foreign one (the wait of the previous design); a buffer is held back
 * for the foreign epoch of another buffer that its epoch waited for. */
void mapsWaitForTheForeignEpochOnly(Rig& rig, bool privateBuffer)
{
    rig.useSecond();
    Clock::duration own {};
    {
        SlowDraw warm;
        own = warmedCompile(warm);
        glFinish();
    }
    rig.useFirst();
    SlowDraw draw;
    const auto compile = warmedCompile(draw);
    const GLuint source = pattern(GL_COPY_READ_BUFFER, 3);
    const GLuint data = emptyBuffer();
    glFinish();

    draw.queue();
    glBindBuffer(GL_COPY_READ_BUFFER, source);
    glBindBuffer(GL_COPY_WRITE_BUFFER, data);
    glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bufferBytes);
    glFlush();

    onASecondThread(rig, [&] {
        GLuint sink[2] {};
        glGenBuffers(2, sink);
        for (const GLuint buffer : sink) {
            glBindBuffer(GL_COPY_WRITE_BUFFER, buffer);
            glBufferData(GL_COPY_WRITE_BUFFER, bufferBytes, nullptr, GL_DYNAMIC_COPY);
        }
        const GLuint mine = pattern(GL_COPY_READ_BUFFER, 5);
        const GLuint mineCopy = emptyBuffer();
        glFinish();
        Clock::duration waited {};
        {
            SlowDraw busy;
            /* The epoch that waits for the first context's work, with compiles of
             * the second context's own after the wait. */
            glBindBuffer(GL_COPY_READ_BUFFER, data);
            glBindBuffer(GL_COPY_WRITE_BUFFER, sink[0]);
            glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bufferBytes);
            glBindBuffer(GL_COPY_READ_BUFFER, mine);
            glBindBuffer(GL_COPY_WRITE_BUFFER, mineCopy);
            glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bufferBytes);
            for (unsigned count = 0; count < ownCompiles; ++count)
                busy.queue();
            glFlush();
            /* Another epoch, which takes the wait of both buffers over. */
            glBindBuffer(GL_COPY_READ_BUFFER, data);
            glBindBuffer(GL_COPY_WRITE_BUFFER, sink[1]);
            glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bufferBytes);
            glBindBuffer(GL_COPY_READ_BUFFER, mine);
            glBindBuffer(GL_COPY_WRITE_BUFFER, mineCopy);
            glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bufferBytes);

            const GLuint mapped = privateBuffer ? mine : data;
            glBindBuffer(GL_COPY_READ_BUFFER, mapped);
            const auto begin = Clock::now();
            void* const pointer = glMapBufferRange(
                GL_COPY_READ_BUFFER, 0, bufferBytes, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
            waited = Clock::now() - begin;
            require(pointer != nullptr, "the map failed");
            (void)glUnmapBuffer(GL_COPY_READ_BUFFER);
            glFinish();
        }
        std::fprintf(stderr,
            "an unsynchronized map of a %s buffer waited %.0f ms; the first context's compile is "
            "%.0f ms, the second's %.0f ms each\n",
            privateBuffer ? "private" : "shared", milliseconds(waited), milliseconds(compile),
            milliseconds(own));
        if (privateBuffer) {
            require(waited < compile / 3,
                "a buffer that only the second context has had waited for what its epoch "
                "waited for on another buffer");
        } else {
            require(waited >= compile / 3,
                "a map of a buffer the first context wrote did not wait for its work");
            require(waited < compile + own * 2,
                "a map of a buffer waited for the second context's own compiles after the "
                "first context's work");
        }
        glFinish();
        const auto expected = contents(3);
        requireSame(sink[0], expected.data(), "the copy did not read what the first context wrote");
        requireSame(sink[1], expected.data(), "the copy did not read what the first context wrote");
        glDeleteBuffers(2, sink);
        glDeleteBuffers(1, &mine);
        glDeleteBuffers(1, &mineCopy);
    });
    glFinish();
    glDeleteBuffers(1, &source);
    glDeleteBuffers(1, &data);
}

void aMapOfASharedBufferWaitsForTheForeignEpochOnly(Rig& rig)
{
    mapsWaitForTheForeignEpochOnly(rig, false);
}

void aMapOfAPrivateBufferWaitsForNothing(Rig& rig)
{
    mapsWaitForTheForeignEpochOnly(rig, true);
}

/* Three contexts, the third on a thread of its own, so that its epoch is still
 * open when the first one looks: the first context writes `data` behind a
 * compile; the second copies it and flushes, held behind the first's compile;
 * the third copies it from the second's epoch and does not flush, as a thread
 * that is still at work. The second context's map of `data` finds an epoch of
 * the third context that has not ended on it, which is never waited for, and
 * the second's own epoch that stands behind the first context's compile; the
 * map waits for the compile all the same.
 * Mutant: the epoch the second context stands behind is not waited for when
 * the last epoch on the buffer is another context's and has not ended. */
void aMapWaitsWhileAThirdContextHasAnOpenEpoch(Rig& rig)
{
    auto parameters = uml::gpu::testing::glContextParameters(4, 6);
    parameters.shared = true;
    void* const third = rig.provider().createContext(parameters);
    require(third != nullptr, "no third context");

    rig.useFirst();
    SlowDraw draw;
    const auto compile = warmedCompile(draw);
    const GLuint source = pattern(GL_COPY_READ_BUFFER, 3);
    const GLuint data = emptyBuffer();
    const GLuint second = emptyBuffer();
    const GLuint thirdCopy = emptyBuffer();
    const GLuint spare = emptyBuffer();
    glFinish();

    enum class Phase { start, ready, touch, touched, release };
    std::atomic<Phase> phase {Phase::start};
    std::atomic<GLenum> thirdError {GL_NO_ERROR};
    const auto until = [&phase](Phase wanted) {
        const auto limit = Clock::now() + 30s;
        while (phase.load() != wanted) {
            require(Clock::now() < limit, "the third context's thread did not answer");
            std::this_thread::sleep_for(1ms);
        }
    };
    std::thread thread {[&] {
        if (rig.provider().makeCurrent(third) != 0) {
            phase = Phase::release;
            return;
        }
        // A first copy, so that the epoch of the real one is the context's
        // own and nothing in it is slow.
        glBindBuffer(GL_COPY_READ_BUFFER, spare);
        glBindBuffer(GL_COPY_WRITE_BUFFER, thirdCopy);
        glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bufferBytes);
        glFinish();
        phase = Phase::ready;
        while (phase.load() != Phase::touch && phase.load() != Phase::release)
            std::this_thread::sleep_for(1ms);
        if (phase.load() == Phase::touch) {
            glBindBuffer(GL_COPY_READ_BUFFER, data);
            glBindBuffer(GL_COPY_WRITE_BUFFER, thirdCopy);
            glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bufferBytes);
            // The call may still be on the context's GL thread; the query has it run,
            // and the epoch stays open, which a flush or a finish would end.
            thirdError = glGetError();
            phase = Phase::touched;
            while (phase.load() != Phase::release)
                std::this_thread::sleep_for(1ms);
        }
        glFinish();
        (void)rig.provider().makeCurrent(nullptr);
    }};
    until(Phase::ready);

    Clock::duration waited {};
    // The first context's write, behind a compile.
    draw.queue();
    glBindBuffer(GL_COPY_READ_BUFFER, source);
    glBindBuffer(GL_COPY_WRITE_BUFFER, data);
    glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bufferBytes);
    glFlush();

    onASecondThread(rig, [&] {
        // The second context waits for it and ends its epoch.
        glBindBuffer(GL_COPY_READ_BUFFER, data);
        glBindBuffer(GL_COPY_WRITE_BUFFER, second);
        glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bufferBytes);
        glFlush();
        require(glGetError() == GL_NO_ERROR, "the second context's copy raised a GL error");

        // The third's epoch on the buffer stays open.
        phase = Phase::touch;
        until(Phase::touched);

        glBindBuffer(GL_COPY_READ_BUFFER, data);
        const auto begin = Clock::now();
        void* const mapped = glMapBufferRange(
            GL_COPY_READ_BUFFER, 0, bufferBytes, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
        waited = Clock::now() - begin;
        require(mapped != nullptr, "the map failed");
        std::fprintf(stderr,
            "a map beside a third context's open epoch waited %.0f ms of %.0f ms\n",
            milliseconds(waited), milliseconds(compile));
        (void)glUnmapBuffer(GL_COPY_READ_BUFFER);
        phase = Phase::release;
        thread.join();
        glFinish();
    });
    glFinish();
    require(thirdError.load() == GL_NO_ERROR, "the third context's copy raised a GL error");
    require(waited >= compile / 3,
        "a map of a buffer whose last epoch is another context's open one did not wait "
        "for the work the second context stands behind");
    const auto expected = contents(3);
    requireSame(second, expected.data(), "the copy did not read what the first context wrote");
    glDeleteBuffers(1, &source);
    glDeleteBuffers(1, &data);
    glDeleteBuffers(1, &second);
    glDeleteBuffers(1, &thirdCopy);
    glDeleteBuffers(1, &spare);
    rig.provider().destroyContext(third);
}

/* The first context fills a buffer through a mapping that stays mapped, and
 * flushes the range explicitly after a draw that holds its driver thread.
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

    onASecondThread(rig, [&] {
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
    });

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

    onASecondThread(rig, [&] {
        glBindBuffer(GL_COPY_READ_BUFFER, data);
        glBindBuffer(GL_COPY_WRITE_BUFFER, copy);
        glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bufferBytes);
        const auto begin = Clock::now();
        glFinish();
        const auto waited = Clock::now() - begin;
        std::fprintf(stderr,
            "a copy after an unsynchronized unmap finished in %.0f ms of %.0f ms\n",
            milliseconds(waited), milliseconds(compile));
        require(waited >= compile / 3,
            "a copy of a buffer the first context unmapped without synchronization "
            "did not wait for the first context's work");
        requireSame(copy, expected.data(), "the copy did not read what was mapped");
    });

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
 * allocation: a fence after a draw that holds the driver thread hands the work
 * over without waiting for it. The switch to another context waits for that
 * driver thread, as every switch does. */
void aHostPointerImageKeepsTheFenceAsynchronous(Rig& rig)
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
    const auto handed = Clock::now() - begin;
    rig.useSecond();
    const auto switched = Clock::now() - begin;
    std::fprintf(stderr, "a fence took %.0f ms and the switch after it %.0f ms of %.0f ms\n",
        milliseconds(handed), milliseconds(switched - handed), milliseconds(compile));
    require(handed < compile / 3,
        "a fence waited for the work it hands over once a host-pointer image existed");
    require(switched >= compile / 3,
        "a switch of context did not wait for the driver thread of the context "
        "it left");

    rig.useFirst();
    glDeleteSync(fence);
    glFinish();
    glDeleteTextures(1, &texture);
    (void)eglDestroyImageKHR(display, image);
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
    bool offered = true;
    onASecondThread(rig, [&] {
        const auto begin = Clock::now();
        const auto first = exportMetalTexture(
            rig, draw.texture(), ZINK_INTEROP_METAL_TEXTURE_FLAG_NONBLOCKING);
        const auto asked = Clock::now() - begin;
        if (!first.offered) {
            std::fputs("the driver offers no Metal texture export\n", stderr);
            offered = false;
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
            exported = exportMetalTexture(
                rig, draw.texture(), ZINK_INTEROP_METAL_TEXTURE_FLAG_NONBLOCKING);
        }
        require(!exported.busy && exported.texture != nullptr,
            "the texture stayed busy after the first context's work was done");
        std::fprintf(stderr, "the texture was named after %.0f ms\n",
            milliseconds(Clock::now() - begin));
    });
    if (!offered)
        return;

    // The same draw, asked for with no flag: the export waits for it.
    draw.queue();
    glFlush();
    onASecondThread(rig, [&] {
        const auto blockingBegin = Clock::now();
        const auto blocking = exportMetalTexture(rig, draw.texture(), 0);
        const auto waited = Clock::now() - blockingBegin;
        std::fprintf(stderr, "a blocking export waited %.0f ms of %.0f ms\n",
            milliseconds(waited), milliseconds(compile));
        require(!blocking.busy && blocking.texture != nullptr,
            "an export with no flag did not name the texture");
        require(waited >= compile / 3,
            "an export with no flag did not wait for the work queued on the texture");
    });

    rig.useFirst();
    glFinish();
}

/* The first context's draw has left its driver thread: the batch is queued
 * for the driver's submit thread, and that thread is held, so it is not on
 * the GPU. An export that may not wait says busy, because the work is not on
 * the GPU, and one that may wait does not answer until it is. */
void anExportWaitsForAFlushStillInTheSubmitQueue(Rig& rig)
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
    draw.queueWarm();
    glFinish();

    uml::gpu::testing::SubmitQueueHold hold;
    if (!hold.acquire()) {
        std::fputs("the driver has no submit thread to hold\n", stderr);
        return;
    }
    // The driver thread flushes the batch to the held thread at once.
    draw.queueWarm();
    glFlush();
    std::this_thread::sleep_for(500ms);
    onASecondThread(rig, [&] {
        const auto first = exportMetalTexture(
            rig, draw.texture(), ZINK_INTEROP_METAL_TEXTURE_FLAG_NONBLOCKING);
        if (!first.offered) {
            std::fputs("the driver offers no Metal texture export\n", stderr);
            // The flush after the thread waits for the submit thread.
            hold.release();
            return;
        }
        require(first.busy && first.texture == nullptr,
            "an export that may not wait named a texture whose draw had not been "
            "submitted to the GPU");

        // The same state, asked for with no flag: it waits until the thread runs.
        std::thread resumer {[&hold] {
            std::this_thread::sleep_for(800ms);
            hold.release();
        }};
        const auto begin = Clock::now();
        const auto blocking = exportMetalTexture(rig, draw.texture(), 0);
        const auto waited = Clock::now() - begin;
        resumer.join();
        std::fprintf(stderr, "a blocking export waited %.0f ms for the submit thread\n",
            milliseconds(waited));
        require(!blocking.busy && blocking.texture != nullptr,
            "an export with no flag did not name the texture");
        require(waited >= 500ms,
            "an export with no flag returned before the draw reached the GPU");

        // Released, the draw reaches the GPU and the texture is named.
        auto exported = exportMetalTexture(
            rig, draw.texture(), ZINK_INTEROP_METAL_TEXTURE_FLAG_NONBLOCKING);
        const auto limit = Clock::now() + 30s;
        while (exported.busy && Clock::now() < limit) {
            std::this_thread::sleep_for(2ms);
            exported = exportMetalTexture(
                rig, draw.texture(), ZINK_INTEROP_METAL_TEXTURE_FLAG_NONBLOCKING);
        }
        require(!exported.busy && exported.texture != nullptr,
            "the texture stayed busy after the submit thread ran");
    });

    rig.useFirst();
    glFinish();
}

/* The draw has reached the GPU, the driver's submit queue is empty and the
 * work is on the GPU for most of a second: an export that may not wait still
 * says busy, as it will not hand a texture to a consumer while it is being
 * written, and names the texture once the GPU is done.
 * Mutant: the completion of the last write is not checked. */
void anExportSaysBusyWhileTheGpuIsStillWriting(Rig& rig)
{
    rig.useFirst();
    auto* const display = static_cast<EGLDisplay>(rig.display());
    const char* const extensions = eglQueryString(display, EGL_EXTENSIONS);
    if (extensions == nullptr ||
        std::strstr(extensions, "EGL_MESA_gl_interop") == nullptr) {
        std::fputs("the Metal texture export is not offered on this host\n", stderr);
        return;
    }
    constexpr GLsizei extent = 2048;
    SlowDraw draw {extent};
    draw.queueHeavy(1);
    glFinish();

    // The GPU's time for the draw, grown until it is long enough to be sure of.
    int rounds = 256;
    Clock::duration gpu {};
    for (;;) {
        draw.queueHeavy(rounds);
        const auto begin = Clock::now();
        glFinish();
        gpu = Clock::now() - begin;
        if (gpu >= 600ms || rounds >= (1 << 22))
            break;
        rounds *= 2;
    }
    std::fprintf(stderr, "a heavy draw of %d rounds takes the GPU %.0f ms\n", rounds,
        milliseconds(gpu));
    if (gpu < 600ms) {
        std::fputs("the GPU finishes the heaviest draw too soon to order anything\n", stderr);
        return;
    }

    draw.queueHeavy(rounds);
    const auto flushed = Clock::now();
    glFlush();
    // The driver thread and the submit thread are done with it within this.
    std::this_thread::sleep_for(150ms);
    rig.useSecond();
    const auto first = exportMetalTexture(
        rig, draw.texture(), ZINK_INTEROP_METAL_TEXTURE_FLAG_NONBLOCKING);
    if (!first.offered) {
        std::fputs("the driver offers no Metal texture export\n", stderr);
        return;
    }
    require(first.busy && first.texture == nullptr,
        "an export that may not wait named a texture the GPU was still writing");

    auto exported = first;
    const auto limit = Clock::now() + 30s;
    while (exported.busy && Clock::now() < limit) {
        std::this_thread::sleep_for(5ms);
        exported = exportMetalTexture(
            rig, draw.texture(), ZINK_INTEROP_METAL_TEXTURE_FLAG_NONBLOCKING);
    }
    require(!exported.busy && exported.texture != nullptr,
        "the texture stayed busy after the GPU was done");
    const auto took = Clock::now() - flushed;
    std::fprintf(stderr, "the texture was named %.0f ms after the flush\n", milliseconds(took));
    require(took >= gpu / 2, "the texture was named long before the GPU was done with it");

    rig.useFirst();
    glFinish();
}

/* The first context's draw is behind a compile on its driver thread, and the
 * second context asks for a texture it writes with the flag a presenter that
 * can wait for about a frame sets. The draw has not left the driver thread,
 * and there is no telling how long that takes: the answer is busy at once,
 * not after the compile. When the draw has been handed to the GPU the
 * texture is named, and no call has waited for more than a frame.
 * Mutant: the export waits for the draw to be submitted, as one with no flag
 * does. */
void aBoundedExportDoesNotWaitForTheDriverThread(Rig& rig)
{
    rig.useFirst();
    if (!exportOffered(rig))
        return;
    SlowDraw draw;
    const auto compile = warmedCompile(draw);
    glFinish();

    draw.queue();
    glFlush();
    onASecondThread(rig, [&] {
        const auto begin = Clock::now();
        auto exported =
            exportMetalTexture(rig, draw.texture(), ZINK_INTEROP_METAL_TEXTURE_FLAG_BOUNDED);
        const auto asked = Clock::now() - begin;
        if (!exported.offered) {
            std::fputs("the driver offers no Metal texture export\n", stderr);
            return;
        }
        std::fprintf(stderr, "a bounded export answered in %.0f ms of %.0f ms\n",
            milliseconds(asked), milliseconds(compile));
        require(exported.busy && exported.texture == nullptr,
            "a bounded export did not say the texture was busy while the first "
            "context's draw was behind a compile");
        require(asked < compile / 3,
            "a bounded export waited for work that had not left a driver thread");

        // Every look until the draw is on the GPU is as quick, and the ones after
        // it wait for the GPU, a frame at most.
        Clock::duration longest {};
        const auto limit = Clock::now() + 30s;
        while (exported.busy && Clock::now() < limit) {
            std::this_thread::sleep_for(1ms);
            const auto lookBegin = Clock::now();
            exported = exportMetalTexture(
                rig, draw.texture(), ZINK_INTEROP_METAL_TEXTURE_FLAG_BOUNDED);
            longest = std::max(longest, Clock::now() - lookBegin);
        }
        require(!exported.busy && exported.texture != nullptr,
            "the texture stayed busy after the first context's work was done");
        std::fprintf(stderr, "the longest look took %.0f ms\n", milliseconds(longest));
        require(longest < 60ms, "a bounded export waited for more than a frame");
    });

    rig.useFirst();
    glFinish();
}

/* The GPU is writing the texture for most of a second, which is more than a
 * frame: an export with the flag waits for about a frame and says busy, and
 * names the texture once the GPU is done; an export with no flag waits for the
 * GPU to finish the write, which it did not before: it hands a consumer that
 * samples the texture on a queue of its own what the draw has stored.
 * A draw of a few milliseconds is within the frame: the export waits for it and
 * names the texture, though the draw had only just reached the GPU.
 * Mutants: a bounded export does not wait for the GPU, or does not stop
 * waiting; an export with no flag returns when the draw is submitted. */
void aBoundedExportWaitsForTheGpuForAFrameAtMost(Rig& rig)
{
    rig.useFirst();
    if (!exportOffered(rig))
        return;
    constexpr GLsizei extent = 2048;
    SlowDraw draw {extent};

    int longRounds = 0;
    Clock::duration gpu {};
    require(heavyRoundsFor(draw, 600ms, longRounds, gpu),
        "the GPU finished the heaviest draw too soon to order anything");
    std::fprintf(stderr, "a heavy draw of %d rounds takes the GPU %.0f ms\n",
        longRounds, milliseconds(gpu));

    // Bounded: busy after about a frame, not after the draw.
    draw.queueHeavy(longRounds);
    const auto flushed = Clock::now();
    glFlush();
    std::this_thread::sleep_for(150ms);
    rig.useSecond();
    const auto begin = Clock::now();
    auto exported = exportMetalTexture(
        rig, draw.texture(), ZINK_INTEROP_METAL_TEXTURE_FLAG_BOUNDED);
    const auto asked = Clock::now() - begin;
    if (!exported.offered) {
        std::fputs("the driver offers no Metal texture export\n", stderr);
        return;
    }
    std::fprintf(stderr, "a bounded export of a texture the GPU was writing took %.0f ms\n",
        milliseconds(asked));
    require(exported.busy && exported.texture == nullptr,
        "a bounded export named a texture the GPU was still writing");
    require(asked >= 8ms,
        "a bounded export did not wait for the GPU, though a frame was allowed");
    require(asked < 150ms,
        "a bounded export waited for the GPU for far more than a frame");
    const auto limit = Clock::now() + 30s;
    while (exported.busy && Clock::now() < limit) {
        std::this_thread::sleep_for(5ms);
        exported = exportMetalTexture(
            rig, draw.texture(), ZINK_INTEROP_METAL_TEXTURE_FLAG_BOUNDED);
    }
    require(!exported.busy && exported.texture != nullptr,
        "the texture stayed busy after the GPU was done");
    require(Clock::now() - flushed >= gpu / 2,
        "the texture was named long before the GPU was done with it");

    // No flag: it waits for the GPU's write, however long it is.
    rig.useFirst();
    glFinish();
    draw.queueHeavy(longRounds);
    const auto secondFlush = Clock::now();
    glFlush();
    std::this_thread::sleep_for(150ms);
    rig.useSecond();
    const auto blocking = exportMetalTexture(rig, draw.texture(), 0);
    const auto took = Clock::now() - secondFlush;
    std::fprintf(stderr, "an export with no flag answered %.0f ms after the flush of %.0f ms\n",
        milliseconds(took), milliseconds(gpu));
    require(!blocking.busy && blocking.texture != nullptr,
        "an export with no flag did not name the texture");
    require(took >= gpu / 2,
        "an export with no flag named a texture the GPU was still writing");

    // A draw within the frame: a look that finds it on the GPU waits for it.
    rig.useFirst();
    glFinish();
    int shortRounds = 0;
    Clock::duration shortGpu {};
    require(heavyRoundsFor(draw, 5ms, shortRounds, shortGpu),
        "the GPU finished a heavy draw too soon to order anything");
    // The doubling may have overshot: a draw of about 7 ms is well within a frame.
    if (shortGpu > 9ms) {
        shortRounds = std::max(
            1, static_cast<int>(shortRounds * (7.0 / milliseconds(shortGpu))));
    }
    std::fprintf(stderr, "a draw of %d rounds takes the GPU %.1f ms\n", shortRounds,
        milliseconds(shortGpu));
    unsigned waited = 0;
    constexpr unsigned trials = 8;
    for (unsigned trial = 0; trial < trials; ++trial) {
        rig.useFirst();
        draw.queueHeavy(shortRounds);
        glFlush();
        rig.useSecond();
        Exported look {};
        Clock::duration longest {};
        const auto trialLimit = Clock::now() + 5s;
        do {
            std::this_thread::sleep_for(200us);
            const auto lookBegin = Clock::now();
            look = exportMetalTexture(
                rig, draw.texture(), ZINK_INTEROP_METAL_TEXTURE_FLAG_BOUNDED);
            const auto lookTook = Clock::now() - lookBegin;
            longest = std::max(longest, lookTook);
            if (!look.busy && lookTook >= 1500us)
                ++waited;
        } while (look.busy && Clock::now() < trialLimit);
        require(!look.busy && look.texture != nullptr,
            "a bounded export did not name a texture whose draw is within a frame");
        require(longest < 60ms, "a bounded export waited for more than a frame");
        rig.useFirst();
        glFinish();
    }
    std::fprintf(stderr, "%u of %u looks named the texture after waiting for the GPU\n",
        waited, trials);
    require(waited >= 1,
        "no bounded export waited for a draw that was on the GPU for a few "
        "milliseconds");

    rig.useFirst();
    glFinish();
}

// What a second context reads of an object the first context's queued work
// writes, through each binding that has its own epoch. The first context's
// write sits behind a compile; the second context's driver thread would run
// ahead of it and read what was there before.

/* A compute program of the second context that stores `body`'s value in the
 * one float of its result buffer, bound at 1. */
[[nodiscard]] GLuint probeProgram(const char* declarations, const char* body)
{
    const std::string source = std::string("#version 460 core\n"
                                           "layout(local_size_x = 1) in;\n"
                                           "layout(std430, binding = 1) buffer Result { float result; };\n") +
        declarations + "void main(void) {\n   result = " + body + ";\n}\n";
    return uml::gpu::testing::linkProgram(
        {uml::gpu::testing::compileShader(GL_COMPUTE_SHADER, source.c_str())});
}

[[nodiscard]] GLuint resultBuffer()
{
    constexpr float unset = -1.0F;
    GLuint buffer = 0;
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(unset), &unset, GL_DYNAMIC_COPY);
    return buffer;
}

[[nodiscard]] float runProbe(GLuint program, GLuint result)
{
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, result);
    glUseProgram(program);
    glDispatchCompute(1, 1, 1);
    glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    float value = -2.0F;
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, result);
    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(value), &value);
    require(glGetError() == GL_NO_ERROR, "the probe raised a GL error");
    return value;
}

/* The texture the writer's draw renders into reads as transparent, and the
 * draw is then queued behind a compile. The first context is current. */
void holdTexturesDraw(SlowDraw& draw)
{
    (void)warmedCompile(draw);
    glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    draw.queue();
    glFlush();
}

/* Mutant: a shader image's texture is not touched. */
void aShaderImageWaitsForTheWritersDraw(Rig& rig)
{
    rig.useSecond();
    const GLuint program = probeProgram(
        "layout(rgba8, binding = 0) readonly uniform image2D source;\n",
        "imageLoad(source, ivec2(3, 3)).a");
    const GLuint result = resultBuffer();
    glFinish();
    rig.useFirst();
    SlowDraw draw;
    holdTexturesDraw(draw);
    onASecondThread(rig, [&] {
        glBindImageTexture(0, draw.texture(), 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGBA8);
        require(runProbe(program, result) == 1.0F,
            "a shader image read what the texture held before the other context's draw");
    });
    glFinish();
}

/* A buffer the writer filled behind a compile, read through a binding. */
void aBufferBindingWaitsForTheWritersCopy(
    Rig& rig, GLenum target, GLuint binding, const char* declarations, const char* what)
{
    rig.useSecond();
    const GLuint program = probeProgram(declarations, "value");
    const GLuint result = resultBuffer();
    glFinish();

    rig.useFirst();
    SlowDraw draw;
    (void)warmedCompile(draw);
    constexpr float before = 0.0F;
    constexpr float after = 7.0F;
    GLuint source = 0;
    GLuint block = 0;
    glGenBuffers(1, &source);
    glGenBuffers(1, &block);
    glBindBuffer(GL_COPY_READ_BUFFER, source);
    glBufferData(GL_COPY_READ_BUFFER, sizeof(after), &after, GL_DYNAMIC_COPY);
    glBindBuffer(GL_COPY_WRITE_BUFFER, block);
    glBufferData(GL_COPY_WRITE_BUFFER, 16, nullptr, GL_DYNAMIC_COPY);
    glBufferSubData(GL_COPY_WRITE_BUFFER, 0, sizeof(before), &before);
    glFinish();
    draw.queue();
    glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, sizeof(after));
    glFlush();

    onASecondThread(rig, [&] {
        glBindBufferBase(target, binding, block);
        require(runProbe(program, result) == after, what);
    });
    glFinish();
}

/* Mutants: a uniform block's buffer is not touched; a storage block's buffer
 * is not touched. */
void aUniformBlockWaitsForTheWritersCopy(Rig& rig)
{
    aBufferBindingWaitsForTheWritersCopy(rig, GL_UNIFORM_BUFFER, 0,
        "layout(std140, binding = 0) uniform Block { float value; };\n",
        "a uniform block read what the buffer held before the other context's copy");
}

void aStorageBlockWaitsForTheWritersCopy(Rig& rig)
{
    aBufferBindingWaitsForTheWritersCopy(rig, GL_SHADER_STORAGE_BUFFER, 2,
        "layout(std430, binding = 2) readonly buffer Block { float value; };\n",
        "a storage block read what the buffer held before the other context's copy");
}

/* The second context clears the texture after the first's draw: the clear is
 * the later write, and the draw, which the first context runs a compile
 * later, must not come after it.
 * Mutant: a clear of a texture is not touched. */
void aTextureClearWaitsForTheWritersDraw(Rig& rig)
{
    rig.useFirst();
    SlowDraw draw;
    holdTexturesDraw(draw);
    onASecondThread(rig, [&] {
        const std::array<std::uint8_t, 4> colour {0, 0, 255, 128};
        glClearTexImage(draw.texture(), 0, GL_RGBA, GL_UNSIGNED_BYTE, colour.data());
        GLuint framebuffer = 0;
        glGenFramebuffers(1, &framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glFramebufferTexture2D(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, draw.texture(), 0);
        std::array<std::uint8_t, 4> pixel {};
        glReadPixels(5, 5, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel.data());
        require(glGetError() == GL_NO_ERROR, "the clear raised a GL error");
        require(pixel == colour,
            "the other context's draw was run after a clear that came after it");
        glDeleteFramebuffers(1, &framebuffer);
    });
    glFinish();
}

struct Case {
    const char* name;
    void (*run)(Rig&);
};

} // namespace

int main(int argc, char** argv)
{
    // An argument narrows the run to the cases whose name contains it.
    const std::string only = argc > 1 ? argv[1] : "";
    Rig rig;
    if (!rig.ready())
        return skip("no host GL contexts that share objects");
    const Case cases[] = {
        {"a map waits for the work its copy waited for",
            aMapWaitsForWhatTheSecondContextWaitsFor},
        {"a map waits after the second context flushed its copies",
            aMapWaitsAfterTheSecondContextFlushedItsCopies},
        {"a map of a shared buffer waits for the foreign epoch only",
            aMapOfASharedBufferWaitsForTheForeignEpochOnly},
        {"a map of a private buffer waits for nothing",
            aMapOfAPrivateBufferWaitsForNothing},
        {"a map waits while a third context has an open epoch",
            aMapWaitsWhileAThirdContextHasAnOpenEpoch},
        {"a copy waits for an explicitly flushed range",
            aCopyWaitsForAnExplicitlyFlushedRange},
        {"a copy waits for an unsynchronized unmap",
            aCopyWaitsForAnUnsynchronizedUnmap},
        {"a host-pointer image keeps the fence asynchronous",
            aHostPointerImageKeepsTheFenceAsynchronous},
        {"an export that may not wait says busy", anExportThatMayNotWaitSaysBusy},
        {"an export waits for a flush that is still in the submit queue",
            anExportWaitsForAFlushStillInTheSubmitQueue},
        {"an export says busy while the GPU is still writing",
            anExportSaysBusyWhileTheGpuIsStillWriting},
        {"a bounded export does not wait for the driver thread",
            aBoundedExportDoesNotWaitForTheDriverThread},
        {"a bounded export waits for the GPU for a frame at most",
            aBoundedExportWaitsForTheGpuForAFrameAtMost},
        {"a shader image waits for another context's draw",
            aShaderImageWaitsForTheWritersDraw},
        {"a uniform block waits for another context's copy",
            aUniformBlockWaitsForTheWritersCopy},
        {"a storage block waits for another context's copy",
            aStorageBlockWaitsForTheWritersCopy},
        {"a texture clear waits for another context's draw",
            aTextureClearWaitsForTheWritersDraw},
    };
    for (const auto& test : cases) {
        if (!only.empty() && std::string_view {test.name}.find(only) == std::string_view::npos)
            continue;
        uml::testing::Watchdog watchdog {test.name, caseLimit};
        test.run(rig);
        std::fprintf(stderr, "context epoch: %s: ok\n", test.name);
    }
    return 0;
}
