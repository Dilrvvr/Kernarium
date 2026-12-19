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

The addresses a command names are looked up in the device's memory objects, which
takes a lock and a walk of every allocation. A command buffer keeps the last
objects it found (struct kk_address_cache), so that the lookup of an address in
one of them is a few compares, and it forgets them when any memory is freed. The
last class here compiles that cache as the patch adds it, runs it beside a model
of a device that allocates and frees under it, and breaks it in nine ways.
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
    "the commands and the count of an indirect draw by address": (
        "vk_strided_bytes(pInfo->maxDrawCount, pInfo->addressRange.stride,",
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
        "if (likely(kk_device_range_in_memory(kk_cmd_buffer_device(cmd),",
        1,
    ),
    "the count of the memory that is freed": ("p_atomic_inc(&dev->address_space.frees);", 1),
    "the cache of a command buffer": ("&cmd->address_cache, address, size)))", 1),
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
    return "\n".join(
        function_of(patch, name, kind)
        for name, kind in (
            ("vk_range_fits", "bool"),
            ("vk_clipped_range", "uint64_t"),
            ("vk_strided_bytes", "uint64_t"),
        )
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
}


CACHE_HARNESS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint64_t VkDeviceAddress;
typedef uint64_t VkDeviceSize;

/* What it is to lie inside a memory object, in 128 bits. */
typedef unsigned __int128 u128;
static inline bool
kk_device_address_range_contains(uint64_t allocation_address, uint64_t allocation_size,
                                 VkDeviceAddress address, VkDeviceSize size)
{
   if (size == 0)
      return address >= allocation_address &&
             (u128)address <= (u128)allocation_address + allocation_size;
   return address >= allocation_address &&
          (u128)address + size <= (u128)allocation_address + allocation_size;
}

%(functions)s

#define SLOTS 12

struct model {
   bool live[SLOTS];
   uint64_t base[SLOTS];
   uint64_t size[SLOTS];
   uint64_t frees;
};

static bool
lookup(const struct model *m, struct kk_address_cache *cache, uint64_t address, uint64_t size)
{
   if (size == 0 && address == 0)
      return true;
   if (kk_address_cache_contains(cache, m->frees, address, size))
      return true;
   for (unsigned i = 0; i < SLOTS; i++) {
      if (m->live[i] && kk_device_address_range_contains(m->base[i], m->size[i], address, size)) {
         kk_address_cache_insert(cache, m->frees, m->base[i], m->size[i]);
         return true;
      }
   }
   return false;
}

static bool
holds(const struct model *m, uint64_t address, uint64_t size)
{
   if (size == 0 && address == 0)
      return true;
   for (unsigned i = 0; i < SLOTS; i++)
      if (m->live[i] && kk_device_address_range_contains(m->base[i], m->size[i], address, size))
         return true;
   return false;
}

static uint32_t
next(uint32_t *state)
{
   *state = *state * 1664525u + 1013904223u;
   return *state >> 8;
}

