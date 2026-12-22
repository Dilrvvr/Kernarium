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
      else if (view_type == VK_IMAGE_VIEW_TYPE_3D)
         layers = remaining = 1; /* the whole level, as one layer, from the first */
   }
   return wide_range(layers, remaining, r->baseArrayLayer, r->layerCount, r->layerCount == ~0u);
}

/* What a view takes of its counts, a copy takes of its buffer, and a copy into a compressed level takes
 * of its extent, written the other way round. */
static bool counts_rule(int kind, bool is_3d, bool block, uint32_t levels, uint32_t layers)
{
   if (levels < 1 || layers < 1)
      return false;
   if (kind == KK_VIEW_PLAIN && layers > 1)
      return false;
   if (is_3d && kind == KK_VIEW_3D && layers > 1)
      return false;
   if (block && levels > 1)
      return false;
   if (is_3d && kind != KK_VIEW_3D && levels > 1)
      return false;
   return true;
}

static unsigned long long checked, accepted, refused;
static unsigned failures;

static void row(const char *what, unsigned long long a, unsigned long long b, unsigned long long c, bool want,
                bool got)
{
   checked++;
   accepted += want;
   refused += !want;
   if (want != got && failures++ < 10)
      fprintf(stderr, "%s %llu %llu %llu: want %d got %d\n", what, a, b, c, want, got);
}

