#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Author the mid-block ordered-access cases of the A64 instruction corpus.

usage: ordered-inline-corpus.py DUMP OUTPUT

STLR, STLUR, LDAPUR and the sign-extending LDAPURS forms are single-copy
atomic accesses with release or acquire ordering. The other ordered cases of
the corpus run one such word and the SVC after it. These put the words among
ordinary instructions, so an engine that runs them in the block rather than at
its end meets them with registers and flags in flight:

- stores and loads of the same location in one block (release store, then an
  ordinary or acquire load; an ordinary store, then a release store of a
  smaller size), each reading what the one before wrote;
- a base register, a source register or SP written earlier in the block,
  and a source that is XZR or the base itself;
- every LDAPUR and LDAPURS size and sign form reading one stored word;
- loops that store through STLR and STLUR and load through LDAPUR, so the
  loop's blocks chain with their stores in flight; and
- a load-exclusive and its store-exclusive around an ordered access to
  another granule (a release store of each size and form, an acquire load),
  and a release store of the location just before its pair, each a retry loop
  on the store-exclusive's status and ended by a CLREX: an engine may fail a
  store-exclusive without a cause the architecture names, so every case
  accepts any number of retried passes, but the pair must complete and the
  ordered access must be the one the program made;
- a fault after earlier instructions retired: the retired instructions stay
  retired, the PC is the faulting word, and the access is the one that
  faulted (an unmapped or read-only page, a misaligned access that crosses a
  16-byte block, one that crosses a page); and
- an SP base, which an ordered access checks for 16-byte alignment before it
  adds an offset: every size and form of STLR, STLUR, LDAR, LDAPR, LDAPUR and
  LDAPURS through an aligned SP (it completes, with the offset where the form
  has one) and through an SP that is eight bytes off, where the access would
  be aligned by its own address but faults at SP.

The expectation is the architecture's. Accesses inside the data page that are
not naturally aligned are the LSE2 alignment corpus's work
(lse2-alignment-corpus.py) and are not repeated here.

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

SITE = "tools/arm64-tests/ordered-inline-corpus.py"
PRODUCER = "arm64-ordered-inline"
MASK64 = (1 << 64) - 1
PAGE = 4096
# Two adjacent pages the cases write and read, a read-only page and an
# address nothing maps.
DATA = 0x5100_0000
NEXT = DATA + PAGE
READ_ONLY = 0x5200_0000
UNMAPPED = 0x5300_0000
READ_WRITE_FLAGS = 19
READ_ONLY_FLAGS = 17
# A case's own window in the first page, at least a loop's 96 bytes.
SLOT_BASE = DATA + 0x100
SLOT = 0x80
# Where the SP cases keep SP: a case has its own memory, so they share it.
SP_WINDOW = DATA + 0x800
# The corpus runner ends a case at 64 retired instructions, so the loops stay
# below that.
SVC = 0xD400_0001
CLREX = 0xD503_3F5F

X3 = 0x8123_F456_89AB_CDEF
X7 = 0x7766_5544_3322_11A5


def fill_page() -> bytes:
    return bytes((index * 0x9D + 0x3B) & 0xFF for index in range(PAGE))


def mask(size: int) -> int:
    return (1 << (8 * size)) - 1


def signed(value: int, size: int) -> int:
    value &= mask(size)
    return value - (1 << (8 * size)) if value >> (8 * size - 1) else value


# --------------------------------------------------------------------------
# Encodings


def add_imm(rd: int, rn: int, imm: int) -> int:
    return 0x9100_0000 | imm << 10 | rn << 5 | rd


def sub_imm(rd: int, rn: int, imm: int) -> int:
    return 0xD100_0000 | imm << 10 | rn << 5 | rd


def cbnz(rt: int, instructions: int) -> int:
    return 0xB500_0000 | (instructions & 0x7FFFF) << 5 | rt


def ldr_x(rt: int, rn: int) -> int:
    return 0xF940_0000 | rn << 5 | rt


def ldrh_w(rt: int, rn: int) -> int:
    return 0x7940_0000 | rn << 5 | rt


