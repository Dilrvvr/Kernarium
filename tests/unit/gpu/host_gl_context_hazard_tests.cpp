// SPDX-License-Identifier: GPL-2.0-or-later

// Two guest contexts that share textures and buffers, driven by one thread as
// the renderer drives them; the rows that name another thread use two. A
// context's calls run on a driver thread of its own, and a switch of context
// need not wait for it: what the first context queued behind a compile may
// still be to run when the second works on the same object. The second
// context's driver thread then has to wait wherever it touches what the first
// touched, and not only where it draws with it:
//
//  - the storage of a texture is replaced by the first image bind and by the
//    first view of another format, so a bind, a view and an export name the
//    storage the writer leaves behind, and a view that another context keeps
//    bound has to follow, as does an image bound again;
//  - a render pass that ends in a resolve begins batches before the resolve is
//    known;
//  - an unbind changes the object's bind counts and barrier state;
//  - a buffer's storage is replaced under the bindings of the other context,
//    also while that one replaces storage of its own;
//  - what a shared object records as bound is bound by some context, so a
//    replacement, a clear, a blit and an overwrite of one context have to go
//    by its own bindings;
//  - a context that is destroyed lets go of everything it had bound; and
//  - where the other context gave a bound buffer new storage, what the first
//    writes after its own draws must not reach them, and what it writes after
//    a dispatch into a buffer it invalidated stays.
//
// What the driver keeps back for a context is under test too, and one context
// is enough for it: a clear waits for the next render pass. It stays with the
// level, layer and area it was made for when another one is written, it is made
// before what reads or half-overwrites it, and a depth clear is made even when
// a copy, an upload or a blit comes before a draw that uses no depth.
//
// The contract under test is what each context reads, and that the process
// lives. A row whose harm is a lost barrier or a freed view shows nothing in a
// picture on this host; it drives the path a thread sanitizer watches.
//
// Arguments: a part of a row's name narrows the run to it, and a number runs
// each row that many times.

#include "host_gl_context_rig.hpp"
#include "host_gl_metal_export.hpp"
#include "host_gl_test_support.hpp"
#include "require.hpp"
#include "watchdog.hpp"

#include <epoxy/egl.h>
#include <epoxy/gl.h>

#include <unistd.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

namespace {

using namespace uml::gpu::testing::rig;
using uml::gpu::testing::compileShader;
using uml::gpu::testing::glContextParameters;
using uml::gpu::testing::linkProgram;
using uml::gpu::testing::skip;
using uml::testing::require;

constexpr GLsizei extent = 16;
/* Attachments, buffers and slots of a row that lets go of several. */
constexpr unsigned many = 8;
/* A buffer holds 64 vec4, all of one colour. */
constexpr unsigned bufferFloats = 256;
/* How long after the second context's flush its next call comes: the first
 * context's compile has then not ended. */
constexpr unsigned afterAFlush = 20000;
/* More batches than the driver keeps before it reuses a finished one. */
constexpr unsigned batchesKept = 24;

constexpr std::uint32_t red = 0xff0000ffU;
constexpr std::uint32_t green = 0xff00ff00U;
constexpr std::uint32_t blue = 0xffff0000U;
using Colour = std::array<float, 4>;
constexpr Colour redColour{1, 0, 0, 1};
constexpr Colour greenColour{0, 1, 0, 1};
constexpr Colour blueColour{0, 0, 1, 1};

/* The ways a row binds a buffer. */
enum class Slot : unsigned { vertex, uniform, storage, texel };
/* The ways the first context writes a new content into a buffer. */
enum class Write : unsigned { data, map, subData, stream };

constexpr const char* fullScreen = "#version 460 core\n"
                                   "void main() {\n"
                                   "   vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
                                   "   gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
                                   "}\n";

[[nodiscard]] GLuint program(const std::string& vertex, const std::string& fragment) {
    return linkProgram({
        compileShader(GL_VERTEX_SHADER, vertex.c_str()),
        compileShader(GL_FRAGMENT_SHADER, fragment.c_str()),
    });
}

/* The program whose colour comes from `slots` buffers bound as `kind`. */
[[nodiscard]] GLuint bufferProgram(Slot kind, unsigned slots) {
    const std::string count = std::to_string(slots);
    const std::string head = "#version 460 core\n";
    std::string declare;
    std::string sum = "vec4(0)";
    for (unsigned slot = 0; slot < slots; ++slot) {
        const std::string at = "[" + std::to_string(slot) + "]";
        switch (kind) {
        case Slot::vertex:
            sum += " + a" + at;
            break;
        case Slot::uniform:
        case Slot::storage:
            sum += " + u" + at + ".c[0]";
            break;
        case Slot::texel:
            sum += " + texelFetch(u" + at + ", 0)";
            break;
        }
    }
    switch (kind) {
    case Slot::vertex:
        return program(head + "layout(location = 0) in vec4 a[" + count +
                "];\n"
                "out vec4 v;\n"
                "void main() {\n"
                "   vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
                "   gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
                "   v = " +
                sum + ";\n}\n",
            head + "in vec4 v; out vec4 o; void main() { o = v; }\n");
    case Slot::uniform:
        declare = "layout(std140, binding = 0) uniform U { vec4 c[64]; } u[" + count + "];\n";
        break;
    case Slot::storage:
        declare =
            "layout(std430, binding = 0) readonly buffer S { vec4 c[64]; } u[" + count + "];\n";
        break;
    case Slot::texel:
        declare = "layout(binding = 0) uniform samplerBuffer u[" + count + "];\n";
        break;
    }
    return program(fullScreen, head + declare + "out vec4 o; void main() { o = " + sum + "; }\n");
}

/* The program that reads `slots` textures, sampled or as images. */
[[nodiscard]] GLuint textureProgram(bool image, unsigned slots) {
    const std::string head = "#version 460 core\n";
    std::string body = head + "layout(";
    body += image ? "rgba8, binding = 0) uniform readonly image2D u["
                  : "binding = 0) uniform sampler2D u[";
    body += std::to_string(slots) + "];\nout vec4 o; void main() { o = vec4(0)";
    for (unsigned slot = 0; slot < slots; ++slot) {
        const std::string at = "[" + std::to_string(slot) + "]";
        body += image ? " + imageLoad(u" + at + ", ivec2(0))"
                      : " + texelFetch(u" + at + ", ivec2(0), 0)";
    }
    return program(fullScreen, body + "; }\n");
}

/* The two contexts, the objects each of them has of its own, and the programs
 * they share. */
struct World {
    Rig& rig;
    std::unique_ptr<SlowDraw> slow{};
    GLuint firstArray{};
    GLuint firstTarget{};
    GLuint firstRead{};
    GLuint secondArray{};
    GLuint secondTarget{};
    GLuint secondRead{};
    GLuint secondMany{};
    GLuint fill{};
    GLint fillColour{};
    GLuint plain{};
    GLint plainColour{};
    GLuint sample{};

    void first() {
        rig.useFirst();
        glBindVertexArray(firstArray);
        glViewport(0, 0, extent, extent);
    }

    void second() {
        rig.useSecond();
        glBindVertexArray(secondArray);
        glViewport(0, 0, extent, extent);
    }

