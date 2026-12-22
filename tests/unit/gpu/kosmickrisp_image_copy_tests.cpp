// SPDX-License-Identifier: GPL-2.0-or-later

// A copy between two images is held to the images it names. That takes in the
// copies between a 1D image and a 2D or 3D one, which maintenance5 allows, and
// the blocks of ASTC, which are also 5, 6, 10 and 12 texels wide or high: a
// legal copy leaves the destination's blocks as the source's were and every
// other block as it was, and a copy that reaches outside is refused by
// vkEndCommandBuffer.

#include "vulkan_draw_test.hpp"

#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace {

using uml::gpu::test::check;
using uml::gpu::test::instance_function;
using uml::gpu::test::memory_type;
using uml::gpu::test::structure;
using uml::testing::require;

struct Format {
    VkFormat format;
    // The block: its texels and bytes.
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t bytes;
    const char* name;
};

constexpr Format kR32{VK_FORMAT_R32_UINT, 1, 1, 4, "r32"};
constexpr Format kRgba8{VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 4, "rgba8"};
constexpr Format kRgba16{VK_FORMAT_R16G16B16A16_UINT, 1, 1, 8, "rgba16"};
constexpr Format kRgba32{VK_FORMAT_R32G32B32A32_UINT, 1, 1, 16, "rgba32"};
constexpr Format kBc1{VK_FORMAT_BC1_RGBA_UNORM_BLOCK, 4, 4, 8, "bc1"};
constexpr Format kBc3{VK_FORMAT_BC3_UNORM_BLOCK, 4, 4, 16, "bc3"};
constexpr Format kEtc2{VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK, 4, 4, 16, "etc2"};

struct Astc {
    Format unorm;
    Format srgb;
};

#define ASTC(w, h) \
    Astc { \
        {VK_FORMAT_ASTC_##w##x##h##_UNORM_BLOCK, w, h, 16, "astc" #w "x" #h}, \
            {VK_FORMAT_ASTC_##w##x##h##_SRGB_BLOCK, w, h, 16, "astc" #w "x" #h "srgb"} \
    }
constexpr Astc kAstc[] = {ASTC(4, 4), ASTC(5, 4), ASTC(5, 5), ASTC(6, 5), ASTC(6, 6), ASTC(8, 5),
    ASTC(8, 6), ASTC(8, 8), ASTC(10, 5), ASTC(10, 6), ASTC(10, 8), ASTC(10, 10), ASTC(12, 10),
    ASTC(12, 12)};
#undef ASTC

constexpr std::uint32_t minify(std::uint32_t value, std::uint32_t level) {
    return std::max(1u, value >> level);
}

constexpr std::uint32_t blocks(std::uint32_t texels, std::uint32_t block) {
    return (texels + block - 1) / block;
}

struct Shape {
    VkImageType type;
    Format format;
    VkExtent3D extent;
    std::uint32_t levels = 1;
    std::uint32_t layers = 1;

    [[nodiscard]] VkExtent3D texels(std::uint32_t level) const {
        return {
            minify(extent.width, level), minify(extent.height, level), minify(extent.depth, level)};
    }

    // The blocks across, down and into one level of one layer.
    [[nodiscard]] VkExtent3D grid(std::uint32_t level) const {
        const VkExtent3D size = texels(level);
        return {blocks(size.width, format.width), blocks(size.height, format.height), size.depth};
    }

    [[nodiscard]] std::size_t levelBytes(std::uint32_t level) const {
        const VkExtent3D size = grid(level);
        return std::size_t{size.width} * size.height * size.depth * format.bytes;
    }
};

// One side of a region, in texels of its own image.
struct Side {
    std::uint32_t level = 0;
    std::uint32_t layer = 0;
    VkOffset3D offset{};
};

// A region. `extent` is in texels of the source and `layers` is the count of
// each side, or `dstLayers` of the destination where the two differ; between a
// 3D image and another, the other side takes extent.depth layers and the 3D
// one its one.
struct Region {
    Side src;
    Side dst;
    VkExtent3D extent{1, 1, 1};
    std::uint32_t layers = 1;
    std::uint32_t dstLayers = 0;
};

VkImageCopy2 copyRegion(const Shape& src, const Shape& dst, const Region& region) {
    const bool mixed = (src.type == VK_IMAGE_TYPE_3D) != (dst.type == VK_IMAGE_TYPE_3D);
    const auto layerCount = [&](const Shape& shape, std::uint32_t layers) {
        if (!mixed)
            return layers;
        return shape.type == VK_IMAGE_TYPE_3D ? 1u : region.extent.depth;
    };
    auto result = structure<VkImageCopy2>(VK_STRUCTURE_TYPE_IMAGE_COPY_2);
    result.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, region.src.level, region.src.layer,
        layerCount(src, region.layers)};
    result.srcOffset = region.src.offset;
    result.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, region.dst.level, region.dst.layer,
        layerCount(dst, region.dstLayers != 0 ? region.dstLayers : region.layers)};
    result.dstOffset = region.dst.offset;
    result.extent = region.extent;
    return result;
}

// The bytes of every level and layer of an image, one vector each, level by
// level.
using Contents = std::vector<std::vector<std::uint8_t>>;

Contents pattern(const Shape& shape, std::uint32_t seed) {
    Contents result;
    for (std::uint32_t level = 0; level < shape.levels; ++level) {
        for (std::uint32_t layer = 0; layer < shape.layers; ++layer) {
            std::vector<std::uint8_t> bytes(shape.levelBytes(level));
            for (auto& byte : bytes) {
                seed = seed * 1103515245u + 12345u;
                byte = static_cast<std::uint8_t>(seed >> 16);
            }
            result.push_back(std::move(bytes));
        }
    }
    return result;
}

// What the copy leaves in the destination: block by block, a row of blocks of
// the source after another.
void applyCopy(
    const Shape& src, const Contents& from, const Shape& dst, Contents& to, const Region& region) {
    const bool src3d = src.type == VK_IMAGE_TYPE_3D;
    const bool dst3d = dst.type == VK_IMAGE_TYPE_3D;
    const std::uint32_t slices = src3d || dst3d ? region.extent.depth : region.layers;
    const std::uint32_t across = blocks(region.extent.width, src.format.width);
    const std::uint32_t down = blocks(region.extent.height, src.format.height);
    const std::uint32_t bytes = src.format.bytes;

    const auto row = [&](const Shape& shape, const Side& side, std::uint32_t slice, std::uint32_t y,
                         std::size_t& index) {
        const bool deep = shape.type == VK_IMAGE_TYPE_3D;
        const VkExtent3D grid = shape.grid(side.level);
        const std::uint32_t layer = deep ? 0 : side.layer + slice;
        const std::uint32_t z = deep ? static_cast<std::uint32_t>(side.offset.z) + slice : 0;
        index = std::size_t{side.level} * shape.layers + layer;
        const std::size_t x = static_cast<std::uint32_t>(side.offset.x) / shape.format.width;
        const std::size_t top = static_cast<std::uint32_t>(side.offset.y) / shape.format.height + y;
        return ((z * std::size_t{grid.height} + top) * grid.width + x) * bytes;
    };

    for (std::uint32_t slice = 0; slice < slices; ++slice) {
        for (std::uint32_t y = 0; y < down; ++y) {
            std::size_t source = 0;
            std::size_t target = 0;
            const std::size_t sourceAt = row(src, region.src, slice, y, source);
            const std::size_t targetAt = row(dst, region.dst, slice, y, target);
            std::memcpy(to.at(target).data() + targetAt, from.at(source).data() + sourceAt,
                std::size_t{across} * bytes);
        }
    }
}

