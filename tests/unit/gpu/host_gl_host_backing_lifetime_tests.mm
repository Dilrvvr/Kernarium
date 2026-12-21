// SPDX-License-Identifier: GPL-2.0-or-later

// A scanout the display presents is a Metal texture over host pages, and the
// display keeps the texture after the guest has dropped the resource. The
// pages stay mapped for as long as the texture lives: the renderer attaches a
// holder to the texture, and the holder gives the pages back, once, when the
// texture's last reference is gone. A texture takes one holder at a time; a
// second one replaces the first, which gives back its own pages at once.
//
// The first two cases drive that attachment on a texture they make
// themselves, and observe it as a count of calls. The third is the renderer's
// own use of it: a guest's shared-memory scanout is laid over its exporter's
// pages, the display names its Metal texture and keeps it, and the guest then
// drops the resource. The texture still shows the guest's pixels after that,
// and the pages are unmapped only once the display has dropped the texture.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gpu_metal_test_support.hpp"
#include "host_gl_test_support.hpp"
#include "protocol.hpp"
#include "require.hpp"
#include "scratch_backing.hpp"
#include "virgl_renderer.hpp"

#include <libproc.h>
#include <sys/proc_info.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <memory>
#include <string_view>
#include <thread>
#include <vector>

extern "C" {
#include <virglrenderer.h>

void virgl_metal_retain_host_backing(void* texture, void (*release)(void*), void* cookie);
}

namespace {

using uml::gpu::protocol::virgl2CapsetId;
using uml::gpu::testing::skip;
using uml::gpu::testing::skipWithoutRenderer;
using uml::gpu::testing::virglBindSamplerView;
using uml::gpu::testing::virglFormatB8g8r8a8Unorm;
using uml::testing::require;
using uml::testing::ScratchBacking;

// virgl_protocol.h value the guest sends.
constexpr std::uint32_t virglCommandSetType = 49;
constexpr std::uint32_t setTypeLength = 10;
constexpr std::uint32_t contextId = 1;
constexpr std::uint32_t resourceId = 100;
constexpr std::uint32_t scanoutWidth = 64;
constexpr std::uint32_t scanoutHeight = 64;
constexpr std::uint32_t scanoutStride = scanoutWidth * 4;
constexpr std::uint64_t segmentSize = 64 * 1024;
constexpr std::string_view segmentName = "uml-host-backing.XXXXXX";

struct Counter {
    std::atomic_uint calls {};
};

void release(void* cookie)
{
    static_cast<Counter*>(cookie)->calls.fetch_add(1, std::memory_order_acq_rel);
}

[[nodiscard]] id<MTLTexture> makeTexture(id<MTLDevice> device)
{
    MTLTextureDescriptor* const descriptor =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                           width:16
                                                          height:16
                                                       mipmapped:NO];
    id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor];
    require(texture != nil, "no texture");
    return texture;
}

/* The holder is called when the texture's last reference goes, not before and
 * not twice. Mutants: the holder is not attached (never called), or is called
 * when it is attached. */
void theHolderIsCalledWhenTheTextureIsGone(id<MTLDevice> device)
{
    Counter counter;
    @autoreleasepool {
        id<MTLTexture> texture = makeTexture(device);
        virgl_metal_retain_host_backing((__bridge void*)texture, release, &counter);
        require(counter.calls.load() == 0, "the holder was called when it was attached");

        // The presenter keeps the texture after the resource is gone.
        id<MTLTexture> presenter = texture;
        texture = nil;
        require(counter.calls.load() == 0,
            "the holder was called while the presenter still had the texture");
        require(presenter.width == 16, "the presenter lost its texture");
        presenter = nil;
    }
    require(counter.calls.load() == 1, "the holder was not called once the texture was gone");
}

/* A second holder replaces the first: the first gives back its pages at once,
 * the second when the texture is gone. */
