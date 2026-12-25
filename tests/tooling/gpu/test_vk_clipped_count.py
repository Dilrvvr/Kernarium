#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

"""The clips and the range tests that the guest bounds of the Mesa patch share.

Several guards of the Metal Vulkan driver cut an index range a guest chose to
the array it indexes with vk_clipped_count(). Some of the faults they prevent
are accesses of the GPU, which a recording does not run and a row of
gpu-venus-guest-index-bounds does not send: the reset and the copy of the
results of a command buffer, and the timestamps of a pool. This test compiles
the function exactly as the patch adds it and checks it against a count made in
64 bits over a grid of sizes, firsts and counts that includes the top of 32
bits, then breaks it in the ways a reader would and requires every break to
fail. It also requires the sites of those guards to call it.

The commands that read a buffer on the GPU (an indirect draw or dispatch, a
counter, a predicate) fail the command buffer when the range they read does not
lie in the buffer; the same is done for the functions that decide it,
vk_range_fits(), vk_clipped_range() and vk_strided_bytes(), against a count made
in 128 bits over offsets, sizes and strides that include the top of 64 bits,
where a sum in 64 bits wraps to a small one.

A command that reads the commands of an indirect draw from the GPU and takes its
count from there is bound by the lesser of the maximum and that count, so the
draws that do not fit are cut from it (vk_strided_count_fitting()), and the
footprint of a copy between a buffer and an image is formed in 64 bits
(vk_buffer_image_footprint()); both are checked the same way.

The addresses a command names are looked up in the device's memory objects, which
takes a lock and a walk of every allocation. A command buffer keeps the last
objects it found (struct kk_address_cache), so that the lookup of an address in
one of them is a few compares, it forgets them when any memory is freed, and it
remembers every object it found so that a submit can see that one was freed since.
The last class here compiles those functions as the patch adds them (the lookup,
the cache, the draws that fit, the check at a submit), runs them beside a model of
a device that allocates and frees under them, and breaks them in the ways a reader
would.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[3]
PATCH = (
    ROOT
    / "dependencies/patches/mesa"
    / "kosmickrisp-clip-the-indices-a-guest-gives-the-command-buffer-state.patch"
)

HARNESS = r"""
#include <stdint.h>
#include <stdio.h>

%(function)s

int main(void)
{
   static const uint32_t values[] = {
      0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 255, 256,
      257, 4096, 0x7fffffff, 0x80000000, 0x80000001, 0xfffffffd, 0xfffffffe,
      0xffffffff};
   static const uint32_t sizes[] = {0, 1, 2, 4, 8, 16, 32, 64, 256, 0xffffffff};
   unsigned bad = 0;
   for (unsigned s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
      for (unsigned f = 0; f < sizeof(values) / sizeof(values[0]); f++) {
         for (unsigned c = 0; c < sizeof(values) / sizeof(values[0]); c++) {
            const uint32_t size = sizes[s], first = values[f], count = values[c];
            const uint64_t sum = (uint64_t)first + count;
            const uint32_t expected =
               sum <= size ? count : (first < size ? size - first : 0);
            const uint32_t got = vk_clipped_count(size, first, count);
            if (got != expected && bad++ < 4)
               printf("size %%u first %%u count %%u: %%u, expected %%u\n", size,
                      first, count, got, expected);
         }
      }
   }
   return bad != 0;
}
"""

RANGE_HARNESS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

%(functions)s

typedef unsigned __int128 u128;

int main(void)
{
   static const uint64_t wide[] = {
      0, 1, 3, 4, 5, 11, 12, 13, 15, 16, 17, 4093, 4095, 4096, 4097, 0x10000,
      0xffffffffull, 0x100000000ull, 0x7fffffffffffffffull,
      0x8000000000000000ull, 0xfffffffffffffff0ull, 0xfffffffffffffffbull,
      0xfffffffffffffffcull, 0xfffffffffffffffdull, 0xfffffffffffffffeull,
      0xffffffffffffffffull};
   static const uint32_t narrow[] = {
      0, 1, 2, 3, 4, 16, 20, 257, 4096, 0x10000, 0x10001, 0x7fffffff,
      0x80000000, 0xfffffffe, 0xffffffff};
   const unsigned nw = sizeof(wide) / sizeof(wide[0]);
   const unsigned nn = sizeof(narrow) / sizeof(narrow[0]);
   unsigned bad = 0;
   for (unsigned s = 0; s < nw; s++) {
      for (unsigned o = 0; o < nw; o++) {
         for (unsigned b = 0; b < nw; b++) {
            const uint64_t size = wide[s], offset = wide[o], bytes = wide[b];
            const bool fits = bytes == 0 || (u128)offset + bytes <= size;
            if (vk_range_fits(size, offset, bytes) != fits && bad++ < 4)
               printf("fits: size %%llu offset %%llu bytes %%llu\n",
                      (unsigned long long)size, (unsigned long long)offset,
                      (unsigned long long)bytes);
            const uint64_t clipped =
               offset >= size ? 0
               : (u128)bytes < (u128)size - offset ? bytes : size - offset;
            if (vk_clipped_range(size, offset, bytes) != clipped && bad++ < 4)
               printf("clipped: size %%llu offset %%llu range %%llu\n",
                      (unsigned long long)size, (unsigned long long)offset,
                      (unsigned long long)bytes);
         }
      }
   }
   for (unsigned c = 0; c < nn; c++) {
      for (unsigned t = 0; t < nw; t++) {
         for (unsigned e = 0; e < nn; e++) {
            const uint32_t count = narrow[c], element = narrow[e];
            const uint64_t stride = wide[t];
            u128 expected = count == 0 ? 0 : (u128)(count - 1) * stride + element;
            if (expected > UINT64_MAX)
               expected = UINT64_MAX;
            if (vk_strided_bytes(count, stride, element) != expected && bad++ < 4)
               printf("strided: count %%u stride %%llu element %%u\n", count,
                      (unsigned long long)stride, element);
         }
      }
   }
   /* The draws that fit: the most draws, up to the count, that end inside the
    * room, found by halving. */
   for (unsigned r = 0; r < nw; r++) {
      for (unsigned t = 0; t < nw; t++) {
         for (unsigned e = 0; e < nn; e++) {
            for (unsigned c = 0; c < nn; c++) {
               const uint64_t room = wide[r], stride = wide[t];
               const uint32_t element = narrow[e], count = narrow[c];
               uint64_t lo = 0, hi = count;
               while (lo < hi) {
                  const uint64_t mid = lo + (hi - lo + 1) / 2;
                  if ((u128)(mid - 1) * stride + element <= room)
                     lo = mid;
                  else
                     hi = mid - 1;
               }
               /* The specification allows a stride of none for one draw. */
               if (stride == 0 && lo > 1)
                  lo = 1;
               if (vk_strided_count_fitting(room, stride, element, count) != lo &&
                   bad++ < 4)
                  printf("fitting: room %%llu stride %%llu element %%u count %%u\n",
                         (unsigned long long)room, (unsigned long long)stride, element,
                         count);
            }
         }
      }
   }
   /* The footprint of a region, in 128 bits. */
   static const uint32_t dims[] = {0, 1, 3, 4, 16, 257, 0x10000, 0x80000000, 0xffffffff};
   static const uint32_t blocks[][3] = {
      {1, 1, 1}, {1, 1, 4}, {4, 4, 8}, {4, 4, 16}, {5, 3, 7}, {0, 1, 4}, {1, 0, 4}, {1, 1, 0}};
   const unsigned nd = sizeof(dims) / sizeof(dims[0]);
   for (unsigned b = 0; b < sizeof(blocks) / sizeof(blocks[0]); b++) {
      const uint32_t bw = blocks[b][0], bh = blocks[b][1], bb = blocks[b][2];
      for (unsigned a = 0; a < nd; a++)
      for (unsigned h = 0; h < nd; h++)
      for (unsigned x = 0; x < nd; x++)
      for (unsigned y = 0; y < nd; y++)
      for (unsigned z = 0; z < 5; z++)
      for (unsigned l = 0; l < nd; l++) {
         const uint32_t row_length = dims[a], image_height = dims[h];
         const uint32_t width = dims[x], height = dims[y], depth = dims[z], layers = dims[l];
         struct vk_buffer_image_footprint f;
         const bool fits = vk_buffer_image_footprint(bw, bh, bb, row_length, image_height,
                                                     width, height, depth, layers, &f);
         bool want_fits = true;
         u128 want_bytes = 0, want_row = 0, want_slice = 0;
         if (bw == 0 || bh == 0 || bb == 0) {
            want_fits = false;
         } else {
            const u128 per_row = ((u128)row_length + bw - 1) / bw;
            const u128 per_slice = ((u128)image_height + bh - 1) / bh;
            want_row = per_row * bb;
            want_slice = want_row * per_slice;
            if (want_slice > UINT64_MAX) {
               want_fits = false;
            } else if (width && height && depth && layers) {
               const u128 wide_blocks = ((u128)width + bw - 1) / bw;
               const u128 rows = ((u128)height + bh - 1) / bh;
               const u128 slices = (u128)depth * layers;
               want_bytes = (slices - 1) * want_slice + (rows - 1) * want_row +
                            wide_blocks * bb;
               if (want_bytes > UINT64_MAX)
                  want_fits = false;
            }
         }
         if (!want_fits)
            want_bytes = UINT64_MAX;
         const bool bad_fit =
            fits != want_fits || f.bytes != want_bytes ||
            (want_fits && (f.row_stride_B != want_row || f.slice_stride_B != want_slice));
         if (bad_fit && bad++ < 4)
            printf("footprint: block %%ux%%u/%%u row %%u height %%u extent %%ux%%ux%%u layers %%u\n",
                   bw, bh, bb, row_length, image_height, width, height, depth, layers);
      }
   }
   return bad != 0;
}
"""

# What each guard of a GPU-only access must call, and at least how often.
SITES = {
    "a reset of queries, on the host and in a command buffer": (
        "num_queries = vk_clipped_count(pool->vk.query_count, first_index,",
        2,
    ),
    "the availability a timestamp makes available": (
        "vk_clipped_count(pool->vk.query_count, query, kk_mv_query_count(cmd))",
        1,
    ),
    "the copy and the host read of the results of queries": (
        "queryCount = vk_clipped_count(pool->vk.query_count, firstQuery, queryCount);",
        2,
    ),
    "the results of queries that fit in the data": (
        "MIN2((uint64_t)queryCount, (dataSize - result_B) / stride + 1);",
        1,
    ),
    "the slot a timestamp samples at a render stage": (
        "if (slot >= pool->vk.query_count) {",
        1,
    ),
    "the elements a descriptor write counts up from its first": (
        "return vk_clipped_count(UINT32_MAX, first, count);",
        1,
    ),
    "the dynamic buffers a bound set copies": (
        "vk_clipped_count(KK_MAX_DYNAMIC_BUFFERS, start, layout_buffers)",
        1,
    ),
    # A command that reads a buffer on the GPU names the bytes it reads.
    "the counter of a byte-count draw": (
        "if (!vk_command_buffer_has_range(cmd_buffer, buffer, counterBufferOffset,",
        1,
    ),
    "the counters of a begin and an end of transform feedback": ("if (buffer != NULL &&", 1),
    "the arguments of an indirect dispatch": ("sizeof(VkDispatchIndirectCommand)))", 1),
    "the arguments of the draws": ("sizeof(VkDrawIndirectCommand),", 2),
    "the arguments of the indexed draws": ("sizeof(VkDrawIndexedIndirectCommand)", 2),
    "the arguments of the mesh draws": ("sizeof(VkDrawMeshTasksIndirectCommandEXT)", 2),
    "the count of a draw": (
        "vk_command_buffer_has_range(cmd_buffer, count_buffer, countBufferOffset,",
        3,
    ),
    "the predicate of a conditional rendering": ("pConditionalRenderingBegin->offset,", 1),
    "the commands of an indirect draw by address": (
        "vk_strided_bytes(pInfo->drawCount, pInfo->addressRange.stride,",
        2,
    ),
    "the commands of the count draws, which are the lesser of the maximum and the count": (
        "const uint32_t draws = vk_command_buffer_fitting_draws(",
        3,
    ),
    "the commands of an indirect draw by address, cut to the object that holds them": (
        "const uint32_t draws = kk_cmd_fitting_draws(",
        2,
    ),
    "the count of an indirect draw by address": (
        "if (!kk_cmd_range_is_memory(cmd, pInfo->countAddressRange.address,",
        2,
    ),
    "the dimensions of an indirect dispatch by address": (
        "if (!kk_cmd_range_is_memory(cmd, pInfo->addressRange.address,",
        1,
    ),
    "the word of a buffer marker by address": (
        "if (!kk_cmd_range_is_memory(cmd_buffer, pInfo->dstRange.address,",
        1,
    ),
    "the word of a buffer marker": (
        "if (!vk_command_buffer_has_range(cmd_buffer, buffer, dstOffset,",
        1,
    ),
    # A command that names an address is held to one in memory.
    "the counter of a byte-count draw, by address": (
        "!kk_cmd_range_is_memory(cmd, pCounterInfo->addressRange.address,",
        1,
    ),
    "the counters of a begin and an end of transform feedback, by address": (
        "if (address && !kk_cmd_range_is_memory(cmd, address, sizeof(uint32_t)))",
        1,
    ),
    "the buffers of transform feedback, by address": (
        "if (!kk_cmd_range_is_memory(cmd, range.address, range.size))",
        1,
    ),
    "the predicate of a conditional rendering, by address": (
        "cmd, pConditionalRenderingBegin->addressRange.address,",
        1,
    ),
    # A buffer address and a range that a guest's offset cannot take out of it.
    "the address of a buffer at an offset": (
        "return buffer->device_address + MIN2(offset, buffer->size);",
        1,
    ),
    "the range of a buffer from an offset": (
        "return vk_clipped_range(buffer->size, offset, range);",
        1,
    ),
    "the range of a blit of one buffer": ("!vk_range_fits(buffer->vk.size, offset, bytes)) {", 1),
    "the regions of a copy of buffers": (
        "if (!vk_range_fits(src->vk.size, region->srcOffset, region->size) ||",
        1,
    ),
    "the destination of a copy of the results of queries": (
        "if (written_B > dstRange->size ||",
        1,
    ),
    "the destination of a copy of the results in memory": (
        "!kk_cmd_range_is_memory(cmd, dstRange->address, written_B)) {",
        1,
    ),
    # The lookup of an address is a few compares once a command buffer has found
    # the memory object, and a free of memory ends what it found.
    "the lookup of an address in the memory objects": (
        "if (!kk_device_find_memory(dev, address, size, found, &generation))",
        1,
    ),
    "the count of the memory that is freed": ("p_atomic_inc(&dev->address_space.frees);", 1),
    "the cache of a command buffer": (
        "kk_address_cache_find(&cmd->address_cache, frees, address, size)",
        1,
    ),
    # The memory a command buffer named is still there when it is submitted.
    "the memory a recording found, at a submit": ("if (!kk_cmd_memory_is_held(cmd_buffer))", 1),
    "a recording that failed, at a submit": (
        "if (vk_command_buffer_has_error(&cmd_buffer->vk))",
        1,
    ),
    # The index and the vertex buffers by address, and the copies with an image.
    "the index buffer by address": (
        "if (!kk_cmd_fetch_range(cmd, pInfo->addressRange.address,",
        1,
    ),
    "the vertex buffers by address": (
        "if (!kk_cmd_fetch_range(cmd, range.address, range.size, &ranges[i],",
        1,
    ),
    "the range of an index or a vertex buffer, in memory": (
        "if (likely(kk_cmd_find_memory(cmd, address, size, &found)))",
        1,
    ),
    "the footprint of a copy with an image": ("if (!vk_buffer_image_footprint(", 1),
    "the footprint of a copy with a buffer": (
        "!kk_buffer_image_region_fits(cmd, buffer, region, &copy) ||",
        1,
    ),
    "the footprint of a copy with memory, held to the range claimed": (
        "if (info.buffer_bytes_B > region->addressRange.size) {",
        1,
    ),
    "the bytes an update of memory writes": (
        "cmd, (VkDeviceAddressRangeKHR){pDstRange->address, dataSize}, &dst))",
        1,
    ),
    "the index of an indexed draw whose sum wraps in 32 bits": (
        "if (((uint64_t)draw->firstIndex + draw->indexCount) *",
        1,
    ),
    # The draws one command runs: what the device advertises, and one when they
    # are no stride apart, in the sizes of the buffers they fill as well.
    "the draws of the count forms, held to what the device runs": (
        "return kk_cmd_clip_draws(",
        1,
    ),
    "the draws of the plain indirect forms, held to what the device runs": (
        "kk_cmd_clip_draws(pInfo->drawCount, pInfo->addressRange.stride);",
        2,
    ),
    "the limit the device advertises is the limit the draws are held to": (
        ".maxDrawIndirectCount = KK_MAX_DRAW_INDIRECT_COUNT,",
        1,
    ),
    "the sizes of the buffers the draws fill": ("kk_draw_records_B(cmd, data->draw_count,", 5),
    "the address of a draw of a count, in 64 bits": (
        "(uint64_t)draw_id * data->indirect_command.stride",
        1,
    ),
    "the address of a draw the predicate counts, in 64 bits": (
        "draw_base + (uint64_t)i * draw_stride",
        1,
    ),
    # Every place a command buffer takes an address from the application keeps
    # the memory it found it in.
    "the memory a resolved address is found in": (
        "kk_cmd_note_memory(cmd, &found, generation);",
        1,
    ),
    "the memory an address of a copy to an acceleration structure is found in": (
        "!kk_cmd_find_memory(cmd, pInfo->src.deviceAddress,",
        1,
    ),
    # The binds and the copies of the image side.
    "the memory a buffer is bound to holds it": (
        "buffer->vk.size > mem->vk.size - info->memoryOffset",
        1,
    ),
    "the memory an image is bound to holds it": (
        "!kk_image_plane_fits(&image->planes[plane], mem,",
        2,
    ),
    "the mip level of a copy with an image": ("if (level >= image->vk.mip_levels)", 1),
    "the layers of a copy with an image": (
        "return (uint64_t)subresource->baseArrayLayer + subresource->layerCount <=",
        1,
    ),
    "the texels of a copy with an image": ("(uint64_t)offset->x + extent->width > room_x ||", 1),
    "the row length of a copy with an image": (
        "row_texels < extent->width",
        1,
    ),
    "the image height of a copy with an image": (
        "slice_rows < extent->height",
        1,
    ),
    "a region of a copy that cannot be converted fails the command buffer": (
        "if (!kk_buffer_image_copy_layout(image, plane, ",
        2,
    ),
}


