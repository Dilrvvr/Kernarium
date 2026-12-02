#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the A64 instruction corpus's polymorphic indirect-branch records.

tools/arm64-tests/indirect-polymorphic-corpus.py writes the cases that run a
RET with eight targets, a BLR through a table of four functions and a BR
through the same table, each for several rounds, with and without top-byte
ignore. This test re-derives the contract from the current script and
hand-written words:

- provenance.json names the script and its case counts;
- the one arm64-indirect-polymorphic record is the script's;
- a small interpreter written out here runs each program on the case's
  initial state, and the instructions it retires, the registers it changes
  and the PC it stops at are the case's expectation; and
- the table the cases branch through holds the addresses of the four
  functions, in order.

build-unit-corpus.py --check already refuses a pack whose recorded script
hash is stale.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import hashlib
import importlib.util
import pathlib
import sys

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
GENERATOR = REPOSITORY / "tools" / "arm64-tests" / "indirect-polymorphic-corpus.py"
CODE_BASE = 0x4F00_0000
DATA = 0x5100_0000
MASK64 = (1 << 64) - 1
RETIRE_LIMIT = 64

SVC = 0xD400_0001
RET = 0xD65F_03C0
BLR_X8 = 0xD63F_0100
BR_X8 = 0xD61F_0100
LDR_X8_X2_X9_LSL_3 = 0xF869_7848
AND_X9_X1_3 = 0x9240_0429
LSL_X0_3 = 0xD37D_F000


def load_generator():
    spec = importlib.util.spec_from_file_location("indirect_polymorphic_corpus",
                                                  GENERATOR)
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def signed(value: int, bits: int) -> int:
    return value - (1 << bits) if value >> (bits - 1) else value


def run(words: list[int], registers: list[int], table: list[int]):
    """Run the program from its first word to its SVC. Returns the retired
    instruction count and the final PC; `registers` is updated."""
    index = 0
    retired = 0
    while True:
        word = words[index]
        retired += 1
        if retired > RETIRE_LIMIT:
            raise SystemExit("the program does not stop within the runner's "
                             "limit")
        here = CODE_BASE + 4 * index
        nxt = index + 1
        rd, rn = word & 31, (word >> 5) & 31
        if word == SVC:
            return retired, CODE_BASE + 4 * (index + 1)
        if word & 0xFFC0_0000 == 0x9100_0000:  # add xd, xn, #imm
            registers[rd] = (registers[rn] + ((word >> 10) & 0xFFF)) & MASK64
        elif word & 0xFFC0_0000 == 0xD100_0000:  # sub xd, xn, #imm
            registers[rd] = (registers[rn] - ((word >> 10) & 0xFFF)) & MASK64
        elif word & 0xFF00_0000 == 0xB500_0000:  # cbnz xt, label
            if registers[rd] != 0:
                nxt = index + signed((word >> 5) & 0x7FFFF, 19)
        elif word & 0xFC00_0000 == 0x1400_0000:  # b label
            nxt = index + signed(word & 0x3FF_FFFF, 26)
        elif word & 0xFC00_0000 == 0x9400_0000:  # bl label
            registers[30] = here + 4
            nxt = index + signed(word & 0x3FF_FFFF, 26)
        elif word == RET:
            nxt = (registers[30] - CODE_BASE) // 4
        elif word in (BLR_X8, BR_X8):
            if word == BLR_X8:
                registers[30] = here + 4
            nxt = (registers[8] - CODE_BASE) // 4
        elif word == LSL_X0_3:  # lsl x0, x0, #3
            registers[0] = (registers[0] << 3) & MASK64
        elif word == AND_X9_X1_3:
            registers[9] = registers[1] & 3
        elif word == LDR_X8_X2_X9_LSL_3:
            slot = (registers[2] + 8 * registers[9] - DATA) // 8
            registers[8] = table[slot]
        else:
            raise SystemExit(f"{word:08x} is not an instruction of these "
                             "programs")
        index = nxt