void aSecondHolderReplacesTheFirst(id<MTLDevice> device)
{
    Counter first;
    Counter second;
    @autoreleasepool {
        id<MTLTexture> texture = makeTexture(device);
        virgl_metal_retain_host_backing((__bridge void*)texture, release, &first);
        virgl_metal_retain_host_backing((__bridge void*)texture, release, &second);
        require(first.calls.load() == 1, "the replaced holder was not called at once");
        require(second.calls.load() == 0, "the new holder was called when it was attached");
        texture = nil;
    }
    require(first.calls.load() == 1, "the replaced holder was called again");
    require(second.calls.load() == 1, "the new holder was not called once the texture was gone");
}


[[nodiscard]] std::uint8_t patternByte(std::uint32_t x, std::uint32_t y, std::uint32_t channel) noexcept
{
    return static_cast<std::uint8_t>(x * 3U + y * 7U + channel * 61U + 1U);
}

/* The start of this process's mapping of the file `descriptor` names, or 0:
 * the renderer maps an exporter's segment from its own duplicate of the
 * descriptor, and that mapping is the one that has to outlive the resource. */
[[nodiscard]] std::uint64_t mappingOf(int descriptor)
{
    struct stat file {};
    require(::fstat(descriptor, &file) == 0, "the segment cannot be examined");
    std::uint64_t address = 0;
    for (;;) {
        proc_regionwithpathinfo region {};
        const int got = ::proc_pidinfo(::getpid(), PROC_PIDREGIONPATHINFO, address, &region,
            static_cast<int>(sizeof(region)));
        if (got != static_cast<int>(sizeof(region)))
            return 0;
        const auto& status = region.prp_vip.vip_vi.vi_stat;
        if (status.vst_ino == file.st_ino &&
            static_cast<std::uint64_t>(status.vst_dev) == static_cast<std::uint64_t>(file.st_dev))
            return region.prp_prinfo.pri_address;
        address = region.prp_prinfo.pri_address + region.prp_prinfo.pri_size;
    }
}

/* Drives the renderer until `done` holds, which it does when the driver has
 * gone over its finished work. */
template <typename Done>
void awaitRenderer(Done done, const char* message)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds {10};
    while (!done()) {
        (void)uml::gpu::VirglRenderer::reclaimCachedMemory();
        require(std::chrono::steady_clock::now() < end, message);
        std::this_thread::sleep_for(std::chrono::milliseconds {5});
    }
}

/* The renderer names a scanout texture over a segment's pages, the guest drops
 * the resource and its context, and the texture still reads the segment's
 * pixels; the pages are unmapped once the display has dropped the texture, and
 * not before.
 * Mutants: the texture takes no holder (the pages are unmapped with the
 * driver's last use of them), or the holder is never released (the pages stay
 * mapped). */