def added_lines(text: str) -> str:
    """The lines a patch adds, without the plus sign."""
    return "\n".join(line[1:] for line in text.splitlines() if line.startswith("+"))


def clipped_count_function(patch: str) -> str:
    """vk_clipped_count() as the patch adds it to the runtime."""
    added = added_lines(patch)
    match = re.search(r"static inline uint32_t\nvk_clipped_count\(.*?\n\}\n", added, re.DOTALL)
    if match is None:
        raise AssertionError("the patch does not add vk_clipped_count()")
    return match.group(0)


def function_of(patch: str, name: str, kind: str) -> str:
    """A static inline function as the patch adds it to the runtime."""
    added = added_lines(patch)
    match = re.search(rf"static inline {kind}\n{name}\(.*?\n\}}\n", added, re.DOTALL)
    if match is None:
        raise AssertionError(f"the patch does not add {name}()")
    return match.group(0)


def range_functions(patch: str) -> str:
    added = added_lines(patch)
    struct = re.search(r"struct vk_buffer_image_footprint \{.*?\n\};\n", added, re.DOTALL)
    if struct is None:
        raise AssertionError("the patch does not add the footprint of a copy")
    return "\n".join(
        [
            *(
                function_of(patch, name, kind)
                for name, kind in (
                    ("vk_range_fits", "bool"),
                    ("vk_clipped_range", "uint64_t"),
                    ("vk_strided_bytes", "uint64_t"),
                    ("vk_strided_count_fitting", "uint32_t"),
                )
            ),
            struct.group(0),
            function_of(patch, "vk_buffer_image_footprint", "bool"),
        ]
    )


def missing_sites(patch: str) -> list[str]:
    """The guards whose call the patch does not add, or adds too few times."""
    added = added_lines(patch)
    return [name for name, (text, least) in SITES.items() if added.count(text) < least]


# ---- Every place a command buffer takes an address from an application

# What finds the memory an address is in. Only these functions may use it: a
# command goes through the two that keep what they find in the command buffer.
LOOKUP_PRIMITIVES = (
    "kk_device_resolve_address(",
    "kk_device_find_memory(",
    "kk_find_memory_locked(",
    "address_space.allocations",
    "kk_as_find_placement(",
)
# What a command calls to take an address, each of which keeps the memory it found.
NOTING_CALLS = (
    "kk_cmd_range_is_memory(",
    "kk_cmd_find_memory(",
    # The index and the vertex buffers go through it, which looks a range up with
    # kk_cmd_find_memory.
    "kk_cmd_fetch_range(",
    "kk_cmd_resolve_address(",
    "kk_cmd_fitting_draws(",
    # The builds of acceleration structures go through these, each of which
    # looks a range up with kk_cmd_range_is_memory.
    "kk_as_reads_memory(",
    "kk_as_scratch_in_memory(",
    "kk_as_top_level_reads(",
)
# The names that carry an address from the application.
ADDRESS_TOKENS = re.compile(
    r"addressRange|AddressRange|->dstRange|->srcRange|pDstRange|pSrcRange|[dD]eviceAddress|->address\b"
)
# The functions that use a lookup, and why they may: they are the lookups, or
# they manage the list of memory, or they place an object that was made at an address.
LOOKUP_USERS = {
    ("kk_device_memory.c", "kk_AllocateMemory"),
    ("kk_device_memory.c", "kk_find_memory_locked"),
    ("kk_device_memory.c", "kk_device_resolve_address"),
    ("kk_device_memory.c", "kk_device_find_memory"),
    ("kk_device_memory.c", "kk_device_holds_memory"),
    ("kk_cmd_buffer.c", "kk_cmd_resolve_address"),
    ("kk_cmd_buffer.c", "kk_cmd_find_memory"),
    ("kk_device.c", "kk_CreateDevice"),
    ("kk_device.c", "kk_DestroyDevice"),
    ("kk_acceleration_structure.c", "kk_as_find_placement"),
    ("kk_acceleration_structure.c", "kk_as_place"),
}
# The functions that carry an address and call none of those, with what they do instead.
ADDRESSES_WITHOUT_A_NOTE = {
    # They hand the address to a function that notes the memory.
    ("kk_query_pool.c", "kk_CmdCopyQueryPoolResults"): "kk_cmd_copy_query_pool_results",
    ("kk_query_pool.c", "kk_CmdCopyQueryPoolResultsToMemoryKHR"): "kk_cmd_copy_query_pool_results",
    # They write what an earlier command, which noted it, named.
    ("kk_cmd_buffer.c", "flush_post_render_writes"): "kk_CmdWriteMarkerToMemoryAMD",
    # They keep or answer with an address and do not read or write at one.
    ("kk_cmd_buffer.c", "kk_cmd_note_memory"): "the list of the noted memory",
    ("kk_buffer.c", "kk_GetBufferDeviceAddress"): "answers with an address",
    ("kk_buffer.c", "kk_GetBufferOpaqueCaptureAddress"): "answers with an address",
    ("kk_acceleration_structure.c", "kk_GetAccelerationStructureDeviceAddressKHR"): (
        "answers with an address"
    ),
    ("kk_image.c", "kk_image_plane_report_address_binding"): "reports an address",
    ("kk_image.c", "kk_image_report_address_binding"): "reports an address",
    ("kk_physical_device.c", "kk_get_device_features"): "a feature",
    ("kk_rt_state.c", "slot_store"): "the device's own state",
    # An object made at an address: the creation of an acceleration structure.
    ("kk_acceleration_structure.c", "kk_as_create"): "object creation",
    ("kk_acceleration_structure.c", "kk_CreateAccelerationStructureKHR"): "object creation",
    ("kk_acceleration_structure.c", "kk_CreateAccelerationStructure2KHR"): "object creation",
    # It refuses the command and reads no address.
    ("kk_acceleration_structure.c", "kk_CmdBuildAccelerationStructuresIndirectKHR"): "refuses",
}


def c_functions(text: str) -> list[tuple[str, int, str]]:
    """(name, line, text) of each function of a C file, in the style of Mesa."""
    lines = text.split("\n")
    found = []
    i = 0
    while i < len(lines):
        match = re.match(r"^([A-Za-z_]\w*)\(", lines[i])
        if (
            match
            and i > 0
            and re.match(r"^[A-Za-z_][\w \*]*$", lines[i - 1])
            and not lines[i - 1].startswith("#")
        ):
            j = i
            while j < len(lines) and lines[j] != "}":
                j += 1
            found.append((match.group(1), i + 1, "\n".join(lines[i : j + 1])))
            i = j
        i += 1
    return found


def address_sites_of(file: str, text: str) -> list[str]:
    """What breaks the rule in one file: every address a command takes keeps its memory."""
    broken = []
    for name, line, body in c_functions(text):
        where = f"{file}:{line} {name}"
        if any(use in body for use in LOOKUP_PRIMITIVES):
            if (file, name) not in LOOKUP_USERS:
                broken.append(f"{where} looks for memory and is not one of the lookups")
        elif ADDRESS_TOKENS.search(body) and not any(call in body for call in NOTING_CALLS):
            if (file, name) not in ADDRESSES_WITHOUT_A_NOTE:
                broken.append(f"{where} takes an address and keeps no memory")
    return broken


def address_sites(root: Path) -> list[str]:
    return [
        broken
        for path in sorted(root.glob("kk_*.c"))
        for broken in address_sites_of(path.name, path.read_text())
    ]


def mesa_driver_sources() -> Path | None:
    """The driver's sources, where the dependencies have been prepared."""
    sources = os.environ.get("UML_DEPENDENCY_SOURCE_ROOT") or str(ROOT / "external/sources")
    driver = Path(sources) / "mesa/src/kosmickrisp/vulkan"
    return driver if (driver / "kk_cmd_buffer.c").exists() else None


# ---- The image side of a copy, and what an image or a buffer may be bound to

IMAGE_HARNESS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define MIN2(a, b) ((a) < (b) ? (a) : (b))
static inline uint32_t u_minify(uint32_t value, uint32_t levels)
{
   return MAX2(1u, value >> levels);
}

/* Texels of one block: the block alignment is the subject of another test. */
static inline uint32_t util_format_get_blockwidth(int format) { (void)format; return 1; }
static inline uint32_t util_format_get_blockheight(int format) { (void)format; return 1; }
static inline uint64_t align64(uint64_t value, uint64_t alignment) { return (value + alignment - 1) / alignment * alignment; }
#define ALIGN_NPOT(x, a) (((x) + (a) - 1) / (a) * (a))

#define VK_REMAINING_ARRAY_LAYERS (~0U)
#define VK_IMAGE_TYPE_2D 1
#define VK_IMAGE_TYPE_3D 2
#define VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT 0x20u

typedef struct { uint32_t aspectMask, mipLevel, baseArrayLayer, layerCount; } VkImageSubresourceLayers;
typedef struct { int32_t x, y, z; } VkOffset3D;
typedef struct { uint32_t width, height, depth; } VkExtent3D;
typedef struct {
   VkImageSubresourceLayers imageSubresource;
   VkOffset3D imageOffset;
   VkExtent3D imageExtent;
} VkBufferImageCopy2;

struct kk_image {
   struct { uint32_t mip_levels, array_layers, image_type, create_flags; } vk;
};
struct kk_image_plane {
   uint64_t offset_B;
   struct { uint32_t width_px, height_px, depth_px; uint64_t size_B; struct { int pipe; } format; } layout;
};
struct kk_device_memory {
   struct { uint64_t size; } vk;
};

@FUNCTIONS@

typedef __int128 i128;

/* The rule, one condition at a time and in 128 bits: the mip level is one of the
 * image's, the texels are inside that level, and the layers are inside the image
 * (a 3D image has one, whatever it is made to be seen as). */
static bool
oracle_region(const struct kk_image *image, const struct kk_image_plane *plane,
              const VkBufferImageCopy2 *r)
{
   const i128 level = r->imageSubresource.mipLevel;
   if (level >= (i128)image->vk.mip_levels)
      return false;
   const i128 w = MAX2(1u, plane->layout.width_px >> r->imageSubresource.mipLevel);
   const i128 h = MAX2(1u, plane->layout.height_px >> r->imageSubresource.mipLevel);
   const i128 d = MAX2(1u, plane->layout.depth_px >> r->imageSubresource.mipLevel);
   if (r->imageOffset.x < 0 || r->imageOffset.y < 0 || r->imageOffset.z < 0)
      return false;
   if ((i128)r->imageOffset.x + r->imageExtent.width > w ||
       (i128)r->imageOffset.y + r->imageExtent.height > h ||
       (i128)r->imageOffset.z + r->imageExtent.depth > d)
      return false;
   const i128 base = r->imageSubresource.baseArrayLayer;
   if (r->imageSubresource.layerCount == VK_REMAINING_ARRAY_LAYERS)
      return base <= (i128)image->vk.array_layers;
   return base + r->imageSubresource.layerCount <= (i128)image->vk.array_layers;
}

static bool
oracle_fits(const struct kk_image_plane *plane, const struct kk_device_memory *mem,
            uint64_t offset)
{
   return (i128)offset + plane->offset_B + plane->layout.size_B <= (i128)mem->vk.size;
}

static int bad;
#define FAIL(...) do { bad++; if (bad < 10) printf(__VA_ARGS__); } while (0)

