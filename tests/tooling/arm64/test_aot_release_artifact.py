#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The AOT artifact of an Android release: what verify accepts and refuses.

A scripted release and a scripted tree stand in for the real ones: the check
reads files and digests only, and it must refuse an artifact that is not the
one the release, the descriptor and the tools in the tree name. Building from
a real image is covered by the AOT differential and guest rows.
"""

__import__("sys").dont_write_bytecode = True

import contextlib
import gzip
import io
import json
import os
import pathlib
import re
import shutil
import struct
import sys
import tempfile
import unittest
from unittest import mock

HERE = pathlib.Path(__file__).resolve()
sys.path.insert(0, str(HERE.parents[3] / "tools" / "aot"))

sys.path.insert(0, str(HERE.parents[1] / "support"))

import asm as A  # noqa: E402
import release_artifact as R  # noqa: E402
import rewrite  # noqa: E402
from test_aot_i8mm import BODY, GAP, STUB, test_elf as i8mm_elf  # noqa: E402
from aot_blob import (  # noqa: E402
    ENTER_AT,
    HASH_AT,
    HASH_SLOTS,
    HASHES_AT,
    RECORD_FIELDS_AT,
    RECORDS_AT,
    TABLE_AT,
    UNIT_BYTES,
    b_word,
    layout_blob,
    layout_i8mm_blob,
    unit_at,
)

RELEASE_ID = "20261201-los24-r99"
SYSTEM_SHA = "ab" * 32


def write_json(path: pathlib.Path, value: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n")


def make_tree(root: pathlib.Path) -> pathlib.Path:
    """A tree with the files the rewrite is a function of."""
    for index, relative in enumerate(R.GENERATOR_INPUTS):
        path = root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(f"input {index}\n")
    (root / "tools/aot/rewrite.py").write_text("BLOB_VERSION = 4\n")
    (root / "tools/aot/libraries.txt").write_text(
        "# libraries\nlibrary /system/lib64/libz.so\n"
        "library /apex/com.android.art/lib64/libart.so\n"
        "boot /system/framework/arm64/boot*.oat\n"
    )
    return root


def make_release(
    root: pathlib.Path, *, system_sha: str = SYSTEM_SHA, release_id: str = RELEASE_ID
) -> pathlib.Path:
    write_json(
        root / "release-manifest.json",
        {
            "acceptance": "accepted",
            "schema_version": 8,
            "release_id": release_id,
            "directory_name": f"lineage24-mainline6.18-4k-{release_id}",
        },
    )
    write_json(
        root / "guest/partition-layout.json",
        {
            "system_disk": {
                "partitions": [
                    {"name": "boot", "sha256": "00" * 32},
                    {"name": "system", "sha256": system_sha},
                ]
            }
        },
    )
    return root


def make_artifact(
    directory: pathlib.Path,
    tree: pathlib.Path,
    release: pathlib.Path,
    *,
    release_id: str = RELEASE_ID,
) -> dict:
    directory.mkdir(parents=True)
    blob = layout_blob()
    blob[R.BLOB_RELEASE_ID_OFFSET : R.BLOB_RELEASE_ID_OFFSET + len(release_id)] = (
        release_id.encode()
    )
    identity = R.release_identity(release)
    blob[R.BLOB_MANIFEST_SHA256_OFFSET : R.BLOB_SYSTEM_SHA256_OFFSET] = bytes.fromhex(
        identity["release_manifest_sha256"]
    )
    blob[R.BLOB_SYSTEM_SHA256_OFFSET : R.BLOB_HEADER_BYTES] = bytes.fromhex(
        identity["system_partition_sha256"]
    )
    (directory / "blob.bin").write_bytes(bytes(blob))
    write_json(directory / "manifest.json", {"release_id": release_id, "blob_bytes": len(blob)})
    write_json(directory / "licences.json", {"release_id": release_id, "libraries": {}})
    libraries, boot = R.library_list(tree)
    return R.write_description(directory, R.release_identity(release), libraries, boot, tree)


class BlobLayoutTests(unittest.TestCase):
    """What check_blob_layout refuses. The runtime admits the header, the
    library records and the page-digest hash by the same rules once, and the
    selection tests hold it to its half; the entry tables are read through
    only here."""

    def refuses(self, edit, text: str) -> None:
        blob = layout_blob()
        edit(blob)
        with self.assertRaises(R.ArtifactError) as raised:
            R.check_blob_layout(bytes(blob))
        self.assertIn(text, str(raised.exception))

    def test_a_blob_of_the_layout_is_accepted(self) -> None:
        R.check_blob_layout(bytes(layout_blob()))

    def test_i8mm_entry_routes(self):
        for route in ("direct", "short", "relaxed", "row"):
            with self.subTest(route=route):
                blob, manifest = layout_i8mm_blob(route)
                R.check_blob_layout(blob, manifest)

    def test_watched_unrecorded_words_are_refused(self):
        for word in (
            0x4F40F000,
            0x0E80A400,
            0x6E80AC00,
            0x6E40EC00,
            0x4FC0F000,
            0x2E40FC00,
            0x2EC0FC00,
            0x0EA16800,
            0x1E634000,
            0x44807800,
            0x44A01800,
            0x45009800,
            0x80800000,
            0x4E809C00,
        ):
            with self.subTest(word=hex(word)):
                blob, manifest = layout_i8mm_blob()
                struct.pack_into("<I", blob, unit_at(0) + 0x60, word)
                with self.assertRaisesRegex(R.ArtifactError, "watched instruction"):
                    R.check_blob_layout(blob, manifest)

    def test_watched_words_are_refused_in_enter(self):
        blob, manifest = layout_i8mm_blob()
        struct.pack_into("<I", blob, ENTER_AT, 0x4E80AC00)
        with self.assertRaisesRegex(R.ArtifactError, "watched instruction.*ENTER"):
            R.check_blob_layout(blob, manifest)

    def test_rows_only_branch_into_their_own_code(self):
        unit = unit_at(0)
        row = unit + HASHES_AT + 2 * R.BLOB_PAGE_HASH_BYTES
        for word in (
            0x4E80AC00,
            0x4F40F000,
            0xD503201F,
            b_word(row + 4, unit + TABLE_AT),
            b_word(row + 4, unit_at(1)),
        ):
            with self.subTest(word=hex(word)):
                blob, manifest = layout_i8mm_blob("row")
                struct.pack_into("<I", blob, row + 4, word)
                with self.assertRaisesRegex(R.ArtifactError, "row word.*branch"):
                    R.check_blob_layout(blob, manifest)

    def test_an_ordinary_entry_cannot_point_to_a_zero_row_word(self):
        blob, manifest = layout_i8mm_blob("row")
        row = unit_at(0) + HASHES_AT + 2 * R.BLOB_PAGE_HASH_BYTES
        struct.pack_into("<I", blob, row + 4, 0)
        with self.assertRaisesRegex(R.ArtifactError, "points to a zero row word"):
            R.check_blob_layout(blob, manifest)

    def test_an_unreferenced_zero_row_word_is_allowed(self):
        blob, manifest = layout_i8mm_blob("row")
        unit = unit_at(0)
        row = unit + HASHES_AT + 2 * R.BLOB_PAGE_HASH_BYTES
        # Move the ordinary entry one slot forward, leaving a hole in the row.
        blob[unit + TABLE_AT + 1] = 3
        struct.pack_into("<II", blob, row + 4, 0, b_word(row + 8, unit + 36))
        R.check_blob_layout(blob, manifest)

    def test_recorded_native_word_and_entry_must_agree(self):
        blob, manifest = layout_i8mm_blob()
        metadata = manifest["libraries"][0]["i8mm"]
        [pair] = metadata["native"]
        at = unit_at(0) + pair[1]
        struct.pack_into("<I", blob, at, 0xD503201F)
        with self.assertRaisesRegex(R.ArtifactError, "has no native I8MM"):
            R.check_blob_layout(blob, manifest)
        struct.pack_into("<I", blob, at, 0x4E80AC00)
        pair[0] += 4
        with self.assertRaisesRegex(R.ArtifactError, "does not reach"):
            R.check_blob_layout(blob, manifest)
        pair[0] -= 4
        metadata["native"].append([pair[0] + 4, pair[1]])
        with self.assertRaisesRegex(R.ArtifactError, "not one-to-one"):
            R.check_blob_layout(blob, manifest)

    def test_native_words_are_refused_in_an_unlisted_unit(self):
        blob, manifest = layout_i8mm_blob()
        blob[RECORDS_AT : RECORDS_AT + 96] = b"/not-dispatched.so".ljust(96, b"\0")
        manifest["libraries"][0]["path"] = "/not-dispatched.so"
        with self.assertRaisesRegex(R.ArtifactError, "dispatched allow-list"):
            R.check_blob_layout(blob, manifest)

    def test_real_rewriter_and_source_i8mm_checks(self):
        with tempfile.TemporaryDirectory() as scratch:
            root = pathlib.Path(scratch)
            elf = root / "fixture.so"
            original = i8mm_elf()
            elf.write_bytes(original)
            name = sorted(rewrite.I8MM_DISPATCHED)[0]
            layout = rewrite.read_layout(rewrite.LAYOUT_HEADER)
            unit = rewrite.build_unit((0, name, str(elf), False, False, False, True))
            generated, manifest = rewrite.build_blob(
                [unit],
                layout,
                RELEASE_ID,
                False,
                manifest_sha256="00" * 32,
                system_sha256=SYSTEM_SHA,
            )
            source = lambda _: elf
            R.check_blob_layout(generated, manifest, source)
            records = R.BLOB_HEADER.unpack_from(generated)[4]
            table_at = struct.unpack_from("<I", generated, records + R.BLOB_LIBRARY_FIELDS_AT + 16)[
                0
            ]
            for word in (0x4F40F000, 0x44807800):
                modified = bytearray(generated)
                struct.pack_into("<I", modified, table_at - 4, word)
                with self.assertRaisesRegex(R.ArtifactError, "watched instruction"):
                    R.check_blob_layout(modified, manifest, source)
            changed = bytearray(original)
            changed[BODY] ^= 1
            elf.write_bytes(changed)
            with self.assertRaisesRegex(R.ArtifactError, "differs from its copied word"):
                R.check_blob_layout(generated, manifest, source)
            elf.write_bytes(original.replace(b"BLOCK__I8MM", b"BLOCK_OTHER"))
            with self.assertRaisesRegex(R.ArtifactError, "outside a sized _i8mm"):
                R.check_blob_layout(generated, manifest, source)
            elf.write_bytes(original)
            manifest["libraries"][0]["i8mm"]["stepped"].remove(GAP)
            with self.assertRaisesRegex(R.ArtifactError, "do not cover all source sites"):
                R.check_blob_layout(generated, manifest, source)

    def test_the_constants_are_the_generators(self) -> None:
        import rewrite as W

        self.assertEqual(
            (R.BLOB_LIBRARY_RECORD, R.BLOB_GROUP_WORDS, R.BLOB_GROUP_RECORD, R.BLOB_PAGE),
            (W.LIB_RECORD_SIZE, W.GROUP_WORDS, W.GROUP_RECORD, W.PAGE),
        )
        self.assertEqual(R.BLOB_MAGIC, W.ENTRY_MAGIC)
        self.assertEqual(W.HEADER_SIZE, 256)

    def test_the_legacy_format_matches_runtime_admission(self) -> None:
        source = (R.repository_root() / "darwin/cpu/arm64/aot/aot_runtime.cpp").read_text()
        magic = re.search(r"legacy_blob_magic\[8\]\s*=\s*\{([^}]+)\}", source)
        version = re.search(r"legacy_blob_version\s*=\s*(\d+)\s*;", source)
        self.assertIsNotNone(magic)
        self.assertIsNotNone(version)
        letters = re.findall(r"'(.)'", magic[1])
        self.assertEqual("".join(letters).encode("ascii"), R.LEGACY_BLOB_MAGIC)
        self.assertEqual(int(version[1]), R.LEGACY_BLOB_VERSION)

    def test_header_and_records_out_of_place_are_refused(self) -> None:
        def put(at, value):
            return lambda b: struct.pack_into("<I", b, at, value)

        self.refuses(lambda b: b.__delitem__(slice(100, None)), "shorter than its header")
        self.refuses(put(16, 0), "no library")
        self.refuses(put(24, 512), "records do not lie")
        self.refuses(put(24, HASH_AT + 16 * HASH_SLOTS), "records do not lie")
        self.refuses(put(20, 64), "records do not lie")
        self.refuses(put(32, 0), "not a power of two")
        self.refuses(put(32, 12), "not a power of two")
        self.refuses(put(28, HASH_AT + 16 * HASH_SLOTS - 8), "runs past")
        self.refuses(put(28, HASH_AT + 4096), "runs past")

    def test_units_out_of_order_are_refused(self) -> None:
        def unit(library, value):
            return lambda b: struct.pack_into("<I", b, RECORDS_AT + 256 * library + 200, value)

        self.refuses(unit(1, unit_at(0)), "not in order")
        self.refuses(unit(0, ENTER_AT), "not in order")
        self.refuses(unit(1, HASH_AT), "not in order")

    def test_tables_outside_their_unit_are_refused(self) -> None:
        def field(library, at, fmt, value):
            return lambda b: struct.pack_into(fmt, b, RECORDS_AT + 256 * library + at, value)

        self.refuses(field(0, 160, "<Q", 0x3002), "span")
        self.refuses(field(0, 152, "<Q", 0x4000), "span")
        self.refuses(field(0, 172, "<I", 0x7F0), "span")
        self.refuses(field(1, 168, "<I", unit_at(1) - 20), "table is not inside")
        self.refuses(field(0, 168, "<I", unit_at(1) - 20), "table is not inside")
        # The last group's four anchor bytes run past the last unit.
        self.refuses(field(1, 168, "<I", HASH_AT - 20 * 128 + 1), "table is not inside")
        self.refuses(field(0, 180, "<I", 1), "do not cover")
        self.refuses(field(0, 204, "<I", unit_at(1) - 32), "page hashes are not inside")

    def test_a_group_naming_code_outside_its_unit_is_refused(self) -> None:
        def anchor(library, group, relative):
            def edit(b):
                record = unit_at(library) + 0x100 + 20 * group
                struct.pack_into("<i", b, record + 16, relative)

            return edit

        self.refuses(anchor(0, 0, 0x7FFFFF00), "outside the unit")
        self.refuses(anchor(0, 0, -0x7FFF0000), "outside the unit")
        # Into the previous unit, and to the very end of its own.
        self.refuses(anchor(1, 5, -UNIT_BYTES), "outside the unit")
        self.refuses(anchor(1, 5, UNIT_BYTES - 4 - 0x100 - 20 * 5), "outside the unit")
        # An unaligned anchor names no instruction.
        self.refuses(anchor(0, 0, 0x102), "outside the unit")

        # An entry byte of a group past the unit's end.
        def entry(b):
            record = unit_at(1) + 0x100 + 20 * 5
            b[record + 3] = 255
            struct.pack_into("<i", b, record + 16, UNIT_BYTES - 0x100 - 120 - 4 * 100)

        self.refuses(entry, "outside the unit")

    def test_native_code_reads_the_table_the_record_names(self) -> None:
        def word(library, at, value):
            return lambda b: struct.pack_into("<I", b, unit_at(library) + 4 * at, value)

        # The lookup's ADD forms another address than the record's.
        self.refuses(
            word(0, 1, A.add_imm(R.NATIVE_T0, R.NATIVE_T0, (unit_at(0) + 0x104) & 0xFFF)),
            "reads the table at",
        )
        # Its ADRP names another page.
        self.refuses(
            word(
                1, 0, A.adrp_word(R.NATIVE_T0, (unit_at(1) + 0x100 >> 12) - (unit_at(1) >> 12) + 1)
            ),
            "reads the table at",
        )
        # No lookup at all: the ADRP that heads it is gone.
        self.refuses(word(0, 0, 0), "reads no entry table")
        # A table address formed in T0 that heads no lookup: the shift that
        # follows is gone, or the ADD is shifted (its page is then another
        # than the record's, and no other lookup of the unit vouches for it).
        self.refuses(word(0, 2, 0), "not the head of a lookup")
        shifted = A.add_imm(R.NATIVE_T0, R.NATIVE_T0, 1, shift12=True)
        self.refuses(word(1, 1, shifted), "not the head of a lookup")

        def second_lookup(blob):
            # A second lookup of the unit, correct, and then the shifted one.
            unit = unit_at(0)
            table = unit + 0x100
            for at, add in (
                (16, A.add_imm(R.NATIVE_T0, R.NATIVE_T0, table & 0xFFF)),
                (20, shifted),
            ):
                struct.pack_into(
                    "<I",
                    blob,
                    unit + 4 * at,
                    A.adrp_word(R.NATIVE_T0, (table >> 12) - ((unit + 4 * at) >> 12)),
                )
                struct.pack_into("<I", blob, unit + 4 * (at + 1), add)
                struct.pack_into("<I", blob, unit + 4 * (at + 2), R.NATIVE_LSR_T2_T1_6)

        self.refuses(second_lookup, "not the head of a lookup")

    def test_a_refill_restarts_only_words_with_an_entry(self) -> None:
        def entry(library, group, word, value):
            return lambda b: b.__setitem__(unit_at(library) + 0x100 + 20 * group + word, value)

        def stub(library, at, value):
            return lambda b: struct.pack_into("<I", b, unit_at(library) + 4 * at, value)

        # The stub of word 1 restarts through a byte that is zero; so does
        # the stub of word 82 of the second library.
        self.refuses(entry(0, 0, 1, 0), "restarts word 1, which has no entry")
        self.refuses(entry(1, 5, 2, 0), "restarts word 82")
        # A slot that is not a word of the table, or past its span.
        self.refuses(stub(0, 6, A.movz(R.NATIVE_T1, 6)), "outside the table")
        self.refuses(stub(0, 6, A.movz(R.NATIVE_T1, 0x2000)), "outside the table")

        def later_chunk(chunk):
            # The stub of word 82 branches through a routine of a later
            # 64 KiB of the table that supplies the rest of its slot.
            def edit(b):
                unit = unit_at(0)
                struct.pack_into("<I", b, unit + 4 * 15, b_word(unit + 60, unit + 4 * 16))
                struct.pack_into("<I", b, unit + 4 * 16, A.movk(R.NATIVE_T1, chunk, 1))
                struct.pack_into("<I", b, unit + 4 * 17, b_word(unit + 68, unit + 4 * 12))

            return edit

        self.refuses(later_chunk(1), "outside the table")
        blob = layout_blob()
        later_chunk(0)(blob)
        R.check_blob_layout(bytes(blob))

    def test_other_code_that_moves_a_constant_into_t1_is_not_a_refill(self) -> None:
        # The exit routines load T1 with a reason and branch: nothing a
        # restart goes through.
        blob = layout_blob()
        unit = unit_at(0)
        struct.pack_into("<I", blob, unit + 4 * 24, A.movz(R.NATIVE_T1, 6))
        struct.pack_into("<I", blob, unit + 4 * 25, b_word(unit + 100, unit + 4 * 30))
        R.check_blob_layout(bytes(blob))

    def test_the_native_constants_are_the_generators(self) -> None:
        import rewrite as W

        self.assertEqual((R.NATIVE_T0, R.NATIVE_T1, R.NATIVE_T2), (W.T0, W.T1, W.T2))
        self.assertEqual(R.NATIVE_REFILL_TOTALS, W.REFILL_TOTALS)
        self.assertEqual(R.NATIVE_LSR_T2_T1_6, A.lsr_imm(W.T2, W.T1, 6))

    def test_a_group_naming_the_tables_own_bytes_is_refused(self) -> None:
        def anchor(library, group, relative):
            def edit(b):
                record = unit_at(library) + 0x100 + 20 * group
                struct.pack_into("<i", b, record + 16, relative)

            return edit

        # Inside the unit, but the table's own record (group 0's entries are
        # then words 1 and 2 of it).
        self.refuses(anchor(0, 0, 0), "outside the unit's code and rows")

        def into_the_hashes(b):
            # The generator stores the page hashes after the table; a group
            # whose entries are in them is no more code than the table is.
            unit = unit_at(0)
            record = unit + TABLE_AT
            struct.pack_into("<i", b, record + 16, unit + HASHES_AT - record)

        self.refuses(into_the_hashes, "outside the unit's code and rows")

    def test_page_hashes_before_the_entry_table_are_refused(self) -> None:
        # The generator lays the page hashes out after the table, and a
        # group's entries are code or rows, never hashes: hashes before the
        # table (or over its last group) are no row, and code a group names
        # there is bytes of a hash.
        def hashes(at):
            return lambda b: struct.pack_into(
                "<I", b, RECORDS_AT + RECORD_FIELDS_AT + 52, unit_at(0) + at
            )

        self.refuses(hashes(0x40), "do not follow the entry table")
        self.refuses(hashes(HASHES_AT - 32), "do not follow the entry table")
        # Where the generator puts them, and past them, they are accepted.
        for at in (HASHES_AT, HASHES_AT + 0x100):
            blob = layout_blob()
            hashes(at)(blob)
            R.check_blob_layout(bytes(blob))

    def test_a_lookup_head_cut_short_by_the_table_is_refused(self) -> None:
        # An ADRP into T0 in either of the last two words before the table
        # has no room for the ADD and the shift after it.
        def adrp_at(word):
            def edit(blob):
                unit = unit_at(0)
                here = unit + 4 * word
                struct.pack_into(
                    "<I",
                    blob,
                    here,
                    A.adrp_word(R.NATIVE_T0, ((unit + TABLE_AT) >> 12) - (here >> 12)),
                )

            return edit

        for word in (TABLE_AT // 4 - 2, TABLE_AT // 4 - 1):
            self.refuses(adrp_at(word), "not the head of a lookup")

    def test_a_group_naming_a_row_of_branches_is_accepted(self) -> None:
        # The generator puts the rows after the table and the page hashes,
        # and a group whose entries lie far apart names one (its anchor is
        # the row's address less a word, its entries the word's place in it).
        def to_row(blob):
            unit = unit_at(0)
            record = unit + 0x100 + 20 * 5
            row = unit + UNIT_BYTES - 64
            struct.pack_into("<i", blob, record + 16, row - 4 - record)
            blob[record + 2] = 3
            struct.pack_into("<I", blob, row + 8, b_word(row + 8, unit + 80))

        blob = layout_blob()
        to_row(blob)
        R.check_blob_layout(bytes(blob))
        # A group whose entries are in the code and in a row names neither.
        unit = unit_at(0)
        record = unit + 0x100
        blob[record + 1] = 0xF0
        with self.assertRaises(R.ArtifactError):
            R.check_blob_layout(bytes(blob))

    def test_a_hash_the_runtime_cannot_read_is_refused(self) -> None:
        def slot(index, digest, library, page):
            return lambda b: struct.pack_into(
                "<QII", b, HASH_AT + 16 * index, digest, library, page
            )

        self.refuses(slot(4, 0x1234, 2, 1), "library 2")
        self.refuses(slot(8, 0x5678, 0, 2), "page 2")
        # A digest whose probe from its own slot meets an empty slot first.
        self.refuses(slot(12, 0x5, 0, 0), "cannot reach")

        def full(b):
            for index in range(HASH_SLOTS):
                struct.pack_into("<QII", b, HASH_AT + 16 * index, 0x10 + index, 0, 0)

        self.refuses(full, "no empty slot")

    def test_verify_runs_the_check(self) -> None:
        scratch = pathlib.Path(tempfile.mkdtemp(prefix="aot-layout."))
        self.addCleanup(shutil.rmtree, scratch, True)
        tree = make_tree(scratch / "tree")
        release = make_release(scratch / "release")
        artifact = scratch / "artifact"
        make_artifact(artifact, tree, release)
        R.verify(artifact, repo=tree, release=release)
        blob = bytearray((artifact / "blob.bin").read_bytes())
        struct.pack_into("<I", blob, 16, 0)
        (artifact / "blob.bin").write_bytes(bytes(blob))
        libraries, boot = R.library_list(tree)
        R.write_description(artifact, R.release_identity(release), libraries, boot, tree)
        with self.assertRaises(R.ArtifactError) as raised:
            R.verify(artifact, repo=tree, release=release)
        self.assertIn("no library", str(raised.exception))


class ArtifactTests(unittest.TestCase):
    def setUp(self) -> None:
        self.scratch = pathlib.Path(tempfile.mkdtemp(prefix="aot-artifact."))
        self.addCleanup(shutil.rmtree, self.scratch, True)
        self.tree = make_tree(self.scratch / "tree")
        self.release = make_release(self.scratch / "release")
        self.artifact = self.scratch / "artifact"
        self.description = make_artifact(self.artifact, self.tree, self.release)

    def check(self, **keywords) -> dict:
        keywords.setdefault("repo", self.tree)
        return R.verify(self.artifact, **keywords)

    def refuses(self, text: str, **keywords) -> None:
        with self.assertRaises(R.ArtifactError) as raised:
            self.check(**keywords)
        self.assertIn(text, str(raised.exception))

    def rewrite_description(self, edit) -> None:
        path = self.artifact / "artifact.json"
        description = json.loads(path.read_text())
        edit(description)
        write_json(path, description)

    def test_verifies_against_its_release_and_tree(self) -> None:
        self.assertEqual(self.check(release=self.release)["schema"], 1)

    def test_source_record_cannot_escape_the_image(self):
        image = self.scratch / "image"
        image.mkdir()
        (self.scratch / "outside.so").write_bytes(i8mm_elf())
        blobfile = self.artifact / "blob.bin"
        blob = bytearray(blobfile.read_bytes())
        blob[RECORDS_AT : RECORDS_AT + 96] = b"/../outside.so".ljust(96, b"\0")
        blobfile.write_bytes(blob)
        self.rewrite_description(lambda desc: desc["blob"].update(sha256=R.sha256_file(blobfile)))
        with mock.patch.object(R, "_extract_sources", return_value=(image, {})):
            self.refuses(
                "not a canonical regular file of the image",
                release=self.release,
                fsck_erofs=pathlib.Path("fsck.erofs"),
            )

    def test_a_release_that_records_its_partitions_states_them_in_its_layout(self) -> None:
        names = ("init_boot", "recovery", "system", "system_ext", "product", "vendor", "odm")
        record = {name: f"{index}" * 64 for index, name in enumerate(names, 1)}

        def release(name: str, *, schema: int = 9, recorded=None, held=None) -> pathlib.Path:
            root = make_release(self.scratch / name)
            manifest = json.loads((root / "release-manifest.json").read_text())
            manifest["schema_version"] = schema
            manifest["partitions"] = record if recorded is None else recorded
            write_json(root / "release-manifest.json", manifest)
            partitions = [
                {"name": entry, "sha256": digest}
                for entry, digest in (record if held is None else held).items()
            ]
            write_json(
                root / "guest/partition-layout.json", {"system_disk": {"partitions": partitions}}
            )
            return root

        self.assertEqual(
            R.release_identity(release("whole"))["system_partition_sha256"], record["system"]
        )
        cases = {
            "partition vendor differs": {"held": {**record, "vendor": "a" * 64}},
            "layout lacks odm": {"held": {n: d for n, d in record.items() if n != "odm"}},
            "missing: product": {"recorded": {n: d for n, d in record.items() if n != "product"}},
            "cannot carry a partition record": {"schema": 8},
        }
        for number, (refusal, arguments) in enumerate(cases.items()):
            with self.subTest(refusal), self.assertRaisesRegex(R.ArtifactError, refusal):
                R.release_identity(release(f"case{number}", **arguments))

    def test_an_accepted_release_without_an_integer_schema_has_no_identity(self) -> None:
        root = make_release(self.scratch / "typed")
        path = root / "release-manifest.json"
        manifest = json.loads(path.read_text())
        for version in (9.0, "8", None):
            write_json(path, {**manifest, "schema_version": version})
            refusal = "no integer schema version"
            with self.subTest(version=version), self.assertRaisesRegex(R.ArtifactError, refusal):
                R.release_identity(root)
        # A proof image is no accepted release: its identity needs no number.
        del manifest["schema_version"]
        write_json(path, {**manifest, "acceptance": "unsigned-proof"})
        self.assertTrue(R.release_identity(root)["release_manifest_sha256"])

    def test_other_release_is_refused(self) -> None:
        other = make_release(self.scratch / "other", system_sha="cd" * 32)
        self.refuses("system_partition_sha256", release=other)
        other = make_release(self.scratch / "renamed", release_id="r100")
        self.refuses("release_id", release=other)

    def test_changed_manifest_of_the_release_is_refused(self) -> None:
        write_json(
            self.release / "release-manifest.json",
            {"schema_version": 8, "release_id": RELEASE_ID, "directory_name": "x", "more": 1},
        )
        self.refuses("release_manifest_sha256", release=self.release)

    def test_changed_blob_is_refused(self) -> None:
        with open(self.artifact / "blob.bin", "r+b") as handle:
            handle.seek(4000)
            handle.write(b"\1")
        self.refuses("blob.bin differs")

    def test_blob_of_another_layout_mark_is_refused(self) -> None:
        # The format mark names the layout the units and the runtime share: a
        # blob with another one (a build of an earlier layout) is not read,
        # whether its header or the descriptor names it.
        path = self.artifact / "blob.bin"
        data = bytearray(path.read_bytes())
        data[:8] = b"UMLAOT15"
        path.write_bytes(bytes(data))
        digest = R.sha256_file(path)
        self.rewrite_description(lambda d: d["blob"].update(sha256=digest))
        self.refuses("blob.bin header differs from artifact.json")
        self.rewrite_description(lambda d: d["blob"].update(magic="UMLAOT15"))
        # The message names the mark found and the one the tools read, so
        # that an installed artifact of an earlier layout shows what to do.
        self.refuses(f"layout mark UMLAOT15, the tools of this tree read {R.BLOB_MAGIC.decode()}")

    def test_blob_of_another_release_is_refused(self) -> None:
        with open(self.artifact / "blob.bin", "r+b") as handle:
            handle.seek(R.BLOB_RELEASE_ID_OFFSET)
            handle.write(b"other")
        # The digest no longer matches either, so rebuild the description.
        libraries, boot = R.library_list(self.tree)
        R.write_description(
            self.artifact, R.release_identity(self.release), libraries, boot, self.tree
        )
        self.refuses("another release")

    def test_blob_of_another_system_is_refused(self) -> None:
        # The header's digests are the release's: a blob built from another
        # system partition, or another manifest, does not verify even under
        # the same release ID.
        for offset, key in (
            (R.BLOB_MANIFEST_SHA256_OFFSET, "release_manifest_sha256"),
            (R.BLOB_SYSTEM_SHA256_OFFSET, "system_partition_sha256"),
        ):
            with self.subTest(key=key):
                blob = (self.artifact / "blob.bin").read_bytes()
                changed = bytearray(blob)
                changed[offset] ^= 1
                (self.artifact / "blob.bin").write_bytes(bytes(changed))
                libraries, boot = R.library_list(self.tree)
                R.write_description(
                    self.artifact, R.release_identity(self.release), libraries, boot, self.tree
                )
                self.refuses(key)
                (self.artifact / "blob.bin").write_bytes(blob)
                R.write_description(
                    self.artifact, R.release_identity(self.release), libraries, boot, self.tree
                )
                self.check(release=self.release)

    def test_changed_notices_or_manifest_are_refused(self) -> None:
        write_json(
            self.artifact / "licences.json", {"release_id": RELEASE_ID, "libraries": {"a": 1}}
        )
        self.refuses("licences.json differs")

    def test_changed_generator_input_is_refused(self) -> None:
        with open(self.tree / "tools/aot/asm.py", "a") as handle:
            handle.write("changed\n")
        self.refuses("tools/aot/asm.py")
        # A check that reads the artifact alone does not look.
        self.check(generator=False)

    def test_changed_blob_version_is_refused(self) -> None:
        (self.tree / "tools/aot/rewrite.py").write_text("BLOB_VERSION = 5\n")
        self.refuses("tools/aot/rewrite.py")
        self.rewrite_description(
            lambda d: d["generator"].update(
                {"tools/aot/rewrite.py": R.sha256_file(self.tree / "tools/aot/rewrite.py")}
            )
        )
        self.refuses("BLOB_VERSION")

    def test_accepted_v3_can_keep_its_legacy_rewriter(self) -> None:
        rewriter = self.tree / "tools/aot/rewrite.py"
        rewriter.write_text("BLOB_VERSION = 3\n")
        blob = self.artifact / "blob.bin"
        data = bytearray(blob.read_bytes())
        struct.pack_into("<8sI", data, 0, b"UMLAOT19", 3)
        blob.write_bytes(data)
        libraries, boot = R.library_list(self.tree)
        description = R.write_description(
            self.artifact, R.release_identity(self.release), libraries, boot, self.tree
        )
        descriptor = self.scratch / "accepted-aot.env"
        text = R.render_accepted(description, R.sha256_file(self.artifact / "artifact.json"))
        descriptor.write_text(text)

        rewriter.write_text("BLOB_VERSION = 4\n")
        self.refuses("tools/aot/rewrite.py")
        self.check(accepted=descriptor)
        self.assertEqual(R.generator_changes(description, self.tree), ["tools/aot/rewrite.py"])
        descriptor.write_text(text.replace(description["blob"]["sha256"], "11" * 32))
        self.refuses("ACCEPTED_AOT_BLOB_SHA256", accepted=descriptor)
        descriptor.write_text(text)
        (self.tree / "tools/aot/asm.py").write_text("changed\n")
        self.refuses("tools/aot/asm.py", accepted=descriptor)

    def test_accepted_v4_can_keep_its_previous_rewriter(self) -> None:
        artifact = self.artifact / "artifact.json"
        descriptor = self.scratch / "accepted-aot.env"
        descriptor.write_text(R.render_accepted(R.load_json(artifact), R.sha256_file(artifact)))
        rewriter = self.tree / "tools/aot/rewrite.py"
        rewriter.write_text("BLOB_VERSION = 5\n")
        self.refuses("tools/aot/rewrite.py")
        self.check(accepted=descriptor)

    def test_changed_library_list_is_refused(self) -> None:
        with open(self.tree / "tools/aot/libraries.txt", "a") as handle:
            handle.write("library /system/lib64/libm.so\n")
        self.refuses("tools/aot/libraries.txt")

    def test_extra_missing_and_linked_files_are_refused(self) -> None:
        (self.artifact / "extra.txt").write_text("x")
        self.refuses("extra")
        (self.artifact / "extra.txt").unlink()
        (self.artifact / "licences.json").rename(self.scratch / "moved")
        self.refuses("missing")
        os.symlink(self.scratch / "moved", self.artifact / "licences.json")
        self.refuses("not a regular file")

    def test_malformed_description_is_refused(self) -> None:
        self.rewrite_description(lambda d: d.update(extra=1))
        self.refuses("keys differ")
        self.rewrite_description(lambda d: (d.pop("extra"), d.update(schema=2)))
        self.refuses("schema")
        self.rewrite_description(lambda d: (d.update(schema=1), d["blob"].update(sha256="zz")))
        self.refuses("blob is malformed")

    def test_repeated_json_key_is_refused(self) -> None:
        text = (self.artifact / "artifact.json").read_text()
        (self.artifact / "artifact.json").write_text(
            text.replace('"schema": 1\n', '"schema": 1,\n  "schema": 1\n')
        )
        self.refuses("repeated JSON key")

    def test_descriptor_round_trip_and_mismatch(self) -> None:
        digest = R.sha256_file(self.artifact / "artifact.json")
        text = R.render_accepted(self.description, digest)
        descriptor = self.scratch / "accepted-aot.env"
        descriptor.write_text(text)
        self.check(accepted=descriptor)
        self.assertEqual(R.read_accepted(descriptor)["LINEAGE24_ACCEPTED_AOT_BLOB_VERSION"], "4")
        descriptor.write_text(text.replace(self.description["blob"]["sha256"], "11" * 32))
        self.refuses("ACCEPTED_AOT_BLOB_SHA256", accepted=descriptor)
        descriptor.write_text(text + "LINEAGE24_ACCEPTED_AOT_EXTRA=1\n")
        self.refuses("keys differ", accepted=descriptor)

    def test_archives_switch_is_a_descriptor_field_the_artifact_check_ignores(self) -> None:
        digest = R.sha256_file(self.artifact / "artifact.json")
        descriptor = self.scratch / "accepted-aot.env"
        for state in R.ARCHIVE_STATES:
            descriptor.write_text(R.render_accepted(self.description, digest, state))
            self.assertEqual(R.read_accepted(descriptor)[R.ARCHIVES_KEY], state)
            self.check(accepted=descriptor)
        with self.assertRaises(R.ArtifactError):
            R.render_accepted(self.description, digest, "maybe")
        descriptor.write_text(
            R.render_accepted(self.description, digest).replace("ARCHIVES='no'", "ARCHIVES='soon'")
        )
        with self.assertRaises(R.ArtifactError):
            R.read_accepted(descriptor)

    def test_generator_changes_names_the_files_in_tree_order(self) -> None:
        self.assertEqual(R.generator_changes(self.description, self.tree), [])
        (self.tree / "tools/aot/rewrite.py").write_text("BLOB_VERSION = 2\n#")
        (self.tree / "tools/aot/asm.py").write_text("changed")
        (self.tree / "tools/aot/licences.py").unlink()
        self.assertEqual(
            R.generator_changes(self.description, self.tree),
            ["tools/aot/asm.py", "tools/aot/licences.py", "tools/aot/rewrite.py"],
        )

    def test_install_checks_then_copies_once(self) -> None:
        destination = self.scratch / "aot"
        installed = R.install(self.artifact, self.release, destination, repo=self.tree)
        self.assertEqual(installed.name, f"lineage24-mainline6.18-4k-{RELEASE_ID}")
        self.assertEqual(
            sorted(path.name for path in installed.iterdir()), sorted(R.ARTIFACT_FILES)
        )
        with self.assertRaises(R.ArtifactError):
            R.install(self.artifact, self.release, destination, repo=self.tree)
        other = make_release(self.scratch / "other", system_sha="cd" * 32)
        with self.assertRaises(R.ArtifactError):
            R.install(self.artifact, other, self.scratch / "elsewhere", repo=self.tree)
        self.assertFalse((self.scratch / "elsewhere").exists())

    def test_trees_for_names_the_images_beyond_system(self) -> None:
        self.assertEqual(
            R.trees_for(
                [
                    "/system/lib64/libz.so",
                    "/apex/com.android.art/lib64/libart.so",
                    "/vendor/lib64/a.so",
                    "/apex/com.android.art/bin/dex2oat64",
                    "/odm/lib64/b.so",
                    "/vendor/lib64/c.so",
                ]
            ),
            [("apex", "com.android.art"), ("partition", "vendor"), ("partition", "odm")],
        )

    def test_command_line_reports_failure(self) -> None:
        errors = io.StringIO()
        with contextlib.redirect_stderr(errors):
            status = R.main(
                [
                    "verify",
                    "--artifact",
                    str(self.artifact),
                    "--no-generator",
                    "--release",
                    str(make_release(self.scratch / "wrong", system_sha="cd" * 32)),
                ]
            )
        self.assertEqual(status, 1)
        self.assertIn("system_partition_sha256", errors.getvalue())
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            status = R.main(
                [
                    "verify",
                    "--artifact",
                    str(self.artifact),
                    "--no-generator",
                    "--release",
                    str(self.release),
                ]
            )
        self.assertEqual(
            (status, output.getvalue().strip()), (0, f"AOT artifact of {RELEASE_ID} verified")
        )

    def test_library_list_of_the_repository_parses(self) -> None:
        libraries, boot = R.library_list(R.repository_root())
        self.assertGreater(len(libraries), 40)
        self.assertEqual(len(libraries), len(set(libraries)))
        self.assertEqual(boot, ["/system/framework/arm64/boot*.oat"])
        self.assertEqual(R.blob_version(R.repository_root()), 5)


class QualificationTests(unittest.TestCase):
    def test_describe_requires_the_release_generated_blob(self):
        with tempfile.TemporaryDirectory() as scratch:
            work = pathlib.Path(scratch)
            release = make_release(work / "release")
            fsck = work / "fsck.erofs"
            artifact = work / "artifact"
            image = work / "image"
            name = sorted(rewrite.I8MM_DISPATCHED)[0]
            elf = image / name.lstrip("/")
            elf.parent.mkdir(parents=True)
            elf.write_bytes(i8mm_elf())
            notice = image / "system/etc/NOTICE.xml.gz"
            notice.parent.mkdir(parents=True)
            with gzip.open(notice, "wt") as stream:
                stream.write(f'<file-name contentId="1" lib="test">{name}</file-name>')

            with (
                mock.patch.object(R, "_extract_sources", return_value=(image, {})),
                mock.patch.object(R, "library_list", return_value=([name], [])),
            ):
                R.build(release, fsck, artifact, jobs=1)
                for flags in ({}, {"release": release}):
                    with self.assertRaisesRegex(
                        R.ArtifactError, "requires --release and --fsck-erofs"
                    ):
                        R.describe(artifact, **flags)
                descriptor = work / "accepted.env"
                descriptor.write_text(
                    R.describe(artifact, release=release, fsck_erofs=fsck, jobs=1)
                )
                R.verify(artifact, accepted=descriptor)

                blobfile = artifact / "blob.bin"
                original = blobfile.read_bytes()
                identity = R.release_identity(release)
                records = R.BLOB_HEADER.unpack_from(original)[4]
                base, _, table, _, _, _, _, _, _, _, hashes = R.BLOB_LIBRARY_FIELDS.unpack_from(
                    original, records + R.BLOB_LIBRARY_FIELDS_AT
                )
                group, native = divmod((BODY - base) // 4, R.BLOB_GROUP_WORDS)
                stub_group, ordinary = divmod((STUB - base) // 4, R.BLOB_GROUP_WORDS)
                self.assertEqual(group, stub_group)
                record = table + group * R.BLOB_GROUP_RECORD
                self.assertNotEqual(original[record + ordinary], 0)
                self.assertNotEqual(original[record + ordinary], original[record + native])

                for at, change in (
                    (record + ordinary, original[record + native]),
                    (hashes, original[hashes] ^ 1),
                ):
                    with self.subTest(offset=at):
                        modified = bytearray(original)
                        modified[at] = change
                        blobfile.write_bytes(modified)
                        R.write_description(artifact, identity, [name], [], R.repository_root())
                        # Even the source-word check cannot see either change.
                        R.verify(artifact, release=release, fsck_erofs=fsck)
                        with self.assertRaisesRegex(R.ArtifactError, "regenerated"):
                            R.describe(artifact, release=release, fsck_erofs=fsck, jobs=1)


if __name__ == "__main__":
    unittest.main()
