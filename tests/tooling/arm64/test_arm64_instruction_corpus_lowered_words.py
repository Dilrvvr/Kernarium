#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the A64 instruction corpus's mid-unit cases of the lowered words.

tools/arm64-tests/lowered-words-corpus.py writes, for SVC, BRK, CRC32, IC IVAU,
DC CVAU, CVAC and CIVAC, MRS and MSR of NZCV and the FEAT_MOPS sequences, an
accepted case of the word with other words in front of it. This test
re-derives each case from the accepted one with an interpreter written out
here:

- provenance.json names the script and its case counts;
- the record is the one arm64-lowered-words record, optionless and 4 KiB;
- the words in front of the accepted program are an ADD, three words of
  arithmetic or a CBZ that is not taken and an ADD, over two registers that
  neither the accepted words nor its state name;
- the case is the accepted case in everything but its name, its retired count
  (more by the words in front), its PC (further by their length), the
  registers the words in front change, which are the only registers it adds to
  the expectation, and FPCR's trap enables, which are clear in its state; and
- every class of word has cases, and the sequences' faulting cases are there.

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
GENERATOR = REPOSITORY / "tools" / "arm64-tests" / "lowered-words-corpus.py"
CODE_BASE = 0x4F00_0000
MASK64 = (1 << 64) - 1
FRONT = {" after one word": 1, " after three words": 3, " after a branch and a word": 2}


def load_generator():
    spec = importlib.util.spec_from_file_location("lowered_words_corpus", GENERATOR)
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def signed(value: int, bits: int) -> int:
    return value - (1 << bits) if value >> (bits - 1) else value


def interpret(front: list[int], registers: list[int]) -> int:
    """Run the words in front of the accepted program; returns the words it
    retired. `registers` is updated."""
    index = 0
    retired = 0
    while index < len(front):
        word = front[index]
        rd, rn = word & 31, (word >> 5) & 31
        imm = (word >> 10) & 0xFFF
        retired += 1
        index += 1
        if word & 0xFFC0_0000 == 0x9100_0000:  # add xd, xn, #imm
            registers[rd] = (registers[rn] + imm) & MASK64
        elif word & 0xFFC0_0000 == 0xD100_0000:  # sub xd, xn, #imm
            registers[rd] = (registers[rn] - imm) & MASK64
        elif word & 0xFF00_0000 == 0xB400_0000:  # cbz xt, label
            if registers[rd] == 0:
                index += signed((word >> 5) & 0x7FFFF, 19) - 1
        else:
            raise SystemExit(f"{word:08x} is not a word in front of a case")
    return retired


def untrapped(table: dict) -> dict:
    """The state or expectation with FPCR's trap enables cleared."""
    table = dict(table)
    if "fpcr" in table:
        table["fpcr"] = f"0x{int(table['fpcr'], 16) & ~0x9F00 & MASK64:016x}"
    return table


def fields(words: list[int]) -> set[int]:
    return {word >> shift & 31 for word in words for shift in (0, 5, 10, 16)}


def registers_named(table: dict) -> set[int]:
    return {int(key[1:]) for key in table if key[0] == "x" and key[1:].isdigit()}


def accepted_cases(builder, corpus, producers):
    """Every accepted case of the producers, with its program's words."""
    for record in builder.dump_records(corpus, producers):
        programs = [
            [int(word, 16) for _offset, word in program["words"]] for program in record["programs"]
        ]
        for case in record["cases"]:
            yield programs[case["program"]], case