    /* The first context, which is current, gets a draw with a fragment shader
     * that has never run: what it queues after that stays queued for the
     * compile. */
    void hold() {
        slow->queue();
        glBindVertexArray(firstArray);
        glViewport(0, 0, extent, extent);
    }
};

void attach(GLenum target, GLuint framebuffer, GLuint texture) {
    glBindFramebuffer(target, framebuffer);
    glFramebufferTexture2D(target, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
}

using Picture = std::array<std::uint32_t, std::size_t{extent} * extent>;

/* The texture's pixels, the lowest row first. */
[[nodiscard]] Picture picture(GLuint framebuffer, GLuint texture) {
    Picture pixels{};
    pixels.fill(0x5a5a5a5aU);
    attach(GL_READ_FRAMEBUFFER, framebuffer, texture);
    glReadPixels(0, 0, extent, extent, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    return pixels;
}

/* The colour every pixel of the texture has, or 0xdeadbeef. */
[[nodiscard]] std::uint32_t pixel(GLuint framebuffer, GLuint texture) {
    const Picture pixels = picture(framebuffer, texture);
    for (const auto value : pixels) {
        if (value != pixels[0])
            return 0xdeadbeefU;
    }
    return pixels[0];
}

void expect(std::uint32_t got, std::uint32_t wanted, const char* what) {
    if (got == wanted)
        return;
    std::fprintf(stderr, "got %08x, wanted %08x\n", got, wanted);
    require(false, what);
}

/* For a row that runs twice, first with the second context doing nothing: that
 * pass shows the row's own expectation right. */
void expectIn(bool other, std::uint32_t got, std::uint32_t wanted, const char* what) {
    if (got != wanted && !other)
        std::fprintf(stderr, "with the other context doing nothing\n");
    expect(got, wanted, what);
}

/* A texture of the colour `rgba`; one with no content at all if `empty`. */
[[nodiscard]] GLuint texture(std::uint32_t rgba, bool empty = false) {
    GLuint name = 0;
    glGenTextures(1, &name);
    glActiveTexture(GL_TEXTURE15);
    glBindTexture(GL_TEXTURE_2D, name);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, extent, extent);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    if (!empty)
        glClearTexImage(name, 0, GL_RGBA, GL_UNSIGNED_BYTE, &rgba);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0);
    return name;
}

void drop(GLuint name) {
    glDeleteTextures(1, &name);
}

/* The current context writes `colour` into the whole texture as a shader image,
 * the first use of the texture as one. */
void writeImage(World& world, GLuint name, const Colour& colour) {
    glUseProgram(world.fill);
    glUniform4fv(world.fillColour, 1, colour.data());
    glBindImageTexture(0, name, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
    glDispatchCompute(1, 1, 1);
    glMemoryBarrier(GL_ALL_BARRIER_BITS);
    glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
}

void draw() {
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

void drawColour(World& world, const Colour& colour) {
    glUseProgram(world.plain);
    glUniform4fv(world.plainColour, 1, colour.data());
    draw();
}

/* A multisampled draw of the second context resolves into a texture the first
 * context has just written as an image, through an r32ui view if `view`; the
 * pass of the draw begins batches before the resolve if `longPass`. */
void resolve(World& world, bool view, bool longPass) {
    world.second();
    const GLuint target = texture(blue);
    GLuint samples = 0;
    glGenTextures(1, &samples);
    glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, samples);
    glTexStorage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_RGBA8, extent, extent, GL_TRUE);
    glFinish();

    world.first();
    GLuint alias = 0;
    if (view) {
        glGenTextures(1, &alias);
        glTextureView(alias, GL_TEXTURE_2D, target, GL_R32UI, 0, 1, 0, 1);
    }
    world.hold();
    if (view) {
        const std::array<GLuint, 4> words{red, 0, 0, 0};
        attach(GL_FRAMEBUFFER, world.firstTarget, alias);
        glClearBufferuiv(GL_COLOR, 0, words.data());
        attach(GL_FRAMEBUFFER, world.firstTarget, 0);
    } else {
        writeImage(world, target, redColour);
    }

    world.second();
    glBindFramebuffer(GL_FRAMEBUFFER, world.secondTarget);
    glFramebufferTexture2D(
        GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, samples, 0);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    if (longPass) {
        for (unsigned step = 0; step < 3000; ++step)
            drawColour(world, {static_cast<float>(step) / 3000, 0, 1, 1});
    }
    drawColour(world, greenColour);
    attach(GL_DRAW_FRAMEBUFFER, world.secondRead, target);
    glBlitFramebuffer(0, 0, extent, extent, 0, 0, extent, extent, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glFlush();
    expect(pixel(world.secondRead, target), green,
        "a resolve went into storage that another context replaced");
    drop(target);
    drop(samples);
    if (alias != 0) {
        world.first();
        drop(alias);
    }
}

/* The second context samples a texture the first has just bound as an image
 * and written. */
void sampled(World& world) {
    world.second();
    const GLuint written = texture(blue);
    const GLuint shown = texture(0);
    glFinish();
    world.first();
    world.hold();
    writeImage(world, written, redColour);
    world.second();
    attach(GL_FRAMEBUFFER, world.secondTarget, shown);
    glUseProgram(world.sample);
    glBindTexture(GL_TEXTURE_2D, written);
    draw();
    glBindTexture(GL_TEXTURE_2D, 0);
    expect(pixel(world.secondRead, shown), red,
        "a sampler view named storage that another context replaced");
    drop(written);
    drop(shown);
}

/* The first context keeps a texture bound, and so a view of it, while the
 * second gives the texture a new image by its first image bind and writes it. */
void imageReplacedUnderAView(World& world) {
    world.second();
    const GLuint written = texture(red);
    glFinish();
    world.first();
    const GLuint mine = texture(0);
    attach(GL_FRAMEBUFFER, world.firstTarget, mine);
    glUseProgram(world.sample);
    glBindTexture(GL_TEXTURE_2D, written);
    draw();
    expect(pixel(world.firstTarget, mine), red, "the first context's first draw");
    world.second();
    writeImage(world, written, greenColour);
    glFinish();
    world.first();
    /* Binding it again is what shows one context another's change. */
    glBindTexture(GL_TEXTURE_2D, written);
    draw();
    expect(pixel(world.firstTarget, mine), green,
        "a view kept naming the image that another context replaced");
    glBindTexture(GL_TEXTURE_2D, 0);
    drop(mine);
    world.second();
    drop(written);
}

/* Draws in enough batches that the current context reuses finished ones and
 * drops what they held. Attaches `framebuffer`, the context's own. */
void recycle(World& world, GLuint framebuffer) {
    const GLuint into = texture(0);
    attach(GL_FRAMEBUFFER, framebuffer, into);
    for (unsigned at = 0; at < batchesKept; ++at) {
        drawColour(world, greenColour);
        glFinish();
    }
    drop(into);
}

/* The second context keeps a texture bound as an image, the first gives the
 * texture new storage by a view in another format, and the second binds the
 * same image again. Only an address sanitizer sees what it took if that is the
 * old view. */
void imageBoundAgain(World& world) {
    world.second();
    const GLuint written = texture(blue);
    const auto bind = [&](const Colour& colour) {
        glUseProgram(world.fill);
        glUniform4fv(world.fillColour, 1, colour.data());
        glBindImageTexture(0, written, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
        glDispatchCompute(1, 1, 1);
        glMemoryBarrier(GL_ALL_BARRIER_BITS);
    };
    bind(redColour);
    recycle(world, world.secondTarget);
    world.first();
    GLuint alias = 0;
    glGenTextures(1, &alias);
    glTextureView(alias, GL_TEXTURE_2D, written, GL_R32UI, 0, 1, 0, 1);
    glUseProgram(world.fill);
    glBindImageTexture(0, alias, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R32UI);
    glDispatchCompute(1, 1, 1);
    glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
    glClearTexImage(alias, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, &green);
    recycle(world, world.firstTarget);
    world.second();
    bind(blueColour);
    glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
    expect(pixel(world.secondRead, written), blue,
        "a write through an image bound again did not reach the texture");
    drop(written);
    world.first();
    drop(alias);
}

/* The second context asks for the Metal texture of a texture the first has
 * just bound as an image and written. */
void exported(World& world) {
    world.second();
    const GLuint written = texture(blue);
    glFinish();
    world.first();
    world.hold();
    writeImage(world, written, redColour);
    world.second();
    const auto before = exportMetalTexture(world.rig, written, 0);
    require(before.offered && before.texture != nullptr, "no texture was exported");
    world.first();
    glFinish();
    world.second();
    const auto after = exportMetalTexture(world.rig, written, 0);
    require(after.offered && after.texture == before.texture,
        "an export named storage that another context replaced");
    expect(pixel(world.secondRead, written), red, "the write was lost");
    drop(written);
}

/* The second context takes a framebuffer's attachments off while the first
 * writes them as images. */
void attachmentsTakenOff(World& world) {
    world.second();
    std::array<GLuint, many> targets{};
    std::array<GLenum, many> buffers{};
    glBindFramebuffer(GL_FRAMEBUFFER, world.secondMany);
    for (unsigned at = 0; at < many; ++at) {
        targets[at] = texture(blue);
        buffers[at] = GL_COLOR_ATTACHMENT0 + at;
        glFramebufferTexture2D(GL_FRAMEBUFFER, buffers[at], GL_TEXTURE_2D, targets[at], 0);
    }
    const GLuint other = texture(0);
    glDrawBuffers(many, buffers.data());
    glClearColor(0, 1, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    drawColour(world, greenColour);
    world.first();
    world.hold();
    for (const auto target : targets)
        writeImage(world, target, redColour);
    world.second();
    for (unsigned at = 1; at < many; ++at) {
        glFramebufferTexture2D(GL_FRAMEBUFFER, buffers[at], GL_TEXTURE_2D, 0, 0);
    }
    attach(GL_FRAMEBUFFER, world.secondMany, other);
    glDrawBuffers(1, buffers.data());
    draw();
    glFlush();
    for (const auto target : targets) {
        expect(pixel(world.secondRead, target), red,
            "the write of a texture that was taken off a framebuffer was lost");
    }
    for (const auto target : targets)
        drop(target);
    drop(other);
}

void put(GLuint buffer, const Colour& colour, Write how) {
    std::array<float, bufferFloats> floats{};
    for (std::size_t at = 0; at < floats.size(); ++at)
        floats[at] = colour[at % 4];
    glBindBuffer(GL_COPY_WRITE_BUFFER, buffer);
    switch (how) {
    case Write::data:
        glBufferData(GL_COPY_WRITE_BUFFER, sizeof(floats), floats.data(), GL_DYNAMIC_DRAW);
        break;
    case Write::subData:
        glBufferSubData(GL_COPY_WRITE_BUFFER, 0, sizeof(floats), floats.data());
        break;
    case Write::stream:
        glBufferData(GL_COPY_WRITE_BUFFER, sizeof(floats), floats.data(), GL_STREAM_DRAW);
        break;
    case Write::map: {
        void* const map = glMapBufferRange(GL_COPY_WRITE_BUFFER, 0, sizeof(floats),
            GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT);
        require(map != nullptr, "a buffer could not be mapped");
        std::memcpy(map, floats.data(), sizeof(floats));
        glUnmapBuffer(GL_COPY_WRITE_BUFFER);
        break;
    }
    }
    glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
}

/* Binds `buffer` to the slot, or takes the slot's binding away for buffer 0. A
 * texel buffer goes through the texture `view`. */
void bindSlot(Slot kind, unsigned slot, GLuint buffer, GLuint view) {
    switch (kind) {
    case Slot::vertex:
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        if (buffer != 0) {
            glVertexAttribPointer(slot, 4, GL_FLOAT, GL_FALSE, 0, nullptr);
            glEnableVertexAttribArray(slot);
        } else {
            glDisableVertexAttribArray(slot);
        }
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        break;
    case Slot::uniform:
        glBindBufferBase(GL_UNIFORM_BUFFER, slot, buffer);
        break;
    case Slot::storage:
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, slot, buffer);
        break;
    case Slot::texel:
        glActiveTexture(GL_TEXTURE0 + slot);
        glBindTexture(GL_TEXTURE_BUFFER, buffer != 0 ? view : 0);
        if (buffer != 0)
            glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32F, buffer);
        glActiveTexture(GL_TEXTURE0);
        break;
    }
}

/* The buffers of a row and the textures each context reads them through, when
 * they are texel buffers. */
struct Buffers {
    std::array<GLuint, many> names{};
    std::array<GLuint, many> firstViews{};
    std::array<GLuint, many> secondViews{};

    explicit Buffers(const Colour& colour) {
        glGenBuffers(many, names.data());
        for (const auto name : names)
            put(name, colour, Write::data);
        glGenTextures(many, firstViews.data());
        glGenTextures(many, secondViews.data());
    }

    ~Buffers() {
        glDeleteBuffers(many, names.data());
        glDeleteTextures(many, firstViews.data());
        glDeleteTextures(many, secondViews.data());
    }

    Buffers(const Buffers&) = delete;
    Buffers& operator=(const Buffers&) = delete;
};

/* Each context in turn replaces the buffers the other draws with, while the
 * other's work is behind a compile or the other has them bound. */
void replacedBuffers(World& world, Slot kind, Write how, bool rebind) {
    const GLuint use = bufferProgram(kind, 1);
    world.second();
    Buffers buffers{blueColour};
    const GLuint mine = texture(0);
    const GLuint theirs = texture(0);
    glUseProgram(use);
    attach(GL_FRAMEBUFFER, world.secondTarget, theirs);
    for (unsigned at = 0; at < many; ++at) {
        bindSlot(kind, 0, buffers.names[at], buffers.secondViews[at]);
        draw();
    }
    expect(pixel(world.secondRead, theirs), blue, "the second context's first draw");

    world.first();
    world.hold();
    glUseProgram(use);
    attach(GL_FRAMEBUFFER, world.firstTarget, mine);
    for (unsigned at = 0; at < many; ++at) {
        put(buffers.names[at], redColour, how);
        bindSlot(kind, 0, buffers.names[at], buffers.firstViews[at]);
        draw();
    }

    world.second();
    attach(GL_FRAMEBUFFER, world.secondTarget, theirs);
    draw();
    for (unsigned at = 0; at < many; ++at) {
        if (rebind)
            bindSlot(kind, 0, buffers.names[at], buffers.secondViews[at]);
        draw();
    }
    const auto seen = pixel(world.secondRead, theirs);
    if (rebind)
        expect(seen, red, "a draw did not see what the other context wrote");
    else if (seen != blue)
        expect(seen, red, "a draw saw neither content of the buffer");

    world.first();
    world.hold();
    glUseProgram(use);
    attach(GL_FRAMEBUFFER, world.firstTarget, mine);
    for (unsigned at = 0; at < many; ++at) {
        bindSlot(kind, 0, buffers.names[at], buffers.firstViews[at]);
        draw();
    }

    world.second();
    for (const auto name : buffers.names)
        put(name, greenColour, how);
    std::array<GLuint, 2U * many> others{};
    glGenBuffers(others.size(), others.data());
    for (const auto other : others)
        put(other, blueColour, Write::data);
    glUseProgram(use);
    attach(GL_FRAMEBUFFER, world.secondTarget, theirs);
    for (unsigned at = 0; at < many; ++at) {
        bindSlot(kind, 0, buffers.names[at], buffers.secondViews[at]);
        draw();
    }
    glFlush();

    world.first();
    expect(pixel(world.firstTarget, mine), red,
        "a draw read a buffer that another context replaced after it");
    glUseProgram(use);
    attach(GL_FRAMEBUFFER, world.firstTarget, mine);
    if (rebind)
        bindSlot(kind, 0, buffers.names[many - 1], buffers.firstViews[many - 1]);
    draw();
    const auto last = pixel(world.firstTarget, mine);
    if (rebind)
        expect(last, green, "a draw did not see what the other context wrote");
    else if (last != red)
        expect(last, green, "a draw saw neither content of the buffer");
    bindSlot(kind, 0, 0, 0);
    world.second();
    expect(pixel(world.secondRead, theirs), green, "the second context's last draw");
    bindSlot(kind, 0, 0, 0);
    glDeleteBuffers(others.size(), others.data());
    drop(mine);
    drop(theirs);
    glDeleteProgram(use);
}

/* The current context gives the buffer a new content while the buffer has work
 * outstanding, which is new storage. */
void replaceStorage(GLuint buffer, const Colour& colour) {
    const std::uint32_t zero = 0;
    glBindBuffer(GL_COPY_WRITE_BUFFER, buffer);
    glClearBufferSubData(
        GL_COPY_WRITE_BUFFER, GL_R32UI, 0, 16, GL_RED_INTEGER, GL_UNSIGNED_INT, &zero);
    put(buffer, colour, Write::data);
}

/* The second context replaces the storage of a buffer that the first has bound.
 * With `both`, the first then replaces storage that only the second has bound,
 * and its own step of the count of replacements must not stand for the
 * second's when it draws. */
void replacedBeforeADraw(World& world, bool both) {
    const GLuint use = bufferProgram(Slot::uniform, 1);
    world.second();
    Buffers buffers{blueColour};
    const GLuint kept = buffers.names[0];
    const GLuint elsewhere = buffers.names[1];
    const GLuint mine = texture(0);
    const GLuint theirs = texture(0);
    world.first();
    attach(GL_FRAMEBUFFER, world.firstTarget, mine);
    glUseProgram(use);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, elsewhere);
    draw();
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, kept);
    draw();
    glFinish();
    world.second();
    attach(GL_FRAMEBUFFER, world.secondTarget, theirs);
    glUseProgram(use);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, elsewhere);
    draw();
    replaceStorage(kept, greenColour);
    glFinish();
    world.first();
    if (both)
        replaceStorage(elsewhere, greenColour);
    glFinish();
    world.second();
    /* What would be read at the old address if the draw still used it. */
    std::array<GLuint, 4U * many> others{};
    glGenBuffers(others.size(), others.data());
    for (const auto other : others)
        put(other, redColour, Write::data);
    glFinish();
    world.first();
    draw();
    expect(pixel(world.firstTarget, mine), green,
        "a draw used a buffer's storage that another context had replaced");
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, 0);
    world.second();
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, 0);
    glDeleteBuffers(others.size(), others.data());
    drop(mine);
    drop(theirs);
    glDeleteProgram(use);
}

