#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Replace the legacy PAuth records with disabled-address-key cases.

Run on the corpus dump after absent-feature-corpus.py, before
invalid-encoding-corpus.py. PACGA uses the virtual CPU's software mixer
with fixed generic keys. The other expectations follow the A64 operations
with all address keys disabled, including the LDRA writeback constraint.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import sys
import zlib

sys.dont_write_bytecode = True

SITE = "tools/arm64-tests/pauth-disabled-corpus.py"
PREFIX = "arm64-pauth-disabled-"
LEGACY = frozenset(
    "arm64-base-pauth-" + kind
    for kind in (
        "branch",
        "code",
        "load",
        "profile",
        "return",
        "strip",
    )
)
CODE = 0x4F00_0000
DATA = 0x5000_1000
ENTRY = 0x800
MASK64 = (1 << 64) - 1
SVC = 0xD400_0001

WITNESSES = (
    ("PACIA", 0xDAC1_0020),
    ("PACIA XZR SP", 0xDAC1_03FF),
    ("PACIB", 0xDAC1_0420),
    ("PACIB SP", 0xDAC1_07FE),
    ("PACDA", 0xDAC1_0820),
    ("PACDA XZR SP", 0xDAC1_0BFF),
    ("PACDB", 0xDAC1_0C20),
    ("PACDB SP", 0xDAC1_0FFE),
    ("AUTIA", 0xDAC1_1020),
    ("AUTIA XZR SP", 0xDAC1_13FF),
    ("AUTIB", 0xDAC1_1420),
    ("AUTIB SP", 0xDAC1_17FE),
    ("AUTDA", 0xDAC1_1820),
    ("AUTDA XZR SP", 0xDAC1_1BFF),
    ("AUTDB", 0xDAC1_1C20),
    ("AUTDB SP", 0xDAC1_1FFE),
    ("PACIZA", 0xDAC1_23E0),
    ("PACIZA XZR", 0xDAC1_23FF),
    ("PACIZB", 0xDAC1_27E0),
    ("PACDZA", 0xDAC1_2BE0),
    ("PACDZB", 0xDAC1_2FE0),
    ("AUTIZA", 0xDAC1_33E0),
    ("AUTIZA XZR", 0xDAC1_33FF),
    ("AUTIZB", 0xDAC1_37E0),
    ("AUTDZA", 0xDAC1_3BE0),
    ("AUTDZB", 0xDAC1_3FE0),
    ("AUTDZB XZR", 0xDAC1_3FFF),
    ("XPACI", 0xDAC1_43E0),
    ("XPACI XZR", 0xDAC1_43FF),
    ("XPACD", 0xDAC1_47E0),
    ("XPACD XZR", 0xDAC1_47FF),
    ("PACGA", 0x9AC2_3020),
    ("PACGA XZR SP", 0x9ADF_33FF),
    ("BRAA", 0xD71F_0801),
    ("BRAA SP", 0xD71F_0BDF),
    ("BRAB", 0xD71F_0C01),
    ("BLRAA", 0xD73F_0801),
    ("BLRAA SP", 0xD73F_0BDF),
    ("BLRAB", 0xD73F_0C01),
    ("BRAAZ", 0xD61F_081F),
    ("BRAAZ X30", 0xD61F_0BDF),
    ("BRABZ", 0xD61F_0C1F),
    ("BLRAAZ", 0xD63F_081F),
    ("BLRABZ X30", 0xD63F_0FDF),
    ("RETAA", 0xD65F_0BFF),
    ("RETAB", 0xD65F_0FFF),
    ("ERETAA", 0xD69F_0BFF),
    ("ERETAB", 0xD69F_0FFF),
    ("LDRAA", 0xF820_0420),
    ("LDRAA minimum", 0xF860_0420),
    ("LDRAA XZR SP maximum", 0xF83F_F7FF),
    ("LDRAA pre", 0xF820_1C20),
    ("LDRAA pre SP minimum", 0xF860_0FE0),
    ("LDRAB", 0xF8A0_0420),
    ("LDRAB XZR SP maximum", 0xF8BF_F7FF),
    ("LDRAB pre", 0xF8FF_FC20),
    ("XPACLRI", 0xD503_20FF),
    ("PACIA1716", 0xD503_211F),
    ("PACIB1716", 0xD503_215F),
    ("AUTIA1716", 0xD503_219F),
    ("AUTIB1716", 0xD503_21DF),
    ("PACIAZ", 0xD503_231F),
    ("PACIASP", 0xD503_233F),
    ("PACIBZ", 0xD503_235F),
    ("PACIBSP", 0xD503_237F),
    ("AUTIAZ", 0xD503_239F),
    ("AUTIASP", 0xD503_23BF),
    ("AUTIBZ", 0xD503_23DF),
    ("AUTIBSP", 0xD503_23FF),
    ("AUTDA X0 X0", 0xDAC1_1800),
    ("AUTDB X0 X0", 0xDAC1_1C00),
    ("AUTIA X0 X0", 0xDAC1_1000),
    ("AUTIB X0 X0", 0xDAC1_1400),
    ("PACIA X0 X0", 0xDAC1_0000),
    ("PACIB X0 X0", 0xDAC1_0400),
    ("PACDZA X28", 0xDAC1_2BFC),
    ("PACDZB X28", 0xDAC1_2FFC),
    ("BRAA XZR", 0xD71F_0BE7),
    ("BLRAA XZR", 0xD73F_0BE7),
    ("LDRAA X7 X3", 0xF820_1467),
    ("XPACD X3", 0xDAC1_47E3),
)