class Device {
public:
    Device() {
        auto app = structure<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
        app.apiVersion = VK_API_VERSION_1_4;
        auto info = structure<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
        info.pApplicationInfo = &app;
        check(instance_function<PFN_vkCreateInstance>(nullptr, "vkCreateInstance")(
                  &info, nullptr, &instance_),
            "create instance");
        std::uint32_t count = 1;
        check(instance_function<PFN_vkEnumeratePhysicalDevices>(
                  instance_, "vkEnumeratePhysicalDevices")(instance_, &count, &physical_),
            "physical device");
        instance_function<PFN_vkGetPhysicalDeviceMemoryProperties>(
            instance_, "vkGetPhysicalDeviceMemoryProperties")(physical_, &memory_);
        float priority = 1;
        auto queueInfo =
            structure<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        auto maintenance5 = structure<VkPhysicalDeviceMaintenance5Features>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES);
        maintenance5.maintenance5 = VK_TRUE;
        auto features =
            structure<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
        features.pNext = &maintenance5;
        features.features.textureCompressionASTC_LDR = VK_TRUE;
        features.features.textureCompressionBC = VK_TRUE;
        features.features.textureCompressionETC2 = VK_TRUE;
        auto deviceInfo = structure<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
        deviceInfo.pNext = &features;
        deviceInfo.queueCreateInfoCount = 1;
        deviceInfo.pQueueCreateInfos = &queueInfo;
        check(instance_function<PFN_vkCreateDevice>(instance_, "vkCreateDevice")(
                  physical_, &deviceInfo, nullptr, &device_),
            "create device");
        getDevice_ = instance_function<PFN_vkGetDeviceProcAddr>(instance_, "vkGetDeviceProcAddr");
        function<PFN_vkGetDeviceQueue>("vkGetDeviceQueue")(device_, 0, 0, &queue_);
        auto poolInfo =
            structure<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        check(function<PFN_vkCreateCommandPool>("vkCreateCommandPool")(
                  device_, &poolInfo, nullptr, &pool_),
            "create command pool");
        auto allocate =
            structure<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        allocate.commandPool = pool_;
        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate.commandBufferCount = 1;
        check(function<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers")(
                  device_, &allocate, &command_),
            "allocate command buffer");
        makeBuffer();
    }

    ~Device() {
        function<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle")(device_);
        function<PFN_vkDestroyBuffer>("vkDestroyBuffer")(device_, buffer_, nullptr);
        function<PFN_vkFreeMemory>("vkFreeMemory")(device_, bufferMemory_, nullptr);
        function<PFN_vkDestroyCommandPool>("vkDestroyCommandPool")(device_, pool_, nullptr);
        function<PFN_vkDestroyDevice>("vkDestroyDevice")(device_, nullptr);
        instance_function<PFN_vkDestroyInstance>(instance_, "vkDestroyInstance")(
            instance_, nullptr);
    }

    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    // Runs the copy between two new images and compares every block of the
    // destination with what the copy has to leave there.
    void copies(const Shape& src, const Shape& dst, const Region& region, const std::string& what) {
        const Image source = makeImage(src);
        const Image target = makeImage(dst);
        const Contents from = pattern(src, 1 + ++cases_);
        Contents to = pattern(dst, 7919 * cases_);

        std::size_t at = 0;
        const std::vector<VkBufferImageCopy> upload = stage(src, from, at);
        const std::vector<VkBufferImageCopy> clear = stage(dst, to, at);
        const std::vector<VkBufferImageCopy> download = layout(dst, at);

        const VkImageCopy2 copy = copyRegion(src, dst, region);
        const VkResult ended = record([&](VkCommandBuffer cmd) {
            transition(cmd, source.image);
            transition(cmd, target.image);
            copyBufferToImage(cmd, source.image, upload);
            copyBufferToImage(cmd, target.image, clear);
            barrier(cmd);
            copyImage(cmd, source.image, target.image, copy);
            barrier(cmd);
            function<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(cmd, target.image,
                VK_IMAGE_LAYOUT_GENERAL, buffer_, static_cast<std::uint32_t>(download.size()),
                download.data());
            barrier(cmd);
        });
        require(ended == VK_SUCCESS,
            what + ": a legal copy was refused (" + std::to_string(ended) + ")");
        submit();

        applyCopy(src, from, dst, to, region);
        for (std::size_t index = 0; index < to.size(); ++index) {
            require(std::memcmp(mapped_ + download[index].bufferOffset, to[index].data(),
                        to[index].size()) == 0,
                what + ": level and layer " + std::to_string(index) +
                    " of the destination is not what the copy leaves");
        }
        destroy(source);
        destroy(target);
    }

    // Uploads an image from rows of `rowTexels` texels and reads it back into
    // such rows: every row arrives, and nothing between the rows is written.
    // `imageRows`, when given, is the rows of texels from one slice to the next.
    void rows(const Shape& shape, std::uint32_t rowTexels, const std::string& what,
        std::uint32_t imageRows = 0) {
        const Image image = makeImage(shape);
        const VkExtent3D grid = shape.grid(0);
        const std::size_t row = std::size_t{grid.width} * shape.format.bytes;
        const std::size_t stride = std::size_t{rowTexels / shape.format.width} * shape.format.bytes;
        const std::size_t slice =
            stride * (imageRows != 0 ? imageRows / shape.format.height : grid.height);
        // The layers of an image, or the slices of a 3D one.
        const std::size_t slices = std::size_t{grid.depth} * shape.layers;
        const std::size_t count = grid.height * slices;
        const std::size_t span = slice * (slices - 1) + stride * (grid.height - 1) + row;
        const auto line = [&](std::size_t index) {
            return slice * (index / grid.height) + stride * (index % grid.height);
        };

        std::size_t at = 0;
        VkBufferImageCopy region{};
        region.bufferRowLength = rowTexels;
        region.bufferImageHeight = imageRows;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, shape.layers};
        region.imageExtent = shape.texels(0);
        const auto place = [&] {
            at = (at + 15) / 16 * 16;
            const std::size_t result = at;
            at += span;
            require(at <= kBufferBytes, what + ": the buffer is too small for the rows");
            return result;
        };
        const std::size_t from = place();
        const std::size_t strided = place();
        std::size_t tight = (at + 15) / 16 * 16;
        require(tight + row * count <= kBufferBytes, what + ": the buffer is too small");

        const std::uint32_t seed = 31 * ++cases_;
        std::memset(mapped_, 0xcd, kBufferBytes);
        for (std::size_t index = 0; index < count; ++index) {
            for (std::size_t byte = 0; byte < row; ++byte)
                mapped_[from + line(index) + byte] =
                    static_cast<std::uint8_t>(seed + 7 * index + byte);
        }

        const VkResult ended = record([&](VkCommandBuffer cmd) {
            transition(cmd, image.image);
            VkBufferImageCopy copy = region;
            copy.bufferOffset = from;
            copyBufferToImage(cmd, image.image, {copy});
            barrier(cmd);
            copy.bufferOffset = strided;
            copyImageToBuffer(cmd, image.image, copy);
            copy.bufferOffset = tight;
            copy.bufferRowLength = 0;
            copy.bufferImageHeight = 0;
            copyImageToBuffer(cmd, image.image, copy);
            barrier(cmd);
        });
        require(ended == VK_SUCCESS,
            what + ": a legal copy was refused (" + std::to_string(ended) + ")");
        submit();

        std::vector<std::uint8_t> expected(span, 0xcd);
        for (std::size_t index = 0; index < count; ++index) {
            const std::uint8_t* source = mapped_ + from + line(index);
            require(std::memcmp(mapped_ + tight + index * row, source, row) == 0,
                what + ": row " + std::to_string(index) + " did not arrive in the image");
            std::memcpy(expected.data() + line(index), source, row);
        }
        require(std::memcmp(mapped_ + strided, expected.data(), span) == 0,
            what + ": the rows did not arrive in the buffer, or it was written between them");
        destroy(image);
    }

    // Copies a region from the buffer into an image and back, whose extent
    // ends inside blocks of a compressed format short of the edge: the blocks
    // it reaches are taken whole and every other block stays.
    void copiesInsideBlocks(
        const Shape& shape, VkOffset3D offset, VkExtent3D extent, const std::string& what) {
        const Image image = makeImage(shape);
        const Format& format = shape.format;
        const std::uint32_t across = blocks(extent.width, format.width);
        const std::uint32_t down = blocks(extent.height, format.height);
        const std::size_t row = std::size_t{across} * format.bytes;
        const std::uint32_t seed = 31 * ++cases_;
        const Contents first = pattern(shape, seed);
        Contents expected = first;

        std::size_t at = 0;
        const std::vector<VkBufferImageCopy> whole = stage(shape, first, at);
        const std::size_t from = (at + 15) / 16 * 16;
        const std::size_t back = (from + row * down + 15) / 16 * 16;
        const std::size_t after = (back + row * down + 15) / 16 * 16;
        require(after + shape.levelBytes(0) <= kBufferBytes, what + ": the buffer is too small");
        for (std::size_t byte = 0; byte < row * down; ++byte)
            mapped_[from + byte] = static_cast<std::uint8_t>(seed + 7 * byte + 1);

        VkBufferImageCopy region{};
        region.bufferOffset = from;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageOffset = offset;
        region.imageExtent = extent;
        const VkResult ended = record([&](VkCommandBuffer cmd) {
            transition(cmd, image.image);
            copyBufferToImage(cmd, image.image, whole);
            barrier(cmd);
            copyBufferToImage(cmd, image.image, {region});
            barrier(cmd);
            VkBufferImageCopy copy = region;
            copy.bufferOffset = back;
            copyImageToBuffer(cmd, image.image, copy);
            copy = whole.at(0);
            copy.bufferOffset = after;
            copyImageToBuffer(cmd, image.image, copy);
            barrier(cmd);
        });
        require(
            ended == VK_SUCCESS, what + ": the copy was refused (" + std::to_string(ended) + ")");
        submit();

        for (std::uint32_t y = 0; y < down; ++y) {
            const std::size_t block =
                std::size_t{static_cast<std::uint32_t>(offset.y) / format.height + y} *
                    shape.grid(0).width +
                static_cast<std::uint32_t>(offset.x) / format.width;
            std::memcpy(
                expected.at(0).data() + block * format.bytes, mapped_ + from + y * row, row);
        }
        require(std::memcmp(mapped_ + back, mapped_ + from, row * down) == 0,
            what + ": the blocks did not come back");
        require(std::memcmp(mapped_ + after, expected.at(0).data(), expected.at(0).size()) == 0,
            what + ": the image does not hold the blocks of the copy alone");
        destroy(image);
    }

    // Blits the box with the corners `from` to the whole of another image of
    // the shape, with the nearest filter. A direction the box is flat in lies
    // at an edge of the level, whose texels every texel written then holds; in
    // the others the box is the whole of the level.
    void blitsFlat(
        const Shape& shape, const std::array<VkOffset3D, 2>& from, const std::string& what) {
        const Image source = makeImage(shape);
        const Image target = makeImage(shape);
        const VkExtent3D size = shape.texels(0);
        std::size_t at = 0;
        const VkBufferImageCopy upload = layout(shape, at).front();
        const VkBufferImageCopy download = layout(shape, at).front();
        const auto texel = [&](const VkBufferImageCopy& region, std::uint32_t x, std::uint32_t y,
                               std::uint32_t z) {
            return mapped_ + region.bufferOffset +
                4 * (x + size.width * (y + std::size_t{size.height} * z));
        };
        ++cases_;
        std::memset(mapped_, 0xcd, at);
        for (std::uint32_t z = 0; z < size.depth; ++z) {
            for (std::uint32_t y = 0; y < size.height; ++y) {
                for (std::uint32_t x = 0; x < size.width; ++x) {
                    const std::array<std::uint8_t, 4> value{static_cast<std::uint8_t>(x),
                        static_cast<std::uint8_t>(y), static_cast<std::uint8_t>(z), 0xff};
                    std::memcpy(texel(upload, x, y, z), value.data(), value.size());
                }
            }
        }

        const VkImageBlit region = blitRegion(shape, from, whole(shape));
        const VkResult ended = record([&](VkCommandBuffer cmd) {
            transition(cmd, source.image);
            transition(cmd, target.image);
            copyBufferToImage(cmd, source.image, {upload});
            barrier(cmd);
            blitImage(cmd, source.image, target.image, region);
            barrier(cmd);
            copyImageToBuffer(cmd, target.image, download);
            barrier(cmd);
        });
        require(ended == VK_SUCCESS,
            what + ": a legal blit was refused (" + std::to_string(ended) + ")");
        submit();

        const auto read = [](std::int32_t a, std::int32_t b, std::uint32_t at,
                              std::uint32_t extent) {
            if (a != b)
                return at;
            return a == 0 ? 0u : extent - 1;
        };
        for (std::uint32_t z = 0; z < size.depth; ++z) {
            for (std::uint32_t y = 0; y < size.height; ++y) {
                for (std::uint32_t x = 0; x < size.width; ++x) {
                    const std::uint8_t* want =
                        texel(upload, read(from[0].x, from[1].x, x, size.width),
                            read(from[0].y, from[1].y, y, size.height),
                            read(from[0].z, from[1].z, z, size.depth));
                    require(std::memcmp(texel(download, x, y, z), want, 4) == 0,
                        what + ": texel " + std::to_string(x) + "," + std::to_string(y) + "," +
                            std::to_string(z) + " does not hold what the flat box names");
                }
            }
        }
        destroy(source);
        destroy(target);
    }

    // A resolve region of no width or height is taken and writes nothing; the
    // whole region after it writes what the samples hold.
    void resolvesNothing(const Shape& shape) {
        const Image source = makeImage(shape, VK_SAMPLE_COUNT_4_BIT);
        const Image target = makeImage(shape);
        const VkExtent3D size = shape.texels(0);
        const auto width = static_cast<std::int32_t>(size.width);
        const auto height = static_cast<std::int32_t>(size.height);
        std::size_t at = 0;
        const VkBufferImageCopy upload = layout(shape, at).front();
        const VkBufferImageCopy download = layout(shape, at).front();
        const std::size_t bytes = shape.levelBytes(0);
        ++cases_;
        std::memset(mapped_ + upload.bufferOffset, 0x11, bytes);
        std::memset(mapped_ + download.bufferOffset, 0xcd, bytes);

        const VkImageSubresourceLayers layers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        const std::array<VkImageResolve, 3> empty{{
            {layers, {}, layers, {}, {0, size.height, 1}},
            {layers, {}, layers, {}, {size.width, 0, 1}},
            {layers, {width, height, 0}, layers, {width, height, 0}, {0, 0, 1}},
        }};
        const VkImageResolve whole{layers, {}, layers, {}, size};
        const auto expect = [&](std::uint8_t value, const std::string& what) {
            for (std::size_t byte = 0; byte < bytes; ++byte)
                require(mapped_[download.bufferOffset + byte] == value,
                    what + ": byte " + std::to_string(byte) + " is not what the resolve leaves");
        };
        const auto run = [&](const VkImageResolve* regions, std::uint32_t count,
                             const std::string& what) {
            const VkResult ended = record([&](VkCommandBuffer cmd) {
                transition(cmd, source.image);
                transition(cmd, target.image);
                const VkClearColorValue ones{{1.0F, 1.0F, 1.0F, 1.0F}};
                const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                function<PFN_vkCmdClearColorImage>("vkCmdClearColorImage")(
                    cmd, source.image, VK_IMAGE_LAYOUT_GENERAL, &ones, 1, &range);
                copyBufferToImage(cmd, target.image, {upload});
                barrier(cmd);
                function<PFN_vkCmdResolveImage>("vkCmdResolveImage")(cmd, source.image,
                    VK_IMAGE_LAYOUT_GENERAL, target.image, VK_IMAGE_LAYOUT_GENERAL, count, regions);
                barrier(cmd);
                copyImageToBuffer(cmd, target.image, download);
                barrier(cmd);
            });
            require(ended == VK_SUCCESS,
                what + ": a legal resolve was refused (" + std::to_string(ended) + ")");
            submit();
        };
        run(empty.data(), empty.size(), "an empty resolve");
        expect(0x11, "an empty resolve");
        run(&whole, 1, "a whole resolve");
        expect(0xff, "a whole resolve");
        destroy(source);
        destroy(target);
    }

    // Samples copy to samples of the same format. Metal has no copy of them to
    // another format: that region is left out, and the command buffer does not
    // fail for it.
    void copiesSamples(const Shape& shape, const Format& other) {
        const Shape converted{shape.type, other, shape.extent, 1, 1};
        const Image source = makeImage(shape, VK_SAMPLE_COUNT_4_BIT);
        const Image alike = makeImage(shape, VK_SAMPLE_COUNT_4_BIT);
        const Image unlike = makeImage(converted, VK_SAMPLE_COUNT_4_BIT);
        const Image fromAlike = makeImage(shape);
        const Image fromUnlike = makeImage(converted);
        const std::string what = std::string{"4x "} + shape.format.name + " to " + other.name;
        std::size_t at = 0;
        const VkBufferImageCopy readAlike = layout(shape, at).front();
        const VkBufferImageCopy readUnlike = layout(converted, at).front();
        const std::size_t bytes = shape.levelBytes(0);
        ++cases_;
        std::memset(mapped_, 0xcd, at);

        const VkImageSubresourceLayers layers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        auto copy = structure<VkImageCopy2>(VK_STRUCTURE_TYPE_IMAGE_COPY_2);
        copy.srcSubresource = layers;
        copy.dstSubresource = layers;
        copy.extent = shape.texels(0);
        const VkImageResolve resolve{layers, {}, layers, {}, shape.texels(0)};
        const VkResult ended = record([&](VkCommandBuffer cmd) {
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            for (const Image* image : {&source, &alike, &unlike, &fromAlike, &fromUnlike})
                transition(cmd, image->image);
            const VkClearColorValue ones{{1.0F, 1.0F, 1.0F, 1.0F}};
            const VkClearColorValue zeros{};
            const auto clear = function<PFN_vkCmdClearColorImage>("vkCmdClearColorImage");
            clear(cmd, source.image, VK_IMAGE_LAYOUT_GENERAL, &ones, 1, &range);
            clear(cmd, alike.image, VK_IMAGE_LAYOUT_GENERAL, &zeros, 1, &range);
            clear(cmd, unlike.image, VK_IMAGE_LAYOUT_GENERAL, &zeros, 1, &range);
            barrier(cmd);
            copyImage(cmd, source.image, alike.image, copy);
            copyImage(cmd, source.image, unlike.image, copy);
            barrier(cmd);
            const auto resolveImage = function<PFN_vkCmdResolveImage>("vkCmdResolveImage");
            resolveImage(cmd, alike.image, VK_IMAGE_LAYOUT_GENERAL, fromAlike.image,
                VK_IMAGE_LAYOUT_GENERAL, 1, &resolve);
            resolveImage(cmd, unlike.image, VK_IMAGE_LAYOUT_GENERAL, fromUnlike.image,
                VK_IMAGE_LAYOUT_GENERAL, 1, &resolve);
            barrier(cmd);
            copyImageToBuffer(cmd, fromAlike.image, readAlike);
            copyImageToBuffer(cmd, fromUnlike.image, readUnlike);
            barrier(cmd);
        });
        require(ended == VK_SUCCESS,
            what + ": a legal copy was refused (" + std::to_string(ended) + ")");
        submit();
        for (std::size_t byte = 0; byte < bytes; ++byte) {
            require(mapped_[readAlike.bufferOffset + byte] == 0xff,
                what + ": the samples of the same format were not copied");
            require(mapped_[readUnlike.bufferOffset + byte] == 0,
                what + ": the samples of the other format were written");
        }

        ++copy.dstOffset.x;
        require(record([&](VkCommandBuffer cmd) {
            copyImage(cmd, source.image, unlike.image, copy);
        }) != VK_SUCCESS,
            what + ": a copy that reaches outside was accepted");
        ++refused_;
        for (const Image* image : {&source, &alike, &unlike, &fromAlike, &fromUnlike})
            destroy(*image);
    }

    // A blit that writes a flat box: the command buffer fails.
    void refusesBlitTo(
        const Shape& shape, const std::array<VkOffset3D, 2>& to, const std::string& what) {
        const Image source = makeImage(shape);
        const Image target = makeImage(shape);
        const VkImageBlit region = blitRegion(shape, whole(shape), to);
        const VkResult ended = record(
            [&](VkCommandBuffer cmd) { blitImage(cmd, source.image, target.image, region); });
        require(ended != VK_SUCCESS, what + ": a blit that writes no texel was accepted");
        destroy(source);
        destroy(target);
        ++refused_;
    }

    // The copy is one the images do not have: the command buffer fails.
    void refuses(
        const Shape& src, const Shape& dst, const Region& region, const std::string& what) {
        const Image source = makeImage(src);
        const Image target = makeImage(dst);
        const VkImageCopy2 copy = copyRegion(src, dst, region);
        const VkResult ended =
            record([&](VkCommandBuffer cmd) { copyImage(cmd, source.image, target.image, copy); });
        require(ended != VK_SUCCESS, what + ": a copy that reaches outside was accepted");
        destroy(source);
        destroy(target);
        ++refused_;
    }

    [[nodiscard]] std::uint32_t copied() const {
        return cases_;
    }
    [[nodiscard]] std::uint32_t refused() const {
        return refused_;
    }