/* The second context takes a buffer's binding away while the first writes the
 * buffer behind a compile. */
void bufferUnbound(World& world, Slot kind) {
    const GLuint use = bufferProgram(kind, 1);
    world.second();
    Buffers buffers{blueColour};
    const GLuint mine = texture(0);
    const GLuint theirs = texture(0);
    glUseProgram(use);
    attach(GL_FRAMEBUFFER, world.secondTarget, theirs);
    bindSlot(kind, 0, buffers.names[0], buffers.secondViews[0]);
    draw();
    world.first();
    world.hold();
    glUseProgram(use);
    attach(GL_FRAMEBUFFER, world.firstTarget, mine);
    put(buffers.names[0], redColour, Write::data);
    bindSlot(kind, 0, buffers.names[0], buffers.firstViews[0]);
    draw();
    world.second();
    bindSlot(kind, 0, 0, 0);
    glFlush();
    ::usleep(afterAFlush);
    bindSlot(kind, 0, buffers.names[1], buffers.secondViews[1]);
    draw();
    expect(pixel(world.secondRead, theirs), blue, "the second context's draw with another buffer");
    world.first();
    expect(pixel(world.firstTarget, mine), red, "the write of a buffer that was unbound was lost");
    bindSlot(kind, 0, 0, 0);
    world.second();
    bindSlot(kind, 0, 0, 0);
    drop(mine);
    drop(theirs);
    glDeleteProgram(use);
}

/* The second context takes a texture's sampler or image binding away while the
 * first writes the texture as an image behind a compile. */