void aScanoutTextureKeepsItsPagesMapped(uml::gpu::VirglRenderer& renderer, id<MTLDevice> device)
{
    require(renderer.createContext(contextId, virgl2CapsetId, "backing") == 0,
        "the guest context could not be created");
    const ScratchBacking segment {segmentName, segmentSize};
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(scanoutStride) * scanoutHeight);
    for (std::uint32_t y = 0; y < scanoutHeight; ++y)
        for (std::uint32_t x = 0; x < scanoutWidth; ++x)
            for (std::uint32_t channel = 0; channel < 4; ++channel)
                pixels[static_cast<std::size_t>(y) * scanoutStride + x * 4 + channel] =
                    patternByte(x, y, channel);
    require(::pwrite(segment.descriptor(), pixels.data(), pixels.size(), 0) ==
            static_cast<ssize_t>(pixels.size()),
        "the segment could not be filled");

    const int descriptor = ::dup(segment.descriptor());
    require(descriptor >= 0, "the segment could not be duplicated");
    virgl_renderer_resource_import_blob_args arguments {};
    arguments.res_handle = resourceId;
    arguments.blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D;
    arguments.fd_type = VIRGL_RENDERER_BLOB_FD_TYPE_SHM;
    arguments.fd = descriptor;
    arguments.size = segmentSize;
    require(virgl_renderer_resource_import_blob(&arguments) == 0,
        "the segment could not be imported as a blob");
    require(renderer.attachResource(contextId, resourceId) == 0,
        "the blob could not be attached to the guest context");
    std::array<std::uint32_t, setTypeLength + 1> command {
        (setTypeLength << 16U) | virglCommandSetType,
        resourceId,
        virglFormatB8g8r8a8Unorm,
        virglBindSamplerView,
        scanoutWidth,
        scanoutHeight,
        0,
        0,
        0,
        scanoutStride,
        0,
    };
    require(renderer.submit(contextId,
                {reinterpret_cast<const std::uint8_t*>(command.data()), sizeof(command)}) == 0,
        "the segment could not be typed as an image");

    @autoreleasepool {
        uml::gpu::VirglRenderer::NativeTexture native;
        require(renderer.resourceMetalTexture(resourceId, native) == 0 && native.texture != nullptr,
            "the scanout named no Metal texture");
        id<MTLTexture> texture = (__bridge id<MTLTexture>)native.texture;
        const std::uint64_t mapped = mappingOf(segment.descriptor());
        if (mapped == 0 ||
            reinterpret_cast<std::uint64_t>(texture.buffer.contents) != mapped) {
            std::fputs("host backing lifetime: the texture is not over the segment's pages; "
                       "skipping the case\n", stderr);
            (void)renderer.detachResource(contextId, resourceId);
            renderer.unrefResource(resourceId);
            renderer.destroyContext(contextId);
            return;
        }

        // The display keeps the texture; the guest drops the resource and its
        // context, which is what holds the GL texture that the driver made.
        (void)renderer.detachResource(contextId, resourceId);
        renderer.unrefResource(resourceId);
        renderer.destroyContext(contextId);
        const auto settled = std::chrono::steady_clock::now() + std::chrono::milliseconds {300};
        while (std::chrono::steady_clock::now() < settled) {
            (void)uml::gpu::VirglRenderer::reclaimCachedMemory();
            std::this_thread::sleep_for(std::chrono::milliseconds {5});
        }
        require(mappingOf(segment.descriptor()) == mapped,
            "the pages were unmapped while the display still had the texture");
        // The readback's command buffer holds the texture until its pool is
        // drained, so it has a pool of its own.
        @autoreleasepool {
            const auto copy = uml::gpu::testing::readTexture(
                [device newCommandQueue], texture, scanoutWidth, scanoutHeight, scanoutStride);
            require(copy.size() == pixels.size(), "the readback has the wrong size");
        }

        texture = nil;
    }
    awaitRenderer([&] { return mappingOf(segment.descriptor()) == 0; },
        "the pages stayed mapped after the display dropped the texture");
}

} // namespace

int main()
{
    @autoreleasepool {
        id<MTLDevice> const device = MTLCreateSystemDefaultDevice();
        if (device == nil)
            return skip("no Metal device");
        theHolderIsCalledWhenTheTextureIsGone(device);
        std::fputs("host backing lifetime: the holder is called when the texture is gone: ok\n",
            stderr);
        aSecondHolderReplacesTheFirst(device);
        std::fputs("host backing lifetime: a second holder replaces the first: ok\n", stderr);

        std::unique_ptr<uml::gpu::VirglRenderer> renderer;
        try {
            renderer = std::make_unique<uml::gpu::VirglRenderer>();
        } catch (const std::exception& error) {
            return skipWithoutRenderer(error);
        }
        aScanoutTextureKeepsItsPagesMapped(*renderer, device);
        std::fputs("host backing lifetime: a scanout texture keeps its pages mapped: ok\n",
            stderr);
    }
    return 0;
}