def str_x(rt: int, rn: int) -> int:
    return 0xF900_0000 | rn << 5 | rt


def ldapr(size: int, rt: int, rn: int) -> int:
    return size << 30 | 0x38BF_C000 | rn << 5 | rt


def stlr(size: int, rt: int, rn: int) -> int:
    return size << 30 | 0x089F_FC00 | rn << 5 | rt


def ldar(size: int, rt: int, rn: int) -> int:
    return size << 30 | 0x08DF_FC00 | rn << 5 | rt


def ldxr(size: int, rt: int, rn: int) -> int:
    return size << 30 | 0x085F_7C00 | rn << 5 | rt


def stxr(size: int, rs: int, rt: int, rn: int) -> int:
    return size << 30 | 0x0800_7C00 | rs << 16 | rn << 5 | rt


def unscaled(size: int, opc: int, rt: int, rn: int, offset: int) -> int:
    return (size << 30 | 0x1900_0000 | opc << 22 | (offset & 0x1FF) << 12 |
            rn << 5 | rt)


def stlur(size: int, rt: int, rn: int, offset: int) -> int:
    return unscaled(size, 0, rt, rn, offset)


def ldapur(size: int, rt: int, rn: int, offset: int) -> int:
    return unscaled(size, 1, rt, rn, offset)


def ldapurs_x(size: int, rt: int, rn: int, offset: int) -> int:
    return unscaled(size, 2, rt, rn, offset)


def ldapurs_w(size: int, rt: int, rn: int, offset: int) -> int:
    return unscaled(size, 3, rt, rn, offset)


# --------------------------------------------------------------------------
# Cases


@dataclasses.dataclass
class Case:
    """One case: a program and how it changes the state it starts from."""

    name: str
    words: list[int]
    # Registers other than the fill, and SP when set.
    registers: dict[int, int]
    sp: int | None = None
    # The first page's bytes and the registers after the program, filled in by
    # `run`, which gets the case's own copies; a faulting case stops after
    # `retired` instructions.
    run: Callable[[bytearray, dict[int, int]], None] | None = None
    retired: int | None = None
    fault: tuple[int, str] | None = None
    sp_after: int | None = None
    native: tuple[str, ...] = ()
    # The pages mapped read-write after the first.
    next_page: bool = False
    read_only_page: bool = False
    # The instructions of each retried pass, when the case is a retry loop.
    retry: int | None = None

    @property
    def entry_retired(self) -> int:
        return len(self.words) if self.retired is None else self.retired


