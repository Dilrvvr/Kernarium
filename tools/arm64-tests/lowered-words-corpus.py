#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Author the mid-unit cases of the words the JIT's v2 backend lowers.

usage: lowered-words-corpus.py DUMP OUTPUT

The accepted records run each of these words alone: SVC, BRK, CRC32 and
CRC32C, IC IVAU, DC CVAU, CVAC and CIVAC, MRS and MSR of NZCV, and the
FEAT_MOPS sequences, each as the entry word of its program. A JIT that
compiles a run of words into one unit also meets them after other words, where
the unit's own bookkeeping decides what they retire and where an exit resumes:
the number of instructions the unit has run when the word is reached, the
program counter an event leaves, and a restart after a fault in the middle of a
sequence. This script derives the cases for that position from the accepted
records and nothing else: each case is an accepted case of one of those words
with words in front of it that touch only registers the accepted program, its
state and its expectation leave alone. The architecture fixes what the
accepted case does; the words in front change the registers they name, the
retired count and the program counter, and nothing else. A case whose state
enables a floating-point trap has them disabled, in the state and in the
expectation: the backend is not entered with one, and none of these words
reads FPCR. The prefixes are

- one ADD of a register;
- three words of arithmetic over two registers; and
- a CBZ that is not taken, since the register holds a nonzero fill value, and
  an ADD, so that the word follows a conditional branch inside its unit.

tests/tooling/arm64/test_arm64_instruction_corpus_lowered_words.py re-derives
each case from the accepted case with an interpreter written out there.