private:
    struct Image {
        VkImage image{};
        VkDeviceMemory memory{};
    };

    template <typename T> T function(const char* name) const {
        const auto result = reinterpret_cast<T>(getDevice_(device_, name));
        require(result != nullptr, name);
        return result;
    }

    VkDeviceMemory allocate(const VkMemoryRequirements& requirements, VkMemoryPropertyFlags flags) {
        auto info = structure<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        info.allocationSize = requirements.size;
        const auto type = memory_type(memory_, requirements.memoryTypeBits, flags);
        require(type.has_value(), "no memory type for the allocation");
        info.memoryTypeIndex = *type;
        VkDeviceMemory result{};
        check(function<PFN_vkAllocateMemory>("vkAllocateMemory")(device_, &info, nullptr, &result),
            "allocate memory");
        return result;
    }

    void makeBuffer() {
        auto info = structure<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        info.size = kBufferBytes;
        info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        check(function<PFN_vkCreateBuffer>("vkCreateBuffer")(device_, &info, nullptr, &buffer_),
            "create buffer");
        VkMemoryRequirements requirements{};
        function<PFN_vkGetBufferMemoryRequirements>("vkGetBufferMemoryRequirements")(
            device_, buffer_, &requirements);
        bufferMemory_ = allocate(requirements,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        check(function<PFN_vkBindBufferMemory>("vkBindBufferMemory")(
                  device_, buffer_, bufferMemory_, 0),
            "bind buffer");
        void* data = nullptr;
        check(function<PFN_vkMapMemory>("vkMapMemory")(
                  device_, bufferMemory_, 0, VK_WHOLE_SIZE, 0, &data),
            "map buffer");
        mapped_ = static_cast<std::uint8_t*>(data);
    }

    Image makeImage(const Shape& shape, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT) {
        auto info = structure<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
        info.imageType = shape.type;
        info.format = shape.format.format;
        info.extent = shape.extent;
        info.mipLevels = shape.levels;
        info.arrayLayers = shape.layers;
        info.samples = samples;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (samples != VK_SAMPLE_COUNT_1_BIT)
            info.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        Image result;
        check(function<PFN_vkCreateImage>("vkCreateImage")(device_, &info, nullptr, &result.image),
            "create image");
        VkMemoryRequirements requirements{};
        function<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements")(
            device_, result.image, &requirements);
        result.memory = allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        check(function<PFN_vkBindImageMemory>("vkBindImageMemory")(
                  device_, result.image, result.memory, 0),
            "bind image");
        return result;
    }

    void destroy(const Image& image) {
        function<PFN_vkDestroyImage>("vkDestroyImage")(device_, image.image, nullptr);
        function<PFN_vkFreeMemory>("vkFreeMemory")(device_, image.memory, nullptr);
    }

    // Where each level and layer of an image lies in the buffer from `at` on,
    // which moves past them.
    std::vector<VkBufferImageCopy> layout(const Shape& shape, std::size_t& at) {
        std::vector<VkBufferImageCopy> result;
        for (std::uint32_t level = 0; level < shape.levels; ++level) {
            for (std::uint32_t layer = 0; layer < shape.layers; ++layer) {
                at = (at + 15) / 16 * 16;
                VkBufferImageCopy region{};
                region.bufferOffset = at;
                region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1};
                region.imageExtent = shape.texels(level);
                result.push_back(region);
                at += shape.levelBytes(level);
            }
        }
        require(at <= kBufferBytes, "the buffer is too small for the images");
        return result;
    }

    std::vector<VkBufferImageCopy> stage(
        const Shape& shape, const Contents& contents, std::size_t& at) {
        const std::vector<VkBufferImageCopy> result = layout(shape, at);
        for (std::size_t index = 0; index < result.size(); ++index)
            std::memcpy(mapped_ + result[index].bufferOffset, contents[index].data(),
                contents[index].size());
        return result;
    }

    void copyBufferToImage(
        VkCommandBuffer cmd, VkImage image, const std::vector<VkBufferImageCopy>& regions) {
        function<PFN_vkCmdCopyBufferToImage>("vkCmdCopyBufferToImage")(cmd, buffer_, image,
            VK_IMAGE_LAYOUT_GENERAL, static_cast<std::uint32_t>(regions.size()), regions.data());
    }

    void copyImageToBuffer(VkCommandBuffer cmd, VkImage image, const VkBufferImageCopy& region) {
        function<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(
            cmd, image, VK_IMAGE_LAYOUT_GENERAL, buffer_, 1, &region);
    }

    void copyImage(VkCommandBuffer cmd, VkImage from, VkImage to, const VkImageCopy2& region) {
        auto info = structure<VkCopyImageInfo2>(VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2);
        info.srcImage = from;
        info.srcImageLayout = VK_IMAGE_LAYOUT_GENERAL;
        info.dstImage = to;
        info.dstImageLayout = VK_IMAGE_LAYOUT_GENERAL;
        info.regionCount = 1;
        info.pRegions = &region;
        function<PFN_vkCmdCopyImage2>("vkCmdCopyImage2")(cmd, &info);
    }

    static std::array<VkOffset3D, 2> whole(const Shape& shape) {
        const VkExtent3D size = shape.texels(0);
        return {VkOffset3D{0, 0, 0},
            VkOffset3D{static_cast<std::int32_t>(size.width),
                static_cast<std::int32_t>(size.height), static_cast<std::int32_t>(size.depth)}};
    }

    static VkImageBlit blitRegion(const Shape& shape, const std::array<VkOffset3D, 2>& from,
        const std::array<VkOffset3D, 2>& to) {
        VkImageBlit region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, shape.layers};
        region.dstSubresource = region.srcSubresource;
        std::copy(from.begin(), from.end(), region.srcOffsets);
        std::copy(to.begin(), to.end(), region.dstOffsets);
        return region;
    }

    void blitImage(VkCommandBuffer cmd, VkImage from, VkImage to, const VkImageBlit& region) {
        function<PFN_vkCmdBlitImage>("vkCmdBlitImage")(cmd, from, VK_IMAGE_LAYOUT_GENERAL, to,
            VK_IMAGE_LAYOUT_GENERAL, 1, &region, VK_FILTER_NEAREST);
    }

    void transition(VkCommandBuffer cmd, VkImage image) {
        auto to = structure<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
        to.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        to.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        to.srcQueueFamilyIndex = to.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to.image = image;
        to.subresourceRange = {
            VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        function<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier")(cmd,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
            0, nullptr, 1, &to);
    }

    void barrier(VkCommandBuffer cmd) {
        auto memory = structure<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
        memory.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        memory.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        function<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier")(cmd,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &memory, 0,
            nullptr, 0, nullptr);
    }

    VkResult record(const std::function<void(VkCommandBuffer)>& commands) {
        check(function<PFN_vkResetCommandBuffer>("vkResetCommandBuffer")(command_, 0),
            "reset command buffer");
        auto begin =
            structure<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
        check(function<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer")(command_, &begin),
            "begin command buffer");
        commands(command_);
        return function<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(command_);
    }

    void submit() {
        auto info = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        info.commandBufferCount = 1;
        info.pCommandBuffers = &command_;
        check(function<PFN_vkQueueSubmit>("vkQueueSubmit")(queue_, 1, &info, VK_NULL_HANDLE),
            "submit");
        check(function<PFN_vkQueueWaitIdle>("vkQueueWaitIdle")(queue_), "wait");
    }

    static constexpr VkDeviceSize kBufferBytes = 1u << 22;

    VkInstance instance_{};
    VkPhysicalDevice physical_{};
    VkDevice device_{};
    VkQueue queue_{};
    VkCommandPool pool_{};
    VkCommandBuffer command_{};
    VkBuffer buffer_{};
    VkDeviceMemory bufferMemory_{};
    std::uint8_t* mapped_{};
    VkPhysicalDeviceMemoryProperties memory_{};
    PFN_vkGetDeviceProcAddr getDevice_{};
    std::uint32_t cases_ = 0;
    std::uint32_t refused_ = 0;
};

