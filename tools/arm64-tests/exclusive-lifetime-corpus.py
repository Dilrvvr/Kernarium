#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Author the long-reservation exclusive cases of the A64 instruction corpus.

usage: exclusive-lifetime-corpus.py DUMP OUTPUT

A load-exclusive and its store-exclusive may have any number of instructions
and branches between them, and a call and a return are instructions like any
other, so a guest may complete a pair that is longer than the monitor of an
engine that bounds how long it keeps one open. A reservation the guest
abandons (the store-exclusive never comes) is the other half: the guest goes
on with a pair of its own elsewhere. The three shapes, each a retry loop on
the store-exclusive's status, with a branch to the next word as a hop:

    chain:   top: ldxr x3, [x1]; hop * 10; stxr w5, x2, [x1];
             cbnz w5, top; clrex; svc
    call:    top: ldxr x3, [x1]; bl sub; stxr w5, x2, [x1]; cbnz w5, top;
             clrex; svc; sub: hop * 6; ret
    abandon: ldxr x3, [x1]; hop * 10; again: ldxr x6, [x7];
             stxr w5, x2, [x7]; cbnz w5, again; clrex; svc

A hop ends a block, so the executor of an engine that runs one block at a time
returns to its loop between the hops: the store-exclusive of the chain and
the call comes after more dispatches than such an engine may keep a
reservation open for. The runner's instruction limit keeps every case short of
an instruction bound.

An engine may fail a store-exclusive without a cause the architecture names, so
a pass that was cut retires one more pass of the loop, and every case accepts
any number of them. What no engine may do is fail the same pair forever: a
loop whose pair is longer than the engine's bound must still complete, which
the runner's instruction limit checks. The `abandon` pair is what an engine
that ends an old reservation sees; the first location stays as it was.

The cases are the X form and the W form with acquire/release, each in the
three shapes. The expectation is the architecture's: a store-exclusive writes
zero to its status on success, the call leaves its return address in x30, and
a W form loads and stores the low four bytes of its location only.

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

SITE = "tools/arm64-tests/exclusive-lifetime-corpus.py"
PRODUCER = "arm64-exclusive-lifetime"
PAGE = 4096
# The writable page holding the two locations, and their offsets in it.
DATA = 0x5100_0000
OFFSET = 0x100
OFFSET_B = 0x140
READ_WRITE_FLAGS = 0x13
SVC = 0xD400_0001
CLREX = 0xD503_3F5F
HOP = 0x1400_0001  # b pc + 4
RET = 0xD65F_03C0
CHAIN_HOPS = 10
CALLED_HOPS = 6
ABANDONED_HOPS = 10

# The locations' contents and the value the pair stores; distinct in every
# byte so that a wrong width or address shows.
LOCATION = 0x1122_3344_5566_7788
LOCATION_B = 0x0102_0304_0506_0708
STORED = 0xAABB_CCDD_1122_3344
MASK64 = (1 << 64) - 1


def cbnz_w5(here: int, target: int) -> int:
    """cbnz w5, target, written at word index `here`."""
    return 0x3500_0005 | (((target - here) & 0x7FFFF) << 5)


def bl(here: int, target: int) -> int:
    """bl target, written at word index `here`."""
    return 0x9400_0000 | ((target - here) & 0x3FF_FFFF)


@dataclasses.dataclass(frozen=True)
class Form:
    name: str
    wide: bool  # the 64-bit form
    load: int  # ldxr x3, [x1]
    store: int  # stxr w5, x2, [x1]
    load_b: int  # ldxr x6, [x7]
    store_b: int  # stxr w5, x2, [x7]


FORMS = (
    Form("ldxr/stxr x", True, 0xC85F_7C23, 0xC805_7C22, 0xC85F_7CE6,
         0xC805_7CE2),
    Form("ldaxr/stlxr w", False, 0x885F_FC23, 0x8805_FC22, 0x885F_FCE6,
         0x8805_FCE2),
)


@dataclasses.dataclass(frozen=True)
class Shape:
    name: str
    words: tuple[int, ...]
    # The instructions of a pass that ends at the first SVC, and of each
    # retried pass before it.
    retired: int
    retried: int
    exit: int  # word index of the SVC
    link: int | None  # x30 after the call, a word index
    pair_b: bool  # the pair that completes is on the second location


def chain_words(form: Form) -> tuple[int, ...]:
    store = 1 + CHAIN_HOPS
    return (form.load, *(HOP,) * CHAIN_HOPS, form.store,
            cbnz_w5(store + 1, 0), CLREX, SVC)


def call_words(form: Form) -> tuple[int, ...]:
    sub = 6
    return (form.load, bl(1, sub), form.store, cbnz_w5(3, 0), CLREX, SVC,
            *(HOP,) * CALLED_HOPS, RET)


