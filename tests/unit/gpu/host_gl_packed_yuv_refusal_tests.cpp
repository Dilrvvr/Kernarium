// SPDX-License-Identifier: GPL-2.0-or-later

// A packed YUV picture that keeps its pixels only in its planes gets the R8
// storage of a plain image back when it is exported through a shared segment.
// The host driver can refuse room for that storage, by raising
// GL_OUT_OF_MEMORY.
//
// The contract under test: a refused storage fails the export and leaves the
// picture as it was. The picture exports once the host driver has room again,
// and the segment holds the pixels of its planes; and the texture that stood
// in for the storage is released with the picture, not left behind.
//
// The refusal is injected into the GL call that makes the storage, because a
// real budget refuses it only when the host is short of memory.

#include "host_gl_stream_support.hpp"
#include "host_gl_test_support.hpp"
#include "require.hpp"

#include <virgl_hw.h>

#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <memory>
#include <vector>

namespace {

using namespace uml::gpu::testing::stream;
using uml::gpu::testing::skipWithoutRenderer;
using uml::testing::require;

constexpr std::uint32_t imageId = 3;

// A biplanar 4:2:0 picture of 10 by 6 in luma rows of 16 bytes, which a plain
// image of 16 by 9 texels stores, with three chroma rows after the luma.
constexpr std::uint32_t width = 10;
constexpr std::uint32_t height = 6;
constexpr std::uint32_t stride = 16;
constexpr std::uint32_t rows = 9;
constexpr std::uint32_t pairBytes = 10;
constexpr std::uint32_t flags = VIRGL_RESOURCE_FLAG_YUV_BIPLANAR |
    (width << VIRGL_RESOURCE_YUV_WIDTH_SHIFT);

// Whether the byte is one a biplanar picture keeps no texel for.
[[nodiscard]] bool padding(std::uint32_t x, std::uint32_t y)
{
    return y < height ? x >= width : x >= pairBytes;
}

struct Refusal {
    bool armed = false;
    unsigned injected = 0;
    GLenum pending = 0;
};

Refusal refusal;

PFNGLTEXSTORAGE2DPROC realStorage2d;
PFNGLGETERRORPROC realError;

GLenum APIENTRY hookError()
{
    if (refusal.pending != 0) {
        const GLenum error = refusal.pending;
        refusal.pending = 0;
        return error;
    }
    return realError();
}

// The storage of the whole image is the one R8 texture of the size of the
// image's rows; the planes are smaller.
void APIENTRY hookStorage2d(
    GLenum target, GLsizei levels, GLenum format, GLsizei w, GLsizei h)
{
    if (refusal.armed && format == GL_R8 && w == static_cast<GLsizei>(stride) &&
        h == static_cast<GLsizei>(rows)) {
        refusal.armed = false;
        ++refusal.injected;
        refusal.pending = GL_OUT_OF_MEMORY;
        return;
    }
    realStorage2d(target, levels, format, w, h);
}

// Every byte of the image different from its neighbours.
void fill(std::vector<std::uint8_t>& image)
{
    for (std::size_t index = 0; index < image.size(); ++index)
        image[index] = static_cast<std::uint8_t>(index * 37U + 11U);
}

[[nodiscard]] std::unique_ptr<Image> makeImage(VirglRenderer& renderer)
{
    auto image = std::make_unique<Image>(renderer, imageId, pipeTexture2d,
        virglFormatR8Unorm, virglBindSamplerView, stride, rows, flags,
        static_cast<std::size_t>(stride) * rows);
    fill(image->bytes());
    image->write(stride, 0, rows);
    return image;
}

// The export of the picture, refused or not, and the descriptor it made.
[[nodiscard]] int exportImage(VirglRenderer& renderer, int& descriptor)
{
    std::uint32_t type = 0;
    descriptor = -1;
    return renderer.exportResourceBlob(imageId, type, descriptor);
}

// The segment holds the pixels of the planes, and zero where the picture keeps
// no texel.
void requireSegment(int descriptor, const std::vector<std::uint8_t>& image)
{
    struct stat info {};
    require(::fstat(descriptor, &info) == 0, "the segment has no size");
    const auto segmentSize = static_cast<std::size_t>(info.st_size);
    void* mapping = ::mmap(
        nullptr, segmentSize, PROT_READ, MAP_SHARED, descriptor, 0);
    ::close(descriptor);
    require(mapping != MAP_FAILED, "the segment could not be mapped");
    const std::uint32_t segmentStride = alignUp(stride, 16U);
    require(segmentSize >= static_cast<std::size_t>(segmentStride) * rows,
        "the segment is shorter than the picture");
    const auto* bytes = static_cast<const std::uint8_t*>(mapping);
    std::uint32_t bad = 0;
    for (std::uint32_t y = 0; y < rows; ++y) {
        for (std::uint32_t x = 0; x < stride; ++x) {
            const std::uint8_t expected = padding(x, y)
                ? 0
                : image[static_cast<std::size_t>(y) * stride + x];
            const std::uint8_t got =
                bytes[static_cast<std::size_t>(y) * segmentStride + x];
            if (got != expected && bad++ < 4)
                std::fprintf(stderr, "export byte (%u,%u): got %u wanted %u\n",
                    x, y, got, expected);
        }
    }
    ::munmap(mapping, segmentSize);
    require(bad == 0, "the segment of the picture did not hold its pixels");
}

// An export that needs the storage and is refused it fails, and the picture
// exports once there is room.
void checkExportAfterRefusal(VirglRenderer& renderer)
{
    const auto image = makeImage(renderer);
    refusal = Refusal {};
    refusal.armed = true;
    int descriptor = -1;
    const int refused = exportImage(renderer, descriptor);
    if (descriptor >= 0)
        ::close(descriptor);
    require(refusal.injected == 1,
        "the export never asked for the storage of the image");
    require(refused != 0,
        "an export was served though the storage it needs was refused");

    refusal.armed = false;
    while (realError() != GL_NO_ERROR) {
    }
    require(exportImage(renderer, descriptor) == 0 && descriptor >= 0,
        "the picture could not be exported after its storage was refused");
    requireSegment(descriptor, image->bytes());
}

// The texture that stood in for the storage is released with the picture.
void checkTextureReleased(VirglRenderer& renderer)
{
    GLuint texture = 0;
    {
        const auto image = makeImage(renderer);
        refusal = Refusal {};
        refusal.armed = true;
        int descriptor = -1;
        const int refused = exportImage(renderer, descriptor);
        if (descriptor >= 0)
            ::close(descriptor);
        require(refusal.injected == 1,
            "the export never asked for the storage of the image");
        require(refused != 0,
            "an export was served though the storage it needs was refused");

        virgl_renderer_resource_info info {};
        require(virgl_renderer_resource_get_info(
                    static_cast<int>(imageId), &info) == 0,
            "the picture has no host object after its storage was refused");
        texture = info.tex_id;
        require(texture != 0 && glIsTexture(texture) == GL_TRUE,
            "the picture has no texture after its storage was refused");
    }
    while (realError() != GL_NO_ERROR) {
    }
    require(glIsTexture(texture) == GL_FALSE,
        "the texture of a picture whose storage was refused outlived it");
}

} // namespace

