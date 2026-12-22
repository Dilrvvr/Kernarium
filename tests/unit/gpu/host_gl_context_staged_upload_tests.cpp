// SPDX-License-Identifier: GPL-2.0-or-later

// An image that a context uploads into a texture another context's queued work
// still writes goes through a staging buffer, so the upload does not wait for
// that work, which can be a shader compile of any length. The contract under
// test is what that path keeps of the upload:
//
//  - the picture: a texture that the context renders into, with a clear still
//    pending in the render pass, takes an upload and a later clear in the order
//    they were made, whether the upload is small enough to be queued with the
//    commands or large enough to be staged;
//  - the render pass: an upload into an attachment of the framebuffer ends the
//    render pass at the copy, so that a depth attachment that a later part of
//    the picture enables, clears or invalidates belongs to the pass it was made
//    in and not to the one before it, whether the upload is queued with the
//    commands or staged;
//  - the layout: a staging buffer holds the rows the upload really reads, so a
//    layer stride that is not a multiple of the row height (a pixel store of
//    image height 1 on a 2D image) or that is four gibibytes (a 3D layer that
//    a pixel store of image height 0xFFFFFF spaces) takes the bytes it should
//    and no more, and rows that are not a whole number of texels are not
//    staged at all; and
//  - the owner: a texture that more than one context has used is never written
//    in place by an upload while a call of another context may still read it
//    (the per-context batch counters that tell a texture is done are not
//    comparable between contexts), so its uploads are staged or wait, and a
//    texture that one context alone uses is still written in place, with no
//    upload staged and none waiting for the driver thread; and
//  - the cap: a context keeps no more than 32 MiB of staging buffers waiting
//    for its driver thread, and the uploads past it take the path that waits
//    and are not lost.
//
// A switch of context on one thread waits for the driver thread of the context
// it leaves, so the cases that need the first context's work still queued have
// the second context current on a thread of its own.
//
// Mesa prints how many uploads a context staged, the largest and the most it
// held at once when it is run with GALLIUM_TC_STATS=true, so the cases run in a
// child process that this one starts with the variable set.

#include "host_gl_child_stats.hpp"
#include "host_gl_context_rig.hpp"
#include "host_gl_test_support.hpp"
#include "require.hpp"
#include "watchdog.hpp"

#include <epoxy/egl.h>
#include <epoxy/gl.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using namespace uml::gpu::testing::rig;
using uml::testing::require;

constexpr const char* childArgument = "--child";
constexpr const char* pictureMode = "picture";
constexpr const char* layoutMode = "layout";
constexpr const char* floodMode = "flood";
constexpr const char* depthMode = "depth";
constexpr const char* rowsMode = "rows";
constexpr const char* singleMode = "single";
constexpr const char* sharedMode = "shared";
constexpr unsigned stagingCapBytes = 32U * 1024U * 1024U;
constexpr GLsizei floodSide = 1024;
constexpr unsigned floodUploads = 24;
// Fresh draws that hold a context's driver thread while uploads are made.
constexpr unsigned holdingDraws = 5;
constexpr auto childBudget = std::chrono::seconds {150};

struct Pixel {
    std::uint8_t red, green, blue, alpha;
    friend bool operator==(const Pixel&, const Pixel&) = default;
};

[[nodiscard]] Pixel patternAt(unsigned x, unsigned y)
{
    return {static_cast<std::uint8_t>(x * 4U + 1U), static_cast<std::uint8_t>(y * 4U + 2U), 77, 255};
}

/* A write to `texture` that is queued behind the context's compile: the
 * texture is busy for any other context from here on. */
void holdBehindCompile(SlowDraw& draw, unsigned draws)
{
    for (unsigned count = 0; count < draws; ++count)
        draw.queue();
}

/* A clear that has not been applied when the upload is made, an upload into
 * the middle of the texture, and a clear of a corner after it: the picture is
 * the blue clear, the upload where it was made, and the green corner last. */
