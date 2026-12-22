// SPDX-License-Identifier: GPL-2.0-or-later

// The host presents a scanout by sampling the Metal texture of its image, and
// Metal lets a shader read a texture only when it was created with shader-read
// usage, which the driver gives an image whose Vulkan usage has a sampled,
// transfer-source, input-attachment or storage bit. A scanout is created for
// colour attachment alone, so the Venus renderer adds the sampled usage to the
// image it exports as a Metal texture when it is a single-sample, one-layer 2D
// image in one of the six formats the scanout pass reads as float.
//
// The usage is the renderer's own and no guest command reads it back, so the
// rows check what a guest can see of it, with a real driver and with any other
// driver:
//
//  - an exported image in each of the six formats, and the images that keep
//    the guest's usage (another format, an array, a multisampled image, a
//    volume, a transient attachment, a linear image that is not exported, an
//    image with no colour attachment), are all created;
//  - the memory requirements that vkGetDeviceImageMemoryRequirements gives for
//    a create info are those of the image vkCreateImage makes from it, for each
//    of them: the renderer adds the usage to both or to neither.
//
// The test drives the real vkr renderer in-process and submits hand-encoded
// Venus command streams, in the style of venus_memory_types_tests.cpp. Each row
// runs in a child process under Guard Malloc, as venus_row_runner.hpp
// describes.

#include "require.hpp"
#include "venus_row_runner.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace {

using uml::testing::require;
using namespace uml::gpu::testing::venus;

// The object ids the guest assigns.
enum Id : std::uint64_t {
    instanceId = 1, physDevId = 2, deviceId = 3, imageId = 10,
};
constexpr std::uint32_t extent = 64;
constexpr std::uint32_t getDeviceImageMemoryRequirementsCommand = 231;

// The formats the host's scanout pass reads as float.
constexpr VkFormat scanoutFormats[] = {
    VK_FORMAT_B8G8R8A8_UNORM,
    VK_FORMAT_B8G8R8A8_SRGB,
    VK_FORMAT_R8G8B8A8_UNORM,
    VK_FORMAT_R8G8B8A8_SRGB,
    VK_FORMAT_A2B10G10R10_UNORM_PACK32,
    VK_FORMAT_A2R10G10B10_UNORM_PACK32,
};

// What an image is created from.
struct ImageSpec {
    VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    VkImageType type = VK_IMAGE_TYPE_2D;
    std::uint32_t arrayLayers = 1;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkImageTiling tiling = VK_IMAGE_TILING_OPTIMAL;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    // The handle types of a VkExternalMemoryImageCreateInfo, or none.
    VkExternalMemoryHandleTypeFlags handleTypes = 0;
};

void encodeSetup(Stream& s)
{
    encodeInstanceAndDevice(s, VK_API_VERSION_1_3, instanceId, physDevId, deviceId);
}

// A VkImageCreateInfo from its pNext pointer on: the chain, then the fields.
void encodeImageInfo(Stream& s, const ImageSpec& spec)
{
    s.u32(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    if (spec.handleTypes != 0) {
        s.ptr(true);
        s.u32(VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO);
        s.ptr(false);
        s.u32(spec.handleTypes);
    } else {
        s.ptr(false);
    }
    s.u32(0);                                   // flags
    s.u32(spec.type); s.u32(spec.format);
    s.u32(extent); s.u32(extent); s.u32(1);
    s.u32(1); s.u32(spec.arrayLayers);
    s.u32(spec.samples); s.u32(spec.tiling);
    s.u32(spec.usage);
    s.u32(VK_SHARING_MODE_EXCLUSIVE); s.u32(0); s.arraySize(0);
    s.u32(VK_IMAGE_LAYOUT_UNDEFINED);
}

void encodeCreateImage(Stream& s, const ImageSpec& spec, bool reply)
{
    s.command(createImage, reply);
    s.u64(deviceId);
    s.ptr(true);
    encodeImageInfo(s, spec);
    s.ptr(false);                               // pAllocator
    s.ptr(true); s.u64(imageId);
}

// The size, the alignment and the memory types of an image's requirements.
struct Requirements {
    std::uint64_t size = 0;
    std::uint64_t alignment = 0;
    std::uint32_t typeBits = 0;

    bool operator==(const Requirements&) const = default;
};

// vkGetImageMemoryRequirements of the image the row made: after the command
// and the pointer come the size, the alignment and the type bits.
Requirements requirementsOfImage(Session& session)
{
    Stream s;
    s.command(getImageMemoryRequirements, true);
    s.u64(deviceId); s.u64(imageId); s.ptr(true);
    const Answer answer = session.ask(s);
    require(answer.submitted && answer.command == static_cast<std::int32_t>(getImageMemoryRequirements),
        "the memory requirements of the image were not answered");
    Requirements requirements;
    std::memcpy(&requirements.size, session.replyData() + 12, 8);
    std::memcpy(&requirements.alignment, session.replyData() + 20, 8);
    std::memcpy(&requirements.typeBits, session.replyData() + 28, 4);
    return requirements;
}

// vkGetDeviceImageMemoryRequirements of a create info, whose reply holds a
// VkMemoryRequirements2 after the command, the pointer, and the structure's
// type and chain.
Requirements requirementsOfCreateInfo(Session& session, const ImageSpec& spec)
{
    Stream s;
    s.command(static_cast<Cmd>(getDeviceImageMemoryRequirementsCommand), true);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS); s.ptr(false);
    s.ptr(true);
    encodeImageInfo(s, spec);
    s.u32(0);                                   // planeAspect
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2); s.ptr(false);
    const Answer answer = session.ask(s);
    require(answer.submitted &&
            answer.command == static_cast<std::int32_t>(getDeviceImageMemoryRequirementsCommand),
        "the memory requirements of the create info were not answered");
    Requirements requirements;
    std::memcpy(&requirements.size, session.replyData() + 24, 8);
    std::memcpy(&requirements.alignment, session.replyData() + 32, 8);
    std::memcpy(&requirements.typeBits, session.replyData() + 40, 4);
    return requirements;
}