def abandon_words(form: Form) -> tuple[int, ...]:
    again = 1 + ABANDONED_HOPS
    return (form.load, *(HOP,) * ABANDONED_HOPS, form.load_b, form.store_b,
            cbnz_w5(again + 2, again), CLREX, SVC)


def shapes(form: Form) -> tuple[Shape, ...]:
    return (
        Shape("branch chain between load and store", chain_words(form),
              CHAIN_HOPS + 5, CHAIN_HOPS + 3, CHAIN_HOPS + 4, None, False),
        Shape("call between load and store", call_words(form),
              CALLED_HOPS + 7, CALLED_HOPS + 5, 5, 2, False),
        Shape("abandoned reservation", abandon_words(form),
              ABANDONED_HOPS + 6, 3, ABANDONED_HOPS + 5, None, True),
    )


def page_with(first: int, second: int) -> bytes:
    """The page: a pattern everywhere, the locations' eight bytes at OFFSET
    and OFFSET_B."""
    data = bytearray((7 * index + 1) & 0xFF for index in range(PAGE))
    data[OFFSET:OFFSET + 8] = first.to_bytes(8, "little")
    data[OFFSET_B:OFFSET_B + 8] = second.to_bytes(8, "little")
    return bytes(data)


def digest_of(first: int, second: int) -> str:
    return hashlib.sha256(page_with(first, second)).hexdigest()


def case_item(form: Form, shape: Shape, program: int) -> dict:
    bits = 64 if form.wide else 32
    mask = (1 << bits) - 1
    loaded = LOCATION & mask
    loaded_b = LOCATION_B & mask
    initial = {
        "x1": corpus.hex64(DATA + OFFSET),
        "x2": corpus.hex64(STORED),
        "x7": corpus.hex64(DATA + OFFSET_B),
    }
    stored = (LOCATION & ~mask & MASK64) | (STORED & mask)
    stored_b = (LOCATION_B & ~mask & MASK64) | (STORED & mask)
    # The pair that completes stores; the abandoned location stays as it was.
    if shape.pair_b:
        final = page_with(LOCATION, stored_b)
    else:
        final = page_with(stored, LOCATION_B)
    expected = {
        "x3": corpus.hex64(loaded),
        "x5": corpus.hex64(0),
        "pc": corpus.hex64(corpus.CODE_BASE + 4 * (shape.exit + 1)),
    }
    if shape.pair_b:
        expected["x6"] = corpus.hex64(loaded_b)
    if shape.link is not None:
        expected["x30"] = corpus.hex64(corpus.CODE_BASE + 4 * shape.link)
    runs = corpus.runs_between(page_with(LOCATION, LOCATION_B), final)
    return {
        "name": f"{form.name} {shape.name}", "program": program,
        "event": "system-call", "ordinals": [0, 0],
        "invalid_encoding": False, "minimization": "full", "native": [],
        "initial": initial, "expected": expected,
        "retired": {"minimum": shape.retired, "step": shape.retried,
                    "maximum": None},
        "memory": [{
            "address": corpus.hex64(DATA), "size": PAGE,
            "flags": READ_WRITE_FLAGS,
            "blob": digest_of(LOCATION, LOCATION_B),
            "expected": [[offset, data.hex()] for offset, data in runs],
            "tags": [], "expected_tags": []}],
    }


@functools.cache
def build() -> dict:
    """The record."""
    programs = []
    items = []
    for form in FORMS:
        for shape in shapes(form):
            items.append(case_item(form, shape, len(programs)))
            programs.append({"entry": 0,
                             "words": [[4 * offset, f"{word:08x}"]
                                       for offset, word
                                       in enumerate(shape.words)]})
    names = [item["name"] for item in items]
    if len(set(names)) != len(names):
        raise SystemExit("two cases share a name")
    return {
        "record": f"{PRODUCER}/4k", "producer": PRODUCER, "site": SITE,
        "profiles": ["4k"], "options": [],
        "programs": programs, "cases": items,
    }


def counts() -> dict[str, int]:
    cases = build()["cases"]
    return {
        "cases": len(cases),
        "chain_cases": sum(1 for case in cases
                           if "branch chain" in case["name"]),
        "call_cases": sum(1 for case in cases
                          if "call between" in case["name"]),
        "abandoned_cases": sum(1 for case in cases
                               if "abandoned" in case["name"]),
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
    digest = digest_of(LOCATION, LOCATION_B)
    if digest not in known:
        fresh.append(json.dumps({
            "blob": digest,
            "zlib": zlib.compress(page_with(LOCATION, LOCATION_B), 9).hex()},
            sort_keys=True))
    summary = counts()
    header["meta"]["exclusive_lifetime"] = {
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
    print(f"appended {summary['cases']} long-reservation exclusive cases "
          f"({summary['chain_cases']} chain, {summary['call_cases']} call, "
          f"{summary['abandoned_cases']} abandoned)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