int main(void)
{
   const uint32_t levels[] = {0, 1, 2, 3, 0xffffffffu};
   /* An offset and the extent along the same axis, as the application gives them. */
   const struct { int32_t offset; uint32_t extent; } axis[] = {
      {0, 0},   {0, 1},   {0, 4},   {0, 16},  {0, 17},  {0, 64},  {0, 65},  {1, 63},
      {1, 64},  {16, 16}, {17, 16}, {8, 8},   {63, 1},  {63, 2},  {64, 0},  {64, 1},
      {-1, 1},  {-1, 0xffffffffu},  {INT32_MIN, 0x80000000u},     {INT32_MAX, 0x80000001u},
      {INT32_MAX, 0xffffffffu},     {3, 1},   {2, 2},   {0, 0xffffffffu},
   };
   const unsigned axes = sizeof axis / sizeof *axis;
   const uint32_t bases[] = {0, 1, 2, 3, 0xfffffffeu, 0xffffffffu};
   const uint32_t counts[] = {0, 1, 2, 3, 4, 0xfffffffeu, VK_REMAINING_ARRAY_LAYERS};
   struct { uint32_t type, flags, layers, depth, mips; } images[] = {
      {VK_IMAGE_TYPE_2D, 0, 1, 1, 1},  {VK_IMAGE_TYPE_2D, 0, 3, 1, 3},
      {VK_IMAGE_TYPE_3D, 0, 1, 4, 3},  {VK_IMAGE_TYPE_3D, VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT, 1, 4, 3},
      {VK_IMAGE_TYPE_2D, VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT, 2, 1, 2},
   };
   unsigned long cases = 0, accepted = 0;
   for (unsigned i = 0; i < sizeof images / sizeof *images; i++) {
      struct kk_image image = {.vk = {images[i].mips, images[i].layers, images[i].type, images[i].flags}};
      struct kk_image_plane plane = {.layout = {64, 64, images[i].depth, 0}};
      for (unsigned a = 0; a < 5; a++)
      for (unsigned x = 0; x < axes; x++)
      for (unsigned y = 0; y < axes; y++)
      for (unsigned z = 0; z < axes; z++)
      for (unsigned g = 0; g < 6; g++)
      for (unsigned h = 0; h < 7; h++) {
         VkBufferImageCopy2 r = {
            .imageSubresource = {1, levels[a], bases[g], counts[h]},
            .imageOffset = {axis[x].offset, axis[y].offset, axis[z].offset},
            .imageExtent = {axis[x].extent, axis[y].extent, axis[z].extent},
         };
         VkExtent3D texels;
         const bool got = kk_image_region_in_image(&image, &plane, &r, &texels);
         const bool want = oracle_region(&image, &plane, &r);
         cases++;
         accepted += want;
         /* Texels of one block: a copy is cut to nothing but what it names. */
         if (got && (texels.width != r.imageExtent.width || texels.height != r.imageExtent.height ||
                     texels.depth != r.imageExtent.depth))
            FAIL("image %u level %u: the texels of the copy are not the extent\n", i, levels[a]);
         if (got != want)
            FAIL("image %u level %u offset %d %d %d extent %u %u %u layers %u + %u: %d, expected %d\n", i,
                 levels[a], r.imageOffset.x, r.imageOffset.y, r.imageOffset.z, r.imageExtent.width,
                 r.imageExtent.height, r.imageExtent.depth, bases[g], counts[h], got, want);
      }
   }
   if (accepted < 100)
      FAIL("only %lu of %lu regions are accepted\n", accepted, cases);

   const uint64_t sizes[] = {0, 1, 0x1000, 0x4000, 0x10000, UINT64_MAX};
   const uint64_t memory_offsets[] = {0, 1, 0x1000, 0xc000, 0x10000, 0xfffffffffffff000ull, UINT64_MAX};
   const uint64_t plane_offsets[] = {0, 0x1000, 0x8000, UINT64_MAX};
   for (unsigned a = 0; a < 6; a++)
   for (unsigned b = 0; b < 6; b++)
   for (unsigned c = 0; c < 7; c++)
   for (unsigned d = 0; d < 4; d++) {
      struct kk_image_plane plane = {.offset_B = plane_offsets[d], .layout = {.size_B = sizes[a]}};
      struct kk_device_memory mem = {.vk = {sizes[b]}};
      if (kk_image_plane_fits(&plane, &mem, memory_offsets[c]) != oracle_fits(&plane, &mem, memory_offsets[c]))
         FAIL("plane %llx at %llx + %llx in %llx\n", (unsigned long long)sizes[a],
              (unsigned long long)memory_offsets[c], (unsigned long long)plane_offsets[d],
              (unsigned long long)sizes[b]);
   }
   return bad != 0;
}
"""

IMAGE_MUTANTS = {
    "the mip level at the count is in the image": (
        "if (level >= image->vk.mip_levels)",
        "if (level > image->vk.mip_levels)",
    ),
    "the mip level is not looked at": (
        "if (level >= image->vk.mip_levels)\n      return false;\n",
        "",
    ),
    "the width is of the first mip level": (
        "width = u_minify(plane->layout.width_px, level)",
        "width = plane->layout.width_px",
    ),
    "the height is of the first mip level": (
        "height = u_minify(plane->layout.height_px, level)",
        "height = plane->layout.height_px",
    ),
    "the depth is of the first mip level": (
        "u_minify(plane->layout.depth_px, level)",
        "plane->layout.depth_px",
    ),
    "an offset below the image is in it": (
        "offset->x < 0 || offset->y < 0 || offset->z < 0 ||\n       ",
        "",
    ),
    "a negative x is not looked at": ("offset->x < 0 || ", ""),
    "a negative y is not looked at": ("offset->y < 0 || ", ""),
    "a negative z is not looked at": ("offset->z < 0 ||\n       ", "offset->z < 0 &&\n       "),
    "the sum of x wraps": (
        "(uint64_t)offset->x + extent->width > room_x",
        "offset->x + extent->width > room_x",
    ),
    "the sum of y wraps": (
        "(uint64_t)offset->y + extent->height > room_y",
        "offset->y + extent->height > room_y",
    ),
    "the sum of z wraps": ("(uint64_t)offset->z + extent->depth", "offset->z + extent->depth"),
    "the texels up to the width are out": ("extent->width > room_x", "extent->width >= room_x"),
    "the texels up to the height are out": ("extent->height > room_y", "extent->height >= room_y"),
    "the texels up to the depth are out": ("extent->depth > depth", "extent->depth >= depth"),
    "the width is not looked at": (
        "(uint64_t)offset->x + extent->width > room_x ||\n       ",
        "",
    ),
    "the height is not looked at": (
        "(uint64_t)offset->y + extent->height > room_y ||\n       ",
        "",
    ),
    "the depth is not looked at": ("||\n       (uint64_t)offset->z + extent->depth > depth)", ")"),
    "a 3D image that can be seen as an array has the layers of its depth": (
        "subresource->layerCount <=\n          image->vk.array_layers;",
        "subresource->layerCount <=\n          ((image->vk.image_type == VK_IMAGE_TYPE_3D &&\n"
        "            (image->vk.create_flags & VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT))\n"
        "              ? MAX2(image->vk.array_layers, depth)\n"
        "              : image->vk.array_layers);",
    ),
    "any 3D image has the layers of its depth": (
        "subresource->layerCount <=\n          image->vk.array_layers;",
        "subresource->layerCount <=\n          (image->vk.image_type == VK_IMAGE_TYPE_3D\n"
        "              ? MAX2(image->vk.array_layers, depth)\n"
        "              : image->vk.array_layers);",
    ),
    "every image has its depth as layers": (
        "subresource->layerCount <=\n          image->vk.array_layers;",
        "subresource->layerCount <=\n          MAX2(image->vk.array_layers, depth);",
    ),
    "the remaining layers are the layers of the depth": (
        "return subresource->baseArrayLayer <= image->vk.array_layers;",
        "return subresource->baseArrayLayer <= MAX2(image->vk.array_layers, depth);",
    ),
    "the remaining layers from past the image are in it": (
        "return subresource->baseArrayLayer <= image->vk.array_layers;",
        "return true;",
    ),
    "the remaining layers from the last are out": (
        "return subresource->baseArrayLayer <= image->vk.array_layers;",
        "return subresource->baseArrayLayer < image->vk.array_layers;",
    ),
    "the remaining layers count as layers": (
        "if (subresource->layerCount == VK_REMAINING_ARRAY_LAYERS)\n      return",
        "if (0)\n      return",
    ),
    "the sum of the layers wraps": (
        "return (uint64_t)subresource->baseArrayLayer + subresource->layerCount <=",
        "return subresource->baseArrayLayer + subresource->layerCount <=",
    ),
    "the layers up to the count are out": (
        "subresource->layerCount <=\n          image->vk.array_layers;",
        "subresource->layerCount <\n          image->vk.array_layers;",
    ),
    "the layers are not looked at": (
        "return (uint64_t)subresource->baseArrayLayer + subresource->layerCount <=\n"
        "          image->vk.array_layers;",
        "return true;",
    ),
    "a plane that ends at the memory is out": (
        "plane->layout.size_B <=\n             mem->vk.size - memory_offset - plane->offset_B",
        "plane->layout.size_B <\n             mem->vk.size - memory_offset - plane->offset_B",
    ),
    "the offset of a bind is not looked at": ("memory_offset <= mem->vk.size &&\n          ", ""),
    "the offset of a bind at the end is out": (
        "memory_offset <= mem->vk.size &&",
        "memory_offset < mem->vk.size &&",
    ),
    "the offset of a plane is not looked at": (
        "plane->offset_B <= mem->vk.size - memory_offset &&\n          ",
        "",
    ),
    "the offset of a plane is added to the offset of a bind": (
        "mem->vk.size - memory_offset - plane->offset_B",
        "mem->vk.size - memory_offset",
    ),
    "the plane's size is not looked at": (
        "plane->layout.size_B <=\n             mem->vk.size - memory_offset - plane->offset_B;",
        "true;",
    ),
}


def image_side_functions(patch: str) -> str:
    return "\n".join(
        [
            c_function(
                post_image(patch, "src/kosmickrisp/vulkan/kk_cmd_copy.c"),
                "kk_image_texels_in_image",
            ),
            c_function(
                post_image(patch, "src/kosmickrisp/vulkan/kk_cmd_copy.c"),
                "kk_image_copy_blocks",
            ),
            c_function(
                post_image(patch, "src/kosmickrisp/vulkan/kk_cmd_copy.c"),
                "kk_image_copy_texels",
            ),
            c_function(
                post_image(patch, "src/kosmickrisp/vulkan/kk_cmd_copy.c"),
                "kk_image_region_in_image",
            ),
            c_function(
                post_image(patch, "src/kosmickrisp/vulkan/kk_image.c"), "kk_image_plane_fits"
            ),
        ]
    )


def run_image_harness(
    functions: str, harness: str = IMAGE_HARNESS
) -> subprocess.CompletedProcess[str]:
    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    if cc is None:
        raise AssertionError("no C compiler on the path")
    with tempfile.TemporaryDirectory(prefix="image-side-") as directory:
        path = Path(directory) / "image.c"
        binary = Path(directory) / "image"
        path.write_text(harness.replace("@FUNCTIONS@", functions))
        subprocess.run(
            [
                cc,
                "-std=gnu11",
                "-O1",
                "-Wall",
                # A break may leave a variable unused or a condition in need of
                # parentheses, which is not what it breaks.
                "-Wno-unused-variable",
                "-Wno-unused-function",
                "-Wno-self-assign",
                "-Wno-logical-op-parentheses",
                "-Werror",
                str(path),
                "-o",
                str(binary),
            ],
            check=True,
        )
        return subprocess.run([str(binary)], capture_output=True, text=True, check=False)


# ---- The bytes of the records an indirect draw fills

LOG_OFFSET_HARNESS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

struct kk_image_plane {
   uint64_t offset_B;
};
static inline bool
kk_checked_add_u64(uint64_t a, uint64_t b, uint64_t *out)
{
   return !__builtin_add_overflow(a, b, out);
}

@FUNCTIONS@

int main(void)
{
   const uint64_t offsets[] = {0, 1, 4096, 0x100000000ull, 0x7fffffffffffffffull,
                               0x8000000000000000ull, UINT64_MAX - 1, UINT64_MAX};
   int bad = 0;
   for (unsigned a = 0; a < sizeof offsets / sizeof *offsets; a++)
      for (unsigned b = 0; b < sizeof offsets / sizeof *offsets; b++) {
         struct kk_image_plane plane = {offsets[b]};
         const unsigned __int128 sum = (unsigned __int128)offsets[a] + offsets[b];
         const uint64_t want = sum > UINT64_MAX ? UINT64_MAX : (uint64_t)sum;
         const uint64_t got = kk_image_plane_offset_in_memory_for_log(&plane, offsets[a]);
         if (got != want) {
            bad++;
            printf("%llu + %llu logs %llu\n", (unsigned long long)offsets[a],
                   (unsigned long long)offsets[b], (unsigned long long)got);
         }
      }
   return bad != 0;
}
"""

LOG_OFFSET_MUTANTS = {
    "the sum that wraps is logged as the small number it wraps to": (
        "return UINT64_MAX;",
        "return offset_B;",
    ),
    "the offset of the plane is left out": (
        "kk_checked_add_u64(memory_offset, plane->offset_B, &offset_B)",
        "kk_checked_add_u64(memory_offset, 0, &offset_B)",
    ),
}

RECORDS_HARNESS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define unlikely(x) (x)
#define VK_ERROR_OUT_OF_DEVICE_MEMORY (-2)
struct kk_cmd_buffer {
   struct { int error; } vk;
};
static void
vk_command_buffer_set_error(void *vk, int error)
{
   *(int *)vk = error;
}

@FUNCTIONS@

typedef unsigned __int128 u128;

static int bad;
#define FAIL(...) do { bad++; if (bad < 10) printf(__VA_ARGS__); } while (0)

int main(void)
{
   const uint64_t counts[] = {
      0, 1, 2, 3, 1023, 65535, 65536, 0x7fffffffull, 0x80000000ull, 0xffffffffull,
      0x100000000ull, 0x100000001ull, 0x1000000000000001ull, 0x8000000000000001ull, UINT64_MAX,
   };
   const uint32_t sizes[] = {1, 4, 16, 20, 24, 1024, 0x10000, 0x40000000u, 0x80000000u, 0xffffffffu};
   for (unsigned a = 0; a < sizeof counts / sizeof *counts; a++)
      for (unsigned b = 0; b < sizeof sizes / sizeof *sizes; b++) {
         struct kk_cmd_buffer cmd = {{0}};
         uint32_t bytes = 0xdeadbeef;
         const u128 total = (u128)counts[a] * sizes[b];
         const bool want = total <= UINT32_MAX;
         const bool got = kk_draw_records_B(&cmd, counts[a], sizes[b], &bytes);
         if (got != want || (want && bytes != (uint32_t)total) || (!want && bytes != 0xdeadbeef) ||
             (want && cmd.vk.error != 0) || (!want && cmd.vk.error != VK_ERROR_OUT_OF_DEVICE_MEMORY))
            FAIL("%llu records of %u bytes: %d, bytes %x, error %d\n", (unsigned long long)counts[a],
                 sizes[b], got, bytes, cmd.vk.error);
      }
   return bad != 0;
}
"""

RECORDS_MUTANTS = {
    "a count past 32 bits is not looked at": ("count > UINT32_MAX ||", ""),
    "the product is in 32 bits": (
        "const uint64_t total = count * size;",
        "const uint32_t total = count * size;",
    ),
    "a product at the top of 32 bits is out": ("total > UINT32_MAX", "total >= UINT32_MAX"),
    "a product past 32 bits is in": ("total > UINT32_MAX", "total > UINT32_MAX + 1ull"),
    "no error": ("vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_DEVICE_MEMORY);", ""),
    "the bytes are cut": ("*bytes = (uint32_t)total;", "*bytes = (uint16_t)total;"),
    "the bytes are written when they do not fit": (
        "if (unlikely(",
        "*bytes = 0;\n   if (unlikely(",
    ),
}


# kk_cmd_fetch_range() and kk_calculate_vbo_clamp() as the patch leaves them,
# over two memory objects 4 GiB apart and a grid of bindings. What the clamp
# leaves to the shader is held to the arithmetic of kk_nir_lower_vbo.c: the
# offset of an element is counted in 32 bits, in bytes or in whole components.
FETCH_HARNESS = r"""
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#define DIV_ROUND_UP(a, b) (((a) + (b) - 1) / (b))
#define likely(x) (x)
#define VK_ERROR_VALIDATION_FAILED_EXT (-1)

enum pipe_format { R8, RG8, R16, RGB16, R32, RGB32, RGBA32, FORMATS };
static const unsigned blocks[FORMATS] = {1, 2, 2, 6, 4, 12, 16};
static const unsigned components[FORMATS] = {1, 1, 2, 2, 4, 4, 4};
static unsigned util_format_get_blocksize(enum pipe_format f) { return blocks[f]; }
static unsigned kk_vbo_interchange_alignment(enum pipe_format f) { return components[f]; }

struct kk_addr_range { uint64_t addr; uint64_t range; };
struct kk_memory_extent { uint64_t address; uint64_t size; };
struct vk_command_buffer { int error; };
struct kk_cmd_buffer { struct vk_command_buffer vk; };

static void
vk_command_buffer_set_error(struct vk_command_buffer *vk, int error)
{
   vk->error = error;
}

#define FIRST 0x200000000ull
#define SECOND (FIRST + (1ull << 32))
#define OBJECT 4096ull

static bool
kk_cmd_find_memory(struct kk_cmd_buffer *cmd, uint64_t address, uint64_t size,
                   struct kk_memory_extent *found)
{
   const uint64_t objects[2] = {FIRST, SECOND};
   for (unsigned i = 0; i < 2; i++) {
      if (address >= objects[i] && address - objects[i] < OBJECT &&
          size <= OBJECT - (address - objects[i])) {
         *found = (struct kk_memory_extent){objects[i], OBJECT};
         return true;
      }
   }
   (void)cmd;
   return false;
}

@FUNCTIONS@

static unsigned failures;

static void
range(const char *what, uint64_t address, uint64_t size, bool index, bool accepted,
      uint64_t to, uint64_t bytes, uint64_t front)
{
   struct kk_cmd_buffer cmd = {{0}};
   struct kk_addr_range got;
   uint64_t lead = 99;
   const bool ok = kk_cmd_fetch_range(&cmd, address, size, &got, index ? NULL : &lead);
   if (ok != accepted || (cmd.vk.error != 0) == accepted ||
       (accepted && (got.addr != to || got.range != bytes || (!index && lead != front)))) {
      printf("range: %s\n", what);
      failures++;
   }
}