def check_case(name: str, words: list[int], case: dict, accepted: list, fill) -> str:
    suffix = next((text for text in FRONT if name.endswith(text)), None)
    if suffix is None:
        raise SystemExit(f"{name}: the name does not say what is in front")
    count = FRONT[suffix]
    front, base_words = words[:count], words[count:]
    registers = list(fill)
    for key in case["initial"]:
        if key[0] == "x" and key[1:].isdigit():
            registers[int(key[1:])] = int(case["initial"][key], 16)
    before = list(registers)
    retired = interpret(front, registers)
    if retired != count:
        raise SystemExit(f"{name}: a branch of the words in front is taken")
    changed = {
        number: registers[number] for number in range(31) if registers[number] != before[number]
    }
    if len(changed) != (2 if count == 3 else 1):
        raise SystemExit(f"{name}: the words in front change {len(changed)} registers")
    shift = 4 * count
    base_name = name[: name.index(" (")]
    matches = []
    for accepted_words, base in accepted:
        if base["name"] != base_name or accepted_words != base_words:
            continue
        named = (
            fields(base_words)
            | registers_named(base["initial"])
            | registers_named(base["expected"])
        )
        if set(changed) & named:
            continue
        expected = untrapped(base["expected"])
        pc = int(expected["pc"], 16) if "pc" in expected else CODE_BASE
        expected["pc"] = f"0x{pc + shift:016x}"
        for number, value in changed.items():
            expected[f"x{number}"] = f"0x{value:016x}"
        wanted = {
            key: value
            for key, value in base.items()
            if key not in ("name", "ordinals", "program", "retired", "expected", "initial")
        }
        wanted["initial"] = untrapped(base["initial"])
        got = {
            key: value
            for key, value in case.items()
            if key not in ("name", "ordinals", "program", "retired", "expected")
        }
        if (
            wanted == got
            and case["expected"] == dict(sorted(expected.items()))
            and case["retired"] == base["retired"] + count
        ):
            matches.append(base)
    if not matches:
        raise SystemExit(f"{name}: no accepted case is its base with {count} words in front")
    return suffix


def word_class(word: int) -> str | None:
    if word & 0xFFE0_001F == 0xD400_0001:
        return "svc"
    if word & 0xFFE0_001F == 0xD420_0000:
        return "brk"
    if word & 0x7FE0_E000 == 0x1AC0_4000:
        return "crc32"
    if word & 0xFFFF_FFE0 == 0xD50B_7520:
        return "ic ivau"
    if word & 0xFFFF_FFE0 in (0xD50B_7A20, 0xD50B_7B20, 0xD50B_7E20):
        return "dc"
    if word & 0xFFFF_FFE0 in (0xD53B_4200, 0xD51B_4200):
        return "nzcv"
    if (word >> 24) & 0x3B == 0x19:
        return "mops"
    return None


def main() -> int:
    gen = load_generator()
    builder = gen.corpus
    corpus, _tokens = builder.decode_pack(pathlib.Path(sys.argv[1]).read_bytes())
    ours = list(builder.dump_records(corpus, [gen.PRODUCER]))
    if len(ours) != 1:
        raise SystemExit(f"{len(ours)} arm64-lowered-words records, expected one")
    record = ours[0]
    meta = corpus.meta.get("lowered_words", {})
    if (
        meta.get("script") != gen.SITE
        or meta.get("sha256") != hashlib.sha256(GENERATOR.read_bytes()).hexdigest()
        or meta.get("cases") != len(record["cases"])
        or meta.get("faulting_cases")
        != sum(1 for case in record["cases"] if case["event"] == "memory-fault")
    ):
        raise SystemExit("provenance.json describes another script")
    if (
        record["options"] != []
        or record["profiles"] != ["4k"]
        or record["record"] != f"{gen.PRODUCER}/4k"
    ):
        raise SystemExit(f"{record['record']}: not an optionless 4 KiB record")
    producers = sorted({producer for _cls, producer, _name, _words in gen.BASES})
    accepted = list(accepted_cases(builder, corpus, producers))
    programs = [
        [int(word, 16) for _offset, word in program["words"]] for program in record["programs"]
    ]
    classes: dict[str, int] = {}
    names = set()
    for case in record["cases"]:
        name = case["name"]
        names.add(name)
        words = programs[case["program"]]
        check_case(name, words, case, accepted, gen.corpus.FILL_REGISTERS)
        front = next(count for text, count in FRONT.items() if name.endswith(text))
        klass = word_class(words[front])
        if klass is None:
            raise SystemExit(f"{name}: not a word of a lowered class")
        classes[klass] = classes.get(klass, 0) + 1
    if len(names) != len(record["cases"]):
        raise SystemExit("two cases share a name")
    if set(classes) != {"svc", "brk", "crc32", "ic ivau", "dc", "nzcv", "mops"}:
        raise SystemExit(f"classes without cases: {sorted(classes)}")
    if meta["faulting_cases"] < 3:
        raise SystemExit("the sequences' faulting cases are missing")
    print(f"lowered-word records: {len(record['cases'])} cases of {len(classes)} classes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
