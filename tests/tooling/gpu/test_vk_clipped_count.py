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
    "the buffers of transform feedback and the vertex buffers, by address": (
        "if (!kk_cmd_range_is_memory(cmd, range.address, range.size))",
        2,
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
    "the index buffer by address": ("                               pInfo->addressRange.size))", 1),
    "the footprint of a copy with an image": ("if (!vk_buffer_image_footprint(", 1),
    "the footprint of a copy with a buffer": (
        "!kk_buffer_image_region_fits(cmd, buffer, region, &info))",
        2,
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
    "a stride of none divides": ("   if (stride == 0)\n      return count;\n", ""),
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
#define likely(x) (x)
#define p_atomic_read(p) (*(p))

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
#define util_dynarray_foreach(a, T, elem)                                     \
   for (T *elem = (T *)(a)->data;                                             \
        elem < (T *)((char *)(a)->data + (a)->size); elem++)

/* The device: a list of memory objects, the count of the ones freed, and how
 * often the lock of the address space was taken. */
struct kk_bo {
   uint64_t gpu;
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
   struct util_dynarray checked_memory;
   uint64_t checked_frees;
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
   return s == 0 ? 0 : s == SLOTS - 1 ? UINT64_MAX - 0x1fff : 0x10000ull * s;
}

/* Every object has a size of its own, so that one is told from another that
 * takes its place. */
static void
world_alloc(struct world *w, unsigned s)
{
   struct kk_device_memory *m = calloc(1, sizeof(*m));
   m->id = ++w->serial;
   m->bo_storage.gpu = slot_base(s);
   m->bo = &m->bo_storage;
   m->vk.size = 0x100 + m->id;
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
   memset(&r->cmd->address_cache, 0, sizeof(r->cmd->address_cache));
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

static unsigned bad;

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

int main(void)
{
   direct_tests_of_the_cache();

   static struct world w;
   static struct recording r;
   struct kk_cmd_buffer *cmd = new_cmd_buffer(&w.dev);
   r.cmd = cmd;
   directed_tests(&w, &r);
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
      switch (next(&state) % 12) {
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
               want = oracle_fitting((u128)m->bo->gpu + m->vk.size - address, stride, element,
                                     max_count);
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
        "      *generation = p_atomic_read(&dev->address_space.frees);\n",
        "      *generation = 0;\n",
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
        "   return false;\n}",
        "   return false;\n}",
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
        rf"^(?:static )?(?:inline )?(?:const )?(?:struct )?\w+ ?\*?\n{name}\(.*?^\}}\n",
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
            for name in ("kk_find_memory_locked", "kk_device_find_memory", "kk_device_holds_memory")
        ),
        *(
            c_function(command, name)
            for name in (
                "kk_cmd_note_memory",
                "kk_cmd_find_memory",
                "kk_cmd_range_is_memory",
                "kk_cmd_fitting_draws",
                "kk_cmd_memory_is_held",
            )
        ),
    ]
    return "\n".join(types) + SPLIT + "\n".join(functions)


def run_c_harness(source: str) -> subprocess.CompletedProcess[str]:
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

    def test_every_break_fails(self) -> None:
        for name, (old, new) in {**CACHE_MUTANTS, **LOOKUP_MUTANTS}.items():
            with self.subTest(mutant=name):
                self.assertEqual(self.source.count(old), 1, "the mutant does not apply once")
                result = run_c_harness(self.source.replace(old, new, 1))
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