void pictureCase(Rig& rig, bool busy, GLsizei uploaded)
{
    rig.useFirst();
    SlowDraw draw;
    (void)warmedCompile(draw);
    glFinish();
    if (busy) {
        holdBehindCompile(draw, holdingDraws);
        glFlush();
    }
    onASecondThread(rig, [&] {
        GLuint framebuffer = 0;
        glGenFramebuffers(1, &framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glFramebufferTexture2D(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, draw.texture(), 0);
        require(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE,
            "the second context's framebuffer is not complete");
        glViewport(0, 0, side, side);
        glClearColor(0.0F, 0.0F, 1.0F, 1.0F);
        glClear(GL_COLOR_BUFFER_BIT);

        constexpr GLint corner = 16;
        std::vector<Pixel> image(
            static_cast<std::size_t>(uploaded) * static_cast<std::size_t>(uploaded));
        for (GLsizei y = 0; y < uploaded; ++y) {
            for (GLsizei x = 0; x < uploaded; ++x) {
                image[static_cast<std::size_t>(y * uploaded + x)] =
                    patternAt(static_cast<unsigned>(x), static_cast<unsigned>(y));
            }
        }
        glBindTexture(GL_TEXTURE_2D, draw.texture());
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexSubImage2D(GL_TEXTURE_2D, 0, corner, corner, uploaded, uploaded, GL_RGBA,
            GL_UNSIGNED_BYTE, image.data());

        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, corner, corner);
        glClearColor(0.0F, 1.0F, 0.0F, 1.0F);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        glFinish();
        require(glGetError() == GL_NO_ERROR, "the picture raised a GL error");

        std::vector<Pixel> picture(static_cast<std::size_t>(side) * static_cast<std::size_t>(side));
        glReadPixels(0, 0, side, side, GL_RGBA, GL_UNSIGNED_BYTE, picture.data());
        unsigned wrong = 0;
        for (GLsizei y = 0; y < side; ++y) {
            for (GLsizei x = 0; x < side; ++x) {
                Pixel wanted {0, 0, 255, 255};
                if (x >= corner && x < corner + uploaded && y >= corner && y < corner + uploaded) {
                    wanted = patternAt(
                        static_cast<unsigned>(x - corner), static_cast<unsigned>(y - corner));
                }
                if (x < corner && y < corner)
                    wanted = {0, 255, 0, 255};
                if (picture[static_cast<std::size_t>(y * side + x)] != wanted) {
                    if (wrong++ < 4) {
                        const Pixel got = picture[static_cast<std::size_t>(y * side + x)];
                        std::fprintf(stderr, "pixel %d,%d is %u,%u,%u,%u, wanted %u,%u,%u,%u\n", x,
                            y, got.red, got.green, got.blue, got.alpha, wanted.red, wanted.green,
                            wanted.blue, wanted.alpha);
                    }
                }
            }
        }
        require(wrong == 0,
            "a texture that is rendered into lost pixels of an upload or of a clear");
        glDeleteFramebuffers(1, &framebuffer);
    });
    glFinish();
}

void picture(Rig& rig)
{
    // 8x8 is queued with the commands; 32x32 is staged when the texture is
    // busy and goes straight to the driver when it is not.
    for (const bool busy : {false, true}) {
        for (const GLsizei uploaded : {8, 32}) {
            std::fprintf(stderr, "picture: %s texture, %dx%d upload\n", busy ? "busy" : "idle",
                uploaded, uploaded);
            pictureCase(rig, busy, uploaded);
        }
    }
}

/* A framebuffer of a colour and a depth texture, a program that draws the
 * whole of it in one colour at a depth. */
struct DepthScene {
    GLuint program {};
    GLint depthLocation {};
    GLint colourLocation {};
    GLuint array {};
    GLuint framebuffer {};
    GLuint colour {};
    GLuint depth {};

