// SPDX-License-Identifier: GPL-2.0-or-later
#include "vulkan_draw_test.hpp"
#include "shaders/legacy_vertex_input_spirv.hpp"
#include "shaders/partial_position_spirv.hpp"
#include "require.hpp"

#include <array>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using uml::gpu::test::DrawConfig;
using uml::gpu::test::DrawContext;
using uml::gpu::test::DrawExtensions;
using uml::gpu::test::DrawResult;
using uml::gpu::test::VertexInputDraw;
using uml::testing::require;

/* What a case that did not draw says, so that it is reported as skipped and
 * not as passed. A case that ran returns an empty reason. */
using SkipReason = std::string;

/* State that an application records before a draw, with an index or a count
 * outside the arrays the driver keeps it in, must leave the draw as it would
 * have been without them: the driver uses the part that lies inside and
 * ignores the rest. Venus passes the values on as the guest chose them, so the
 * rows of gpu-venus-guest-index-bounds send far larger ones; these draw, which
 * is where the driver reads what it stored. */

/* More viewports and scissors than the 16 the driver holds, then a draw that
 * covers the whole target through the first of them. */
SkipReason viewport_and_scissor_counts(DrawContext& context) {
    DrawConfig config;
    config.vertex_shader = pp_vertex_split;
    config.fragment_shader = pp_fragment;
    config.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    config.vertex_count = 3;
    config.viewport_count_commands = 64;
    config.scissor_count_commands = 64;
    const DrawResult result = context.draw(config);
    require(result.pixels.size() == static_cast<size_t>(config.width) * config.height,
        "unexpected framebuffer size");
    const std::array<uint8_t, 4> covered{255, 0, 0, 255};
    require(result.pixels[32 * config.width + 32] == covered,
        "the draw after the extra viewports and scissors did not reach the target");
    return {};
}

/* A vertex attribute that names a binding the driver does not have, which the
 * vertex shader reads: the attribute is left out and the draw still ends. */
SkipReason vertex_input_binding(DrawContext& context) {
    constexpr uint32_t outside = 0x40000000;
    const std::array<VertexInputDraw, 2> draws{{
        {VK_FORMAT_R8_UNORM, 3, 1, 1, VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT, false, 0},
        {VK_FORMAT_R8_UNORM, 3, 1, 1, VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT, false, outside},
    }};
    std::array<uint8_t, 32> bytes;
    bytes.fill(0xff);
    DrawConfig config;
    config.vertex_shader = legacy_vertex;
    config.fragment_shader = legacy_fragment;
    config.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    config.vertex_count = 2;
    config.width = 64;
    config.height = draws.size() * 8;
    config.vertex_data = bytes;
    config.vertex_input_draws = draws;
    const DrawResult result = context.draw(config);
    require(result.pixels.size() == static_cast<size_t>(config.width) * config.height,
        "unexpected framebuffer size");
    return {};
}

/* Sample locations of a grid of `grid` cells for a pixel of `samples` samples:
 * the driver keeps as many as the pass has samples, which is fewer than the
 * eight it has room for when the pass is of four, whichever of the two
 * dimensions is large, and the draw ends. A device without that many samples
 * has nothing to put to the test. */
SkipReason sample_locations_grid(
    DrawContext& context, VkSampleCountFlagBits samples, VkExtent2D grid) {
    if (!(context.capabilities().sample_counts & samples))
        return "the device has no " + std::to_string(unsigned(samples)) + "-sample colour target";
    const std::vector<VkSampleLocationEXT> locations(
        size_t(grid.width) * grid.height * uint32_t(samples), VkSampleLocationEXT{0.5f, 0.5f});
    DrawConfig config;
    config.vertex_shader = pp_vertex_split;
    config.fragment_shader = pp_fragment;
    config.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    config.vertex_count = 3;
    config.samples = samples;
    config.dynamic_sample_locations = locations;
    config.dynamic_sample_grid = grid;
    const DrawResult result = context.draw(config);
    require(result.pixels.size() == static_cast<size_t>(config.width) * config.height,
        "unexpected framebuffer size");
    return {};
}

