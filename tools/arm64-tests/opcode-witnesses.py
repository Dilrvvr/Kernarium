#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Sample every A64 allocation and decode partition for the engine comparison."""

import argparse
import csv
import importlib.util
import pathlib
import random
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=pathlib.Path)
    args = parser.parse_args()
    script = pathlib.Path(__file__).with_name("build-unit-corpus.py")
    spec = importlib.util.spec_from_file_location("build_unit_corpus", script)
    builder = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = builder
    spec.loader.exec_module(builder)

    words = {}
    allocations, partitions = 0, 0
    for source in (builder.ALLOCATIONS, builder.PARTITIONS):
        with source.open(encoding="utf-8", newline="") as stream:
            rows = list(csv.DictReader(stream, delimiter="\t"))
        random_bits = random.Random(0xA64)
        for row in rows:
            witness = row.get("binding_encoding")
            if witness is not None:
                allocations += 1
                word = int(witness, 16)
                words.setdefault(word)
                for bit in range(32):
                    words.setdefault(word ^ (1 << bit))
            else:
                partitions += 1

            pattern = builder.Pattern(
                row["architecture_mask"], row["architecture_value"], row["architecture_constraints"]
            )
            free = ~pattern.mask & 0xFFFF_FFFF
            samples = set()
            for fill in (
                0,
                free,
                0xAAAA_AAAA,
                0x5555_5555,
                *(random_bits.getrandbits(32) for _ in range(64)),
            ):
                word = pattern.value | (free & fill)
                if pattern.matches(word):
                    samples.add(word)
                    words.setdefault(word)
                    if len(samples) == 4:
                        break
            if not samples:
                raise SystemExit(f"no witness for {source.name} row {row}")
    for base in (0xD518_0000, 0xD538_0000):  # MSR/MRS, op0=3, Rt=0
        for op1 in (0, 3):
            for register in range(1 << 11):
                words.setdefault(base | op1 << 16 | register << 5)
    words.setdefault(0xC85F_7C20)  # LDXR X0, [X1], with an unaligned address
    with args.output.open("w", encoding="ascii") as stream:
        stream.write(f"{allocations} {partitions} {len(words)}\n")
        stream.writelines(f"{word:08x}\n" for word in words)


if __name__ == "__main__":
    main()
