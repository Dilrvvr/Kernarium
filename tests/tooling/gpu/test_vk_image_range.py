#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

"""The subresource ranges of the image views and clears of the Metal Vulkan driver.

An image view names a base mip level, a count of levels, a base layer, a count
of layers and the aspects it covers; a clear names the same of every range it
is given. The Vulkan runtime that the driver is built on takes a range as it
is told: a base level past the last level shifts an extent out of range, a
count of "all the rest" counted from a base past the end wraps to about four
billion, and the loop of a clear then makes a Metal texture view of each
level, one after the other. A Venus guest passes its create info and its
ranges to the host driver unchanged, so every one of these numbers is the
guest's. This test compiles the check of a range exactly as the Mesa patch adds
it, together with the header it shares with its pure test, and runs it over
every kind of image the driver makes (1D, 2D, layered, 3D, depth and stencil,
planar) and ranges at the edges of every limit, against a rule written the
other way round in 128-bit arithmetic. It checks that the clear and the image
view call the check before the runtime sees a range and before any loop
walks it. The same functions are then broken in the ways a reader would,
and every break must fail the run.
"""

from __future__ import annotations

import concurrent.futures
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))

import test_vk_accel_build as accel  # noqa: E402  (a file of the series, as it leaves it)
import test_vk_clipped_count as shared  # noqa: E402  (the helpers that read the patch)

BASE = "src/kosmickrisp/vulkan/"
HUNK = "/* @@HUNK@@ */"

HARNESS = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX2(a, b) ((a) > (b) ? (a) : (b))
static inline uint32_t u_minify(uint32_t value, uint32_t levels) { return MAX2(1u, value >> levels); }

#define VK_IMAGE_TYPE_1D 0
#define VK_IMAGE_TYPE_2D 1
#define VK_IMAGE_TYPE_3D 2
#define VK_IMAGE_ASPECT_COLOR_BIT 0x1u
#define VK_IMAGE_ASPECT_DEPTH_BIT 0x2u
#define VK_IMAGE_ASPECT_STENCIL_BIT 0x4u
#define VK_IMAGE_ASPECT_PLANE_0_BIT 0x10u
#define VK_IMAGE_ASPECT_PLANE_1_BIT 0x20u
#define VK_IMAGE_ASPECT_PLANE_2_BIT 0x40u
#define VK_ERROR_VALIDATION_FAILED_EXT (-1000011001)
#define VK_IMAGE_VIEW_TYPE_1D 0
#define VK_IMAGE_VIEW_TYPE_2D 1
#define VK_IMAGE_VIEW_TYPE_3D 2
#define VK_IMAGE_VIEW_TYPE_CUBE 3
#define VK_IMAGE_VIEW_TYPE_1D_ARRAY 4
#define VK_IMAGE_VIEW_TYPE_2D_ARRAY 5
#define VK_IMAGE_VIEW_TYPE_CUBE_ARRAY 6
#define VK_IMAGE_VIEW_TYPE_MAX_ENUM 0x7fffffff
#define VK_REMAINING_MIP_LEVELS (~0U)
#define VK_REMAINING_ARRAY_LAYERS (~0U)
typedef uint32_t VkImageAspectFlags;
typedef int VkResult;
typedef int VkImageType;
typedef int VkImageViewType;
typedef struct { uint32_t width, height, depth; } VkExtent3D;
typedef struct {
   VkImageAspectFlags aspectMask;
   uint32_t baseMipLevel, levelCount, baseArrayLayer, layerCount;
} VkImageSubresourceRange;

struct vk_image {
   VkImageType image_type;
   VkImageAspectFlags aspects;
   uint32_t mip_levels, array_layers;
   VkExtent3D extent;
};
struct kk_image { struct vk_image vk; };
struct vk_command_buffer { int errors; VkResult error; };
struct kk_cmd_buffer { struct vk_command_buffer vk; };

static void vk_command_buffer_set_error(struct vk_command_buffer *cmd, VkResult error)
{
   cmd->errors++;
   cmd->error = error;
}
static VkExtent3D vk_image_mip_level_extent(const struct vk_image *image, uint32_t level)
{
   VkExtent3D extent = {u_minify(image->extent.width, level), u_minify(image->extent.height, level),
                        u_minify(image->extent.depth, level)};
   return extent;
}

@HEADER@

@FUNCTIONS@

/* The rule, the other way round: signed 128-bit numbers, so that nothing wraps. */
typedef __int128 wide;

