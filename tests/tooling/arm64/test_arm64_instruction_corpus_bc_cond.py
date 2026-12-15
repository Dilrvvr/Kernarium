#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the A64 instruction corpus's BC.cond records.

tools/arm64-tests/bc-cond-corpus.py writes the cases of FEAT_HBC's BC.cond,
the B.cond encoding with bit 4 set, which both engines run as the B.cond it
is. This test re-derives the contract from the current script and
hand-written values:

- provenance.json names the script and its case counts;
- the one arm64-bc-cond record is the script's;
- every BC.cond word has bit 4 set, and the direct cases hold each of the 16
  condition codes at each of the 16 NZCV values, forward and backward, taken
  exactly where the hand-written truth table says it holds;
- an arm's register and the PC show the arm taken, and the branch itself
  changes nothing else;
- every other family is present: fused and unfused compare pairs, chained
  blocks, loops, block boundaries, self branches, the displacement extremes
  and the exclusive loop; and
- no case needs a host feature natively, because the engines run BC.cond on
  every host.

build-unit-corpus.py --check already refuses a pack whose recorded script
hash is stale.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import hashlib
import importlib.util
import pathlib
import re
import sys

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
GENERATOR = REPOSITORY / "tools" / "arm64-tests" / "bc-cond-corpus.py"
CODE_BASE = 0x4F00_0000
ENTRY = 0x800
CONDITIONS = (
    "eq",
    "ne",
    "hs",
    "lo",
    "mi",
    "pl",
    "vs",
    "vc",
    "hi",
    "ls",
    "ge",
    "lt",
    "gt",
    "le",
    "al",
    "nv",
)
# Where each condition holds: one character for each NZCV value 0 to 15, with
# N in bit 3, Z in bit 2, C in bit 1 and V in bit 0.
HOLDS = {
    "eq": "0000111100001111",
    "ne": "1111000011110000",
    "hs": "0011001100110011",
    "lo": "1100110011001100",
    "mi": "0000000011111111",
    "pl": "1111111100000000",
    "vs": "0101010101010101",
    "vc": "1010101010101010",
    "hi": "0011000000110000",
    "ls": "1100111111001111",
    "ge": "1010101001010101",
    "lt": "0101010110101010",
    "gt": "1010000001010000",
    "le": "0101111110101111",
    "al": "1111111111111111",
    "nv": "1111111111111111",
}
FALL, TAKE = 0x1111, 0x2222
SVC = 0xD400_0001
FAMILIES = (
    ("direct", re.compile(r"^bc\.\w+ (forward|backward) nzcv=")),
    ("fused", re.compile(r"^cmp [xw]3, (#imm|[xw]4) ; bc\.")),
    ("cmp sp", re.compile(r"^cmp sp, #imm ; bc\.")),
    ("subs", re.compile(r"^subs x5, x3, x4 ; bc\.")),
    ("chained", re.compile(r"^b ; bc\.")),
    ("tree", re.compile(r"^bc\.\w+ bc\.\w+ bc\.\w+ tree ")),
    ("loop", re.compile(r"^(sub ; cmp ; bc\.ne|subs ; bc\.ne) loop of ")),
    ("boundary", re.compile(r"^\d+ nop ; bc\.ne ")),
    ("page end", re.compile(r"^bc\.ne at the end of the page ")),
    ("self", re.compile(r"^bc\.\w+ \.\+0 ")),
    ("extreme", re.compile(r"^bc\.\w+ [+-]0x[0-9a-f]+ (forward|backward) ")),
    ("exclusive", re.compile(r"^bc\.ne ldx?a?r/st[lx]*r [xw] ")),
)


def load_generator():
    spec = importlib.util.spec_from_file_location("bc_cond_corpus", GENERATOR)
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def without_invalid_bits(item: dict) -> dict:
    return dict(
        item,
        cases=[
            {key: value for key, value in case.items() if key != "invalid_encoding"}
            for case in item["cases"]
        ],
    )


def branch_words(record: dict) -> list[int]:
    words = []
    for program in record["programs"]:
        for _offset, word in program["words"]:
            value = int(word, 16)
            if value & 0xFF00_0000 == 0x5400_0000:
                words.append(value)
    return words


def check_direct(record: dict, case: dict, match: re.Match) -> None:
    name = case["name"]
    parts = name.split()
    condition = CONDITIONS.index(parts[0][3:])
    forward = parts[1] == "forward"
    nzcv = int(parts[2].split("=")[1], 2)
    program = record["programs"][case["program"]]
    words = {offset: int(word, 16) for offset, word in program["words"]}
    # BC.cond, three words on or two words back, as written out here.
    expected_word = 0x5400_0010 | condition | ((3 if forward else -2) & 0x7FFFF) << 5
    if words[program["entry"]] != expected_word:
        raise SystemExit(f"{name}: the word is not {expected_word:08x}")
    holds = HOLDS[CONDITIONS[condition]][nzcv] == "1"
    if (parts[-1] == "taken" and parts[-2] != "not") != holds:
        raise SystemExit(f"{name}: not as the truth table has it")
    initial = case["initial"]
    if int(initial.get("nzcv", "0x0"), 16) != nzcv << 28 or set(initial) - {"nzcv"}:
        raise SystemExit(f"{name}: the initial state is not just NZCV")
    if (
        case["event"] != "system-call"
        or case["retired"] != 3
        or case["native"]
        or case["invalid_encoding"]
    ):
        raise SystemExit(f"{name}: not a plain three-instruction case")
    expected = case["expected"]
    if holds:
        pc = ENTRY + (20 if forward else 0)
        marker = ("x2", TAKE)
    else:
        pc = ENTRY + 12
        marker = ("x1", FALL)
    if (
        set(expected) != {"pc", marker[0]}
        or int(expected["pc"], 16) != CODE_BASE + pc
        or int(expected[marker[0]], 16) != marker[1]
    ):
        raise SystemExit(f"{name}: the arm taken does not show in the state")