void textureUnbound(World& world, bool image) {
    world.second();
    const GLuint written = texture(blue);
    const GLuint shown = texture(0);
    if (image) {
        glUseProgram(world.fill);
        glUniform4fv(world.fillColour, 1, blueColour.data());
        glBindImageTexture(0, written, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
        glDispatchCompute(1, 1, 1);
    } else {
        attach(GL_FRAMEBUFFER, world.secondTarget, shown);
        glUseProgram(world.sample);
        glBindTexture(GL_TEXTURE_2D, written);
        draw();
    }
    glFlush();
    world.first();
    world.hold();
    writeImage(world, written, redColour);
    world.second();
    if (image) {
        glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
    } else {
        glBindTexture(GL_TEXTURE_2D, 0);
        attach(GL_FRAMEBUFFER, world.secondTarget, shown);
        drawColour(world, greenColour);
    }
    glFlush();
    expect(
        pixel(world.secondRead, written), red, "the write of a texture that was unbound was lost");
    drop(written);
    drop(shown);
}

/* The first context is left with each number of render passes in its batch up
 * to what two sets of the batch's records hold: what follows the flush of
 * the leave in the batch must not be looked up past the records. Only an
 * address sanitizer sees a read past them. */
void passesThenLeft(World& world) {
    world.first();
    const std::array<GLuint, 2> targets{texture(0), texture(0)};
    for (unsigned passes = 1; passes <= 24; ++passes) {
        world.first();
        glFinish();
        for (unsigned pass = 0; pass < passes; ++pass) {
            attach(GL_FRAMEBUFFER, world.firstTarget, targets[pass % 2]);
            glClearColor(0, pass + 1 == passes ? 1.0F : 0.0F, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        world.second();
        expect(pixel(world.secondRead, targets[(passes - 1) % 2]), green,
            "the last render pass of a context that was left");
    }
    world.first();
    for (const GLuint target : targets)
        drop(target);
}

/* A third context that has a texture bound three ways is destroyed, not being
 * current, while the first context's write of the texture is behind a compile.
 * The third context goes with it. */
void destroyed(World& world) {
    world.second();
    const GLuint written = texture(blue);
    const GLuint shown = texture(0);
    glFinish();
    auto parameters = glContextParameters(4, 6);
    parameters.shared = true;
    void* const third = world.rig.provider().createContext(parameters);
    require(third != nullptr, "no third context");
    require(world.rig.provider().makeCurrent(third) == 0, "no third context");
    GLuint array = 0;
    GLuint framebuffer = 0;
    glGenVertexArrays(1, &array);
    glBindVertexArray(array);
    glGenFramebuffers(1, &framebuffer);
    glViewport(0, 0, extent, extent);
    attach(GL_FRAMEBUFFER, framebuffer, shown);
    glUseProgram(world.sample);
    glBindTexture(GL_TEXTURE_2D, written);
    draw();
    attach(GL_FRAMEBUFFER, framebuffer, written);
    drawColour(world, blueColour);
    glBindImageTexture(0, written, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
    glFlush();
    world.first();
    world.hold();
    writeImage(world, written, redColour);
    world.second();
    world.rig.provider().destroyContext(third);
    expect(pixel(world.secondRead, written), red,
        "the write of a texture that a destroyed context had bound was lost");
    drop(written);
    drop(shown);
}

/* The second context has eight bindings and lets go of them one at a time,
 * each in a batch of its own, over the time in which the first context's
 * compile ends and its writes run. */
enum class Spread : unsigned { vertex, uniform, storage, texel, sampled, image };

void spread(World& world, Spread what) {
    const bool buffers = what < Spread::sampled;
    const Slot kind = static_cast<Slot>(what);
    const GLuint use =
        buffers ? bufferProgram(kind, many) : textureProgram(what == Spread::image, many);
    world.second();
    Buffers bound{blueColour};
    std::array<GLuint, many> targets{};
    for (auto& target : targets)
        target = texture(blue);
    const GLuint shown = texture(0);
    attach(GL_FRAMEBUFFER, world.secondTarget, shown);
    glUseProgram(use);
    for (unsigned at = 0; at < many; ++at) {
        if (buffers) {
            bindSlot(kind, at, bound.names[at], bound.secondViews[at]);
        } else if (what == Spread::sampled) {
            glActiveTexture(GL_TEXTURE0 + at);
            glBindTexture(GL_TEXTURE_2D, targets[at]);
        } else {
            glBindImageTexture(at, targets[at], 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGBA8);
        }
    }
    glActiveTexture(GL_TEXTURE0);
    draw();
    glFinish();

    world.first();
    world.hold();
    for (unsigned at = 0; at < many; ++at) {
        if (buffers) {
            put(bound.names[at], redColour, Write::data);
            bindSlot(kind, at, bound.names[at], bound.firstViews[at]);
            glUseProgram(use);
            attach(GL_FRAMEBUFFER, world.firstTarget, shown);
            draw();
        } else {
            writeImage(world, targets[at], redColour);
        }
    }

    world.second();
    glUseProgram(world.plain);
    for (unsigned at = 0; at < many; ++at) {
        ::usleep(afterAFlush);
        if (buffers) {
            bindSlot(kind, at, 0, 0);
        } else if (what == Spread::sampled) {
            glActiveTexture(GL_TEXTURE0 + at);
            glBindTexture(GL_TEXTURE_2D, 0);
            glActiveTexture(GL_TEXTURE0);
        } else {
            glBindImageTexture(at, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGBA8);
        }
        attach(GL_FRAMEBUFFER, world.secondTarget, shown);
        draw();
        glFlush();
    }
    if (buffers) {
        world.first();
        for (unsigned at = 0; at < many; ++at)
            bindSlot(kind, at, 0, 0);
        world.second();
    } else {
        for (const auto target : targets) {
            expect(pixel(world.secondRead, target), red,
                "the write of a texture that was unbound was lost");
        }
    }
    for (const auto target : targets)
        drop(target);
    drop(shown);
    glDeleteProgram(use);
}

/* Each context has the buffer in a slot of two, the second context in the
 * other one, or in the same one and then not at all. The first replaces the
 * storage and draws again. */
void replacedInASlot(World& world, Slot kind, bool sameSlot) {
    const GLuint use = bufferProgram(kind, 2);
    for (const bool other : {false, true}) {
        for (unsigned mineAt = sameSlot ? 1U : 0U; mineAt < 2; ++mineAt) {
            const unsigned theirsAt = sameSlot ? mineAt : 1 - mineAt;
            world.second();
            Buffers buffers{blueColour};
            const GLuint kept = buffers.names[0];
            const GLuint black = buffers.names[1];
            put(black, {}, Write::data);
            const GLuint mine = texture(0);
            const GLuint theirs = texture(0);
            if (other) {
                attach(GL_FRAMEBUFFER, world.secondTarget, theirs);
                glUseProgram(use);
                bindSlot(kind, theirsAt, kept, buffers.secondViews[0]);
                bindSlot(kind, 1 - theirsAt, black, buffers.secondViews[1]);
                draw();
                glFinish();
            }
            world.first();
            attach(GL_FRAMEBUFFER, world.firstTarget, mine);
            glUseProgram(use);
            bindSlot(kind, mineAt, kept, buffers.firstViews[0]);
            bindSlot(kind, 1 - mineAt, black, buffers.firstViews[1]);
            draw();
            glFinish();
            if (other && sameSlot) {
                world.second();
                bindSlot(kind, theirsAt, black, buffers.secondViews[1]);
                draw();
                glFinish();
                world.first();
            }
            replaceStorage(kept, greenColour);
            draw();
            expectIn(other, pixel(world.firstTarget, mine), green,
                "a draw after a replacement read the old storage");
            for (unsigned slot = 0; slot < 2; ++slot)
                bindSlot(kind, slot, 0, 0);
            world.second();
            for (unsigned slot = 0; slot < 2; ++slot)
                bindSlot(kind, slot, 0, 0);
            drop(mine);
            drop(theirs);
        }
    }
    glDeleteProgram(use);
}

/* The second context has a texel buffer bound and the first, which has no view
 * of its own in that slot, replaces its storage. */
void replacedWithNoViewOfItsOwn(World& world) {
    const GLuint use = linkProgram({compileShader(GL_COMPUTE_SHADER,
        "#version 460 core\n"
        "layout(local_size_x = 16, local_size_y = 16) in;\n"
        "layout(binding = 0) uniform samplerBuffer kept;\n"
        "layout(rgba8, binding = 0) uniform writeonly image2D picture;\n"
        "void main() {\n"
        "   imageStore(picture, ivec2(gl_GlobalInvocationID.xy), texelFetch(kept, 0));\n"
        "}\n")});
    world.second();
    Buffers buffers{blueColour};
    const GLuint kept = buffers.names[0];
    const GLuint theirs = texture(0);
    const auto dispatch = [&] {
        bindSlot(Slot::texel, 0, kept, buffers.secondViews[0]);
        glUseProgram(use);
        glBindImageTexture(0, theirs, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
        glDispatchCompute(1, 1, 1);
        glMemoryBarrier(GL_ALL_BARRIER_BITS);
    };
    dispatch();
    expect(pixel(world.secondRead, theirs), blue, "the second context's first dispatch");

    /* A dispatch without a sampler leaves the first context no view in any
     * slot of the compute stage. */
    world.first();
    const GLuint scratch = texture(0);
    writeImage(world, scratch, redColour);
    replaceStorage(kept, greenColour);
    glFinish();

    world.second();
    dispatch();
    expect(pixel(world.secondRead, theirs), green,
        "a dispatch after a replacement read the old storage");
    bindSlot(Slot::texel, 0, 0, 0);
    glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
    drop(theirs);
    drop(scratch);
    glDeleteProgram(use);
}

/* The second context has a buffer bound and the first replaces its storage.
 * The second then draws and, before the draws have run, overwrites the buffer:
 * it has to know that the new storage is in use. */
void overwrittenAfterAReplacement(World& world) {
    constexpr unsigned queued = 60;
    const GLuint use = bufferProgram(Slot::uniform, 1);
    for (const bool other : {false, true}) {
        world.second();
        Buffers buffers{blueColour};
        const GLuint kept = buffers.names[0];
        const GLuint theirs = texture(0);
        attach(GL_FRAMEBUFFER, world.secondTarget, theirs);
        glUseProgram(use);
        glBindBufferBase(GL_UNIFORM_BUFFER, 0, kept);
        draw();
        glFinish();
        if (other)
            world.first();
        replaceStorage(kept, greenColour);
        glFinish();
        world.second();
        /* GL shows one context another's change only after it binds again. */
        glBindBufferBase(GL_UNIFORM_BUFFER, 0, kept);
        for (unsigned at = 0; at < queued; ++at)
            draw();
        put(kept, redColour, Write::subData);
        expectIn(other, pixel(world.secondRead, theirs), green,
            "an overwrite reached the draws that were queued before it");
        glBindBufferBase(GL_UNIFORM_BUFFER, 0, 0);
        drop(theirs);
    }
    glDeleteProgram(use);
}

/* The second context keeps a buffer bound as an image, the first replaces the
 * buffer's storage, and the second binds the same image again. Only an address
 * sanitizer sees what it takes if that is the view of the old storage. */
void bufferImageBoundAgain(World& world) {
    const GLuint fill = linkProgram({compileShader(GL_COMPUTE_SHADER,
        "#version 460 core\n"
        "layout(local_size_x = 64) in;\n"
        "layout(rgba32f, binding = 0) uniform imageBuffer content;\n"
        "void main() {\n"
        "   imageStore(content, int(gl_GlobalInvocationID.x), vec4(0, 1, 0, 1));\n"
        "}\n")});
    const GLuint use = bufferProgram(Slot::uniform, 1);
    for (const bool other : {false, true}) {
        world.second();
        Buffers buffers{blueColour};
        const GLuint kept = buffers.names[0];
        const GLuint view = buffers.secondViews[0];
        const GLuint theirs = texture(0);
        bindSlot(Slot::texel, 0, kept, view);
        bindSlot(Slot::texel, 0, 0, 0);
        const auto write = [&] {
            glUseProgram(fill);
            glBindImageTexture(0, view, 0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA32F);
            glDispatchCompute(1, 1, 1);
            glMemoryBarrier(GL_ALL_BARRIER_BITS);
        };
        write();
        recycle(world, world.secondTarget);
        world.first();
        if (other)
            replaceStorage(kept, blueColour);
        recycle(world, world.firstTarget);
        world.second();
        write();
        glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA32F);
        attach(GL_FRAMEBUFFER, world.secondTarget, theirs);
        glUseProgram(use);
        glBindBufferBase(GL_UNIFORM_BUFFER, 0, kept);
        draw();
        expectIn(other, pixel(world.secondRead, theirs), green,
            "a write through a buffer image bound again did not reach the buffer");
        glBindBufferBase(GL_UNIFORM_BUFFER, 0, 0);
        drop(theirs);
    }
    glDeleteProgram(use);
    glDeleteProgram(fill);
}

/* The first context clears a texture it has attached while the second attaches
 * it too: at the first place while the first context has it at the second one
 * (`beside`), or at the same place and then leaves it. */
void clearedWhileAttached(World& world, bool beside) {
    const GLuint both = program(fullScreen,
        "#version 460 core\n"
        "layout(location = 0) out vec4 o;\n"
        "layout(location = 1) out vec4 p;\n"
        "uniform vec4 colour;\n"
        "void main() { o = colour; p = colour; }\n");
    const GLint colour = glGetUniformLocation(both, "colour");
    constexpr std::array<GLenum, 2> places{GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
    for (const bool other : {false, true}) {
        world.second();
        const GLuint cleared = texture(blue);
        const GLuint kept = texture(blue);
        const GLuint elsewhere = texture(blue);
        world.first();
        attach(GL_FRAMEBUFFER, world.firstTarget, beside ? kept : cleared);
        if (beside) {
            glFramebufferTexture2D(GL_FRAMEBUFFER, places[1], GL_TEXTURE_2D, cleared, 0);
            glDrawBuffers(2, places.data());
        }
        glUseProgram(both);
        glUniform4fv(colour, 1, redColour.data());
        draw();
        if (other) {
            world.second();
            attach(GL_FRAMEBUFFER, world.secondTarget, cleared);
            glUseProgram(both);
            draw();
            if (!beside) {
                attach(GL_FRAMEBUFFER, world.secondTarget, elsewhere);
                draw();
            }
            world.first();
        }
        draw();
        glClearTexImage(cleared, 0, GL_RGBA, GL_UNSIGNED_BYTE, &green);
        expectIn(other, pixel(world.firstRead, cleared), green,
            "a clear of an attached texture cleared something else");
        if (beside) {
            expectIn(other, pixel(world.firstRead, kept), red,
                "a clear of a texture changed another attachment");
            glBindFramebuffer(GL_FRAMEBUFFER, world.firstTarget);
            glFramebufferTexture2D(GL_FRAMEBUFFER, places[1], GL_TEXTURE_2D, 0, 0);
            glDrawBuffers(1, places.data());
        }
        drop(cleared);
        drop(kept);
        drop(elsewhere);
    }
    glDeleteProgram(both);
}

/* The first context clears its target and then blits into a half of it, after
 * the second context has attached the texture and left it. */
void clearedBeforeABlit(World& world) {
    for (const bool other : {false, true}) {
        world.second();
        const GLuint target = texture(blue);
        const GLuint source = texture(green);
        const GLuint elsewhere = texture(blue);
        world.first();
        attach(GL_FRAMEBUFFER, world.firstTarget, target);
        drawColour(world, redColour);
        if (other) {
            world.second();
            attach(GL_FRAMEBUFFER, world.secondTarget, target);
            drawColour(world, redColour);
            attach(GL_FRAMEBUFFER, world.secondTarget, elsewhere);
            drawColour(world, redColour);
            world.first();
        }
        glFinish();
        attach(GL_READ_FRAMEBUFFER, world.firstRead, source);
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, extent, extent / 2);
        glBlitFramebuffer(
            0, 0, extent, extent, 0, 0, extent, extent, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glDisable(GL_SCISSOR_TEST);
        const Picture pixels = picture(world.firstRead, target);
        expectIn(
            other, pixels.front(), green, "a clear was applied after the blit that followed it");
        expectIn(other, pixels.back(), blue, "a clear before a blit was lost");
        drop(target);
        drop(source);
        drop(elsewhere);
    }
}

/* A depth texture of `levels` levels, each of `value` throughout. */
[[nodiscard]] GLuint depthTexture(GLsizei side, GLint levels, float value) {
    GLuint name = 0;
    glGenTextures(1, &name);
    glActiveTexture(GL_TEXTURE15);
    glBindTexture(GL_TEXTURE_2D, name);
    glTexStorage2D(GL_TEXTURE_2D, levels, GL_DEPTH_COMPONENT32F, side, side);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    for (GLint level = 0; level < levels; ++level)
        glClearTexImage(name, level, GL_DEPTH_COMPONENT, GL_FLOAT, &value);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0);
    return name;
}

/* The depth of the framebuffer's first pixel, in hundredths. */
[[nodiscard]] std::uint32_t depthAt(GLuint framebuffer) {
    float value = -1;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
    glReadPixels(0, 0, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &value);
    return static_cast<std::uint32_t>(std::lround(value * 100));
}

/* What is written between a depth clear that waits and the next draw: another
 * level of the depth texture, or a part of the colour attachment. */
enum class Beside : unsigned { level, colourCopy, colourUpload, colourBlit };

/* A depth clear waits for the next draw, past a dispatch and a write beside
 * it; the draw writes no depth. */
void depthClearThenAWrite(World& world, Beside beside, bool masked) {
    constexpr GLsizei half = extent / 2;
    for (const bool write : {false, true}) {
        world.first();
        const GLuint depth = depthTexture(extent, 2, 1);
        const GLuint source = depthTexture(half, 1, 0.75F);
        const GLuint colourSource = texture(blue);
        const GLuint mine = texture(0);
        const GLuint scratch = texture(0);
        attach(GL_FRAMEBUFFER, world.firstTarget, mine);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_ALWAYS);
        drawColour(world, redColour);
        glUseProgram(world.fill);
        glUniform4fv(world.fillColour, 1, blueColour.data());
        glBindImageTexture(0, scratch, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
        glDispatchCompute(1, 1, 1);
        glClearDepth(0.25);
        glClear(GL_DEPTH_BUFFER_BIT);
        if (write) {
            switch (beside) {
            case Beside::level:
                glCopyImageSubData(source, GL_TEXTURE_2D, 0, 0, 0, 0, depth, GL_TEXTURE_2D, 1, 0, 0,
                    0, half, half, 1);
                break;
            case Beside::colourCopy:
                glCopyImageSubData(colourSource, GL_TEXTURE_2D, 0, 0, 0, 0, mine, GL_TEXTURE_2D, 0,
                    0, 0, 0, half, half, 1);
                break;
            case Beside::colourUpload: {
                std::array<std::uint32_t, std::size_t{half} * half> pixels{};
                pixels.fill(blue);
                glActiveTexture(GL_TEXTURE15);
                glBindTexture(GL_TEXTURE_2D, mine);
                glTexSubImage2D(
                    GL_TEXTURE_2D, 0, 0, 0, half, half, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
                glBindTexture(GL_TEXTURE_2D, 0);
                glActiveTexture(GL_TEXTURE0);
                break;
            }
            case Beside::colourBlit:
                attach(GL_READ_FRAMEBUFFER, world.firstRead, colourSource);
                glBlitFramebuffer(
                    0, 0, half, half, 0, 0, half, half, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                break;
            }
        }
        if (masked)
            glDepthMask(GL_FALSE);
        else
            glDisable(GL_DEPTH_TEST);
        drawColour(world, greenColour);
        expectIn(write, depthAt(world.firstTarget), 25, "a depth clear that waited was lost");
        expectIn(write, pixel(world.firstRead, mine), green, "the draw after the clear was lost");
        glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
        glDepthMask(GL_TRUE);
        glDisable(GL_DEPTH_TEST);
        glDepthFunc(GL_LESS);
        glClearDepth(1);
        glBindFramebuffer(GL_FRAMEBUFFER, world.firstTarget);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
        drop(depth);
        drop(source);
        drop(colourSource);
        drop(mine);
        drop(scratch);
    }
}

/* A scissored depth clear waits past a copy, after passes that used no depth,
 * and the next one, which uses none either, has to make it. */
void scissoredDepthClearThenACopy(World& world) {
    constexpr GLsizei half = extent / 2;
    for (const bool write : {false, true}) {
        world.first();
        const GLuint depth = depthTexture(extent, 1, 0.75F);
        const GLuint colourSource = texture(blue);
        const GLuint mine = texture(0);
        const GLuint seen = texture(0);
        attach(GL_FRAMEBUFFER, world.firstTarget, mine);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
        const auto copyIntoTheColour = [&] {
            glCopyImageSubData(colourSource, GL_TEXTURE_2D, 0, 0, 0, 0, mine, GL_TEXTURE_2D, 0, 0,
                0, 0, half, half, 1);
        };
        drawColour(world, redColour);
        copyIntoTheColour();
        drawColour(world, redColour);
        copyIntoTheColour();
        glClearDepth(0.25);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, extent / 4, extent / 4);
        glClear(GL_DEPTH_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        if (write)
            copyIntoTheColour();
        drawColour(world, greenColour);
        /* Read the attachment first, so that the pass ends here and not at the
         * readback. */
        glCopyImageSubData(
            mine, GL_TEXTURE_2D, 0, 0, 0, 0, seen, GL_TEXTURE_2D, 0, 0, 0, 0, extent, extent, 1);
        expectIn(write, depthAt(world.firstTarget), 25, "a scissored depth clear was lost");
        expectIn(write, pixel(world.firstRead, seen), green, "the draw after the clear was lost");
        glClearDepth(1);
        glBindFramebuffer(GL_FRAMEBUFFER, world.firstTarget);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
        drop(depth);
        drop(colourSource);
        drop(mine);
        drop(seen);
    }
}

/* Where the clear that waits is, and how the other level or layer is written. */
enum class Kept : unsigned { smallerLevel, largerLevel, otherLayer, smallerLevelUpload };

/* A clear of one level or layer of an attached texture waits, and another one
 * of the same texture is written. */
void clearThenAWriteElsewhere(World& world, Kept row) {
    const bool scissored = row == Kept::largerLevel;
    const bool layers = row == Kept::otherLayer;
    const GLint cleared = scissored || layers ? 0 : 1;
    const GLint written = scissored ? 1 : 0;
    constexpr std::array<GLenum, 2> buffers{GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
    for (const bool write : {false, true}) {
        world.first();
        const GLuint source = texture(green);
        GLuint kept = 0;
        glGenTextures(1, &kept);
        glActiveTexture(GL_TEXTURE15);
        glBindTexture(GL_TEXTURE_2D_ARRAY, kept);
        glTexStorage3D(GL_TEXTURE_2D_ARRAY, 2, GL_RGBA8, extent, extent, 2);
        for (GLint level = 0; level < 2; ++level)
            glClearTexImage(kept, level, GL_RGBA, GL_UNSIGNED_BYTE, &red);
        glBindFramebuffer(GL_FRAMEBUFFER, world.firstTarget);
        glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, kept, cleared, 0);
        if (layers)
            glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, kept, 0, 1);
        glDrawBuffers(layers ? 2 : 1, buffers.data());
        glViewport(0, 0, extent >> cleared, extent >> cleared);
        drawColour(world, redColour);
        glFinish();
        glClearColor(0, 0, 1, 1);
        if (scissored) {
            glEnable(GL_SCISSOR_TEST);
            glScissor(0, 0, extent / 4, extent / 4);
        }
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        GLuint into = 0;
        glGenFramebuffers(1, &into);
        if (write && row == Kept::smallerLevelUpload) {
            Picture pixels{};
            pixels.fill(green);
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY, written, 0, 0, 0, extent, extent, 1, GL_RGBA,
                GL_UNSIGNED_BYTE, pixels.data());
        } else if (write) {
            const GLsizei side = extent >> written;
            attach(GL_READ_FRAMEBUFFER, world.firstRead, source);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, into);
            glFramebufferTextureLayer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, kept, written, 0);
            glBlitFramebuffer(0, 0, side, side, 0, 0, side, side, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        }
        const auto readAt = [&](GLint level, GLint layer) {
            std::uint32_t value = 0;
            glBindFramebuffer(GL_READ_FRAMEBUFFER, world.firstRead);
            glFramebufferTextureLayer(
                GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, kept, level, layer);
            glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &value);
            return value;
        };
        expectIn(write, readAt(cleared, layers ? 1 : 0), blue, "a clear that waited was lost");
        if (write)
            expect(readAt(written, 0), green, "the write beside a waiting clear was lost");
        glClearColor(0, 0, 0, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, world.firstTarget);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, 0, 0);
        glDrawBuffers(1, buffers.data());
        attach(GL_FRAMEBUFFER, world.firstTarget, 0);
        attach(GL_READ_FRAMEBUFFER, world.firstRead, 0);
        glViewport(0, 0, extent, extent);
        glDeleteFramebuffers(1, &into);
        glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
        glActiveTexture(GL_TEXTURE0);
        drop(kept);
        drop(source);
    }
}

/* The first context has a buffer bound as `kind` and the second gives it new
 * storage. The first draws with it `draws` times and writes it before the draws
 * have run: the write must not reach them. With `unbound` it takes the buffer
 * out of its slot before it writes. */
void writtenBehindADraw(World& world, Slot kind, unsigned draws, bool unbound) {
    const GLuint use = bufferProgram(kind, 1);
    for (const bool other : {false, true}) {
        world.second();
        std::array<GLuint, 2> names{};
        std::array<GLuint, 2> views{};
        glGenBuffers(2, names.data());
        glGenTextures(2, views.data());
        const auto [kept, spare] = names;
        put(kept, blueColour, Write::stream);
        put(spare, blueColour, Write::stream);
        world.first();
        const GLuint mine = texture(0);
        const GLuint aside = texture(0);
        attach(GL_FRAMEBUFFER, world.firstTarget, mine);
        glUseProgram(use);
        bindSlot(kind, 0, kept, views[0]);
        draw();
        glFinish();
        if (other)
            world.second();
        const std::uint32_t zero = 0;
        glBindBuffer(GL_COPY_WRITE_BUFFER, kept);
        glClearBufferSubData(
            GL_COPY_WRITE_BUFFER, GL_R32UI, 0, 16, GL_RED_INTEGER, GL_UNSIGNED_INT, &zero);
        put(kept, greenColour, Write::stream);
        glFinish();
        world.first();
        /* GL shows one context another's change only after it binds again. A
         * bind where no draw reads shows it and sets no slot anew. */
        glBindBuffer(GL_COPY_WRITE_BUFFER, kept);
        glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
        for (unsigned at = 0; at < draws; ++at)
            draw();
        if (unbound) {
            bindSlot(kind, 0, spare, views[1]);
            attach(GL_FRAMEBUFFER, world.firstTarget, aside);
            draw();
        }
        put(kept, redColour, Write::subData);
        expectIn(other, pixel(world.firstRead, mine), green,
            "a write reached the draws queued before it");
        bindSlot(kind, 0, 0, 0);
        glDeleteBuffers(2, names.data());
        glDeleteTextures(2, views.data());
        drop(mine);
        drop(aside);
    }
    glDeleteProgram(use);
}

/* Paints the square from `from` to `to`, both ways, into a picture. */
void paint(Picture& into, GLint from, GLint to, std::uint32_t colour) {
    for (GLint y = from; y < to; ++y) {
        for (GLint x = from; x < to; ++x)
            into[static_cast<std::size_t>(y * extent + x)] = colour;
    }
}

void expectPicture(const Picture& got, const Picture& wanted, const char* what) {
    for (std::size_t at = 0; at < got.size(); ++at) {
        if (got[at] == wanted[at])
            continue;
        std::fprintf(stderr, "at %zu, %zu\n", at % extent, at / extent);
        expect(got[at], wanted[at], what);
    }
}

/* Clears the whole draw framebuffer, or the square of `side` at its origin. */
void clearColour(const Colour& colour, GLsizei side = extent) {
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, side, side);
    glClearColor(colour[0], colour[1], colour[2], colour[3]);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 0);
}