/* The offset the shader reads element `el` at. */
static uint64_t
reads(bool byte_strides, uint32_t el, uint32_t stride, unsigned align)
{
   if (byte_strides)
      return (uint32_t)(el * stride);
   return (uint64_t)(uint32_t)(el * (stride / align)) * align;
}

static void
clamp(enum pipe_format format, bool byte_strides, uint64_t size, uint32_t stride,
      uint32_t offset, uint64_t lead, uint64_t zeros)
{
   const uint64_t vbuf = 0x1000000000ull;
   uint64_t base = 1;
   uint32_t first = 7;
   const uint32_t last = kk_calculate_vbo_clamp(vbuf, zeros, format, byte_strides, size,
                                                stride, offset, lead, &base, &first);
   const unsigned element = blocks[format], align = components[format];
   const uint64_t step = byte_strides ? stride : stride - stride % align;
   /* The bytes of an offset that the shader's 32 bits reach. */
   const uint64_t reach = byte_strides ? (uint64_t)UINT32_MAX - (element - 1)
                                       : (uint64_t)UINT32_MAX * align;
   const uint64_t sum = (uint64_t)offset + element;
   /* The elements inside the range by its stride that the shader reads in memory. */
   bool any = false;
   uint64_t low = 0, high = 0;
   if (size >= sum) {
      high = stride ? MIN2((size - sum) / stride, UINT32_MAX) : UINT32_MAX;
      if (offset >= lead) {
         any = true;
      } else if (step) {
         low = DIV_ROUND_UP(lead - offset, step);
         any = low <= high;
      }
   }
   const bool whole = size >= sum && size - sum <= reach;
   /* Nothing to fetch: every element is outside and the load reads zeros. */
   const bool nothing =
      last == 0 && (zeros ? first == 1 && base + reads(byte_strides, 1, stride, align) == zeros
                          : first == 0 && base == 0);
   bool ok = true;
   if (!any) {
      ok = nothing;
   } else if (nothing) {
      ok = !whole;
   } else {
      ok = first <= last && base == vbuf + offset && first == low && last <= high &&
           (!whole || last == high);
      const uint32_t ends[2] = {first, last};
      for (unsigned i = 0; ok && i < 2; i++) {
         const uint64_t at = reads(byte_strides, ends[i], stride, align);
         ok = at == (uint64_t)ends[i] * step &&
              (!byte_strides || at <= UINT32_MAX - (element - 1)) &&
              offset + at >= lead && offset + at + element <= size;
      }
   }
   if (!ok && failures++ < 8) {
      printf("clamp: format %d bytes %d size %llu stride %u offset %u lead %llu zeros %d: "
             "first %u last %u\n", format, byte_strides, (unsigned long long)size, stride,
             offset, (unsigned long long)lead, zeros != 0, first, last);
   }
}

