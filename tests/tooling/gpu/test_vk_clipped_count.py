#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

"""The clip that the guest index bounds of the Mesa patch share.

Several guards of the Metal Vulkan driver cut an index range a guest chose to
the array it indexes with vk_clipped_count(). Some of the faults they prevent
are accesses of the GPU, which a recording does not run and a row of
gpu-venus-guest-index-bounds does not send: the reset and the copy of the
results of a command buffer, and the timestamps of a pool. This test compiles
the function exactly as the patch adds it and checks it against a count made in
64 bits over a grid of sizes, firsts and counts that includes the top of 32
bits, then breaks it in the ways a reader would and requires every break to
fail. It also requires the sites of those guards to call it.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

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
    "the copy of the results of queries": (
        "queryCount = vk_clipped_count(pool->vk.query_count, firstQuery, queryCount);",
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


def missing_sites(patch: str) -> list[str]:
    """The guards whose call the patch does not add, or adds too few times."""
    added = added_lines(patch)
    return [name for name, (text, least) in SITES.items() if added.count(text) < least]


def compiler() -> str:
    found = shutil.which("c++") or shutil.which("clang++")
    if found is None:
        raise AssertionError("no C++ compiler on the path")
    return found


def run_harness(function: str) -> subprocess.CompletedProcess[str]:
    with tempfile.TemporaryDirectory(prefix="clipped-count-") as directory:
        source = Path(directory) / "clip.cpp"
        binary = Path(directory) / "clip"
        source.write_text(HARNESS % {"function": function})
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