/* What the first context writes into a texture whose attachment has a scissored
 * clear waiting. */
enum class Into : unsigned { copyBeside, uploadBeside, copyPartly };

/* A scissored clear waits, and a write of the same texture that does not cover
 * it follows: the clear is made first where the two overlap, and kept where
 * they do not. */
void scissoredClearThenAWrite(World& world, Into how) {
    const GLint at = how == Into::copyPartly ? 2 : extent / 2;
    constexpr GLsizei side = extent / 2;
    world.first();
    const GLuint source = texture(green);
    const GLuint mine = texture(0);
    attach(GL_FRAMEBUFFER, world.firstTarget, mine);
    drawColour(world, redColour);
    glFinish();
    clearColour(blueColour, extent / 4);
    if (how == Into::uploadBeside) {
        Picture pixels{};
        pixels.fill(green);
        glActiveTexture(GL_TEXTURE15);
        glBindTexture(GL_TEXTURE_2D, mine);
        glTexSubImage2D(
            GL_TEXTURE_2D, 0, at, at, side, side, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        glBindTexture(GL_TEXTURE_2D, 0);
        glActiveTexture(GL_TEXTURE0);
    } else {
        glCopyImageSubData(
            source, GL_TEXTURE_2D, 0, 0, 0, 0, mine, GL_TEXTURE_2D, 0, at, at, 0, side, side, 1);
    }
    Picture wanted{};
    wanted.fill(red);
    paint(wanted, 0, extent / 4, blue);
    paint(wanted, at, at + side, green);
    expectPicture(picture(world.firstRead, mine), wanted, "a write lost a scissored clear");
    attach(GL_FRAMEBUFFER, world.firstTarget, 0);
    drop(source);
    drop(mine);
}

/* A scissored clear waits, and a copy reads past the square it clears. */
void scissoredClearThenARead(World& world) {
    world.first();
    const GLuint mine = texture(0);
    const GLuint seen = texture(0);
    attach(GL_FRAMEBUFFER, world.firstTarget, mine);
    drawColour(world, redColour);
    glFinish();
    clearColour(blueColour, extent / 4);
    glCopyImageSubData(
        mine, GL_TEXTURE_2D, 0, 0, 0, 0, seen, GL_TEXTURE_2D, 0, 0, 0, 0, extent, extent, 1);
    Picture wanted{};
    wanted.fill(red);
    paint(wanted, 0, extent / 4, blue);
    expectPicture(picture(world.firstRead, seen), wanted, "a read did not get a scissored clear");
    attach(GL_FRAMEBUFFER, world.firstTarget, 0);
    drop(mine);
    drop(seen);
}

/* A texture of depth and stencil with the depth `value` everywhere. */
[[nodiscard]] GLuint depthStencilTexture(float value) {
    GLuint name = 0;
    glGenTextures(1, &name);
    glActiveTexture(GL_TEXTURE15);
    glBindTexture(GL_TEXTURE_2D, name);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH24_STENCIL8, extent, extent);
    const auto packed = static_cast<std::uint32_t>(value * 0xffffffU) << 8U;
    glClearTexImage(name, 0, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, &packed);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0);
    return name;
}