int
main(void)
{
   range("inside", FIRST + 16, 100, false, true, FIRST + 16, 100, 0);
   range("empty", 0, 0, false, true, 0, 0, 0);
   range("signed offset", FIRST - 16, 116, false, true, FIRST - 16, 116, 16);
   range("signed offset of an index buffer", FIRST - 16, 116, true, false, 0, 0, 0);
   range("far in front", FIRST - 65536, 65544, false, true, FIRST - 65536, 65544, 65536);
   range("past the end", SECOND + OBJECT + 16, 0xfffffff0u, false, true, 0, 0, 0);
   range("past the end of an index buffer", SECOND + OBJECT + 16, 0xfffffff0u, true, true,
         0, 0, 0);
   range("past the end, ending in another object", FIRST + OBJECT + 16, 0xfffffff0u, false,
         true, 0, 0, 0);
   range("across the end", FIRST + OBJECT - 4, 64, false, false, 0, 0, 0);
   range("nowhere", FIRST + 2 * OBJECT, 64, false, false, 0, 0, 0);
   range("no address", 0, 64, false, false, 0, 0, 0);
   range("from in front to past the end", FIRST - 16, OBJECT + 32, false, false, 0, 0, 0);
   range("4 GiB of nothing", 0x10000, 0xffffffe0u, false, false, 0, 0, 0);

   const uint64_t sizes[] = {0, 1, 3, 4, 12, 16, 64, 4096, 65552, 0xfffffff0ull, 0xffffffffull,
                             1ull << 32, (1ull << 32) + 124, (1ull << 34) + 4096};
   const uint64_t leads[] = {0, 1, 4, 12, 16, 65536, (1ull << 32) - 64, (1ull << 32) + 60};
   const uint32_t strides[] = {0, 1, 2, 3, 4, 6, 8, 12, 16, 2048, 65536, 0x80000000u,
                               0xfffffffcu, 0xffffffffu};
   const uint32_t offsets[] = {0, 1, 2, 4, 8, 16, 2047, 0x7ffffffcu, 0xfffffffcu, 0xffffffffu};
   for (unsigned f = 0; f < FORMATS; f++)
      for (unsigned b = 0; b < 2; b++)
         for (unsigned n = 0; n < sizeof(sizes) / sizeof(sizes[0]); n++)
            for (unsigned l = 0; l < sizeof(leads) / sizeof(leads[0]); l++) {
               if (leads[l] != 0 && leads[l] >= sizes[n])
                  continue;
               for (unsigned s = 0; s < sizeof(strides) / sizeof(strides[0]); s++)
                  for (unsigned o = 0; o < sizeof(offsets) / sizeof(offsets[0]); o++)
                     for (unsigned z = 0; z < 2; z++)
                        clamp((enum pipe_format)f, b != 0, sizes[n], strides[s], offsets[o],
                              leads[l], z ? 0x3000000000ull : 0);
            }
   printf("%u failures\n", failures);
   return failures != 0;
}
"""

# Each break must make the harness of the fetched ranges fail.
FETCH_MUTANTS = {
    "a wrapped range is taken for one in front": (
        "if (size > INT32_MAX && size <= UINT32_MAX &&",
        "if (!lead && size > INT32_MAX && size <= UINT32_MAX &&",
    ),
    "a wrapped range is bound": ("*range = (struct kk_addr_range){0};", ""),
    "the first element is counted by the stride": (
        "DIV_ROUND_UP(lead_B - offset_B, step_B)",
        "DIV_ROUND_UP(lead_B - offset_B, stride_B)",
    ),
    "the stride is not rounded": (
        "byte_strides ? stride_B : stride_B - stride_B % align_B;",
        "stride_B;",
    ),
    "the bytes of a stride are not counted": (
        "byte_strides ? stride_B : stride_B - stride_B % align_B;",
        "stride_B - stride_B % align_B;",
    ),
    "the sum of the offset and the element wraps": (
        "const uint64_t subtracted_B = (uint64_t)offset_B + elsize_B;",
        "const uint32_t subtracted_B = offset_B + elsize_B;",
    ),
    "the size is taken in 32 bits": (
        "bool byte_strides, uint64_t size_B,",
        "bool byte_strides, uint32_t size_B,",
    ),
    "the room is not cut to the shader's reach": (
        "MIN2(size_B - subtracted_B, reach_B)",
        "size_B - subtracted_B",
    ),
    "components reach no farther than bytes": (
        ": (uint64_t)UINT32_MAX * align_B;",
        ": (uint64_t)UINT32_MAX;",
    ),
    "with nothing to fetch element 0 is inside": ("*first_out = zeros ? 1 : 0;", "*first_out = 0;"),
}


def compiler() -> str:
    found = shutil.which("c++") or shutil.which("clang++")
    if found is None:
        raise AssertionError("no C++ compiler on the path")
    return found


def run_harness(function: str, harness: str = HARNESS) -> subprocess.CompletedProcess[str]:
    with tempfile.TemporaryDirectory(prefix="clipped-count-") as directory:
        source = Path(directory) / "clip.cpp"
        binary = Path(directory) / "clip"
        source.write_text(harness % {"function": function, "functions": function})
        subprocess.run(
            [compiler(), "-std=c++20", "-O1", "-Wall", "-Werror", str(source), "-o", str(binary)],
            check=True,
        )
        return subprocess.run([str(binary)], capture_output=True, text=True, check=False)


# Each break replaces a part of the function and must make the harness fail.
MUTANTS = {
    "only the end of the array is past it": ("first >= size", "first == size"),
    "a first past the array is not checked": ("if (first >= size)\n      return 0;\n", ""),
    "the count is never cut": (
        "return count < size - first ? count : size - first;",
        "return count;",
    ),
    "the count is always cut": (
        "return count < size - first ? count : size - first;",
        "return size - first;",
    ),
    "the room is the whole array": ("size - first", "size"),
    "the sum is formed in 32 bits": (
        "return count < size - first ? count : size - first;",
        "return first + count > size ? size - first : count;",
    ),
    "a first past the array has one": ("return 0;", "return 1;"),
}


# The breaks of the range functions, each of which a command that reads past a
# buffer would take for one that does not.
RANGE_MUTANTS = {
    "the sum of the offset and the bytes wraps": (
        "(offset <= size && bytes <= size - offset)",
        "(offset + bytes <= size)",
    ),
    "a range of no bytes is checked": ("return bytes == 0 || (", "return ("),
    "an offset past the buffer is not checked": ("offset <= size && ", ""),
    "the bytes may fill the buffer from past its end": (
        "bytes <= size - offset)",
        "bytes <= size)",
    ),
    "the clip keeps a range that starts past the end": (
        "if (offset >= size)\n      return 0;",
        "if (offset >= size)\n      return range;",
    ),
    "the clip never cuts": (
        "return range < size - offset ? range : size - offset;",
        "return range;",
    ),
    "the clip always cuts": (
        "return range < size - offset ? range : size - offset;",
        "return size - offset;",
    ),
    "the strides add up in 32 bits": (
        "return (uint64_t)(count - 1) * stride + element;",
        "return (uint32_t)((count - 1) * stride + element);",
    ),
    "the last element takes a stride": (
        "return (uint64_t)(count - 1) * stride + element;",
        "return (uint64_t)count * stride + element;",
    ),
    "the first element takes a stride": (
        "return (uint64_t)(count - 1) * stride + element;",
        "return (uint64_t)(count - 1) * stride;",
    ),
    "a sum past 64 bits wraps": (
        "   if (count > 1 && stride > (UINT64_MAX - element) / (count - 1))\n"
        "      return UINT64_MAX;\n",
        "",
    ),
    "the sum that just overflows is let through": (
        "(UINT64_MAX - element) / (count - 1)",
        "UINT64_MAX / (count - 1)",
    ),
    "none is more than none": (
        "if (count == 0)\n      return 0;",
        "if (count == 0)\n      return element;",
    ),
    # The draws that fit in a buffer.
    "a draw that needs more room than there is is counted": (
        "if (count == 0 || room < element)",
        "if (count == 0)",
    ),
    "a stride of none puts every draw on the first": (
        "   if (stride == 0)\n      return 1;\n",
        "   if (stride == 0)\n      return count;\n",
    ),
    "the first draw is not counted": (
        "(uint32_t)after_the_first + 1 : count;",
        "(uint32_t)after_the_first : count;",
    ),
    "the last draw takes a stride": (
        "const uint64_t after_the_first = (room - element) / stride;",
        "const uint64_t after_the_first = room / stride;",
    ),
    "the draws that fit are never cut to the count": (
        "return after_the_first < count - 1 ? (uint32_t)after_the_first + 1 : count;",
        "return (uint32_t)after_the_first + 1;",
    ),
    "the draws that fit are always cut": (
        "return after_the_first < count - 1 ? (uint32_t)after_the_first + 1 : count;",
        "(void)after_the_first;\n   return count;",
    ),
    "the draws that fit are counted with a sum that wraps": (
        "const uint64_t after_the_first = (room - element) / stride;\n"
        "   return after_the_first < count - 1 ? (uint32_t)after_the_first + 1 : count;",
        "const uint64_t fitting = 1 + (room - element) / stride;\n"
        "   return fitting < count ? (uint32_t)fitting : count;",
    ),
    # The footprint of a copy between a buffer and an image.
    "the footprint of a format with no block is formed": (
        "   if (block_width == 0 || block_height == 0 || block_bytes == 0) {",
        "   if (0) {",
    ),
    "a row is rounded down to the blocks": (
        "((uint64_t)row_length + block_width - 1) / block_width;",
        "(uint64_t)row_length / block_width;",
    ),
    "a slice is rounded down to the blocks": (
        "((uint64_t)image_height + block_height - 1) / block_height;",
        "(uint64_t)image_height / block_height;",
    ),
    "the extent is rounded down to the blocks": (
        "((uint64_t)width + block_width - 1) / block_width;",
        "(uint64_t)width / block_width;",
    ),
    "the last row takes a whole row": (
        "blocks_wide * block_bytes",
        "out->row_stride_B + 0 * blocks_wide * block_bytes",
    ),
    "the layers are not counted": (
        "const uint64_t slices = (uint64_t)depth * layers;",
        "const uint64_t slices = depth;",
    ),
    "a region of no layer reaches a byte": (
        "if (width == 0 || height == 0 || depth == 0 || layers == 0)",
        "if (width == 0 || height == 0 || depth == 0)",
    ),
    "the size of a slice wraps": (
        "   if (__builtin_mul_overflow(out->row_stride_B, rows_per_slice,\n"
        "                              &out->slice_stride_B)) {",
        "   __builtin_mul_overflow(out->row_stride_B, rows_per_slice,\n"
        "                          &out->slice_stride_B);\n   if (0) {",
    ),
    "the sum of the bytes wraps": (
        "__builtin_add_overflow(out->bytes, blocks_wide * block_bytes,\n"
        "                              &out->bytes)) {",
        "((out->bytes += blocks_wide * block_bytes), 0)) {",
    ),
    "the slices are formed in 32 bits": (
        "__builtin_mul_overflow(slices - 1, out->slice_stride_B, &past_slices)",
        "((past_slices = (uint32_t)(slices - 1) * out->slice_stride_B), 0)",
    ),
}


MODEL_HARNESS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t VkDeviceAddress;
typedef uint64_t VkDeviceSize;
typedef int VkResult;
typedef unsigned __int128 u128;

#define VK_ERROR_VALIDATION_FAILED_EXT (-1000011001)
#define VK_ERROR_OUT_OF_HOST_MEMORY (-1)
#define VK_ERROR_TOO_MANY_OBJECTS (-10)
#define likely(x) (x)
#define unlikely(x) (x)
static unsigned atomic_reads;
#define p_atomic_read(p) (atomic_reads++, *(p))
#define MIN2(a, b) ((a) < (b) ? (a) : (b))

/* What kk_private.h and kk_cmd_buffer.h define, as the patch gives them; the
 * list of the memory a recording noted is made short to try its limit. */
#define KK_MAX_DRAW_INDIRECT_COUNT UINT16_MAX
#ifndef KK_CAP
#define KK_CAP 4096u
#endif
#define KK_MAX_NOTED_MEMORY KK_CAP

typedef struct {
   uint64_t address;
   uint64_t size;
} VkDeviceAddressRangeKHR;
typedef void mtl_buffer;
struct kk_device_address {
   mtl_buffer *buffer;
   size_t offset;
};

/* util_dynarray, as far as the functions use it. */
struct util_dynarray {
   void *data;
   size_t size;
   size_t capacity;
};

static void *
dynarray_grow(struct util_dynarray *array, size_t bytes)
{
   if (array->size + bytes > array->capacity) {
      array->capacity = (array->size + bytes) * 2;
      array->data = realloc(array->data, array->capacity);
   }
   void *slot = (char *)array->data + array->size;
   array->size += bytes;
   return slot;
}
#define util_dynarray_grow(a, T, n) ((T *)dynarray_grow((a), sizeof(T) * (n)))
#define util_dynarray_num_elements(a, T) ((a)->size / sizeof(T))
#define util_dynarray_clear(a) ((a)->size = 0)
#define util_dynarray_foreach(a, T, elem)                                     \
   for (T *elem = (T *)(a)->data;                                             \
        elem < (T *)((char *)(a)->data + (a)->size); elem++)

/* The device: a list of memory objects, the count of the ones freed, and how
 * often the lock of the address space was taken. */
struct kk_bo {
   uint64_t gpu;
   void *map;
};

struct kk_device_memory {
   struct { uint64_t size; } vk;
   struct kk_bo *bo;
   struct kk_device_memory *address_space_link;
   struct kk_bo bo_storage;
   unsigned id;
};

#define list_for_each_entry(T, pos, head, member)                             \
   for (T *pos = (head)->first; pos; pos = pos->member)

struct kk_device {
   struct {
      struct { struct kk_device_memory *first; } allocations;
      int mutex;
      uint64_t frees;
   } address_space;
   unsigned locks;
};
#define simple_mtx_lock(m) ((void)(m), dev->locks++)
#define simple_mtx_unlock(m) ((void)(m))

struct vk_command_buffer {
   VkResult error;
};

static void
vk_command_buffer_set_error(struct vk_command_buffer *cmd, VkResult error)
{
   if (cmd->error == 0)
      cmd->error = error;
}

@TYPES@

struct kk_cmd_buffer {
   struct vk_command_buffer vk;
   struct kk_device *dev;
   struct kk_address_cache address_cache;
   struct kk_memory_extent meta_range;
   struct util_dynarray checked_memory;
   uint64_t checked_frees;
   bool memory_freed;
};

static struct kk_device *
kk_cmd_buffer_device(struct kk_cmd_buffer *cmd)
{
   return cmd->dev;
}

@FUNCTIONS@

static struct kk_cmd_buffer *
new_cmd_buffer(struct kk_device *dev)
{
   struct kk_cmd_buffer *cmd = calloc(1, sizeof(*cmd));
   cmd->dev = dev;
   return cmd;
}

static void
reset_error(struct kk_cmd_buffer *cmd)
{
   cmd->vk.error = 0;
}

static int
error_of(const struct kk_cmd_buffer *cmd)
{
   return cmd->vk.error;
}

static unsigned
noted_count(struct kk_cmd_buffer *cmd)
{
   return util_dynarray_num_elements(&cmd->checked_memory, struct kk_memory_extent);
}

#define SLOTS 10
#define IDS 65536

struct world {
   struct kk_device dev;
   struct kk_device_memory *slot[SLOTS];
   unsigned serial;
   bool live_id[IDS];
};

/* The slots are in turn at the address 0, in the first of the address space,
 * and at the top of it. */
static uint64_t
slot_base(unsigned s)
{
   return s == 0 ? 0 : s == SLOTS - 1 ? UINT64_MAX - 0x1fff : s == 8 ? 0x10000000000ull
                                                                     : 0x10000ull * s;
}

/* Every object has a size of its own, so that one is told from another that
 * takes its place. */
static void
world_alloc(struct world *w, unsigned s)
{
   struct kk_device_memory *m = calloc(1, sizeof(*m));
   m->id = ++w->serial;
   m->bo_storage.gpu = slot_base(s);
   m->bo_storage.map = (void *)(uintptr_t)(0x1000 + m->id);
   m->bo = &m->bo_storage;
   /* One of the objects is large enough for more draws than a device runs. */
   m->vk.size = (s == 8 ? 0x80000000ull : 0) + 0x100 + m->id;
   m->address_space_link = w->dev.address_space.allocations.first;
   w->dev.address_space.allocations.first = m;
   w->slot[s] = m;
   w->live_id[m->id] = true;
}

/* kk_FreeMemory(): out of the list, and counted, as the lock is held. */
static void
world_free(struct world *w, unsigned s)
{
   struct kk_device_memory *m = w->slot[s];
   struct kk_device_memory **link = &w->dev.address_space.allocations.first;
   while (*link != m)
      link = &(*link)->address_space_link;
   *link = m->address_space_link;
   w->dev.address_space.frees++;
   w->live_id[m->id] = false;
   w->slot[s] = NULL;
   free(m);
}

/* The memory object that holds the range, by the rule of the specification and
 * in 128 bits: an empty range is inside an object from its first byte to the
 * end of it. */
static struct kk_device_memory *
oracle_find(struct world *w, uint64_t address, uint64_t size)
{
   for (unsigned s = 0; s < SLOTS; s++) {
      const struct kk_device_memory *m = w->slot[s];
      if (!m)
         continue;
      const u128 base = m->bo->gpu, end = base + m->vk.size;
      if (address >= base && (u128)address + size <= end &&
          (size != 0 || (u128)address <= end))
         return w->slot[s];
   }
   return NULL;
}

struct recording {
   struct kk_cmd_buffer *cmd;
   bool touched[IDS];
   uint64_t extent_address[IDS], extent_size[IDS];
   unsigned touched_count;
   uint64_t verified_frees;
};

static uint32_t
next(uint32_t *state)
{
   *state = *state * 1664525u + 1013904223u;
   return *state >> 8;
}

static uint64_t
rand64(uint32_t *state)
{
   return ((uint64_t)next(state) << 40) ^ ((uint64_t)next(state) << 16) ^ next(state);
}

#define FAIL(...)                                                             \
   do {                                                                       \
      if (bad++ < 6)                                                          \
         printf(__VA_ARGS__);                                                 \
   } while (0)

static bool
cache_has(const struct kk_address_cache *cache, uint64_t generation,
          uint64_t address, uint64_t size)
{
   return kk_address_cache_find(cache, generation, address, size) != NULL;
}

/* The objects that a command buffer found, as the specification of a recording
 * knows them: the first at which the count of frees was read, and the count at
 * which the last submit found them all. */
static void
touch(const struct world *w, struct recording *r, const struct kk_device_memory *m)
{
   if (r->touched[m->id])
      return;
   if (r->touched_count++ == 0)
      r->verified_frees = w->dev.address_space.frees;
   r->touched[m->id] = true;
   r->extent_address[m->id] = m->bo->gpu;
   r->extent_size[m->id] = m->vk.size;
}

/* What kk_cmd_release_resources() does to the lookups. */
static void
recording_reset(struct recording *r)
{
   r->cmd->checked_memory.size = 0;
   r->cmd->memory_freed = false;
   memset(&r->cmd->address_cache, 0, sizeof(r->cmd->address_cache));
   memset(&r->cmd->meta_range, 0, sizeof(r->cmd->meta_range));
   memset(r->touched, 0, sizeof(r->touched));
   r->touched_count = 0;
}

static void
pick_range(uint32_t *st, uint64_t *address, uint64_t *size)
{
   const unsigned s = next(st) % SLOTS;
   *address = slot_base(s) - 0x10 + next(st) % 0x1300;
   if (next(st) % 16 == 0)
      *address = rand64(st);
   if (next(st) % 32 == 0)
      *address = 0;
   switch (next(st) % 8) {
   case 0:
      *size = 0;
      break;
   case 1:
      *size = UINT64_MAX - next(st) % 0x100;
      break;
   case 2:
   case 3:
      *size = next(st) % 0x2000;
      break;
   default:
      *size = next(st) % 0x200;
      break;
   }
}

/* The most draws, up to the maximum, that end inside the room. */
static uint32_t
oracle_fitting(u128 room, uint64_t stride, uint32_t element, uint32_t max_count)
{
   uint64_t lo = 0, hi = max_count;
   while (lo < hi) {
      const uint64_t mid = lo + (hi - lo + 1) / 2;
      if ((u128)(mid - 1) * stride + element <= room)
         lo = mid;
      else
         hi = mid - 1;
   }
   return lo;
}

/* The draws a device runs of the ones a command names: one at most when they
 * are no stride apart, and no more than it advertises. */
static uint32_t
oracle_clip(uint32_t count, uint64_t stride)
{
   if (stride == 0)
      return count ? 1 : 0;
   return count < UINT16_MAX ? count : UINT16_MAX;
}

static unsigned bad;

static void
direct_tests_of_the_clip(void)
{
   static const uint32_t counts[] = {0, 1, 2, 3, 0xfffe, 0xffff, 0x10000, 0x10001, 0x10000001,
                                     0xfffffffe, 0xffffffff};
   static const uint64_t strides[] = {0, 1, 4, 16, 20, 0x100000000ull, UINT64_MAX};
   for (unsigned c = 0; c < sizeof(counts) / sizeof(counts[0]); c++)
      for (unsigned t = 0; t < sizeof(strides) / sizeof(strides[0]); t++)
         if (kk_cmd_clip_draws(counts[c], strides[t]) != oracle_clip(counts[c], strides[t]))
            FAIL("clip %u draws, stride %llu: %u\n", counts[c], (unsigned long long)strides[t],
                 kk_cmd_clip_draws(counts[c], strides[t]));
   /* A count that cannot be run is cut to what the device advertises, whatever the stride, and
    * the largest it runs is what it advertises. */
   {
      static struct world w;
      static struct recording r;
      r.cmd = new_cmd_buffer(&w.dev);
      world_alloc(&w, 8);
      const uint64_t big = slot_base(8);
      if (kk_cmd_fitting_draws(r.cmd, big, 4, 4, 0xffffffff) != UINT16_MAX ||
          kk_cmd_fitting_draws(r.cmd, big, 16, 16, 0x10000001) != UINT16_MAX ||
          kk_cmd_fitting_draws(r.cmd, big, 20, 20, UINT16_MAX) != UINT16_MAX ||
          kk_cmd_fitting_draws(r.cmd, big, 20, 20, 7) != 7 ||
          kk_cmd_fitting_draws(r.cmd, big, 0, 16, 0xffffffff) != 1 ||
          kk_cmd_fitting_draws(r.cmd, big, 0, 16, 1) != 1 || error_of(r.cmd) != 0)
         FAIL("the draws that fit in a large object: %u %u %u\n",
              kk_cmd_fitting_draws(r.cmd, big, 4, 4, 0xffffffff),
              kk_cmd_fitting_draws(r.cmd, big, 0, 16, 0xffffffff),
              kk_cmd_fitting_draws(r.cmd, big, 20, 20, 7));
   }
   if (kk_cmd_clip_draws(0xffffffff, 4) != UINT16_MAX || kk_cmd_clip_draws(1, 0) != 1 ||
       kk_cmd_clip_draws(0x10000001, 0) != 1)
      FAIL("the clip of the draws\n");
}

static void
direct_tests_of_the_cache(void)
{
   struct kk_address_cache cache = {0};
   if (cache_has(&cache, 0, 0x1000, 1) || cache_has(&cache, 0, 0, 0))
      FAIL("an empty cache holds a range\n");
   kk_address_cache_insert(&cache, 0, 0x1000, 0x100);
   if (!cache_has(&cache, 0, 0x1000, 0x100) || !cache_has(&cache, 0, 0x10c0, 0x40) ||
       cache_has(&cache, 0, 0xfff, 1) || cache_has(&cache, 0, 0x10c0, 0x41) ||
       cache_has(&cache, 0, 0x1100, 1))
      FAIL("a range of a cached object\n");
   /* A range of no bytes lies in the object from its first byte to its end. */
   if (!cache_has(&cache, 0, 0x1100, 0) || !cache_has(&cache, 0, 0x1000, 0) ||
       cache_has(&cache, 0, 0x1101, 0) || cache_has(&cache, 0, 0xfff, 0))
      FAIL("an empty range of a cached object\n");
   /* A free drops what was found, and the object that comes next starts again. */
   if (cache_has(&cache, 1, 0x1000, 0x10))
      FAIL("an entry of an earlier count of frees\n");
   kk_address_cache_insert(&cache, 1, 0x2000, 0x100);
   if (cache_has(&cache, 1, 0x1000, 0x10) || !cache_has(&cache, 1, 0x2000, 0x10) ||
       cache_has(&cache, 0, 0x2000, 0x10))
      FAIL("a free did not drop the entries\n");
   /* It keeps the last KK_ADDRESS_CACHE_ENTRIES objects. */
   struct kk_address_cache four = {0};
   for (unsigned i = 0; i < KK_ADDRESS_CACHE_ENTRIES; i++)
      kk_address_cache_insert(&four, 7, 0x10000ull * (i + 1), 0x100);
   for (unsigned i = 0; i < KK_ADDRESS_CACHE_ENTRIES; i++)
      if (!cache_has(&four, 7, 0x10000ull * (i + 1), 0x100))
         FAIL("an entry of a full cache\n");
   kk_address_cache_insert(&four, 7, 0x10000ull * (KK_ADDRESS_CACHE_ENTRIES + 1), 0x100);
   if (cache_has(&four, 7, 0x10000, 0x100) || !cache_has(&four, 7, 0x20000, 0x100) ||
       !cache_has(&four, 7, 0x10000ull * (KK_ADDRESS_CACHE_ENTRIES + 1), 0x100))
      FAIL("the ring of the cache\n");
   /* An object at the top of the address space. */
   struct kk_address_cache top = {0};
   kk_address_cache_insert(&top, 0, UINT64_MAX - 0xff, 0x100);
   if (!cache_has(&top, 0, UINT64_MAX - 0x7f, 0x80) || cache_has(&top, 0, UINT64_MAX - 0x7f, 0x81) ||
       cache_has(&top, 0, 0x10, 0x10))
      FAIL("an object at the top of the address space\n");
}

/* What the lock costs: a command buffer takes it for the first use of an
 * object and for the first after a free, and a submit takes it when memory was
 * freed since the commands found theirs. */
static void
directed_tests(struct world *w, struct recording *r)
{
   world_alloc(w, 1);
   world_alloc(w, 2);
   world_alloc(w, 3);
   world_alloc(w, 4);
   world_free(w, 4);
   const uint64_t a = slot_base(1), b = slot_base(2);
   unsigned locks = w->dev.locks;

   if (!kk_cmd_range_is_memory(r->cmd, a, 8) || w->dev.locks != locks + 1)
      FAIL("the first use of an object takes the lock once\n");
   if (!kk_cmd_range_is_memory(r->cmd, a + 8, 8) || !kk_cmd_range_is_memory(r->cmd, a, 0x100) ||
       kk_cmd_fitting_draws(r->cmd, a, 16, 16, 4) != 4 || w->dev.locks != locks + 1)
      FAIL("a use of an object that was found takes the lock\n");
   if (!kk_cmd_range_is_memory(r->cmd, b, 8) || w->dev.locks != locks + 2 ||
       !kk_cmd_range_is_memory(r->cmd, a, 8) || w->dev.locks != locks + 2)
      FAIL("a second object takes the lock once\n");
   if (!kk_cmd_memory_is_held(r->cmd) || w->dev.locks != locks + 2)
      FAIL("a submit with no free since does work\n");

   /* Memory that no command of the recording names is freed. */
   world_alloc(w, 4);
   world_free(w, 4);
   if (!kk_cmd_memory_is_held(r->cmd) || w->dev.locks != locks + 3)
      FAIL("a submit after a free of other memory did not look\n");
   if (!kk_cmd_memory_is_held(r->cmd) || w->dev.locks != locks + 3)
      FAIL("a second submit after the same free does work\n");
   if (!kk_cmd_range_is_memory(r->cmd, a, 8) || w->dev.locks != locks + 4)
      FAIL("the first use of an object after a free takes the lock\n");

   /* Memory that a command names is freed. */
   world_free(w, 2);
   if (kk_cmd_memory_is_held(r->cmd))
      FAIL("a submit after a free of the memory of a command holds\n");
   recording_reset(r);
   if (!kk_cmd_memory_is_held(r->cmd))
      FAIL("a recording that names nothing holds\n");
   if (kk_cmd_range_is_memory(r->cmd, b, 8))
      FAIL("the memory that was freed holds a range\n");
   if (kk_cmd_fitting_draws(r->cmd, b, 16, 16, 4) != 0)
      FAIL("the memory that was freed holds draws\n");
   world_free(w, 1);
   world_free(w, 3);
   recording_reset(r);
}

/* The runtime binds the vertex buffer of its own draws (a clear, a blit) by an
 * address of the command buffer's pool, which is no memory object. That bind
 * is not refused, notes nothing and takes no lock while the driver runs the
 * meta command that mapped it, and the range is gone when the command ends: an
 * address of the application that lies in it is as refused as any other. */
static void
directed_tests_of_meta_range(struct world *w, struct recording *r)
{
   struct kk_cmd_buffer *cmd = r->cmd;
   const uint64_t pool = 0x20000000000ull;
   const struct kk_memory_extent open = {.address = pool, .size = 0x1000};
   struct kk_memory_extent found;
   world_alloc(w, 1);
   const uint64_t a = slot_base(1);
   unsigned locks = w->dev.locks;

   /* Outside a meta command no range is the driver's. */
   if (kk_cmd_range_is_memory(cmd, pool, 0x100) || error_of(cmd) != VK_ERROR_VALIDATION_FAILED_EXT)
      FAIL("a range the driver did not map is memory\n");
   reset_error(cmd);
   if (kk_cmd_find_memory(cmd, 0, 0, &found))
      FAIL("an empty meta range holds an empty range at 0\n");

   /* kk_cmd_bind_map_buffer opens it. */
   cmd->meta_range = open;
   locks = w->dev.locks;
   unsigned reads = atomic_reads;
   if (!kk_cmd_range_is_memory(cmd, pool, 0x1000) || !kk_cmd_range_is_memory(cmd, pool + 0x10, 0x100) ||
       !kk_cmd_range_is_memory(cmd, pool + 0xff0, 0x10) || error_of(cmd) != 0)
      FAIL("a range the driver mapped is refused\n");
   if (w->dev.locks != locks || noted_count(cmd) != 0)
      FAIL("a range the driver mapped takes the lock or is noted\n");
   if (atomic_reads != reads)
      FAIL("a range the driver mapped is looked for behind the free counter\n");
   if (!kk_cmd_find_memory(cmd, pool + 0x20, 0x20, &found) || found.address != pool ||
       found.size != 0x1000)
      FAIL("a range the driver mapped is not found whole\n");
   if (kk_cmd_fitting_draws(cmd, pool, 16, 16, 4) != 4 ||
       kk_cmd_fitting_draws(cmd, pool + 0xff0, 16, 16, 4) != 1)
      FAIL("the draws that fit a range the driver mapped are not counted\n");
   if (!kk_cmd_memory_is_held(cmd))
      FAIL("a submit after a bind of a range the driver mapped does not hold\n");

   if (kk_cmd_range_is_memory(cmd, pool + 0xff0, 0x11) ||
       error_of(cmd) != VK_ERROR_VALIDATION_FAILED_EXT)
      FAIL("a range across the end of the driver's range is memory\n");
   reset_error(cmd);
   if (kk_cmd_range_is_memory(cmd, pool - 1, 2) || kk_cmd_range_is_memory(cmd, pool + 0x1000, 1))
      FAIL("a range outside the driver's range is memory\n");
   reset_error(cmd);
   if (kk_cmd_range_is_memory(cmd, pool, UINT64_MAX))
      FAIL("a range that wraps is memory\n");
   reset_error(cmd);

   /* Application memory is looked for as before, beside it. */
   if (!kk_cmd_range_is_memory(cmd, a + 8, 8) || noted_count(cmd) != 1 ||
       !kk_cmd_range_is_memory(cmd, pool, 8) || noted_count(cmd) != 1)
      FAIL("the driver's range and application memory do not hold side by side\n");
   world_free(w, 1);
   if (kk_cmd_memory_is_held(cmd))
      FAIL("the memory of a command is freed and the submit holds\n");
   if (!kk_cmd_range_is_memory(cmd, pool + 8, 8))
      FAIL("a free of application memory took the driver's range\n");

   /* The end of the meta command (kk_meta_end) leaves none: a guest command
    * after a clear, a blit or a resolve names the pool and is refused, with
    * the free counter and the cache as they were. */
   cmd->meta_range = (struct kk_memory_extent){0};
   if (kk_cmd_range_is_memory(cmd, pool + 8, 8) || error_of(cmd) != VK_ERROR_VALIDATION_FAILED_EXT)
      FAIL("a range of a meta command that ended is memory\n");
   reset_error(cmd);
   if (kk_cmd_find_memory(cmd, pool, 1, &found))
      FAIL("a range of a meta command that ended is found\n");

   /* A reset of the recording leaves none either. */
   cmd->meta_range = open;
   recording_reset(r);
   if (kk_cmd_range_is_memory(cmd, pool + 0x10, 8))
      FAIL("a range of an earlier recording is memory\n");
   reset_error(cmd);
}

/* A command that resolves an address keeps the memory like every other: freed
 * before the submit, the submit refuses it. */
static void
directed_tests_of_resolve(struct world *w, struct recording *r)
{
   world_alloc(w, 1);
   world_alloc(w, 2);
   const uint64_t a = slot_base(1), b = slot_base(2);
   struct kk_device_address resolved;
   unsigned locks = w->dev.locks;

   if (!kk_cmd_resolve_address(r->cmd, (VkDeviceAddressRangeKHR){a + 8, 16}, &resolved) ||
       resolved.buffer != w->slot[1]->bo->map || resolved.offset != 8 || noted_count(r->cmd) != 1 ||
       w->dev.locks != locks + 1)
      FAIL("a resolved address is not found, noted and looked up once\n");
   if (!kk_cmd_resolve_address(r->cmd, (VkDeviceAddressRangeKHR){a, 0x40}, &resolved) ||
       noted_count(r->cmd) != 1)
      FAIL("an object a resolve found again is noted twice\n");
   /* What a resolve found is a few compares for the commands after it. */
   locks = w->dev.locks;
   if (!kk_cmd_range_is_memory(r->cmd, a + 0x10, 8) || w->dev.locks != locks)
      FAIL("an object a resolve found is looked for again\n");
   locks = w->dev.locks;
   if (!kk_cmd_resolve_address(r->cmd, (VkDeviceAddressRangeKHR){0x12345, 0}, &resolved) ||
       resolved.buffer != NULL || noted_count(r->cmd) != 1 || w->dev.locks != locks)
      FAIL("a range of no bytes is resolved to a buffer, noted or looked up\n");
   if (!kk_cmd_memory_is_held(r->cmd))
      FAIL("a submit after a resolve, with nothing freed, does not hold\n");
   if (kk_cmd_resolve_address(r->cmd, (VkDeviceAddressRangeKHR){a + 0x80, 0x1000}, &resolved) ||
       error_of(r->cmd) != VK_ERROR_VALIDATION_FAILED_EXT || noted_count(r->cmd) != 1)
      FAIL("a range past the object resolves\n");

   /* The memory is freed between the command and the submit. */
   world_free(w, 1);
   if (kk_cmd_memory_is_held(r->cmd))
      FAIL("a submit after the memory of a resolve was freed holds\n");
   recording_reset(r);
   reset_error(r->cmd);

   /* An object of the command that is another's, freed, does not stop the other. */
   if (!kk_cmd_resolve_address(r->cmd, (VkDeviceAddressRangeKHR){b, 8}, &resolved))
      FAIL("the second object is not resolved\n");
   world_alloc(w, 1);
   world_free(w, 1);
   if (!kk_cmd_memory_is_held(r->cmd))
      FAIL("a submit after memory of no command was freed does not hold\n");
   world_free(w, 2);
   recording_reset(r);
   reset_error(r->cmd);
}

/* The list of the memory a recording noted has the bound the program was made
 * with (KK_CAP). A list that is full when an object is to be noted holds one
 * that is gone, which the recording is not submitted for, or holds the objects
 * of more memory than a device has. */
static void
directed_tests_of_the_bound(struct world *w, struct recording *r)
{
   struct kk_cmd_buffer *cmd = r->cmd;
   for (unsigned s = 1; s <= KK_MAX_NOTED_MEMORY + 2 && s < SLOTS - 1; s++)
      world_alloc(w, s);

   for (unsigned s = 1; s <= KK_MAX_NOTED_MEMORY && s < SLOTS - 1; s++)
      if (!kk_cmd_range_is_memory(cmd, slot_base(s), 8))
         FAIL("an object below the bound is not found\n");
   if (noted_count(cmd) != KK_MAX_NOTED_MEMORY || error_of(cmd) != 0)
      FAIL("a list at the bound holds %u, error %d\n", noted_count(cmd), error_of(cmd));

   /* One more object, all the others there: the command buffer fails, and the list is as it was. */
   const unsigned more = KK_MAX_NOTED_MEMORY + 1;
   if (more < SLOTS - 1) {
      if (!kk_cmd_range_is_memory(cmd, slot_base(more), 8))
         FAIL("the object past the bound is not found\n");
      if (error_of(cmd) != VK_ERROR_TOO_MANY_OBJECTS || noted_count(cmd) != KK_MAX_NOTED_MEMORY ||
          cmd->memory_freed)
         FAIL("a full list took an object: error %d, %u noted\n", error_of(cmd), noted_count(cmd));
      if (!kk_cmd_memory_is_held(cmd))
         FAIL("a full list of objects that are there does not hold\n");
      reset_error(cmd);

      /* An object that is already noted costs no room. */
      if (!kk_cmd_range_is_memory(cmd, slot_base(1), 8) || error_of(cmd) != 0)
         FAIL("an object that is noted is refused by a full list\n");

      /* One of the noted is freed: the full list finds it out, and the recording is not held. */
      world_free(w, 1);
      if (!kk_cmd_range_is_memory(cmd, slot_base(more), 8))
         FAIL("the object past the bound is not found after a free\n");
      if (!cmd->memory_freed || noted_count(cmd) != 0 || error_of(cmd) != 0)
         FAIL("a full list with an object gone: freed %d, %u noted, error %d\n", cmd->memory_freed,
              noted_count(cmd), error_of(cmd));
      if (kk_cmd_memory_is_held(cmd))
         FAIL("a recording that was found with memory gone holds\n");
      /* It stays so, and takes no more. */
      if (!kk_cmd_range_is_memory(cmd, slot_base(2), 8) || noted_count(cmd) != 0 ||
          kk_cmd_memory_is_held(cmd))
         FAIL("a recording that was found with memory gone notes more\n");
      recording_reset(r);
      if (cmd->memory_freed || !kk_cmd_memory_is_held(cmd))
         FAIL("a reset does not clear that memory was freed\n");
   }
   for (unsigned s = 1; s < SLOTS - 1; s++)
      if (w->slot[s])
         world_free(w, s);
   recording_reset(r);
   reset_error(cmd);
}

int main(void)
{
#ifdef KK_CAP_ONLY
   {
      static struct world w;
      static struct recording r;
      r.cmd = new_cmd_buffer(&w.dev);
      directed_tests_of_the_bound(&w, &r);
      return bad != 0;
   }
#endif
   direct_tests_of_the_clip();
   direct_tests_of_the_cache();

   static struct world w;
   static struct recording r;
   struct kk_cmd_buffer *cmd = new_cmd_buffer(&w.dev);
   r.cmd = cmd;
   directed_tests(&w, &r);
   directed_tests_of_resolve(&w, &r);
   memset(&w, 0, sizeof(w));
   memset(&r, 0, sizeof(r));
   r.cmd = cmd;
   recording_reset(&r);
   directed_tests_of_meta_range(&w, &r);
   memset(&w, 0, sizeof(w));
   memset(&r, 0, sizeof(r));
   r.cmd = cmd;
   recording_reset(&r);

   uint32_t state = 12345;
   static const uint64_t strides[] = {0, 4, 16, 20, 32, 0x100, 0x1000, 0x10000000000ull,
                                      UINT64_MAX};
   static const uint32_t elements[] = {4, 16, 20, 32, 0x100};
   static const uint32_t counts[] = {1, 2, 5, 0x10000, 0xffffffff};
   for (unsigned step = 0; step < 60000 && bad < 4; step++) {
      const unsigned slot = next(&state) % SLOTS;
      uint64_t address, size;
      reset_error(r.cmd);
      switch (next(&state) % 14) {
      case 0:
      case 1:
         if (!w.slot[slot])
            world_alloc(&w, slot);
         break;
      case 2:
         if (w.slot[slot])
            world_free(&w, slot);
         break;
      case 3:
      case 4:
      case 5:
      case 6: {
         pick_range(&state, &address, &size);
         const bool got = kk_cmd_range_is_memory(r.cmd, address, size);
         struct kk_device_memory *m =
            size == 0 || address == 0 ? NULL : oracle_find(&w, address, size);
         const bool want = size == 0 || m != NULL;
         if (got != want || error_of(r.cmd) != (want ? 0 : VK_ERROR_VALIDATION_FAILED_EXT))
            FAIL("range %llx + %llx: %d, expected %d (error %d)\n", (unsigned long long)address,
                 (unsigned long long)size, got, want, error_of(r.cmd));
         if (want && size != 0)
            touch(&w, &r, m);
         break;
      }
      case 7:
      case 8:
      case 9: {
         pick_range(&state, &address, &size);
         const uint64_t stride = strides[next(&state) % (sizeof(strides) / sizeof(strides[0]))];
         const uint32_t element = elements[next(&state) % (sizeof(elements) / sizeof(elements[0]))];
         uint32_t max_count = counts[next(&state) % (sizeof(counts) / sizeof(counts[0]))];
         if (next(&state) % 8 == 0)
            max_count = 0;
         const uint32_t got = kk_cmd_fitting_draws(r.cmd, address, stride, element, max_count);
         uint32_t want = 0;
         int want_error = 0;
         if (max_count != 0) {
            struct kk_device_memory *m = address ? oracle_find(&w, address, element) : NULL;
            if (m) {
               want = oracle_clip(oracle_fitting((u128)m->bo->gpu + m->vk.size - address,
                                                 stride, element, max_count),
                                  stride);
               touch(&w, &r, m);
            } else {
               struct kk_device_memory *end = address ? oracle_find(&w, address, 0) : NULL;
               want_error = end ? 0 : VK_ERROR_VALIDATION_FAILED_EXT;
               if (end)
                  touch(&w, &r, end);
            }
         }
         if (got != want || error_of(r.cmd) != want_error)
            FAIL("draws at %llx, stride %llu, element %u, max %u: %u, expected %u (error %d)\n",
                 (unsigned long long)address, (unsigned long long)stride, element, max_count, got,
                 want, error_of(r.cmd));
         break;
      }
      case 10: {
         const bool quick = r.touched_count == 0 || w.dev.address_space.frees == r.verified_frees;
         const unsigned locks = w.dev.locks;
         const bool got = kk_cmd_memory_is_held(r.cmd);
         bool want = true;
         /* The memory the commands found is still there when the range of each
          * object lies inside one that is, which a later object of the same
          * address and a larger size does as well. */
         for (unsigned id = 1; id <= w.serial; id++)
            if (r.touched[id] && !oracle_find(&w, r.extent_address[id], r.extent_size[id]))
               want = false;
         if (got != want)
            FAIL("a submit: %d, expected %d\n", got, want);
         if (quick && w.dev.locks != locks)
            FAIL("a submit with no free since took the lock\n");
         if (got)
            r.verified_frees = w.dev.address_space.frees;
         else
            recording_reset(&r);
         break;
      }
      case 11:
      case 12: {
         pick_range(&state, &address, &size);
         struct kk_device_address resolved = {(void *)1, 1};
         const unsigned locks = w.dev.locks;
         const bool got = kk_cmd_resolve_address(
            r.cmd, (VkDeviceAddressRangeKHR){address, size}, &resolved);
         struct kk_device_memory *m = size == 0 ? NULL : oracle_find(&w, address, size);
         const bool want = size == 0 || m != NULL;
         if (got != want || error_of(r.cmd) != (want ? 0 : VK_ERROR_VALIDATION_FAILED_EXT))
            FAIL("resolve %llx + %llx: %d, expected %d (error %d)\n", (unsigned long long)address,
                 (unsigned long long)size, got, want, error_of(r.cmd));
         if (size == 0 && (resolved.buffer != NULL || resolved.offset != 0 || w.dev.locks != locks))
            FAIL("a range of no bytes resolved to a buffer or took the lock\n");
         if (m) {
            if (resolved.buffer != m->bo->map || resolved.offset != address - m->bo->gpu)
               FAIL("resolve %llx + %llx: the wrong buffer or offset\n", (unsigned long long)address,
                    (unsigned long long)size);
            touch(&w, &r, m);
         }
         break;
      }
      default:
         if (next(&state) % 8 == 0)
            recording_reset(&r);
         break;
      }
      if (noted_count(r.cmd) != r.touched_count)
         FAIL("the recording noted %u objects, and found %u\n", noted_count(r.cmd),
              r.touched_count);
   }
   return bad != 0;
}
"""
# The breaks of the cache, each of which a lookup that is a few compares would
# take for the right answer.
CACHE_MUTANTS = {
    "the entries of an earlier count of frees are used": (
        "   if (cache->generation != generation)\n      return NULL;\n",
        "",
    ),
    "the entries of an earlier count are kept when a new one is taken": (
        "   if (cache->generation != generation)\n"
        "      *cache = (struct kk_address_cache){.generation = generation};\n\n",
        "   cache->generation = generation;\n",
    ),
    "the count of the entries is never set": (
        "   if (cache->generation != generation)\n"
        "      *cache = (struct kk_address_cache){.generation = generation};\n\n",
        "",
    ),
    "an empty entry holds an address": (
        "      if (cache->entry[i].size != 0 &&\n          kk_device_address_range_contains(",
        "      if (kk_device_address_range_contains(",
    ),
    "an entry is as large as the address space": (
        "cache->entry[i].address,\n                                           cache->entry[i].size, address, size)",
        "cache->entry[i].address,\n                                           UINT64_MAX, address, size)",
    ),
    "the next entry is always the first": (
        "   cache->next = (cache->next + 1) % KK_ADDRESS_CACHE_ENTRIES;\n",
        "",
    ),
    "the entries are taken in a ring that is one short": (
        "   cache->next = (cache->next + 1) % KK_ADDRESS_CACHE_ENTRIES;\n",
        "   cache->next = (cache->next + 1) % (KK_ADDRESS_CACHE_ENTRIES - 1);\n",
    ),
    "only the first entry is looked in": (
        "   for (uint32_t i = 0; i < KK_ADDRESS_CACHE_ENTRIES; i++) {\n      if (cache->entry[i].size",
        "   for (uint32_t i = 0; i < 1; i++) {\n      if (cache->entry[i].size",
    ),
    "an entry is kept at another address": (
        "   cache->entry[cache->next].address = allocation_address;\n",
        "   cache->entry[cache->next].address = allocation_address + 1;\n",
    ),
}