    DepthScene()
    {
        program = uml::gpu::testing::linkProgram({
            uml::gpu::testing::compileShader(GL_VERTEX_SHADER,
                "#version 460 core\n"
                "uniform float ndcZ;\n"
                "void main(void) {\n"
                "   vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
                "   gl_Position = vec4(p * 2.0 - 1.0, ndcZ, 1.0);\n"
                "}\n"),
            uml::gpu::testing::compileShader(GL_FRAGMENT_SHADER,
                "#version 460 core\n"
                "uniform vec4 colour;\n"
                "out vec4 outColour;\n"
                "void main(void) { outColour = colour; }\n")});
        depthLocation = glGetUniformLocation(program, "ndcZ");
        colourLocation = glGetUniformLocation(program, "colour");
        glGenVertexArrays(1, &array);
        glGenFramebuffers(1, &framebuffer);
        glGenTextures(1, &colour);
        glGenTextures(1, &depth);
        glBindTexture(GL_TEXTURE_2D, colour);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, side, side);
        glBindTexture(GL_TEXTURE_2D, depth);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH_COMPONENT32F, side, side);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colour, 0);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
        require(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE,
            "the framebuffer of colour and depth is not complete");
        glBindVertexArray(array);
        glViewport(0, 0, side, side);
        glUseProgram(program);
        glClearDepth(1.0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glFinish();
    }

    DepthScene(const DepthScene&) = delete;
    DepthScene& operator=(const DepthScene&) = delete;

    ~DepthScene()
    {
        glDeleteTextures(1, &depth);
        glDeleteTextures(1, &colour);
        glDeleteFramebuffers(1, &framebuffer);
        glDeleteVertexArrays(1, &array);
        glDeleteProgram(program);
    }

    /* Draws the whole of the framebuffer at a depth of the clip space. */
    void draw(float ndcZ, float red, float green, float blue) const
    {
        glUniform1f(depthLocation, ndcZ);
        glUniform4f(colourLocation, red, green, blue, 1.0F);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }

    [[nodiscard]] Pixel at(GLint x, GLint y) const
    {
        Pixel pixel {};
        glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &pixel);
        return pixel;
    }
};

/* An upload into the colour attachment of the framebuffer ends the render
 * pass that draws into it, at the copy, and the depth buffer that the pass
 * after it enables belongs to that pass.
 *
 * First: depth is off for a draw of blue, an image is uploaded, and then depth
 * is enabled, cleared to 0.25 and a draw of red at a depth of 0.75 is rejected
 * by it. A depth attachment that the earlier pass was given instead of the
 * later one paints the whole of it red.
 *
 * Second: depth is written by a draw of blue at 0.25, an image is uploaded, a
 * draw of red at 0.5 is rejected by the depth test, and then the depth is
 * invalidated. The invalidation is the later pass's: a render pass that
 * stored no depth (the invalidation applied to the earlier one) would reload
 * the cleared 1.0 and accept the red. The image is queued with the commands
 * (8x8) in one round and staged (32x32) in the other.
 *
 * Mutants: the copy of a staged upload leaves the render pass open; the copy
 * of a queued upload does not end it; the pass is ended for neither. */
void depthCase(Rig& rig)
{
    rig.useFirst();
    DepthScene scene;

    // First: the pass before the upload has no depth buffer.
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, scene.framebuffer);
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    scene.draw(0.0F, 0.0F, 0.0F, 1.0F);

    std::vector<Pixel> green(32U * 32U, Pixel {0, 255, 0, 255});
    glBindTexture(GL_TEXTURE_2D, scene.colour);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 16, 16, 32, 32, GL_RGBA, GL_UNSIGNED_BYTE, green.data());

    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_LESS);
    glClearDepth(0.25);
    glClear(GL_DEPTH_BUFFER_BIT);
    scene.draw(0.5F, 1.0F, 0.0F, 0.0F);
    glFinish();
    require(glGetError() == GL_NO_ERROR, "the first sequence raised a GL error");
    require(scene.at(20, 20) == (Pixel {0, 255, 0, 255}) &&
            scene.at(2, 2) == (Pixel {0, 0, 255, 255}),
        "an upload into the colour attachment did not end the render pass: "
        "the depth buffer of the pass after it was dropped");

    // Second: the invalidation after the upload is the later pass's.
    for (const GLsizei width : {8, 32}) {
        std::fprintf(stderr, "depth: %dx%d upload\n", width, width);
        glClearDepth(1.0);
        glClear(GL_DEPTH_BUFFER_BIT);
        glFinish();
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, scene.framebuffer);
        glEnable(GL_DEPTH_TEST);
        glDepthMask(GL_TRUE);
        glDepthFunc(GL_ALWAYS);
        scene.draw(-0.5F, 0.0F, 0.0F, 1.0F);

        std::vector<Pixel> image(static_cast<std::size_t>(width) * static_cast<std::size_t>(width),
            Pixel {0, 255, 0, 255});
        glBindTexture(GL_TEXTURE_2D, scene.colour);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 16, 16, width, width, GL_RGBA, GL_UNSIGNED_BYTE,
            image.data());

        glDepthFunc(GL_LESS);
        glDepthMask(GL_FALSE);
        scene.draw(0.0F, 1.0F, 0.0F, 0.0F);
        const GLenum attachment = GL_DEPTH_ATTACHMENT;
        glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &attachment);
        glFinish();
        require(glGetError() == GL_NO_ERROR, "the second sequence raised a GL error");
        require(scene.at(18, 18) == (Pixel {0, 255, 0, 255}),
            "the invalidation of the depth buffer after an upload reached the render "
            "pass before it");
    }
}

