#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Add authored option-B MOPS operand, permission and re-entry cases to a dump."""

import argparse
import hashlib
import json
from pathlib import Path
import zlib


CODE = 0x4F000000
SOURCE = 0x51000000
DEST = 0x52000000
PAGE = 4096
C = 0x20000000
SVC = 0xD4000001
NAME = "arm64-mops-resume"
SITE = "tools/arm64-tests/mops-resume-corpus.py"
PATTERN = bytes((index * 29 + index // 13) & 255 for index in range(PAGE))
DIGEST = hashlib.sha256(PATTERN).hexdigest()


def word(family, d, n, s, stage):
    return (family | (s << 16) | (n << 5) | d |
            (stage << (14 if family == 0x19C00400 else 22)))


def state(registers):
    return {f"x{register}": f"{value:#018x}" for register, value in registers.items()}


def region(address, flags=19, writes=()):
    return {"address": f"{address:#018x}", "size": PAGE, "flags": flags,
            "blob": DIGEST, "expected": list(writes), "tags": [], "expected_tags": []}


def build():
    programs, cases = [], []

    def add(name, words, initial, after, memory, *, nzcv=C, fault=None,
            retired=None, initial_flags=None, illegal=False):
        index = len(programs)
        programs.append({"entry": 0, "words": [[4*i, f"{w:08x}"] for i, w in enumerate(words)]})
        retired = len(words) if retired is None else retired
        expected = state(after) | {"pc": f"{CODE + retired * 4:#018x}",
                                   "nzcv": f"{nzcv:#018x}"}
        beginning = state(initial)
        if initial_flags is not None:
            beginning["nzcv"] = f"{initial_flags:#018x}"
        case = {"name": name, "program": index, "event": "memory-fault" if fault
                else "illegal-instruction" if illegal else "system-call",
                "ordinals": [0, 0], "invalid_encoding": False,
                "minimization": "full", "native": [], "initial": beginning,
                "expected": expected, "retired": retired, "memory": memory}
        if fault:
            case["fault"] = {"address": f"{fault[0]:#018x}", "access": fault[1]}
        cases.append(case)

    groups = (0, 19, 30, 18, 24, 27)
    for index, d in enumerate(groups):
        n, s = groups[(index + 1) % 6], groups[(index + 2) % 6]
        for family in (0x1D000400, 0x19C00400):
            is_set = family == 0x19C00400
            source = 0xA5 if is_set else SOURCE + PAGE - 8
            dest = DEST + PAGE - 8
            initial = {d: dest, n: 8, s: source}
            # The transfer overwrites all the bytes touched by the warm store.
            warm_read = [] if is_set else [0xF940001F | (s << 5)]
            warm_write = [0xF900001F | (d << 5)]
            triple = [word(family, d, n, s, stage) for stage in range(3)]
            add(f"{'SET' if is_set else 'CPY'} placement d=x{d} n=x{n} s=x{s}",
                warm_read + warm_write + triple + [
                    0xD53B420A,  # MRS x10, NZCV
                    0xAA0003EB | (d << 16),  # MOV x11, Xd
                    0xAA0003EC | (n << 16),  # MOV x12, Xn
                    0xAA0003ED | (s << 16), SVC],  # MOV x13, Xs
                initial,
                {d: dest + 8, n: 0, s: source if is_set else source + 8,
                 10: C, 11: dest + 8, 12: 0, 13: source if is_set else source + 8},
                [region(SOURCE), region(DEST, writes=[
                    [PAGE - 8, (b"\xa5" * 8 if is_set else PATTERN[-8:]).hex()]])])

    for d, n, s in ((18, 30, 19), (26, 27, 28)):
        triple = [word(0x1D000400, d, n, s, stage) for stage in range(3)]
        add(f"CPY mixed storage d=x{d} n=x{n} s=x{s}", triple + [SVC],
            {d: DEST, n: 8, s: SOURCE}, {d: DEST + 8, n: 0, s: SOURCE + 8},
            [region(SOURCE), region(DEST)])

    source_offset, dest_offset, count = 32, 37, 74
    source, dest = SOURCE + source_offset, SOURCE + dest_offset
    triple = [word(0x1D000400, 0, 2, 1, stage) for stage in range(3)]
    add("CPY warm backward overlap",
        [0x3940003F, 0x3900007F] + triple + [SVC],  # LDRB [x1], STRB [x3]
        {0: dest, 1: source, 2: count, 3: dest + count - 1},
        {0: dest, 1: source, 2: 0},
        [region(SOURCE, writes=[
            [dest_offset, PATTERN[source_offset:source_offset + count].hex()]])],
        nzcv=0x80000000 | C)

    triple = [word(0x19000400, 0, 2, 1, stage) for stage in range(3)]
    add("CPYF local edge to M re-enters E with reloaded count",
        triple + [0xB4000089, 0xAA1F03E9, 0xD2800202, 0xB5FFFF62, SVC],
        {0: DEST, 1: SOURCE + 32, 2: 16, 9: 1},
        {0: DEST + 32, 1: SOURCE + 64, 2: 0, 9: 0},
        [region(SOURCE), region(DEST, writes=[[0, PATTERN[32:64].hex()]])],
        retired=11)
    # A looping program's retired count does not determine its exit PC.
    cases[-1]["expected"]["pc"] = f"{CODE + 32:#018x}"
    for source_hit, dest_hit in ((True, False), (False, True), (False, False)):
        prefix = ([0xF940003F] if source_hit else []) + ([0xF900001F] if dest_hit else [])
        source = SOURCE if source_hit else SOURCE + PAGE
        dest = DEST if dest_hit else DEST + PAGE
        add(f"CPYF fault with source {'warm' if source_hit else 'absent'} and "
            f"destination {'warm' if dest_hit else 'absent'}",
            prefix + triple, {0: dest, 1: source, 2: 8}, {},
            [region(SOURCE), region(DEST, writes=[[0, "00"*8]] if dest_hit else [])],
            fault=(dest, "write") if source_hit else (source, "read"),
            retired=len(prefix) + 2)

    tag = 0xAB00000000000000
    for enabled in (False, True):
        add(f"CPYF tagged pointers with TBI {'on' if enabled else 'off'}",
            triple + [SVC], {0: tag | DEST, 1: tag | SOURCE, 2: 8},
            {0: tag | (DEST + 8), 1: tag | (SOURCE + 8), 2: 0} if enabled else {},
            [region(SOURCE), region(DEST)],
            fault=None if enabled else (tag | SOURCE, "read"),
            retired=None if enabled else 2)
        cases[-1]["initial"]["tbi_enabled"] = f"{int(enabled):#018x}"
    add("CPYF equal bytes on a read-only destination still fault",
        [0xF940003F] + triple, {0: DEST, 1: SOURCE, 2: 8}, {},
        [region(SOURCE), region(DEST, flags=17)], fault=(DEST, "write"), retired=3)

    add("CPYF zero ignores unmapped operands", triple + [SVC],
        {0: DEST + PAGE, 1: SOURCE + PAGE, 2: 0}, {}, [], initial_flags=0)
    add("CPYFE zero preserves the incoming flags", [triple[2], SVC],
        {0: DEST + PAGE, 1: SOURCE + PAGE, 2: 0}, {}, [],
        nzcv=0, initial_flags=0)
    add("CPYFE nonzero with C clear is illegal", [triple[2]],
        {0: DEST, 1: SOURCE, 2: 8}, {}, [],
        nzcv=0, initial_flags=0, illegal=True, retired=0)
    return {"record": NAME + "/4k", "producer": NAME, "site": SITE,
            "profiles": ["4k"], "options": [], "programs": programs, "cases": cases}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dump", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    record = build()
    with args.dump.open() as source, args.output.open("w") as sink:
        header = json.loads(next(source))
        header["meta"]["mops_resume"] = {
            "script": SITE, "sha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
            "cases": len(record["cases"])}
        print(json.dumps(header, sort_keys=True), file=sink)
        known = False
        for line in source:
            if line.startswith('{"cases"') and json.loads(line)["producer"] == NAME:
                continue
            known |= line.startswith('{"blob": "' + DIGEST + '"')
            sink.write(line)
        if not known:
            print(json.dumps({"blob": DIGEST, "zlib": zlib.compress(PATTERN, 9).hex()},
                             sort_keys=True), file=sink)
        print(json.dumps(record, sort_keys=True), file=sink)


if __name__ == "__main__":
    main()
