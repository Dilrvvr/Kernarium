#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The I8MM copy rule and its differential exclusions on an ELF fixture."""

import pathlib
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools/aot"))
import a64decode
import elf64
import fixture
import rewrite

FORMS = (
    0x0F00F000,
    0x4F20F800,
    0x0F80F000,
    0x4FA0F800,
    0x0E809C00,
    0x4E809C00,
    0x4E80A400,
    0x6E80A400,
    0x4E80AC00,
)
NEIGHBOURS = (
    0x0E80A400,
    0x6E80AC00,
    0x4F40F000,
    0x4FC0F000,
    0x6E40EC00,
    0x2E40FC00,
    0x0EA16800,
    0x1E634000,
    0x44807800,
    0x44A01800,
    0x45009800,
    0x0F00E000,
)
BODY = 0x7C20
STUB = BODY - 8
GAP = fixture.SYMBOLS_NO_RANGE[0]
CALL = fixture.COVER_CALLER
CFI = fixture.COVER_STUB
OUTSIDE = fixture.COVER_DIRECT
# The differential fixture also contributes one word for each form.
DIFFERENTIAL_FORMS = fixture.I8MM_WORDS[:6]


def test_elf() -> bytes:
    image = bytearray(fixture.build())
    elf = elf64.Elf(image)
    _, symtab, size = elf.sections[".symtab"]
    _, strings, _ = elf.sections[".strtab"]
    edits = {
        b"symbol_only": (b"BLOCK__I8MM", BODY, 4 * (len(FORMS + NEIGHBOURS) + 1)),
        b"no_size": (b"zz_i8mm", GAP, 0),
        b"exported": (b"stub", STUB, 0),
        b"unclassified": (b"outside", OUTSIDE, 0),
    }
    for at in range(symtab, symtab + size, 24):
        (name,) = struct.unpack_from("<I", image, at)
        end = image.index(0, strings + name)
        old = bytes(image[strings + name : end])
        if old in edits:
            new, value, length = edits[old]
            image[strings + name : end] = new.ljust(len(old), b"\0")
            struct.pack_into("<QQ", image, at + 8, value, length)
    sequences = {
        BODY: (*FORMS, *NEIGHBOURS, fixture.RET),
        STUB: (fixture.NOP, fixture.NOP),
        GAP: (FORMS[2], fixture.RET),
        CALL: (fixture.bl(CALL, BODY), fixture.RET),
        CFI + 4: (fixture.b(CFI + 4, BODY),),
        OUTSIDE: (FORMS[2], fixture.RET),
    }
    for at, words in sequences.items():
        struct.pack_into(f"<{len(words)}I", image, at, *words)
    return bytes(image)


class I8MMTests(unittest.TestCase):
    def build(self, name="/test/fixture.so", override=False):
        with tempfile.TemporaryDirectory() as scratch:
            path = pathlib.Path(scratch) / "fixture.so"
            path.write_bytes(test_elf())
            return rewrite.build_unit((0, name, str(path), False, False, False, override))

    def test_exact_forms_and_positions(self):
        unit = self.build(sorted(rewrite.I8MM_DISPATCHED)[0])
        sites = unit["i8mm"]["native"]
        self.assertEqual(
            [at for at, _ in sites],
            list(range(BODY, BODY + 4 * len(FORMS), 4))
            + list(range(fixture.I8MM_AT, fixture.I8MM_AT + 4 * len(DIFFERENTIAL_FORMS), 4)),
        )
        for (_, position), expected in zip(sites, FORMS + DIFFERENTIAL_FORMS):
            self.assertEqual(struct.unpack_from("<I", unit["unit"], position), (expected,))
        self.assertEqual(unit["i8mm"]["stepped"], [GAP, OUTSIDE])
        for index in range(len(NEIGHBOURS)):
            self.assertIn(BODY + 4 * (len(FORMS) + index), dict(unit["step_list"]))
        self.assertEqual(dict(unit["step_list"])[GAP], "asimdelem:USDOT:FEAT_I8MM")
        _, manifest = rewrite.build_blob(
            [unit],
            rewrite.read_layout(rewrite.LAYOUT_HEADER),
            "fixture",
            False,
            manifest_sha256="00" * 32,
            system_sha256="00" * 32,
        )
        self.assertEqual(manifest["libraries"][0]["i8mm"], unit["i8mm"])

    def test_unlisted_library_steps_and_test_override_copies(self):
        unit = self.build()
        self.assertEqual(unit["i8mm"]["native"], [])
        self.assertEqual(len(unit["i8mm"]["stepped"]), len(FORMS + DIFFERENTIAL_FORMS) + 2)
        self.assertEqual(unit["i8mm_excluded"], [])
        self.assertEqual(
            len(self.build(override=True)["i8mm"]["native"]), len(FORMS + DIFFERENTIAL_FORMS)
        )

    def test_direct_and_fallthrough_predecessors(self):
        elf = elf64.Elf(test_elf())
        decoder = a64decode.Decoder()
        e = rewrite.i8mm_entry_predecessors(elf, {BODY}, decoder, set())
        self.assertTrue({STUB, STUB + 4, CFI, CALL} <= e)
        self.assertNotIn(CALL + 4, e)
        unit = self.build(override=True)
        self.assertTrue(any(start <= STUB < BODY < end for start, end in unit["i8mm_excluded"]))
        self.assertTrue(any(start <= STUB < end for start, end in unit["functions"]))
        self.assertFalse(any(start <= CALL + 4 < end for start, end in unit["i8mm_excluded"]))

    def test_conditional_branch_precedes_native_i8mm(self):
        branch = 0x1000
        loop = branch + 4
        native = branch + 8
        decoder = a64decode.Decoder()
        for hint in (0, 0x10):
            with self.subTest(hint=hint):
                image = bytearray(fixture.build())
                struct.pack_into(
                    "<III",
                    image,
                    branch,
                    fixture.b_cond(0, branch, native) | hint,
                    fixture.b(loop, loop),
                    0x4E80A400,
                )  # SMMLA
                excluded = rewrite.i8mm_entry_predecessors(
                    elf64.Elf(image), {native}, decoder, set()
                )
                self.assertTrue({branch, native} <= excluded)
                self.assertNotIn(loop, excluded)

    def test_stepped_words_cut_both_kinds_of_predecessor(self):
        elf = elf64.Elf(test_elf())
        e = rewrite.i8mm_entry_predecessors(elf, {BODY}, a64decode.Decoder(), {STUB + 4, CALL})
        self.assertTrue({BODY, CFI} <= e)
        self.assertFalse({STUB, STUB + 4, CALL} & e)


if __name__ == "__main__":
    unittest.main()