/* The depth of one pixel of the framebuffer, in hundredths. */
[[nodiscard]] std::uint32_t depthOf(GLuint framebuffer, GLint x, GLint y) {
    float value = -1;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
    glReadPixels(x, y, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &value);
    return static_cast<std::uint32_t>(std::lround(value * 100));
}

/* A framebuffer with a level of a depth texture and no colour. */
[[nodiscard]] GLuint depthOnly(GLenum attachment, GLuint depth, GLint level) {
    GLuint name = 0;
    glCreateFramebuffers(1, &name);
    glNamedFramebufferDrawBuffer(name, GL_NONE);
    glNamedFramebufferReadBuffer(name, GL_NONE);
    glNamedFramebufferTexture(name, attachment, depth, level);
    return name;
}

/* A scissored depth clear waits, and a blit of depth alone writes over it and
 * past it. */
void scissoredDepthClearThenADepthBlit(World& world) {
    world.first();
    const GLuint kept = depthStencilTexture(0.75F);
    const GLuint source = depthStencilTexture(0.5F);
    const GLuint mine = texture(0);
    const GLuint from = depthOnly(GL_DEPTH_STENCIL_ATTACHMENT, source, 0);
    attach(GL_FRAMEBUFFER, world.firstTarget, mine);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, kept, 0);
    drawColour(world, redColour);
    glFinish();
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, extent / 4, extent / 4);
    glClearDepth(0.25);
    glClear(GL_DEPTH_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    glClearDepth(1);
    glBlitNamedFramebuffer(from, world.firstTarget, 0, 0, extent / 2, extent / 2, 0, 0, extent / 2,
        extent / 2, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
    expect(depthOf(world.firstTarget, 0, 0), 50, "a depth blit was overwritten by an older clear");
    expect(depthOf(world.firstTarget, 6, 6), 50, "a depth blit was lost");
    expect(depthOf(world.firstTarget, 12, 12), 75, "a depth blit wrote outside itself");
    glBindFramebuffer(GL_FRAMEBUFFER, world.firstTarget);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    glDeleteFramebuffers(1, &from);
    drop(kept);
    drop(source);
    drop(mine);
}

/* An array of `layers` layers of the colour `rgba`. */
[[nodiscard]] GLuint layered(std::uint32_t rgba, GLsizei layers) {
    GLuint name = 0;
    glGenTextures(1, &name);
    glActiveTexture(GL_TEXTURE15);
    glBindTexture(GL_TEXTURE_2D_ARRAY, name);
    glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, extent, extent, layers);
    glClearTexImage(name, 0, GL_RGBA, GL_UNSIGNED_BYTE, &rgba);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    glActiveTexture(GL_TEXTURE0);
    return name;
}

/* The one colour of a layer, or 0xdeadbeef. */
[[nodiscard]] std::uint32_t layerColour(World& world, GLuint array, GLint layer) {
    Picture pixels{};
    glBindFramebuffer(GL_READ_FRAMEBUFFER, world.firstRead);
    glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, array, 0, layer);
    glReadPixels(0, 0, extent, extent, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, 0, 0, 0);
    for (const auto value : pixels) {
        if (value != pixels[0])
            return 0xdeadbeefU;
    }
    return pixels[0];
}

/* A clear of the second and third of four layers waits, and a copy writes the
 * first and second. */
void clearOfLayersThenACopyAcrossThem(World& world) {
    world.first();
    const GLuint array = layered(red, 4);
    const GLuint source = layered(green, 2);
    GLuint view = 0;
    glGenTextures(1, &view);
    glTextureView(view, GL_TEXTURE_2D_ARRAY, array, GL_RGBA8, 0, 1, 1, 2);
    glBindFramebuffer(GL_FRAMEBUFFER, world.firstTarget);
    glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, view, 0);
    clearColour(redColour);
    glFinish();
    clearColour(blueColour);
    glCopyImageSubData(source, GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, array, GL_TEXTURE_2D_ARRAY, 0, 0, 0,
        0, extent, extent, 2);
    expect(layerColour(world, array, 0), green, "the copy was lost beside a waiting clear");
    expect(layerColour(world, array, 1), green, "an older clear went over the copy");
    expect(layerColour(world, array, 2), blue, "a clear that waited was lost");
    expect(layerColour(world, array, 3), red, "a layer nothing wrote changed");
    glBindFramebuffer(GL_FRAMEBUFFER, world.firstTarget);
    glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, 0, 0);
    glDeleteTextures(1, &view);
    drop(array);
    drop(source);
}

/* A clear of both layers of an array waits, and one layer is cleared as a
 * texture. */
void clearThenATextureClearOfALayer(World& world) {
    world.first();
    const GLuint array = layered(blue, 2);
    glBindFramebuffer(GL_FRAMEBUFFER, world.firstTarget);
    glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, array, 0);
    clearColour(blueColour);
    glFinish();
    clearColour(redColour);
    glClearTexSubImage(array, 0, 0, 0, 0, extent, extent, 1, GL_RGBA, GL_UNSIGNED_BYTE, &green);
    expect(layerColour(world, array, 0), green, "an older clear went over a texture clear");
    expect(layerColour(world, array, 1), red, "a clear that waited was lost");
    glBindFramebuffer(GL_FRAMEBUFFER, world.firstTarget);
    glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, 0, 0);
    drop(array);
}

/* A depth attachment is invalidated, cleared and copied before any draw. */
void invalidatedThenCleared(World& world) {
    world.first();
    const GLuint depth = depthTexture(extent, 1, 0.75F);
    const GLuint seen = depthTexture(extent, 1, 0.5F);
    const GLuint mine = texture(0);
    attach(GL_FRAMEBUFFER, world.firstTarget, mine);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
    drawColour(world, redColour);
    glFinish();
    constexpr GLenum gone = GL_DEPTH_ATTACHMENT;
    glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &gone);
    glClearDepth(0.25);
    glClear(GL_DEPTH_BUFFER_BIT);
    glClearDepth(1);
    glCopyImageSubData(
        depth, GL_TEXTURE_2D, 0, 0, 0, 0, seen, GL_TEXTURE_2D, 0, 0, 0, 0, extent, extent, 1);
    const GLuint into = depthOnly(GL_DEPTH_ATTACHMENT, seen, 0);
    expect(depthOf(into, 0, 0), 25, "a depth clear after an invalidate was lost");
    glBindFramebuffer(GL_FRAMEBUFFER, world.firstTarget);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    glDeleteFramebuffers(1, &into);
    drop(depth);
    drop(seen);
    drop(mine);
}

/* An attachment is bound to compute as an image, a clear of it waits, and the
 * next dispatch writes one pixel. */
