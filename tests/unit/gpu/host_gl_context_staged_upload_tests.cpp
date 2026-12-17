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
//  - the layout: a staging buffer holds the rows the upload really reads, so a
//    layer stride that is not a multiple of the row height (a pixel store of
//    image height 1 on a 2D image) or that is four gibibytes (a 3D layer that
//    a pixel store of image height 0xFFFFFF spaces) takes the bytes it should
//    and no more, and rows that are not a whole number of texels are not
//    staged at all; and
//  - the cap: a context keeps no more than 32 MiB of staging buffers waiting
//    for its driver thread, and the uploads past it take the path that waits
//    and are not lost.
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
    rig.useSecond();

    GLuint framebuffer = 0;
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, draw.texture(), 0);
    require(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE,
        "the second context's framebuffer is not complete");
    glViewport(0, 0, side, side);
    glClearColor(0.0F, 0.0F, 1.0F, 1.0F);
    glClear(GL_COLOR_BUFFER_BIT);

    constexpr GLint corner = 16;
    std::vector<Pixel> image(static_cast<std::size_t>(uploaded) * static_cast<std::size_t>(uploaded));
    for (GLsizei y = 0; y < uploaded; ++y) {
        for (GLsizei x = 0; x < uploaded; ++x) {
            image[static_cast<std::size_t>(y * uploaded + x)] =
                patternAt(static_cast<unsigned>(x), static_cast<unsigned>(y));
        }
    }
    glBindTexture(GL_TEXTURE_2D, draw.texture());
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, corner, corner, uploaded, uploaded, GL_RGBA, GL_UNSIGNED_BYTE,
        image.data());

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
                wanted = patternAt(static_cast<unsigned>(x - corner), static_cast<unsigned>(y - corner));
            }
            if (x < corner && y < corner)
                wanted = {0, 255, 0, 255};
            if (picture[static_cast<std::size_t>(y * side + x)] != wanted) {
                if (wrong++ < 4) {
                    const Pixel got = picture[static_cast<std::size_t>(y * side + x)];
                    std::fprintf(stderr, "pixel %d,%d is %u,%u,%u,%u, wanted %u,%u,%u,%u\n", x, y,
                        got.red, got.green, got.blue, got.alpha, wanted.red, wanted.green,
                        wanted.blue, wanted.alpha);
                }
            }
        }
    }
    require(wrong == 0,
        "a texture that is rendered into lost pixels of an upload or of a clear");
    glDeleteFramebuffers(1, &framebuffer);
    rig.useFirst();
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
    rig.useSecond();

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
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, side, side, GL_RGBA, GL_UNSIGNED_BYTE, image.data());
    glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, 0);

    glBindTexture(GL_TEXTURE_3D, volume);
    glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, 0xFFFFFF);
    glTexSubImage3D(GL_TEXTURE_3D, 0, 0, 0, 1, side, side, 1, GL_RGBA, GL_UNSIGNED_BYTE,
        image.data());
    glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, 0);

    std::vector<std::uint8_t> rows(static_cast<std::size_t>(oddSide) * static_cast<std::size_t>(oddSide) * 3U);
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
    require(std::equal(image.begin(), image.end(), layers.begin() + static_cast<std::ptrdiff_t>(image.size())),
        "a 3D layer uploaded with an image height of 0xFFFFFF was not stored");
    require(layers[0] == (Pixel {0, 0, 0, 0}), "the first layer of the 3D image was written");

    std::vector<std::uint8_t> backRows(rows.size());
    glBindTexture(GL_TEXTURE_2D, odd);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGB, GL_UNSIGNED_BYTE, backRows.data());
    require(backRows == rows, "rows that are not a whole number of texels were not stored");
    rig.useFirst();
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
    rig.useSecond();

    const std::size_t texels = static_cast<std::size_t>(floodSide) * static_cast<std::size_t>(floodSide);
    std::vector<Pixel> image(texels);
    glBindTexture(GL_TEXTURE_2D, draw.texture());
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    for (unsigned upload = 0; upload < floodUploads; ++upload) {
        const Pixel value {static_cast<std::uint8_t>(upload * 9U + 1U), static_cast<std::uint8_t>(upload),
            static_cast<std::uint8_t>(255U - upload), 255};
        std::fill(image.begin(), image.end(), value);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, floodSide, floodSide, GL_RGBA, GL_UNSIGNED_BYTE,
            image.data());
    }
    glFinish();
    require(glGetError() == GL_NO_ERROR, "an upload raised a GL error");
    std::vector<Pixel> back(texels);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, back.data());
    const Pixel last {static_cast<std::uint8_t>((floodUploads - 1U) * 9U + 1U),
        static_cast<std::uint8_t>(floodUploads - 1U), static_cast<std::uint8_t>(255U - (floodUploads - 1U)), 255};
    require(std::all_of(back.begin(), back.end(), [&](const Pixel& pixel) { return pixel == last; }),
        "the texture does not hold the last upload");
    rig.useFirst();
    glFinish();
}

int runChild(const char* mode)
{
    Rig rig;
    if (!rig.ready())
        return uml::gpu::testing::skip("no host GL contexts that share objects");
    if (std::strcmp(mode, pictureMode) == 0)
        picture(rig);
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
            most.largest = std::max(most.largest, one.largest);
            most.atOnce = std::max(most.atOnce, one.atOnce);
        }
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
