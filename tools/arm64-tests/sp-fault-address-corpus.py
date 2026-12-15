#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Add tagged SP fault-address cases to a dump of the accepted A64 pack.

usage: sp-fault-address-corpus.py DUMP OUTPUT

CheckSPAlignment faults at the raw SP, before adding any offset or applying
TBI. The exact fault address here follows Linux's SP exception entry, which
passes regs->sp to the handler. General-base controls take translation faults
for plain accesses or cross-granule alignment faults for single-copy accesses.
Repack OUTPUT with build-unit-corpus.py and import the resulting pack.
"""

import argparse
import hashlib
import json
import pathlib
import zlib


PRODUCER = "arm64-sp-fault-address"
SITE = "tools/arm64-tests/sp-fault-address-corpus.py"
DATA = 0x5100_0000
PAGE = 4096
TAG = 0xAB00_0000_0000_0000
SVC = 0xD400_0001

# The words name SP. Each control changes Rn to X2, which none of the words
# uses for any other operand. An ordered unscaled offset of 8 aligns the
# access through the misaligned SP, so checking the final address would miss
# the SP fault. The last field names the optional native instruction feature.
FORMS = (
    ("LDR", (0xF940_03E0,), "read", None, ()),
    ("STR", (0xF900_03E3,), "write", None, ()),
    ("LDP", (0xA940_07E0,), "read", None, ()),
    ("STP", (0xA900_07E0,), "write", None, ()),
    ("LD1", (0x4C40_73E0,), "read", None, ()),
    ("ST1", (0x4C00_73E0,), "write", None, ()),
    ("LDXR", (0xC85F_7FE0,), "read", 0, ()),
    ("STLXR", (0xC804_FFE0,), "write", 0, ()),
    ("LDXP", (0xC87F_07E0,), "read", 0, ()),
    ("STLXP", (0xC824_87E0,), "write", 0, ()),
    ("LDXR/STLXR", (0xC85F_7FE0, 0xC804_FFE0), "read", 0, ()),
    ("LDXP/STLXP", (0xC87F_07E0, 0xC824_87E0), "read", 0, ()),
    ("LDAR", (0xC8DF_FFE0,), "read", 0, ()),
    ("STLR", (0xC89F_FFE3,), "write", 0, ()),
    ("LDAPR", (0xF8BF_C3E0,), "read", 0, ("lrcpc",)),
    ("LDAPUR", (0xD940_83E0,), "read", 8, ("lrcpc2",)),
    ("STLUR", (0xD900_83E3,), "write", 8, ("lrcpc2",)),
    ("LDADD", (0xF823_03E5,), "write", 0, ("lse",)),
    ("CAS", (0xC8A0_7FE3,), "write", 0, ("lse",)),
    ("CASP", (0x4820_7FE4,), "write", 0, ("lse",)),
    ("SWP", (0xF823_83E5,), "write", 0, ("lse",)),
)


def record(digest: str) -> dict:
    programs, cases = [], []
    for name, words, access, offset, native in FORMS:
        for use_sp in (True, False):
            program = len(programs)
            code = words if use_sp else tuple(
                (word & ~(31 << 5)) | (2 << 5) for word in words)
            programs.append({"entry": 0, "words": [
                [i * 4, f"{word:08x}"] for i, word in enumerate((*code, SVC))
            ]})
            # Use a mapped SP. The X2 controls either address the next,
            # unmapped page or cross a 16-byte block inside the mapped page.
            if use_sp:
                register, base, fault = "sp", DATA + 0x808, DATA + 0x808
            else:
                fault = DATA + PAGE if offset is None else DATA + 0x80C
                register, base = "x2", fault - (offset or 0)
            for tbi in (True, False):
                initial = {register: hex(TAG | base)}
                if tbi:
                    initial["tbi_enabled"] = "0x1"
                expected_address = (TAG if use_sp or not tbi else 0) | fault
                cases.append({
                    "name": f"{name} {register.upper()} TBI {'on' if tbi else 'off'}",
                    "program": program, "event": "memory-fault",
                    "ordinals": [0, 0], "minimization": "full",
                    "invalid_encoding": False, "native": list(native),
                    "initial": initial, "expected": {}, "retired": 0,
                    "fault": {"access": access,
                              "address": hex(expected_address)},
                    "memory": [{"address": hex(DATA), "size": PAGE, "flags": 19,
                                "blob": digest, "expected": [],
                                "tags": [], "expected_tags": []}],
                })
    return {"record": f"{PRODUCER}/4k", "producer": PRODUCER, "site": SITE,
            "profiles": ["4k"], "options": [], "programs": programs, "cases": cases}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("dump", type=pathlib.Path)
    parser.add_argument("output", type=pathlib.Path)
    args = parser.parse_args()
    page = bytes((i * 0x9D + 0x3B) & 0xFF for i in range(PAGE))
    digest = hashlib.sha256(page).hexdigest()
    authored = record(digest)
    with args.dump.open(encoding="utf-8") as source, \
            args.output.open("w", encoding="utf-8") as output:
        header = json.loads(next(source))
        header["meta"]["sp_fault_address"] = {
            "script": SITE,
            "sha256": hashlib.sha256(pathlib.Path(__file__).read_bytes()).hexdigest(),
            "cases": len(authored["cases"]),
        }
        output.write(json.dumps(header, sort_keys=True) + "\n")
        has_blob = False
        for line in source:
            if line.startswith('{"blob"') and json.loads(line)["blob"] == digest:
                has_blob = True
            if line.startswith('{"cases"') and f'"producer": "{PRODUCER}"' in line:
                continue
            output.write(line)
        if not has_blob:
            output.write(json.dumps(
                {"blob": digest, "zlib": zlib.compress(page, 9).hex()},
                sort_keys=True) + "\n")
        output.write(json.dumps(authored, sort_keys=True) + "\n")


if __name__ == "__main__":
    main()