static bool wide_range(wide limit, wide remaining, wide base, wide count, bool all_the_rest)
{
   if (base < 0 || base >= limit)
      return false;
   if (all_the_rest)
      count = remaining - base;
   return count >= 1 && base + count <= limit;
}

static bool rule(const struct kk_image *image, VkImageViewType view_type, const VkImageSubresourceRange *r)
{
   const struct vk_image *v = &image->vk;
   uint32_t aspects = r->aspectMask;
   if (aspects == VK_IMAGE_ASPECT_COLOR_BIT &&
       (v->aspects & (VK_IMAGE_ASPECT_COLOR_BIT | VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT |
                      VK_IMAGE_ASPECT_PLANE_2_BIT)))
      aspects = v->aspects;
   if (aspects == 0 || (aspects & ~v->aspects))
      return false;

   if (!wide_range(v->mip_levels, v->mip_levels, r->baseMipLevel, r->levelCount, r->levelCount == ~0u))
      return false;

   wide layers = v->array_layers, remaining = v->array_layers;
   if (v->image_type == VK_IMAGE_TYPE_3D) {
      layers = u_minify(v->extent.depth, r->baseMipLevel);
      if (view_type == VK_IMAGE_VIEW_TYPE_2D || view_type == VK_IMAGE_VIEW_TYPE_2D_ARRAY)
         remaining = layers;
   }
   return wide_range(layers, remaining, r->baseArrayLayer, r->layerCount, r->layerCount == ~0u);
}

static const struct kk_image images[] = {
   /* type, aspects, levels, layers, extent */
   {{VK_IMAGE_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, {16, 16, 1}}},
   {{VK_IMAGE_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 5, 1, {16, 16, 1}}},
   {{VK_IMAGE_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 3, 6, {16, 16, 1}}},
   {{VK_IMAGE_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 2048, {16, 16, 1}}},
   {{VK_IMAGE_TYPE_1D, VK_IMAGE_ASPECT_COLOR_BIT, 4, 3, {8, 1, 1}}},
   {{VK_IMAGE_TYPE_3D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, {8, 8, 8}}},
   {{VK_IMAGE_TYPE_3D, VK_IMAGE_ASPECT_COLOR_BIT, 4, 1, {8, 8, 8}}},
   {{VK_IMAGE_TYPE_3D, VK_IMAGE_ASPECT_COLOR_BIT, 4, 1, {8, 8, 5}}},
   {{VK_IMAGE_TYPE_3D, VK_IMAGE_ASPECT_COLOR_BIT, 3, 1, {8, 8, 1}}},
   {{VK_IMAGE_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT, 2, 4, {16, 16, 1}}},
   {{VK_IMAGE_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 3, 2, {16, 16, 1}}},
   {{VK_IMAGE_TYPE_2D, VK_IMAGE_ASPECT_STENCIL_BIT, 1, 1, {16, 16, 1}}},
   {{VK_IMAGE_TYPE_2D, VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT, 2, 2, {16, 16, 1}}},
   {{VK_IMAGE_TYPE_2D, VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT | VK_IMAGE_ASPECT_PLANE_2_BIT, 1, 1,
     {16, 16, 1}}},
};

static const uint32_t aspect_masks[] = {
   0, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_ASPECT_STENCIL_BIT,
   VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, VK_IMAGE_ASPECT_PLANE_0_BIT,
   VK_IMAGE_ASPECT_PLANE_1_BIT, VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT,
   VK_IMAGE_ASPECT_PLANE_2_BIT, 0x80000000u, 0xffffffffu,
   VK_IMAGE_ASPECT_COLOR_BIT | VK_IMAGE_ASPECT_DEPTH_BIT,
};

static const VkImageViewType view_types[] = {
   VK_IMAGE_VIEW_TYPE_1D, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_3D, VK_IMAGE_VIEW_TYPE_CUBE,
   VK_IMAGE_VIEW_TYPE_1D_ARRAY, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY,
   VK_IMAGE_VIEW_TYPE_MAX_ENUM,
};

/* The numbers that matter for a limit of n: the edge, one each side, the two ends of 32 bits. */
static size_t edges(uint32_t n, uint32_t out[16])
{
   const uint32_t list[] = {0, 1, 2, n - 1, n, n + 1, n + 2, 3, 0x7fffffffu, 0x80000000u, 0xfffffffdu, 0xfffffffeu,
                            0xffffffffu};
   size_t count = 0;
   for (size_t i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
      bool seen = false;
      for (size_t j = 0; j < count; j++)
         seen |= out[j] == list[i];
      if (!seen)
         out[count++] = list[i];
   }
   return count;
}