static void header_rows(void)
{
   const uint32_t counts[] = {0, 1, 2, 3, 6, 7, 0xffffffffu};
   for (int kind = 0; kind < 4; kind++)
      for (int is_3d = 0; is_3d < 2; is_3d++)
         for (int block = 0; block < 2; block++)
            for (size_t l = 0; l < 7; l++)
               for (size_t y = 0; y < 7; y++)
                  row("view counts", kind * 4 + is_3d * 2 + block, counts[l], counts[y],
                      counts_rule(kind, is_3d, block, counts[l], counts[y]),
                      kk_image_view_counts_valid((enum kk_view_kind)kind, is_3d, block, counts[l], counts[y]));

   const uint32_t texels[] = {0, 1, 2, 3, 4, 6, 8, 12, 16};
   const uint64_t offsets[] = {0, 1, 2, 3, 4, 5, 6, 8, 12, 15, 16, 17, 24, 0x7fffffffull, 0xffffffffull,
                               0x100000000ull, 0x8000000000000000ull, 0xffffffffffffffffull};
   const uint64_t strides[] = {0, 1, 2, 3, 4, 8, 12, 16, 17, 4ull * 16384, 4ull * 16384 + 4, 4ull * 16384 - 4,
                               8ull * 2048, 16ull * 32768, 0xfffffffcull, 0x100000000ull,
                               0xffffffffffffffffull};
   const uint32_t widths[] = {1, 2048, 16384, 32768};
   for (size_t t = 0; t < 9; t++) {
      for (size_t o = 0; o < sizeof(offsets) / sizeof(offsets[0]); o++)
         row("buffer offset", texels[t], offsets[o], 0,
             texels[t] != 0 && (wide)offsets[o] % texels[t] == 0,
             kk_buffer_image_offset_valid(offsets[o], texels[t]));
      for (size_t r = 0; r < sizeof(strides) / sizeof(strides[0]); r++)
         for (size_t w = 0; w < 4; w++)
            row("buffer row", texels[t], strides[r], widths[w],
                texels[t] != 0 && (wide)strides[r] % texels[t] == 0 &&
                   (wide)strides[r] <= (wide)texels[t] * widths[w],
                kk_buffer_image_stride_valid(strides[r], texels[t], widths[w]));
   }

   const uint32_t origins[] = {0, 1, 3, 4, 15, 16, 17, 0xffffffffu};
   const uint32_t extents[] = {0, 1, 2, 4, 16, 0xffffffffu};
   const uint32_t sizes[] = {1, 2, 3, 4, 16};
   for (size_t a = 0; a < 8; a++)
      for (size_t e = 0; e < 6; e++)
         for (size_t z = 0; z < 5; z++) {
            wide want = origins[a] >= sizes[z] ? 0 : (wide)sizes[z] - origins[a];
            if ((wide)extents[e] < want)
               want = extents[e];
            checked++;
            const uint32_t got = kk_image_clamp_extent(origins[a], extents[e], sizes[z]);
            if (got != want && failures++ < 10)
               fprintf(stderr, "clamp %u %u %u: want %d got %u\n", origins[a], extents[e], sizes[z], (int)want, got);
         }

   /* A level's size, whatever the level: never zero, never a shift by a word or more. */
   for (uint32_t size = 1; size < 70000; size = size * 3 + 1)
      for (uint32_t level = 0; level < 70; level++) {
         wide want = level >= 64 ? 0 : (wide)size >> level;
         if (want < 1)
            want = 1;
         checked++;
         if (kk_image_level_size(size, level) != want && failures++ < 10)
            fprintf(stderr, "level size %u %u\n", size, level);
      }
   for (uint32_t level = 0xfffffff0u; level != 0u; level++)
      if (kk_image_level_size(0xffffffffu, level) != 1u && failures++ < 10)
         fprintf(stderr, "level size of %u\n", level);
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
   header_rows();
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


META_HARNESS = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define VK_IMAGE_TYPE_1D 0
#define VK_IMAGE_TYPE_2D 1
#define VK_IMAGE_TYPE_3D 2
#define VK_IMAGE_ASPECT_COLOR_BIT 0x1u
#define VK_IMAGE_ASPECT_DEPTH_BIT 0x2u
#define VK_IMAGE_ASPECT_STENCIL_BIT 0x4u
#define VK_IMAGE_ASPECT_PLANE_0_BIT 0x10u
#define VK_IMAGE_ASPECT_PLANE_1_BIT 0x20u
#define VK_ERROR_VALIDATION_FAILED_EXT (-1000011001)
#define VK_PIPELINE_BIND_POINT_GRAPHICS 0
#define VKAPI_ATTR
#define VKAPI_CALL
typedef uint32_t VkImageAspectFlags;
typedef int VkResult;
typedef int VkImageType;
typedef int VkPipelineBindPoint;
typedef void *VkImage;
typedef struct { int32_t x, y, z; } VkOffset3D;
typedef struct { uint32_t width, height, depth; } VkExtent3D;
typedef struct { VkImageAspectFlags aspectMask; uint32_t mipLevel, baseArrayLayer, layerCount; } VkImageSubresourceLayers;
typedef struct {
   VkImageSubresourceLayers srcSubresource;
   VkOffset3D srcOffsets[2];
   VkImageSubresourceLayers dstSubresource;
   VkOffset3D dstOffsets[2];
} VkImageBlit2;
typedef struct {
   VkImageSubresourceLayers srcSubresource;
   VkOffset3D srcOffset;
   VkImageSubresourceLayers dstSubresource;
   VkOffset3D dstOffset;
   VkExtent3D extent;
} VkImageResolve2;
typedef struct { VkImage srcImage, dstImage; uint32_t regionCount; const VkImageBlit2 *pRegions; } VkBlitImageInfo2;
typedef struct { VkImage srcImage, dstImage; uint32_t regionCount; const VkImageResolve2 *pRegions; } VkResolveImageInfo2;

struct vk_image {
   VkImageType image_type;
   VkImageAspectFlags aspects;
   uint32_t mip_levels, array_layers;
   VkExtent3D extent;
};
struct kk_image { struct vk_image vk; };
struct vk_command_buffer { int errors; VkResult error; };
struct vk_meta_device { int unused; };
struct kk_device { struct vk_meta_device meta; };
struct kk_cmd_buffer { struct vk_command_buffer vk; struct kk_device *dev; };
typedef struct kk_cmd_buffer *VkCommandBuffer;
struct kk_meta_save { int unused; };

#define VK_FROM_HANDLE(type, name, handle) struct type *name = (struct type *)(handle)

static void vk_command_buffer_set_error(struct vk_command_buffer *cmd, VkResult error)
{
   cmd->errors++;
   cmd->error = error;
}
static struct kk_device *kk_cmd_buffer_device(struct kk_cmd_buffer *cmd) { return cmd->dev; }

static bool note_ok = true;
static int note_calls, begins, ends;
static bool kk_cmd_note_image_memory(struct kk_cmd_buffer *cmd, const struct kk_image *image)
{
   (void)cmd;
   (void)image;
   note_calls++;
   return note_ok;
}
static void kk_meta_begin(struct kk_cmd_buffer *cmd, struct kk_meta_save *save, VkPipelineBindPoint point,
                          const char *label)
{
   (void)cmd; (void)save; (void)point; (void)label;
   begins++;
}
static void kk_meta_end(struct kk_cmd_buffer *cmd, struct kk_meta_save *save, VkPipelineBindPoint point)
{
   (void)cmd; (void)save; (void)point;
   ends++;
}

struct run { const void *first; uint32_t count; };
static struct run runs[64];
static unsigned run_count;
static void vk_meta_blit_image2(struct vk_command_buffer *cmd, struct vk_meta_device *meta, const VkBlitImageInfo2 *info)
{
   (void)cmd; (void)meta;
   runs[run_count++] = (struct run){info->pRegions, info->regionCount};
}
static void vk_meta_resolve_image2(struct vk_command_buffer *cmd, struct vk_meta_device *meta,
                                   const VkResolveImageInfo2 *info)
{
   (void)cmd; (void)meta;
   runs[run_count++] = (struct run){info->pRegions, info->regionCount};
}

@HEADER@

@FUNCTIONS@

typedef __int128 wide;

static wide level_of(uint32_t size, uint32_t level)
{
   wide n = level >= 64 ? 0 : (wide)size >> level;
   return n < 1 ? 1 : n;
}
static bool span(wide a, wide b, wide size) { return a >= 0 && b >= 0 && a <= size && b <= size; }
static bool box(wide offset, wide extent, wide size) { return offset >= 0 && extent >= 0 && offset + extent <= size; }
static bool layers_rule(const struct kk_image *image, const VkImageSubresourceLayers *sub)
{
   const uint32_t a = sub->aspectMask;
   if (a == 0 || (a & ~7u) || (a & ~image->vk.aspects))
      return false;
   if (sub->mipLevel >= image->vk.mip_levels)
      return false;
   const wide limit = image->vk.array_layers;
   wide count = sub->layerCount;
   if (sub->layerCount == ~0u)
      count = limit - sub->baseArrayLayer;
   return sub->baseArrayLayer < limit && count >= 1 && sub->baseArrayLayer + count <= limit;
}

/* A blit region, the other way round, in the numbers of Vulkan. */
static bool blit_side(const struct kk_image *image, const VkImageSubresourceLayers *sub, const VkOffset3D o[2])
{
   if (!layers_rule(image, sub))
      return false;
   const wide w = level_of(image->vk.extent.width, sub->mipLevel);
   const wide h = level_of(image->vk.extent.height, sub->mipLevel);
   const wide d = level_of(image->vk.extent.depth, sub->mipLevel);
   if (!span(o[0].x, o[1].x, w) || !span(o[0].y, o[1].y, h))
      return false;
   return image->vk.image_type != VK_IMAGE_TYPE_3D || span(o[0].z, o[1].z, d);
}
/* Only the box written to needs a texel. */
static bool blit_rule(const struct kk_image *src, const struct kk_image *dst, const VkImageBlit2 *r)
{
   const VkOffset3D *o = r->dstOffsets;
   return r->srcSubresource.aspectMask == r->dstSubresource.aspectMask &&
          blit_side(src, &r->srcSubresource, r->srcOffsets) && blit_side(dst, &r->dstSubresource, o) &&
          o[0].x != o[1].x && o[0].y != o[1].y && (dst->vk.image_type != VK_IMAGE_TYPE_3D || o[0].z != o[1].z);
}
static bool resolve_rule(const struct kk_image *src, const struct kk_image *dst, const VkImageResolve2 *r)
{
   if (src->vk.image_type == VK_IMAGE_TYPE_3D || r->srcSubresource.aspectMask != r->dstSubresource.aspectMask)
      return false;
   if (!layers_rule(src, &r->srcSubresource) || !layers_rule(dst, &r->dstSubresource))
      return false;
   const uint32_t sm = r->srcSubresource.mipLevel, dm = r->dstSubresource.mipLevel;
   if (!box(r->srcOffset.x, r->extent.width, level_of(src->vk.extent.width, sm)) ||
       !box(r->srcOffset.y, r->extent.height, level_of(src->vk.extent.height, sm)) ||
       !box(r->dstOffset.x, r->extent.width, level_of(dst->vk.extent.width, dm)) ||
       !box(r->dstOffset.y, r->extent.height, level_of(dst->vk.extent.height, dm)))
      return false;
   /* A width or height of 0 writes nothing; the slices of a 3D image are written
    * whatever the depth, which is therefore held to one at least. */
   return dst->vk.image_type != VK_IMAGE_TYPE_3D ||
          (r->extent.depth >= 1 && box(r->dstOffset.z, r->extent.depth, level_of(dst->vk.extent.depth, dm)));
}

static const struct kk_image images[] = {
   {{VK_IMAGE_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 5, 2, {16, 16, 1}}},
   {{VK_IMAGE_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, {1, 1, 1}}},
   {{VK_IMAGE_TYPE_1D, VK_IMAGE_ASPECT_COLOR_BIT, 4, 3, {8, 1, 1}}},
   {{VK_IMAGE_TYPE_3D, VK_IMAGE_ASPECT_COLOR_BIT, 4, 1, {16, 16, 8}}},
   {{VK_IMAGE_TYPE_3D, VK_IMAGE_ASPECT_COLOR_BIT, 3, 1, {8, 8, 5}}},
   {{VK_IMAGE_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 3, 4, {16, 8, 1}}},
   {{VK_IMAGE_TYPE_2D, VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT, 2, 1, {16, 16, 1}}},
   {{VK_IMAGE_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 6, 3, {33, 17, 1}}},
};
#define IMAGES (sizeof(images) / sizeof(images[0]))

static uint64_t state = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void)
{
   state = state * 6364136223846793005ull + 1442695040888963407ull;
   return (uint32_t)(state >> 33);
}