def main() -> int:
    gen = load_generator()
    builder = gen.corpus
    corpus, _tokens = builder.decode_pack(pathlib.Path(sys.argv[1]).read_bytes())
    ours = list(builder.dump_records(corpus, [gen.PRODUCER]))
    if len(ours) != 1:
        raise SystemExit(f"{len(ours)} arm64-bc-cond records, expected one")
    record = ours[0]
    meta = corpus.meta.get("bc_cond", {})
    if without_invalid_bits(record) != without_invalid_bits(gen.build()[0]):
        raise SystemExit(f"{record['record']}: not the script's record")
    if (
        meta.get("script") != gen.SITE
        or any(meta.get(key) != value for key, value in gen.counts().items())
        or meta.get("sha256") != hashlib.sha256(GENERATOR.read_bytes()).hexdigest()
    ):
        raise SystemExit("provenance.json describes another script")
    if record["options"] != [] or record["profiles"] != ["4k"]:
        raise SystemExit(f"{record['record']}: not an optionless 4 KiB record")
    # The encodings: BC.EQ and BC.NV with displacement 0, as written out here.
    if gen.bc(0, 0) != 0x5400_0010 or gen.bc(15, 0) != 0x5400_001F or gen.bc(1, -2) != 0x54FF_FFD1:
        raise SystemExit("bc() builds another word")
    words = branch_words(record)
    if not words or any(word & 0x10 == 0 for word in words):
        raise SystemExit("a branch word of the record is a plain B.cond")
    families = {name: [] for name, _pattern in FAMILIES}
    seen = set()
    for case in record["cases"]:
        name = case["name"]
        if name in seen:
            raise SystemExit(f"{name}: two cases share a name")
        seen.add(name)
        if case["native"]:
            raise SystemExit(f"{name}: needs a host feature natively")
        for family, pattern in FAMILIES:
            match = pattern.match(name)
            if match:
                families[family].append(case)
                if family == "direct":
                    check_direct(record, case, match)
                break
        else:
            raise SystemExit(f"{name}: in no family")
    direct = {
        (case["name"].split()[0], case["name"].split()[1], case["name"].split()[2])
        for case in families["direct"]
    }
    wanted = {
        (f"bc.{condition}", direction, f"nzcv={nzcv:04b}")
        for condition in CONDITIONS
        for direction in ("forward", "backward")
        for nzcv in range(16)
    }
    if direct != wanted:
        raise SystemExit("the direct cases do not cover every condition, direction and NZCV value")
    for family, cases in families.items():
        if not cases:
            raise SystemExit(f"no {family} cases")
    # Taken and not taken cases of every family that branches on a flag.
    for family in ("direct", "fused", "chained", "loop", "boundary", "self"):
        outcomes = {
            " not taken" in case["name"]
            for case in families[family]
            if "loop of" not in case["name"]
        }
        if family != "loop" and outcomes != {True, False}:
            raise SystemExit(f"{family}: only one outcome")
    # A self branch that holds never leaves it: the runner's budget ends it.
    for case in families["self"]:
        looping = case["event"] == "instruction-budget"
        if looping != (not case["name"].endswith("not taken")) or (
            looping and case["retired"] is not None
        ):
            raise SystemExit(f"{case['name']}: not as a self branch is")
    # The page's last word, not taken, falls into a page nothing maps.
    ends = {case["name"]: case for case in families["page end"]}
    fault = ends["bc.ne at the end of the page not taken"]
    if (
        fault["event"] != "memory-fault"
        or fault["retired"] != 1
        or int(fault["fault"]["address"], 16) != CODE_BASE + 0x1000
        or fault["fault"]["access"] != "execute"
    ):
        raise SystemExit("the page end does not fault at the next page")
    # The 19-bit displacement's extremes: 1 MiB forward and back.
    reached = {
        int(case["expected"]["pc"], 16) - 4 - CODE_BASE - ENTRY for case in families["extreme"]
    }
    if reached != {0x3FFFF * 4, -0x40000 * 4}:
        raise SystemExit("the displacement extremes are not both reached")
    # The exclusive loop: the X and W forms, each way.
    if len(families["exclusive"]) != 4:
        raise SystemExit("the exclusive loop is not four cases")
    print(f"BC.cond records: {len(record['cases'])} cases")
    return 0


if __name__ == "__main__":
    sys.exit(main())