static unsigned long long checked, accepted, refused;
static unsigned failures;

static void check(const struct kk_image *image, VkImageViewType view_type, const VkImageSubresourceRange *r)
{
   const bool want = rule(image, view_type, r);
   const bool got = kk_image_subresource_valid(image, view_type, r);
   checked++;
   accepted += want;
   refused += !want;
   if (want != got) {
      if (failures++ < 10)
         fprintf(stderr,
                 "range of type %d aspects %x levels %u layers %u depth %u view %d: aspects %x base %u count %u "
                 "layer %u count %u: want %d got %d\n",
                 image->vk.image_type, image->vk.aspects, image->vk.mip_levels, image->vk.array_layers,
                 image->vk.extent.depth, view_type, r->aspectMask, r->baseMipLevel, r->levelCount, r->baseArrayLayer,
                 r->layerCount, want, got);
   }
}

static void clear_row(const struct kk_image *image, VkImageAspectFlags clears, const VkImageSubresourceRange *ranges,
                      uint32_t count)
{
   bool want = true;
   for (uint32_t i = 0; i < count; i++)
      want &= !(ranges[i].aspectMask & ~clears) && rule(image, VK_IMAGE_VIEW_TYPE_MAX_ENUM, &ranges[i]);

   struct kk_cmd_buffer cmd = {{0, 0}};
   const bool got = clear_ranges_valid(&cmd, image, clears, count, ranges);
   checked++;
   if (got != want || cmd.vk.errors != (want ? 0 : 1) ||
       (!want && cmd.vk.error != VK_ERROR_VALIDATION_FAILED_EXT)) {
      if (failures++ < 10)
         fprintf(stderr, "clear of %u ranges, clears %x: want %d got %d, %d errors\n", count, clears, want, got,
                 cmd.vk.errors);
   }
}

static uint32_t next(uint64_t *state)
{
   *state = *state * 6364136223846793005ull + 1442695040888963407ull;
   return (uint32_t)(*state >> 33);
}