void clearThenADispatch(World& world) {
    world.first();
    const GLuint dot = linkProgram({compileShader(GL_COMPUTE_SHADER,
        "#version 460 core\n"
        "layout(local_size_x = 1) in;\n"
        "layout(rgba8, binding = 0) uniform writeonly image2D picture;\n"
        "uniform vec4 colour;\n"
        "void main() { imageStore(picture, ivec2(0), colour); }\n")});
    const GLint colour = glGetUniformLocation(dot, "colour");
    const GLuint mine = texture(0);
    const auto dispatch = [&](const Colour& value) {
        glUniform4fv(colour, 1, value.data());
        glDispatchCompute(1, 1, 1);
        glMemoryBarrier(GL_ALL_BARRIER_BITS);
    };
    glUseProgram(dot);
    glBindImageTexture(0, mine, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
    dispatch(redColour);
    attach(GL_FRAMEBUFFER, world.firstTarget, mine);
    glFinish();
    clearColour(blueColour);
    dispatch(greenColour);
    Picture wanted{};
    wanted.fill(blue);
    paint(wanted, 0, 1, green);
    expectPicture(
        picture(world.firstRead, mine), wanted, "a clear that waited went over a later dispatch");
    glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
    attach(GL_FRAMEBUFFER, world.firstTarget, 0);
    glDeleteProgram(dot);
    drop(mine);
}

/* A clear of a level of a texture waits, and a blit that would write the whole
 * level follows under a condition that fails: the clear is still made. */
void clearThenAConditionalBlit(World& world) {
    world.first();
    const GLuint source = texture(green);
    GLuint from = 0;
    glCreateFramebuffers(1, &from);
    glNamedFramebufferTexture(from, GL_COLOR_ATTACHMENT0, source, 0);
    GLuint query = 0;
    glGenQueries(1, &query);
    glBeginQuery(GL_SAMPLES_PASSED, query);
    glEndQuery(GL_SAMPLES_PASSED);
    for (const GLint level : {1, 0}) {
        GLuint mine = 0;
        glCreateTextures(GL_TEXTURE_2D, 1, &mine);
        glTextureStorage2D(mine, level + 1, GL_RGBA8, extent << level, extent << level);
        glBindFramebuffer(GL_FRAMEBUFFER, world.firstTarget);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, mine, level);
        drawColour(world, redColour);
        glFinish();
        clearColour(blueColour);
        glBeginConditionalRender(query, GL_QUERY_WAIT);
        glBlitNamedFramebuffer(from, world.firstTarget, 0, 0, extent, extent, 0, 0, extent, extent,
            GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glEndConditionalRender();
        Picture got{};
        glReadPixels(0, 0, extent, extent, GL_RGBA, GL_UNSIGNED_BYTE, got.data());
        Picture wanted{};
        wanted.fill(blue);
        expectPicture(got, wanted,
            level == 1 ? "a clear of level 1 was lost under a conditional blit"
                       : "a clear of level 0 was lost under a conditional blit");
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        drop(mine);
    }
    glDeleteQueries(1, &query);
    glDeleteFramebuffers(1, &from);
    drop(source);
}

/* A depth clear waits, a scissored blit between two other framebuffers
 * follows, and a draw that uses no depth: the clear is still made. */
void depthClearThenABlitElsewhere(World& world) {
    world.first();
    for (const bool blit : {false, true}) {
        const GLuint depth = depthTexture(extent, 1, 0.75F);
        const GLuint mine = texture(0);
        const std::array<GLuint, 2> others{texture(green), texture(blue)};
        std::array<GLuint, 2> framebuffers{};
        glCreateFramebuffers(2, framebuffers.data());
        attach(GL_FRAMEBUFFER, world.firstTarget, mine);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
        for (unsigned at = 0; at < 2; ++at) {
            glNamedFramebufferTexture(framebuffers[at], GL_COLOR_ATTACHMENT0, others[at], 0);
            glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[at]);
            drawColour(world, greenColour);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, world.firstTarget);
        glClearDepth(0.25);
        glClear(GL_DEPTH_BUFFER_BIT);
        glClearDepth(1);
        if (blit) {
            glEnable(GL_SCISSOR_TEST);
            glScissor(0, 0, extent / 2, extent / 2);
            glBlitNamedFramebuffer(framebuffers[0], framebuffers[1], 0, 0, extent, extent, 0, 0,
                extent, extent, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            glDisable(GL_SCISSOR_TEST);
        }
        drawColour(world, redColour);
        expectIn(blit, depthAt(world.firstTarget), 25, "a depth clear that waited was lost");
        expectIn(blit, pixel(world.firstRead, mine), red, "the draw after the clear was lost");
        glBindFramebuffer(GL_FRAMEBUFFER, world.firstTarget);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
        glDeleteFramebuffers(2, framebuffers.data());
        drop(depth);
        drop(mine);
        drop(others[0]);
        drop(others[1]);
    }
}

/* The first context has a buffer bound for a dispatch to write, the second
 * gives it new storage, and the first invalidates it, dispatches into it again
 * and writes it before the dispatch has run: the write stays. */
void invalidatedAfterAReplacement(World& world) {
    world.first();
    const GLuint use = linkProgram({compileShader(GL_COMPUTE_SHADER,
        "#version 460 core\n"
        "layout(local_size_x = 64) in;\n"
        "layout(std430, binding = 0) writeonly buffer S { vec4 c[64]; };\n"
        "uniform vec4 colour;\n"
        "void main() { c[gl_GlobalInvocationID.x] = colour; }\n")});
    const GLint colour = glGetUniformLocation(use, "colour");
    const auto dispatch = [&](const Colour& value) {
        glUniform4fv(colour, 1, value.data());
        glDispatchCompute(1, 1, 1);
        glMemoryBarrier(GL_ALL_BARRIER_BITS);
    };
    for (const bool other : {false, true}) {
        world.second();
        GLuint kept = 0;
        glGenBuffers(1, &kept);
        put(kept, blueColour, Write::data);
        glFinish();
        world.first();
        glUseProgram(use);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, kept);
        dispatch(blueColour);
        glFinish();
        if (other) {
            world.second();
            replaceStorage(kept, blueColour);
            glFinish();
            world.first();
        }
        glBindBuffer(GL_COPY_WRITE_BUFFER, kept);
        glInvalidateBufferData(kept);
        dispatch(greenColour);
        glBufferSubData(GL_COPY_WRITE_BUFFER, 0, sizeof(redColour), redColour.data());
        Colour got{};
        glGetBufferSubData(GL_COPY_WRITE_BUFFER, 0, sizeof(got), got.data());
        expectIn(other,
            got == redColour         ? red
                : got == greenColour ? green
                                     : blue,
            red, "a dispatch went over a later write");
        glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0);
        glDeleteBuffers(1, &kept);
    }
    glDeleteProgram(use);
}

/* What the first context draws from while another thread replaces it. */
enum class Source : unsigned { vertices, indices };

/* The first context draws from a buffer often enough for its driver thread to
 * have run the draws, the second gives the buffer new storage on a thread of
 * its own, and the first draws again having changed nothing: in the same batch,
 * with no state that says to bind the buffer anew. */
void replacedByAnotherThread(World& world, Source source) {
    /* More draws than the calls of one handed-over batch. */
    constexpr unsigned queued = 4000;
    const bool indexed = source == Source::indices;
    world.first();
    const GLuint use = indexed ? program("#version 460 core\n"
                                         "flat out vec4 v;\n"
                                         "void main() {\n"
                                         "   int corner = gl_VertexID % 3;\n"
                                         "   vec2 p = vec2((corner << 1) & 2, corner & 2);\n"
                                         "   gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
                                         "   v = gl_VertexID < 3 ? vec4(1, 0, 0, 1)\n"
                                         "                       : vec4(0, 1, 0, 1);\n"
                                         "}\n",
                                     "#version 460 core\n"
                                     "flat in vec4 v; out vec4 o; void main() { o = v; }\n")
                               : bufferProgram(Slot::vertex, 1);
    const GLuint mine = texture(0);
    GLuint kept = 0;
    glGenBuffers(1, &kept);
    constexpr std::array<GLuint, 3> before{0, 1, 2};
    constexpr std::array<GLuint, 3> after{3, 4, 5};
    attach(GL_FRAMEBUFFER, world.firstTarget, mine);
    glUseProgram(use);
    if (indexed) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, kept);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(before), before.data(), GL_STREAM_DRAW);
    } else {
        put(kept, redColour, Write::stream);
        bindSlot(Slot::vertex, 0, kept, 0);
    }
    const auto drawFrom = [&] {
        if (indexed)
            glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_INT, nullptr);
        else
            draw();
    };
    for (unsigned at = 0; at < queued; ++at)
        drawFrom();
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    std::thread{[&] {
        world.rig.useSecond();
        if (indexed) {
            glBindBuffer(GL_COPY_WRITE_BUFFER, kept);
            glBufferData(GL_COPY_WRITE_BUFFER, sizeof(after), after.data(), GL_STREAM_DRAW);
            glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
        } else {
            put(kept, greenColour, Write::stream);
        }
        glFinish();
        require(world.rig.provider().makeCurrent(nullptr) == 0, "the context was not released");
    }}.join();
    /* A bind shows the change to this context and sets no state of the draw. */
    glBindBuffer(indexed ? GL_ELEMENT_ARRAY_BUFFER : GL_ARRAY_BUFFER, kept);
    if (!indexed)
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    drawFrom();
    expect(pixel(world.firstRead, mine), green, "a draw read the storage the buffer had before");
    if (indexed)
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    else
        bindSlot(Slot::vertex, 0, 0, 0);
    attach(GL_FRAMEBUFFER, world.firstTarget, 0);
    glDeleteBuffers(1, &kept);
    glDeleteProgram(use);
    drop(mine);
}

/* The first context has a depth texture attached and bound to sample. The
 * second binds it in the same slot and takes it away. The first then writes
 * depth and samples it with depth writes off. GL asks for a texture barrier
 * between the two draws; with or without one, the second context changes
 * nothing. */
void depthSampledWhileAttached(World& world, bool barrier) {
    const GLuint use = program("#version 460 core\n"
                               "uniform float z;\n"
                               "void main() {\n"
                               "   vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
                               "   gl_Position = vec4(p * 2.0 - 1.0, z, 1.0);\n"
                               "}\n",
        "#version 460 core\n"
        "layout(binding = 0) uniform sampler2D kept;\n"
        "uniform int fetch;\n"
        "out vec4 o;\n"
        "void main() {\n"
        "   o = fetch != 0 ? vec4(texelFetch(kept, ivec2(0), 0).r, 0, 0, 1) : vec4(0, 0, 1, 1);\n"
        "}\n");
    const GLint z = glGetUniformLocation(use, "z");
    const GLint fetch = glGetUniformLocation(use, "fetch");
    const auto drawAt = [&](float at, int fetching) {
        glUseProgram(use);
        glUniform1f(z, at);
        glUniform1i(fetch, fetching);
        draw();
    };
    for (const bool other : {false, true}) {
        world.first();
        const GLuint depth = depthTexture(extent, 1, 1);
        const GLuint mine = texture(0);
        const GLuint theirs = texture(0);
        attach(GL_FRAMEBUFFER, world.firstTarget, mine);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
        glBindTexture(GL_TEXTURE_2D, depth);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_ALWAYS);
        drawAt(0, 0);
        glFinish();
        if (other) {
            world.second();
            attach(GL_FRAMEBUFFER, world.secondTarget, theirs);
            glBindTexture(GL_TEXTURE_2D, depth);
            drawAt(0, 1);
            glBindTexture(GL_TEXTURE_2D, 0);
            drawAt(0, 1);
            glFinish();
            world.first();
        }
        drawAt(-0.5F, 0);
        if (barrier)
            glTextureBarrier();
        glDepthMask(GL_FALSE);
        drawAt(0, 1);
        expectIn(other, pixel(world.firstRead, mine), 0xff000040U,
            "a draw sampled a depth that was not the one written before it");
        glDepthMask(GL_TRUE);
        glDisable(GL_DEPTH_TEST);
        glDepthFunc(GL_LESS);
        glBindTexture(GL_TEXTURE_2D, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, world.firstTarget);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
        drop(depth);
        drop(mine);
        drop(theirs);
    }
    glDeleteProgram(use);
}

struct Row {
    const char* name;
    void (*run)(World&);
};