/* A number at an edge of a limit, or inside it. */
static int32_t edge_offset(uint32_t size)
{
   const int32_t list[] = {-1, 0, 1, (int32_t)size / 2, (int32_t)size - 1, (int32_t)size, (int32_t)size + 1,
                           INT32_MIN, INT32_MAX, -7, 99};
   return list[rnd() % 11];
}
static uint32_t edge_count(uint32_t n)
{
   const uint32_t list[] = {0, 1, 2, n - 1, n, n + 1, 31, 32, 33, 0x7fffffffu, 0xfffffffeu, 0xffffffffu};
   return list[rnd() % 12];
}
static uint32_t pick_aspects(const struct kk_image *image)
{
   const uint32_t list[] = {image->vk.aspects, image->vk.aspects, image->vk.aspects, VK_IMAGE_ASPECT_COLOR_BIT,
                            VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_ASPECT_STENCIL_BIT,
                            VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, VK_IMAGE_ASPECT_PLANE_0_BIT,
                            0, 0xffffffffu};
   return list[rnd() % 10];
}

/* A region that is right for the two images, and then one or two of its numbers at an edge. */
static void make_side(const struct kk_image *image, VkImageSubresourceLayers *sub, VkOffset3D o[2], bool break_it)
{
   sub->aspectMask = image->vk.aspects & 7u ? image->vk.aspects & 7u : VK_IMAGE_ASPECT_COLOR_BIT;
   sub->mipLevel = rnd() % image->vk.mip_levels;
   sub->baseArrayLayer = 0;
   sub->layerCount = 1;
   const uint32_t w = level_of(image->vk.extent.width, sub->mipLevel);
   const uint32_t h = level_of(image->vk.extent.height, sub->mipLevel);
   const uint32_t d = level_of(image->vk.extent.depth, sub->mipLevel);
   o[0] = (VkOffset3D){0, 0, 0};
   o[1] = (VkOffset3D){(int32_t)w, (int32_t)h, (int32_t)d};
   if (rnd() % 3 == 0) {
      o[0].x = (int32_t)(rnd() % w);
      o[1].x = (int32_t)(rnd() % w) + 1;
   }
   if (rnd() % 3 == 0) {
      int32_t t = o[0].y;
      o[0].y = o[1].y;
      o[1].y = t;
   }
   if (!break_it)
      return;
   for (int k = 0; k < 1 + (int)(rnd() % 2); k++)
      switch (rnd() % 12) {
      case 0: sub->aspectMask = pick_aspects(image); break;
      case 1: sub->mipLevel = edge_count(image->vk.mip_levels); break;
      case 2: sub->baseArrayLayer = edge_count(image->vk.array_layers); break;
      case 3: sub->layerCount = edge_count(image->vk.array_layers); break;
      case 4: o[0].x = edge_offset(w); break;
      case 5: o[1].x = edge_offset(w); break;
      case 6: o[0].y = edge_offset(h); break;
      case 7: o[1].y = edge_offset(h); break;
      case 8: o[0].z = edge_offset(d); break;
      case 9: o[1].z = edge_offset(d); break;
      case 10: o[1].x = o[0].x; break;
      default: o[1].y = o[0].y; break;
      }
}

