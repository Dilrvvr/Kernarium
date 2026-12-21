#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Inputs for the tests of an illegal instruction in ahead-of-time code.

`sites` lists the I8MM words an AOT manifest says the blob carries as the
host's own, one per line: the library, the guest offset, and the offset of the
word in its unit (the layout of tools/aot's i8mm_sites.txt).

`stand-in` makes a copy of a blob in which the word at each of those sites is
the all-zero word, an illegal instruction on every host, so that a host with
the extension takes the fault a host without it takes. The copy is a test
input only: no runtime of the product reads it.
"""

from __future__ import annotations

import argparse
import json
import struct
import sys
from pathlib import Path

# A standalone tool must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True

HEADER_RECORDS = 20
RECORD_SIZE = 256
RECORD_UNIT_OFFSET = 200
# tools/aot/rewrite.py: I8MM_FORMS, as (mask, value).
I8MM_FORMS = (
    (0xBFC0F400, 0x0F00F000),
    (0xBFC0F400, 0x0F80F000),
    (0xBFE0FC00, 0x0E809C00),
    (0xFFE0FC00, 0x4E80A400),
    (0xFFE0FC00, 0x6E80A400),
    (0xFFE0FC00, 0x4E80AC00),
)


def is_i8mm(word: int) -> bool:
    return any(word & mask == value for mask, value in I8MM_FORMS)


def sites_of_manifest(path: Path) -> list[tuple[int, int, int]]:
    manifest = json.loads(path.read_text())
    sites = []
    for index, library in enumerate(manifest["libraries"]):
        for source, code in library["i8mm"]["native"]:
            sites.append((index, source, code))
    return sites


def sites_of_table(path: Path) -> list[tuple[int, int, int]]:
    sites = []
    for line in path.read_text().splitlines():
        if line.strip():
            index, source, code = line.split()
            sites.append((int(index), int(source, 16), int(code, 16)))
    return sites


def unit_offset(blob: bytes | bytearray, index: int) -> int:
    records = struct.unpack_from("<I", blob, HEADER_RECORDS)[0]
    return struct.unpack_from("<I", blob, records + RECORD_SIZE * index + RECORD_UNIT_OFFSET)[0]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    sites = commands.add_parser("sites")
    sites.add_argument("--manifest", type=Path, required=True)
    sites.add_argument("--out", type=Path, required=True)
    stand_in = commands.add_parser("stand-in")
    stand_in.add_argument("--blob", type=Path, required=True)
    stand_in.add_argument("--sites", type=Path, required=True)
    stand_in.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    if args.command == "sites":
        lines = [
            f"{index} {source:x} {code:x}\n"
            for index, source, code in sites_of_manifest(args.manifest)
        ]
        args.out.write_text("".join(lines))
        return 0
    blob = bytearray(args.blob.read_bytes())
    listed = sites_of_table(args.sites)
    if not listed:
        print("no I8MM site to replace", file=sys.stderr)
        return 1
    for index, _, code in listed:
        at = unit_offset(blob, index) + code
        (word,) = struct.unpack_from("<I", blob, at)
        if not is_i8mm(word):
            print(f"site at {at:#x} holds {word:#010x}, not an I8MM form", file=sys.stderr)
            return 1
        struct.pack_into("<I", blob, at, 0)
    args.out.write_bytes(blob)
    return 0


if __name__ == "__main__":
    sys.exit(main())
