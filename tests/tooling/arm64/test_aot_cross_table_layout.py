#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The cross table's layout, as the generated AOT code reads it.

The thunks the rewriter emits call the host through the first four members of
CrossTable (refill, lookup, MOPS, page-crossing access) and read the entry the
host answers with at two displacements (bias, page states). The header states
those offsets in static_asserts, which the compiler holds to the real layout.
The generator writes them into the code it emits (tools/aot/rewrite.py names
them XTAB_* and CROSS_*, except the lookup member's load, which carries the
displacement as a literal), so a constant the generator declares says nothing
about what it emits.

This test runs the generator on a tiny library that needs all four thunks,
decodes the displacement each emitted load reads, and holds them to the
header's offsets. It reads no build product.

usage: test_aot_cross_table_layout.py [--tools DIR] [--header FILE]
       (a generator or header other than the repository's, for a mutation)
"""

__import__("sys").dont_write_bytecode = True

import argparse
import pathlib
import re
import struct
import sys
import unittest

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
HEADER = REPOSITORY / "darwin" / "cpu" / "arm64" / "aot" / "aot_runtime.hpp"
TOOLS = REPOSITORY / "tools" / "aot"

# What the accepted artifact's code reads: a layout change is an artifact
# change, and the generator's inputs name it.
PINNED = {
    ("CrossTable", "refill"): 0, ("CrossTable", "lookup"): 8,
    ("CrossTable", "mops"): 16, ("CrossTable", "cross"): 24,
    ("CrossEntry", "bias"): 16, ("CrossEntry", "pages"): 24,
}

BLR_X9 = 0xd63f0120
SP = 31
X9 = 9


def header_offsets(text: str) -> dict:
    """The offsets the header's static_asserts state. Each is a plain decimal
    number followed by the end of its comparison; an expression is not one."""
    found: dict = {}
    pattern = re.compile(
        r"offsetof\(\s*(CrossTable|CrossEntry)\s*,\s*(\w+)\s*\)\s*==\s*"
        r"(\d+)\s*(?=&&|\))")
    for owner, member, value in pattern.findall(text):
        key = (owner, member)
        if key in found:
            raise ValueError(f"{owner}::{member} is stated twice")
        found[key] = int(value)
    missing = sorted(set(PINNED) - set(found))
    if missing:
        raise ValueError("the header states no plain offset for " +
                         ", ".join(f"{o}::{m}" for o, m in missing))
    return {key: found[key] for key in PINNED}


def load_register_offset(word: int):
    """(Rt, Rn, byte displacement) of an `ldr xt, [xn, #imm]`, else None."""
    if word & 0xffc00000 != 0xf9400000:
        return None
    return word & 31, (word >> 5) & 31, ((word >> 10) & 0xfff) * 8


def emitted_offsets(tools: pathlib.Path) -> dict:
    """The displacements the generator's code loads the members of the table
    and the entry from, for a library with a load, a store, an indirect
    branch and a MOPS epilogue (the sites of every thunk)."""
    sys.path.insert(0, str(tools))
    import a64decode
    import elf64
    import fixture
    import rewrite

    class OneSegment:
        """The parts of an ELF library the rewriter reads: one code segment
        that unwind information would cut into the functions given."""

        def __init__(self, words, functions, base=0x1000):
            self.base = base
            self.code = struct.pack(f"<{len(words)}I", *words)
            self.data = self.code
            self._functions = [elf64.Function(base + start, base + end)
                               for start, end in functions]
            self.sha256 = "00" * 32
            self.build_id = b"\0" * 16

        def executable_segment(self):
            return elf64.Segment(self.base, 0, len(self.code),
                                 len(self.code), 5)

        def functions(self):
            return self._functions

        def read_vaddr(self, vaddr, size):
            return self.code[vaddr - self.base:vaddr - self.base + size]

    words = [
        0xf9400020,                          # ldr x0, [x1]
        0xf9000020,                          # str x0, [x1]
        0xd61f0040,                          # br x2
        fixture.mops("cpy", 2, 0, 0, 2, 1),  # cpye [x0]!, [x1]!, x2!
        0xd65f03c0,                          # ret
    ]
    library = rewrite.Library(
        0, "/test/lib.so", OneSegment(words, [(0, 4 * len(words))]),
        a64decode.Decoder(), rewrite.read_layout(rewrite.LAYOUT_HEADER))
    digests = [1] * ((library.table_end - library.table_base) // 4096)
    blob = library.build(digests)["unit"]
    unit = list(struct.unpack(f"<{len(blob) // 4}I", blob))

    def call_through_table(label: str) -> int:
        """The displacement of the load that fetches the function the first
        `blr x9` after the label calls: the nearest `ldr x9, [xn, #d]` before
        it whose base is not the stack (that load only fetches the table)."""
        start = library.asm.label_address(label) // 4
        call = next(at for at in range(start, len(unit))
                    if unit[at] == BLR_X9)
        for at in range(call - 1, max(start, call - 8) - 1, -1):
            load = load_register_offset(unit[at])
            if load and load[0] == X9 and load[1] != SP:
                return load[2]
        raise AssertionError(f"no member load before the call after {label}")

    (mops_key,) = library.mops_keys
    emitted = {
        ("CrossTable", "refill"): call_through_table("REFILL"),
        ("CrossTable", "lookup"): call_through_table("XLIB"),
        ("CrossTable", "mops"): call_through_table(
            library.mops_label(mops_key) + "_slow"),
        ("CrossTable", "cross"): call_through_table("REFILL_CROSS"),
    }
    # After the lookup returns, the thunk reads the entry's bias and then its
    # page states through T1.
    lookup_call = next(
        at for at in range(library.asm.label_address("XLIB") // 4, len(unit))
        if unit[at] == BLR_X9)
    entry_loads = [
        load[2] for load in (load_register_offset(word)
                             for word in unit[lookup_call:lookup_call + 40])
        if load and load[0] == rewrite.T0 and load[1] == rewrite.T1]
    assert len(entry_loads) >= 2, entry_loads
    emitted[("CrossEntry", "bias")] = entry_loads[0]
    emitted[("CrossEntry", "pages")] = entry_loads[1]
    return emitted


class CrossTableLayoutTests(unittest.TestCase):
    def test_the_header_states_the_offsets_the_artifact_reads(self):
        self.assertEqual(header_offsets(HEADER.read_text()), PINNED)

    def test_the_emitted_loads_read_the_headers_offsets(self):
        self.assertEqual(emitted_offsets(TOOLS),
                         header_offsets(HEADER.read_text()))

    def test_an_offset_that_is_an_expression_is_refused(self):
        states = ("static_assert(offsetof(CrossTable, refill) == 0 &&\n"
                  "  offsetof(CrossTable, lookup) == 8 &&\n"
                  "  offsetof(CrossTable, mops) == 16 &&\n"
                  "  offsetof(CrossTable, cross) == %s);\n"
                  "static_assert(offsetof(CrossEntry, bias) == 16 &&\n"
                  "  offsetof(CrossEntry, pages) == 24);\n")
        self.assertEqual(header_offsets(states % "24")[("CrossTable", "cross")],
                         24)
        for expression in ("24 + 8", "0x18", "(24)", "8 * 3"):
            with self.subTest(expression=expression):
                with self.assertRaises(ValueError):
                    header_offsets(states % expression)

    def test_an_offset_stated_twice_is_refused(self):
        text = ("static_assert(offsetof(CrossTable, refill) == 0);\n"
                "static_assert(offsetof(CrossTable, refill) == 0);\n")
        with self.assertRaises(ValueError):
            header_offsets(text)


def main() -> int:
    global HEADER, TOOLS
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--tools", type=pathlib.Path)
    parser.add_argument("--header", type=pathlib.Path)
    arguments, rest = parser.parse_known_args()
    if arguments.tools:
        TOOLS = arguments.tools
    if arguments.header:
        HEADER = arguments.header
    unittest.main(argv=[sys.argv[0]] + rest)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