// An image of a type, with several levels and layers. A 3D image has one layer
// and a 1D one a height and depth of 1.
Shape shaped(VkImageType type, const Format& format, VkExtent3D extent, std::uint32_t levels,
    std::uint32_t layers) {
    if (type == VK_IMAGE_TYPE_1D)
        extent.height = 1;
    if (type != VK_IMAGE_TYPE_3D)
        extent.depth = 1;
    else
        layers = 1;
    return {type, format, extent, levels, layers};
}

const char* typeName(VkImageType type) {
    return type == VK_IMAGE_TYPE_1D ? "1d" : type == VK_IMAGE_TYPE_2D ? "2d" : "3d";
}

constexpr VkImageType kTypes[] = {VK_IMAGE_TYPE_1D, VK_IMAGE_TYPE_2D, VK_IMAGE_TYPE_3D};

// Every pair of image types, with the same format (which Metal copies) and
// with two of one size (which go through a buffer), between levels, with one
// layer and with several.
void types(Device& device) {
    for (const VkImageType from : kTypes) {
        for (const VkImageType to : kTypes) {
            for (const Format& other : {kR32, kRgba8}) {
                const Shape src = shaped(from, kR32, {16, 8, 4}, 2, 3);
                const Shape dst = shaped(to, other, {16, 8, 4}, 2, 3);
                const bool flat = from == VK_IMAGE_TYPE_1D || to == VK_IMAGE_TYPE_1D;
                const bool deep = from == VK_IMAGE_TYPE_3D || to == VK_IMAGE_TYPE_3D;
                for (std::uint32_t levels = 0; levels < 4; ++levels) {
                    Region region;
                    region.src.level = levels & 1u;
                    region.dst.level = levels >> 1;
                    const VkExtent3D a = src.texels(region.src.level);
                    const VkExtent3D b = dst.texels(region.dst.level);
                    region.extent.width = std::min(a.width, b.width) - 3;
                    region.extent.height = flat ? 1 : std::min(a.height, b.height) - 2;
                    region.src.offset.x = 1;
                    region.dst.offset.x = 2;
                    if (from != VK_IMAGE_TYPE_1D && flat)
                        region.src.offset.y = 2;
                    if (to != VK_IMAGE_TYPE_1D)
                        region.dst.offset.y = flat ? 1 : 2;
                    for (const std::uint32_t layers : {1u, 3u}) {
                        Region one = region;
                        if (deep) {
                            // One slice where a 1D image, which has none, meets
                            // a 3D one; else one or two, and between 3D images
                            // all but one of the slices.
                            std::uint32_t slices = 1;
                            if (!flat && layers != 1)
                                slices = from == to ? std::min(a.depth, b.depth) - 1 : 2;
                            one.extent.depth = slices;
                            if (from == VK_IMAGE_TYPE_3D)
                                one.src.offset.z = static_cast<std::int32_t>(a.depth - slices);
                            else
                                one.src.layer = 3 - slices;
                            if (to == VK_IMAGE_TYPE_3D)
                                one.dst.offset.z = static_cast<std::int32_t>(b.depth - slices);
                            else
                                one.dst.layer = 3 - slices;
                        } else {
                            one.layers = layers;
                            one.src.layer = layers == 1 ? 1 : 0;
                            one.dst.layer = layers == 1 ? 2 : 0;
                        }
                        device.copies(src, dst, one,
                            std::string(typeName(from)) + " to " + typeName(to) + " " + other.name +
                                " levels " + std::to_string(levels) + " layers " +
                                std::to_string(layers));
                    }
                }
            }
        }
    }
}