static unsigned failures;
static unsigned long long checked, accepted, refused;

static void fail(const char *what, unsigned n)
{
   if (failures++ < 10)
      fprintf(stderr, "%s (history %u)\n", what, n);
}

int main(void)
{
   for (unsigned n = 0; n < 300000; n++) {
      const struct kk_image *src = &images[rnd() % IMAGES], *dst = &images[rnd() % IMAGES];
      struct kk_device dev = {{0}};
      struct kk_cmd_buffer cmd = {{0, 0}, &dev};
      const bool is_blit = n % 2 == 0;
      const uint32_t regions = rnd() % 7;
      VkImageBlit2 blits[8];
      VkImageResolve2 resolves[8];
      bool valid[8];
      for (uint32_t i = 0; i < regions; i++) {
         const bool brk = rnd() % 3 != 0;
         if (is_blit) {
            VkImageBlit2 *b = &blits[i];
            memset(b, 0, sizeof(*b));
            make_side(src, &b->srcSubresource, b->srcOffsets, brk);
            make_side(dst, &b->dstSubresource, b->dstOffsets, brk);
            if (rnd() % 4 != 0)
               b->dstSubresource.aspectMask = b->srcSubresource.aspectMask;
            valid[i] = blit_rule(src, dst, b);
         } else {
            VkImageResolve2 *r = &resolves[i];
            memset(r, 0, sizeof(*r));
            VkOffset3D so[2], d[2];
            make_side(src, &r->srcSubresource, so, brk);
            make_side(dst, &r->dstSubresource, d, brk);
            if (rnd() % 4 != 0)
               r->dstSubresource.aspectMask = r->srcSubresource.aspectMask;
            r->srcOffset = so[0];
            r->dstOffset = d[0];
            const uint32_t pick[] = {1, 2, 5, 8, 16, 0, 0xffffffffu, 17};
            r->extent = (VkExtent3D){(uint32_t)(rnd() % 3 ? (uint32_t)(so[1].x > 0 ? so[1].x : 1) : pick[rnd() % 8]),
                                     (uint32_t)(rnd() % 3 ? (uint32_t)(so[1].y > 0 ? so[1].y : 1) : pick[rnd() % 8]),
                                     (uint32_t)(rnd() % 3 ? (uint32_t)(d[1].z > 0 ? d[1].z : 1) : pick[rnd() % 8])};
            valid[i] = resolve_rule(src, dst, r);
         }
         checked++;
         accepted += valid[i];
         refused += !valid[i];
      }

      /* The runs the runtime must get: the valid regions, in order, in the longest runs. */
      note_ok = rnd() % 16 != 0;
      const bool null_src = rnd() % 32 == 0, null_dst = !null_src && rnd() % 32 == 0;
      const bool null_image = null_src || null_dst;
      note_calls = begins = ends = 0;
      run_count = 0;
      const void *first = is_blit ? (const void *)blits : (const void *)resolves;
      const size_t stride = is_blit ? sizeof(VkImageBlit2) : sizeof(VkImageResolve2);
      if (is_blit) {
         VkBlitImageInfo2 info = {null_src ? NULL : (VkImage)src, null_dst ? NULL : (VkImage)dst, regions, blits};
         kk_CmdBlitImage2(&cmd, &info);
      } else {
         VkResolveImageInfo2 info = {null_src ? NULL : (VkImage)src, null_dst ? NULL : (VkImage)dst, regions,
                                     resolves};
         kk_CmdResolveImage2(&cmd, &info);
      }

      if (null_image) {
         if (cmd.vk.errors != 1 || cmd.vk.error != VK_ERROR_VALIDATION_FAILED_EXT || run_count || begins)
            fail("a missing image does not fail the command buffer once and run nothing", n);
         continue;
      }
      if (note_calls != (note_ok ? 2 : 1))
         fail("the memory of both images is not noted, or noted after a refusal", n);
      if (!note_ok) {
         if (run_count || begins || ends)
            fail("a blit or a resolve runs after memory was refused", n);
         continue;
      }
      if (begins != 1 || ends != 1)
         fail("the meta state is not begun and ended once", n);
      unsigned expect_runs = 0, expect_errors = 0;
      /* A resolve leaves out a region of no width or height, which draws nothing. */
      bool empty[8] = {false};
      for (uint32_t i = 0; !is_blit && i < regions; i++)
         empty[i] = !resolves[i].extent.width || !resolves[i].extent.height;
      for (uint32_t i = 0; i < regions;) {
         if (!valid[i]) {
            expect_errors++;
            i++;
            continue;
         }
         if (empty[i]) {
            i++;
            continue;
         }
         uint32_t len = 1;
         while (i + len < regions && valid[i + len] && !empty[i + len])
            len++;
         if (run_count <= expect_runs || runs[expect_runs].first != (const char *)first + i * stride ||
             runs[expect_runs].count != len)
            fail("the valid regions do not go to the runtime in runs", n);
         expect_runs++;
         i += len;
      }
      if (run_count != expect_runs)
         fail("a run too many or too few", n);
      if (cmd.vk.errors != (int)expect_errors || (expect_errors && cmd.vk.error != VK_ERROR_VALIDATION_FAILED_EXT))
         fail("a region that fails does not fail the command buffer once", n);
   }
   if (failures) {
      fprintf(stderr, "%u failures in %llu regions\n", failures, checked);
      return 1;
   }
   if (accepted < 1000 || refused < 1000) {
      fprintf(stderr, "the rows accept %llu and refuse %llu\n", accepted, refused);
      return 1;
   }
   printf("OK %llu regions: %llu accepted, %llu refused\n", checked, accepted, refused);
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


def meta_functions(patch: str) -> str:
    """The checks of a blit and a resolve and their entry points, as the series leaves them."""
    text = marked(patch, BASE + "kk_cmd_meta.c")
    parts = [
        whole_function(text, name)
        for name in (
            "kk_image_dims_of",
            "kk_blit_region_valid",
            "kk_resolve_region_valid",
            "kk_resolve_region_empty",
            "kk_CmdBlitImage2",
        )
    ]
    # The patch changes the body of the resolve and leaves its two first lines as the context of a hunk.
    head = "                    const VkResolveImageInfo2 *pResolveImageInfo)\n{"
    start = text.index(head)
    resolve = text[start : text.index("\n}\n", start) + 3]
    if HUNK in resolve:
        raise AssertionError("the patch leaves kk_CmdResolveImage2() in pieces")
    parts.append(
        "VKAPI_ATTR void VKAPI_CALL\nkk_CmdResolveImage2(VkCommandBuffer commandBuffer,\n" + resolve
    )
    return "\n".join(parts)


class Sources:
    """The header and the functions of the checks, as the series leaves them."""

    def __init__(
        self,
        patch: str,
        header: str | None = None,
        functions: str | None = None,
        meta: str | None = None,
    ) -> None:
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
        self.meta = meta if meta is not None else meta_functions(patch)

    def mutate(self, where: str, old: str, new: str, scope: str | None = None) -> Sources:
        """One break: `old` occurs once in the text (or, with a scope, once after the scope's first line)."""
        text = {"header": self.header, "functions": self.functions, "meta": self.meta}[where]
        if scope is None:
            if text.count(old) != 1:
                raise AssertionError(
                    f"the mutant text occurs {text.count(old)} times in the {where}: {old!r}"
                )
            text = text.replace(old, new)
        else:
            at = text.index(scope)
            end = text.find("\nVKAPI_ATTR", at + 1)
            end = len(text) if end < 0 else end
            if old not in text[at:end]:
                raise AssertionError(f"the mutant text is not in {scope}: {old!r}")
            text = text[:at] + text[at:end].replace(old, new, 1) + text[end:]
        return Sources(
            self.patch,
            text if where == "header" else self.header,
            text if where == "functions" else self.functions,
            text if where == "meta" else self.meta,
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


def run_meta(sources: Sources) -> subprocess.CompletedProcess[str]:
    program = META_HARNESS.replace("@HEADER@", sources.header).replace("@FUNCTIONS@", sources.meta)
    with tempfile.TemporaryDirectory(prefix="image-meta-") as directory:
        path = Path(directory) / "meta.c"
        binary = Path(directory) / "meta"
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
            [
                compiler(),
                "-std=gnu11",
                "-O1",
                "-Wall",
                "-Werror",
                "-Wno-unused-variable",
                str(path),
                "-o",
                str(binary),
            ],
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
    "a view of no level or no layer": (
        "   if (level_count == 0 || layer_count == 0)\n      return false;\n",
        "",
    ),
    "a plain view of several layers": (
        "   if (kind == KK_VIEW_PLAIN && layer_count != 1)\n      return false;\n",
        "",
    ),
    "a 3D view of a 3D image of several layers": (
        "   if (kind == KK_VIEW_3D && image_3d && layer_count != 1)\n      return false;\n",
        "",
    ),
    "a block-texel view of several levels": (
        "   if (block_texel && level_count != 1)\n      return false;\n",
        "",
    ),
    "a 2D view of a 3D image of several levels": (
        "   if (image_3d && kind != KK_VIEW_3D && level_count != 1)\n      return false;\n",
        "",
    ),
    "a level shifted by a word or more": (
        "   if (level >= 32u)\n      return 1u;\n",
        "",
    ),
    "a level of no texel": ("   return n != 0u ? n : 1u;", "   return n;"),
    "a level past the image's holds a blit": (
        "   if (mip >= 32u || mip >= image->mip_levels)",
        "   if (mip >= 32u)",
    ),
    "a plane is an aspect of a blit": (
        "   if ((aspects & ~KK_TRANSFER_ASPECTS) != 0 ||\n       !kk_image_aspects_valid(image->aspects, aspects))",
        "   if (!kk_image_aspects_valid(image->aspects, aspects))",
    ),
    "a flat box written to in x": (" && to->x0 != to->x1 &&\n", " &&\n"),
    "a flat box written to in y": ("to->y0 != to->y1 && ", ""),
    "a flat box written to in z": (" && (!dst->is_3d || to->z0 != to->z1)", ""),
    "the z of a 2D box written to is held flat": (
        "(!dst->is_3d || to->z0 != to->z1)",
        "to->z0 != to->z1",
    ),
    "a flat box read from is refused": (
        "kk_image_blit_side_valid(dst, to) && to->x0 != to->x1 &&",
        "kk_image_blit_side_valid(dst, to) && to->x0 != to->x1 && from->x0 != from->x1 &&",
    ),
    "a span one past the end": ("(uint32_t)a <= size &&", "(uint32_t)a <= size + 1 &&"),
    "a span whose far end is not held": (
        "(uint32_t)a <= size && (uint32_t)b <= size;",
        "(uint32_t)a <= size;",
    ),
    "a box of no texel is refused": (
        "return offset >= 0 && (uint64_t)offset + extent <= size;",
        "return offset >= 0 && extent != 0 && (uint64_t)offset + extent <= size;",
    ),
    "a resolve of no slice of a 3D image": ("(r->depth != 0 &&\n", "(true &&\n"),
    "a box one past the end": (
        "(uint64_t)offset + extent <= size;",
        "(uint64_t)offset + extent <= (uint64_t)size + 1;",
    ),
    "a box whose sum wraps": (
        "(uint64_t)offset + extent <= size;",
        "(uint32_t)((uint32_t)offset + extent) <= size;",
    ),
    "the z of a 2D image is read": (
        "(!image->is_3d || kk_image_span_valid(side->z0, side->z1, depth));",
        "kk_image_span_valid(side->z0, side->z1, depth);",
    ),
    "the z of a 3D image is not read": (
        "const uint32_t depth = kk_image_level_size(image->depth, side->mip);\n"
        "   /* The slices of a 3D image are the z of its offsets, and the layers of the\n"
        "    * others are named by the subresource: the z of those is not read. */\n"
        "   return kk_image_span_valid(side->x0, side->x1, width) &&\n"
        "          kk_image_span_valid(side->y0, side->y1, height) &&\n"
        "          (!image->is_3d || kk_image_span_valid(side->z0, side->z1, depth));",
        "return kk_image_span_valid(side->x0, side->x1, width) &&\n"
        "          kk_image_span_valid(side->y0, side->y1, height);",
    ),
    "the depth of a level is the image's": (
        "const uint32_t depth = kk_image_level_size(image->depth, side->mip);",
        "const uint32_t depth = image->depth;",
    ),
    "the width of a level is the image's": (
        "const uint32_t width = kk_image_level_size(image->width, side->mip);",
        "const uint32_t width = image->width;",
    ),
    "a blit between other aspects": (
        "   return from->aspects == to->aspects &&\n          kk_image_blit_side_valid(src, from) &&",
        "   return kk_image_blit_side_valid(src, from) &&",
    ),
    "a resolve of a 3D image": (
        "   if (src->is_3d || r->src_aspects != r->dst_aspects ||",
        "   if (r->src_aspects != r->dst_aspects ||",
    ),
    "a resolve between other aspects": (
        "   if (src->is_3d || r->src_aspects != r->dst_aspects ||",
        "   if (src->is_3d ||",
    ),
    "the slices of a 3D resolve are not held": (
        "   return !dst->is_3d ||\n          (",
        "   return true ||\n          (",
    ),
    "the depth of a 2D resolve is held": (
        "   return !dst->is_3d ||\n          (",
        "   return false ||\n          (",
    ),
    "the box of a resolve is held to the source's width": (
        "kk_image_level_size(dst->width, r->dst_mip)",
        "kk_image_level_size(src->width, r->dst_mip)",
    ),
    "the box of a resolve is held to the destination's level": (
        "kk_image_level_size(src->width, r->src_mip)",
        "kk_image_level_size(src->width, r->dst_mip)",
    ),
    "an offset in the buffer that is no texel": (
        "return texel_B != 0 && offset_B % texel_B == 0;",
        "return texel_B != 0;",
    ),
    "a row that is no whole texels": (
        "row_stride_B % texel_B == 0 &&\n          ",
        "",
    ),
    "a row as long as a word": (
        "row_stride_B <= (uint64_t)texel_B * max_width;",
        "true;",
    ),
    "a row one texel too long": (
        "<= (uint64_t)texel_B * max_width;",
        "<= (uint64_t)texel_B * (max_width + 1);",
    ),
    "a block past the edge is not clamped": (
        "return extent < room ? extent : room;",
        "return extent;",
    ),
    "a block clamped to one less": (
        "return extent < room ? extent : room;",
        "return extent < room ? extent : room - 1u;",
    ),
    "an origin past the edge": (
        "   if (origin >= level_size)\n      return 0u;\n",
        "",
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
        "   if (!kk_image_range_resolve(vk->mip_levels, vk->mip_levels,\n                               range->baseMipLevel, range->levelCount, NULL))\n      return false;\n\n   uint32_t layers = vk->array_layers;\n   uint32_t layers_remaining = vk->array_layers;\n   if (vk->image_type == VK_IMAGE_TYPE_3D) {\n      layers = vk_image_mip_level_extent(vk, range->baseMipLevel).depth;\n",
        "   uint32_t layers = vk->array_layers;\n   uint32_t layers_remaining = vk->array_layers;\n   if (vk->image_type == VK_IMAGE_TYPE_3D) {\n      layers = vk_image_mip_level_extent(vk, range->baseMipLevel).depth;\n      if (!kk_image_range_resolve(vk->mip_levels, vk->mip_levels,\n                                  range->baseMipLevel, range->levelCount, NULL))\n         return false;\n",
    ),
    "a 3D view of a 3D image counts its slices": (
        "      else if (view_type == VK_IMAGE_VIEW_TYPE_3D)\n         layers = layers_remaining = 1;\n",
        "",
    ),
    "a 3D view of a 3D image is two layers": (
        "         layers = layers_remaining = 1;\n",
        "         layers = layers_remaining = 2;\n",
    ),
    "a 2D view of a 3D image is one layer of the rest": (
        "      else if (view_type == VK_IMAGE_VIEW_TYPE_3D)\n         layers = layers_remaining = 1;\n",
        "      else if (view_type == VK_IMAGE_VIEW_TYPE_2D_ARRAY)\n         layers = layers_remaining = 1;\n",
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


def meta_mutants() -> dict[str, tuple[str, str, str]]:
    """Breaks of the blit's and the resolve's mapping and run loop: (scope, old, new)."""
    result: dict[str, tuple[str, str, str]] = {
        "a blit's mip level is the source's": (
            "kk_blit_region_valid(",
            "      .mip = r->dstSubresource.mipLevel,",
            "      .mip = r->srcSubresource.mipLevel,",
        ),
        "a blit's layers are the source's": (
            "kk_blit_region_valid(",
            "\n      .layer_count = r->dstSubresource.layerCount,",
            "\n      .layer_count = r->srcSubresource.layerCount,",
        ),
        "a blit's aspects are the source's": (
            "kk_blit_region_valid(",
            "      .aspects = r->dstSubresource.aspectMask,",
            "      .aspects = r->srcSubresource.aspectMask,",
        ),
        "a blit's destination y starts where it ends": (
            "kk_blit_region_valid(",
            ".y0 = r->dstOffsets[0].y",
            ".y0 = r->dstOffsets[1].y",
        ),
        "a blit's source z ends where it starts": (
            "kk_blit_region_valid(",
            ".z1 = r->srcOffsets[1].z",
            ".z1 = r->srcOffsets[0].z",
        ),
        "a resolve's destination x is the source's": (
            "kk_resolve_region_valid(",
            ".dst_x = r->dstOffset.x,",
            ".dst_x = r->srcOffset.x,",
        ),
        "a resolve's depth is its width": (
            "kk_resolve_region_valid(",
            ".depth = r->extent.depth,",
            ".depth = r->extent.width,",
        ),
        "a resolve's destination slice is its source row": (
            "kk_resolve_region_valid(",
            ".dst_z = r->dstOffset.z,",
            ".dst_z = r->srcOffset.y,",
        ),
        "an image's width is its height": (
            "kk_image_dims_of(",
            ".width = image->vk.extent.width,",
            ".width = image->vk.extent.height,",
        ),
        "an image is never 3D": (
            "kk_image_dims_of(",
            ".is_3d = image->vk.image_type == VK_IMAGE_TYPE_3D,",
            ".is_3d = false,",
        ),
        "an image's levels are its layers": (
            "kk_image_dims_of(",
            ".mip_levels = image->vk.mip_levels,",
            ".mip_levels = image->vk.array_layers,",
        ),
        "a region of no height is not empty": (
            "kk_resolve_region_empty(",
            "region->extent.width == 0 || region->extent.height == 0",
            "region->extent.width == 0",
        ),
        "a region of no width is not empty": (
            "kk_resolve_region_empty(",
            "region->extent.width == 0 || region->extent.height == 0",
            "region->extent.height == 0",
        ),
        "a resolve runs an empty region": (
            "kk_CmdResolveImage2(",
            "if (kk_resolve_region_empty(&pResolveImageInfo->pRegions[i])) {",
            "if (false) {",
        ),
        "a resolve's run goes over an empty region": (
            "kk_CmdResolveImage2(",
            "!kk_resolve_region_empty(&pResolveImageInfo->pRegions[i + n]) &&",
            "",
        ),
    }
    for entry, info, valid in (
        ("kk_CmdBlitImage2(", "pBlitImageInfo", "kk_blit_region_valid"),
        ("kk_CmdResolveImage2(", "pResolveImageInfo", "kk_resolve_region_valid"),
    ):
        name = "a blit" if "Blit" in entry else "a resolve"
        skip = (
            ""
            if "Blit" in entry
            else f"!kk_resolve_region_empty(&{info}->pRegions[i + n]) &&\n" + " " * 13
        )
        set_error = (
            "vk_command_buffer_set_error(&cmd->vk,\n"
            "                                     VK_ERROR_VALIDATION_FAILED_EXT);\n"
            "         i++;"
        )
        # The resolve's entry begins at the line the patch carries, which is after its name.
        scope = "VKAPI_ATTR void VKAPI_CALL\n" + entry if "Blit" in entry else entry
        result.update(
            {
                f"{name} goes on with no source": (
                    scope,
                    "if (src == NULL || dst == NULL) {",
                    "if (dst == NULL) {",
                ),
                f"{name} goes on with no destination": (
                    scope,
                    "if (src == NULL || dst == NULL) {",
                    "if (src == NULL) {",
                ),
                f"{name} with no image fails nothing": (
                    scope,
                    "      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_VALIDATION_FAILED_EXT);\n      return;",
                    "      return;",
                ),
                f"{name} notes the source's memory only": (
                    scope,
                    "!kk_cmd_note_image_memory(cmd, src) ||\n       !kk_cmd_note_image_memory(cmd, dst))",
                    "!kk_cmd_note_image_memory(cmd, src))",
                ),
                f"{name} notes the destination's memory only": (
                    scope,
                    "!kk_cmd_note_image_memory(cmd, src) ||\n       !kk_cmd_note_image_memory(cmd, dst))",
                    "!kk_cmd_note_image_memory(cmd, dst))",
                ),
                f"{name} goes on after memory is refused": (
                    scope,
                    "!kk_cmd_note_image_memory(cmd, dst))\n      return;",
                    "!kk_cmd_note_image_memory(cmd, dst))\n      (void)0;",
                ),
                f"{name} does not fail for a region that fails": (scope, set_error, "i++;"),
                f"{name} holds no first region": (
                    scope,
                    f"if (!{valid}(&src_dims, &dst_dims,\n"
                    + " " * (32 if "Blit" in entry else 35)
                    + f"&{info}->pRegions[i])) {{",
                    "if (false) {",
                ),
                f"{name} runs over a region that fails": (
                    scope,
                    f"while (i + n < {info}->regionCount &&\n"
                    + " " * 13
                    + skip
                    + f"{valid}(&src_dims, &dst_dims,\n"
                    + " " * (34 if "Blit" in entry else 37)
                    + f"&{info}->pRegions[i + n]))",
                    f"while (i + n < {info}->regionCount && {skip}true)",
                ),
                f"{name} runs a region short": (
                    scope,
                    "run.regionCount = n;",
                    "run.regionCount = n - (n > 1);",
                ),
                f"{name} runs from the first region": (
                    scope,
                    f"run.pRegions = &{info}->pRegions[i];",
                    f"run.pRegions = {info}->pRegions;",
                ),
                f"{name} runs a region twice": (scope, "i += n;", "i += 1;"),
                f"{name} never ends the meta state": (
                    scope,
                    "kk_meta_end(cmd, &save, VK_PIPELINE_BIND_POINT_GRAPHICS);",
                    "",
                ),
            }
        )
    return result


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

    def test_the_blit_and_the_resolve_run_what_is_valid_and_nothing_else(self) -> None:
        result = run_meta(self.sources)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(result.stdout.startswith("OK "), result.stdout)

    def test_every_break_of_the_header_is_noticed(self) -> None:
        for name, (old, _new) in HEADER_MUTANTS.items():
            with self.subTest(mutant=name):
                self.assertEqual(self.sources.header.count(old), 1, "the mutant does not apply")

        def run(item):
            """The pure test, the model of the ranges and the model of the blit and the resolve, in turn."""
            name, (old, new) = item
            broken = self.sources.mutate("header", old, new)
            for runner in (run_pure, run_model, run_meta):
                try:
                    result = runner(broken)
                except subprocess.TimeoutExpired:
                    return name, None
                if result.returncode != 0:
                    return name, None
            return name, "was not detected"

        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            for name, undetected in pool.map(run, HEADER_MUTANTS.items()):
                with self.subTest(mutant=name):
                    self.assertIsNone(undetected, f"{name} {undetected}")

    def test_every_break_of_the_blit_and_the_resolve_is_noticed(self) -> None:
        for name, (scope, old, _new) in meta_mutants().items():
            with self.subTest(mutant=name):
                self.sources.mutate("meta", old, old, scope)

        def run(item):
            name, (scope, old, new) = item
            try:
                return name, run_meta(self.sources.mutate("meta", old, new, scope))
            except AssertionError as error:
                return name, error

        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            for name, result in pool.map(run, meta_mutants().items()):
                with self.subTest(mutant=name):
                    self.assertNotIsInstance(
                        result, AssertionError, f"{name} does not build: {result}"
                    )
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
