#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the A64 instruction corpus's long-reservation exclusive records.

tools/arm64-tests/exclusive-lifetime-corpus.py writes the cases of retry loops
whose load-exclusive and store-exclusive have branches or a call between them,
and of a reservation the guest abandons before a pair of its own. This test
re-derives the contract from the current script and hand-written values:

- provenance.json names the script and its case counts;
- the one arm64-exclusive-lifetime record is the script's;
- the programs are the words written out here: ten branches to the next word
  between the pair, a call whose callee is six such branches and a return, and
  an abandoned load-exclusive followed by ten branches and a pair on a second
  location, each retrying on the store-exclusive's status;
- the pair that completes writes zero to its status register, the call leaves
  its return address in x30, and a W form loads and stores the low four bytes
  of its location only, the abandoned location staying as it was; and
- a pass retires the instructions written out here and a retried pass the
  loop's own.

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
GENERATOR = REPOSITORY / "tools" / "arm64-tests" / "exclusive-lifetime-corpus.py"
CODE_BASE = 0x4F00_0000
DATA = 0x5100_0000
OFFSET = 0x100
OFFSET_B = 0x140

HOP = 0x1400_0001  # b pc + 4
RET = 0xD65F_03C0
CLREX = 0xD503_3F5F
SVC = 0xD400_0001
CBNZ_W5_BACK_12 = 0x35FF_FE85  # cbnz w5, pc - 48
CBNZ_W5_BACK_3 = 0x35FF_FFA5  # cbnz w5, pc - 12
CBNZ_W5_BACK_2 = 0x35FF_FFC5  # cbnz w5, pc - 8
BL_FORWARD_5 = 0x9400_0005  # bl pc + 20

LOCATION = 0x1122_3344_5566_7788
LOCATION_B = 0x0102_0304_0506_0708
STORED = 0xAABB_CCDD_1122_3344

# Form: (ldxr x3, [x1], stxr w5, x2, [x1], ldxr x6, [x7], stxr w5, x2, [x7],
# wide).
FORMS = {
    "ldxr/stxr x": (0xC85F_7C23, 0xC805_7C22, 0xC85F_7CE6, 0xC805_7CE2, True),
    "ldaxr/stlxr w": (0x885F_FC23, 0x8805_FC22, 0x885F_FCE6, 0x8805_FCE2,
                      False),
}
CHAIN = "branch chain between load and store"
CALL = "call between load and store"
ABANDON = "abandoned reservation"


def load_generator():
    spec = importlib.util.spec_from_file_location("exclusive_lifetime_corpus",
                                                  GENERATOR)
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def page() -> bytes:
    data = bytearray((7 * index + 1) & 0xFF for index in range(4096))
    data[OFFSET:OFFSET + 8] = LOCATION.to_bytes(8, "little")
    data[OFFSET_B:OFFSET_B + 8] = LOCATION_B.to_bytes(8, "little")
    return bytes(data)


def without_invalid_bits(item: dict) -> dict:
    return dict(item, cases=[{key: value for key, value in case.items()
                              if key != "invalid_encoding"}
                             for case in item["cases"]])


def program_words(shape: str, load: int, store: int, load_b: int,
                  store_b: int) -> list[int]:
    if shape == CHAIN:
        return [load, *[HOP] * 10, store, CBNZ_W5_BACK_12, CLREX, SVC]
    if shape == CALL:
        return [load, BL_FORWARD_5, store, CBNZ_W5_BACK_3, CLREX, SVC,
                *[HOP] * 6, RET]
    return [load, *[HOP] * 10, load_b, store_b, CBNZ_W5_BACK_2, CLREX, SVC]


def check_record(gen, record: dict, meta: dict) -> int:
    if without_invalid_bits(record) != without_invalid_bits(gen.build()):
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
    if [program["entry"] for program in record["programs"]] != [0] * 6:
        raise SystemExit("a program does not start at its first word")
    seen = set()
    for case in record["cases"]:
        name = case["name"]
        form = next(known for known in FORMS if name.startswith(known + " "))
        shape = name[len(form) + 1:]
        seen.add((form, shape))
        load, store, load_b, store_b, wide = FORMS[form]
        if programs[case["program"]] != program_words(
                shape, load, store, load_b, store_b):
            raise SystemExit(f"{name}: an unexpected program")
        if case["event"] != "system-call" or "fault" in case or \
                case["invalid_encoding"] or case["native"]:
            raise SystemExit(f"{name}: not a plain system-call case")
        # A pass of the whole program, and a retried pass of the loop.
        retired = {CHAIN: (15, 13), CALL: (13, 11), ABANDON: (16, 3)}[shape]
        if case["retired"] != {"minimum": retired[0], "step": retired[1],
                               "maximum": None}:
            raise SystemExit(f"{name}: not the instructions of a pass and "
                             "of a retried pass")
        if case["initial"] != {"x1": f"{DATA + OFFSET:#018x}",
                               "x2": f"{STORED:#018x}",
                               "x7": f"{DATA + OFFSET_B:#018x}"}:
            raise SystemExit(f"{name}: unexpected initial registers")
        mask = 0xFFFF_FFFF_FFFF_FFFF if wide else 0xFFFF_FFFF
        end = CODE_BASE + 4 * {CHAIN: 15, CALL: 6, ABANDON: 16}[shape]
        want = {"x3": f"{LOCATION & mask:#018x}", "x5": f"{0:#018x}",
                "pc": f"{end:#018x}"}
        if shape == CALL:
            want["x30"] = f"{CODE_BASE + 8:#018x}"
        if shape == ABANDON:
            want["x6"] = f"{LOCATION_B & mask:#018x}"
        if case["expected"] != want:
            raise SystemExit(f"{name}: unexpected final state")
        # The pair that completes stores the value; a W form changes its four
        # low bytes only; the abandoned location is not written.
        count = 8 if wide else 4
        run = [OFFSET_B if shape == ABANDON else OFFSET,
               (STORED & ((1 << 8 * count) - 1)).to_bytes(
                   count, "little").hex()]
        region = case["memory"]
        if len(region) != 1 or region[0]["address"] != f"{DATA:#018x}" or \
                region[0]["size"] != 4096 or region[0]["flags"] != 0x13 or \
                region[0]["blob"] != hashlib.sha256(page()).hexdigest() \
                or region[0]["expected"] != [run]:
            raise SystemExit(f"{name}: unexpected memory")
    if len(seen) != 6 or len(record["cases"]) != 6:
        raise SystemExit("a form lacks a shape")
    return len(record["cases"])


def main() -> int:
    gen = load_generator()
    builder = gen.corpus
    corpus, _tokens = builder.decode_pack(pathlib.Path(sys.argv[1]).read_bytes())
    ours = list(builder.dump_records(corpus, [gen.PRODUCER]))
    if len(ours) != 1:
        raise SystemExit(f"{len(ours)} arm64-exclusive-lifetime records, "
                         "expected one")
    cases = check_record(gen, ours[0],
                         corpus.meta.get("exclusive_lifetime", {}))
    print(f"long-reservation exclusive records: {cases} cases")
    return 0


if __name__ == "__main__":
    sys.exit(main())
