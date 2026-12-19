// SPDX-License-Identifier: GPL-2.0-or-later

// A host GL driver that reads host memory in place (a buffer pinned over the
// caller's pages, an image over them) is the only one that knows when it has
// done: it keeps what it made over the pages until every command that reads
// them, on any of its contexts, has completed. EGL_MESA_host_memory_release
// has the driver say so. The caller names the buffer or the image and gives a
// function; the driver calls it once, from whichever thread destroys what it
// made, and not before.
//
// The contract under test:
//
//  - the function is called once, after the buffer or the image is gone, and
//    never before the call that registers it returns;
//  - a buffer that is not over host pages, a name that is none, and a second
//    registration on the same object are refused; and
//  - a buffer that a command behind another draw's compile still reads is not
//    released while that command is queued, and is released once it has run;
//    and
//  - a buffer that a command already submitted still reads is not released
//    while the device is running it.
//
// The first is observed in time: a fresh fragment shader holds the driver
// thread of the context for a hundred milliseconds or more. The second needs
// a draw that keeps the device busy for as long, which the case tunes to this
// device and skips when none is long enough.

#include "host_gl_context_rig.hpp"
#include "host_gl_test_support.hpp"
#include "require.hpp"
#include "watchdog.hpp"

#include <epoxy/egl.h>
#include <epoxy/gl.h>

#include <sys/mman.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>

#ifndef EGL_GL_BUFFER_OBJECT_MESA
#define EGL_GL_BUFFER_OBJECT_MESA 0x3297
#endif
#ifndef EGL_HOST_POINTER_MESA
#define EGL_HOST_POINTER_MESA 0x3293
#define EGL_HOST_POINTER_PITCH_MESA 0x3294
#define EGL_HOST_POINTER_OFFSET_MESA 0x3295
#endif
#ifndef EGL_HOST_POINTER_SIZE_MESA
#define EGL_HOST_POINTER_SIZE_MESA 0x3296
#endif
#ifndef GL_EXTERNAL_VIRTUAL_MEMORY_BUFFER_AMD
#define GL_EXTERNAL_VIRTUAL_MEMORY_BUFFER_AMD 0x9160
#endif

namespace {

using namespace uml::gpu::testing::rig;
using uml::gpu::testing::skip;
using uml::testing::require;

constexpr std::size_t hostPage = 16384;
constexpr std::size_t pagesBytes = 4 * hostPage;
// 'AB24': one plane, red in the first byte.
constexpr std::int32_t fourccAbgr8888 = 0x34324241;
constexpr std::uint32_t imageSide = 64;

using SetReleaser = EGLBoolean (*)(EGLenum, EGLClientBuffer, void (*)(void*), void*);

/* What the driver was told to call, and how often it did. */
struct Counter {
    std::atomic_uint calls {};
};

void release(void* cookie)
{
    static_cast<Counter*>(cookie)->calls.fetch_add(1, std::memory_order_acq_rel);
}

class HostPages final {
public:
    HostPages()
    {
        base_ = ::mmap(nullptr, pagesBytes, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANON, -1, 0);
        require(base_ != MAP_FAILED, "the host pages could not be mapped");
        std::memset(base_, 0x5a, pagesBytes);
    }
    ~HostPages() { ::munmap(base_, pagesBytes); }
    HostPages(const HostPages&) = delete;
    HostPages& operator=(const HostPages&) = delete;

    [[nodiscard]] void* base() const noexcept { return base_; }

private:
    void* base_ {};
};

[[nodiscard]] SetReleaser setReleaser()
{
    const auto set = reinterpret_cast<SetReleaser>(
        eglGetProcAddress("eglSetHostMemoryReleaserMESA"));
    require(set != nullptr, "eglSetHostMemoryReleaserMESA was not found");
    return set;
}

/* Asks the driver to give back what finished work held, as the renderer does
 * for a context that has gone quiet. */
void trim()
{
    using TrimContext = EGLBoolean (*)();
    const auto trimContext = reinterpret_cast<TrimContext>(
        eglGetProcAddress("eglTrimContextMESA"));
    if (trimContext != nullptr)
        (void)trimContext();
}

/* Waits for the driver to have called the function `expected` times, and asks
 * it to give back what it holds for finished work meanwhile. */
void awaitCalls(const Counter& counter, unsigned expected)
{
    const auto end = Clock::now() + 10s;
    while (counter.calls.load(std::memory_order_acquire) < expected) {
        glFlush();
        trim();
        require(Clock::now() < end,
            "the driver never released the memory it had made an object over");
        std::this_thread::sleep_for(2ms);
    }
}

[[nodiscard]] GLuint pinnedBuffer(const HostPages& pages)
{
    GLuint buffer = 0;
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_EXTERNAL_VIRTUAL_MEMORY_BUFFER_AMD, buffer);
    glBufferData(GL_EXTERNAL_VIRTUAL_MEMORY_BUFFER_AMD,
        static_cast<GLsizeiptr>(pagesBytes), pages.base(), GL_DYNAMIC_DRAW);
    glBindBuffer(GL_EXTERNAL_VIRTUAL_MEMORY_BUFFER_AMD, 0);
    require(glGetError() == GL_NO_ERROR, "the host pages could not be pinned");
    return buffer;
}