# The breaks of the lookup, of what a command buffer remembers, and of the check
# of a submit.
LOOKUP_MUTANTS = {
    "the range the driver mapped is not looked for": (
        "   if (unlikely(cmd->meta_range.size != 0) &&",
        "   if (0 && unlikely(cmd->meta_range.size != 0) &&",
    ),
    "the range the driver mapped is noted": (
        "      *found = cmd->meta_range;\n      return true;",
        "      *found = cmd->meta_range;\n      kk_cmd_note_memory(cmd, found, 0);\n      return true;",
    ),
    "the range the driver mapped is looked for by its first byte": (
        "                                        cmd->meta_range.size, address, size)) {",
        "                                        cmd->meta_range.size, address, 0)) {",
    ),
    "an empty meta range holds a range": (
        "   if (unlikely(cmd->meta_range.size != 0) &&",
        "   if (1 &&",
    ),
    "the range the driver mapped is looked for after the cache": (
        "   if (unlikely(cmd->meta_range.size != 0) &&",
        "   const uint64_t early = p_atomic_read(&dev->address_space.frees);\n"
        "   if (kk_address_cache_find(&cmd->address_cache, early, address, size) == NULL &&\n"
        "       unlikely(cmd->meta_range.size != 0) &&",
    ),
    "the range the driver mapped is looked for behind the free counter": (
        "   struct kk_device *dev = kk_cmd_buffer_device(cmd);\n\n"
        "   /* The Vulkan runtime draws its own rectangles",
        "   struct kk_device *dev = kk_cmd_buffer_device(cmd);\n"
        "   const uint64_t early_frees = p_atomic_read(&dev->address_space.frees);\n"
        "   (void)early_frees;\n\n"
        "   /* The Vulkan runtime draws its own rectangles",
    ),
    "an empty range lies in an object only before its end": (
        "      return offset <= allocation_size;",
        "      return offset < allocation_size;",
    ),
    "the end of a range wraps": (
        "   return offset < allocation_size && size <= allocation_size - offset;",
        "   return offset < allocation_size && offset + size <= allocation_size;",
    ),
    "the room of an object is its size": (
        "   return extent->size - (address - extent->address);",
        "   return extent->size;",
    ),
    "a range is looked for by its first byte": (
        "mem->vk.size, address,\n                                           size))",
        "mem->vk.size, address,\n                                           0))",
    ),
    "the count of frees an object is found at is not the device's": (
        "kk_find_memory_locked(dev, address, size);\n   if (mem != NULL) {\n"
        "      *found = (struct kk_memory_extent){\n"
        "         .address = mem->bo->gpu,\n         .size = mem->vk.size,\n      };\n"
        "      *generation = p_atomic_read(&dev->address_space.frees);\n",
        "kk_find_memory_locked(dev, address, size);\n   if (mem != NULL) {\n"
        "      *found = (struct kk_memory_extent){\n"
        "         .address = mem->bo->gpu,\n         .size = mem->vk.size,\n      };\n"
        "      *generation = 0;\n",
    ),
    "the count of frees a resolved address is found at is not the device's": (
        "      *generation = p_atomic_read(&dev->address_space.frees);\n"
        "   }\n   simple_mtx_unlock(&dev->address_space.mutex);\n\n"
        "   return mem != NULL;\n}\n\nbool\nkk_device_find_memory",
        "      *generation = 0;\n"
        "   }\n   simple_mtx_unlock(&dev->address_space.mutex);\n\n"
        "   return mem != NULL;\n}\n\nbool\nkk_device_find_memory",
    ),
    "a resolved address is not noted": (
        "         kk_cmd_note_memory(cmd, &found, generation);\n",
        "",
    ),
    "a resolved address is not cached": (
        "         kk_address_cache_insert(&cmd->address_cache, generation,\n"
        "                                 found.address, found.size);\n",
        "",
    ),
    "a resolve of a range of no bytes notes an object": (
        "      if (range.size != 0) {",
        "      if (1) {",
    ),
    "a resolve of a range of no bytes looks for an object": (
        "   if (range.size == 0)\n      return true;\n\n   simple_mtx_lock",
        "   simple_mtx_lock",
    ),
    "a resolve that finds no memory does not fail the command buffer": (
        "   vk_command_buffer_set_error(&cmd->vk, VK_ERROR_VALIDATION_FAILED_EXT);\n"
        "   return false;\n}\n\nbool\nkk_cmd_find_memory(",
        "   return false;\n}\n\nbool\nkk_cmd_find_memory(",
    ),
    "a resolved range is looked for by its first byte": (
        "kk_find_memory_locked(dev, range.address, range.size);",
        "kk_find_memory_locked(dev, range.address, 0);",
    ),
    "a resolved offset is from the address space": (
        "      resolved->offset = range.address - mem->bo->gpu;",
        "      resolved->offset = range.address;",
    ),
    "a resolved buffer is another's": (
        "      resolved->buffer = mem->bo->map;",
        "      resolved->buffer = (void *)(uintptr_t)(mem->id);",
    ),
    "the draws of a count are not cut to the device's limit": (
        "   return MIN2(count, KK_MAX_DRAW_INDIRECT_COUNT);",
        "   return count;",
    ),
    "the draws of a count are cut one short": (
        "   return MIN2(count, KK_MAX_DRAW_INDIRECT_COUNT);",
        "   return MIN2(count, KK_MAX_DRAW_INDIRECT_COUNT - 1);",
    ),
    "a stride of none runs every draw": (
        "   if (stride == 0)\n      return MIN2(count, 1u);\n\n",
        "",
    ),
    "the draws that fit are not cut to the device's limit": (
        "      return kk_cmd_clip_draws(\n"
        "         vk_strided_count_fitting(kk_memory_extent_room(&found, address),\n"
        "                                  stride, element, max_count),\n"
        "         stride);",
        "      return vk_strided_count_fitting(kk_memory_extent_room(&found, address),\n"
        "                                      stride, element, max_count);",
    ),
    "a recording is held when only its first object is": (
        "for (uint32_t i = 0; all && i < count; i++) {",
        "for (uint32_t i = 0; all && i < 1 && i < count; i++) {",
    ),
    "the count of frees of a check is not the device's": (
        "   *generation = p_atomic_read(&dev->address_space.frees);\n   simple_mtx_unlock",
        "   *generation = 0;\n   simple_mtx_unlock",
    ),
    "an object is noted again each time it is found": (
        "      if (known->address == found->address && known->size == found->size)\n"
        "         return;",
        "      if (known->address == found->address && known->size == found->size && 0)\n"
        "         return;",
    ),
    "the first object does not fix the count of frees": (
        "      cmd->checked_frees = generation;\n",
        "      (void)generation;\n",
    ),
    "an object that is found is not noted": (
        "   kk_cmd_note_memory(cmd, found, generation);\n",
        "",
    ),
    "an object that is found is not cached": (
        "   kk_address_cache_insert(&cmd->address_cache, generation, found->address,\n"
        "                           found->size);\n",
        "",
    ),
    "the cache is asked for the entries of no free": (
        "kk_address_cache_find(&cmd->address_cache, frees, address, size)",
        "kk_address_cache_find(&cmd->address_cache, 0, address, size)",
    ),
    "a range of no bytes has to lie in memory": (
        "   if (size == 0)\n      return true;\n\n   struct kk_memory_extent found;\n   if (likely(",
        "   struct kk_memory_extent found;\n   if (likely(",
    ),
    "the address 0 is looked up": (
        "if (likely(address != 0 && kk_cmd_find_memory(cmd, address, size, &found)))",
        "if (likely(kk_cmd_find_memory(cmd, address, size, &found)))",
    ),
    "a range that is no memory does not fail the command buffer": (
        "   vk_command_buffer_set_error(&cmd->vk, VK_ERROR_VALIDATION_FAILED_EXT);\n"
        "   return false;\n}\n\nuint32_t\nkk_cmd_clip_draws",
        "   return false;\n}\n\nuint32_t\nkk_cmd_clip_draws",
    ),
    "the draws are counted from the start of the object": (
        "kk_memory_extent_room(&found, address)",
        "kk_memory_extent_room(&found, found.address)",
    ),
    "the end of an object is an error": (
        "   if (address == 0 || !kk_cmd_find_memory(cmd, address, 0, &found))\n"
        "      vk_command_buffer_set_error",
        "   if (1)\n      vk_command_buffer_set_error",
    ),
    "an address that is no memory is no error": (
        "   if (address == 0 || !kk_cmd_find_memory(cmd, address, 0, &found))\n"
        "      vk_command_buffer_set_error",
        "   if (0)\n      vk_command_buffer_set_error",
    ),
    "a maximum of none is looked up": (
        "   if (max_count == 0)\n      return 0;\n\n",
        "",
    ),
    "a recording is held without a look": (
        "   if (count == 0 ||\n       cmd->checked_frees == p_atomic_read(&dev->address_space.frees))\n"
        "      return true;\n",
        "   return true;\n",
    ),
    "a recording is looked at on every submit": (
        "   if (count == 0 ||\n       cmd->checked_frees == p_atomic_read(&dev->address_space.frees))\n"
        "      return true;",
        "   if (count == 0)\n      return true;",
    ),
    "the count of frees is not kept after a check": (
        "   cmd->checked_frees = generation;\n   return true;",
        "   return true;",
    ),
}