// The sizes of a compressed image: whole blocks, one texel past them, one
// texel short of them and less than one block.
std::vector<VkExtent3D> sizes(const Format& format) {
    const std::uint32_t w = format.width;
    const std::uint32_t h = format.height;
    return {
        {3 * w, 2 * h, 1}, {3 * w + 1, 2 * h + 1, 1}, {3 * w - 1, 2 * h - 1, 1}, {w - 1, h - 1, 1}};
}

std::string name(const Format& format, const char* what, VkExtent3D size) {
    return std::string(format.name) + " " + what + " " + std::to_string(size.width) + "x" +
        std::to_string(size.height);
}

// The blocks of a compressed level and the region that copies the last of them
// from or to the block grid of an uncompressed image of the same bytes.
void compressedPairs(Device& device, VkImageType type, const Format& compressed,
    const Format& plain, const Format& twin, VkExtent3D size, std::uint32_t levels,
    std::uint32_t layers) {
    const Shape block = shaped(type, compressed, size, levels, layers);
    const Shape same = shaped(type, compressed, size, levels, layers);
    const Shape other = shaped(type, twin, size, levels, layers);
    for (std::uint32_t level = 0; level < levels; ++level) {
        const VkExtent3D texels = block.texels(level);
        const VkExtent3D grid = block.grid(level);
        const Shape counted = shaped(type, plain, {grid.width, grid.height, 1}, 1, layers);
        const std::int32_t lastX = static_cast<std::int32_t>((grid.width - 1) * compressed.width);
        const std::int32_t lastY = static_cast<std::int32_t>((grid.height - 1) * compressed.height);
        const std::string tag = name(compressed, "level", size) + " " + std::to_string(level) +
            " " + typeName(type) + " " + std::to_string(layers);

        // From the blocks of an uncompressed image into the compressed one:
        // all of them, then the last.
        Region into;
        into.layers = layers;
        into.dst.level = level;
        into.extent = {grid.width, grid.height, 1};
        device.copies(counted, block, into, tag + " into");
        into.extent = {1, 1, 1};
        into.src.offset = {static_cast<std::int32_t>(grid.width - 1),
            static_cast<std::int32_t>(grid.height - 1), 0};
        into.dst.offset = {lastX, lastY, 0};
        device.copies(counted, block, into, tag + " into the last block");

        // And out of it.
        Region out;
        out.layers = layers;
        out.src.level = level;
        out.extent = texels;
        out.extent.depth = 1;
        device.copies(block, counted, out, tag + " out");
        out.src.offset = {lastX, lastY, 0};
        out.dst.offset = {static_cast<std::int32_t>(grid.width - 1),
            static_cast<std::int32_t>(grid.height - 1), 0};
        out.extent = {texels.width - static_cast<std::uint32_t>(lastX),
            texels.height - static_cast<std::uint32_t>(lastY), 1};
        device.copies(block, counted, out, tag + " out of the last block");

        // Between two compressed images, of one format and of two.
        for (const Shape* to : {&same, &other}) {
            Region across;
            across.layers = layers;
            across.src.level = across.dst.level = level;
            across.extent = {texels.width, texels.height, 1};
            device.copies(block, *to, across, tag + " across");
            across.src.offset = across.dst.offset = {lastX, lastY, 0};
            across.extent = out.extent;
            device.copies(block, *to, across, tag + " across the last block");
        }
    }
}