[[nodiscard]] EGLClientBuffer name(GLuint buffer)
{
    return reinterpret_cast<EGLClientBuffer>(static_cast<std::uintptr_t>(buffer));
}

/* A pinned buffer's function is called once, after the buffer is deleted, and
 * a second function for the same buffer is refused.
 * Mutants: the function is called when it is registered, never, or twice. */
void aReleaserIsCalledOnceWhenTheBufferIsGone(Rig& rig)
{
    rig.useFirst();
    const auto set = setReleaser();
    const HostPages pages;
    Counter first;
    Counter second;
    GLuint buffer = pinnedBuffer(pages);
    require(set(EGL_GL_BUFFER_OBJECT_MESA, name(buffer), release, &first) == EGL_TRUE,
        "a pinned buffer took no releaser");
    require(set(EGL_GL_BUFFER_OBJECT_MESA, name(buffer), release, &second) == EGL_FALSE,
        "a pinned buffer took a second releaser");
    require(first.calls.load() == 0 && second.calls.load() == 0,
        "a releaser was called before the buffer was gone");

    glDeleteBuffers(1, &buffer);
    glFinish();
    awaitCalls(first, 1);
    std::this_thread::sleep_for(50ms);
    require(first.calls.load() == 1, "the releaser was called more than once");
    require(second.calls.load() == 0, "the refused releaser was called");
}

/* Memory that is not host pages the driver reads in place has nothing to
 * release. */
void anOrdinaryBufferTakesNoReleaser(Rig& rig)
{
    rig.useFirst();
    const auto set = setReleaser();
    Counter counter;
    GLuint buffer = 0;
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBufferData(GL_ARRAY_BUFFER, 4096, nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    require(set(EGL_GL_BUFFER_OBJECT_MESA, name(buffer), release, &counter) == EGL_FALSE,
        "a buffer in the driver's own memory took a releaser");
    require(set(EGL_GL_BUFFER_OBJECT_MESA, name(buffer + 100000U), release, &counter) == EGL_FALSE,
        "a name that is no buffer took a releaser");
    glDeleteBuffers(1, &buffer);
    glFinish();
    trim();
    std::this_thread::sleep_for(20ms);
    require(counter.calls.load() == 0, "a refused releaser was called");
}

/* A buffer whose release comes while a copy that reads it is queued behind a
 * compile is not released until the copy has run, and is released after it.
 * Mutants: the function is called when the buffer is deleted, or the driver's
 * count of what reads it is not kept. */
void aReleaserWaitsForWorkQueuedBehindACompile(Rig& rig)
{
    rig.useFirst();
    const auto set = setReleaser();
    SlowDraw draw;
    const auto compile = warmedCompile(draw);
    glFinish();

    const HostPages pages;
    Counter counter;
    GLuint buffer = pinnedBuffer(pages);
    require(set(EGL_GL_BUFFER_OBJECT_MESA, name(buffer), release, &counter) == EGL_TRUE,
        "a pinned buffer took no releaser");
    GLuint sink = 0;
    glGenBuffers(1, &sink);
    glBindBuffer(GL_COPY_WRITE_BUFFER, sink);
    glBufferData(GL_COPY_WRITE_BUFFER, static_cast<GLsizeiptr>(pagesBytes), nullptr,
        GL_DYNAMIC_COPY);

    draw.queue();
    glBindBuffer(GL_COPY_READ_BUFFER, buffer);
    glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0,
        static_cast<GLsizeiptr>(pagesBytes));
    glBindBuffer(GL_COPY_READ_BUFFER, 0);
    glDeleteBuffers(1, &buffer);
    require(glGetError() == GL_NO_ERROR, "the copy failed");
    const GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    require(glClientWaitSync(fence, 0, 0) == GL_TIMEOUT_EXPIRED,
        "the compile was over, so the case orders nothing");

    std::this_thread::sleep_for(compile / 4);
    glFlush();
    trim();
    require(glClientWaitSync(fence, 0, 0) == GL_TIMEOUT_EXPIRED,
        "the compile was over, so the case orders nothing");
    require(counter.calls.load() == 0,
        "the memory was released while a command that reads it was queued");

    glFinish();
    awaitCalls(counter, 1);
    glDeleteSync(fence);
    glDeleteBuffers(1, &sink);
    glFinish();
    std::this_thread::sleep_for(50ms);
    require(counter.calls.load() == 1, "the releaser was called more than once");
}