Run it on the dump of the accepted pack and --repack the result. It replaces
its own record, so a second run changes nothing.
"""
from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import hashlib
import importlib.util
import json
import pathlib
import sys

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

SITE = "tools/arm64-tests/lowered-words-corpus.py"
PRODUCER = "arm64-lowered-words"
MASK64 = (1 << 64) - 1
CODE_BASE = corpus.CODE_BASE
# FPCR's trap enables: IOE, DZE, OFE, UFE, IXE and IDE. A unit is not entered
# with one set (the executor leaves such an entry to the legacy backend), and
# none of the words here reads or writes FPCR, so the cases clear them.
TRAP_ENABLES = 0x9F00
# The registers the prefixes use: the first two of these that the accepted
# case does not name.
CANDIDATES = (19, 20, 21, 22, 23, 24, 25, 26, 27, 28)

# The accepted cases of each class that get a prefix, by record, name and
# program (the first case of the pack that has all three), and the prefixes
# each gets: 1 is one ADD, 3 is three words, C is a CBZ and an ADD.
ALL = "13C"
BASES: tuple[tuple[str, str, str, tuple[str, ...]], ...] = (
    # SVC and BRK: the immediate does not matter, and an exit's index does.
    ("svc", "arm64-base-exceptions", "base-service-call", ("d4000001",)),
    ("svc", "arm64-base-exceptions", "base-service-call", ("d4007801",)),
    ("brk", "arm64-base-breakpoints", "base-breakpoint", ("d4200000",)),
    ("brk", "arm64-base-breakpoints", "base-breakpoint", ("d4207800",)),
    # IC IVAU and the three DC operations that clean.
    ("ic", "arm64-base-ic_ivau", "BASE-0179 IC IVAU Rt=0",
     ("d50b7520", "d4000001")),
    ("ic", "arm64-base-ic_ivau", "BASE-0179 IC IVAU Rt=13",
     ("d50b752d", "d4000001")),
    ("dc", "arm64-base-dc_operation", "dc-cvac-t0", ("d50b7a20", "d4000001")),
    ("dc", "arm64-base-dc_operation", "dc-cvau-t14", ("d50b7b2e", "d4000001")),
    ("dc", "arm64-base-dc_operation", "dc-civac-t0", ("d50b7e20", "d4000001")),
    # MRS and MSR of NZCV.
    ("nzcv", "arm64-base-system-registers", "base-read-condition-flags",
     ("d53b420b", "d4000001")),
    ("nzcv", "arm64-base-system-registers", "base-write-condition-flags",
     ("d51b4207", "d4000001")),
    # FEAT_MOPS: sequences across pages, forward and backward, with and
    # without top-byte ignore, and a restart after a fault in the middle.
    ("mops", "arm64-base-mops-copy-forward",
     "CPYF option sequence across pages",
     ("190404a3", "194404a3", "198404a3", "d4000001")),
    ("mops", "arm64-base-mops-copy-forward", "CPYF TBI without MTE",
     ("190494a3", "194494a3", "198494a3", "d4000001")),
    ("mops", "arm64-base-mops-copy-forward", "CPYF read fault restart",
     ("1904a4a3", "1944a4a3", "1984a4a3", "d4000001")),
    ("mops", "arm64-base-mops-copy", "CPY full-extent 65536-byte backward "
     "overlap", ("1d0404a3", "1d4404a3", "1d8404a3", "d4000001")),
    ("mops", "arm64-base-mops-copy", "CPY option overlap sequence across "
     "pages", ("1d0404a3", "1d4404a3", "1d8404a3", "d4000001")),
    ("mops", "arm64-base-mops-copy", "backward CPY read fault restart",
     ("1d8484a3", "d4000001")),
    ("mops", "arm64-base-mops-set", "SET option/source sequence across pages",
     ("19c50483", "19c54483", "19c58483", "d4000001")),
    ("mops", "arm64-base-mops-set", "SET TBI without MTE",
     ("19c51483", "19c55483", "19c59483", "d4000001")),
    ("mops", "arm64-base-mops-set", "SET write permission fault restart",
     ("19c53483", "19c57483", "19c5b483", "d4000001")),
) + tuple(("crc", "arm64-base-crc-behavior", "", (word, "d4000001"))
          for word in ("1acb40f7", "1acb44f7", "1acb48f7", "9acb4cf7",
                       "1acb50f7", "1acb54f7", "1acb58f7", "9acb5cf7"))
# The prefixes of a class's cases (the others' are all of them): a sequence
# gets two, and the eight CRC32 forms one each, in turn.
PREFIXES = {"mops": "3C"}
CRC_PREFIXES = "13C3C13C"


def add_imm(rd: int, rn: int, imm: int) -> int:
    return 0x9100_0000 | imm << 10 | rn << 5 | rd


def sub_imm(rd: int, rn: int, imm: int) -> int:
    return 0xD100_0000 | imm << 10 | rn << 5 | rd


def cbz(rt: int, instructions: int) -> int:
    return 0xB400_0000 | (instructions & 0x7FFFF) << 5 | rt


def prefix_words(shape: str, a: int, b: int) -> list[int]:
    """The words in front of the accepted program."""
    if shape == "1":
        return [add_imm(a, a, 1)]
    if shape == "3":
        return [add_imm(a, a, 1), add_imm(b, a, 2), sub_imm(a, b, 1)]
    # Not taken: the register holds a nonzero fill value.
    return [cbz(a, 2), add_imm(a, a, 5)]


def prefix_effect(shape: str, a: int, b: int) -> dict[int, int]:
    """What the words add to the registers' fill values."""
    fill = corpus.FILL_REGISTERS
    if shape == "1":
        return {a: (fill[a] + 1) & MASK64}
    if shape == "3":
        return {a: (fill[a] + 2) & MASK64, b: (fill[a] + 3) & MASK64}
    return {a: (fill[a] + 5) & MASK64}


def named_registers(words: list[int]) -> set[int]:
    """The registers any field of the words may name."""
    names: set[int] = set()
    for word in words:
        for shift in (0, 5, 10, 16):
            names.add(word >> shift & 31)
    return names