void astc(Device& device) {
    for (const Astc& format : kAstc) {
        for (const VkExtent3D& size : sizes(format.unorm)) {
            compressedPairs(
                device, VK_IMAGE_TYPE_2D, format.unorm, kRgba32, format.srgb, size, 1, 1);
        }
        compressedPairs(device, VK_IMAGE_TYPE_2D, format.unorm, kRgba32, format.srgb,
            sizes(format.unorm)[1], 2, 3);
    }
}

// The compressed 1D images, which are textures of a height of 1: against the
// block grid of an uncompressed 1D image and against each other.
void oneRow(Device& device) {
    for (const Astc& format : kAstc) {
        for (const VkExtent3D& size : sizes(format.unorm))
            compressedPairs(
                device, VK_IMAGE_TYPE_1D, format.unorm, kRgba32, format.srgb, size, 1, 1);
        compressedPairs(device, VK_IMAGE_TYPE_1D, format.unorm, kRgba32, format.srgb,
            sizes(format.unorm)[1], 2, 3);
    }
    compressedPairs(device, VK_IMAGE_TYPE_1D, kBc1, kRgba16, kBc1, {13, 1, 1}, 2, 1);
    compressedPairs(device, VK_IMAGE_TYPE_1D, kBc3, kRgba32, kBc3, {12, 1, 1}, 2, 1);
    compressedPairs(device, VK_IMAGE_TYPE_1D, kEtc2, kRgba32, kEtc2, {14, 1, 1}, 1, 3);
}