int main(void)
{
   for (size_t i = 0; i < sizeof(images) / sizeof(images[0]); i++) {
      const struct kk_image *image = &images[i];
      uint32_t level_values[16], layer_values[16];
      const uint32_t depth_values[] = {image->vk.extent.depth};
      (void)depth_values;
      size_t base_levels = edges(image->vk.mip_levels, level_values);
      uint32_t layer_limit = image->vk.image_type == VK_IMAGE_TYPE_3D ? image->vk.extent.depth : image->vk.array_layers;
      size_t base_layers = edges(layer_limit, layer_values);

      for (size_t a = 0; a < sizeof(aspect_masks) / sizeof(aspect_masks[0]); a++)
         for (size_t v = 0; v < sizeof(view_types) / sizeof(view_types[0]); v++)
            for (size_t bl = 0; bl < base_levels; bl++)
               for (size_t cl = 0; cl < base_levels; cl++)
                  for (size_t bz = 0; bz < base_layers; bz++)
                     for (size_t cz = 0; cz < base_layers; cz++) {
                        VkImageSubresourceRange r = {aspect_masks[a], level_values[bl], level_values[cl],
                                                     layer_values[bz], layer_values[cz]};
                        check(image, view_types[v], &r);
                     }

      /* A level whose depth is not the image's: the layers of a 3D view are counted at its base level. */
      if (image->vk.image_type == VK_IMAGE_TYPE_3D)
         for (uint32_t level = 0; level < image->vk.mip_levels; level++) {
            uint32_t depth = u_minify(image->vk.extent.depth, level);
            for (uint32_t base = 0; base <= depth + 1; base++)
               for (uint32_t count = 0; count <= depth + 2; count++)
                  for (size_t v = 0; v < sizeof(view_types) / sizeof(view_types[0]); v++) {
                     VkImageSubresourceRange r = {VK_IMAGE_ASPECT_COLOR_BIT, level, 1, base, count};
                     check(image, view_types[v], &r);
                     r.layerCount = ~0u;
                     check(image, view_types[v], &r);
                  }
         }

      /* The clears: the aspects a command takes, and a list of ranges of which any may be wrong. */
      const VkImageAspectFlags clears[] = {VK_IMAGE_ASPECT_COLOR_BIT,
                                           VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT};
      for (size_t c = 0; c < 2; c++)
         for (size_t a = 0; a < sizeof(aspect_masks) / sizeof(aspect_masks[0]); a++)
            for (size_t bl = 0; bl < base_levels; bl++)
               for (size_t cl = 0; cl < base_levels; cl++) {
                  const VkImageSubresourceRange good = {c == 0 ? VK_IMAGE_ASPECT_COLOR_BIT
                                                               : VK_IMAGE_ASPECT_DEPTH_BIT,
                                                        0, 1, 0, 1};
                  const VkImageSubresourceRange bad = {aspect_masks[a], level_values[bl], level_values[cl], 0, 1};
                  const VkImageSubresourceRange rows[3][3] = {
                     {bad, good, good}, {good, bad, good}, {good, good, bad}};
                  clear_row(image, clears[c], &bad, 1);
                  clear_row(image, clears[c], rows[0], 3);
                  clear_row(image, clears[c], rows[1], 3);
                  clear_row(image, clears[c], rows[2], 3);
                  clear_row(image, clears[c], &bad, 0);
               }
      /* The layers a clear names, over a level that is there. */
      for (size_t c = 0; c < 2; c++)
         for (size_t a = 0; a < 4; a++)
            for (size_t bz = 0; bz < base_layers; bz++)
               for (size_t cz = 0; cz < base_layers; cz++) {
                  const uint32_t masks[] = {VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_DEPTH_BIT,
                                            VK_IMAGE_ASPECT_STENCIL_BIT,
                                            VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT};
                  const VkImageSubresourceRange r = {masks[a], 0, 1, layer_values[bz], layer_values[cz]};
                  clear_row(image, clears[c], &r, 1);
                  const VkImageSubresourceRange all = {masks[a], 0, ~0u, layer_values[bz], layer_values[cz]};
                  clear_row(image, clears[c], &all, 1);
               }
   }

   /* Random ranges over random images. */
   uint64_t state = 0x9e3779b97f4a7c15ull;
#define NEXT() next(&state)
   for (unsigned n = 0; n < 400000; n++) {
      struct kk_image image;
      image.vk.image_type = (int)(NEXT() % 3);
      image.vk.aspects = aspect_masks[1 + NEXT() % 8];
      image.vk.mip_levels = 1 + NEXT() % 16;
      image.vk.array_layers = 1 + NEXT() % 64;
      image.vk.extent.width = 1 + NEXT() % 40;
      image.vk.extent.height = 1 + NEXT() % 40;
      image.vk.extent.depth = 1 + NEXT() % 40;
      if (image.vk.image_type == VK_IMAGE_TYPE_3D)
         image.vk.array_layers = 1;
      if (!image.vk.aspects)
         image.vk.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
      uint32_t pick[4];
      for (int k = 0; k < 4; k++) {
         uint32_t limit = k < 2 ? image.vk.mip_levels : MAX2(image.vk.array_layers, image.vk.extent.depth);
         switch (NEXT() % 4) {
         case 0: pick[k] = NEXT() % (limit + 2); break;
         case 1: pick[k] = ~0u - NEXT() % 3; break;
         case 2: pick[k] = limit - NEXT() % 2; break;
         default: pick[k] = NEXT() % 3; break;
         }
      }
      VkImageSubresourceRange r;
      r.aspectMask = aspect_masks[NEXT() % 12];
      r.baseMipLevel = pick[0];
      r.levelCount = pick[1];
      r.baseArrayLayer = pick[2];
      r.layerCount = pick[3];
      check(&image, view_types[NEXT() % 8], &r);
   }

   if (failures) {
      fprintf(stderr, "%u failures in %llu checks\n", failures, checked);
      return 1;
   }
   if (accepted == 0 || refused == 0) {
      fprintf(stderr, "the rows accept %llu and refuse %llu\n", accepted, refused);
      return 1;
   }
   printf("OK %llu checks: %llu accepted, %llu refused\n", checked, accepted, refused);
   return 0;
}
"""


def marked(patch: str, path: str) -> str:
    """The post-image of a file's hunks with a marker at each, so that a function the patch leaves in pieces is found."""
    out: list[str] = []
    current = ""
    in_hunk = False
    for line in patch.splitlines():
        if line.startswith("diff --git "):
            current = line.split(" b/", 1)[1]
            in_hunk = False
        elif line.startswith("@@"):
            in_hunk = True
            if current == path:
                out.append(HUNK)
        elif in_hunk and current == path and line[:1] in (" ", "+"):
            out.append(line[1:])
    return "\n".join(out)