/* Uploads into a texture that no draw has used, one context alone or two in
 * turn, each made when the work before it is done. A context that is alone
 * with the texture writes the upload in place: nothing is staged and nothing
 * waits for the driver thread. Once a second context has touched the texture
 * the first context's count of finished batches, which is how it tells that
 * a texture is done, says nothing about what the second context queued, so
 * the upload is staged (or waits) and never written in place. */
constexpr GLsizei sampledUpload = 32;
constexpr unsigned sampledRounds = 16;

void sampledUploadCase(Rig& rig, bool shared)
{
    rig.useFirst();
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, side, side);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glFinish();

    std::vector<Pixel> image(static_cast<std::size_t>(sampledUpload) * sampledUpload);
    unsigned made = 0;
    const auto upload = [&] {
        for (std::size_t index = 0; index < image.size(); ++index) {
            image[index] = patternAt(static_cast<unsigned>(index % sampledUpload) + made,
                static_cast<unsigned>(index / sampledUpload));
        }
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 16, 16, sampledUpload, sampledUpload, GL_RGBA,
            GL_UNSIGNED_BYTE, image.data());
        glFinish();
        require(glGetError() == GL_NO_ERROR, "an upload raised a GL error");
        ++made;
    };
    for (unsigned round = 0; round < sampledRounds; ++round) {
        rig.useFirst();
        upload();
        if (shared) {
            rig.useSecond();
            upload();
        }
    }

    // The last upload is what the texture holds.
    std::vector<Pixel> back(static_cast<std::size_t>(side) * side);
    glBindTexture(GL_TEXTURE_2D, texture);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, back.data());
    for (std::size_t index = 0; index < image.size(); ++index) {
        const std::size_t x = 16 + index % sampledUpload;
        const std::size_t y = 16 + index / sampledUpload;
        require(back[y * side + x] == image[index], "the last upload is not what the texture holds");
    }
    std::fprintf(stderr, "uploads: %u made\n", made);
    rig.useFirst();
    glDeleteTextures(1, &texture);
    glFinish();
}

/* A texture that a write of the first context holds behind its compile. */
struct BusyTexture {
    GLuint texture {};
    GLenum target {};
};

/* Uploads `bytes` into a busy texture of the second context and returns what
 * the whole texture holds afterwards, read with the format and type given. */