def cases() -> list[Case]:
    result: list[Case] = []

    def slot() -> int:
        return SLOT_BASE + SLOT * len(result)

    def add(case: Case) -> Case:
        result.append(case)
        return case

    def poke(memory: bytearray, address: int, value: int, size: int) -> None:
        offset = address - DATA
        memory[offset:offset + size] = (value & mask(size)).to_bytes(size, "little")

    def peek(memory: bytearray, address: int, size: int) -> int:
        offset = address - DATA
        return int.from_bytes(memory[offset:offset + size], "little")

    # -- stores and loads of one location among ordinary instructions

    base = slot()

    def run(memory, regs, base=base):
        regs[5] += 3
        poke(memory, base, X3, 8)
    add(Case("stlr x3 between two adds", [
        add_imm(5, 5, 1), stlr(3, 3, 2), add_imm(5, 5, 2), SVC],
        {2: base, 3: X3, 5: 0x10}, run=run))

    base = slot()

    def run(memory, regs, base=base):
        poke(memory, base, X3, 8)
        regs[4] = X3
    add(Case("stlr x3 then ldr of the location", [
        stlr(3, 3, 2), ldr_x(4, 2), SVC], {2: base, 3: X3}, run=run))

    base = slot()

    def run(memory, regs, base=base):
        merged = (X3 & ~0xFF) | (X7 & 0xFF)
        poke(memory, base, merged, 8)
        regs[4] = merged
    add(Case("str x3 then stlrb w7 then ldr", [
        str_x(3, 2), stlr(0, 7, 2), ldr_x(4, 2), SVC],
        {2: base, 3: X3, 7: X7}, run=run))

    base = slot()

    def run(memory, regs, base=base):
        poke(memory, base, X3, 2)
        poke(memory, base + 1, X7, 1)
        regs[8] = base + 1
        regs[4] = peek(memory, base, 2)
    add(Case("stlrh then stlrb on its second byte then ldrh", [
        stlr(1, 3, 2), add_imm(8, 2, 1), stlr(0, 7, 8), ldrh_w(4, 2), SVC],
        {2: base, 3: X3, 7: X7}, run=run))

    base = slot()

    def run(memory, regs, base=base):
        regs[2] = base + 8
        poke(memory, base + 8, X3, 8)
    add(Case("stlr through a base advanced in the block", [
        add_imm(2, 2, 8), stlr(3, 3, 2), SVC],
        {2: base, 3: X3}, run=run))

    base = slot()

    def run(memory, regs, base=base):
        poke(memory, base, base, 8)
    add(Case("stlr of its own base register", [stlr(3, 2, 2), SVC],
             {2: base}, run=run))

    base = slot()

    def run(memory, regs, base=base):
        poke(memory, base, 0, 8)
    add(Case("stlr xzr", [stlr(3, 31, 2), SVC], {2: base}, run=run))

    base = slot()

    def run(memory, regs, base=base):
        poke(memory, base, X3, 8)
    add(Case("stlr through sp", [stlr(3, 3, 31), SVC],
             {3: X3}, sp=base, run=run))

    base = slot()

    def run(memory, regs, base=base):
        poke(memory, base, X3, 8)
        regs[4] = X3
    add(Case("stlr and ldar through an sp lowered in the block", [
        sub_imm(31, 31, 16), stlr(3, 3, 31), ldar(3, 4, 31),
        add_imm(31, 31, 16), SVC],
        {3: X3}, sp=base + 16, sp_after=base + 16, run=run))

    # -- STLUR and every LDAPUR size and sign form on one stored word

    base = slot()

    def run(memory, regs, base=base):
        poke(memory, base, X3, 8)
        regs[4] = X3
        regs[5] = signed(X3, 4) & MASK64
        regs[6] = signed(X3, 2) & MASK64
        regs[7] = signed(X3, 1) & MASK64
        regs[8] = signed(X3, 2) & mask(4)
        regs[9] = signed(X3, 1) & mask(4)
        regs[10] = X3 & mask(4)
        regs[11] = X3 & mask(2)
        regs[12] = X3 & mask(1)
    add(Case("stlur then every ldapur size and sign form", [
        stlur(3, 3, 2, -8), ldapur(3, 4, 2, -8), ldapurs_x(2, 5, 2, -8),
        ldapurs_x(1, 6, 2, -8), ldapurs_x(0, 7, 2, -8),
        ldapurs_w(1, 8, 2, -8), ldapurs_w(0, 9, 2, -8), ldapur(2, 10, 2, -8),
        ldapur(1, 11, 2, -8), ldapur(0, 12, 2, -8), SVC],
        {2: base + 8, 3: X3}, run=run, native=("lrcpc2",)))

    base = slot()

    def run(memory, regs, base=base):
        pass
    add(Case("ldapur into xzr", [ldapur(3, 31, 2, 8), SVC],
             {2: base}, run=run, native=("lrcpc2",)))

    # -- loops: the stores and loads stay in flight across chained blocks

    base = slot()
    count = 12

    def run(memory, regs, base=base, count=count):
        value = X3
        for step in range(count):
            poke(memory, base + 8 * step, value, 8)
            value = (value + 1) & MASK64
        regs[3] = value
        regs[2] = base + 8 * count
        regs[4] = 0
    add(Case("stlr loop of twelve stores", [
        stlr(3, 3, 2), add_imm(3, 3, 1), add_imm(2, 2, 8),
        sub_imm(4, 4, 1), cbnz(4, -4), SVC],
        {2: base, 3: X3, 4: count}, run=run, retired=5 * count + 1))

    base = slot()
    count = 10

    def run(memory, regs, base=base, count=count):
        poke(memory, base, X3, 8)
        total = 0
        loaded = 0
        for step in range(count):
            loaded = peek(memory, base + 8 * step, 8)
            total = (total + loaded) & MASK64
            poke(memory, base + 8 * step + 8, total, 8)
        regs[5] = loaded
        regs[6] = total
        regs[2] = base + 8 * count
        regs[4] = 0
    add(Case("stlur and ldapur loop of prefix sums", [
        stlur(3, 3, 2, 0), ldapur(3, 5, 2, 0), add_reg(6, 6, 5),
        stlur(3, 6, 2, 8), add_imm(2, 2, 8), sub_imm(4, 4, 1), cbnz(4, -5),
        SVC],
        {2: base, 3: X3, 4: count, 6: 0}, run=run, native=("lrcpc2",),
        retired=1 + 6 * count + 1))

    # -- a fault after earlier instructions retired

    def fault_run(extra: Callable[[bytearray, dict[int, int]], None] | None = None):
        def run(memory, regs):
            regs[5] += 1
            if extra is not None:
                extra(memory, regs)
        return run

    add(Case("stlr to a read-only page after an add", [
        add_imm(5, 5, 1), stlr(3, 3, 2), SVC],
        {2: READ_ONLY + 0x40, 3: X3, 5: 7}, run=fault_run(), retired=1,
        fault=(READ_ONLY + 0x40, "write"), read_only_page=True))

    base = slot()

    def run(memory, regs, base=base):
        poke(memory, base + 8, X3, 8)
    add(Case("stlur to a read-only page after a stlur that retired", [
        stlur(3, 3, 2, 8), stlur(3, 3, 9, -4), SVC],
        {2: base, 3: X3, 9: READ_ONLY + 0x44}, run=run,
        retired=1, fault=(READ_ONLY + 0x40, "write"), read_only_page=True,
        native=("lrcpc2",)))

    add(Case("stlr to an unmapped address after an add", [
        add_imm(5, 5, 1), stlr(3, 3, 6), SVC],
        {3: X3, 5: 7, 6: UNMAPPED}, run=fault_run(), retired=1,
        fault=(UNMAPPED, "write")))

    add(Case("ldapur from an unmapped address after an add", [
        add_imm(5, 5, 1), ldapur(3, 4, 6, 16), SVC],
        {5: 7, 6: UNMAPPED}, run=fault_run(), retired=1,
        fault=(UNMAPPED + 16, "read"), native=("lrcpc2",)))

    base = slot()
    add(Case("stlr w across a 16-byte block after an add", [
        add_imm(5, 5, 1), stlr(2, 3, 2), SVC],
        {2: base + 13, 3: X3, 5: 7}, run=fault_run(), retired=1,
        fault=(base + 13, "write")))

    add(Case("ldapur x across a page after an add", [
        add_imm(5, 5, 1), ldapur(3, 4, 2, 0), SVC],
        {2: NEXT - 4, 5: 7}, run=fault_run(), retired=1,
        fault=(NEXT - 4, "read"), next_page=True, native=("lrcpc2",)))

    add(Case("stlrh across a page after an add", [
        add_imm(5, 5, 1), stlr(1, 3, 2), SVC],
        {2: NEXT - 1, 3: X3, 5: 7}, run=fault_run(), retired=1,
        fault=(NEXT - 1, "write"), next_page=True))

    # -- ordered accesses around a store-exclusive pair

    def pair_case(name: str, ordered: int, store_first: bool,
                  effect: Callable[[bytearray, dict[int, int], int, int],
                                   None]) -> None:
        # x1 is the pair's location, x7 another granule's, x4 the stored
        # value and x2 what the store-exclusive writes.
        location = slot()
        other = location + 0x40
        words = ([ordered, ldxr(3, 3, 1)] if store_first else
                 [ldxr(3, 3, 1), ordered]) + [
            stxr(3, 5, 2, 1), cbnz(5, -3), CLREX, SVC]

        def run(memory, regs, location=location, other=other):
            regs[3] = peek(memory, location, 8)
            effect(memory, regs, location, other)
            poke(memory, location, X7, 8)
            regs[5] = 0
        unscaled_form = ordered & 0x3F20_0C00 == 0x1900_0000
        add(Case(name, words,
                 {1: location, 2: X7, 3: 0, 4: X3, 7: other}, run=run,
                 retry=4, native=("lrcpc2",) if unscaled_form else ()))

    def release(size: int, offset: int):
        def effect(memory, regs, location, other):
            poke(memory, other + offset, X3, 1 << size)
        return effect

    def release_first(memory, regs, location, other):
        poke(memory, location, X3, 8)
        regs[3] = X3

    def acquire(offset: int):
        def effect(memory, regs, location, other):
            regs[6] = peek(memory, other + offset, 8)
        return effect

    pair_case("ldxr, stlr of another granule, stxr", stlr(3, 4, 7), False,
              release(3, 0))
    pair_case("ldxr, stlrb of another granule, stxr", stlr(0, 4, 7), False,
              release(0, 0))
    pair_case("ldxr, stlrh of another granule, stxr", stlr(1, 4, 7), False,
              release(1, 0))
    pair_case("ldxr, stlur of another granule, stxr", stlur(3, 4, 7, 8),
              False, release(3, 8))
    pair_case("ldxr, stlurb of another granule, stxr", stlur(0, 4, 7, 3),
              False, release(0, 3))
    pair_case("ldxr, ldar of another granule, stxr", ldar(3, 6, 7), False,
              acquire(0))
    pair_case("ldxr, ldapur of another granule, stxr", ldapur(3, 6, 7, 8),
              False, acquire(8))
    pair_case("stlr of the location, then its pair", stlr(3, 4, 1), True,
              release_first)
    pair_case("stlur of the location, then its pair", stlur(3, 4, 1, 0),
              True, release_first)

    # -- an SP base: aligned it completes, eight bytes off it faults at SP

    # (name, encoding of the form on SP, size, store, offset, extension, native)
    sp_forms: list[tuple[str, Callable[[int], int], int, bool, int, str,
                         tuple[str, ...]]] = []
    for size, suffix in enumerate(("b", "h", "w", "x")):
        sp_forms += [
            (f"stlr{suffix}", lambda rt, size=size: stlr(size, rt, 31), size,
             True, 0, "zero", ()),
            (f"stlur{suffix}", lambda rt, size=size: stlur(size, rt, 31, 8),
             size, True, 8, "zero", ("lrcpc2",)),
            (f"ldar{suffix}", lambda rt, size=size: ldar(size, rt, 31), size,
             False, 0, "zero", ()),
            (f"ldapr{suffix}", lambda rt, size=size: ldapr(size, rt, 31),
             size, False, 0, "zero", ("lrcpc",)),
            (f"ldapur{suffix}", lambda rt, size=size: ldapur(size, rt, 31, 8),
             size, False, 8, "zero", ("lrcpc2",)),
        ]
    for size, suffix in enumerate(("b", "h", "w")):
        sp_forms.append((f"ldapurs{suffix} x", lambda rt, size=size:
                         ldapurs_x(size, rt, 31, 8), size, False, 8, "sx64",
                         ("lrcpc2",)))
    for size, suffix in enumerate(("b", "h")):
        sp_forms.append((f"ldapurs{suffix} w", lambda rt, size=size:
                         ldapurs_w(size, rt, 31, 8), size, False, 8, "sx32",
                         ("lrcpc2",)))

    def extended(value: int, size: int, how: str) -> int:
        if how == "sx64":
            return signed(value, 1 << size) & MASK64
        if how == "sx32":
            return signed(value, 1 << size) & mask(4)
        return value & mask(1 << size)

    # The access is aligned by its own address in both cases, so only the SP
    # check tells them apart.
    for name, encode, size, is_store, offset, how, native in sp_forms:
        def run(memory, regs, offset=offset, size=size, how=how,
                is_store=is_store):
            regs[5] += 1
            if is_store:
                poke(memory, SP_WINDOW + offset, X3, 1 << size)
            else:
                regs[4] = extended(
                    peek(memory, SP_WINDOW + offset, 1 << size), size, how)
        words = [add_imm(5, 5, 1), encode(3 if is_store else 4), SVC]
        add(Case(f"{name} through an aligned sp", words, {3: X3, 5: 7},
                 sp=SP_WINDOW, run=run, native=native))
        add(Case(f"{name} through an sp eight bytes off", words,
                 {3: X3, 5: 7}, sp=SP_WINDOW + 8, run=fault_run(), retired=1,
                 fault=(SP_WINDOW + 8, "write" if is_store else "read"),
                 native=native))

    return result