def whole_function(text: str, name: str) -> str:
    function = shared.c_function(text, name)
    if HUNK in function:
        raise AssertionError(f"the patch leaves {name}() in pieces: it must be added whole")
    return function


class Sources:
    """The header and the two functions of the check, as the series leaves them."""

    def __init__(self, patch: str, header: str | None = None, functions: str | None = None) -> None:
        self.patch = patch
        self.header = header if header is not None else accel.file_image(BASE + "kk_image_range.h")
        self.functions = (
            functions
            if functions is not None
            else "\n".join(
                [
                    whole_function(
                        marked(patch, BASE + "kk_image.c"), "kk_image_subresource_valid"
                    ),
                    whole_function(marked(patch, BASE + "kk_cmd_clear.c"), "clear_ranges_valid"),
                ]
            )
        )

    def mutate(self, where: str, old: str, new: str) -> Sources:
        text = self.header if where == "header" else self.functions
        if text.count(old) != 1:
            raise AssertionError(
                f"the mutant text occurs {text.count(old)} times in the {where}: {old!r}"
            )
        text = text.replace(old, new)
        return Sources(
            self.patch,
            text if where == "header" else self.header,
            text if where == "functions" else self.functions,
        )


def compiler() -> str:
    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    if cc is None:
        raise AssertionError("no C compiler on the path")
    return cc


def run_model(sources: Sources) -> subprocess.CompletedProcess[str]:
    program = HARNESS.replace("@HEADER@", sources.header).replace("@FUNCTIONS@", sources.functions)
    with tempfile.TemporaryDirectory(prefix="image-range-") as directory:
        path = Path(directory) / "range.c"
        binary = Path(directory) / "range"
        path.write_text(program)
        build = subprocess.run(
            [
                compiler(),
                "-std=gnu11",
                "-O1",
                "-g",
                "-fsanitize=undefined",
                "-fno-sanitize-recover=undefined",
                "-Wall",
                "-Werror",
                # A break may leave a variable unused or a condition in need of parentheses.
                "-Wno-unused-function",
                "-Wno-unused-variable",
                "-Wno-unused-but-set-variable",
                str(path),
                "-o",
                str(binary),
            ],
            text=True,
            capture_output=True,
            check=False,
        )
        if build.returncode != 0:
            # A break that does not compile is not noticed by the model: report it as a build error.
            raise AssertionError("the harness does not compile:\n" + build.stderr)
        return subprocess.run(
            [str(binary)], text=True, capture_output=True, check=False, timeout=120
        )


def run_pure(sources: Sources) -> subprocess.CompletedProcess[str]:
    """The test of the header that the driver tests with, as the series adds it."""
    test = accel.file_image(BASE + "tests/test_image_range.c")
    test = test.replace('#include "kosmickrisp/vulkan/kk_image_range.h"', sources.header)
    with tempfile.TemporaryDirectory(prefix="image-range-pure-") as directory:
        path = Path(directory) / "pure.c"
        binary = Path(directory) / "pure"
        path.write_text(test)
        build = subprocess.run(
            [compiler(), "-std=gnu11", "-O1", "-Wall", "-Werror", str(path), "-o", str(binary)],
            text=True,
            capture_output=True,
            check=False,
        )
        if build.returncode != 0:
            raise AssertionError("the pure test does not compile:\n" + build.stderr)
        return subprocess.run(
            [str(binary)], text=True, capture_output=True, check=False, timeout=60
        )


# Breaks of the header, each of which the pure test of the header must notice.
HEADER_MUTANTS: dict[str, tuple[str, str]] = {
    "a base past the end is inside": ("   if (base >= limit)\n      return false;\n\n", ""),
    "an empty range is a range": (
        "if (n == 0 || n > (uint64_t)limit - base)",
        "if (n > (uint64_t)limit - base)",
    ),
    "one entry past the end is inside": (
        "n > (uint64_t)limit - base)",
        "n > (uint64_t)limit - base + 1)",
    ),
    "a sum that wraps": ("n > (uint64_t)limit - base)", "(uint32_t)(n + base) > limit)"),
    "all the rest counted from the limit": (
        "n = (uint64_t)remaining_of - base;",
        "n = (uint64_t)limit - base;",
    ),
    "no aspect is an aspect": (
        "return aspects != 0 && (aspects & ~image_aspects) == 0;",
        "return (aspects & ~image_aspects) == 0;",
    ),
    "an aspect the image has not": (
        "return aspects != 0 && (aspects & ~image_aspects) == 0;",
        "return aspects != 0;",
    ),
}