constexpr Row rows[]{
    {"a resolve into what another context wrote as an image",
        [](World& world) { resolve(world, false, false); }},
    {"a resolve into what another context drew through a view",
        [](World& world) { resolve(world, true, false); }},
    {"a resolve that ends a long pass, after an image write",
        [](World& world) { resolve(world, false, true); }},
    {"a resolve that ends a long pass, after a view draw",
        [](World& world) { resolve(world, true, true); }},
    {"a sampler view of what another context wrote as an image", sampled},
    {"a view kept bound while another context replaces the image", imageReplacedUnderAView},
    {"an image bound again after another context replaced it", imageBoundAgain},
    {"a uniform buffer replaced by another context before a draw",
        [](World& world) { replacedBeforeADraw(world, false); }},
    {"uniform buffers replaced by both contexts before a draw",
        [](World& world) { replacedBeforeADraw(world, true); }},
    {"a uniform buffer in another slot in each context, replaced",
        [](World& world) { replacedInASlot(world, Slot::uniform, false); }},
    {"a storage buffer in another slot in each context, replaced",
        [](World& world) { replacedInASlot(world, Slot::storage, false); }},
    {"a texel buffer in another slot in each context, replaced",
        [](World& world) { replacedInASlot(world, Slot::texel, false); }},
    {"a uniform buffer replaced after another context left its slot",
        [](World& world) { replacedInASlot(world, Slot::uniform, true); }},
    {"a buffer overwritten after another context replaced it", overwrittenAfterAReplacement},
    {"a buffer image bound again after another context replaced the buffer", bufferImageBoundAgain},
    {"a clear of a texture that another context attaches elsewhere",
        [](World& world) { clearedWhileAttached(world, true); }},
    {"a clear of a texture that another context attached and left",
        [](World& world) { clearedWhileAttached(world, false); }},
    {"a clear before a blit into a texture another context left", clearedBeforeABlit},
    {"a waiting depth clear, a copy to another level, a draw without depth test",
        [](World& world) { depthClearThenAWrite(world, Beside::level, false); }},
    {"a waiting depth clear, a copy to another level, a draw that writes no depth",
        [](World& world) { depthClearThenAWrite(world, Beside::level, true); }},
    {"a waiting depth clear, a copy into the colour, a draw without depth test",
        [](World& world) { depthClearThenAWrite(world, Beside::colourCopy, false); }},
    {"a waiting depth clear, a copy into the colour, a draw that writes no depth",
        [](World& world) { depthClearThenAWrite(world, Beside::colourCopy, true); }},
    {"a waiting depth clear, an upload into the colour, a draw without depth test",
        [](World& world) { depthClearThenAWrite(world, Beside::colourUpload, false); }},
    {"a waiting depth clear, an upload into the colour, a draw that writes no depth",
        [](World& world) { depthClearThenAWrite(world, Beside::colourUpload, true); }},
    {"a waiting depth clear, a blit into the colour, a draw without depth test",
        [](World& world) { depthClearThenAWrite(world, Beside::colourBlit, false); }},
    {"a waiting depth clear, a blit into the colour, a draw that writes no depth",
        [](World& world) { depthClearThenAWrite(world, Beside::colourBlit, true); }},
    {"a waiting scissored depth clear, a copy, a draw without depth", scissoredDepthClearThenACopy},
    {"a clear of a smaller level kept when a larger one is written",
        [](World& world) { clearThenAWriteElsewhere(world, Kept::smallerLevel); }},
    {"a scissored clear of a larger level kept when a smaller one is written",
        [](World& world) { clearThenAWriteElsewhere(world, Kept::largerLevel); }},
    {"a clear of one attached layer kept when another is written",
        [](World& world) { clearThenAWriteElsewhere(world, Kept::otherLayer); }},
    {"a clear of a smaller level kept when a larger one is uploaded",
        [](World& world) { clearThenAWriteElsewhere(world, Kept::smallerLevelUpload); }},
    {"a uniform buffer written behind 1 draw after its replacement",
        [](World& world) { writtenBehindADraw(world, Slot::uniform, 1, false); }},
    {"a uniform buffer written behind 60 draws after its replacement",
        [](World& world) { writtenBehindADraw(world, Slot::uniform, 60, false); }},
    {"a storage buffer written behind 1 draw after its replacement",
        [](World& world) { writtenBehindADraw(world, Slot::storage, 1, false); }},
    {"a storage buffer written behind 60 draws after its replacement",
        [](World& world) { writtenBehindADraw(world, Slot::storage, 60, false); }},
    {"a texel buffer written behind 1 draw after its replacement",
        [](World& world) { writtenBehindADraw(world, Slot::texel, 1, false); }},
    {"a texel buffer written behind 60 draws after its replacement",
        [](World& world) { writtenBehindADraw(world, Slot::texel, 60, false); }},
    {"a vertex buffer written behind 1 draw after its replacement",
        [](World& world) { writtenBehindADraw(world, Slot::vertex, 1, false); }},
    {"a vertex buffer written behind 60 draws after its replacement",
        [](World& world) { writtenBehindADraw(world, Slot::vertex, 60, false); }},
    {"a uniform buffer unbound after a draw and written before the draw has run",
        [](World& world) { writtenBehindADraw(world, Slot::uniform, 1, true); }},
    {"a storage buffer unbound after a draw and written before the draw has run",
        [](World& world) { writtenBehindADraw(world, Slot::storage, 1, true); }},
    {"a scissored clear kept when a copy writes beside it",
        [](World& world) { scissoredClearThenAWrite(world, Into::copyBeside); }},
    {"a scissored clear kept when an upload writes beside it",
        [](World& world) { scissoredClearThenAWrite(world, Into::uploadBeside); }},
    {"a scissored clear made before a copy that writes part of it",
        [](World& world) { scissoredClearThenAWrite(world, Into::copyPartly); }},
    {"a scissored clear made before a copy that reads past it", scissoredClearThenARead},
    {"a scissored depth clear made before a depth blit that writes past it",
        scissoredDepthClearThenADepthBlit},
    {"a clear of attached layers made before a copy across them", clearOfLayersThenACopyAcrossThem},
    {"a clear of an attached array made before a texture clear of a layer",
        clearThenATextureClearOfALayer},
    {"a depth clear after an invalidate, copied before a draw", invalidatedThenCleared},
    {"a clear of an attachment that compute has bound, then a dispatch", clearThenADispatch},
    {"a clear of an attachment, then a conditional blit that fails", clearThenAConditionalBlit},
    {"a depth clear that waits, a scissored blit elsewhere, a draw without depth test",
        depthClearThenABlitElsewhere},
    {"a storage buffer invalidated after its replacement, written behind a dispatch",
        invalidatedAfterAReplacement},
    {"a vertex buffer replaced by another thread between two draws",
        [](World& world) { replacedByAnotherThread(world, Source::vertices); }},
    {"an index buffer replaced by another thread between two draws",
        [](World& world) { replacedByAnotherThread(world, Source::indices); }},
    {"an export of what another context wrote as an image", exported},
    {"attachments taken off while another context writes them", attachmentsTakenOff},
    {"vertex buffers replaced under another context",
        [](World& world) { replacedBuffers(world, Slot::vertex, Write::data, true); }},
    {"vertex buffers replaced by mapping them under another context",
        [](World& world) { replacedBuffers(world, Slot::vertex, Write::map, true); }},
    {"vertex buffers overwritten under another context",
        [](World& world) { replacedBuffers(world, Slot::vertex, Write::subData, true); }},
    {"vertex buffers replaced under a context that keeps them bound",
        [](World& world) { replacedBuffers(world, Slot::vertex, Write::data, false); }},
    {"uniform buffers replaced under another context",
        [](World& world) { replacedBuffers(world, Slot::uniform, Write::data, true); }},
    {"storage buffers replaced under another context",
        [](World& world) { replacedBuffers(world, Slot::storage, Write::data, true); }},
    {"texel buffers replaced under another context",
        [](World& world) { replacedBuffers(world, Slot::texel, Write::data, true); }},
    {"a texel buffer only another context has bound, replaced", replacedWithNoViewOfItsOwn},
    {"a sampler view unbound while another context writes its texture",
        [](World& world) { textureUnbound(world, false); }},
    {"an image unbound while another context writes its texture",
        [](World& world) { textureUnbound(world, true); }},
    {"a uniform buffer unbound while another context writes it",
        [](World& world) { bufferUnbound(world, Slot::uniform); }},
    {"a storage buffer unbound while another context writes it",
        [](World& world) { bufferUnbound(world, Slot::storage); }},
    {"a vertex buffer unbound while another context writes it",
        [](World& world) { bufferUnbound(world, Slot::vertex); }},
    {"a texel buffer unbound while another context writes it",
        [](World& world) { bufferUnbound(world, Slot::texel); }},
    {"a depth texture sampled while attached, after another context unbound it",
        [](World& world) { depthSampledWhileAttached(world, false); }},
    {"a depth texture sampled after a texture barrier, after another context unbound it",
        [](World& world) { depthSampledWhileAttached(world, true); }},
    {"a context destroyed that has bound what another writes", destroyed},
    {"a context left after each number of render passes", passesThenLeft},
    {"vertex buffers unbound one by one", [](World& world) { spread(world, Spread::vertex); }},
    {"uniform buffers unbound one by one", [](World& world) { spread(world, Spread::uniform); }},
    {"storage buffers unbound one by one", [](World& world) { spread(world, Spread::storage); }},
    {"texel buffers unbound one by one", [](World& world) { spread(world, Spread::texel); }},
    {"sampler views unbound one by one", [](World& world) { spread(world, Spread::sampled); }},
    {"images unbound one by one", [](World& world) { spread(world, Spread::image); }},
};

/* The programs and the objects of each context. */
void prepare(World& world) {
    world.rig.useFirst();
    glGenVertexArrays(1, &world.firstArray);
    glBindVertexArray(world.firstArray);
    glGenFramebuffers(1, &world.firstTarget);
    glGenFramebuffers(1, &world.firstRead);
    world.slow = std::make_unique<SlowDraw>(extent);
    (void)warmedCompile(*world.slow);
    world.fill = linkProgram({compileShader(GL_COMPUTE_SHADER,
        "#version 460 core\n"
        "layout(local_size_x = 16, local_size_y = 16) in;\n"
        "layout(rgba8, binding = 0) uniform writeonly image2D picture;\n"
        "uniform vec4 colour;\n"
        "void main() {\n"
        "   imageStore(picture, ivec2(gl_GlobalInvocationID.xy), colour);\n"
        "}\n")});
    world.fillColour = glGetUniformLocation(world.fill, "colour");
    world.plain = program(fullScreen,
        "#version 460 core\n"
        "uniform vec4 colour;\n"
        "out vec4 o;\n"
        "void main() { o = colour; }\n");
    world.plainColour = glGetUniformLocation(world.plain, "colour");
    world.sample = textureProgram(false, 1);
    glFinish();

    world.rig.useSecond();
    glGenVertexArrays(1, &world.secondArray);
    glBindVertexArray(world.secondArray);
    glGenFramebuffers(1, &world.secondTarget);
    glGenFramebuffers(1, &world.secondRead);
    glGenFramebuffers(1, &world.secondMany);
    glFinish();
}

} // namespace

int main(int argc, char** argv) {
    std::string only;
    unsigned times = 3;
    for (int at = 1; at < argc; ++at) {
        char* end = nullptr;
        const unsigned long number = std::strtoul(argv[at], &end, 10);
        if (end != argv[at] && *end == '\0')
            times = static_cast<unsigned>(number);
        else
            only = argv[at];
    }
    Rig rig;
    if (!rig.ready())
        return skip("no host GL contexts that share objects");
    if (!exportOffered(rig))
        return skip("no Metal texture export");
    World world{rig};
    prepare(world);
    for (const auto& row : rows) {
        if (!only.empty() && std::string_view{row.name}.find(only) == std::string_view::npos)
            continue;
        uml::testing::Watchdog watchdog{row.name, caseLimit};
        for (unsigned time = 0; time < times; ++time) {
            row.run(world);
            world.first();
            require(glGetError() == GL_NO_ERROR, "the first context's GL error");
            world.second();
            require(glGetError() == GL_NO_ERROR, "the second context's GL error");
        }
        std::fprintf(stderr, "context hazard: %s: ok\n", row.name);
    }
    return 0;
}