def read_dump(path: pathlib.Path):
    """The header, every other line, and the accepted records that hold a
    base case, as parsed rows."""
    wanted = {producer for _cls, producer, _name, _words in BASES}
    lines = path.read_text(encoding="utf-8").splitlines()
    header = json.loads(lines[0])
    kept, accepted = [], {}
    for line in lines[1:]:
        if not line.strip():
            continue
        if line.startswith('{"cases"'):
            tail = line[line.rfind('"producer": "') + len('"producer": "'):]
            producer = tail[:tail.index('"')]
            if producer == PRODUCER:
                continue
            if producer in wanted:
                accepted.setdefault(producer, []).append(json.loads(line))
        kept.append(line)
    return header, kept, accepted


def find_base(accepted: dict, producer: str, name: str, words: tuple[str, ...]):
    for record in accepted.get(producer, []):
        programs = [tuple(word for _offset, word in program["words"])
                    for program in record["programs"]]
        for case in record["cases"]:
            if programs[case["program"]] == words and \
                    (name == "" or case["name"] == name):
                return record, case
    raise SystemExit(f"no accepted case {producer} / {name!r} / {words}")


def build(accepted: dict) -> dict:
    """The record."""
    programs: list[tuple[int, ...]] = []
    items = []
    used: dict[str, int] = {}
    for cls, producer, name, words in BASES:
        record, base = find_base(accepted, producer, name, words)
        if base["invalid_encoding"] or base["event"] not in (
                "system-call", "breakpoint", "memory-fault"):
            raise SystemExit(f"{producer} / {name}: not a plain case")
        base_words = [int(word, 16) for word in words]
        busy = named_registers(base_words)
        for table in (base["initial"], base["expected"]):
            busy |= {int(key[1:]) for key in table
                     if key[0] == "x" and key[1:].isdigit()}
        free = [number for number in CANDIDATES if number not in busy]
        if len(free) < 2:
            raise SystemExit(f"{producer} / {name}: no free registers")
        a, b = free[:2]
        shapes = PREFIXES.get(cls, ALL)
        if cls == "crc":
            shapes = CRC_PREFIXES[used.get(cls, 0)]
            used[cls] = used.get(cls, 0) + 1
        for shape in shapes:
            front = prefix_words(shape, a, b)
            program = tuple(front + base_words)
            if program not in programs:
                programs.append(program)
            shift = 4 * len(front)
            expected = dict(base["expected"])
            pc = int(expected["pc"], 16) if "pc" in expected else CODE_BASE
            expected["pc"] = corpus.hex64(pc + shift)
            for number, value in prefix_effect(shape, a, b).items():
                expected[f"x{number}"] = corpus.hex64(value)
            label = {"1": "one word", "3": "three words",
                     "C": "a branch and a word"}[shape]
            item = {key: value for key, value in base.items()
                    if key not in ("expected", "name", "ordinals", "program",
                                   "retired", "initial")}
            initial = dict(base["initial"])
            for table in (initial, expected):
                if "fpcr" in table:
                    table["fpcr"] = corpus.hex64(
                        int(table["fpcr"], 16) & ~TRAP_ENABLES & MASK64)
            item.update({
                "initial": initial,
                "name": f"{base['name']} ({words[0]}) after {label}",
                "program": programs.index(program), "ordinals": [0, 0],
                "retired": base["retired"] + len(front),
                "expected": dict(sorted(expected.items())),
            })
            items.append(item)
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


def counts(record: dict) -> dict[str, int]:
    return {"cases": len(record["cases"]),
            "faulting_cases": sum(1 for case in record["cases"]
                                  if case["event"] == "memory-fault")}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("dump", type=pathlib.Path)
    parser.add_argument("output", type=pathlib.Path)
    options = parser.parse_args()
    header, kept, accepted = read_dump(options.dump)
    record = build(accepted)
    header["meta"]["lowered_words"] = {
        "script": SITE,
        "sha256": hashlib.sha256(pathlib.Path(__file__).read_bytes())
        .hexdigest(), **counts(record),
    }
    with options.output.open("w", encoding="utf-8") as sink:
        sink.write(json.dumps(header, sort_keys=True) + "\n")
        for line in kept:
            sink.write(line + "\n")
        sink.write(json.dumps(record, sort_keys=True) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