void layoutCase(Rig& rig)
{
    rig.useFirst();
    SlowDraw draw;
    (void)warmedCompile(draw);
    glFinish();

    // A 2D image uploaded with a pixel store of image height 1, which GL
    // ignores for a 2D image but a layer stride takes from.
    GLuint plain = 0;
    glGenTextures(1, &plain);
    glBindTexture(GL_TEXTURE_2D, plain);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, side, side);
    // A layer of a 3D image that a pixel store of image height 0xFFFFFF puts
    // four gibibytes (less 256 bytes) from the first.
    GLuint volume = 0;
    glGenTextures(1, &volume);
    glBindTexture(GL_TEXTURE_3D, volume);
    glTexStorage3D(GL_TEXTURE_3D, 1, GL_RGBA8, side, side, 2);
    // Rows that are not a whole number of texels: three bytes a texel, a row of
    // 62 texels padded to 188 bytes.
    constexpr GLsizei oddSide = 62;
    GLuint odd = 0;
    glGenTextures(1, &odd);
    glBindTexture(GL_TEXTURE_2D, odd);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGB8, oddSide, oddSide);
    glFinish();

    holdBehindCompile(draw, holdingDraws);
    const std::array<std::uint8_t, 4> one {0, 0, 0, 0};
    glBindTexture(GL_TEXTURE_2D, plain);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, one.data());
    glBindTexture(GL_TEXTURE_3D, volume);
    glTexSubImage3D(GL_TEXTURE_3D, 0, 0, 0, 0, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, one.data());
    glBindTexture(GL_TEXTURE_2D, odd);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGB, GL_UNSIGNED_BYTE, one.data());
    glFlush();
    onASecondThread(rig, [&] {
        std::vector<Pixel> image(static_cast<std::size_t>(side) * static_cast<std::size_t>(side));
        for (GLsizei y = 0; y < side; ++y) {
            for (GLsizei x = 0; x < side; ++x) {
                image[static_cast<std::size_t>(y * side + x)] =
                    patternAt(static_cast<unsigned>(x), static_cast<unsigned>(y));
            }
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

        glBindTexture(GL_TEXTURE_2D, plain);
        glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, 1);
        glTexSubImage2D(
            GL_TEXTURE_2D, 0, 0, 0, side, side, GL_RGBA, GL_UNSIGNED_BYTE, image.data());
        glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, 0);

        glBindTexture(GL_TEXTURE_3D, volume);
        glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, 0xFFFFFF);
        glTexSubImage3D(GL_TEXTURE_3D, 0, 0, 0, 1, side, side, 1, GL_RGBA, GL_UNSIGNED_BYTE,
            image.data());
        glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, 0);

        std::vector<std::uint8_t> rows(
            static_cast<std::size_t>(oddSide) * static_cast<std::size_t>(oddSide) * 3U);
        for (std::size_t index = 0; index < rows.size(); ++index)
            rows[index] = static_cast<std::uint8_t>(index * 7U + 3U);
        glBindTexture(GL_TEXTURE_2D, odd);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        // The rows are packed 186 bytes apart in `rows`, so tell GL that.
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        std::vector<std::uint8_t> padded(188U * static_cast<std::size_t>(oddSide));
        for (GLsizei y = 0; y < oddSide; ++y) {
            std::memcpy(padded.data() + static_cast<std::size_t>(y) * 188U,
                rows.data() + static_cast<std::size_t>(y) * 186U, 186U);
        }
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, oddSide, oddSide, GL_RGB, GL_UNSIGNED_BYTE,
            padded.data());
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glFinish();
        require(glGetError() == GL_NO_ERROR, "an upload raised a GL error");

        std::vector<Pixel> back(image.size());
        glBindTexture(GL_TEXTURE_2D, plain);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, back.data());
        require(back == image, "a 2D image uploaded with an image height of 1 was not stored");

        std::vector<Pixel> layers(image.size() * 2U);
        glBindTexture(GL_TEXTURE_3D, volume);
        glGetTexImage(GL_TEXTURE_3D, 0, GL_RGBA, GL_UNSIGNED_BYTE, layers.data());
        require(std::equal(image.begin(), image.end(),
                    layers.begin() + static_cast<std::ptrdiff_t>(image.size())),
            "a 3D layer uploaded with an image height of 0xFFFFFF was not stored");
        require(layers[0] == (Pixel {0, 0, 0, 0}), "the first layer of the 3D image was written");

        std::vector<std::uint8_t> backRows(rows.size());
        glBindTexture(GL_TEXTURE_2D, odd);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGB, GL_UNSIGNED_BYTE, backRows.data());
        require(backRows == rows, "rows that are not a whole number of texels were not stored");
    });
    glFinish();
}

/* A row length smaller than the width of an image of one row, which GL
 * ignores as the rows that follow it are none, is not a layout that Vulkan
 * takes: a staging buffer read at a row length below the width of the image
 * overlaps itself. The upload is not staged, and the texture holds the image.
 * Mutant: the row length below the width is staged. */