# The program that tries the bound of the noted memory is made with a short one.
BOUND_FLAGS = ("-DKK_CAP=4u", "-DKK_CAP_ONLY")

# The breaks of the bound of the list of the memory a recording noted.
BOUND_MUTANTS = {
    "the list has no bound": (
        "   if (count >= KK_MAX_NOTED_MEMORY) {",
        "   if (0) {",
    ),
    "the list is one short": (
        "   if (count >= KK_MAX_NOTED_MEMORY) {",
        "   if (count + 1 >= KK_MAX_NOTED_MEMORY) {",
    ),
    "a full list is no error when its memory is there": (
        "      if (kk_cmd_memory_is_held(cmd))\n         vk_command_buffer_set_error(&cmd->vk, VK_ERROR_TOO_MANY_OBJECTS);",
        "      kk_cmd_memory_is_held(cmd);",
    ),
    "a full list does not look for memory that is gone": (
        "      if (kk_cmd_memory_is_held(cmd))\n         vk_command_buffer_set_error(&cmd->vk, VK_ERROR_TOO_MANY_OBJECTS);",
        "      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_TOO_MANY_OBJECTS);",
    ),
    "memory that is gone is not remembered": (
        "      cmd->memory_freed = true;\n",
        "",
    ),
    "the list of a recording with memory gone is kept": (
        "      util_dynarray_clear(&cmd->checked_memory);\n      return false;",
        "      return false;",
    ),
    "a recording with memory gone is held": (
        "   if (cmd->memory_freed)\n      return false;\n\n   const uint32_t count",
        "   const uint32_t count",
    ),
    "a recording with memory gone notes more": (
        "   if (cmd->memory_freed)\n      return;\n",
        "",
    ),
}

# The lookup's marker between the types and the functions.
SPLIT = "\n/* ---- the functions ---- */\n"


def post_image(patch: str, path: str) -> str:
    """The hunks of one file as the patch leaves them: its context and added lines."""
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
                out.append("")
        elif in_hunk and current == path and line[:1] in (" ", "+"):
            out.append(line[1:])
    return "\n".join(out)


def c_function(text: str, name: str) -> str:
    """A function of a C file, from the line of its type to the brace that closes it."""
    match = re.search(
        rf"^(?:\w+ )*\w+ ?\*?\n{name}\(.*?^\}}\n",
        text,
        re.DOTALL | re.MULTILINE,
    )
    if match is None:
        raise AssertionError(f"the patch does not leave {name}()")
    return match.group(0)


def c_text(text: str, pattern: str) -> str:
    match = re.search(pattern, text, re.DOTALL)
    if match is None:
        raise AssertionError(f"the patch does not leave {pattern}")
    return match.group(0)


def model_source(patch: str) -> str:
    """The lookups of a command buffer and the check of a submit, as the patch leaves them.

    The types come first, then the functions that need the command buffer;
    SPLIT is between them.
    """
    base = "src/kosmickrisp/vulkan/"
    address = post_image(patch, base + "kk_device_address.h")
    memory = post_image(patch, base + "kk_device_memory.c")
    command = post_image(patch, base + "kk_cmd_buffer.c")
    limits = post_image(patch, "src/vulkan/runtime/vk_limits.h")
    types = [
        c_text(address, r"#define KK_ADDRESS_CACHE_ENTRIES \d+\n"),
        c_function(address, "kk_device_address_range_contains"),
        c_text(address, r"struct kk_memory_extent \{.*?\n\};\n"),
        c_function(address, "kk_memory_extent_room"),
        c_text(address, r"struct kk_address_cache \{.*?\n\};\n"),
        c_function(address, "kk_address_cache_find"),
        c_function(address, "kk_address_cache_insert"),
        c_function(limits, "vk_strided_count_fitting"),
    ]
    functions = [
        *(
            c_function(memory, name)
            for name in (
                "kk_find_memory_locked",
                "kk_device_resolve_address",
                "kk_device_find_memory",
                "kk_device_holds_memory",
            )
        ),
        # kk_cmd_note_memory asks whether the memory is held, so that comes first.
        "bool kk_cmd_memory_is_held(struct kk_cmd_buffer *cmd);",
        *(
            c_function(command, name)
            for name in (
                "kk_cmd_note_memory",
                "kk_cmd_resolve_address",
                "kk_cmd_find_memory",
                "kk_cmd_range_is_memory",
                "kk_cmd_clip_draws",
                "kk_cmd_fitting_draws",
                "kk_cmd_memory_is_held",
            )
        ),
    ]
    return "\n".join(types) + SPLIT + "\n".join(functions)


def run_c_harness(source: str, *flags: str) -> subprocess.CompletedProcess[str]:
    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    if cc is None:
        raise AssertionError("no C compiler on the path")
    types, functions = source.split(SPLIT)
    program = MODEL_HARNESS.replace("@TYPES@", types).replace("@FUNCTIONS@", functions)
    with tempfile.TemporaryDirectory(prefix="address-lookup-") as directory:
        path = Path(directory) / "lookup.c"
        binary = Path(directory) / "lookup"
        path.write_text(program)
        # A break may leave a function or a variable unused, which is not what it breaks.
        subprocess.run(
            [
                cc,
                "-std=gnu11",
                "-O1",
                "-Wall",
                "-Wno-unused-function",
                "-Wno-unused-variable",
                "-Werror",
                *flags,
                str(path),
                "-o",
                str(binary),
            ],
            check=True,
        )
        return subprocess.run([str(binary)], capture_output=True, text=True, check=False)


class AddressLookupTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.source = model_source(PATCH.read_text())

    def test_the_lookups_agree_with_the_objects_of_a_device(self) -> None:
        result = run_c_harness(self.source)
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_the_list_of_noted_memory_has_its_bound(self) -> None:
        result = run_c_harness(self.source, *BOUND_FLAGS)
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_every_break_fails(self) -> None:
        for name, (old, new) in {**CACHE_MUTANTS, **LOOKUP_MUTANTS}.items():
            with self.subTest(mutant=name):
                self.assertEqual(self.source.count(old), 1, "the mutant does not apply once")
                result = run_c_harness(self.source.replace(old, new, 1))
                self.assertNotEqual(result.returncode, 0, f"{name} was not detected")

    def test_every_break_of_the_bound_fails(self) -> None:
        for name, (old, new) in BOUND_MUTANTS.items():
            with self.subTest(mutant=name):
                self.assertEqual(self.source.count(old), 1, "the mutant does not apply once")
                result = run_c_harness(self.source.replace(old, new, 1), *BOUND_FLAGS)
                self.assertNotEqual(result.returncode, 0, f"{name} was not detected")


class FetchRangeTests(unittest.TestCase):
    """No vertex or index range bound by address makes a fetch leave memory."""

    @classmethod
    def setUpClass(cls) -> None:
        draw = post_image(PATCH.read_text(), "src/kosmickrisp/vulkan/kk_cmd_draw.c")
        cls.functions = c_function(draw, "kk_cmd_fetch_range") + c_function(
            draw, "kk_calculate_vbo_clamp"
        )

    def run_fetch(self, functions: str) -> subprocess.CompletedProcess[str]:
        cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
        self.assertIsNotNone(cc, "no C compiler on the path")
        with tempfile.TemporaryDirectory(prefix="fetch-range-") as directory:
            source = Path(directory) / "fetch.c"
            binary = Path(directory) / "fetch"
            source.write_text(FETCH_HARNESS.replace("@FUNCTIONS@", functions))
            # A break may leave a variable unused, which is not what it breaks.
            flags = ["-std=gnu11", "-O1", "-Wall", "-Wno-unused-variable", "-Werror"]
            subprocess.run([cc, *flags, str(source), "-o", str(binary)], check=True)
            return subprocess.run([str(binary)], capture_output=True, text=True, check=False)

    def test_every_fetch_stays_in_memory(self) -> None:
        result = self.run_fetch(self.functions)
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_every_break_fails(self) -> None:
        for name, (old, new) in FETCH_MUTANTS.items():
            with self.subTest(mutant=name):
                self.assertEqual(self.functions.count(old), 1, "the mutant does not apply once")
                result = self.run_fetch(self.functions.replace(old, new, 1))
                self.assertNotEqual(result.returncode, 0, f"{name} was not detected")


class AddressSiteTests(unittest.TestCase):
    """A command that takes an address keeps the memory it found, and no site is left out."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.patch = PATCH.read_text()
        cls.base = "src/kosmickrisp/vulkan/"

    def test_no_function_the_patch_adds_takes_an_address_and_forgets_it(self) -> None:
        # The post-image of the patch holds each function it adds whole, so this
        # runs where the Mesa sources are not prepared.
        files = sorted(
            {
                line.split(" b/", 1)[1]
                for line in self.patch.splitlines()
                if line.startswith("diff --git ")
                and self.base + "kk_" in line
                and line.endswith(".c")
            }
        )
        self.assertGreater(len(files), 5)
        broken = []
        for path in files:
            broken += address_sites_of(path.rsplit("/", 1)[1], post_image(self.patch, path))
        self.assertEqual(broken, [])

    def test_the_functions_that_resolve_an_address_note_the_memory(self) -> None:
        image = post_image(self.patch, self.base + "kk_cmd_buffer.c")
        for name, call in (
            ("kk_cmd_resolve_address", "kk_device_resolve_address("),
            ("kk_cmd_find_memory", "kk_device_find_memory("),
        ):
            body = c_function(image, name)
            self.assertIn(call, body)
            self.assertIn("kk_cmd_note_memory(", body)
        self.assertEqual(image.count("kk_device_resolve_address("), 1)
        self.assertEqual(image.count("kk_device_find_memory("), 1)

    @unittest.skipUnless(mesa_driver_sources(), "the Mesa sources are not prepared")
    def test_no_function_of_the_driver_takes_an_address_and_forgets_it(self) -> None:
        driver = mesa_driver_sources()
        assert driver is not None
        self.assertEqual(address_sites(driver), [])

    @unittest.skipUnless(mesa_driver_sources(), "the Mesa sources are not prepared")
    def test_a_command_of_the_driver_that_forgets_is_noticed(self) -> None:
        driver = mesa_driver_sources()
        assert driver is not None
        text = (driver / "kk_cmd_copy.c").read_text()
        self.assertEqual(address_sites_of("kk_cmd_copy.c", text), [])
        for name in ("kk_CmdFillMemoryKHR", "kk_CmdUpdateMemoryKHR", "kk_CmdCopyMemoryKHR"):
            with self.subTest(command=name):
                body = c_function(text, name)
                self.assertIn("kk_cmd_resolve_address(", body)
                forgetful = text.replace(body, body.replace("kk_cmd_resolve_address(", "resolve("))
                broken = address_sites_of("kk_cmd_copy.c", forgetful)
                self.assertEqual(len(broken), 1, broken)
                self.assertIn(name, broken[0])

    def test_a_function_that_forgets_is_noticed(self) -> None:
        with tempfile.TemporaryDirectory(prefix="address-sites-") as directory:
            root = Path(directory)
            (root / "kk_cmd_example.c").write_text(
                "void\nkk_CmdExample(struct kk_cmd_buffer *cmd, const Info *pInfo)\n{\n"
                "   use(pInfo->addressRange.address);\n}\n"
                "void\nkk_CmdFine(struct kk_cmd_buffer *cmd, const Info *pInfo)\n{\n"
                "   if (!kk_cmd_range_is_memory(cmd, pInfo->addressRange.address, 4))\n"
                "      return;\n}\n"
                "void\nkk_CmdOwnWalk(struct kk_cmd_buffer *cmd, const Info *pInfo)\n{\n"
                "   kk_device_find_memory(dev, pInfo->addressRange.address, 4);\n}\n"
            )
            broken = address_sites(root)
            self.assertEqual(len(broken), 2, broken)
            self.assertIn("kk_CmdExample", broken[0])
            self.assertIn("kk_CmdOwnWalk", broken[1])


META_RANGE_OPENS = (
    "   cmd->meta_range = (struct kk_memory_extent){\n"
    "      .address = buf.gpu,\n"
    "      .size = buffer->vk.size,\n"
    "   };"
)
META_RANGE_BEGIN = (
    "   save->meta_range = cmd->meta_range;\n   cmd->meta_range = (struct kk_memory_extent){0};"
)
META_RANGE_END = "   cmd->meta_range = save->meta_range;\n}"
# The runtime's commands that draw or copy from a vertex buffer the driver maps.
META_COMMANDS = (
    "vk_meta_blit_image2",
    "vk_meta_resolve_image2",
    "vk_meta_clear_attachments",
    "vk_meta_resolve_rendering",
)
# The calls of the runtime that map no buffer.
META_CALLS_WITHOUT_A_MAP = (
    "vk_meta_create_image_view",
    "vk_meta_device_init",
    "vk_meta_device_finish",
)


def meta_range_scope_problems(meta: str) -> list[str]:
    """What breaks the scope of the driver's own range in the part of kk_cmd_meta.c the patch changes."""
    problems = []
    for what, text in (
        ("the map of a meta buffer opens the range", META_RANGE_OPENS),
        ("kk_meta_begin leaves no range open", META_RANGE_BEGIN),
        ("kk_meta_end puts the saved range back", META_RANGE_END),
    ):
        if meta.count(text) != 1:
            problems.append(what)
    if len(re.findall(r"->meta_range =", meta)) != 4:
        problems.append("something else writes the range")
    return problems


def meta_command_brackets(text: str) -> list[str]:
    """Each meta command of kk_cmd_meta.c runs between kk_meta_begin() and kk_meta_end()."""
    problems = []
    for name, _line, body in c_functions(text):
        for command in META_COMMANDS:
            for use in re.finditer(rf"\b{command}\(", body):
                begin = body.rfind("kk_meta_begin(", 0, use.start())
                end = body.find("kk_meta_end(", use.end())
                if begin < 0 or end < 0:
                    problems.append(f"{name} calls {command} outside kk_meta_begin and kk_meta_end")
    return problems


class MetaRangeScopeTests(unittest.TestCase):
    """The driver's own vertex range is open only while a meta command of the driver runs."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.meta = post_image(PATCH.read_text(), "src/kosmickrisp/vulkan/kk_cmd_meta.c")

    def test_the_range_is_opened_by_the_map_and_closed_by_begin_and_end(self) -> None:
        self.assertEqual(meta_range_scope_problems(self.meta), [])

    def test_every_break_of_the_scope_is_noticed(self) -> None:
        for name, (old, new) in {
            "the end does not put it back": (META_RANGE_END, "}"),
            "the begin leaves it open": (
                META_RANGE_BEGIN,
                "   save->meta_range = cmd->meta_range;",
            ),
            "the map does not open it": (META_RANGE_OPENS, "   (void)buf;"),
            "a command opens it a second time": (
                META_RANGE_END,
                "   cmd->meta_range = save->meta_range;\n   cmd->meta_range = save->meta_range;\n}",
            ),
        }.items():
            with self.subTest(mutant=name):
                self.assertEqual(self.meta.count(old), 1)
                self.assertNotEqual(
                    meta_range_scope_problems(self.meta.replace(old, new, 1)), [], name
                )

    @unittest.skipUnless(mesa_driver_sources(), "the Mesa sources are not prepared")
    def test_every_meta_command_of_the_driver_runs_inside_the_scope(self) -> None:
        driver = mesa_driver_sources()
        assert driver is not None
        text = (driver / "kk_cmd_meta.c").read_text()
        self.assertEqual(meta_command_brackets(text), [])
        for command in META_COMMANDS:
            self.assertIn(f"{command}(", text)
        # No other file of the driver draws or copies through the runtime.
        for path in sorted(driver.glob("kk_*.c")):
            if path.name == "kk_cmd_meta.c":
                continue
            for use in re.findall(r"\bvk_meta_\w+\(", path.read_text()):
                self.assertIn(use[:-1], META_CALLS_WITHOUT_A_MAP, f"{path.name} calls {use}")

    def test_a_meta_command_outside_the_scope_is_noticed(self) -> None:
        inside = "void\nkk_Example(void)\n{\n   kk_meta_begin(cmd);\n   vk_meta_blit_image2(a);\n   kk_meta_end(cmd);\n}\n"
        outside = "void\nkk_Example(void)\n{\n   vk_meta_blit_image2(a);\n   kk_meta_end(cmd);\n}\n"
        self.assertEqual(meta_command_brackets(inside), [])
        self.assertEqual(len(meta_command_brackets(outside)), 1)


class ClearBatchTests(unittest.TestCase):
    """A clear sets the header of its batch of rectangles and not the 6 KiB behind it."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.clear = post_image(PATCH.read_text(), "src/vulkan/runtime/vk_meta_clear.c")

    def test_the_batch_is_not_zeroed_whole(self) -> None:
        self.assertNotRegex(self.clear, r"struct vk_meta_clear_rects batch = \{")
        self.assertEqual(self.clear.count("struct vk_meta_clear_rects batch;"), 2)
        self.assertEqual(self.clear.count("vk_meta_clear_rects_init(&batch, cmd, meta, "), 2)

    def test_the_header_is_set_whole(self) -> None:
        init = c_function(self.clear, "vk_meta_clear_rects_init")
        for field in ("cmd", "meta", "sort", "drawn", "count"):
            self.assertRegex(init, rf"batch->{field} = ")
        # What the rectangles hold is written before it is read.
        self.assertNotIn("batch->rects", init)


class ImageSideTests(unittest.TestCase):
    """A region names the mip level, texels and layers of its image; a bind fits its memory."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.functions = image_side_functions(PATCH.read_text())

    def test_the_functions_are_exact_over_the_grid(self) -> None:
        result = run_image_harness(self.functions)
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_every_break_of_the_functions_fails(self) -> None:
        for name, (old, new) in IMAGE_MUTANTS.items():
            with self.subTest(mutant=name):
                self.assertEqual(self.functions.count(old), 1, "the mutant does not apply once")
                result = run_image_harness(self.functions.replace(old, new, 1))
                self.assertNotEqual(result.returncode, 0, f"{name} was not detected")


class BindLogNumberTests(unittest.TestCase):
    """The number a refused image bind logs is the place of the plane, not a wrapped sum."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.patch = PATCH.read_text()
        cls.functions = c_function(
            post_image(cls.patch, "src/kosmickrisp/vulkan/kk_image.c"),
            "kk_image_plane_offset_in_memory_for_log",
        )

    def test_the_function_is_exact(self) -> None:
        result = run_image_harness(self.functions, LOG_OFFSET_HARNESS)
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_every_break_of_the_function_fails(self) -> None:
        for name, (old, new) in LOG_OFFSET_MUTANTS.items():
            with self.subTest(mutant=name):
                self.assertEqual(self.functions.count(old), 1, "the mutant does not apply once")
                result = run_image_harness(self.functions.replace(old, new, 1), LOG_OFFSET_HARNESS)
                self.assertNotEqual(result.returncode, 0, f"{name} was not detected")

    def test_the_refusals_log_the_function_not_a_sum(self) -> None:
        image = post_image(self.patch, "src/kosmickrisp/vulkan/kk_image.c")
        self.assertNotIn("info->memoryOffset + image->planes[plane].offset_B,", image)
        self.assertEqual(image.count("kk_image_plane_offset_in_memory_for_log(&image->planes"), 2)


class DrawRecordsTests(unittest.TestCase):
    """The bytes of the records a draw fills are in 64 bits, or the command buffer fails."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.functions = c_function(
            post_image(PATCH.read_text(), "src/kosmickrisp/vulkan/kk_cmd_draw.c"),
            "kk_draw_records_B",
        )

    def test_the_function_is_exact(self) -> None:
        result = run_image_harness(self.functions, RECORDS_HARNESS)
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_every_break_of_the_function_fails(self) -> None:
        for name, (old, new) in RECORDS_MUTANTS.items():
            with self.subTest(mutant=name):
                self.assertEqual(self.functions.count(old), 1, "the mutant does not apply once")
                result = run_image_harness(self.functions.replace(old, new, 1), RECORDS_HARNESS)
                self.assertNotEqual(result.returncode, 0, f"{name} was not detected")


class RangeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.patch = PATCH.read_text()
        cls.functions = range_functions(cls.patch)

    def test_the_functions_are_exact_over_the_grid(self) -> None:
        result = run_harness(self.functions, RANGE_HARNESS)
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_every_break_of_the_functions_fails(self) -> None:
        for name, (old, new) in RANGE_MUTANTS.items():
            with self.subTest(mutant=name):
                self.assertIn(old, self.functions, "the mutant does not apply")
                result = run_harness(self.functions.replace(old, new, 1), RANGE_HARNESS)
                self.assertNotEqual(result.returncode, 0, f"{name} was not detected")


class ClippedCountTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.patch = PATCH.read_text()
        cls.function = clipped_count_function(cls.patch)

    def test_the_function_is_exact_over_the_grid(self) -> None:
        result = run_harness(self.function)
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_every_break_of_the_function_fails(self) -> None:
        for name, (old, new) in MUTANTS.items():
            with self.subTest(mutant=name):
                self.assertIn(old, self.function, "the mutant does not apply")
                result = run_harness(self.function.replace(old, new, 1))
                self.assertNotEqual(result.returncode, 0, f"{name} was not detected")

    def test_the_guards_of_gpu_accesses_call_it(self) -> None:
        self.assertEqual(missing_sites(self.patch), [])

    def test_a_guard_that_is_left_out_is_noticed(self) -> None:
        for name, (text, _) in SITES.items():
            with self.subTest(site=name):
                lines = [
                    line
                    for line in self.patch.splitlines()
                    if not (line.startswith("+") and text in line[1:])
                ]
                self.assertIn(name, missing_sites("\n".join(lines)))


if __name__ == "__main__":
    unittest.main()