# Breaks of the check and of the clear, each of which the model must notice.
MODEL_MUTANTS: dict[str, tuple[str, str]] = {
    "the colour aspect is not expanded to the planes": (
        "if (aspects == VK_IMAGE_ASPECT_COLOR_BIT && (vk->aspects & color_aspects))\n      aspects = vk->aspects;",
        "",
    ),
    "the colour aspect is expanded for any image": (
        "(vk->aspects & color_aspects))\n      aspects = vk->aspects;",
        "true)\n      aspects = vk->aspects;",
    ),
    "the aspects are not held to the image": (
        "if (!kk_image_aspects_valid(vk->aspects, aspects))\n      return false;",
        "if (aspects == 0)\n      return false;",
    ),
    "the levels are not held to the image": (
        "if (!kk_image_range_resolve(vk->mip_levels, vk->mip_levels,\n                               range->baseMipLevel, range->levelCount, NULL))\n      return false;",
        "",
    ),
    "the levels are counted from the layers": (
        "kk_image_range_resolve(vk->mip_levels, vk->mip_levels,\n                               range->baseMipLevel",
        "kk_image_range_resolve(vk->array_layers, vk->array_layers,\n                               range->baseMipLevel",
    ),
    "all the rest of the levels from the layers": (
        "kk_image_range_resolve(vk->mip_levels, vk->mip_levels,",
        "kk_image_range_resolve(vk->mip_levels, vk->array_layers,",
    ),
    "the layers are not held to the image": (
        "   return kk_image_range_resolve(layers, layers_remaining,\n                                 range->baseArrayLayer, range->layerCount,\n                                 NULL);",
        "   return true;",
    ),
    "the slices of a 3D image are not its layers": (
        "      layers = vk_image_mip_level_extent(vk, range->baseMipLevel).depth;\n",
        "      layers = vk->array_layers;\n",
    ),
    "the slices are counted at the first level": (
        "layers = vk_image_mip_level_extent(vk, range->baseMipLevel).depth;",
        "layers = vk->extent.depth;",
    ),
    "the slices are taken before the level is held to the image": (
        "   if (!kk_image_range_resolve(vk->mip_levels, vk->mip_levels,\n                               range->baseMipLevel, range->levelCount, NULL))\n      return false;\n\n   uint32_t layers = vk->array_layers;\n   uint32_t layers_remaining = vk->array_layers;\n   if (vk->image_type == VK_IMAGE_TYPE_3D) {\n      layers = vk_image_mip_level_extent(vk, range->baseMipLevel).depth;\n      if (view_type == VK_IMAGE_VIEW_TYPE_2D ||\n          view_type == VK_IMAGE_VIEW_TYPE_2D_ARRAY)\n         layers_remaining = layers;\n   }\n",
        "   uint32_t layers = vk->array_layers;\n   uint32_t layers_remaining = vk->array_layers;\n   if (vk->image_type == VK_IMAGE_TYPE_3D) {\n      layers = vk_image_mip_level_extent(vk, range->baseMipLevel).depth;\n      if (view_type == VK_IMAGE_VIEW_TYPE_2D ||\n          view_type == VK_IMAGE_VIEW_TYPE_2D_ARRAY)\n         layers_remaining = layers;\n   }\n   if (!kk_image_range_resolve(vk->mip_levels, vk->mip_levels,\n                               range->baseMipLevel, range->levelCount, NULL))\n      return false;\n",
    ),
    "a 2D view of a 3D image counts the rest as one layer": (
        "view_type == VK_IMAGE_VIEW_TYPE_2D ||\n          view_type == VK_IMAGE_VIEW_TYPE_2D_ARRAY)",
        "view_type == VK_IMAGE_VIEW_TYPE_2D_ARRAY)",
    ),
    "a 2D array view of a 3D image counts the rest as one layer": (
        "view_type == VK_IMAGE_VIEW_TYPE_2D ||\n          view_type == VK_IMAGE_VIEW_TYPE_2D_ARRAY)",
        "view_type == VK_IMAGE_VIEW_TYPE_2D)",
    ),
    "every view of a 3D image counts the rest in slices": (
        "view_type == VK_IMAGE_VIEW_TYPE_2D ||\n          view_type == VK_IMAGE_VIEW_TYPE_2D_ARRAY)",
        "true)",
    ),
    "no view of a 3D image counts the rest in slices": (
        "view_type == VK_IMAGE_VIEW_TYPE_2D ||\n          view_type == VK_IMAGE_VIEW_TYPE_2D_ARRAY)",
        "false)",
    ),
    "the clear does not hold the aspects to the command": (
        "(ranges[r].aspectMask & ~clears) ||\n          !kk_image_subresource_valid",
        "!kk_image_subresource_valid",
    ),
    "the clear takes the aspects the command does not": (
        "(ranges[r].aspectMask & ~clears) ||",
        "(ranges[r].aspectMask & clears) ||",
    ),
    "the clear does not hold the ranges to the image": (
        "(ranges[r].aspectMask & ~clears) ||\n          !kk_image_subresource_valid(image, VK_IMAGE_VIEW_TYPE_MAX_ENUM,\n                                      &ranges[r])",
        "(ranges[r].aspectMask & ~clears)",
    ),
    "the clear holds the first range only": (
        "for (uint32_t r = 0; r < range_count; r++) {\n      if ((ranges[r]",
        "for (uint32_t r = 0; r < (range_count ? 1 : 0); r++) {\n      if ((ranges[r]",
    ),
    "the clear holds all but the last range": (
        "for (uint32_t r = 0; r < range_count; r++) {\n      if ((ranges[r]",
        "for (uint32_t r = 0; r + 1 < range_count; r++) {\n      if ((ranges[r]",
    ),
    "the clear asks for a view of a 3D image": (
        "kk_image_subresource_valid(image, VK_IMAGE_VIEW_TYPE_MAX_ENUM,",
        "kk_image_subresource_valid(image, VK_IMAGE_VIEW_TYPE_2D,",
    ),
    "the clear fails nothing": (
        "vk_command_buffer_set_error(&cmd->vk,\n                                     VK_ERROR_VALIDATION_FAILED_EXT);\n         return false;",
        "return false;",
    ),
    "the clear fails with another error": (
        "VK_ERROR_VALIDATION_FAILED_EXT);\n         return false;",
        "-1);\n         return false;",
    ),
    "the clear goes on after a wrong range": (
        "VK_ERROR_VALIDATION_FAILED_EXT);\n         return false;",
        "VK_ERROR_VALIDATION_FAILED_EXT);\n         continue;",
    ),
    "the clear refuses nothing": (
        "         return false;\n      }\n   }\n   return true;",
        "         return true;\n      }\n   }\n   return true;",
    ),
}