int main(void)
{
   unsigned bad = 0;
   struct kk_address_cache cache = {0};
   if (kk_address_cache_contains(&cache, 0, 0x1000, 1) || kk_address_cache_contains(&cache, 0, 0, 0))
      bad++;
   kk_address_cache_insert(&cache, 0, 0x1000, 0x100);
   if (!kk_address_cache_contains(&cache, 0, 0x1000, 0x100) ||
       !kk_address_cache_contains(&cache, 0, 0x10c0, 0x40) ||
       kk_address_cache_contains(&cache, 0, 0xfff, 1) ||
       kk_address_cache_contains(&cache, 0, 0x10c0, 0x41) ||
       kk_address_cache_contains(&cache, 0, 0x1100, 1))
      bad++;
   /* A free drops what was found, and the object that comes next starts again. */
   if (kk_address_cache_contains(&cache, 1, 0x1000, 0x10))
      bad++;
   kk_address_cache_insert(&cache, 1, 0x2000, 0x100);
   if (kk_address_cache_contains(&cache, 1, 0x1000, 0x10) ||
       !kk_address_cache_contains(&cache, 1, 0x2000, 0x10) ||
       kk_address_cache_contains(&cache, 0, 0x2000, 0x10))
      bad++;
   /* It keeps the last KK_ADDRESS_CACHE_ENTRIES objects. */
   struct kk_address_cache four = {0};
   for (unsigned i = 0; i < KK_ADDRESS_CACHE_ENTRIES; i++)
      kk_address_cache_insert(&four, 7, 0x10000ull * (i + 1), 0x100);
   for (unsigned i = 0; i < KK_ADDRESS_CACHE_ENTRIES; i++)
      if (!kk_address_cache_contains(&four, 7, 0x10000ull * (i + 1), 0x100))
         bad++;
   kk_address_cache_insert(&four, 7, 0x10000ull * (KK_ADDRESS_CACHE_ENTRIES + 1), 0x100);
   if (kk_address_cache_contains(&four, 7, 0x10000, 0x100) ||
       !kk_address_cache_contains(&four, 7, 0x20000, 0x100) ||
       !kk_address_cache_contains(&four, 7, 0x10000ull * (KK_ADDRESS_CACHE_ENTRIES + 1), 0x100))
      bad++;
   /* An object at the top of the address space. */
   struct kk_address_cache top = {0};
   kk_address_cache_insert(&top, 0, UINT64_MAX - 0xff, 0x100);
   if (!kk_address_cache_contains(&top, 0, UINT64_MAX - 0x7f, 0x80) ||
       kk_address_cache_contains(&top, 0, UINT64_MAX - 0x7f, 0x81) ||
       kk_address_cache_contains(&top, 0, 0x10, 0x10))
      bad++;
   /* A device that allocates and frees under a cache that is never cleared. */
   struct model m = {0};
   struct kk_address_cache used = {0};
   uint32_t state = 12345;
   for (unsigned step = 0; step < 20000 && bad < 4; step++) {
      const uint32_t slot = next(&state) %% SLOTS;
      switch (next(&state) %% 8) {
      case 0:
         if (!m.live[slot]) {
            m.live[slot] = true;
            m.base[slot] = 0x10000ull * (slot + 1);
            m.size[slot] = 0x100 + next(&state) %% 0x8000;
         }
         break;
      case 1:
         if (m.live[slot]) {
            m.live[slot] = false;
            m.frees++;
         }
         break;
      default: {
         const uint64_t address = 0x10000ull * (slot + 1) - 0x10 + next(&state) %% 0x8100;
         const uint64_t size = next(&state) %% 0x200;
         if (lookup(&m, &used, address, size) != holds(&m, address, size))
            bad++;
         break;
      }
      }
   }
   return bad != 0;
}
"""

# The breaks of the cache, each of which a lookup that is a few compares would
# take for the right answer.
CACHE_MUTANTS = {
    "the entries of an earlier count of frees are used": (
        "   if (cache->generation != generation)\n      return false;\n",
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


def cache_functions(patch: str) -> str:
    """The cache of a command buffer's lookups, as the patch adds it."""
    added = added_lines(patch)
    define = re.search(r"#define KK_ADDRESS_CACHE_ENTRIES \d+\n", added)
    struct = re.search(r"struct kk_address_cache \{.*?\n\};\n", added, re.DOTALL)
    if define is None or struct is None:
        raise AssertionError("the patch does not add the cache of the lookups")
    return "\n".join(
        (
            define.group(0),
            struct.group(0),
            function_of(patch, "kk_address_cache_contains", "bool"),
            function_of(patch, "kk_address_cache_insert", "void"),
        )
    )


def run_c_harness(functions: str) -> subprocess.CompletedProcess[str]:
    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    if cc is None:
        raise AssertionError("no C compiler on the path")
    with tempfile.TemporaryDirectory(prefix="address-cache-") as directory:
        source = Path(directory) / "cache.c"
        binary = Path(directory) / "cache"
        source.write_text(CACHE_HARNESS % {"functions": functions})
        subprocess.run(
            [cc, "-std=gnu11", "-O1", "-Wall", "-Werror", str(source), "-o", str(binary)],
            check=True,
        )
        return subprocess.run([str(binary)], capture_output=True, text=True, check=False)


class AddressCacheTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.functions = cache_functions(PATCH.read_text())

    def test_the_cache_agrees_with_the_objects_of_a_device(self) -> None:
        result = run_c_harness(self.functions)
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_every_break_of_the_cache_fails(self) -> None:
        for name, (old, new) in CACHE_MUTANTS.items():
            with self.subTest(mutant=name):
                self.assertIn(old, self.functions, "the mutant does not apply")
                result = run_c_harness(self.functions.replace(old, new, 1))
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
