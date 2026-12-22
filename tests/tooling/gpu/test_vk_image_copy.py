#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

"""The image side of the copies of the Metal Vulkan driver, run against a model of Metal.

A guest chooses every number of a copy of an image: the aspect, the mip
level, the layers, the offset and the extent of each side, and the layout
of the buffer. A copy that names more than the image or the buffer holds
makes Metal read or write outside the object, which a recording does not
do and a row of gpu-venus-guest-index-bounds does not send. This test
compiles the functions of the three copy commands (a buffer to an image,
an image to a buffer, an image to an image) exactly as the Mesa patch
adds them, runs them over thousands of regions of images of every kind the
driver makes (2D, layered, 3D, 1D, compressed, depth and stencil, multisampled,
two planes) at the edges of every limit, and gives Metal a model: a
texture has levels, layers, texels of a size, and a buffer has bytes. A call
that reaches outside the texture or the buffer it is given, or that tells
Metal an option or a size the texture cannot take, fails the run. Regions that
the images have must still be copied (a set of them is listed with the number of
copies each makes), and regions that they do not have must be left out and
fail the command buffer. The same functions are then broken in the ways a reader
would, and every break must fail the run.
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

import test_vk_clipped_count as shared  # noqa: E402  (the helpers that read the patch)

BASE = "src/kosmickrisp/vulkan/"

HARNESS = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define likely(x) (x)
#define unlikely(x) (x)
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#define util_bitcount(x) __builtin_popcount(x)
#define ALIGN_NPOT(x, a) (((x) + (a) - 1) / (a) * (a))
#define VKAPI_ATTR
#define VKAPI_CALL
static inline uint32_t u_minify(uint32_t value, uint32_t levels) { return MAX2(1u, value >> levels); }
static inline uint64_t align64(uint64_t value, uint64_t alignment) { return (value + alignment - 1) / alignment * alignment; }

#define VK_REMAINING_ARRAY_LAYERS (~0U)
#define VK_IMAGE_TYPE_1D 0
#define VK_IMAGE_TYPE_2D 1
#define VK_IMAGE_TYPE_3D 2
#define VK_IMAGE_ASPECT_COLOR_BIT 0x1u
#define VK_IMAGE_ASPECT_DEPTH_BIT 0x2u
#define VK_IMAGE_ASPECT_STENCIL_BIT 0x4u
#define VK_IMAGE_ASPECT_METADATA_BIT 0x8u
#define VK_IMAGE_ASPECT_PLANE_0_BIT 0x10u
#define VK_IMAGE_ASPECT_PLANE_1_BIT 0x20u
#define VK_IMAGE_ASPECT_PLANE_2_BIT 0x40u
#define VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT 0x80u
#define VK_IMAGE_ASPECT_MEMORY_PLANE_1_BIT_EXT 0x100u
#define VK_ERROR_VALIDATION_FAILED_EXT (-1000011001)
#define VK_ERROR_OUT_OF_DEVICE_MEMORY (-2)
typedef uint32_t VkImageAspectFlags;
typedef uint64_t VkDeviceSize;
typedef int VkResult;

typedef struct { uint32_t aspectMask, mipLevel, baseArrayLayer, layerCount; } VkImageSubresourceLayers;
typedef struct { int32_t x, y, z; } VkOffset3D;
typedef struct { uint32_t width, height, depth; } VkExtent3D;
typedef struct {
   VkDeviceSize bufferOffset;
   uint32_t bufferRowLength, bufferImageHeight;
   VkImageSubresourceLayers imageSubresource;
   VkOffset3D imageOffset;
   VkExtent3D imageExtent;
} VkBufferImageCopy2;
typedef struct {
   VkImageSubresourceLayers srcSubresource;
   VkOffset3D srcOffset;
   VkImageSubresourceLayers dstSubresource;
   VkOffset3D dstOffset;
   VkExtent3D extent;
} VkImageCopy2;

enum pipe_format {
   PIPE_FORMAT_NONE, PIPE_FORMAT_R8_UNORM, PIPE_FORMAT_R8G8B8A8_UNORM, PIPE_FORMAT_R32_UINT,
   PIPE_FORMAT_R32G32_UINT, PIPE_FORMAT_R32G32B32A32_FLOAT, PIPE_FORMAT_DXT1_RGBA,
   PIPE_FORMAT_R8G8_UNORM, PIPE_FORMAT_Z32_FLOAT, PIPE_FORMAT_S8_UINT,
   PIPE_FORMAT_Z32_FLOAT_S8X24_UINT, PIPE_FORMAT_Z16_UNORM, PIPE_FORMAT_R32G32B32A32_UINT,
   PIPE_FORMAT_R8_UINT, PIPE_FORMAT_R8G8_UINT,
};
static uint32_t util_format_get_blockwidth(enum pipe_format f) { return f == PIPE_FORMAT_DXT1_RGBA ? 4 : 1; }
static uint32_t util_format_get_blockheight(enum pipe_format f) { return f == PIPE_FORMAT_DXT1_RGBA ? 4 : 1; }
static uint32_t util_format_get_blockdepth(enum pipe_format f) { (void)f; return 1; }
static uint32_t util_format_get_blocksize(enum pipe_format f)
{
   switch (f) {
   case PIPE_FORMAT_R8_UNORM: case PIPE_FORMAT_S8_UINT: case PIPE_FORMAT_R8_UINT: return 1;
   case PIPE_FORMAT_R8G8_UNORM: case PIPE_FORMAT_Z16_UNORM: case PIPE_FORMAT_R8G8_UINT: return 2;
   case PIPE_FORMAT_R8G8B8A8_UNORM: case PIPE_FORMAT_R32_UINT: case PIPE_FORMAT_Z32_FLOAT: return 4;
   case PIPE_FORMAT_R32G32_UINT: case PIPE_FORMAT_DXT1_RGBA: case PIPE_FORMAT_Z32_FLOAT_S8X24_UINT: return 8;
   case PIPE_FORMAT_R32G32B32A32_FLOAT: case PIPE_FORMAT_R32G32B32A32_UINT: return 16;
   default: return 0;
   }
}
static bool util_format_is_compressed(enum pipe_format f) { return f == PIPE_FORMAT_DXT1_RGBA; }
static bool util_format_is_depth_or_stencil(enum pipe_format f)
{
   return f == PIPE_FORMAT_Z32_FLOAT || f == PIPE_FORMAT_S8_UINT || f == PIPE_FORMAT_Z32_FLOAT_S8X24_UINT ||
          f == PIPE_FORMAT_Z16_UNORM;
}
static enum pipe_format util_format_get_depth_only(enum pipe_format f)
{
   return f == PIPE_FORMAT_Z32_FLOAT_S8X24_UINT ? PIPE_FORMAT_Z32_FLOAT : f;
}
static uint32_t util_format_get_nblocksx(enum pipe_format f, uint32_t w)
{
   return (uint32_t)(((uint64_t)w + util_format_get_blockwidth(f) - 1) / util_format_get_blockwidth(f));
}
static uint32_t util_format_get_nblocksy(enum pipe_format f, uint32_t h)
{
   return (uint32_t)(((uint64_t)h + util_format_get_blockheight(f) - 1) / util_format_get_blockheight(f));
}
static uint32_t util_format_get_nblocksz(enum pipe_format f, uint32_t d)
{
   return (uint32_t)(((uint64_t)d + util_format_get_blockdepth(f) - 1) / util_format_get_blockdepth(f));
}
static uint32_t util_format_get_stride(enum pipe_format f, uint32_t w)
{
   return util_format_get_nblocksx(f, w) * util_format_get_blocksize(f);
}

/* The model of Metal: a texture and a buffer know their size, and every call is held to it. */
struct mtl_model_texture {
   uint32_t levels, layers, width, height, depth, samples;
   bool is_3d, is_1d;
   uint32_t block_w, block_h, block_B; /* of the format; a depth stencil texture has none of its own */
   uint32_t depth_B, stencil_B;        /* what a copy of the depth or of the stencil takes, 0 if none */
};
struct mtl_model_buffer {
   uint64_t size;
};
typedef struct mtl_model_texture mtl_texture;
typedef struct mtl_model_buffer mtl_buffer;
typedef int mtl_compute_encoder;

struct mtl_origin { size_t x, y, z; };
struct mtl_size { size_t x, y, z; };
enum mtl_blit_options {
   MTL_BLIT_OPTION_NONE = 0,
   MTL_BLIT_OPTION_DEPTH_FROM_DEPTH_STENCIL = 1 << 0,
   MTL_BLIT_OPTION_STENCIL_FROM_DEPTH_STENCIL = 1 << 1,
};
struct mtl_buffer_image_copy {
   struct mtl_size image_size;
   struct mtl_origin image_origin;
   mtl_buffer *buffer;
   mtl_texture *image;
   size_t buffer_offset_B, buffer_stride_B, buffer_2d_image_size_B, image_slice, image_level;
   enum mtl_blit_options options;
};
#define MTL_STAGE_BLIT 1

struct kk_image_plane {
   struct {
      struct { enum pipe_format pipe; } format;
      uint32_t width_px, height_px, depth_px;
      uint8_t sample_count_sa;
   } layout;
   mtl_texture *mtl_handle;
};
struct vk_image { uint32_t mip_levels, array_layers, image_type; VkImageAspectFlags aspects; };
struct kk_image {
   struct vk_image vk;
   uint8_t plane_count;
   struct kk_image_plane planes[3];
};
struct kk_buffer {
   struct { uint64_t size; } vk;
   struct { mtl_buffer *handle; } metal;
};
struct kk_cmd_buffer {
   struct { int error; } vk;
   unsigned errors;
};
struct kk_ptr {
   uint64_t gpu;
   void *cpu;
   mtl_buffer *buffer;
   uint32_t offset;
};

static void vk_command_buffer_set_error(void *vk, int error)
{
   struct kk_cmd_buffer *cmd = (struct kk_cmd_buffer *)vk;
   cmd->vk.error = error;
   cmd->errors++;
}
#define VK_COMMAND_BUFFER_ERROR_ARG(cmd) (cmd)
static mtl_compute_encoder *cs_get_compute(struct kk_cmd_buffer *cmd) { static mtl_compute_encoder e; (void)cmd; return &e; }
static uint64_t kk_buffer_mtl_offset(const struct kk_buffer *buffer, uint64_t offset) { (void)buffer; return offset; }
struct kk_device { int unused; };
struct kk_physical_device { int unused; };
static struct kk_device *kk_cmd_buffer_device(struct kk_cmd_buffer *cmd) { static struct kk_device d; (void)cmd; return &d; }
static const struct kk_physical_device *kk_device_physical(struct kk_device *dev) { static struct kk_physical_device p; (void)dev; return &p; }
/* The largest width of a texture of a type (a 1D image is a 2D texture, which the driver asks for). */
#define MODEL_MAX_2D 16384u
#define MODEL_MAX_3D 2048u
static uint32_t kk_image_max_dimension(const struct kk_physical_device *pdev, int type)
{
   (void)pdev;
   if (type == VK_IMAGE_TYPE_1D) { printf("the largest 1D size is asked for, which Metal does not have\n"); exit(1); }
   return type == VK_IMAGE_TYPE_3D ? MODEL_MAX_3D : MODEL_MAX_2D;
}
static void mtl_barrier_after_encoder_stages(mtl_compute_encoder *e, int a, int b) { (void)e; (void)a; (void)b; }

static VkExtent3D vk_image_sanitize_extent(const struct vk_image *image, const VkExtent3D e)
{
   switch (image->image_type) {
   case VK_IMAGE_TYPE_1D: return (VkExtent3D){e.width, 1, 1};
   case VK_IMAGE_TYPE_2D: return (VkExtent3D){e.width, e.height, 1};
   default: return e;
   }
}
static VkOffset3D vk_image_sanitize_offset(const struct vk_image *image, const VkOffset3D o)
{
   switch (image->image_type) {
   case VK_IMAGE_TYPE_1D: return (VkOffset3D){o.x, 0, 0};
   case VK_IMAGE_TYPE_2D: return (VkOffset3D){o.x, o.y, 0};
   default: return o;
   }
}
#define vk_image_subresource_layer_count(_image, _range) \
   ((_range)->layerCount == VK_REMAINING_ARRAY_LAYERS ? (_image)->array_layers - (_range)->baseArrayLayer \
                                                      : (_range)->layerCount)
static struct mtl_origin vk_offset_3d_to_mtl_origin(const VkOffset3D *o) { return (struct mtl_origin){o->x, o->y, o->z}; }
static struct mtl_size vk_extent_3d_to_mtl_size(const VkExtent3D *e) { return (struct mtl_size){e->width, e->height, e->depth}; }

/* ---- the model checks every call of Metal */
static unsigned violations, calls_buffer_image, calls_texture, calls_through, calls_walk_z;
static char first_violation[400];
/* A region makes a handful of calls, or one for every row of blocks of every slice and layer when its rows lie further
 * apart than Metal takes; one that makes more is a loop over what a guest named. */
static unsigned run_calls;
#define COUNT_CALL() do { if (++run_calls > 1u << 18) { printf("the copies of one region do not end\n"); exit(1); } } while (0)
#define VIOLATION(...) do { \
   if (violations++ == 0) snprintf(first_violation, sizeof first_violation, __VA_ARGS__); } while (0)

static void check_texels(const mtl_texture *t, size_t level, size_t slice, struct mtl_origin o, struct mtl_size s,
                         const char *what)
{
   if (t == NULL) { VIOLATION("%s: no texture", what); return; }
   if (level >= t->levels) { VIOLATION("%s: level %zu of %u", what, level, t->levels); return; }
   if (slice >= t->layers) { VIOLATION("%s: slice %zu of %u", what, slice, t->layers); return; }
   if (t->is_3d && slice != 0) VIOLATION("%s: slice %zu of a 3D texture", what, slice);
   if (t->is_1d && s.y != 1) VIOLATION("%s: a height of %zu of a 1D texture", what, s.y);
   const uint64_t w = MAX2(1u, t->width >> level), h = MAX2(1u, t->height >> level);
   const uint64_t d = MAX2(1u, t->depth >> level);
   /* A block that sticks out of the level is not given to Metal: the box ends at the level, as the driver clamps it. */
   const uint64_t rw = w, rh = h;
   if (s.x == 0 || s.y == 0 || s.z == 0) VIOLATION("%s: a size of no texel", what);
   if ((uint64_t)o.x + s.x > rw || (uint64_t)o.y + s.y > rh || (uint64_t)o.x > rw || (uint64_t)o.y > rh)
      VIOLATION("%s: texels %zu+%zu x %zu+%zu of %llu x %llu at level %zu", what, o.x, s.x, o.y, s.y,
                (unsigned long long)rw, (unsigned long long)rh, level);
   if (t->is_3d) {
      if ((uint64_t)o.z + s.z > d) VIOLATION("%s: slices %zu+%zu of %llu", what, o.z, s.z, (unsigned long long)d);
   } else if (o.z != 0 || s.z != 1) {
      VIOLATION("%s: z %zu size %zu of a 2D texture", what, o.z, s.z);
   }
}

/* The copy of the buffer to the texture that follows a copy of the texture to the buffer takes the bytes it gave. */
#define MAX_IMAGES 32
static struct kk_image images[MAX_IMAGES];
static mtl_texture textures[MAX_IMAGES][3];
static unsigned image_count;
static const char *image_names[MAX_IMAGES];

static bool pairing, last_out_valid;
static uint64_t last_out_offset, last_out_bytes;

/* A copy between a texture and a buffer: the bytes that Metal touches in the buffer. */
static void check_buffer_copy(const struct mtl_buffer_image_copy *c, const char *what)
{
   const mtl_texture *t = c->image;
   check_texels(t, c->image_level, c->image_slice, c->image_origin, c->image_size, what);
   if (t == NULL || c->buffer == NULL) { VIOLATION("%s: no buffer", what); return; }
   uint32_t texel_B;
   if (c->options == MTL_BLIT_OPTION_DEPTH_FROM_DEPTH_STENCIL) texel_B = t->depth_B;
   else if (c->options == MTL_BLIT_OPTION_STENCIL_FROM_DEPTH_STENCIL) texel_B = t->stencil_B;
   else texel_B = t->block_B;
   if (texel_B == 0) { VIOLATION("%s: option %d on a texture that has no such aspect", what, c->options); return; }
   if (t->depth_B != 0 && c->options == MTL_BLIT_OPTION_NONE)
      VIOLATION("%s: a depth stencil texture copied without an aspect", what);
   if (c->buffer_offset_B % texel_B != 0)
      VIOLATION("%s: an offset of %zu bytes in the buffer, of texels of %u", what, c->buffer_offset_B, texel_B);
   if (c->buffer_stride_B % texel_B != 0)
      VIOLATION("%s: a row of %zu bytes, of texels of %u", what, c->buffer_stride_B, texel_B);
   /* The images that no device makes (wider than the type) are there for the arithmetic of the sizes only. */
   if (t->width <= (t->is_3d ? MODEL_MAX_3D : MODEL_MAX_2D) &&
       c->buffer_stride_B > (uint64_t)texel_B * (t->is_3d ? MODEL_MAX_3D : MODEL_MAX_2D))
      VIOLATION("%s: a row of %zu bytes, longer than the texture type takes of texels of %u", what, c->buffer_stride_B,
                texel_B);
   const uint64_t bw = MAX2(1u, t->block_w), bh = MAX2(1u, t->block_h);
   const uint64_t blocks_x = (c->image_size.x + bw - 1) / bw, rows = (c->image_size.y + bh - 1) / bh;
   if (c->buffer_stride_B < blocks_x * texel_B) { VIOLATION("%s: a row of %zu bytes takes %llu", what, c->buffer_stride_B,
                                                            (unsigned long long)(blocks_x * texel_B)); return; }
   if (!t->is_3d && c->buffer_2d_image_size_B != 0) VIOLATION("%s: bytes per image %zu of a 2D texture", what, c->buffer_2d_image_size_B);
   if (t->is_3d && c->image_size.z > 1 && c->buffer_2d_image_size_B < rows * c->buffer_stride_B)
      VIOLATION("%s: bytes per image %zu of %llu", what, c->buffer_2d_image_size_B, (unsigned long long)(rows * c->buffer_stride_B));
   const uint64_t last = (c->image_size.z - 1) * c->buffer_2d_image_size_B + (rows - 1) * c->buffer_stride_B + blocks_x * texel_B;
   if (c->buffer_offset_B + last > c->buffer->size)
      VIOLATION("%s: bytes %zu + %llu of a buffer of %llu", what, c->buffer_offset_B, (unsigned long long)last,
                (unsigned long long)c->buffer->size);
   if (pairing) {
      if (what[0] == 't') {
         last_out_valid = true; last_out_offset = c->buffer_offset_B; last_out_bytes = last;
      } else if (last_out_valid) {
         if (last_out_offset != c->buffer_offset_B || last_out_bytes != last)
            VIOLATION("%s: %llu bytes at %zu where the texture gave %llu at %llu", what, (unsigned long long)last,
                      c->buffer_offset_B, (unsigned long long)last_out_bytes, (unsigned long long)last_out_offset);
         last_out_valid = false;
      }
   }
}

static void mtl_copy_from_buffer_to_texture(mtl_compute_encoder *e, const struct mtl_buffer_image_copy *c)
{
   (void)e; calls_buffer_image++; COUNT_CALL();
   check_buffer_copy(c, "buffer to texture");
}
static void mtl_copy_from_texture_to_buffer(mtl_compute_encoder *e, const struct mtl_buffer_image_copy *c)
{
   (void)e; calls_buffer_image++; COUNT_CALL();
   check_buffer_copy(c, "texture to buffer");
}
static void mtl_copy_from_texture_to_texture(mtl_compute_encoder *e, mtl_texture *src, size_t src_slice,
                                             size_t src_level, struct mtl_origin src_origin, struct mtl_size size,
                                             mtl_texture *dst, size_t dst_slice, size_t dst_level,
                                             struct mtl_origin dst_origin)
{
   (void)e; calls_texture++; COUNT_CALL();
   if (src == NULL || dst == NULL) { VIOLATION("a copy of textures with no texture"); return; }
   check_texels(src, src_level, src_slice, src_origin, size, "texture source");
   check_texels(dst, dst_level, dst_slice, dst_origin, size, "texture destination");
   if (src->block_B != dst->block_B || src->block_w != dst->block_w || src->depth_B != dst->depth_B ||
       src->samples != dst->samples)
      VIOLATION("a copy of textures of other formats or samples");
}

static uint64_t pool_alignment_offset = 8;
static struct kk_ptr kk_pool_alloc(struct kk_cmd_buffer *cmd, uint32_t size, uint32_t alignment)
{
   (void)cmd;
   static unsigned slot;
   static struct mtl_model_buffer buffers[64];
   struct mtl_model_buffer *b = &buffers[slot++ % 64];
   /* The pool gives an offset that is a multiple of the alignment asked for, and no more than that. */
   const uint64_t offset = align64(pool_alignment_offset, alignment);
   b->size = offset + size; /* an allocation holds what it was asked for, after its offset */
   calls_through++;
   return (struct kk_ptr){1, NULL, b, (uint32_t)offset};
}

static bool kk_cmd_buffer_has_metal_buffer(struct kk_cmd_buffer *cmd, const struct kk_buffer *buffer)
{
   if (buffer != NULL && buffer->metal.handle != NULL) return true;
   vk_command_buffer_set_error(&cmd->vk, VK_ERROR_VALIDATION_FAILED_EXT);
   return false;
}
static bool kk_cmd_buffer_has_metal_texture(struct kk_cmd_buffer *cmd, const struct kk_image_plane *plane)
{
   bool is_plane = false;
   for (unsigned i = 0; i < image_count; i++)
      for (unsigned p = 0; p < images[i].plane_count; p++)
         is_plane |= plane == &images[i].planes[p];
   if (!is_plane) { VIOLATION("a plane that no image has"); return false; }
   if (plane->mtl_handle != NULL) return true;
   vk_command_buffer_set_error(&cmd->vk, VK_ERROR_VALIDATION_FAILED_EXT);
   return false;
}

@FUNCTIONS@

/* ---- the images the driver makes */

static struct kk_image_plane *
add_plane(struct kk_image *im, unsigned index, enum pipe_format f, uint32_t w, uint32_t h, uint32_t d,
          uint32_t samples, uint32_t levels, uint32_t layers, bool is_3d)
{
   struct kk_image_plane *p = &im->planes[index];
   mtl_texture *t = &textures[im - images][index];
   p->layout.format.pipe = f;
   p->layout.width_px = w;
   p->layout.height_px = h;
   p->layout.depth_px = d;
   p->layout.sample_count_sa = samples;
   p->mtl_handle = t;
   *t = (mtl_texture){.levels = levels, .layers = layers, .width = w, .height = h, .depth = d, .samples = samples,
                      .is_3d = is_3d, .block_w = util_format_get_blockwidth(f), .block_h = util_format_get_blockheight(f)};
   if (f == PIPE_FORMAT_Z32_FLOAT_S8X24_UINT) { t->depth_B = 4; t->stencil_B = 1; }
   else if (f == PIPE_FORMAT_Z32_FLOAT) t->depth_B = 4;
   else if (f == PIPE_FORMAT_Z16_UNORM) t->depth_B = 2;
   else if (f == PIPE_FORMAT_S8_UINT) t->stencil_B = 1;
   else t->block_B = util_format_get_blocksize(f);
   return p;
}

static struct kk_image *
add_image(const char *name, unsigned type, VkImageAspectFlags aspects, enum pipe_format f, uint32_t w, uint32_t h,
          uint32_t d, uint32_t samples, uint32_t levels, uint32_t layers)
{
   struct kk_image *im = &images[image_count];
   image_names[image_count++] = name;
   im->vk.image_type = type;
   im->vk.aspects = aspects;
   im->vk.mip_levels = levels;
   im->vk.array_layers = layers;
   im->plane_count = 1;
   add_plane(im, 0, f, w, h, d, samples, levels, layers, type == VK_IMAGE_TYPE_3D);
   textures[im - images][0].is_1d = type == VK_IMAGE_TYPE_1D;
   return im;
}

static void make_images(void)
{
   const VkImageAspectFlags C = VK_IMAGE_ASPECT_COLOR_BIT, DS = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
   add_image("rgba8", VK_IMAGE_TYPE_2D, C, PIPE_FORMAT_R8G8B8A8_UNORM, 64, 48, 1, 1, 4, 3);
   add_image("r32", VK_IMAGE_TYPE_2D, C, PIPE_FORMAT_R32_UINT, 64, 48, 1, 1, 4, 3);
   add_image("rgba32f", VK_IMAGE_TYPE_2D, C, PIPE_FORMAT_R32G32B32A32_FLOAT, 64, 48, 1, 1, 2, 3);
   add_image("rgba8 3d", VK_IMAGE_TYPE_3D, C, PIPE_FORMAT_R8G8B8A8_UNORM, 16, 16, 8, 1, 3, 1);
   add_image("r32 3d", VK_IMAGE_TYPE_3D, C, PIPE_FORMAT_R32_UINT, 16, 16, 8, 1, 3, 1);
   add_image("bc1", VK_IMAGE_TYPE_2D, C, PIPE_FORMAT_DXT1_RGBA, 64, 48, 1, 1, 4, 3);
   add_image("rg32", VK_IMAGE_TYPE_2D, C, PIPE_FORMAT_R32G32_UINT, 64, 48, 1, 1, 4, 3);
   add_image("bc1 odd", VK_IMAGE_TYPE_2D, C, PIPE_FORMAT_DXT1_RGBA, 30, 22, 1, 1, 3, 2);
   add_image("rgba8 1d", VK_IMAGE_TYPE_1D, C, PIPE_FORMAT_R8G8B8A8_UNORM, 32, 1, 1, 1, 3, 2);
   add_image("bc1 1d", VK_IMAGE_TYPE_1D, C, PIPE_FORMAT_DXT1_RGBA, 32, 1, 1, 1, 3, 2);
   add_image("rg32 1d", VK_IMAGE_TYPE_1D, C, PIPE_FORMAT_R32G32_UINT, 8, 1, 1, 1, 3, 2);
   add_image("d32s8", VK_IMAGE_TYPE_2D, DS, PIPE_FORMAT_Z32_FLOAT_S8X24_UINT, 64, 48, 1, 1, 2, 2);
   add_image("rgba8 x4", VK_IMAGE_TYPE_2D, C, PIPE_FORMAT_R8G8B8A8_UNORM, 64, 48, 1, 4, 1, 1);
   add_image("d32", VK_IMAGE_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT, PIPE_FORMAT_Z32_FLOAT, 64, 48, 1, 1, 2, 2);
   add_image("s8", VK_IMAGE_TYPE_2D, VK_IMAGE_ASPECT_STENCIL_BIT, PIPE_FORMAT_S8_UINT, 64, 48, 1, 1, 2, 2);
   struct kk_image *two = add_image("two planes", VK_IMAGE_TYPE_2D,
                                    VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT, PIPE_FORMAT_R8_UNORM,
                                    64, 48, 1, 1, 3, 1);
   add_plane(two, 1, PIPE_FORMAT_R8G8_UNORM, 32, 24, 1, 1, 3, 1, false);
   two->plane_count = 2;
   add_image("unbound", VK_IMAGE_TYPE_2D, C, PIPE_FORMAT_R8G8B8A8_UNORM, 64, 48, 1, 1, 1, 1)->planes[0].mtl_handle = NULL;
   add_image("r32 x4", VK_IMAGE_TYPE_2D, C, PIPE_FORMAT_R32_UINT, 64, 48, 1, 4, 1, 1);
   /* an image whose aspects name three planes of which it has two: the third plane's texture is there to be found */
   struct kk_image *three = add_image("three aspects of two planes", VK_IMAGE_TYPE_2D,
                                      VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT | VK_IMAGE_ASPECT_PLANE_2_BIT,
                                      PIPE_FORMAT_R8_UNORM, 64, 48, 1, 1, 1, 1);
   add_plane(three, 1, PIPE_FORMAT_R8_UNORM, 32, 24, 1, 1, 1, 1, false);
   add_plane(three, 2, PIPE_FORMAT_R8_UNORM, 32, 24, 1, 1, 1, 1, false);
   three->plane_count = 2;
   /* images of the largest size a guest may ask for, and one that no device makes, to take the arithmetic to its ends */
   add_image("huge rgba8", VK_IMAGE_TYPE_2D, C, PIPE_FORMAT_R8G8B8A8_UNORM, 16384, 16384, 1, 1, 1, 8);
   add_image("huge r32", VK_IMAGE_TYPE_2D, C, PIPE_FORMAT_R32_UINT, 16384, 16384, 1, 1, 1, 8);
   add_image("vast rgba8", VK_IMAGE_TYPE_2D, C, PIPE_FORMAT_R8G8B8A8_UNORM, 0x80000000u, 0x80000000u, 1, 1, 1, 1);
   add_image("vast r32", VK_IMAGE_TYPE_2D, C, PIPE_FORMAT_R32_UINT, 0x80000000u, 0x80000000u, 1, 1, 1, 1);
   add_image("vast layered rgba8", VK_IMAGE_TYPE_2D, C, PIPE_FORMAT_R8G8B8A8_UNORM, 0x80000000u, 1, 1, 1, 1, 0x80000000u);
   add_image("vast layered r32", VK_IMAGE_TYPE_2D, C, PIPE_FORMAT_R32_UINT, 0x80000000u, 1, 1, 1, 1, 0x80000000u);
   add_image("vast 3d rgba8", VK_IMAGE_TYPE_3D, C, PIPE_FORMAT_R8G8B8A8_UNORM, 0x80000000u, 1, 0x80000000u, 1, 1, 1);
   add_image("vast 3d r32", VK_IMAGE_TYPE_3D, C, PIPE_FORMAT_R32_UINT, 0x80000000u, 1, 0x80000000u, 1, 1, 1);
   add_image("rgba32 uint", VK_IMAGE_TYPE_2D, C, PIPE_FORMAT_R32G32B32A32_UINT, 64, 48, 1, 1, 2, 3);
   struct kk_image *two_uint = add_image("two planes uint", VK_IMAGE_TYPE_2D,
                                         VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT,
                                         PIPE_FORMAT_R8_UINT, 64, 48, 1, 1, 3, 1);
   add_plane(two_uint, 1, PIPE_FORMAT_R8G8_UINT, 32, 24, 1, 1, 3, 1, false);
   two_uint->plane_count = 2;
}

/* ---- the regions */
static uint64_t rng_state = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void)
{
   rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17;
   return (uint32_t)(rng_state >> 16);
}
static const uint32_t edge_values[] = {0, 1, 2, 3, 4, 5, 7, 8, 11, 15, 16, 17, 21, 22, 23, 29, 30, 31, 32, 33, 47, 48, 49,
                                       63, 64, 65, 0x7fffffffu, 0x80000000u, 0xfffffffeu, 0xffffffffu};
static uint32_t edge(void) { return edge_values[rnd() % (sizeof edge_values / sizeof *edge_values)]; }

/* An offset and an extent along one axis, mostly inside a level of `dim` texels, often at its edge. */
static void axis(uint32_t dim, int32_t *offset, uint32_t *extent)
{
   switch (rnd() % 8) {
   case 0: case 1: case 2: {
      const uint32_t o = rnd() % (dim + 1);
      *offset = (int32_t)o;
      *extent = dim - o;
      break;
   }
   case 3: case 4: {
      const uint32_t o = (rnd() % (dim / 4 + 1)) * 4;
      *offset = (int32_t)(o > dim ? 0 : o);
      *extent = (rnd() % ((dim - *offset) / 4 + 1)) * 4;
      break;
   }
   case 5: *offset = (int32_t)(rnd() % (dim + 2)); *extent = rnd() % (dim + 3); break;
   case 6: *offset = (int32_t)edge(); *extent = edge(); break;
   default: *offset = -(int32_t)(rnd() % 3); *extent = rnd() % (dim + 2); break;
   }
}

static uint32_t pick_aspect(const struct kk_image *im)
{
   static const uint32_t any[] = {0, 1, 2, 4, 6, 7, 8, 0x10, 0x20, 0x30, 0x40, 0x80, 0x100, 0x400, 0x3, 0x21, 0xffffffffu};
   if (rnd() % 4 != 0) {
      /* the aspect the image has: one of its bits, or all of them for a depth stencil image */
      const uint32_t a = im->vk.aspects;
      if (a == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) && rnd() % 2) return a;
      uint32_t bits[8], n = 0;
      for (uint32_t b = 1; b != 0 && b < 0x1000; b <<= 1)
         if (a & b) bits[n++] = b;
      return bits[rnd() % n];
   }
   return any[rnd() % (sizeof any / sizeof *any)];
}

static const uint32_t layer_bases[] = {0, 0, 0, 1, 2, 3, 0xfffffffeu, 0xffffffffu};
static const uint32_t layer_counts[] = {0, 1, 1, 1, 2, 3, 4, VK_REMAINING_ARRAY_LAYERS, 0xfffffffeu};

static VkImageSubresourceLayers pick_layers(const struct kk_image *im)
{
   VkImageSubresourceLayers s = {pick_aspect(im), rnd() % 6, layer_bases[rnd() % 8], layer_counts[rnd() % 9]};
   if (rnd() % 8 == 0) s.mipLevel = rnd() % 2 ? 0xffffffffu : im->vk.mip_levels;
   return s;
}

static void pick_extent(const struct kk_image_plane *p, uint32_t level, VkOffset3D *o, VkExtent3D *e)
{
   const uint32_t l = level < 31 ? level : 0;
   axis(MAX2(1u, p->layout.width_px >> l), &o->x, &e->width);
   axis(MAX2(1u, p->layout.height_px >> l), &o->y, &e->height);
   axis(MAX2(1u, p->layout.depth_px >> l), &o->z, &e->depth);
}


/* A region of two images that is more often one they have: the same level of both, layers and an extent that fit. */
static unsigned own_plane(uint32_t aspect) { return aspect == 0x20 ? 1 : 0; }

static uint32_t own_aspect(const struct kk_image *im)
{
   const uint32_t picked = pick_aspect(im) & im->vk.aspects;
   return picked ? picked : im->vk.aspects;
}

static void coherent_images(unsigned s, unsigned d, VkImageCopy2 *r)
{
   const struct kk_image *a = &images[s], *b = &images[d];
   const uint32_t levels = MIN2(a->vk.mip_levels, b->vk.mip_levels);
   const uint32_t level = rnd() % levels;
   const uint32_t src_aspect = own_aspect(a);
   uint32_t dst_aspect = (src_aspect & b->vk.aspects) == src_aspect ? src_aspect : b->vk.aspects;
   if (util_bitcount(src_aspect) == 1 && util_bitcount(b->vk.aspects) != 1)
      dst_aspect = src_aspect & b->vk.aspects ? src_aspect : dst_aspect;
   const bool mixed = a->vk.image_type != b->vk.image_type;
   const uint32_t src_layers_max = a->vk.array_layers, dst_layers_max = b->vk.array_layers;
   uint32_t count = 1 + rnd() % 3;
   if (count > src_layers_max) count = src_layers_max;
   if (count > dst_layers_max) count = dst_layers_max;
   uint32_t src_base = rnd() % 2 ? 0 : rnd() % src_layers_max, dst_base = rnd() % 2 ? 0 : rnd() % dst_layers_max;
   if (src_base + count > src_layers_max) src_base = src_layers_max - count;
   if (dst_base + count > dst_layers_max) dst_base = dst_layers_max - count;
   r->srcSubresource = (VkImageSubresourceLayers){src_aspect, level, src_base, count};
   r->dstSubresource = (VkImageSubresourceLayers){dst_aspect, level, dst_base, count};
   const struct kk_image_plane *pa = &a->planes[own_plane(src_aspect)], *pb = &b->planes[own_plane(dst_aspect)];
   const uint32_t w = MIN2(u_minify(pa->layout.width_px, level), u_minify(pb->layout.width_px, level));
   const uint32_t h = MIN2(u_minify(pa->layout.height_px, level), u_minify(pb->layout.height_px, level));
   const uint32_t z = MIN2(u_minify(pa->layout.depth_px, level), u_minify(pb->layout.depth_px, level));
   r->extent.width = 1 + rnd() % w;
   r->extent.height = 1 + rnd() % h;
   r->extent.depth = 1 + rnd() % z;
   r->srcOffset = (VkOffset3D){(int32_t)(rnd() % (u_minify(pa->layout.width_px, level) - r->extent.width + 1)),
                               (int32_t)(rnd() % (u_minify(pa->layout.height_px, level) - r->extent.height + 1)),
                               (int32_t)(rnd() % (u_minify(pa->layout.depth_px, level) - r->extent.depth + 1))};
   r->dstOffset = (VkOffset3D){(int32_t)(rnd() % (u_minify(pb->layout.width_px, level) - r->extent.width + 1)),
                               (int32_t)(rnd() % (u_minify(pb->layout.height_px, level) - r->extent.height + 1)),
                               (int32_t)(rnd() % (u_minify(pb->layout.depth_px, level) - r->extent.depth + 1))};
   if (rnd() % 2) { r->srcOffset.x &= ~3; r->srcOffset.y &= ~3; r->dstOffset.x &= ~3; r->dstOffset.y &= ~3; }
   if (mixed) {
      /* the layers of the 2D image are the depth of the other */
      const uint32_t n = a->vk.image_type == VK_IMAGE_TYPE_3D ? b->vk.array_layers : a->vk.array_layers;
      const uint32_t layers = 1 + rnd() % (n < 4 ? n : 4);
      r->extent.depth = layers < z ? layers : z;
      if (a->vk.image_type == VK_IMAGE_TYPE_3D) { r->srcSubresource.baseArrayLayer = 0; r->srcSubresource.layerCount = 1;
                                                  r->dstSubresource.layerCount = r->extent.depth; r->dstSubresource.baseArrayLayer = 0; }
      else { r->dstSubresource.baseArrayLayer = 0; r->dstSubresource.layerCount = 1;
             r->srcSubresource.layerCount = r->extent.depth; r->srcSubresource.baseArrayLayer = 0; }
   }
   else if (a->vk.image_type == VK_IMAGE_TYPE_3D) {
      r->srcSubresource.baseArrayLayer = r->dstSubresource.baseArrayLayer = 0;
      r->srcSubresource.layerCount = r->dstSubresource.layerCount = 1;
   }
   else
      r->extent.depth = 1;
}

static void coherent_buffer(unsigned im, VkBufferImageCopy2 *r)
{
   const struct kk_image *a = &images[im];
   const uint32_t level = rnd() % a->vk.mip_levels;
   const uint32_t aspect = own_aspect(a);
   const bool d3 = a->vk.image_type == VK_IMAGE_TYPE_3D;
   const uint32_t count = d3 ? 1 : 1 + rnd() % 2 > a->vk.array_layers ? 1 : 1 + rnd() % 2;
   r->imageSubresource = (VkImageSubresourceLayers){util_bitcount(aspect) == 1 ? aspect : (rnd() % 2 ? 1u << (ffs(aspect) - 1) : aspect),
                                                    level, 0, count};
   const struct kk_image_plane *p = &a->planes[own_plane(aspect)];
   const uint32_t w = u_minify(p->layout.width_px, level), h = u_minify(p->layout.height_px, level),
                  z = u_minify(p->layout.depth_px, level);
   r->imageExtent = (VkExtent3D){1 + rnd() % w, 1 + rnd() % h, d3 ? 1 + rnd() % z : 1};
   r->imageOffset = (VkOffset3D){(int32_t)(rnd() % (w - r->imageExtent.width + 1)), (int32_t)(rnd() % (h - r->imageExtent.height + 1)),
                                 (int32_t)(rnd() % (z - r->imageExtent.depth + 1))};
   r->bufferOffset = (uint64_t)(rnd() % 64) * 4;
   r->bufferRowLength = rnd() % 2 ? 0 : r->imageExtent.width + rnd() % 3;
   r->bufferImageHeight = rnd() % 2 ? 0 : r->imageExtent.height + rnd() % 3;
}

static struct mtl_model_buffer model_buffers[2];

static int bad;
#define FAIL(...) do { bad++; if (bad < 12) { printf(__VA_ARGS__); printf("\n"); } } while (0)

static unsigned
run_images(unsigned s, unsigned d, const VkImageCopy2 *r, unsigned *errors)
{
   struct kk_cmd_buffer cmd = {0};
   const unsigned before = calls_buffer_image + calls_texture;
   run_calls = 0;
   pairing = true; last_out_valid = false;
   kk_cmd_copy_images(&cmd, &images[s], &images[d], 1, r);
   pairing = false;
   *errors = cmd.errors;
   return calls_buffer_image + calls_texture - before;
}

static unsigned
run_buffer_image(unsigned im, uint64_t buffer_size, const VkBufferImageCopy2 *r, bool to_image, unsigned *errors)
{
   struct kk_cmd_buffer cmd = {0};
   struct mtl_model_buffer mb = {buffer_size};
   struct kk_buffer buffer = {.vk = {buffer_size}, .metal = {&mb}};
   const unsigned before = calls_buffer_image;
   run_calls = 0;
   kk_cmd_copy_buffer_image(&cmd, &images[im], &buffer, 1, r, to_image);
   *errors = cmd.errors;
   return calls_buffer_image - before;
}

#define IMG(n) n
/* A region that the images have, and how many calls of Metal it makes. */
struct good_image {
   const char *name;
   unsigned src, dst;
   VkImageCopy2 region;
   unsigned calls;
};
@GOOD_IMAGE_ROWS@
struct bad_image {
   const char *name;
   unsigned src, dst;
   VkImageCopy2 region;
};
@BAD_IMAGE_ROWS@
/* Regions of one command: the copies through a buffer share the pool the command buffer gives them. */
struct pool_row {
   const char *name;
   unsigned src, dst, regions;
   VkImageCopy2 region[3];
   unsigned calls;
   bool fails;
};
@POOL_ROWS@
struct good_buffer {
   const char *name;
   unsigned image;
   uint64_t buffer_size;
   VkBufferImageCopy2 region;
   unsigned calls;
};
@GOOD_BUFFER_ROWS@
struct bad_buffer {
   const char *name;
   unsigned image;
   uint64_t buffer_size;
   VkBufferImageCopy2 region;
};
@BAD_BUFFER_ROWS@

int main(void)
{
   make_images();
   unsigned errors;

   for (unsigned i = 0; i < sizeof good_images / sizeof *good_images; i++) {
      const struct good_image *g = &good_images[i];
      const unsigned v = violations;
      const unsigned calls = run_images(g->src, g->dst, &g->region, &errors);
      if (calls != g->calls || errors != 0 || violations != v)
         FAIL("%s: %u calls (want %u), %u errors, %u violations: %s", g->name, calls, g->calls, errors, violations - v,
              first_violation);
   }
   /* kk_image_texels_in_image by itself: a copy is cut to whole blocks and to
    * the edge of the level before the function sees it. */
   static const struct {
      int32_t x, y;
      uint32_t width, height;
      bool whole_blocks, in;
   } texel_rows[] = {
      {0, 0, 30, 22, false, true}, {28, 20, 2, 2, false, true},  {0, 0, 32, 24, true, true},
      {0, 0, 32, 20, false, false}, {0, 0, 28, 24, false, false}, {0, 0, 6, 8, false, false},
      {0, 0, 8, 6, false, false},
   };
   unsigned odd = 0;
   while (strcmp(image_names[odd], "bc1 odd") != 0)
      odd++;
   for (unsigned i = 0; i < sizeof texel_rows / sizeof *texel_rows; i++) {
      const VkImageSubresourceLayers layers = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      const VkOffset3D offset = {texel_rows[i].x, texel_rows[i].y, 0};
      const VkExtent3D extent = {texel_rows[i].width, texel_rows[i].height, 1};
      if (kk_image_texels_in_image(&images[odd], &images[odd].planes[0], &layers, &offset, &extent,
                                   texel_rows[i].whole_blocks) != texel_rows[i].in)
         FAIL("texels %d %d %u %u whole %d: not %d", offset.x, offset.y, extent.width, extent.height,
              texel_rows[i].whole_blocks, texel_rows[i].in);
   }
   for (unsigned i = 0; i < sizeof bad_images / sizeof *bad_images; i++) {
      const struct bad_image *b = &bad_images[i];
      const unsigned v = violations;
      const unsigned calls = run_images(b->src, b->dst, &b->region, &errors);
      if (calls != 0 || errors == 0 || violations != v)
         FAIL("%s: %u calls, %u errors, %u violations: %s", b->name, calls, errors, violations - v, first_violation);
   }
   for (unsigned i = 0; i < sizeof pool_rows / sizeof *pool_rows; i++) {
      const struct pool_row *p = &pool_rows[i];
      struct kk_cmd_buffer cmd = {0};
      const unsigned v = violations;
      const unsigned before = calls_buffer_image + calls_texture;
      run_calls = 0;
      pairing = true; last_out_valid = false;
      kk_cmd_copy_images(&cmd, &images[p->src], &images[p->dst], p->regions, p->region);
      pairing = false;
      const unsigned calls = calls_buffer_image + calls_texture - before;
      if (calls != p->calls || (cmd.errors != 0) != p->fails || violations != v)
         FAIL("%s: %u calls (want %u), %u errors, %u violations: %s", p->name, calls, p->calls, cmd.errors, violations - v,
              first_violation);
   }
   for (unsigned i = 0; i < sizeof good_buffers / sizeof *good_buffers; i++) {
      const struct good_buffer *g = &good_buffers[i];
      for (unsigned to_image = 0; to_image < 2; to_image++) {
         const unsigned v = violations;
         const unsigned calls = run_buffer_image(g->image, g->buffer_size, &g->region, to_image, &errors);
         if (calls != g->calls || errors != 0 || violations != v)
            FAIL("%s (%s): %u calls (want %u), %u errors, %u violations: %s", g->name, to_image ? "to image" : "to buffer",
                 calls, g->calls, errors, violations - v, first_violation);
      }
   }
   for (unsigned i = 0; i < sizeof bad_buffers / sizeof *bad_buffers; i++) {
      const struct bad_buffer *b = &bad_buffers[i];
      for (unsigned to_image = 0; to_image < 2; to_image++) {
         const unsigned v = violations;
         const unsigned calls = run_buffer_image(b->image, b->buffer_size, &b->region, to_image, &errors);
         if (calls != 0 || errors == 0 || violations != v)
            FAIL("%s (%s): %u calls, %u errors, %u violations: %s", b->name, to_image ? "to image" : "to buffer", calls,
                 errors, violations - v, first_violation);
      }
   }

   /* Thousands of regions at the edges of every limit: whatever is accepted stays inside Metal's objects. */
   unsigned long accepted = 0, refused = 0, walks = 0;
   for (unsigned s = 0; s < image_count; s++)
      for (unsigned d = 0; d < image_count; d++)
         for (unsigned n = 0; n < 2500; n++) {
            VkImageCopy2 r;
            if (rnd() % 4 != 0) {
               coherent_images(s, d, &r);
            }
            else {
            r.srcSubresource = pick_layers(&images[s]);
            r.dstSubresource = pick_layers(&images[d]);
            /* the aspect of the other image where it is one the image has, so that more of them are accepted */
            if (rnd() % 2) r.dstSubresource.aspectMask = r.srcSubresource.aspectMask;
            if (rnd() % 2) r.dstSubresource.layerCount = r.srcSubresource.layerCount;
            const struct kk_image_plane *sp = &images[s].planes[0];
            pick_extent(sp, r.srcSubresource.mipLevel, &r.srcOffset, &r.extent);
            pick_extent(&images[d].planes[0], r.dstSubresource.mipLevel, &r.dstOffset, &(VkExtent3D){0});
            if (rnd() % 2) { r.dstOffset.x = r.srcOffset.x; r.dstOffset.y = r.srcOffset.y; }
            if (rnd() % 3 == 0) r.extent.depth = r.dstSubresource.layerCount < 8 ? r.dstSubresource.layerCount : 1;
            }
            const unsigned v = violations;
            const unsigned walks_before = calls_through;
            const unsigned calls = run_images(s, d, &r, &errors);
            if (violations != v)
               FAIL("%s -> %s: aspect %x/%x level %u/%u layers %u+%u/%u+%u offset %d %d %d / %d %d %d extent %u %u %u: %s",
                    image_names[s], image_names[d], r.srcSubresource.aspectMask, r.dstSubresource.aspectMask,
                    r.srcSubresource.mipLevel, r.dstSubresource.mipLevel, r.srcSubresource.baseArrayLayer,
                    r.srcSubresource.layerCount, r.dstSubresource.baseArrayLayer, r.dstSubresource.layerCount,
                    r.srcOffset.x, r.srcOffset.y, r.srcOffset.z, r.dstOffset.x, r.dstOffset.y, r.dstOffset.z,
                    r.extent.width, r.extent.height, r.extent.depth, first_violation);
            if (calls) accepted++; else refused++;
            walks += calls_through != walks_before;
         }
   for (unsigned im = 0; im < image_count; im++)
      for (unsigned n = 0; n < 40000; n++) {
         VkBufferImageCopy2 r = {0};
         const bool coherent = rnd() % 4 != 0;
         static const uint64_t offsets[] = {0, 1, 3, 4, 100, 4096, 65535, 65536, 0xfffffffful, 0x100000000ull,
                                            0x7ffffffffffffff0ull, UINT64_MAX};
         static const uint64_t sizes[] = {0, 1, 100, 4096, 65536, 1 << 20, 0x100000000ull, UINT64_MAX};
         r.bufferOffset = rnd() % 3 ? 0 : offsets[rnd() % 12];
         r.bufferRowLength = rnd() % 2 ? 0 : (rnd() % 2 ? edge() : 64 + rnd() % 3);
         r.bufferImageHeight = rnd() % 2 ? 0 : (rnd() % 2 ? edge() : 48 + rnd() % 3);
         r.imageSubresource = pick_layers(&images[im]);
         pick_extent(&images[im].planes[0], r.imageSubresource.mipLevel, &r.imageOffset, &r.imageExtent);
         if (coherent) coherent_buffer(im, &r);
         /* No device makes an image wider than its type takes, and a copy whose rows are longer than that goes row by
          * row: a region of such an image keeps to a few rows, slices and layers. */
         if (images[im].planes[0].layout.width_px > MODEL_MAX_2D &&
             (r.bufferRowLength ? r.bufferRowLength : r.imageExtent.width) > MODEL_MAX_3D) {
            if (r.imageExtent.height > 64) r.imageExtent.height = 64;
            if (r.imageExtent.depth > 64) r.imageExtent.depth = 64;
            if (r.imageSubresource.layerCount > 8) r.imageSubresource.layerCount = 8;
         }
         const uint64_t size = rnd() % 4 ? sizes[3 + rnd() % 3] : sizes[rnd() % 8];
         const unsigned v = violations;
         const unsigned calls = run_buffer_image(im, size, &r, rnd() % 2, &errors);
         if (violations != v)
            FAIL("%s buffer %llu offset %llu rows %u/%u aspect %x level %u layers %u+%u offset %d %d %d extent %u %u %u: %s",
                 image_names[im], (unsigned long long)size, (unsigned long long)r.bufferOffset, r.bufferRowLength,
                 r.bufferImageHeight, r.imageSubresource.aspectMask, r.imageSubresource.mipLevel,
                 r.imageSubresource.baseArrayLayer, r.imageSubresource.layerCount, r.imageOffset.x, r.imageOffset.y,
                 r.imageOffset.z, r.imageExtent.width, r.imageExtent.height, r.imageExtent.depth, first_violation);
         if (calls) accepted++; else refused++;
      }
   if (accepted < 20000 || refused < 20000 || walks < 200)
      FAIL("the grid is too narrow: %lu accepted, %lu refused, %lu copies through a buffer", accepted, refused, walks);
   if (getenv("IMAGE_COPY_STATS"))
      printf("%lu accepted, %lu refused, %lu copies through a buffer\n", accepted, refused, walks);
   return bad != 0;
}
"""