/* A location the application gives the colour attachment that lies past the
 * attachments the driver maps, set with the command or carried by the
 * pipeline: the attachment is left out and the draw ends. The location is 32,
 * which a 32-bit shift wraps to the first attachment's bit, so a driver that
 * kept it would name a Metal attachment that does not exist. */
SkipReason color_attachment_location(DrawContext& context, bool in_pipeline) {
    constexpr std::array<uint32_t, 1> locations{32};
    DrawConfig config;
    config.vertex_shader = pp_vertex_split;
    config.fragment_shader = pp_fragment;
    config.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    config.vertex_count = 3;
    if (in_pipeline)
        config.pipeline_attachment_locations = locations;
    else
        config.color_attachment_locations = locations;
    const DrawResult result = context.draw(config);
    require(result.pixels.size() == static_cast<size_t>(config.width) * config.height,
        "unexpected framebuffer size");
    return {};
}

SkipReason color_attachment_location_of_command(DrawContext& context) {
    return color_attachment_location(context, false);
}

SkipReason color_attachment_location_of_pipeline(DrawContext& context) {
    return color_attachment_location(context, true);
}

constexpr uint32_t grid_side = 0x10000;

SkipReason sample_locations_grid_of_eight(DrawContext& context) {
    return sample_locations_grid(context, VK_SAMPLE_COUNT_8_BIT, {grid_side, 1});
}

SkipReason sample_locations_grid_of_four(DrawContext& context) {
    return sample_locations_grid(context, VK_SAMPLE_COUNT_4_BIT, {grid_side, 1});
}

SkipReason sample_locations_rows_of_eight(DrawContext& context) {
    return sample_locations_grid(context, VK_SAMPLE_COUNT_8_BIT, {1, grid_side});
}

SkipReason sample_locations_rows_of_four(DrawContext& context) {
    return sample_locations_grid(context, VK_SAMPLE_COUNT_4_BIT, {1, grid_side});
}

} // namespace

int main(int argc, char** argv) {
    std::string current;
    try {
        require(argc <= 2, "expected at most one exact test selector");
        size_t completed = 0;
        const struct {
            const char* name;
            bool legacy_vertex_input;
            bool local_read;
            SkipReason (*run)(DrawContext&);
        } cases[] = {
            {"viewport-and-scissor-counts", false, false, viewport_and_scissor_counts},
            {"vertex-input-binding", true, false, vertex_input_binding},
            {"sample-locations-grid", false, false, sample_locations_grid_of_eight},
            {"sample-locations-grid-4-samples", false, false, sample_locations_grid_of_four},
            {"sample-locations-rows", false, false, sample_locations_rows_of_eight},
            {"sample-locations-rows-4-samples", false, false, sample_locations_rows_of_four},
            {"color-attachment-location", false, true, color_attachment_location_of_command},
            {"color-attachment-location-in-pipeline", false, true,
                color_attachment_location_of_pipeline},
        };
        size_t skipped = 0;
        for (const auto& entry : cases) {
            current = entry.name;
            if (argc == 2 && std::string_view(argv[1]) != current)
                continue;
            DrawExtensions extensions;
            extensions.dynamic_rendering_local_read = entry.local_read;
            DrawContext context(entry.legacy_vertex_input, true, false, extensions);
            const SkipReason reason = entry.run(context);
            if (!reason.empty()) {
                std::printf("guest state SKIPPED %s: %s\n", entry.name, reason.c_str());
                ++skipped;
            } else {
                std::printf("guest state PASS %s\n", entry.name);
                ++completed;
            }
            std::fflush(stdout);
        }
        require(completed + skipped != 0, "no matching test case");
        if (completed == 0) {
            std::printf("guest state SKIPPED: %zu cases, none could run\n", skipped);
            return 77;
        }
        if (skipped != 0)
            std::printf("guest state PASS: %zu cases, %zu SKIPPED\n", completed, skipped);
        else
            std::printf("guest state PASS: %zu cases\n", completed);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "guest state FAIL %s: %s\n", current.c_str(), error.what());
        return 1;
    }
}