def placement_problems(view: str, clear: str) -> list[str]:
    """Where the range is held: before the runtime reads it, and before the loops of a clear walk it."""
    problems: list[str] = []
    init = "vk_image_view_init(&dev->vk, &view->vk, pCreateInfo);"
    call = view.find("kk_image_subresource_valid(image, pCreateInfo->viewType,")
    if call < 0 or view.count(init) != 1 or call > view.index(init):
        problems.append("the image view does not hold its range before the runtime reads it")
    else:
        refusal = view[call : view.index(init)]
        if "&pCreateInfo->subresourceRange)" not in refusal:
            problems.append("the image view holds a range that is not the one it was given")
        if "return vk_errorf(dev, VK_ERROR_VALIDATION_FAILED_EXT," not in refusal:
            problems.append("the image view does not fail with a validation error")

    entry = clear.find("clear_image(struct kk_cmd_buffer *cmd, struct kk_image *image,")
    check = "if (!clear_ranges_valid(cmd, image, clears, range_count, ranges))\n      return;"
    loop = "for (uint32_t r = 0; r < range_count; r++) {"
    if entry < 0 or check not in clear[entry:]:
        problems.append("a clear does not hold its ranges")
    elif (
        clear[entry:].index(check) > clear[entry:].index(loop, clear[entry:].index(check))
        or loop in clear[entry : entry + clear[entry:].index(check)]
    ):
        problems.append("a loop of a clear comes before the check")
    if "VK_IMAGE_ASPECT_COLOR_BIT, rangeCount, pRanges);" not in clear:
        problems.append("a colour clear does not say it clears colour")
    if (
        "VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,\n               rangeCount, pRanges);"
        not in clear
    ):
        problems.append("a depth and stencil clear does not say it clears depth and stencil")
    return problems