/* One draw that keeps the device busy for a time of the case's choosing: the
 * loop's length is a uniform, so it is tuned once and the program is the same
 * for every draw. */
class BusyDraw final {
public:
    static constexpr GLsizei side = 512;

    BusyDraw()
    {
        target_ = uml::gpu::testing::colourTarget(side, side,
            uml::gpu::testing::TextureStorage::immutable);
        require(target_.complete, "the target is not complete");
        glGenVertexArrays(1, &array_);
        glBindVertexArray(array_);
        glViewport(0, 0, side, side);
        program_ = uml::gpu::testing::linkProgram({
            uml::gpu::testing::compileShader(
                GL_VERTEX_SHADER,
                "#version 460 core\n"
                "void main(void) {\n"
                "   vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
                "   gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
                "}\n"),
            uml::gpu::testing::compileShader(
                GL_FRAGMENT_SHADER,
                "#version 460 core\n"
                "uniform int steps;\n"
                "out vec4 colour;\n"
                "void main(void) {\n"
                "   float v = gl_FragCoord.x * 0.001;\n"
                "   for (int i = 0; i < steps; ++i)\n"
                "      v = fract(sin(v * 12.9898 + float(i)) * 43758.5453);\n"
                "   colour = vec4(v, 0.70, 0.15, 1.0);\n"
                "}\n")});
        steps_ = glGetUniformLocation(program_, "steps");
        require(steps_ >= 0, "the busy draw has no loop length");
    }

    ~BusyDraw()
    {
        glDeleteProgram(program_);
        glDeleteVertexArrays(1, &array_);
    }

    BusyDraw(const BusyDraw&) = delete;
    BusyDraw& operator=(const BusyDraw&) = delete;

    /* Queues one draw of `length` loop steps per pixel. */
    void queue(GLint length)
    {
        glBindFramebuffer(GL_FRAMEBUFFER, target_.framebuffer);
        glUseProgram(program_);
        glUniform1i(steps_, length);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        require(glGetError() == GL_NO_ERROR, "the busy draw failed");
    }

    /* Finds a loop length for which one draw takes the device about `wanted`;
     * 0 when the device is too quick for any length within a bound. */
    [[nodiscard]] GLint tune(Clock::duration wanted)
    {
        queue(1);
        glFinish();
        GLint length = 1024;
        for (; length > 0 && length <= (1 << 24); length *= 2) {
            queue(length);
            const auto begin = Clock::now();
            glFinish();
            const auto took = Clock::now() - begin;
            if (took >= wanted / 2) {
                const double scaled = static_cast<double>(length) *
                    static_cast<double>(wanted.count()) / static_cast<double>(took.count());
                return scaled < 1.0 ? 1 : static_cast<GLint>(scaled);
            }
        }
        return 0;
    }

private:
    uml::gpu::testing::ColourTarget target_;
    GLuint array_ {};
    GLuint program_ {};
    GLint steps_ {};
};

/* A buffer that a submitted copy reads is released after the device has run
 * the copy, not when the buffer is deleted, which comes first.
 * Mutants: the function is called when the buffer is destroyed, or when it is
 * deleted. */
void aReleaserWaitsForTheDeviceToFinish(Rig& rig)
{
    rig.useFirst();
    const auto set = setReleaser();
    BusyDraw busy;
    const GLint length = busy.tune(300ms);
    if (length == 0) {
        std::fputs("the device is too quick to keep busy; skipping the case\n", stderr);
        return;
    }

    const HostPages pages;
    Counter counter;
    GLuint buffer = pinnedBuffer(pages);
    require(set(EGL_GL_BUFFER_OBJECT_MESA, name(buffer), release, &counter) == EGL_TRUE,
        "a pinned buffer took no releaser");
    GLuint sink = 0;
    glGenBuffers(1, &sink);
    glBindBuffer(GL_COPY_WRITE_BUFFER, sink);
    glBufferData(GL_COPY_WRITE_BUFFER, static_cast<GLsizeiptr>(pagesBytes), nullptr,
        GL_DYNAMIC_COPY);

    busy.queue(length);
    glBindBuffer(GL_COPY_READ_BUFFER, buffer);
    glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0,
        static_cast<GLsizeiptr>(pagesBytes));
    glBindBuffer(GL_COPY_READ_BUFFER, 0);
    glDeleteBuffers(1, &buffer);
    require(glGetError() == GL_NO_ERROR, "the copy failed");
    const GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();

    std::this_thread::sleep_for(60ms);
    require(glClientWaitSync(fence, 0, 0) == GL_TIMEOUT_EXPIRED,
        "the device had finished, so the case orders nothing");
    require(counter.calls.load() == 0,
        "the memory was released while the device was still running a command that reads it");

    glFinish();
    awaitCalls(counter, 1);
    glDeleteSync(fence);
    glDeleteBuffers(1, &sink);
    glFinish();
    std::this_thread::sleep_for(50ms);
    require(counter.calls.load() == 1, "the releaser was called more than once");
}