void rowsCase(Rig& rig)
{
    rig.useFirst();
    constexpr GLsizei wide = 128;
    SlowDraw draw {wide};
    (void)warmedCompile(draw);
    glFinish();
    holdBehindCompile(draw, holdingDraws);
    glFlush();
    onASecondThread(rig, [&] {
        std::vector<Pixel> row(static_cast<std::size_t>(wide));
        for (GLsizei x = 0; x < wide; ++x)
            row[static_cast<std::size_t>(x)] = patternAt(static_cast<unsigned>(x), 9);
        glBindTexture(GL_TEXTURE_2D, draw.texture());
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 1);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 5, wide, 1, GL_RGBA, GL_UNSIGNED_BYTE, row.data());
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glFinish();
        require(glGetError() == GL_NO_ERROR, "the upload raised a GL error");

        std::vector<Pixel> back(static_cast<std::size_t>(wide) * static_cast<std::size_t>(wide));
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, back.data());
        require(std::equal(
                    row.begin(), row.end(), back.begin() + static_cast<std::ptrdiff_t>(5 * wide)),
            "a row uploaded with a row length below its width was not stored");
    });
    glFinish();
}

/* Uploads of a whole texture, one after the other, with the first context's
 * driver thread held: more than the cap holds, and the last one wins. */
void floodCase(Rig& rig)
{
    rig.useFirst();
    SlowDraw draw {floodSide};
    (void)warmedCompile(draw);
    glFinish();
    holdBehindCompile(draw, holdingDraws);
    glFlush();
    onASecondThread(rig, [&] {
        const std::size_t texels =
            static_cast<std::size_t>(floodSide) * static_cast<std::size_t>(floodSide);
        std::vector<Pixel> image(texels);
        glBindTexture(GL_TEXTURE_2D, draw.texture());
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        for (unsigned upload = 0; upload < floodUploads; ++upload) {
            const Pixel value{static_cast<std::uint8_t>(upload * 9U + 1U),
                static_cast<std::uint8_t>(upload), static_cast<std::uint8_t>(255U - upload), 255};
            std::fill(image.begin(), image.end(), value);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, floodSide, floodSide, GL_RGBA, GL_UNSIGNED_BYTE,
                image.data());
        }
        glFinish();
        require(glGetError() == GL_NO_ERROR, "an upload raised a GL error");
        std::vector<Pixel> back(texels);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, back.data());
        const Pixel last{static_cast<std::uint8_t>((floodUploads - 1U) * 9U + 1U),
            static_cast<std::uint8_t>(floodUploads - 1U),
            static_cast<std::uint8_t>(255U - (floodUploads - 1U)), 255};
        require(std::all_of(
                    back.begin(), back.end(), [&](const Pixel& pixel) { return pixel == last; }),
            "the texture does not hold the last upload");
    });
    glFinish();
}

int runChild(const char* mode)
{
    Rig rig;
    if (!rig.ready())
        return uml::gpu::testing::skip("no host GL contexts that share objects");
    if (std::strcmp(mode, pictureMode) == 0)
        picture(rig);
    else if (std::strcmp(mode, depthMode) == 0)
        depthCase(rig);
    else if (std::strcmp(mode, rowsMode) == 0)
        rowsCase(rig);
    else if (std::strcmp(mode, singleMode) == 0)
        sampledUploadCase(rig, false);
    else if (std::strcmp(mode, sharedMode) == 0)
        sampledUploadCase(rig, true);
    else if (std::strcmp(mode, layoutMode) == 0)
        layoutCase(rig);
    else
        floodCase(rig);
    return 0;
}

struct Staged {
    unsigned uploads {};
    unsigned largest {};
    unsigned atOnce {};
    // The uploads that were staged, and the ones that waited for the driver
    // thread, of every context together.
    unsigned allStaged {};
    unsigned waited {};
};