HUNK = "/* @@HUNK@@ */"


def _marked(patch: str, path: str) -> str:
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
        raise AssertionError(
            f"the patch leaves {name}() in pieces: change a line of it in every stretch"
        )
    return function


def functions(patch: str) -> str:
    copy = _marked(patch, BASE + "kk_cmd_copy.c")
    limits = _marked(patch, "src/vulkan/runtime/vk_limits.h")
    ranges = _marked(patch, BASE + "kk_image_range.h")
    return "\n".join(
        [
            whole_function(ranges, "kk_buffer_image_offset_valid"),
            whole_function(ranges, "kk_buffer_image_stride_valid"),
            whole_function(ranges, "kk_image_clamp_extent"),
            shared.c_text(copy, r"#define KK_COPY_TEXEL_MAX_B [^\n]*\n"),
            whole_function(copy, "kk_image_max_row_texels"),
            whole_function(limits, "vk_range_fits"),
            shared.c_text(limits, r"struct vk_buffer_image_footprint \{.*?\n\};\n"),
            whole_function(limits, "vk_buffer_image_footprint"),
            shared.c_text(copy, r"struct kk_buffer_image_copy_info \{.*?\n\};\n"),
            whole_function(copy, "kk_image_texels_in_image"),
            whole_function(copy, "kk_image_copy_blocks"),
            whole_function(copy, "kk_image_copy_texels"),
            whole_function(copy, "kk_image_region_in_image"),
            whole_function(copy, "kk_image_copy_plane"),
            whole_function(copy, "kk_image_copy_format"),
            whole_function(copy, "kk_buffer_image_copy_layout"),
            whole_function(copy, "kk_buffer_image_region_fits"),
            whole_function(copy, "kk_cmd_encode_buffer_image"),
            whole_function(copy, "kk_cmd_copy_buffer_image"),
            whole_function(copy, "kk_image_copy_direct"),
            shared.c_text(copy, r"struct kk_image_copy_plan \{.*?\n\};\n"),
            whole_function(copy, "kk_image_copy_plan"),
            whole_function(copy, "copy_through_buffer"),
            whole_function(copy, "copy_image"),
            whole_function(copy, "kk_cmd_copy_images"),
        ]
    )


