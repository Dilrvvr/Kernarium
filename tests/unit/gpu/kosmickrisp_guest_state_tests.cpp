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
using uml::gpu::test::DrawResult;
using uml::gpu::test::VertexInputDraw;
using uml::testing::require;

/* State that an application records before a draw, with an index or a count
 * outside the arrays the driver keeps it in, must leave the draw as it would
 * have been without them: the driver uses the part that lies inside and
 * ignores the rest. Venus passes the values on as the guest chose them, so the
 * rows of gpu-venus-guest-index-bounds send far larger ones; these draw, which
 * is where the driver reads what it stored. */

/* More viewports and scissors than the 16 the driver holds, then a draw that
 * covers the whole target through the first of them. */
void viewport_and_scissor_counts(DrawContext& context) {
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
}

/* A vertex attribute that names a binding the driver does not have, which the
 * vertex shader reads: the attribute is left out and the draw still ends. */
void vertex_input_binding(DrawContext& context) {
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
}

/* Sample locations of a grid with 0x10000 columns for a pixel of eight
 * samples: the driver keeps the eight it has room for, and the draw ends. A
 * device without eight samples has nothing to put to the test. */
void sample_locations_grid(DrawContext& context) {
    if (!(context.capabilities().sample_counts & VK_SAMPLE_COUNT_8_BIT)) {
        std::printf("guest state: eight samples unsupported, nothing to run\n");
        return;
    }
    constexpr uint32_t columns = 0x10000;
    const std::vector<VkSampleLocationEXT> locations(
        size_t(columns) * uint32_t(VK_SAMPLE_COUNT_8_BIT), VkSampleLocationEXT{0.5f, 0.5f});
    DrawConfig config;
    config.vertex_shader = pp_vertex_split;
    config.fragment_shader = pp_fragment;
    config.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    config.vertex_count = 3;
    config.samples = VK_SAMPLE_COUNT_8_BIT;
    config.dynamic_sample_locations = locations;
    config.dynamic_sample_grid = {columns, 1};
    const DrawResult result = context.draw(config);
    require(result.pixels.size() == static_cast<size_t>(config.width) * config.height,
        "unexpected framebuffer size");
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
            void (*run)(DrawContext&);
        } cases[] = {
            {"viewport-and-scissor-counts", false, viewport_and_scissor_counts},
            {"vertex-input-binding", true, vertex_input_binding},
            {"sample-locations-grid", false, sample_locations_grid},
        };
        for (const auto& entry : cases) {
            current = entry.name;
            if (argc == 2 && std::string_view(argv[1]) != current)
                continue;
            DrawContext context(entry.legacy_vertex_input);
            entry.run(context);
            std::printf("guest state PASS %s\n", entry.name);
            std::fflush(stdout);
            ++completed;
        }
        require(completed != 0, "no matching test case");
        std::printf("guest state PASS: %zu cases\n", completed);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "guest state FAIL %s: %s\n", current.c_str(), error.what());
        return 1;
    }
}