/* What the contexts of a run staged, the most of any of them. */
[[nodiscard]] Staged stagedBy(const std::string& log)
{
    Staged most;
    std::size_t at = 0;
    while ((at = log.find("tc: ", at)) != std::string::npos) {
        Staged one;
        if (std::sscanf(log.c_str() + at, "tc: %u staged uploads, largest %u bytes, at most %u bytes at once",
                &one.uploads, &one.largest, &one.atOnce) == 3) {
            most.uploads = std::max(most.uploads, one.uploads);
            most.allStaged += one.uploads;
            most.largest = std::max(most.largest, one.largest);
            most.atOnce = std::max(most.atOnce, one.atOnce);
        }
        at += 4;
    }
    at = 0;
    while ((at = log.find("tc: ", at)) != std::string::npos) {
        unsigned waited = 0;
        int consumed = 0;
        (void)std::sscanf(log.c_str() + at, "tc: %u uploads waited for the driver thread%n", &waited,
            &consumed);
        if (consumed != 0)
            most.waited += waited;
        at += 4;
    }
    return most;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc > 2 && std::strcmp(argv[1], childArgument) == 0) {
        uml::testing::Watchdog watchdog {argv[2], caseLimit};
        return runChild(argv[2]);
    }

    const auto run = [](const char* mode) {
        return uml::gpu::testing::runChildWithStatistics(childArgument, mode, childBudget);
    };

    const auto pictured = run(pictureMode);
    if (pictured.code == uml::gpu::testing::skippedExitCode)
        return pictured.code;
    require(pictured.code == 0, "the picture was not kept");
    const Staged picturedStaged = stagedBy(pictured.log);
    std::fprintf(stderr, "picture: %u staged, largest %u bytes\n", picturedStaged.uploads,
        picturedStaged.largest);
    require(picturedStaged.uploads >= 1,
        "no upload took the staging path, so the picture does not test it");

    const auto laid = run(layoutMode);
    require(laid.code == 0, "an upload with an unusual layout was not stored");
    const Staged laidStaged = stagedBy(laid.log);
    std::fprintf(stderr, "layout: %u staged, largest %u bytes\n", laidStaged.uploads,
        laidStaged.largest);
    require(laidStaged.uploads >= 2,
        "the 2D and the 3D image were not staged, so the layouts do not test the path");
    // The staging buffer is the rows the upload reads: 64 rows of 256 bytes.
    require(laidStaged.largest == side * side * 4U,
        "a staging buffer is not the size of the rows it holds");

    const auto deep = run(depthMode);
    require(deep.code == 0, "an upload into the framebuffer's colour attachment disturbed its depth buffer");
    const Staged deepStaged = stagedBy(deep.log);
    std::fprintf(stderr, "depth: %u staged, largest %u bytes\n", deepStaged.uploads,
        deepStaged.largest);
    require(deepStaged.uploads >= 1,
        "no upload into the framebuffer's attachment was staged, so the render pass "
        "of a staged copy is not tested");

    const auto wide = run(rowsMode);
    require(wide.code == 0, "a row uploaded with a row length below its width was not stored");
    require(stagedBy(wide.log).uploads == 0,
        "an upload whose rows overlap was staged");

    const auto alone = run(singleMode);
    require(alone.code == 0, "an upload into a texture that one context uses was not stored");
    const Staged aloneStaged = stagedBy(alone.log);
    std::fprintf(stderr, "one context: %u staged, %u waited for the driver thread\n",
        aloneStaged.allStaged, aloneStaged.waited);
    require(aloneStaged.allStaged == 0 && aloneStaged.waited == 0,
        "an upload into a texture that only one context uses, and whose work is done, was "
        "staged or waited for the driver thread instead of going straight to the driver");

    const auto shared = run(sharedMode);
    require(shared.code == 0, "an upload into a texture that two contexts use was not stored");
    const Staged sharedStaged = stagedBy(shared.log);
    constexpr unsigned sharedUploads = 2 * sampledRounds;
    std::fprintf(stderr, "two contexts: %u staged and %u waited for the driver thread of %u uploads\n",
        sharedStaged.allStaged, sharedStaged.waited, sharedUploads);
    // The first upload is the only one made before a second context has the texture.
    require(sharedStaged.allStaged + sharedStaged.waited >= sharedUploads - 1,
        "an upload into a texture that two contexts use was written in place");

    const auto flooded = run(floodMode);
    require(flooded.code == 0, "the uploads beyond the cap were lost or out of turn");
    const Staged floodedStaged = stagedBy(flooded.log);
    std::fprintf(stderr, "flood: %u staged, largest %u bytes, %u bytes at once\n",
        floodedStaged.uploads, floodedStaged.largest, floodedStaged.atOnce);
    require(floodedStaged.uploads >= 1 && floodedStaged.largest == floodSide * floodSide * 4U,
        "the uploads were not staged, so the cap is not tested");
    require(floodedStaged.atOnce <= stagingCapBytes,
        "a context held more staging buffers than the cap allows");
    require(floodedStaged.atOnce >= stagingCapBytes - floodSide * floodSide * 4U,
        "the cap was reached by fewer uploads than it holds: the case did not fill it");
    return 0;
}