# Images of the harness, by number: see make_images().
RGBA8, R32, RGBA32F, RGBA8_3D, R32_3D, BC1, RG32, BC1_ODD, RGBA8_1D, BC1_1D, RG32_1D = range(11)
D32S8, RGBA8_X4, D32, S8, TWO_PLANES, UNBOUND = range(11, 17)
R32_X4, THREE_ASPECTS, HUGE, HUGE_R32, VAST, VAST_R32 = range(17, 23)
VAST_LAYERED, VAST_LAYERED_R32, VAST_3D, VAST_3D_R32, RGBA32_UINT, TWO_PLANES_UINT = range(23, 29)


def sub(aspect: int, level: int, base: int, count: int) -> str:
    return f"{{{aspect}, {level}, {base}, {count}}}"


def image_row(name, src, dst, s_sub, s_off, d_sub, d_off, extent, calls=None) -> str:
    row = f'{{"{name}", {src}, {dst}, {{{s_sub}, {{{s_off}}}, {d_sub}, {{{d_off}}}, {{{extent}}}}}'
    return row + (f", {calls}}}," if calls is not None else "},")


# A region of a copy of images that the images have, with the calls of Metal it makes.
# The copies of a through-buffer region are two each (the texture to the buffer, the buffer to the texture).
GOOD_IMAGES = [
    (
        "2D layers at a level",
        RGBA8,
        RGBA8,
        sub(1, 1, 0, 3),
        "4, 4, 0",
        sub(1, 1, 0, 3),
        "8, 0, 0",
        "8, 8, 1",
        3,
    ),
    (
        "2D layers, the rest of them",
        RGBA8,
        RGBA8,
        sub(1, 0, 1, 0xFFFFFFFF),
        "0, 0, 0",
        sub(1, 0, 1, 0xFFFFFFFF),
        "0, 0, 0",
        "64, 48, 1",
        2,
    ),
    (
        "through a buffer, one layer",
        RGBA8,
        R32,
        sub(1, 0, 1, 1),
        "0, 0, 0",
        sub(1, 0, 2, 1),
        "0, 0, 0",
        "16, 16, 1",
        2,
    ),
    (
        "3D to 3D",
        RGBA8_3D,
        RGBA8_3D,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 1, 0, 1),
        "0, 0, 0",
        "8, 8, 4",
        1,
    ),
    (
        "3D to the layers of 2D",
        RGBA8_3D,
        RGBA8,
        sub(1, 0, 0, 1),
        "0, 0, 2",
        sub(1, 0, 0, 3),
        "0, 0, 0",
        "8, 8, 3",
        3,
    ),
    (
        "the layers of 2D to 3D",
        RGBA8,
        RGBA8_3D,
        sub(1, 0, 0, 3),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 5",
        "8, 8, 3",
        3,
    ),
    (
        "3D to the layers of 2D through a buffer",
        R32_3D,
        RGBA8,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 3),
        "0, 0, 0",
        "8, 8, 3",
        6,
    ),
    (
        "3D to 3D through a buffer",
        R32_3D,
        RGBA8_3D,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 8",
        2,
    ),
    (
        "compressed at blocks",
        BC1,
        BC1,
        sub(1, 0, 0, 1),
        "4, 8, 0",
        sub(1, 0, 1, 1),
        "12, 4, 0",
        "16, 8, 1",
        1,
    ),
    (
        "compressed to the blocks of 64 bits",
        BC1,
        RG32,
        sub(1, 1, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 1",
        2,
    ),
    (
        "texels of 128 bits through a buffer",
        RGBA32F,
        RGBA32_UINT,
        sub(1, 0, 1, 1),
        "0, 0, 0",
        sub(1, 0, 2, 1),
        "0, 0, 0",
        "8, 8, 1",
        2,
    ),
    (
        "the blocks of 64 bits to compressed",
        RG32,
        BC1,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "4, 4, 1",
        2,
    ),
    (
        "a level that is no block wide",
        BC1_ODD,
        BC1_ODD,
        sub(1, 0, 0, 2),
        "0, 0, 0",
        sub(1, 0, 0, 2),
        "0, 0, 0",
        "30, 22, 1",
        2,
    ),
    (
        "a compressed 1D image goes through a buffer",
        BC1_1D,
        BC1_1D,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 1, 1),
        "0, 0, 0",
        "32, 1, 1",
        2,
    ),
    (
        "depth and stencil",
        D32S8,
        D32S8,
        sub(6, 1, 0, 2),
        "0, 0, 0",
        sub(6, 1, 0, 2),
        "0, 0, 0",
        "32, 24, 1",
        2,
    ),
    (
        "multisampled",
        RGBA8_X4,
        RGBA8_X4,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "64, 48, 1",
        1,
    ),
    (
        "the second plane",
        TWO_PLANES,
        TWO_PLANES,
        sub(0x20, 1, 0, 1),
        "0, 0, 0",
        sub(0x20, 1, 0, 1),
        "0, 0, 0",
        "16, 12, 1",
        1,
    ),
    (
        "the rest of the layers from the count of them",
        RGBA8,
        RGBA8,
        sub(1, 0, 3, 0xFFFFFFFF),
        "0, 0, 0",
        sub(1, 0, 3, 0xFFFFFFFF),
        "0, 0, 0",
        "8, 8, 1",
        0,
    ),
    (
        "the rest of the layers",
        RGBA8,
        RGBA8,
        sub(1, 0, 1, 0xFFFFFFFF),
        "0, 0, 0",
        sub(1, 0, 1, 2),
        "0, 0, 0",
        "8, 8, 1",
        2,
    ),
    (
        "an empty region",
        RGBA8,
        RGBA8,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "0, 8, 1",
        0,
    ),
    (
        "the blocks of 64 bits to compressed at the edge of a level",
        RG32,
        BC1_ODD,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 6, 1",
        2,
    ),
    (
        "the blocks of 64 bits to compressed 1D",
        RG32_1D,
        BC1_1D,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 1, 1",
        2,
    ),
    (
        "compressed 1D to the blocks of 64 bits",
        BC1_1D,
        RG32_1D,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "32, 1, 1",
        2,
    ),
    (
        "a 1D image in the dimensions it has",
        RGBA8_1D,
        RGBA8_1D,
        sub(1, 0, 0, 1),
        "4, 9, 3",
        sub(1, 1, 0, 1),
        "0, 2, 5",
        "8, 5, 3",
        1,
    ),
    (
        "a 2D image in the dimensions it has",
        RGBA8,
        RGBA8,
        sub(1, 0, 0, 1),
        "4, 9, 3",
        sub(1, 1, 0, 1),
        "0, 2, 5",
        "8, 5, 3",
        1,
    ),
    (
        "slices of a 3D image at a level",
        RGBA8_3D,
        RGBA8_3D,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 1, 0, 1),
        "0, 0, 0",
        "8, 8, 4",
        1,
    ),
    (
        "three layers of 3 GiB",
        HUGE,
        HUGE_R32,
        sub(1, 0, 0, 3),
        "0, 0, 0",
        sub(1, 0, 4, 3),
        "0, 0, 0",
        "16384, 16384, 1",
        6,
    ),
    (
        "a 1D image to a 2D image",
        RGBA8_1D,
        RGBA8,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 1, 1",
        1,
    ),
    (
        "samples of two formats are left out",
        RGBA8_X4,
        R32_X4,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "64, 48, 1",
        0,
    ),
    # An extent of a compressed format that ends inside a block is the blocks
    # it reaches, as far as the edge of the level.
    (
        "a block that is not whole in the extent",
        BC1,
        BC1,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "6, 8, 1",
        1,
    ),
    (
        "a block that is not whole in the height",
        BC1,
        BC1,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 4, 0",
        "8, 6, 1",
        1,
    ),
    (
        "the blocks of a level that is no block wide, not at its edge",
        BC1,
        BC1_ODD,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "32, 24, 1",
        2,
    ),
    (
        "a width past a level that is no block wide",
        BC1,
        BC1_ODD,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "32, 20, 1",
        2,
    ),
    (
        "a height past a level that is no block wide",
        BC1,
        BC1_ODD,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "28, 24, 1",
        2,
    ),
]