int main()
{
    std::unique_ptr<VirglRenderer> renderer;
    try {
        renderer = std::make_unique<VirglRenderer>();
    } catch (const std::exception& error) {
        return skipWithoutRenderer(error);
    }
    require(renderer->createContext(contextId, virgl2CapsetId, "yuv refusal") == 0,
        "the guest context could not be created");

    // A host that does not export an image through a segment has nothing to
    // refuse: ask once with no injection before the hooks are in.
    {
        const auto image = makeImage(*renderer);
        int descriptor = -1;
        if (exportImage(*renderer, descriptor) != 0 || descriptor < 0) {
            std::fputs("this host does not export an image through a segment; "
                       "skipping\n", stderr);
            return 0;
        }
        ::close(descriptor);
    }

    // The GL entry points resolve on their first call: make it, so that the
    // pointer the renderer calls through is the one replaced below.
    glTexStorage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1);
    while (glGetError() != GL_NO_ERROR) {
    }
    realStorage2d = epoxy_glTexStorage2D;
    realError = epoxy_glGetError;
    epoxy_glTexStorage2D = hookStorage2d;
    epoxy_glGetError = hookError;

    checkExportAfterRefusal(*renderer);
    checkTextureReleased(*renderer);

    epoxy_glTexStorage2D = realStorage2d;
    epoxy_glGetError = realError;

    std::fputs("Packed YUV refusal: ok\n", stderr);
    return 0;
}
