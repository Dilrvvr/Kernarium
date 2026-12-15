#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Author the BC.cond cases of the A64 instruction corpus.

usage: bc-cond-corpus.py DUMP OUTPUT

FEAT_HBC adds BC.cond, the encoding of B.cond with bit 4 set: a conditional
branch hinted to be consistent. The hint has no architectural effect, so
BC.cond is B.cond. The virtual CPU implements FEAT_HBC on every host and both
engines run the word as the B.cond it is, never as the host's own instruction.
The producer's BC.cond cases ran the feature natively under a harness that
enabled it, and absent-feature-corpus.py drops them from an export, so this
script writes the cases the engines owe:

- direct: every condition code (0 to 15, with 14 and 15 both always true) at
  each of the 16 NZCV values, branching forward and backward; each arm sets a
  register of its own and ends in an SVC, so the arm taken shows in the state
  and in the PC;
- fused compare: CMP of an X or a W register with an immediate or a register
  (the pair the gadget engine translates as one entry), SUBS with a real
  destination and CMP of SP (neither of them fused), then BC.cond, for every
  condition at operand pairs that set each flag, forward and backward;
- chained: a B to a block that starts with BC.cond, and BC.cond blocks whose
  taken and fall-through edges both lead to a block that starts with BC.cond;
- loops closed by BC.cond, from one iteration to 30 (a case retires at most
  the runner's 64 instructions), so that the taken edge is linked to its own
  block;
- block boundaries: BC.cond after 0 to 60 straight-line words, and BC.cond
  as the last word of the code page, whose fall-through is an instruction
  fetch fault (the blocks of 64 words an engine cuts lie beyond the runner's
  budget of 64 instructions);
- self branches (displacement 0): a taken one never retires out of its budget
  and a not taken one falls through;
- the targets 1 MiB forward and back, the extremes of the 19-bit
  displacement; and
- the compare-retry exclusive loop of exclusive-mismatch-corpus.py with
  BC.NE for its B.NE, whose first conditional branch leaves a run of fused
  exclusive instructions.

The expectation is the architecture's: ConditionHolds(cond) over NZCV
(cond<3:1> names the test, cond<0> inverts it except for 0b1111, and
cond<3:1> = 0b111 holds always), CMP's NZCV as AddWithCarry(Rn, NOT(Rm), 1)
at the width of the compare, and no register or flag change from the branch
itself. Nothing here reads an engine's answer.

Run it on the dump of the accepted pack and --repack the result. It replaces
its own record, so a second run changes nothing.
"""
from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import functools
import hashlib
import importlib.util
import json
import pathlib
import re
import sys
import zlib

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
mismatch = _load("exclusive_mismatch_corpus", "exclusive-mismatch-corpus.py")

SITE = "tools/arm64-tests/bc-cond-corpus.py"
PRODUCER = "arm64-bc-cond"
CODE = corpus.CODE_BASE
PAGE = 4096
ENTRY = 0x800
MASK64 = (1 << 64) - 1
# The value each arm leaves in a register of its own.
FALL, TAKE = 0x1111, 0x2222
# Region flags: readable, executable and guest code.
CODE_FLAGS = 0x0D

SVC = 0xD400_0001
NOP = 0xD503_201F
SUB_X0_1 = 0xD100_0400  # sub x0, x0, #1
CMP_X0_0 = 0xF100_001F  # cmp x0, #0

CONDITIONS = ("eq", "ne", "hs", "lo", "mi", "pl", "vs", "vc",
              "hi", "ls", "ge", "lt", "gt", "le", "al", "nv")


def holds(cond: int, nzcv: int) -> bool:
    """ConditionHolds(cond) for NZCV in bits 3..0 (N, Z, C, V)."""
    n, z, c, v = (nzcv >> 3) & 1, (nzcv >> 2) & 1, (nzcv >> 1) & 1, nzcv & 1
    test = {0: z == 1, 1: c == 1, 2: n == 1, 3: v == 1,
            4: c == 1 and z == 0, 5: n == v, 6: z == 0 and n == v,
            7: True}[cond >> 1]
    if cond & 1 and cond != 0b1111:
        return not test
    return test


def bc(cond: int, words: int) -> int:
    """BC.cond, `words` instructions from itself."""
    return 0x5400_0010 | ((words & 0x7FFFF) << 5) | cond


def b(words: int) -> int:
    return 0x1400_0000 | (words & 0x3FF_FFFF)


def movz(register: int, value: int) -> int:
    return 0xD280_0000 | (value << 5) | register


def nzcv_of_compare(left: int, right: int, bits: int) -> int:
    """NZCV in bits 31..28 of CMP: AddWithCarry(left, NOT(right), 1)."""
    mask = (1 << bits) - 1
    left &= mask
    right &= mask
    result = (left - right) & mask
    negative = result >> (bits - 1)
    carry = int(left >= right)
    overflow = ((left ^ right) & (left ^ result)) >> (bits - 1) & 1
    return (negative << 31) | (int(result == 0) << 30) | (carry << 29) | \
        (overflow << 28)


def nibble(nzcv: int) -> int:
    return nzcv >> 28


def hex64(value: int) -> str:
    return corpus.hex64(value & MASK64)


class Programs:
    """The record's programs, each written once."""

    def __init__(self) -> None:
        self.items: list[dict] = []
        self.index: dict[tuple, int] = {}

    def add(self, words: dict[int, int], entry: int = ENTRY) -> int:
        key = (entry, tuple(sorted(words.items())))
        if key not in self.index:
            self.index[key] = len(self.items)
            self.items.append({
                "entry": entry,
                "words": [[offset, f"{word:08x}"]
                          for offset, word in sorted(words.items())]})
        return self.index[key]


def item(name: str, program: int, event: str, retired, initial: dict,
         expected: dict, fault: tuple[int, str] | None = None,
         memory: list[dict] | None = None) -> dict:
    case = {
        "name": name, "program": program, "event": event,
        "ordinals": [0, 0], "invalid_encoding": False,
        "minimization": "full", "native": [],
        "initial": initial, "expected": expected, "retired": retired,
    }
    if fault is not None:
        case["fault"] = {"address": hex64(fault[0]), "access": fault[1]}
    if memory:
        case["memory"] = memory
    return case


def first_nzcv(cond: int, outcome: bool) -> int | None:
    """An NZCV at which the condition holds, or not."""
    for nzcv in range(16):
        if holds(cond, nzcv) == outcome:
            return nzcv
    return None


def with_flags(nzcv: int, initial: dict | None = None) -> dict:
    result = dict(initial or {})
    if nzcv:
        result["nzcv"] = hex64(nzcv << 28)
    return result


def code_region(address: int, offset: int, word: int) -> dict:
    page = bytearray(PAGE)
    page[offset:offset + 4] = word.to_bytes(4, "little")
    return {"address": hex64(address), "size": PAGE, "flags": CODE_FLAGS,
            "blob": hashlib.sha256(page).hexdigest(), "expected": [],
            "tags": [], "expected_tags": [], "_page": bytes(page)}


def direct(programs: Programs) -> list[dict]:
    cases = []
    for direction in ("forward", "backward"):
        for cond in range(16):
            if direction == "forward":
                words = {ENTRY: bc(cond, 3), ENTRY + 4: movz(1, FALL),
                         ENTRY + 8: SVC, ENTRY + 12: movz(2, TAKE),
                         ENTRY + 16: SVC}
                taken_pc, fall_pc = ENTRY + 20, ENTRY + 12
            else:
                words = {ENTRY - 8: movz(2, TAKE), ENTRY - 4: SVC,
                         ENTRY: bc(cond, -2), ENTRY + 4: movz(1, FALL),
                         ENTRY + 8: SVC}
                taken_pc, fall_pc = ENTRY, ENTRY + 12
            program = programs.add(words)
            for nzcv in range(16):
                taken = holds(cond, nzcv)
                expected = {"x2": hex64(TAKE), "pc": hex64(CODE + taken_pc)} \
                    if taken else {"x1": hex64(FALL),
                                   "pc": hex64(CODE + fall_pc)}
                cases.append(item(
                    f"bc.{CONDITIONS[cond]} {direction} nzcv={nzcv:04b} "
                    f"{'taken' if taken else 'not taken'}", program,
                    "system-call", 3, with_flags(nzcv), expected))
    return cases


# Operand pairs: equal, less, greater, a signed overflow both ways, and the
# unsigned maximum.
PAIRS_64 = ((0, 0), (1, 2), (2, 1), (0x8000_0000_0000_0000, 1),
            (0x7FFF_FFFF_FFFF_FFFF, MASK64), (MASK64, 1))
# A W compare reads the low half only: the high half is garbage.
PAIRS_32 = tuple((0xDEAD_BEEF_0000_0000 | left, 0xFEED_FACE_0000_0000 | right)
                 for left, right in ((0, 0), (1, 2), (2, 1),
                                     (0x8000_0000, 1),
                                     (0x7FFF_FFFF, 0xFFFF_FFFF),
                                     (0xFFFF_FFFF, 1)))
# CMP with an immediate: the register against an immediate of 0 to 4095.
IMMEDIATES_64 = ((0, 0), (1, 2), (2, 1), (0x8000_0000_0000_0000, 1),
                 (5, 4095), (MASK64, 1))
IMMEDIATES_32 = tuple((0xDEAD_BEEF_0000_0000 | left, right)
                      for left, right in ((0, 0), (1, 2), (2, 1),
                                          (0x8000_0000, 1), (5, 4095),
                                          (0xFFFF_FFFF, 1)))


def fused(programs: Programs) -> list[dict]:
    """(name, compare word, bits, operands, writes x5, left register)."""
    forms = (
        ("cmp x3, #imm", lambda left, right: 0xF100_001F | (right << 10) |
         (3 << 5), 64, IMMEDIATES_64, "x3", False),
        ("cmp w3, #imm", lambda left, right: 0x7100_001F | (right << 10) |
         (3 << 5), 32, IMMEDIATES_32, "x3", False),
        ("cmp x3, x4", lambda left, right: 0xEB04_007F, 64, PAIRS_64, "x3",
         False),
        ("cmp w3, w4", lambda left, right: 0x6B04_007F, 32, PAIRS_32, "x3",
         False),
        ("subs x5, x3, x4", lambda left, right: 0xEB04_0065, 64, PAIRS_64,
         "x3", True),
        ("cmp sp, #imm", lambda left, right: 0xF100_001F | (right << 10) |
         (31 << 5), 64, IMMEDIATES_64, "sp", False),
    )
    cases = []
    for name, compare, bits, operands, left_register, writes in forms:
        immediate = "#imm" in name
        for direction in ("forward", "backward"):
            for cond in range(16):
                for left, right in operands:
                    word = compare(left, right)
                    if direction == "forward":
                        words = {ENTRY: word, ENTRY + 4: bc(cond, 3),
                                 ENTRY + 8: movz(1, FALL), ENTRY + 12: SVC,
                                 ENTRY + 16: movz(2, TAKE), ENTRY + 20: SVC}
                        taken_pc, fall_pc = ENTRY + 24, ENTRY + 16
                    else:
                        words = {ENTRY - 8: movz(2, TAKE),
                                 ENTRY - 4: SVC, ENTRY: word,
                                 ENTRY + 4: bc(cond, -3),
                                 ENTRY + 8: movz(1, FALL), ENTRY + 12: SVC}
                        taken_pc, fall_pc = ENTRY, ENTRY + 16
                    program = programs.add(words)
                    flags = nzcv_of_compare(left, right, bits)
                    taken = holds(cond, nibble(flags))
                    initial = {left_register: hex64(left)}
                    if not immediate:
                        initial["x4"] = hex64(right)
                    expected = {"nzcv": hex64(flags)}
                    if writes:
                        expected["x5"] = hex64((left - right) & MASK64)
                    expected.update(
                        {"x2": hex64(TAKE), "pc": hex64(CODE + taken_pc)}
                        if taken else
                        {"x1": hex64(FALL), "pc": hex64(CODE + fall_pc)})
                    cases.append(item(
                        f"{name} ; bc.{CONDITIONS[cond]} {direction} "
                        f"{left & ((1 << bits) - 1):#x}, "
                        f"{right if immediate else right & ((1 << bits) - 1):#x}"
                        f" {'taken' if taken else 'not taken'}",
                        program, "system-call", 4, initial, expected))
    return cases


def chained(programs: Programs) -> list[dict]:
    cases = []
    # A block that starts with BC.cond, reached by a B.
    for cond in range(16):
        words = {ENTRY: b(8), ENTRY + 0x20: bc(cond, 3),
                 ENTRY + 0x24: movz(1, FALL), ENTRY + 0x28: SVC,
                 ENTRY + 0x2C: movz(2, TAKE), ENTRY + 0x30: SVC}
        program = programs.add(words)
        for taken in (True, False):
            nzcv = first_nzcv(cond, taken)
            if nzcv is None:
                continue
            expected = {"x2": hex64(TAKE), "pc": hex64(CODE + ENTRY + 0x34)} \
                if taken else {"x1": hex64(FALL),
                               "pc": hex64(CODE + ENTRY + 0x2C)}
            outcome = "taken" if taken else "not taken"
            cases.append(item(
                f"b ; bc.{CONDITIONS[cond]} {outcome} nzcv={nzcv:04b}",
                program, "system-call", 4, with_flags(nzcv), expected))
    # Both edges of a BC.cond lead to a block that starts with one.
    triples = ((0, 2, 4), (1, 6, 10), (8, 11, 12), (3, 9, 14))
    for first, second, third in triples:
        words = {ENTRY: bc(first, 8), ENTRY + 4: bc(second, 15),
                 ENTRY + 8: movz(1, FALL), ENTRY + 12: SVC,
                 ENTRY + 0x20: bc(third, 16), ENTRY + 0x24: movz(2, TAKE),
                 ENTRY + 0x28: SVC, ENTRY + 0x40: movz(3, 0x3333),
                 ENTRY + 0x44: SVC, ENTRY + 0x60: movz(4, 0x4444),
                 ENTRY + 0x64: SVC}
        program = programs.add(words)
        for nzcv in range(16):
            if holds(first, nzcv):
                arm = (4, 0x4444, ENTRY + 0x68) if holds(third, nzcv) else \
                    (2, TAKE, ENTRY + 0x2C)
            elif holds(second, nzcv):
                arm = (3, 0x3333, ENTRY + 0x48)
            else:
                arm = (1, FALL, ENTRY + 0x10)
            register, value, pc = arm
            cases.append(item(
                f"bc.{CONDITIONS[first]} bc.{CONDITIONS[second]} "
                f"bc.{CONDITIONS[third]} tree nzcv={nzcv:04b}", program,
                "system-call", 4, with_flags(nzcv),
                {f"x{register}": hex64(value), "pc": hex64(CODE + pc)}))
    return cases


def loops(programs: Programs) -> list[dict]:
    words = {ENTRY: SUB_X0_1, ENTRY + 4: CMP_X0_0, ENTRY + 8: bc(1, -2),
             ENTRY + 12: SVC}
    program = programs.add(words)
    cases = []
    for count in (1, 2, 3, 5, 10, 20):
        cases.append(item(
            f"sub ; cmp ; bc.ne loop of {count}", program, "system-call",
            3 * count + 1, {"x0": hex64(count)},
            {"x0": hex64(0), "nzcv": hex64(0x6000_0000),
             "pc": hex64(CODE + ENTRY + 16)}))
    # SUBS sets the flags itself: nothing to fuse, and a longer chain.
    words = {ENTRY: 0xF100_0400, ENTRY + 4: bc(1, -1), ENTRY + 8: SVC}
    program = programs.add(words)
    for count in (1, 2, 7, 30):
        cases.append(item(
            f"subs ; bc.ne loop of {count}", program, "system-call",
            2 * count + 1, {"x0": hex64(count)},
            {"x0": hex64(0), "nzcv": hex64(0x6000_0000),
             "pc": hex64(CODE + ENTRY + 12)}))
    return cases


def boundaries(programs: Programs) -> list[dict]:
    cases = []
    # BC.cond after a run of straight-line words, which engines cut into
    # blocks of their own size.
    for count in (0, 1, 2, 3, 15, 16, 17, 31, 32, 33, 60):
        words = {ENTRY + 4 * index: NOP for index in range(count)}
        base = ENTRY + 4 * count
        words.update({base: bc(1, 3), base + 4: movz(1, FALL),
                      base + 8: SVC, base + 12: movz(2, TAKE),
                      base + 16: SVC})
        program = programs.add(words)
        for taken in (True, False):
            nzcv = first_nzcv(1, taken)
            expected = {"x2": hex64(TAKE), "pc": hex64(CODE + base + 20)} \
                if taken else {"x1": hex64(FALL),
                               "pc": hex64(CODE + base + 12)}
            cases.append(item(
                f"{count} nop ; bc.ne {'taken' if taken else 'not taken'}",
                program, "system-call", count + 3, with_flags(nzcv),
                expected))
    # BC.cond as the last word of the code page: taken, it goes back into the
    # page; not taken, the next fetch is an unmapped page.
    last = PAGE - 4
    words = {last - 12: movz(2, TAKE), last - 8: SVC, last: bc(1, -3)}
    program = programs.add(words, entry=last)
    cases.append(item(
        "bc.ne at the end of the page taken", program, "system-call", 3,
        {}, {"x2": hex64(TAKE), "pc": hex64(CODE + last - 4)}))
    cases.append(item(
        "bc.ne at the end of the page not taken", program, "memory-fault", 1,
        with_flags(4), {"pc": hex64(CODE + PAGE)},
        fault=(CODE + PAGE, "execute")))
    return cases


def selves(programs: Programs) -> list[dict]:
    cases = []
    for cond in range(16):
        words = {ENTRY: bc(cond, 0), ENTRY + 4: SVC}
        program = programs.add(words)
        name = f"bc.{CONDITIONS[cond]} .+0"
        looping = first_nzcv(cond, True)
        cases.append(item(f"{name} taken", program, "instruction-budget",
                          None, with_flags(looping), {}))
        falling = first_nzcv(cond, False)
        if falling is not None:
            cases.append(item(
                f"{name} not taken", program, "system-call", 2,
                with_flags(falling), {"pc": hex64(CODE + ENTRY + 8)}))
    return cases


def extremes(programs: Programs) -> tuple[list[dict], list[tuple[int, bytes]]]:
    cases = []
    pages = []
    for name, displacement in (("forward", 0x3FFFF), ("backward", -0x40000)):
        target = CODE + ENTRY + displacement * 4
        base = target & ~(PAGE - 1)
        for cond in (0, 1, 14):
            program = programs.add({ENTRY: bc(cond, displacement)})
            region = code_region(base, target - base, SVC)
            pages.append((region.pop("_page")))
            nzcv = first_nzcv(cond, True)
            cases.append(item(
                f"bc.{CONDITIONS[cond]} {displacement * 4:+#x} {name} taken",
                program, "system-call", 2, with_flags(nzcv),
                {"pc": hex64(target + 4)}, memory=[region]))
    return cases, pages


def exclusive() -> tuple[list[dict], list[dict], list[bytes]]:
    """The compare-retry loop with BC.NE for B.NE: the X and W forms of
    ldxr/stxr, each taking the mismatch and the match."""
    bc_ne_alt = 0x5400_0011 | ((mismatch.ALTERNATE - 2) << 5)

    class Form(mismatch.Form):
        @property
        def words(self) -> tuple[int, ...]:
            return tuple(bc_ne_alt if word == mismatch.B_NE_ALT else word
                         for word in super().words)

    programs = []
    cases = []
    for form in mismatch.FORMS[:2]:
        bc_form = Form(f"bc.ne {form.name}", form.wide, form.load,
                       form.compare, form.store, form.alternate)
        if bc_form.words not in programs:
            programs.append(bc_form.words)
        for taken in (False, True):
            cases.append(mismatch.case_item(
                bc_form, taken, programs.index(bc_form.words)))
    pages = [mismatch.page_with(mismatch.LOCATION)]
    return cases, [{"entry": 0, "words": [[4 * offset, f"{word:08x}"]
                                          for offset, word in enumerate(words)]}
                   for words in programs], pages


@functools.cache
def build() -> tuple[dict, tuple[bytes, ...]]:
    """The record, and every memory page it holds."""
    programs = Programs()
    cases = direct(programs) + fused(programs) + chained(programs) + \
        loops(programs) + boundaries(programs) + selves(programs)
    far_cases, far_pages = extremes(programs)
    cases += far_cases
    pages = list(far_pages)
    exclusive_cases, exclusive_programs, exclusive_pages = exclusive()
    base = len(programs.items)
    for case in exclusive_cases:
        case["program"] += base
    cases += exclusive_cases
    pages += exclusive_pages
    names = [case["name"] for case in cases]
    if len(set(names)) != len(names):
        raise SystemExit("two cases share a name")
    record = {
        "record": f"{PRODUCER}/4k", "producer": PRODUCER, "site": SITE,
        "profiles": ["4k"], "options": [],
        "programs": programs.items + exclusive_programs, "cases": cases,
    }
    return record, tuple(pages)


def counts() -> dict[str, int]:
    cases = build()[0]["cases"]
    return {
        "cases": len(cases),
        "taken_cases": sum(1 for case in cases
                           if case["name"].endswith(" taken") and
                           not case["name"].endswith(" not taken")),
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
    record, pages = build()
    fresh = []
    for page in pages:
        digest = hashlib.sha256(page).hexdigest()
        if digest not in known:
            known.add(digest)
            fresh.append(json.dumps({
                "blob": digest, "zlib": zlib.compress(page, 9).hex()},
                sort_keys=True))
    summary = counts()
    header["meta"]["bc_cond"] = {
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
        sink.write(json.dumps(record, sort_keys=True) + "\n")
    print(f"appended {summary['cases']} BC.cond cases "
          f"({summary['taken_cases']} taken)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