# Exercise both source fields and the destination independently, including
# guest registers that the A64 JIT keeps in its frame instead of registers.
GENERIC = (
    ("PACGA same operands", 0x9AC0_3000),
    ("PACGA virtual modifier", 0x9ADA_3020),
    ("PACGA virtual source and result", 0x9AC2_3338),
    ("PACGA both virtual", 0x9AD9_3318),
    ("PACGA SP modifier", 0x9ADF_33E3),
)
KEYS = (
    (0x0123_4567_89AB_CDEF, 0xFEDC_BA98_7654_3210),
    (0x1020_4080_0010_2040, 0x1234_0000_4321_FEDC),
)
DATA_VALUE = 0x1122_3344_5566_7788
PAGE = DATA_VALUE.to_bytes(8, "little") * 512
PAGE_DIGEST = hashlib.sha256(PAGE).hexdigest()


def hex64(value: int) -> str:
    return f"0x{value:016x}"


def reg(index: int) -> str:
    return "sp" if index == 31 else f"x{index}"


def record(kind: str) -> dict:
    return {
        "record": PREFIX + kind,
        "producer": PREFIX + kind,
        "site": SITE,
        "profiles": ["4k"],
        "options": [],
        "programs": [],
        "cases": [],
    }


def add(
    rows: dict,
    name: str,
    word: int,
    initial: dict,
    expected: dict,
    *,
    target: int = ENTRY + 4,
    event: str = "system-call",
    fault: tuple[int, str] | None = None,
    memory: bool = False,
    retired: int | None = None,
) -> None:
    words = [[ENTRY, f"{word:08x}"], [target, f"{SVC:08x}"]]
    program = {"entry": ENTRY, "words": words}
    if program not in rows["programs"]:
        rows["programs"].append(program)
    if event == "system-call":
        expected["pc"] = hex64(CODE + target + 4)
    case = {
        "name": name,
        "program": rows["programs"].index(program),
        "event": event,
        "initial": initial,
        "expected": expected,
        "retired": (2 if event == "system-call" else 0) if retired is None else retired,
        "ordinals": [0, 0],
        "invalid_encoding": False,
        "minimization": "full",
        "native": [],
    }
    if fault is not None:
        case["fault"] = {"address": hex64(fault[0]), "access": fault[1]}
    if memory:
        case["memory"] = [
            {
                "address": hex64(DATA),
                "size": len(PAGE),
                "flags": 3,
                "blob": PAGE_DIGEST,
                "expected": [],
                "tags": [],
                "expected_tags": [],
            }
        ]
    rows["cases"].append(case)


def generic_result(n: int, m: int, low: int, high: int) -> int:
    modifier = m ^ high
    rotated = (modifier >> 17) | ((modifier << 47) & MASK64)
    mixed = ((n ^ low) + rotated) & MASK64
    mixed = ((mixed ^ (mixed >> 29)) * 0x9E37_79B9_7F4A_7C15) & MASK64
    return (mixed ^ (mixed >> 27)) & 0xFFFF_FFFF_0000_0000


def generic_cases(rows: dict, name: str, word: int) -> None:
    rd, rn, rm = word & 31, (word >> 5) & 31, (word >> 16) & 31
    inputs = {reg(rm): 0x0D0C_0B0A_0908_0706}
    if rn != 31:
        inputs[reg(rn)] = 0x0122_4566_89AA_CDEE
    for index, (low, high) in enumerate(KEYS):
        result = generic_result(inputs.get(f"x{rn}", 0), inputs[reg(rm)], low, high)
        initial = {key: hex64(value) for key, value in inputs.items()}
        initial.update(pacga_key_low=hex64(low), pacga_key_high=hex64(high))
        add(
            rows, f"{name} key {index}", word, initial, {reg(rd): hex64(result)} if rd != 31 else {}
        )


def strip_cases(rows: dict, name: str, word: int) -> None:
    rd = 30 if name == "XPACLRI" else word & 31
    if rd == 31:
        add(rows, name, word, {}, {})
        return
    for tbi in (False, True):
        for high in (False, True):
            before = 0xA541_8123_4567_89AB | (int(high) << 55)
            # The PAC occupies bits 47..55 when the top byte is a data tag.
            top = 56 if tbi and name.startswith("XPACD") else 64
            pac_mask = ((1 << top) - 1) ^ ((1 << 47) - 1)
            result = (before & ~pac_mask) | (pac_mask if high else 0)
            add(
                rows,
                f"{name} tbi={int(tbi)} high={int(high)}",
                word,
                {reg(rd): hex64(before), "tbi_enabled": hex64(int(tbi))},
                {reg(rd): hex64(result)},
            )


