#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Author the polymorphic indirect-branch cases of the A64 instruction corpus.

usage: indirect-polymorphic-corpus.py DUMP OUTPUT

An engine that caches the targets of an indirect branch keeps few per site; a
site with more targets than that, such as the RET of a function with many
callers or the BLR of a virtual call, leaves its cache and has to find the
target another way, and the way it finds them must give the target the guest
branched to, in the translation of the memory the guest runs in. Each case
runs a loop of two or more rounds, so that a target the first round trained is
branched to again after the others have displaced it:

- a function called from eight sites, whose RET has eight targets;
- a call through a table of four functions, whose BLR has four targets; and
- a jump through the same table, whose BR has four.

Each is run with and without top-byte ignore, which Android guests have on and
which selects another translation of the same code. The table functions
compute x0 = 8 * x0 + n for their own n, so a branch that reached another
function, or the right functions in another order, or any function more or
fewer times, changes x0. The runner ends a case at 64 retired instructions, so
the loops are of six rounds of nine.

The expectation is the architecture's. Faulting targets are the work of
control-target-corpus.py.

Run it on the dump of the accepted pack and --repack the result. It replaces
its own record, so a second run changes nothing.
"""
from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import dataclasses
import functools
import hashlib
import importlib.util
import json
import pathlib
import re
import sys
import zlib
from collections.abc import Callable

HERE = pathlib.Path(__file__).resolve().parent


def _load(name: str, filename: str):
    module = sys.modules.get(name)
    if module is None:
        spec = importlib.util.spec_from_file_location(name, HERE / filename)
        module = importlib.util.module_from_spec(spec)
        sys.modules[name] = module
        spec.loader.exec_module(module)
    return module


corpus = _load("build_unit_corpus", "build-unit-corpus.py")

SITE = "tools/arm64-tests/indirect-polymorphic-corpus.py"
PRODUCER = "arm64-indirect-polymorphic"
MASK64 = (1 << 64) - 1
PAGE = 4096
# The writable page holding the table of function addresses.
DATA = 0x5100_0000
READ_WRITE_FLAGS = 19
SVC = 0xD400_0001
RET = 0xD65F_03C0
BLR_X8 = 0xD63F_0100
BR_X8 = 0xD61F_0100
# ldr x8, [x2, x9, lsl #3]
LDR_X8_TABLE = 0xF869_7848
# and x9, x1, #3
AND_X9_X1_3 = 0x9240_0429
# lsl x0, x0, #3
LSL_X0_3 = 0xD37D_F000
TARGETS = 4
ROUNDS = 6


def fill_page() -> bytes:
    return bytes((index * 0x9D + 0x3B) & 0xFF for index in range(PAGE))


def add_imm(rd: int, rn: int, imm: int) -> int:
    return 0x9100_0000 | imm << 10 | rn << 5 | rd


def sub_imm(rd: int, rn: int, imm: int) -> int:
    return 0xD100_0000 | imm << 10 | rn << 5 | rd


def cbnz(rt: int, instructions: int) -> int:
    return 0xB500_0000 | (instructions & 0x7FFFF) << 5 | rt


def branch(instructions: int) -> int:
    return 0x1400_0000 | (instructions & 0x3FF_FFFF)


def branch_link(instructions: int) -> int:
    return 0x9400_0000 | (instructions & 0x3FF_FFFF)


def code_address(index: int) -> int:
    return corpus.CODE_BASE + 4 * index


@dataclasses.dataclass
class Case:
    name: str
    words: list[int]
    registers: dict[int, int]
    # The registers after the program, relative to the fill, and the number of
    # instructions retired up to the SVC and the SVC itself.
    after: dict[int, int]
    retired: int
    table: bool = False
    tbi: bool = False

    def page(self) -> bytes:
        page = bytearray(fill_page())
        if self.table:
            for target in range(TARGETS):
                page[8 * target:8 * target + 8] = code_address(
                    FUNCTIONS + FUNCTION_WORDS * target).to_bytes(8, "little")
        return bytes(page)


# The index of the first of the four functions of the table cases, after the
# loop and the SVC, and the words of each: x0 = 8 * x0 + n, then the RET or
# the jump back into the loop.
FUNCTIONS = 7
FUNCTION_WORDS = 3


def cases() -> list[Case]:
    result: list[Case] = []
    fill = corpus.FILL_REGISTERS

    # -- a function called from eight sites, in two rounds
    sites = 8
    function = sites + 3
    words = [branch_link(function - index) for index in range(sites)]
    words += [sub_imm(3, 3, 1), cbnz(3, -(sites + 1)), SVC,
              add_imm(0, 0, 1), RET]
    for tbi in (False, True):
        result.append(Case(
            f"ret to eight call sites, two rounds"
            f"{', top-byte ignore' if tbi else ''}",
            words, {3: 2},
            {0: fill[0] + 2 * sites, 3: 0, 30: code_address(sites)},
            2 * (sites + 2 * sites + 2) + 1, tbi=tbi))

    # -- a call and a jump through a table of four functions, in six rounds
    def table_case(name: str, site: int, functions: list[int], after_link: bool,
                   tbi: bool) -> Case:
        value = fill[0]
        for round in range(ROUNDS):
            value = (8 * value + 1 + round % TARGETS) & MASK64
        last = (ROUNDS - 1) % TARGETS
        after = {0: value, 1: ROUNDS, 3: 0,
                 8: code_address(FUNCTIONS + FUNCTION_WORDS * last), 9: last}
        if after_link:
            after[30] = code_address(3)
        return Case(name, functions, {1: 0, 2: DATA, 3: ROUNDS}, after,
                    ROUNDS * 9 + 1, table=True, tbi=tbi)

    loop = [AND_X9_X1_3, LDR_X8_TABLE]
    call = loop + [BLR_X8, add_imm(1, 1, 1), sub_imm(3, 3, 1), cbnz(3, -5),
                   SVC]
    for number in range(1, TARGETS + 1):
        call += [LSL_X0_3, add_imm(0, 0, number), RET]
    jump = loop + [BR_X8, add_imm(1, 1, 1), sub_imm(3, 3, 1), cbnz(3, -5),
                   SVC]
    for target in range(TARGETS):
        index = FUNCTIONS + FUNCTION_WORDS * target
        jump += [LSL_X0_3, add_imm(0, 0, target + 1),
                 branch(3 - (index + 2))]
    for tbi in (False, True):
        suffix = ", top-byte ignore" if tbi else ""
        result.append(table_case(f"blr through four functions, six rounds"
                                 f"{suffix}", 2, call, True, tbi))
        result.append(table_case(f"br through four targets, six rounds"
                                 f"{suffix}", 2, jump, False, tbi))
    return result


# --------------------------------------------------------------------------
# The record


def case_item(case: Case, program: int) -> dict:
    registers = list(corpus.FILL_REGISTERS)
    for number, value in case.registers.items():
        registers[number] = value & MASK64
    initial = {f"x{number}": corpus.hex64(value)
               for number, value in enumerate(registers[:31])
               if value != corpus.FILL_REGISTERS[number]}
    if case.tbi:
        initial["tbi_enabled"] = corpus.hex64(1)
    expected = {f"x{number}": corpus.hex64(value & MASK64)
                for number, value in sorted(case.after.items())}
    expected["pc"] = corpus.hex64(code_address(
        next(index for index, word in enumerate(case.words)
             if word == SVC) + 1))
    item = {
        "name": case.name, "program": program,
        "event": "system-call", "ordinals": [0, 0],
        "invalid_encoding": False, "minimization": "full", "native": [],
        "initial": initial, "expected": expected,
        "retired": case.retired,
    }
    if case.table:
        item["memory"] = [{
            "address": corpus.hex64(DATA), "size": PAGE,
            "flags": READ_WRITE_FLAGS,
            "blob": hashlib.sha256(case.page()).hexdigest(),
            "expected": [], "tags": [], "expected_tags": []}]
    return item


@functools.cache
def build() -> dict:
    """The record."""
    programs: list[tuple[int, ...]] = []
    items = []
    for case in cases():
        words = tuple(case.words)
        if words not in programs:
            programs.append(words)
        items.append(case_item(case, programs.index(words)))
    names = [item["name"] for item in items]
    if len(set(names)) != len(names):
        raise SystemExit("two cases share a name")
    return {
        "record": f"{PRODUCER}/4k", "producer": PRODUCER, "site": SITE,
        "profiles": ["4k"], "options": [],
        "programs": [{"entry": 0,
                      "words": [[4 * offset, f"{word:08x}"]
                                for offset, word in enumerate(words)]}
                     for words in programs],
        "cases": items,
    }


def counts() -> dict[str, int]:
    items = build()["cases"]
    return {
        "cases": len(items),
        "top_byte_ignore_cases": sum(1 for item in items
                                     if "tbi_enabled" in item["initial"]),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("dump", type=pathlib.Path)
    parser.add_argument("output", type=pathlib.Path)
    options = parser.parse_args()
    lines = options.dump.read_text(encoding="utf-8").splitlines()
    header = json.loads(lines[0])
    kept = []
    for line in lines[1:]:
        if not line.strip():
            continue
        if line.startswith('{"cases"') and \
                json.loads(line)["producer"] == PRODUCER:
            continue
        kept.append(line)
    known = {match.group(1) for line in kept
             if (match := re.match(r'\{"blob": "([0-9a-f]{64})"', line))}
    fresh = []
    for case in cases():
        page = case.page()
        digest = hashlib.sha256(page).hexdigest()
        if case.table and digest not in known:
            known.add(digest)
            fresh.append(json.dumps({
                "blob": digest, "zlib": zlib.compress(page, 9).hex()},
                sort_keys=True))
    summary = counts()
    header["meta"]["indirect_polymorphic"] = {
        "script": SITE,
        "sha256": hashlib.sha256(pathlib.Path(__file__).read_bytes())
        .hexdigest(), **summary,
    }
    with options.output.open("w", encoding="utf-8") as sink:
        sink.write(json.dumps(header, sort_keys=True) + "\n")
        for line in kept:
            sink.write(line + "\n")
        for line in fresh:
            sink.write(line + "\n")
        sink.write(json.dumps(build(), sort_keys=True) + "\n")
    print(f"appended {summary['cases']} polymorphic indirect-branch cases "
          f"({summary['top_byte_ignore_cases']} with top-byte ignore)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