// One row between a compressed 1D image and one of another type: the row is a
// row of blocks of the 2D side, at its second block row.
void rowsOfBlocks(Device& device) {
    for (const Format& compressed :
        {kBc1, kBc3, kEtc2, kAstc[2].unorm, kAstc[9].unorm, kAstc[13].unorm}) {
        const Format plain = compressed.bytes == 8 ? kRgba16 : kRgba32;
        const std::uint32_t w = compressed.width;
        const std::uint32_t h = compressed.height;
        for (const std::uint32_t width : {3 * w, 3 * w + 1}) {
            const Shape line = shaped(VK_IMAGE_TYPE_1D, compressed, {width, 1, 1}, 1, 2);
            const Shape square = shaped(VK_IMAGE_TYPE_2D, compressed, {width, 3 * h + 1, 1}, 1, 2);
            const std::uint32_t across = blocks(width, w);
            const Shape counted = shaped(VK_IMAGE_TYPE_2D, plain, {across, 3, 1}, 1, 2);
            const std::string tag = name(compressed, "one row", square.extent);
            const std::int32_t row = static_cast<std::int32_t>(h);

            Region region;
            region.layers = 2;
            region.extent = {width, 1, 1};
            region.dst.offset.y = row;
            device.copies(line, square, region, tag + " into a 2d image");

            region = {};
            region.layers = 2;
            region.extent = {across, 1, 1};
            region.src.offset.y = 1;
            device.copies(counted, line, region, tag + " from blocks into a 1d image");

            region = {};
            region.layers = 2;
            region.extent = {width, 1, 1};
            region.dst.offset.y = 1;
            device.copies(line, counted, region, tag + " from a 1d image into blocks");

            region = {};
            region.layers = 2;
            region.extent = {width, h, 1};
            region.src.offset.y = row;
            device.copies(square, line, region, tag + " of blocks into a 1d image");
        }
    }

    // A compressed 3D image gives the layers of a 1D one a slice each: the
    // one slice of VUID-VkCopyImageInfo2-srcImage-10907 is of uncompressed
    // formats only.
    for (const Format& compressed : {kBc1, kBc3}) {
        const Shape solid = shaped(VK_IMAGE_TYPE_3D, compressed, {12, 4, 3}, 1, 1);
        const Shape line = shaped(VK_IMAGE_TYPE_1D, compressed, {12, 1, 1}, 1, 3);
        Region region;
        region.extent = {12, 4, 2};
        region.src.offset.z = 1;
        region.dst.layer = 1;
        device.copies(solid, line, region,
            name(compressed, "slices", solid.extent) + " into the layers of a 1d image");
    }
}

// What a copy that reaches outside an image, or that names a row or a slice an
// image has not, ends in.
// A row of a buffer may be longer than the widest texture: the specification
// bounds it by its bytes alone, 2^31-1
// (VUID-VkCopyBufferToImageInfo2-bufferRowLength-09108).
void longRows(Device& device) {
    // The widest texture is 16384 texels, and 2048 of a 3D one.
    for (const std::uint32_t texels : {16384u + 8u, 40000u}) {
        const std::string tag = "rows of " + std::to_string(texels) + " texels";
        device.rows(shaped(VK_IMAGE_TYPE_2D, kRgba8, {5, 3, 1}, 1, 1), texels, tag);
        device.rows(shaped(VK_IMAGE_TYPE_1D, kR32, {5, 1, 1}, 1, 1), texels, tag + " 1d");
        device.rows(shaped(VK_IMAGE_TYPE_2D, kBc1, {8, 8, 1}, 1, 1), texels, tag + " bc1");
        device.rows(shaped(VK_IMAGE_TYPE_2D, kRgba8, {5, 3, 1}, 1, 3), texels, tag + " layers");
    }
    for (const std::uint32_t texels : {2048u + 8u, 4096u}) {
        const std::string tag = "rows of " + std::to_string(texels) + " texels of a 3d image";
        device.rows(shaped(VK_IMAGE_TYPE_3D, kRgba8, {5, 3, 2}, 1, 1), texels, tag);
    }
    // A block of ten texels, and an extent that ends inside one.
    device.rows(shaped(VK_IMAGE_TYPE_2D, kAstc[8].unorm, {23, 12, 1}, 1, 1), 40000,
        "rows of 40000 texels of astc10x5");
    // Slices of a 3D image far apart.
    device.rows(shaped(VK_IMAGE_TYPE_3D, kRgba8, {5, 3, 2}, 1, 1), 5, "slices far apart", 8192);
}

// An extent of a compressed format that ends inside a block, short of the edge
// of the level. Vulkan does not allow it; a conformance test copies 64 texels
// of astc5x5 into a row of 65, and the copy takes the blocks whole. So it does
// for a level smaller than a block, and between two images.
void insideBlocks(Device& device) {
    device.copiesInsideBlocks(shaped(VK_IMAGE_TYPE_1D, kAstc[2].srgb, {65, 1, 1}, 1, 1), {0, 0, 0},
        {64, 1, 1}, "64 texels of astc5x5srgb in a 1d image of 65");
    for (const Format& format :
        {kBc1, kBc3, kEtc2, kAstc[2].unorm, kAstc[11].unorm, kAstc[13].unorm}) {
        const std::uint32_t w = format.width;
        const std::uint32_t h = format.height;
        const Shape line = shaped(VK_IMAGE_TYPE_1D, format, {5 * w, 1, 1}, 1, 1);
        const Shape square = shaped(VK_IMAGE_TYPE_2D, format, {5 * w, 4 * h, 1}, 1, 1);
        const std::string tag = std::string{format.name} + " inside blocks of a ";
        const auto x = static_cast<std::int32_t>(w);
        const auto y = static_cast<std::int32_t>(h);
        device.copiesInsideBlocks(line, {x, 0, 0}, {2 * w + 1, 1, 1}, tag + "1d image");
        device.copiesInsideBlocks(square, {x, y, 0}, {2 * w + 1, h + 1, 1}, tag + "2d image");
        device.copiesInsideBlocks(square, {0, 0, 0}, {3 * w - 1, 2 * h - 1, 1}, tag + "2d corner");
        const Shape small = shaped(VK_IMAGE_TYPE_2D, format, {w - 1, h - 1, 1}, 1, 1);
        device.copiesInsideBlocks(small, {0, 0, 0}, {w, h, 1}, tag + "level smaller than a block");

        // Both images end inside a block: Metal copies the one size.
        Region region;
        region.src.offset = {x, y, 0};
        region.extent = {2 * w + 1, h + 1, 1};
        device.copies(square, square, region, tag + "2d image into another");
        // One image ends at its edge and the other does not.
        const Shape edge = shaped(VK_IMAGE_TYPE_2D, format, {3 * w - 1, 2 * h - 1, 1}, 1, 1);
        region = {};
        region.extent = {3 * w - 1, 2 * h - 1, 1};
        device.copies(edge, square, region, tag + "whole image into a larger one");
        device.copies(square, edge, region, tag + "larger image into the whole of one");
        const Shape levels = shaped(VK_IMAGE_TYPE_2D, format, {2 * w, 2 * h, 1}, 3, 1);
        region = {};
        region.dst.level = 2;
        region.extent = {w, h, 1};
        device.copies(square, levels, region, tag + "level smaller than a block, from an image");
        region = {};
        region.src.offset.x = x;
        region.dst.offset.y = y;
        region.extent = {2 * w + 1, 1, 1};
        device.copies(line, square, region, tag + "1d image into a 2d one");
        const Shape counted =
            shaped(VK_IMAGE_TYPE_2D, format.bytes == 8 ? kRgba16 : kRgba32, {3, 2, 1}, 1, 1);
        region = {};
        region.extent = {2 * w + 1, h + 1, 1};
        device.copies(square, counted, region, tag + "image into one of blocks");
    }
}