def check_record(gen, record: dict, meta: dict) -> int:
    if record != gen.build():
        raise SystemExit(f"{record['record']}: not the script's record")
    if meta.get("script") != gen.SITE or \
            any(meta.get(key) != value for key, value in gen.counts().items()) \
            or meta.get("sha256") != hashlib.sha256(
                GENERATOR.read_bytes()).hexdigest():
        raise SystemExit("provenance.json describes another script")
    if record["options"] != [] or record["profiles"] != ["4k"]:
        raise SystemExit(f"{record['record']}: not an optionless 4 KiB record")
    programs = [[int(word, 16) for _offset, word in program["words"]]
                for program in record["programs"]]
    fill = gen.corpus.FILL_REGISTERS
    names = set()
    shapes = set()
    for case in record["cases"]:
        name = case["name"]
        names.add(name)
        words = programs[case["program"]]
        if case["event"] != "system-call" or case["invalid_encoding"] or \
                case["native"] or "fault" in case:
            raise SystemExit(f"{name}: not a completed plain case")
        initial = case["initial"]
        if "tbi_enabled" in initial and int(initial["tbi_enabled"], 16) != 1:
            raise SystemExit(f"{name}: tbi_enabled is not one or absent")
        if ("tbi_enabled" in initial) != ("top-byte ignore" in name):
            raise SystemExit(f"{name}: the name and top-byte ignore differ")
        registers = list(fill)
        for key, value in initial.items():
            if key.startswith("x"):
                registers[int(key[1:])] = int(value, 16)
        # The table of function addresses, if the program uses one: the
        # four functions of the loop follow its SVC, three words each.
        table = []
        if "memory" in case:
            region = case["memory"][0]
            if int(region["address"], 16) != DATA or region["flags"] != 19:
                raise SystemExit(f"{name}: the table is not at {DATA:#x}")
            svc = words.index(SVC)
            table = [CODE_BASE + 4 * (svc + 1 + 3 * target)
                     for target in range(4)]
            page = bytearray(bytes((index * 0x9D + 0x3B) & 0xFF
                                   for index in range(4096)))
            for target, address in enumerate(table):
                page[8 * target:8 * target + 8] = address.to_bytes(8, "little")
            if region["blob"] != hashlib.sha256(bytes(page)).hexdigest() or \
                    region["expected"]:
                raise SystemExit(f"{name}: the table page is not written "
                                 "out here")
        start = list(registers)
        retired, pc = run(words, registers, table)
        if retired != case["retired"]:
            raise SystemExit(f"{name}: retires {retired}, the case says "
                             f"{case['retired']}")
        expected = {key: int(value, 16)
                    for key, value in case["expected"].items()}
        if expected.pop("pc") != pc:
            raise SystemExit(f"{name}: the PC after the SVC differs")
        changed = {f"x{number}": registers[number]
                   for number in range(31) if registers[number] != start[number]}
        if {f"x{int(key[1:])}": value for key, value in expected.items()} != \
                changed:
            raise SystemExit(f"{name}: the registers it changes are not the "
                             "case's expectation")
        shapes.add(("ret" if RET in words and BLR_X8 not in words and
                    BR_X8 not in words else "blr" if BLR_X8 in words else "br",
                    "tbi" if "tbi_enabled" in initial else "plain"))
    if len(names) != len(record["cases"]):
        raise SystemExit("two cases share a name")
    if shapes != {(kind, mode) for kind in ("ret", "blr", "br")
                  for mode in ("plain", "tbi")}:
        raise SystemExit("a branch kind lacks a mode")
    return len(record["cases"])


def main() -> int:
    gen = load_generator()
    builder = gen.corpus
    corpus, _tokens = builder.decode_pack(pathlib.Path(sys.argv[1]).read_bytes())
    ours = list(builder.dump_records(corpus, [gen.PRODUCER]))
    if len(ours) != 1:
        raise SystemExit(f"{len(ours)} arm64-indirect-polymorphic records, "
                         "expected one")
    cases = check_record(gen, ours[0], corpus.meta.get("indirect_polymorphic",
                                                        {}))
    print(f"polymorphic indirect-branch records: {cases} cases")
    return 0


if __name__ == "__main__":
    sys.exit(main())