# A region the images do not have: no call, and the command buffer fails.
BAD_IMAGES = [
    (
        "a level past the image",
        RGBA8,
        RGBA8,
        sub(1, 4, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "1, 1, 1",
    ),
    (
        "a destination level past the image",
        RGBA8,
        RGBA8,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 4, 0, 1),
        "0, 0, 0",
        "1, 1, 1",
    ),
    (
        "a level at the top of 32 bits",
        RGBA8,
        RGBA8,
        sub(1, 0xFFFFFFFF, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "1, 1, 1",
    ),
    (
        "an extent one texel past the level",
        RGBA8,
        RGBA8,
        sub(1, 1, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "33, 24, 1",
    ),
    (
        "an offset one texel past the level",
        RGBA8,
        RGBA8,
        sub(1, 1, 0, 1),
        "1, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "32, 24, 1",
    ),
    (
        "an offset past the destination",
        RGBA8,
        RGBA8,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "57, 0, 0",
        "8, 8, 1",
    ),
    (
        "a negative offset",
        RGBA8,
        RGBA8,
        sub(1, 0, 0, 1),
        "-1, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "a negative destination offset",
        RGBA8,
        RGBA8,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, -4, 0",
        "8, 8, 1",
    ),
    (
        "an extent at the top of 32 bits",
        RGBA8,
        RGBA8,
        sub(1, 0, 0, 1),
        "8, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "4294967295, 1, 1",
    ),
    (
        "a layer past the image",
        RGBA8,
        RGBA8,
        sub(1, 0, 2, 2),
        "0, 0, 0",
        sub(1, 0, 0, 2),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "a destination layer past the image",
        RGBA8,
        RGBA8,
        sub(1, 0, 0, 2),
        "0, 0, 0",
        sub(1, 0, 2, 2),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "layers at the top of 32 bits",
        RGBA8,
        RGBA8,
        sub(1, 0, 0, 0xFFFFFFFE),
        "0, 0, 0",
        sub(1, 0, 0, 0xFFFFFFFE),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "a base layer past the image with the rest of the layers",
        RGBA8,
        RGBA8,
        sub(1, 0, 4, 0xFFFFFFFF),
        "0, 0, 0",
        sub(1, 0, 4, 0xFFFFFFFF),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "other numbers of layers",
        RGBA8,
        RGBA8,
        sub(1, 0, 0, 3),
        "0, 0, 0",
        sub(1, 0, 0, 2),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "the layers of 2D that are not the depth",
        RGBA8_3D,
        RGBA8,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 3),
        "0, 0, 0",
        "8, 8, 2",
    ),
    (
        "a 3D image of two layers",
        RGBA8_3D,
        RGBA8_3D,
        sub(1, 0, 0, 2),
        "0, 0, 0",
        sub(1, 0, 0, 2),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "slices past the 3D image",
        RGBA8_3D,
        RGBA8,
        sub(1, 0, 0, 1),
        "0, 0, 6",
        sub(1, 0, 0, 3),
        "0, 0, 0",
        "8, 8, 3",
    ),
    (
        "slices past the destination 3D image",
        RGBA8,
        RGBA8_3D,
        sub(1, 0, 0, 3),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 6",
        "8, 8, 3",
    ),
    (
        "a 2D image to a 3D image of the same depth in one layer",
        RGBA8,
        RGBA8_3D,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 2",
    ),
    (
        "a stencil that a colour image has not",
        RGBA8,
        RGBA8,
        sub(4, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "a destination aspect that the image has not",
        RGBA8,
        RGBA8,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(2, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "depth and stencil of a colour image",
        RGBA8,
        RGBA8,
        sub(6, 0, 0, 1),
        "0, 0, 0",
        sub(6, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "the second plane of an image of one",
        RGBA8,
        RGBA8,
        sub(0x20, 0, 0, 1),
        "0, 0, 0",
        sub(0x20, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "the memory plane of a copy",
        RGBA8,
        RGBA8,
        sub(0x80, 0, 0, 1),
        "0, 0, 0",
        sub(0x80, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 1",
    ),
    ("no aspect", RGBA8, RGBA8, sub(0, 0, 0, 1), "0, 0, 0", sub(0, 0, 0, 1), "0, 0, 0", "8, 8, 1"),
    (
        "two aspects of a colour image",
        RGBA8,
        RGBA8,
        sub(3, 0, 0, 1),
        "0, 0, 0",
        sub(3, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "colour of an image of planes",
        TWO_PLANES,
        TWO_PLANES,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "samples that do not match",
        RGBA8,
        RGBA8_X4,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "a multisampled image through a buffer",
        RGBA8_X4,
        R32,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "texels of sizes that do not match",
        RGBA8,
        RGBA32F,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "a block that is not whole at the offset",
        BC1,
        BC1,
        sub(1, 0, 0, 1),
        "2, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "an offset in the middle of a block row",
        BC1,
        BC1,
        sub(1, 0, 0, 1),
        "0, 2, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "4, 4, 1",
    ),
    (
        "a destination offset in the middle of a block",
        BC1,
        BC1,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "2, 0, 0",
        "4, 4, 1",
    ),
    (
        "the blocks of 64 bits to compressed past the level",
        RG32,
        BC1_ODD,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "9, 6, 1",
    ),
    (
        "a plane that the aspects name and the image has not",
        THREE_ASPECTS,
        THREE_ASPECTS,
        sub(0x40, 0, 0, 1),
        "0, 0, 0",
        sub(0x40, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "a base layer of a 3D image",
        RGBA8_3D,
        RGBA8,
        sub(1, 0, 1, 0xFFFFFFFF),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "a destination base layer of a 3D image",
        RGBA8,
        RGBA8_3D,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 1, 0xFFFFFFFF),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "five layers of 5 GiB",
        HUGE,
        HUGE_R32,
        sub(1, 0, 0, 5),
        "0, 0, 0",
        sub(1, 0, 0, 5),
        "0, 0, 0",
        "16384, 16384, 1",
    ),
    (
        "a buffer that holds 2 to the power of 64 bytes",
        VAST,
        VAST_R32,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "2147483648, 2147483648, 1",
    ),
    (
        "copies that make 2 to the power of 64 bytes",
        VAST_LAYERED,
        VAST_LAYERED_R32,
        sub(1, 0, 0, 0x80000000),
        "0, 0, 0",
        sub(1, 0, 0, 0x80000000),
        "0, 0, 0",
        "2147483648, 1, 1",
    ),
    (
        "slices that make 2 to the power of 64 bytes",
        VAST_3D,
        VAST_3D_R32,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "2147483648, 1, 2147483648",
    ),
    (
        "a row of 2 to the power of 33 bytes",
        VAST,
        VAST_R32,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "2147483648, 1, 1",
    ),
    (
        "depth and stencil through a buffer",
        D32S8,
        RG32,
        sub(6, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "an image with no texture",
        UNBOUND,
        RGBA8,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 8, 1",
    ),
    (
        "two rows of a 1D image to a 2D one",
        RGBA8_1D,
        RGBA8,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 2, 1",
    ),
    (
        "a second row of a 1D image from a 2D one",
        RGBA8,
        RGBA8_1D,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 1, 0",
        "8, 1, 1",
    ),
    (
        "an extent past the blocks of a level of no whole block",
        BC1,
        BC1_ODD,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "33, 8, 1",
    ),
    (
        "a height past the blocks of a level of no whole block",
        BC1,
        BC1_ODD,
        sub(1, 0, 0, 1),
        "0, 0, 0",
        sub(1, 0, 0, 1),
        "0, 0, 0",
        "8, 25, 1",
    ),
]

HUGE_LAYERS = (sub(1, 0, 0, 3), "0, 0, 0", sub(1, 0, 4, 3), "0, 0, 0", "16384, 16384, 1")
ONE_LAYER = (sub(1, 0, 0, 1), "0, 0, 0", sub(1, 0, 4, 1), "0, 0, 0", "16384, 16384, 1")
SLICES = (sub(1, 0, 0, 1), "0, 0, 0", sub(1, 0, 0, 1), "0, 0, 0", "8, 8, 8")

# Regions of one command: (name, source, destination, regions, calls of Metal, whether the command buffer fails).
POOL_ROWS = [
    (
        "the texels of a region start where a texel of its size does",
        TWO_PLANES,
        TWO_PLANES_UINT,
        [
            (sub(0x10, 0, 0, 1), "0, 0, 0", sub(0x10, 0, 0, 1), "0, 0, 0", "7, 1, 1"),
            (sub(0x20, 0, 0, 1), "0, 0, 0", sub(0x20, 0, 0, 1), "0, 0, 0", "4, 1, 1"),
        ],
        4,
        False,
    ),
    (
        "the copies of two regions are one after another",
        HUGE,
        HUGE_R32,
        [ONE_LAYER, ONE_LAYER],
        4,
        False,
    ),
    (
        "two regions of 3 GiB take more than the pool takes",
        HUGE,
        HUGE_R32,
        [HUGE_LAYERS, HUGE_LAYERS],
        0,
        True,
    ),
    (
        "two regions of 3 GiB with a region of none between",
        HUGE,
        HUGE_R32,
        [HUGE_LAYERS, ONE_LAYER, HUGE_LAYERS],
        0,
        True,
    ),
    (
        "a region that fails among regions that do not",
        HUGE,
        HUGE_R32,
        [ONE_LAYER, (sub(1, 0, 0, 1), "0, 0, 0", sub(1, 0, 0, 2), "0, 0, 0", "1, 1, 1"), ONE_LAYER],
        4,
        True,
    ),
    (
        "a region that takes 5 GiB among regions that fit",
        HUGE,
        HUGE_R32,
        [
            ONE_LAYER,
            (sub(1, 0, 0, 5), "0, 0, 0", sub(1, 0, 0, 5), "0, 0, 0", "16384, 16384, 1"),
            ONE_LAYER,
        ],
        4,
        True,
    ),
    ("slices of 3D one after another", RGBA8_3D, R32_3D, [SLICES, SLICES], 4, False),
]

GOOD_BUFFERS = [
    (
        "a row as long as the texture type takes",
        RGBA8,
        1 << 20,
        f"{{0, 16384, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{8, 1, 1}}}}",
        1,
    ),
    (
        "a row of a 3D image as long as the texture type takes",
        RGBA8_3D,
        1 << 20,
        f"{{0, 2048, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 2}}}}",
        1,
    ),
    (
        "compressed blocks at the offset of a block",
        BC1,
        16 * 12 * 8 + 8,
        f"{{8, 0, 0, {sub(1, 0, 0, 1)}, {{4, 4, 0}}, {{16, 12, 1}}}}",
        1,
    ),
    (
        "the depth at the offset of a texel of it",
        D32S8,
        64 * 48 * 4 + 4,
        f"{{4, 0, 0, {sub(2, 0, 0, 1)}, {{0, 0, 0}}, {{64, 48, 1}}}}",
        1,
    ),
    (
        "the stencil at an offset of one byte",
        D32S8,
        64 * 48 + 1,
        f"{{1, 0, 0, {sub(4, 0, 0, 1)}, {{0, 0, 0}}, {{64, 48, 1}}}}",
        1,
    ),
    (
        "a level of a layer",
        RGBA8,
        32 * 24 * 4 + 40,
        f"{{40, 0, 0, {sub(1, 1, 1, 1)}, {{0, 0, 0}}, {{32, 24, 1}}}}",
        1,
    ),
    (
        "a row length",
        RGBA8,
        64 * 8 * 4,
        f"{{0, 64, 8, {sub(1, 0, 0, 1)}, {{0, 8, 0}}, {{16, 8, 1}}}}",
        1,
    ),
    (
        "all the layers",
        RGBA8,
        16 * 16 * 4 * 3,
        f"{{0, 0, 0, {sub(1, 2, 0, 0xFFFFFFFF)}, {{0, 0, 0}}, {{16, 12, 1}}}}",
        3,
    ),
    (
        "a 3D image",
        RGBA8_3D,
        16 * 16 * 8 * 4,
        f"{{0, 0, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{16, 16, 8}}}}",
        1,
    ),
    (
        "compressed blocks",
        BC1,
        16 * 12 * 8,
        f"{{0, 0, 0, {sub(1, 0, 0, 1)}, {{4, 4, 0}}, {{16, 12, 1}}}}",
        1,
    ),
    (
        "a level of no whole block",
        BC1_ODD,
        8 * 6 * 8,
        f"{{0, 0, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{30, 22, 1}}}}",
        1,
    ),
    (
        "the depth",
        D32S8,
        64 * 48 * 4,
        f"{{0, 0, 0, {sub(2, 0, 0, 1)}, {{0, 0, 0}}, {{64, 48, 1}}}}",
        1,
    ),
    (
        "the stencil",
        D32S8,
        64 * 48,
        f"{{0, 0, 0, {sub(4, 0, 0, 1)}, {{0, 0, 0}}, {{64, 48, 1}}}}",
        1,
    ),
    (
        "the stencil of an image of it",
        S8,
        64 * 48,
        f"{{0, 0, 0, {sub(4, 0, 0, 1)}, {{0, 0, 0}}, {{64, 48, 1}}}}",
        1,
    ),
    (
        "the second plane",
        TWO_PLANES,
        32 * 24 * 2,
        f"{{0, 0, 0, {sub(0x20, 0, 0, 1)}, {{0, 0, 0}}, {{32, 24, 1}}}}",
        1,
    ),
    (
        "a row longer than the texture type takes",
        RGBA8,
        1 << 20,
        f"{{0, 16385, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{8, 1, 1}}}}",
        1,
    ),
    (
        "a row of a 3D image longer than the texture type takes",
        RGBA8_3D,
        1 << 20,
        f"{{0, 2049, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 2}}}}",
        16,
    ),
    (
        "a slice of more than 32 bits in a buffer of 64 bits",
        RGBA8_3D,
        0xFFFFFFFFFFFFFFFF,
        f"{{0, 0, 0x40000000, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{4, 4, 2}}}}",
        8,
    ),
    (
        "a row longer than a 3D texture takes of a 2D image",
        RGBA8,
        1 << 20,
        f"{{0, 2049, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 1}}}}",
        1,
    ),
    (
        "a block that is not whole in the extent",
        BC1,
        1 << 20,
        f"{{0, 0, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{6, 8, 1}}}}",
        1,
    ),
    (
        "a block past the edge of a level of no whole block",
        BC1_ODD,
        1 << 20,
        f"{{0, 0, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{32, 24, 1}}}}",
        1,
    ),
]

BAD_BUFFERS = [
    (
        "an offset in the middle of a texel",
        RGBA8,
        1 << 20,
        f"{{2, 0, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 1}}}}",
    ),
    (
        "an offset in the middle of a block",
        BC1,
        1 << 20,
        f"{{4, 0, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{16, 12, 1}}}}",
    ),
    (
        "an offset in the middle of a texel of the depth",
        D32S8,
        1 << 20,
        f"{{2, 0, 0, {sub(2, 0, 0, 1)}, {{0, 0, 0}}, {{64, 48, 1}}}}",
    ),
    (
        "a level past the image",
        RGBA8,
        1 << 20,
        f"{{0, 0, 0, {sub(1, 4, 0, 1)}, {{0, 0, 0}}, {{1, 1, 1}}}}",
    ),
    (
        "an extent past the level",
        RGBA8,
        1 << 20,
        f"{{0, 0, 0, {sub(1, 1, 0, 1)}, {{0, 0, 0}}, {{33, 24, 1}}}}",
    ),
    (
        "a layer past the image",
        RGBA8,
        1 << 20,
        f"{{0, 0, 0, {sub(1, 0, 3, 1)}, {{0, 0, 0}}, {{8, 8, 1}}}}",
    ),
    (
        "a region that the buffer does not hold",
        RGBA8,
        8 * 8 * 4 - 1,
        f"{{0, 0, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 1}}}}",
    ),
    (
        "an offset past the buffer",
        RGBA8,
        4096,
        f"{{4090, 0, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 1}}}}",
    ),
    (
        "an offset that wraps",
        RGBA8,
        4096,
        f"{{18446744073709551600ull, 0, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 1}}}}",
    ),
    (
        "a stencil of a colour image",
        RGBA8,
        1 << 20,
        f"{{0, 0, 0, {sub(4, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 1}}}}",
    ),
    (
        "the depth of a colour image",
        RGBA8,
        1 << 20,
        f"{{0, 0, 0, {sub(2, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 1}}}}",
    ),
    (
        "depth and stencil together",
        D32S8,
        1 << 20,
        f"{{0, 0, 0, {sub(6, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 1}}}}",
    ),
    (
        "the stencil of an image of the depth",
        D32,
        1 << 20,
        f"{{0, 0, 0, {sub(4, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 1}}}}",
    ),
    (
        "two colour aspects",
        RGBA8,
        1 << 20,
        f"{{0, 0, 0, {sub(3, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 1}}}}",
    ),
    (
        "the memory plane",
        RGBA8,
        1 << 20,
        f"{{0, 0, 0, {sub(0x80, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 1}}}}",
    ),
    ("no aspect", RGBA8, 1 << 20, f"{{0, 0, 0, {sub(0, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 1}}}}"),
    (
        "the third plane of an image of two",
        TWO_PLANES,
        1 << 20,
        f"{{0, 0, 0, {sub(0x40, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 1}}}}",
    ),
    (
        "a multisampled image",
        RGBA8_X4,
        1 << 20,
        f"{{0, 0, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 1}}}}",
    ),
    (
        "a block that is not whole at the offset",
        BC1,
        1 << 20,
        f"{{0, 0, 0, {sub(1, 0, 0, 1)}, {{2, 0, 0}}, {{8, 8, 1}}}}",
    ),
    (
        "a row shorter than the extent",
        RGBA8,
        1 << 20,
        f"{{0, 4, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 1}}}}",
    ),
    (
        "an image with no texture",
        UNBOUND,
        1 << 20,
        f"{{0, 0, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{8, 8, 1}}}}",
    ),
    (
        "a width past the blocks of a level of no whole block",
        BC1_ODD,
        1 << 20,
        f"{{0, 0, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{33, 22, 1}}}}",
    ),
    (
        "a height past the blocks of a level of no whole block",
        BC1_ODD,
        1 << 20,
        f"{{0, 0, 0, {sub(1, 0, 0, 1)}, {{0, 0, 0}}, {{30, 25, 1}}}}",
    ),
]


def region_text(s_sub, s_off, d_sub, d_off, extent) -> str:
    return f"{{{s_sub}, {{{s_off}}}, {d_sub}, {{{d_off}}}, {{{extent}}}}}"


def pool_rows() -> str:
    out = []
    for name, src, dst, regions, calls, fails in POOL_ROWS:
        text = ", ".join(region_text(*r) for r in regions)
        out.append(
            f'{{"{name}", {src}, {dst}, {len(regions)}, {{{text}}}, {calls}, {"true" if fails else "false"}}},'
        )
    return "\n   ".join(out)


def rows(table, kind: str) -> str:
    out = []
    for row in table:
        if kind == "image":
            name, src, dst, s_sub, s_off, d_sub, d_off, extent, *rest = row
            out.append(
                image_row(
                    name, src, dst, s_sub, s_off, d_sub, d_off, extent, rest[0] if rest else None
                )
            )
        else:
            name, image, size, region, *rest = row
            out.append(
                f'{{"{name}", {image}, {size}ull, {region}' + (f", {rest[0]}}}," if rest else "},")
            )
    return "\n   ".join(out)


def run_harness(function_text: str) -> subprocess.CompletedProcess[str]:
    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    if cc is None:
        raise AssertionError("no C compiler on the path")
    program = (
        HARNESS.replace("@FUNCTIONS@", function_text)
        .replace(
            "@GOOD_IMAGE_ROWS@",
            "static const struct good_image good_images[] = {\n   "
            + rows(GOOD_IMAGES, "image")
            + "\n};",
        )
        .replace(
            "@BAD_IMAGE_ROWS@",
            "static const struct bad_image bad_images[] = {\n   "
            + rows(BAD_IMAGES, "image")
            + "\n};",
        )
        .replace(
            "@POOL_ROWS@",
            "static const struct pool_row pool_rows[] = {\n   " + pool_rows() + "\n};",
        )
        .replace(
            "@GOOD_BUFFER_ROWS@",
            "static const struct good_buffer good_buffers[] = {\n   "
            + rows(GOOD_BUFFERS, "buffer")
            + "\n};",
        )
        .replace(
            "@BAD_BUFFER_ROWS@",
            "static const struct bad_buffer bad_buffers[] = {\n   "
            + rows(BAD_BUFFERS, "buffer")
            + "\n};",
        )
    )
    with tempfile.TemporaryDirectory(prefix="image-copy-") as directory:
        path = Path(directory) / "copy.c"
        binary = Path(directory) / "copy"
        path.write_text(program)
        subprocess.run(
            [
                cc,
                "-std=gnu11",
                "-O1",
                "-g",
                "-fsanitize=undefined",
                "-fno-sanitize-recover=undefined",
                "-Wall",
                # A break may leave a variable unused or a condition in need of parentheses.
                "-Wno-unused-variable",
                "-Wno-unused-function",
                "-Wno-unused-but-set-variable",
                "-Wno-self-assign",
                "-Wno-logical-op-parentheses",
                "-Wno-tautological-compare",
                "-Wno-sign-compare",
                "-Werror",
                str(path),
                "-o",
                str(binary),
            ],
            check=True,
        )
        try:
            return subprocess.run(
                [str(binary)], capture_output=True, text=True, check=False, timeout=60
            )
        except subprocess.TimeoutExpired as expired:
            return subprocess.CompletedProcess(expired.cmd, -9, "", "the harness did not end")


MUTANTS = {
    # kk_image_texels_in_image
    "a level at the count is in the image": (
        "level >= image->vk.mip_levels",
        "level > image->vk.mip_levels",
    ),
    "the level is not looked at": ("if (level >= image->vk.mip_levels)\n      return false;\n", ""),
    "the width is of the first level": (
        "u_minify(plane->layout.width_px, level)",
        "plane->layout.width_px",
    ),
    "the height is of the first level": (
        "u_minify(plane->layout.height_px, level)",
        "plane->layout.height_px",
    ),
    "the depth is of the first level": (
        "u_minify(plane->layout.depth_px, level)",
        "plane->layout.depth_px",
    ),
    "a negative offset is in the image": (
        "offset->x < 0 || offset->y < 0 || offset->z < 0 ||\n       ",
        "",
    ),
    "the end of the width is not looked at": (
        "(uint64_t)offset->x + extent->width > room_x ||\n       ",
        "",
    ),
    "the end of the depth is not looked at": (
        "||\n       (uint64_t)offset->z + extent->depth > depth)",
        ")",
    ),
    "the blocks are always whole": (
        "whole_blocks && block_width > 1\n                              ? ALIGN_NPOT",
        "block_width > 1\n                              ? ALIGN_NPOT",
    ),
    "the block rows are always whole": (
        "whole_blocks && block_height > 1\n                              ? ALIGN_NPOT",
        "block_height > 1\n                              ? ALIGN_NPOT",
    ),
    "an offset in the middle of a block is in": ("offset->x % block_width != 0 ||\n        ", ""),
    "an offset in the middle of a block row is in": (
        "offset->y % block_height != 0 ||\n        ",
        "",
    ),
    "an extent that is no number of blocks is in": (
        "(extent->width % block_width != 0 &&\n         (uint64_t)offset->x + extent->width != width)",
        "false",
    ),
    "an extent that is no number of block rows is in": (
        "(extent->height % block_height != 0 &&\n         (uint64_t)offset->y + extent->height != height)",
        "false",
    ),
    "the layers are not looked at": (
        "   return (uint64_t)subresource->baseArrayLayer + subresource->layerCount <=\n          image->vk.array_layers;",
        "   return true;",
    ),
    "the rest of the layers are not looked at": (
        "return subresource->baseArrayLayer <= image->vk.array_layers;",
        "return true;",
    ),
    "a base layer at the count is in the image": (
        "return subresource->baseArrayLayer <= image->vk.array_layers;",
        "return subresource->baseArrayLayer <= image->vk.array_layers + 1;",
    ),
    "the layers wrap in 32 bits": (
        "(uint64_t)subresource->baseArrayLayer + subresource->layerCount <=",
        "(uint32_t)(subresource->baseArrayLayer + subresource->layerCount) <=",
    ),
    # kk_image_copy_plane
    "an aspect that the image has not is a plane": (
        "util_bitcount(aspects) != 1 || (aspects & ~image->vk.aspects) != 0",
        "util_bitcount(aspects) != 1",
    ),
    "two aspects are a plane": (
        "util_bitcount(aspects) != 1 || (aspects & ~image->vk.aspects) != 0",
        "(aspects & ~image->vk.aspects) != 0",
    ),
    "depth and stencil are taken together everywhere": (
        "return depth_and_stencil && (aspects & ~image->vk.aspects) == 0 ? 0 : -1;",
        "return 0;",
    ),
    "depth and stencil of an image that has one": (
        "(aspects & ~image->vk.aspects) == 0 ? 0 : -1;",
        "true ? 0 : -1;",
    ),
    "a plane the image has not": (
        "return index < image->plane_count ? index : -1;",
        "return index;",
    ),
    # the buffer and the image
    "a multisampled image is copied to a buffer": (
        "plane->layout.sample_count_sa != 1 ||\n       !kk_image_region_in_image",
        "!kk_image_region_in_image",
    ),
    "the region is not looked at in the image": (
        "plane->layout.sample_count_sa != 1 ||\n       !kk_image_region_in_image(image, plane, region, &texels))",
        "plane->layout.sample_count_sa != 1 ||\n       (texels = region->imageExtent, false))",
    ),
    "a row shorter than the extent is copied": (
        "if (row_texels < extent->width || slice_rows < extent->height)",
        "if (false)",
    ),
    "the rows of a slice may be fewer than the extent": (
        "row_texels < extent->width || slice_rows < extent->height",
        "row_texels < extent->width",
    ),
    "the depth is copied as a colour": (
        "if (aspects == VK_IMAGE_ASPECT_DEPTH_BIT) {",
        "if (false) {",
    ),
    "the stencil is copied as a colour": (
        "} else if (aspects == VK_IMAGE_ASPECT_STENCIL_BIT) {",
        "} else if (false) {",
    ),
    "a slice of more than 32 bits in a buffer": (
        " ||\n      (is_3d && layout.slice_stride_B > UINT32_MAX);",
        ";",
    ),
    "a row longer than the texture type takes": (
        "copy.by_rows =\n      !kk_buffer_image_stride_valid(",
        "copy.by_rows =\n      false && !kk_buffer_image_stride_valid(",
    ),
    "an offset in the middle of a texel": (
        "||\n          !kk_buffer_image_offset_valid(\n             kk_buffer_mtl_offset(buffer, region->bufferOffset),\n             copy.texel_B)) {",
        ") {",
    ),
    "the bound of a row is the one of 2D for a 3D image": (
        "image->vk.image_type == VK_IMAGE_TYPE_3D\n                                    ? VK_IMAGE_TYPE_3D\n                                    : VK_IMAGE_TYPE_2D",
        "VK_IMAGE_TYPE_2D",
    ),
    "the bound of a row is the one of 3D for every image": (
        "image->vk.image_type == VK_IMAGE_TYPE_3D\n                                    ? VK_IMAGE_TYPE_3D\n                                    : VK_IMAGE_TYPE_2D",
        "VK_IMAGE_TYPE_3D",
    ),
    "the bound of a row is the one of the image type": (
        "image->vk.image_type == VK_IMAGE_TYPE_3D\n                                    ? VK_IMAGE_TYPE_3D\n                                    : VK_IMAGE_TYPE_2D",
        "image->vk.image_type",
    ),
    "the blocks that cross the edge of the width are not clamped": (
        "plan.dst_size.x = kk_image_clamp_extent(\n         plan.dst_origin.x, plan.dst_size.x,\n         u_minify(dst_plane->layout.width_px, level));",
        "",
    ),
    "the blocks that cross the edge of the height are not clamped": (
        "plan.dst_size.y = kk_image_clamp_extent(\n         plan.dst_origin.y, plan.dst_size.y,\n         u_minify(dst_plane->layout.height_px, level));",
        "",
    ),
    "the pool starts at 8 bytes": (
        "#define KK_COPY_TEXEL_MAX_B 16u",
        "#define KK_COPY_TEXEL_MAX_B 8u",
    ),
    "a region is not given a whole texel of bytes": (
        "plan.buffer_B = align64(plan.buffer_B, KK_COPY_TEXEL_MAX_B);",
        "",
    ),
    "the next region starts where the last copy ended": (
        "return start + plan->buffer_B;",
        "return at;",
    ),
    # kk_image_copy_plan
    "samples that differ are copied": (
        "if (src_plane->layout.sample_count_sa != dst_plane->layout.sample_count_sa)",
        "if (false)",
    ),
    "a 1D image is not copied to a 2D one": (
        "if (src_1d != dst_1d) {",
        "if (src_1d != dst_1d) {\n      return false;",
    ),
    "a 1D source of several rows": ("region->extent.height != 1 ||\n                      ", ""),
    "a row that a 1D destination has not": ("(dst_1d && region->dstOffset.y != 0))", "false)"),
    "the source is not looked at": (
        "!kk_image_texels_in_image(src, src_plane, &region->srcSubresource,\n                                 &src_offset, &src_extent, false) ||\n       ",
        "",
    ),
    "the destination is not looked at": (
        "||\n       !kk_image_texels_in_image(dst, dst_plane, &region->dstSubresource,\n                                 &dst_offset, &dst_extent, whole_blocks))",
        ")",
    ),
    # A destination that Metal copies to is cut to the edge of its level before
    # it is looked at, so whole blocks for it always would change nothing.
    "the layers of the images may differ": (
        "if (src_layers != dst_layers)\n         return false;",
        "",
    ),
    "the layers of 2D need not be the depth": (
        "if ((src_3d ? dst_layers : src_layers) != depth)\n         return false;",
        "",
    ),
    "an image of two layers that is 3D": (
        "src_3d ? depth : 1u});\n   const VkExtent3D dst_given",
        "depth});\n   const VkExtent3D dst_given",
    ),
    # kk_image_copy_blocks, kk_image_copy_texels and the plan's use of them
    "an extent that ends inside a block is left": (
        "return MIN2(ALIGN_NPOT(extent, block), level_size - offset);",
        "return extent;",
    ),
    "the whole blocks go past the edge of the level": (
        "return MIN2(ALIGN_NPOT(extent, block), level_size - offset);",
        "return ALIGN_NPOT(extent, block);",
    ),
    "an extent past the blocks of the level is cut to it": (
        "(uint64_t)offset + extent > ALIGN_NPOT(level_size, block))",
        "false)",
    ),
    "the width is not taken in whole blocks": (
        "util_format_get_blockwidth(plane->layout.format.pipe),\n         u_minify(plane->layout.width_px, level));",
        "1u,\n         u_minify(plane->layout.width_px, level));",
    ),
    "the height is not taken in whole blocks": (
        "util_format_get_blockheight(plane->layout.format.pipe),\n         u_minify(plane->layout.height_px, level));",
        "1u,\n         u_minify(plane->layout.height_px, level));",
    ),
    "images whose blocks end apart are copied straight": (
        "dst_extent.width != src_extent.width ||\n      dst_extent.height != src_extent.height;",
        "false;",
    ),
    "the blocks through a buffer are the destination's": (
        "if (plan.through_buffer)\n      dst_extent = dst_given;",
        "",
    ),
    "the texels of other sizes through a buffer": (
        "util_format_get_blocksize(src_format) !=\n          util_format_get_blocksize(dst_format)",
        "false",
    ),
    "a multisampled image through a buffer": (
        "plan.copies = 0;",
        ";",
    ),
    "samples of two formats fail the command buffer": (
        "plan.copies = 0;",
        "return false;",
    ),
    "a depth stencil image through a buffer without an aspect": (
        "(src_options == MTL_BLIT_OPTION_NONE &&\n           util_format_is_depth_or_stencil(src_format)) ||\n          ",
        "",
    ),
    "a pool of more than 32 bits": (
        "||\n          plan.buffer_B > UINT32_MAX - (KK_COPY_TEXEL_MAX_B - 1u))",
        ")",
    ),
    "the compressed source is not converted": (
        "if (util_format_is_compressed(src_format)) {",
        "if (false) {",
    ),
    "the compressed destination is not converted": (
        "if (util_format_is_compressed(dst_format)) {",
        "if (false) {",
    ),
    "a 3D image has a base layer": (
        "(src_3d && region->srcSubresource.baseArrayLayer != 0) ||\n       (dst_3d && region->dstSubresource.baseArrayLayer != 0)",
        "false",
    ),
    "the layers that walk are the layers": ("plan.copies = depth;", "plan.copies = src_layers;"),
    "the depth that walks is not one": ("plan.src_size.z = 1u;\n      plan.dst_size.z = 1u;", ""),
    "the source does not walk": ("plan.src_walks_z = src_3d;", "plan.src_walks_z = false;"),
    "the destination does not walk": ("plan.dst_walks_z = dst_3d;", "plan.dst_walks_z = false;"),
    "the offsets are the guest's": (
        "vk_image_sanitize_offset(&src->vk, region->srcOffset)",
        "region->srcOffset",
    ),
    # the copies
    "the slab of the buffer wraps": (
        "__builtin_mul_overflow(\n             plan.buffer_stride_B,\n             util_format_get_nblocksy(src_format, src_extent.height),\n             &plan.buffer_slab_B) ||\n          ",
        "(plan.buffer_slab_B = plan.buffer_stride_B * util_format_get_nblocksy(src_format, src_extent.height), false) ||\n          ",
    ),
    "the slices of the buffer wrap": (
        "__builtin_mul_overflow(plan.buffer_slab_B, z, &slabs) ||",
        "(slabs = plan.buffer_slab_B * z, false) ||",
    ),
    "the copies of the buffer wrap": (
        "__builtin_mul_overflow(slabs, plan.copies, &plan.buffer_B) ||",
        "(plan.buffer_B = slabs * plan.copies, false) ||",
    ),
    "the buffer holds one slice of a 3D image": (
        "__builtin_mul_overflow(plan.buffer_slab_B, z, &slabs)",
        "(slabs = plan.buffer_slab_B, false)",
    ),
    "the buffer holds a slab for one layer": (
        "__builtin_mul_overflow(slabs, plan.copies, &plan.buffer_B)",
        "(plan.buffer_B = slabs, false)",
    ),
    "the extent is the guest's": (
        "vk_image_sanitize_extent(&src->vk, region->extent)",
        "region->extent",
    ),
    "the aspect of a region is not looked at": ("      if (index < 0) {", "      if (false) {"),
    "the buffer is not looked at": (
        "!kk_buffer_image_region_fits(cmd, buffer, region, &copy) ||\n          copy.buffer_bytes_B == 0",
        "copy.buffer_bytes_B == 0",
    ),
    "the next region starts inside this one": (
        "at += plan->buffer_slab_B * plan->src_size.z;",
        "at += plan->buffer_slab_B * plan->src_size.z * 2;",
    ),
    "the pool is not looked at": ("buffer_size > UINT32_MAX) {", "false) {"),
    "the pool is cut to 32 bits": (
        "kk_pool_alloc(cmd, (uint32_t)buffer_size, KK_COPY_TEXEL_MAX_B)",
        "kk_pool_alloc(cmd, (uint32_t)(buffer_size & 0xffff), KK_COPY_TEXEL_MAX_B)",
    ),
    "a region that is refused is copied": (
        "      if (!kk_image_copy_plan(src, dst, region, &plan)) {\n         vk_command_buffer_set_error(&cmd->vk,\n                                     VK_ERROR_VALIDATION_FAILED_EXT);\n         continue;\n      }",
        "      if (!kk_image_copy_plan(src, dst, region, &plan)) {\n         vk_command_buffer_set_error(&cmd->vk,\n                                     VK_ERROR_VALIDATION_FAILED_EXT);\n      }",
    ),
    "a copy too many": (
        "for (uint32_t i = 0; i < plan->copies; i++) {\n      mtl_copy_from_texture_to_texture(",
        "for (uint32_t i = 0; i < plan->copies + 1; i++) {\n      mtl_copy_from_texture_to_texture(",
    ),
    "a 2D texture takes bytes per image": (
        "to->layout.depth_px == 1u ? 0u : plan->buffer_slab_B;",
        "plan->buffer_slab_B;",
    ),
}


class ImageCopyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.patch = shared.PATCH.read_text()
        cls.functions = functions(cls.patch)

    def test_the_regions_that_the_images_have_are_copied_and_no_other(self) -> None:
        result = run_harness(self.functions)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_every_break_is_noticed(self) -> None:
        for name, (old, _new) in MUTANTS.items():
            with self.subTest(mutant=name):
                self.assertIn(old, self.functions, "the mutant does not apply")

        def run(item):
            name, (old, new) = item
            return name, run_harness(self.functions.replace(old, new, 1))

        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            for name, result in pool.map(run, MUTANTS.items()):
                with self.subTest(mutant=name):
                    self.assertNotEqual(result.returncode, 0, f"{name} was not detected")


if __name__ == "__main__":
    unittest.main()