def PLACEMENT_MUTANTS(
    view: str, clear: str, init: str, block: str, check: str
) -> dict[str, tuple[str, str]]:
    return {
        "the image view holds no range": (view.replace(block, "", 1), clear),
        "the image view holds its range after the runtime": (
            view.replace(block, "", 1).replace(init, init + "\n" + block, 1),
            clear,
        ),
        "the image view fails with another error": (
            view.replace("VK_ERROR_VALIDATION_FAILED_EXT,", "VK_ERROR_FORMAT_NOT_SUPPORTED,", 1),
            clear,
        ),
        "the clear holds no range": (view, clear.replace(check, "", 1)),
        "the clear walks a loop before it": (
            view,
            clear.replace(check, "for (uint32_t r = 0; r < range_count; r++) {}\n   " + check, 1),
        ),
        "a colour clear clears depth": (
            view,
            clear.replace(
                "VK_IMAGE_ASPECT_COLOR_BIT, rangeCount, pRanges);",
                "VK_IMAGE_ASPECT_DEPTH_BIT, rangeCount, pRanges);",
                1,
            ),
        ),
        "a depth clear clears colour": (
            view,
            clear.replace(
                "VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,\n               rangeCount, pRanges);",
                "VK_IMAGE_ASPECT_COLOR_BIT,\n               rangeCount, pRanges);",
                1,
            ),
        ),
    }


class ImageRangeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.patch = shared.PATCH.read_text()
        cls.sources = Sources(cls.patch)

    def test_the_ranges_inside_the_image_are_taken_and_no_other(self) -> None:
        result = run_model(self.sources)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(result.stdout.startswith("OK "), result.stdout)

    def test_the_header_is_tested_by_the_pure_test(self) -> None:
        result = run_pure(self.sources)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_the_view_and_the_clear_hold_a_range_before_anything_reads_it(self) -> None:
        view = marked(self.patch, BASE + "kk_image_view.c")
        clear = marked(self.patch, BASE + "kk_cmd_clear.c")
        self.assertEqual(placement_problems(view, clear), [])

    def test_every_misplaced_check_is_noticed(self) -> None:
        view = marked(self.patch, BASE + "kk_image_view.c")
        clear = marked(self.patch, BASE + "kk_cmd_clear.c")
        init = "vk_image_view_init(&dev->vk, &view->vk, pCreateInfo);"
        start = view.index("   if (!kk_image_subresource_valid(image, pCreateInfo->viewType,")
        block = view[start : view.index(init)]
        check = (
            "   if (!clear_ranges_valid(cmd, image, clears, range_count, ranges))\n      return;\n"
        )
        for name, (a, b) in PLACEMENT_MUTANTS(view, clear, init, block, check).items():
            with self.subTest(mutant=name):
                self.assertNotEqual(placement_problems(a, b), [], f"{name} was not detected")

    def test_every_break_of_the_header_is_noticed(self) -> None:
        for name, (old, _new) in HEADER_MUTANTS.items():
            with self.subTest(mutant=name):
                self.assertEqual(self.sources.header.count(old), 1, "the mutant does not apply")

        def run(item):
            name, (old, new) = item
            return name, run_pure(self.sources.mutate("header", old, new))

        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            for name, result in pool.map(run, HEADER_MUTANTS.items()):
                with self.subTest(mutant=name):
                    self.assertNotEqual(result.returncode, 0, f"{name} was not detected")

    def test_every_break_of_the_check_is_noticed(self) -> None:
        for name, (old, _new) in MODEL_MUTANTS.items():
            with self.subTest(mutant=name):
                self.assertEqual(
                    self.sources.functions.count(old), 1, f"the mutant does not apply: {old!r}"
                )

        def run(item):
            name, (old, new) = item
            try:
                return name, run_model(self.sources.mutate("functions", old, new))
            except AssertionError as error:
                return name, error

        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            for name, result in pool.map(run, MODEL_MUTANTS.items()):
                with self.subTest(mutant=name):
                    self.assertNotIsInstance(
                        result, AssertionError, f"{name} does not build: {result}"
                    )
                    self.assertNotEqual(result.returncode, 0, f"{name} was not detected")


if __name__ == "__main__":
    unittest.main()