// The image is created, and the requirements of its create info are its own.
void requireServedAlike(Session& session, const ImageSpec& spec)
{
    Stream make;
    encodeCreateImage(make, spec, true);
    requireAnswered(session.ask(make), createImage, VK_SUCCESS, "the image was not created");
    const Requirements made = requirementsOfImage(session);
    require(made.size != 0 && made.typeBits != 0, "the image has no memory requirements");
    const Requirements asked = requirementsOfCreateInfo(session, spec);
    if (!(asked == made)) {
        std::fprintf(stderr, "  the image needs %llu bytes aligned to %llu, types %x;"
                             " its create info reports %llu, %llu, %x\n",
            static_cast<unsigned long long>(made.size), static_cast<unsigned long long>(made.alignment),
            made.typeBits, static_cast<unsigned long long>(asked.size),
            static_cast<unsigned long long>(asked.alignment), asked.typeBits);
    }
    require(asked == made, "the requirements of the create info are not those of the image");
}

// A row that serves each of these images in a session of its own.
Row rowOf(const char* name, std::vector<ImageSpec> specs)
{
    return {name, [specs = std::move(specs)](Session& session) {
        for (const ImageSpec& spec : specs) {
            requireServedAlike(session, spec);
            Stream destroy;
            destroy.command(destroyImage);
            destroy.u64(deviceId); destroy.u64(imageId); destroy.ptr(false);
            require(session.send(destroy), "the image was not destroyed");
        }
    }};
}

std::vector<ImageSpec> scanoutImages(VkImageUsageFlags usage, VkExternalMemoryHandleTypeFlags handleTypes,
    VkImageTiling tiling = VK_IMAGE_TILING_OPTIMAL)
{
    std::vector<ImageSpec> specs;
    for (const VkFormat format : scanoutFormats)
        specs.push_back({.format = format, .tiling = tiling, .usage = usage, .handleTypes = handleTypes});
    return specs;
}

const std::vector<Row>& rows()
{
    static const std::vector<Row> all = {
        // The images the renderer exports as a Metal texture, whose usage it
        // extends.
        rowOf("a-colour-attachment-in-each-scanout-format", scanoutImages(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 0)),
        rowOf("a-colour-attachment-that-is-also-copied-from",
            scanoutImages(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, 0)),
        rowOf("an-image-that-names-the-heap-handle-type",
            scanoutImages(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLHEAP_BIT_EXT)),
        rowOf("a-linear-image-that-names-the-heap-handle-type",
            scanoutImages(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLHEAP_BIT_EXT,
                VK_IMAGE_TILING_LINEAR)),

        // The images that keep the usage the guest gave them.
        rowOf("an-image-in-another-format", {
            {.format = VK_FORMAT_R16G16B16A16_SFLOAT},
            {.format = VK_FORMAT_R8G8B8A8_SNORM},
            {.format = VK_FORMAT_R8_UNORM},
        }),
        rowOf("an-array-a-multisampled-and-a-volume-image", {
            {.arrayLayers = 2},
            {.samples = VK_SAMPLE_COUNT_4_BIT},
            {.type = VK_IMAGE_TYPE_3D},
        }),
        rowOf("a-transient-attachment", {
            {.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT},
        }),
        rowOf("images-that-are-not-exported", {
            {.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT},
            {.tiling = VK_IMAGE_TILING_LINEAR},
        }),
    };
    return all;
}

} // namespace

int main(int argc, char** argv)
{
    const row_runner::Suite suite {rows(), encodeSetup, "scanout usage"};
    return row_runner::main(argc, argv, suite);
}