def add_reg(rd: int, rn: int, rm: int) -> int:
    return 0x8B00_0000 | rm << 16 | rn << 5 | rd


# --------------------------------------------------------------------------
# The record


def regions_for(case: Case, initial: bytearray, final: bytearray) -> list[dict]:
    page = fill_page()
    regions = [{
        "address": corpus.hex64(DATA), "size": PAGE,
        "flags": READ_WRITE_FLAGS,
        "blob": hashlib.sha256(page).hexdigest(),
        "expected": [[offset, data.hex()] for offset, data in
                     corpus.runs_between(bytes(initial), bytes(final))],
        "tags": [], "expected_tags": []}]
    for present, address, flags in ((case.next_page, NEXT, READ_WRITE_FLAGS),
                                    (case.read_only_page, READ_ONLY,
                                     READ_ONLY_FLAGS)):
        if present:
            regions.append({
                "address": corpus.hex64(address), "size": PAGE,
                "flags": flags, "blob": hashlib.sha256(page).hexdigest(),
                "expected": [], "tags": [], "expected_tags": []})
    return sorted(regions, key=lambda region: int(region["address"], 16))


def case_item(case: Case, program: int) -> dict:
    registers = list(corpus.FILL_REGISTERS)
    for number, value in case.registers.items():
        registers[number] = value & MASK64
    initial = {f"x{number}": corpus.hex64(value)
               for number, value in enumerate(registers[:31])
               if value != corpus.FILL_REGISTERS[number]}
    if case.sp is not None:
        initial["sp"] = corpus.hex64(case.sp)
    memory = bytearray(fill_page())
    final = bytearray(memory)
    after = {number: registers[number] for number in range(31)}
    case.run(final, after)
    expected = {f"x{number}": corpus.hex64(after[number] & MASK64)
                for number in range(31)
                if after[number] & MASK64 != registers[number]}
    if case.sp_after is not None and case.sp_after != case.sp:
        expected["sp"] = corpus.hex64(case.sp_after)
    item = {
        "name": case.name, "program": program,
        "event": "memory-fault" if case.fault else "system-call",
        "ordinals": [0, 0], "invalid_encoding": False,
        "minimization": "full", "native": list(case.native),
        "initial": initial, "expected": expected,
        "retired": ({"minimum": case.entry_retired, "step": case.retry,
                     "maximum": None} if case.retry else case.entry_retired),
        "memory": regions_for(case, memory, final),
    }
    if case.fault:
        expected["pc"] = corpus.hex64(corpus.CODE_BASE +
                                      4 * case.entry_retired)
        item["fault"] = {"address": corpus.hex64(case.fault[0]),
                         "access": case.fault[1]}
    else:
        expected["pc"] = corpus.hex64(corpus.CODE_BASE + 4 * len(case.words))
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
        "fault_cases": sum(1 for item in items
                           if item["event"] == "memory-fault"),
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
    page = fill_page()
    digest = hashlib.sha256(page).hexdigest()
    if digest not in known:
        fresh.append(json.dumps({
            "blob": digest, "zlib": zlib.compress(page, 9).hex()},
            sort_keys=True))
    summary = counts()
    header["meta"]["ordered_inline"] = {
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
    print(f"appended {summary['cases']} ordered-access cases "
          f"({summary['fault_cases']} faults)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