def load_case(rows: dict, name: str, word: int, tagged: bool, mapped: bool) -> None:
    rt, rn = word & 31, (word >> 5) & 31
    displacement = (((word >> 12) & 511) - (512 if word & (1 << 22) else 0)) * 8
    address = DATA + (displacement & 15)
    tag = 0xB300_0000_0000_0000 if tagged else 0
    initial = {reg(rn): hex64((address - displacement) | tag), "tbi_enabled": hex64(int(tagged))}
    if not mapped:
        add(rows, name, word, initial, {}, event="memory-fault", fault=(address, "read"))
        return
    expected = {reg(rt): hex64(DATA_VALUE)} if rt != 31 else {}
    if word & (1 << 11) and (rn == 31 or rn != rt):
        expected[reg(rn)] = hex64(address | tag)
    add(rows, name, word, initial, expected, memory=True)


def build() -> list[dict]:
    records = {
        kind: record(kind) for kind in ("data", "generic", "strip", "branch", "return", "load")
    }
    for name, word in (*WITNESSES, *GENERIC):
        if name.startswith("PACGA"):
            generic_cases(records["generic"], name, word)
        elif name.startswith("XPAC"):
            strip_cases(records["strip"], name, word)
        elif name.startswith("LDR"):
            for tagged in (False, True):
                for mapped in (False, True):
                    load_case(
                        records["load"],
                        f"{name} tbi={int(tagged)} mapped={int(mapped)}",
                        word,
                        tagged,
                        mapped,
                    )
        elif name.startswith("ERET"):
            add(records["return"], name, word, {}, {}, event="illegal-instruction")
        elif name.startswith(("BR", "BLR", "RET")):
            return_form = name.startswith("RET")
            rn = 30 if return_form else (word >> 5) & 31
            target = ENTRY + 16
            link = {"x30": hex64(CODE + ENTRY + 4)} if name.startswith("BLR") else {}
            if rn == 31:
                add(
                    records["branch"],
                    name,
                    word,
                    {},
                    {**link, "pc": hex64(0)},
                    event="memory-fault",
                    fault=(0, "execute"),
                    retired=1,
                )
            else:
                add(
                    records["return" if return_form else "branch"],
                    name,
                    word,
                    {reg(rn): hex64(CODE + target)},
                    link,
                    target=target,
                )
        else:
            add(records["data"], name, word, {}, {})
    # The pre-index overlap rule suppresses the writeback, keeping the
    # loaded value. The largest negative displacement also exercises SP's
    # shifted-immediate writeback in v2.
    for word, name in (
        (0xF820_1C21, "LDRAA base overlap"),
        (0xF8E0_0FE0, "LDRAB SP negative limit"),
    ):
        load_case(records["load"], name, word, True, True)

    for name, word in (
        ("PACIZA reserved Rn", 0xDAC1_2000),
        ("XPACI reserved Rn", 0xDAC1_4000),
        ("BRAAZ reserved Rm", 0xD61F_0800),
    ):
        add(records["data"], name, word, {}, {}, event="illegal-instruction")
        records["data"]["cases"][-1]["invalid_encoding"] = True
    return list(records.values())


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("dump", type=pathlib.Path)
    parser.add_argument("output", type=pathlib.Path)
    options = parser.parse_args()
    records = build()
    with (
        options.dump.open(encoding="utf-8") as source,
        options.output.open(
            "w",
            encoding="utf-8",
        ) as out,
    ):
        header = json.loads(source.readline())
        header["meta"]["pauth_disabled"] = {
            "script": SITE,
            "sha256": hashlib.sha256(pathlib.Path(__file__).read_bytes()).hexdigest(),
        }
        out.write(json.dumps(header, sort_keys=True) + "\n")
        have_page = False
        for line in source:
            if line.startswith('{"cases"'):
                producer = json.loads(line)["producer"]
                if (
                    producer in LEGACY
                    or producer.startswith(PREFIX)
                    or producer == "arm64-absent-pauth"
                ):
                    continue
            have_page |= line.startswith(f'{{"blob": "{PAGE_DIGEST}"')
            out.write(line)
        if not have_page:
            out.write(
                json.dumps(
                    {"blob": PAGE_DIGEST, "zlib": zlib.compress(PAGE, 9).hex()}, sort_keys=True
                )
                + "\n"
            )
        for rows in records:
            out.write(json.dumps(rows, sort_keys=True) + "\n")
    print(f"wrote {sum(len(rows['cases']) for rows in records)} disabled-key PAuth cases")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