/* An image over host pages takes a releaser the same way, and is released
 * when the image and the texture made from it are gone. */
void anImageOverHostPagesIsReleasedWhenItIsGone(Rig& rig)
{
    rig.useFirst();
    const auto set = setReleaser();
    auto* const display = static_cast<EGLDisplay>(rig.display());
    const char* const extensions = eglQueryString(display, EGL_EXTENSIONS);
    require(extensions != nullptr, "no EGL extensions");
    if (std::strstr(extensions, "EGL_MESA_image_host_pointer") == nullptr) {
        std::fputs("host-pointer images: not offered; skipping the case\n", stderr);
        return;
    }

    const HostPages pages;
    const EGLint attributes[] = {
        EGL_WIDTH, static_cast<EGLint>(imageSide),
        EGL_HEIGHT, static_cast<EGLint>(imageSide),
        EGL_LINUX_DRM_FOURCC_EXT, fourccAbgr8888,
        EGL_HOST_POINTER_PITCH_MESA, static_cast<EGLint>(imageSide * 4U),
        EGL_HOST_POINTER_SIZE_MESA, static_cast<EGLint>(pagesBytes),
        EGL_NONE};
    const EGLImageKHR image = eglCreateImageKHR(display, EGL_NO_CONTEXT,
        EGL_HOST_POINTER_MESA, static_cast<EGLClientBuffer>(pages.base()), attributes);
    require(image != EGL_NO_IMAGE_KHR, "the image over the host pages was refused");

    Counter first;
    Counter second;
    require(set(EGL_HOST_POINTER_MESA, static_cast<EGLClientBuffer>(image), release, &first) == EGL_TRUE,
        "an image over host pages took no releaser");
    require(set(EGL_HOST_POINTER_MESA, static_cast<EGLClientBuffer>(image), release, &second) == EGL_FALSE,
        "an image took a second releaser");

    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);
    require(glGetError() == GL_NO_ERROR, "the texture over the image failed");
    require(eglDestroyImageKHR(display, image) == EGL_TRUE, "the image was not destroyed");
    glFinish();
    trim();
    std::this_thread::sleep_for(20ms);
    require(first.calls.load() == 0,
        "the memory was released while a texture still read it");

    glDeleteTextures(1, &texture);
    glFinish();
    awaitCalls(first, 1);
    std::this_thread::sleep_for(50ms);
    require(first.calls.load() == 1, "the releaser was called more than once");
    require(second.calls.load() == 0, "the refused releaser was called");
}

struct Case {
    const char* name;
    void (*run)(Rig&);
};

} // namespace

int main(int argc, char** argv)
{
    /* An optional argument keeps only the cases whose name contains it. */
    const char* only = argc > 1 ? argv[1] : nullptr;
    Rig rig;
    if (!rig.ready())
        return skip("no host GL contexts that share objects");
    rig.useFirst();
    auto* const display = static_cast<EGLDisplay>(rig.display());
    const char* const eglExtensions = eglQueryString(display, EGL_EXTENSIONS);
    if (eglExtensions == nullptr ||
        std::strstr(eglExtensions, "EGL_MESA_host_memory_release") == nullptr)
        return skip("the host driver does not report the release of host memory");
    if (!epoxy_has_gl_extension("GL_AMD_pinned_memory"))
        return skip("the host driver cannot pin host memory");

    const Case cases[] = {
        {"a releaser is called once when the buffer is gone",
            aReleaserIsCalledOnceWhenTheBufferIsGone},
        {"an ordinary buffer takes no releaser", anOrdinaryBufferTakesNoReleaser},
        {"a releaser waits for work queued behind a compile",
            aReleaserWaitsForWorkQueuedBehindACompile},
        {"a releaser waits for the device to finish", aReleaserWaitsForTheDeviceToFinish},
        {"an image over host pages is released when it is gone",
            anImageOverHostPagesIsReleasedWhenItIsGone},
    };
    for (const auto& test : cases) {
        if (only != nullptr && std::strstr(test.name, only) == nullptr)
            continue;
        uml::testing::Watchdog watchdog {test.name, caseLimit};
        test.run(rig);
        std::fprintf(stderr, "host memory releaser: %s: ok\n", test.name);
    }
    return 0;
}
