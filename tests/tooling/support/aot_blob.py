# SPDX-License-Identifier: GPL-2.0-or-later
"""A small blob of the layout tools/aot/rewrite.py gives one.

The tooling tests that stand a synthetic AOT artifact in for a real one share
it: verify reads the blob's layout (its header, its library records, each
unit's entry table, page hashes and native lookups), so a blob that is only a
header and filler is refused. This one has two libraries of two text pages,
and is accepted as it is.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import pathlib
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools" / "aot"))

import asm as A  # noqa: E402
import release_artifact as R  # noqa: E402

ENTER_AT, UNIT_BYTES, HASH_SLOTS = 1024, 16384, 16
RECORDS_AT = 256
RECORD_FIELDS_AT = 152
HASH_AT = ENTER_AT + 3 * UNIT_BYTES
# A unit's entry table is at 0x100 and has 128 groups of 20 bytes; the page
# hashes follow it.
TABLE_AT = 0x100
HASHES_AT = TABLE_AT + 128 * R.BLOB_GROUP_RECORD


def unit_at(library: int) -> int:
    return ENTER_AT + UNIT_BYTES * (library + 1)


def b_word(here: int, target: int) -> int:
    return 0x14000000 | ((target - here) // 4) & 0x3FFFFFF


def native_code(blob: bytearray, library: int) -> None:
    """The native code of a unit the checks read: the head of a lookup
    through the entry table (ADRP, ADD and the shift that begins it), and
    refill stubs for the words the table gives an entry (MOVZ of the word's
    byte offset into T1, and a branch to a refill routine, which sets T2).
    Words 8, 9 and 20 are the entries the table names, and stay zero."""
    unit = unit_at(library)
    table = unit + TABLE_AT
    words = {
        0: A.adrp_word(R.NATIVE_T0, (table >> 12) - (unit >> 12)),
        1: A.add_imm(R.NATIVE_T0, R.NATIVE_T0, table & 0xFFF),
        2: R.NATIVE_LSR_T2_T1_6,
        # The refill routine, and the stubs of slots 0, 4 and 328 (words 0,
        # 1 and 82: the words the table gives an entry).
        12: A.movz(R.NATIVE_T2, 8 << 8),
        13: b_word(unit + 52, unit + 52),
    }
    for at, slot in ((4, 0), (6, 4), (14, 328)):
        words[at] = A.movz(R.NATIVE_T1, slot)
        words[at + 1] = b_word(unit + 4 * (at + 1), unit + 4 * 12)
    for at, word in words.items():
        struct.pack_into("<I", blob, unit + 4 * at, word)


def layout_blob(filler: int = 0) -> bytearray:
    """A blob of two libraries of two text pages each, laid out the way
    tools/aot/rewrite.py lays one out: the header, the library records,
    ENTER, a unit for each library (its code, its entry table, its stored
    page hashes) and the page-digest hash. A group of each table names two
    words of native code at the start of its unit. A nonzero `filler`
    supplies the immediate in a synthetic ENTER word to vary the digest."""
    blob = bytearray(HASH_AT + 16 * HASH_SLOTS)
    struct.pack_into(
        "<8sIIIIIIII",
        blob,
        0,
        R.BLOB_MAGIC,
        4,
        256,
        2,
        RECORDS_AT,
        ENTER_AT,
        HASH_AT,
        HASH_SLOTS,
        0,
    )
    for library in range(2):
        unit = unit_at(library)
        table = unit + TABLE_AT
        struct.pack_into(
            "<QQIIIIQIIII",
            blob,
            RECORDS_AT + 256 * library + RECORD_FIELDS_AT,
            0x1000,
            0x3000,
            table,
            0x800,
            0,
            2,
            0x3000,
            0,
            0,
            unit,
            unit + HASHES_AT,
        )
        name = b"/lib%d.so" % library
        blob[RECORDS_AT + 256 * library : RECORDS_AT + 256 * library + len(name)] = name
        # Group 0: words 0 and 1 at the unit's words 8 and 9 (the anchor is
        # one word below the lowest), group 5: word 2 at word 20.
        for group, words in ((0, {0: 8, 1: 9}), (5, {2: 20})):
            record = table + R.BLOB_GROUP_RECORD * group
            anchor = unit + 4 * (min(words.values()) - 1)
            struct.pack_into("<i", blob, record + 16, anchor - record)
            for word, at in words.items():
                blob[record + word] = at - (min(words.values()) - 1)
        native_code(blob, library)
    # Each digest is at the slot its low bits name.
    for digest, library, page in ((0x1234, 1, 1), (0x5678, 0, 0)):
        struct.pack_into(
            "<QII", blob, HASH_AT + 16 * (digest & (HASH_SLOTS - 1)), digest, library, page
        )
    if filler:
        struct.pack_into("<I", blob, ENTER_AT, A.movz(0, filler))
    return blob


def layout_i8mm_blob(route="direct"):
    """An I8MM entry reached directly, after a charge, or through a row."""
    import rewrite

    blob = layout_blob()
    name = sorted(rewrite.I8MM_DISPATCHED)[0]
    blob[RECORDS_AT : RECORDS_AT + 96] = name.encode().ljust(96, b"\0")
    unit = unit_at(0)
    entry = unit + 32
    if route == "row":
        row = unit + HASHES_AT + 2 * R.BLOB_PAGE_HASH_BYTES
        table = unit + TABLE_AT
        struct.pack_into("<i", blob, table + 16, row - 4 - table)
        struct.pack_into("<II", blob, row, b_word(row, entry), b_word(row + 4, entry + 4))
    elif route in ("short", "relaxed"):
        charge = (A.add_imm(24, 24, 1, sub=True),)
        if route == "short":
            charge += (0xB7F80098,)
        else:
            charge += (0xB6F80058, b_word(entry + 8, entry + 16))
        struct.pack_into(f"<{len(charge)}I", blob, entry, *charge)
        entry += 4 * len(charge)
    struct.pack_into("<I", blob, entry, 0x4E80AC00)
    return blob, {
        "libraries": [{"path": name, "i8mm": {"native": [[0x1000, entry - unit]], "stepped": []}}]
    }