void refused(Device& device) {
    for (const Astc& format : kAstc) {
        for (const VkExtent3D& size : sizes(format.unorm)) {
            const Shape block = shaped(VK_IMAGE_TYPE_2D, format.unorm, size, 1, 1);
            const VkExtent3D grid = block.grid(0);
            const Shape counted =
                shaped(VK_IMAGE_TYPE_2D, kRgba32, {grid.width + 2, grid.height + 2, 1}, 1, 1);
            const std::string tag = name(format.unorm, "outside", size);
            Region region;
            region.extent = {grid.width + 1, 1, 1};
            device.refuses(counted, block, region, tag + " a block too wide");
            region.extent = {1, grid.height + 1, 1};
            device.refuses(counted, block, region, tag + " a block too high");
            region.extent = {1, 1, 1};
            region.dst.offset.x = static_cast<std::int32_t>(grid.width * format.unorm.width);
            device.refuses(counted, block, region, tag + " past the last column");
            region.dst.offset = {
                0, static_cast<std::int32_t>(grid.height * format.unorm.height), 0};
            device.refuses(counted, block, region, tag + " past the last row");
            region.extent = {2, 2, 1};
            region.dst.offset = {static_cast<std::int32_t>((grid.width - 1) * format.unorm.width),
                static_cast<std::int32_t>((grid.height - 1) * format.unorm.height), 0};
            device.refuses(counted, block, region, tag + " across the last block");
        }
    }

    const Shape line = shaped(VK_IMAGE_TYPE_1D, kR32, {16, 1, 1}, 1, 3);
    const Shape flat = shaped(VK_IMAGE_TYPE_2D, kR32, {16, 8, 1}, 1, 3);
    const Shape cube = shaped(VK_IMAGE_TYPE_3D, kR32, {16, 8, 4}, 1, 1);
    Region base;
    base.extent = {4, 1, 1};

    Region region = base;
    region.src.offset.y = 1;
    device.refuses(line, flat, region, "1d source row");
    region = base;
    region.extent.height = 2;
    device.refuses(line, flat, region, "1d source of two rows");
    region = base;
    region.src.offset.z = 1;
    device.refuses(line, flat, region, "1d source slice");
    region = base;
    region.extent.depth = 2;
    device.refuses(line, flat, region, "1d source of two slices");
    region = base;
    region.dst.offset.y = 1;
    device.refuses(flat, line, region, "1d destination row");
    region = base;
    region.dst.offset.z = 1;
    device.refuses(flat, line, region, "1d destination slice");
    region = base;
    region.extent.height = 2;
    device.refuses(flat, line, region, "1d destination of two rows");
    region = base;
    region.extent.depth = 2;
    device.refuses(flat, line, region, "1d destination of two slices");
    region = base;
    region.src.offset.z = 1;
    device.refuses(flat, line, region, "2d source slice");
    region = base;
    region.dst.offset.z = 1;
    device.refuses(line, flat, region, "2d destination slice");
    region = base;
    region.extent.width = 17;
    device.refuses(line, flat, region, "too wide from 1d to 2d");
    device.refuses(flat, line, region, "too wide from 2d to 1d");
    region = base;
    region.layers = 2;
    region.src.layer = 2;
    device.refuses(line, flat, region, "layers past a 1d source");
    device.refuses(flat, line, region, "layers past a 2d source");
    region = base;
    region.layers = 2;
    region.dstLayers = 1;
    device.refuses(line, flat, region, "two layers of a 1d image into one of a 2d one");
    device.refuses(flat, line, region, "two layers of a 2d image into one of a 1d one");
    region = base;
    region.extent.depth = 2;
    device.refuses(line, cube, region, "two slices from 1d into 3d");
    device.refuses(cube, line, region, "two slices from 3d into 1d");
    region = base;
    region.dst.offset.z = 4;
    device.refuses(line, cube, region, "past the depth of a 3d image");

    // A compressed 1D image has one row of blocks.
    const Format& odd = kAstc[9].unorm;
    const Shape thin = shaped(VK_IMAGE_TYPE_1D, odd, {4 * odd.width, 1, 1}, 1, 1);
    const Shape wide = shaped(VK_IMAGE_TYPE_2D, odd, {4 * odd.width, 4 * odd.height, 1}, 1, 1);
    const Shape counted = shaped(VK_IMAGE_TYPE_2D, kRgba32, {4, 4, 1}, 1, 1);
    region = {};
    region.extent = {1, 2, 1};
    device.refuses(counted, thin, region, "two block rows into a compressed 1d image");
    region.extent = {1, 1, 1};
    region.dst.offset.y = static_cast<std::int32_t>(odd.height);
    device.refuses(counted, thin, region, "a second block row of a compressed 1d image");
    region = {};
    region.extent = {odd.width, 2 * odd.height, 1};
    device.refuses(wide, thin, region, "two block rows of a 2d image into a 1d one");
}

void resolveEmpty(Device& device) {
    device.resolvesNothing(shaped(VK_IMAGE_TYPE_2D, kRgba8, {8, 4, 1}, 1, 1));
}

// A blit may read a box that is flat in a direction, and never writes one.
void blitFlat(Device& device) {
    for (const VkImageType type : {VK_IMAGE_TYPE_2D, VK_IMAGE_TYPE_3D}) {
        const std::uint32_t depth = type == VK_IMAGE_TYPE_3D ? 3 : 1;
        const Shape shape = shaped(type, kRgba8, {8, 4, depth}, 1, 1);
        const auto z = static_cast<std::int32_t>(depth);
        const std::string tag = std::string{"flat "} + typeName(type) + " blit";
        for (const std::int32_t edge : {0, 8})
            device.blitsFlat(shape, {VkOffset3D{edge, 0, 0}, {edge, 4, z}}, tag + " in x");
        for (const std::int32_t edge : {0, 4})
            device.blitsFlat(shape, {VkOffset3D{0, edge, 0}, {8, edge, z}}, tag + " in y");
        device.blitsFlat(shape, {VkOffset3D{8, 4, 0}, {8, 4, z}}, tag + " in x and y");
        if (type == VK_IMAGE_TYPE_3D) {
            for (const std::int32_t edge : {0, z})
                device.blitsFlat(shape, {VkOffset3D{0, 0, edge}, {8, 4, edge}}, tag + " in z");
            device.refusesBlitTo(shape, {VkOffset3D{0, 0, 1}, {8, 4, 1}}, tag + " to a flat z");
        }
        device.refusesBlitTo(shape, {VkOffset3D{3, 0, 0}, {3, 4, z}}, tag + " to a flat x");
        device.refusesBlitTo(shape, {VkOffset3D{0, 4, 0}, {8, 4, z}}, tag + " to a flat y");
    }
}

// A copy between multisampled images of two formats of one size.
void samples(Device& device) {
    constexpr Format others[] = {
        {VK_FORMAT_R8G8B8A8_SRGB, 1, 1, 4, "rgba8-srgb"},
        {VK_FORMAT_R8G8B8A8_UINT, 1, 1, 4, "rgba8-uint"},
        {VK_FORMAT_B8G8R8A8_UNORM, 1, 1, 4, "bgra8"},
        kR32,
    };
    const Shape shape = shaped(VK_IMAGE_TYPE_2D, kRgba8, {8, 4, 1}, 1, 1);
    for (const Format& other : others)
        device.copiesSamples(shape, other);
}

} // namespace

// With no argument every scenario runs; with a scenario's name, that one alone.
int main(int argc, char** argv) {
    struct Scenario {
        const char* name;
        void (*run)(Device&);
    };
    constexpr Scenario scenarios[] = {
        {"types", types},
        {"astc", astc},
        {"one-row", oneRow},
        {"rows-of-blocks", rowsOfBlocks},
        {"inside-blocks", insideBlocks},
        {"long-rows", longRows},
        {"blit-flat", blitFlat},
        {"resolve-empty", resolveEmpty},
        {"samples", samples},
        {"refused", refused},
    };
    Device device;
    bool ran = false;
    for (const Scenario& scenario : scenarios) {
        if (argc > 1 && std::strcmp(argv[1], scenario.name) != 0)
            continue;
        ran = true;
        scenario.run(device);
        std::fprintf(stderr, "%s: ok, %u copies and %u refusals so far\n", scenario.name,
            device.copied(), device.refused());
    }
    require(ran, "no scenario has the name given");
    return 0;
}
