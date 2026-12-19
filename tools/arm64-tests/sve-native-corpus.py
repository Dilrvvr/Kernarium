#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Author the native SVE oracle archive from the SVE/SME encoding table.

The virtual CPU has no non-streaming SVE, and the Apple hosts have none to
observe, so no engine or corpus result exists for the SVE instructions that
only an SVE host executes outside streaming mode. An arm64 Linux host with
SVE2 (a Neoverse V2) runs them at a vector length of 16 bytes. This script
writes the request for tools/arm64-tests/sve_native_oracle.cpp, which runs
every case on such a host, and keeps what the hardware did as an archive:
the response, with the digests that tie it to this script's request.

    sve-native-corpus.py request --output sve.request
    sve_native_oracle sve.request sve.response            (on the SVE host)
    sve-native-corpus.py archive --response sve.response --repeat sve.again \\
        --output tests/unit/arm64/native_oracle/sve-vl16
    sve-native-corpus.py check tests/unit/arm64/native_oracle/sve-vl16

The request is a pure function of this script, the encoding table's rows
and the seeds below, so `check` regenerates it from the frozen copy of the
table the archive keeps (native_archive.py), compares its digest with the
archive's, decodes the response against it and recomputes the manifest's
summary. tools/arm64-tests/sve_native_wire.py owns the request and response
formats.

Every SVE row of the table (SVE-nnnn, the streaming-only and the
non-streaming ones alike; the host decides which it executes) gets:

- registers: the witness with the lowest and highest registers each
  operand allows and with the operands rotated, and one with every
  operand of a kind on one register;
- data: edge integers at each element size, edge floating-point values at
  each width, sparse and random vectors;
- predicates: all true, none, alternating, the first and last element of
  each element size, and random ones;
- fields: each value of each short immediate or size field and the extremes
  of a wider one, and the reserved bitmask immediates of the logical rows;
- FPCR: the rounding modes and flush-to-zero with default NaN for the
  floating-point rows;
- memory, for a row that accesses memory: aligned, misaligned, across a
  page with both pages, only the first or only the second mapped, active
  only below an unmapped page, inactive over unmapped memory, stores to a
  read-only page; for gathers and scatters, in-range and out-of-range
  lanes, negative offsets and repeated addresses, and in every other case
  an index or base vector that stays inside the region, so that a partial
  predicate reaches memory in its active lanes; for first-fault and
  non-fault loads, a full and a partial first-fault register.

Zeroing and merging forms are separate table rows, so each is covered. A
word the table does not decode is run too, to record what the host does.
Every result holds the terminal event, the signal, the fault address and
syndrome, X, NZCV, FPCR, FPSR, Z, P and FFR, and the changed bytes of every
region. What a faulting case leaves in Z, P and FFR is implementation
behaviour, not architecture.

The seed of each input is the case's row, word, variant and index, hashed
with SHA-256, so a case's inputs do not depend on another row's.
"""

from __future__ import annotations

import argparse
import collections
import dataclasses
import functools
import hashlib
import importlib.util
import json
import lzma
import pathlib
import re
import struct
import sys

sys.dont_write_bytecode = True

HERE = pathlib.Path(__file__).resolve().parent
REPOSITORY = HERE.parents[1]


def _load(name: str, path: pathlib.Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


wire = _load("sve_native_wire", HERE / "sve_native_wire.py")
native_archive = _load("native_archive", HERE / "native_archive.py")
table_module = _load("sme_encoding_table", HERE / "sme_encoding_table.py")
sme = _load("sme_native_corpus", HERE / "sme-native-corpus.py")

SITE = "tools/arm64-tests/sve-native-corpus.py"
SCHEMA = 1
VL = wire.VL
G = 0x5100_0000  # the data region's base: addresses fit 32 bits
WIDE = 0x8000
MIDDLE = G + WIDE // 2
PAGE = 0x4000
BOUNDARY = G + PAGE
READ_WRITE = wire.REGION_READABLE | wire.REGION_WRITABLE
READ_ONLY = wire.REGION_READABLE
ARCHIVE = REPOSITORY / "tests/unit/arm64/native_oracle/sve-vl16"
FLUSH_FPCR = 0x03C8_0000  # DN, FZ, FZ16 and RZ
FZ_DN = 0x0300_0000
FZ16 = 0x0008_0000
AHP = 0x0400_0000
ROUNDING = (("RN", 0), ("RP", 1 << 22), ("RM", 2 << 22), ("RZ", 3 << 22))


class Stream:
    """A deterministic byte stream: SHA-256 of the seed and a counter."""

    def __init__(self, *seed) -> None:
        self.seed = "/".join(str(part) for part in seed).encode()
        self.counter = 0
        self.buffer = b""

    def bytes(self, count: int) -> bytes:
        while len(self.buffer) < count:
            self.buffer += hashlib.sha256(self.seed + struct.pack("<Q", self.counter)).digest()
            self.counter += 1
        chunk, self.buffer = self.buffer[:count], self.buffer[count:]
        return chunk

    def below(self, limit: int) -> int:
        return int.from_bytes(self.bytes(4), "little") % limit

    def choice(self, items):
        return items[self.below(len(items))]


# --------------------------------------------------------------------------
# Input data

EDGE_INTEGERS = {
    1: (0, 1, 0x7F, 0x80, 0xFF, 0xFE, 0x40, 0x81),
    2: (0, 1, 0x7FFF, 0x8000, 0xFFFF, 0x00FF, 0xFF00, 0x8001),
    4: (0, 1, 0x7FFF_FFFF, 0x8000_0000, 0xFFFF_FFFF, 0xFFFF, 0x1_0000, 0x8000_0001),
    8: (
        0,
        1,
        0x7FFF_FFFF_FFFF_FFFF,
        0x8000_0000_0000_0000,
        0xFFFF_FFFF_FFFF_FFFF,
        0xFFFF_FFFF,
        0x1_0000_0000,
        0x8000_0000_0000_0001,
    ),
}
EDGE_FLOATS = {
    2: (
        0x0000,
        0x8000,
        0x3C00,
        0xBC00,
        0x7C00,
        0xFC00,
        0x7E00,
        0x7D00,
        0x0001,
        0x03FF,
        0x0400,
        0x7BFF,
        0xFBFF,
        0x4000,
        0x3555,
        0x3F80,
        0x7F80,
        0x7FC0,
        0x7F81,
        0xFF80,
        0x0080,
    ),
    4: (
        0,
        0x8000_0000,
        0x3F80_0000,
        0xBF80_0000,
        0x7F80_0000,
        0xFF80_0000,
        0x7FC0_0000,
        0x7FA0_0000,
        0x0000_0001,
        0x007F_FFFF,
        0x0080_0000,
        0x7F7F_FFFF,
        0x4000_0000,
        0x3F00_0000,
        0x3FC0_0000,
        0xFFC0_0001,
    ),
    8: (
        0,
        0x8000_0000_0000_0000,
        0x3FF0_0000_0000_0000,
        0xBFF0_0000_0000_0000,
        0x7FF0_0000_0000_0000,
        0xFFF0_0000_0000_0000,
        0x7FF8_0000_0000_0000,
        0x7FF4_0000_0000_0000,
        1,
        0x000F_FFFF_FFFF_FFFF,
        0x0010_0000_0000_0000,
        0x7FEF_FFFF_FFFF_FFFF,
        0x4000_0000_0000_0000,
        0x3FE0_0000_0000_0000,
        0x3FF8_0000_0000_0000,
    ),
}


def vector(stream: Stream, profile: str) -> bytes:
    """One 16-byte vector under a data profile."""
    kind, _, size = profile.partition(":")
    if kind == "random":
        return stream.bytes(16)
    if kind == "sparse":
        raw = bytearray(16)
        for _ in range(1 + stream.below(3)):
            raw[stream.below(16)] = stream.bytes(1)[0]
        return bytes(raw)
    if kind == "constant":
        # Every lane of the vector holds one value of two (or the one named),
        # so lanes of two vectors are all equal or all different.
        text, _, fixed = size.partition(":")
        width = int(text)
        value = int(fixed) if fixed else stream.below(2)
        return value.to_bytes(width, "little") * (16 // width)
    width = int(size)
    if kind == "small":
        # Elements from 0 to 3, so lanes of two vectors often hold equal values.
        return b"".join(stream.below(4).to_bytes(width, "little") for _ in range(16 // width))
    table = EDGE_INTEGERS[width] if kind == "integer" else EDGE_FLOATS[width]
    out = bytearray()
    for _ in range(16 // width):
        if stream.below(4) == 0:
            out += stream.bytes(width)
        else:
            out += stream.choice(table).to_bytes(width, "little")
    return bytes(out)


def all_vectors(stream: Stream, profile: str) -> dict[int, bytes]:
    return {number: vector(stream, profile) for number in range(32)}


def predicate_value(stream: Stream, profile: str) -> bytes:
    """A 16-bit predicate under a profile."""
    if profile == "all":
        bits = 0xFFFF
    elif profile == "none":
        bits = 0
    elif profile == "alternate":
        bits = 0x5555
    elif profile == "alternate-high":
        bits = 0xAAAA
    elif profile == "random":
        bits = int.from_bytes(stream.bytes(2), "little")
    elif profile.startswith("lanes:"):
        # Lanes of an element size, each at the bit its first byte names.
        _, size, pattern = profile.split(":")
        step = int(size)
        lanes = 16 // step
        chosen = {
            "even": range(0, lanes, 2),
            "odd": range(1, lanes, 2),
            "first": (0,),
            "second": (1,),
            "last": (lanes - 1,),
        }[pattern]
        bits = sum(1 << lane * step for lane in chosen)
    else:
        size = int(profile.removeprefix("ends:"))
        bits = 1 | 1 << (16 - size)
    return bits.to_bytes(2, "little")


PREDICATE_PROFILES = (
    "all",
    "none",
    "alternate",
    "alternate-high",
    "ends:1",
    "ends:2",
    "ends:4",
    "ends:8",
    "random",
)


def all_predicates(stream: Stream) -> dict[int, bytes]:
    return {number: stream.bytes(2) for number in range(16)}


# --------------------------------------------------------------------------
# Cases


class Draft:
    """A case under construction, with its label."""

    def __init__(self, row, word: int, variant: str, index: int) -> None:
        self.row = row
        self.word = word
        self.variant = variant
        self.index = index
        self.words: tuple[int, ...] = (word, wire.SVC)
        self.state = wire.State()
        self.regions: tuple[wire.Region, ...] = ()

    def label(self) -> str:
        return f"{self.row.stable_id} {self.row.encoding} {self.word:08x} {self.variant}"


def fresh(
    row,
    word: int,
    variant: str,
    index: int,
    data: str = "random",
    predicates: str | None = None,
    nzcv: int = 0,
    fpcr: int = 0,
) -> Draft:
    """A draft with Z, P and X from the seed: every Z register under the
    data profile, every P register random, and the predicate operands of
    the row under the predicate profile; X registers keep the base fill
    except where the case sets them."""
    draft = Draft(row, word, variant, index)
    stream = Stream(row.stable_id, row.encoding, f"{word:08x}", variant, index)
    draft.state.z = all_vectors(stream, data)
    draft.state.p = all_predicates(stream)
    draft.state.ffr = stream.bytes(2)
    draft.state.nzcv = nzcv
    draft.state.fpcr = fpcr
    if predicates is not None:
        for operand_index, operand in enumerate(row.operands):
            if operand.kind == "p" and operand_index == first_predicate(row):
                value = predicate_value(stream, predicates)
                for _kind, number in sme.occupied(operand, operand.number(word)):
                    draft.state.p[number] = value
    draft.stream = stream
    return draft


def first_predicate(row) -> int | None:
    for index, operand in enumerate(row.operands):
        if operand.kind == "p":
            return index
    return None


def floating(row) -> bool:
    return bool(
        re.match(
            r"^(f|bf|scvtf|ucvtf|ftmad|ftsmul|ftssel|fexpa|"
            r"fdot|fmmla)",
            row.encoding,
        )
    )


def operand_orders(row) -> list[tuple[str, list[int], bool]]:
    count = len(row.operands)
    orders = [("low", list(range(count)), False), ("high", list(range(count)), True)]
    if count > 1:
        rotated = list(range(1, count)) + [0]
        orders.append(("rotated low", rotated, False))
        orders.append(("rotated high", rotated, True))
    return orders


def alias_word(row, word: int) -> int | None:
    """The word with every operand of one register file on one register,
    where the encoding allows it."""
    count = len(row.operands)
    for kind in ("z", "p"):
        indices = [i for i, operand in enumerate(row.operands) if operand.kind == kind]
        if len(indices) < 2:
            continue
        candidate = word
        number = sme.operand_value(row, word, indices[0])
        done = True
        for index in indices:
            operand = row.operands[index]
            if number not in sme.numbers(operand) or sme.encode(0, operand, number) is None:
                done = False
                break
            candidate = sme.encode(candidate, operand, number)
        if done and candidate != word:
            return candidate
    del count
    return None


def element_count(row, word: int) -> int:
    return 128 // row.memory.element_bits(word)


def footprint(row, word: int) -> int:
    memory = row.memory
    shape = memory.shape
    if shape == "fill_z":
        return VL
    if shape == "fill_p":
        return VL // 8
    if shape == "replicate":
        return memory.msize // 8
    if shape == "replicate_quad":
        return 16
    if shape == "prefetch":
        return 0
    return memory.msize // 8 * element_count(row, word) * memory.registers


def memory_registers(row, word: int, base: int, index: int = 1) -> dict[int, int]:
    """X values that make the row's scalar base the address and its scalar
    index register the index (the offset of a vector-base form too)."""
    memory = row.memory
    values: dict[int, int] = {}
    number = None
    if row.operands[memory.base_operand].kind in ("gpr", "gpr_or_sp"):
        number = sme.operand_value(row, word, memory.base_operand)
        values[number] = base
    if memory.index_operand is not None and row.operands[memory.index_operand].kind in (
        "gpr",
        "gpr_or_sp",
    ):
        index_number = sme.operand_value(row, word, memory.index_operand)
        if index_number not in (31, number):
            values[index_number] = index
    return values


def scalar_base(row) -> bool:
    return row.operands[row.memory.base_operand].kind in ("gpr", "gpr_or_sp")


def offsets_signed(memory, word: int) -> bool:
    """Whether the offsets of a scalar-plus-vector row are signed: 64-bit
    ones are two's complement, 32-bit ones extend by the row's SXTW bit."""
    return memory.index_sign is None or memory.index_sign.value(word) == 1


def gather_vectors(
    row, word: int, stream: Stream, mode: str, lane: int | None = None
) -> dict[int, bytes]:
    """The Z registers of a gather or scatter: the index vector of the
    scalar-plus-vector forms or the base-address vector of the
    vector-plus-immediate forms, for a lane layout. The mode "out-of-range"
    moves one lane (the given one, else a drawn one) past the data region,
    "out-of-range-low" before it."""
    memory = row.memory
    bits = memory.element_bits(word)
    lanes = 128 // bits
    width = bits // 8
    vector_operand = None
    if scalar_base(row):
        if memory.index_operand is not None:
            vector_operand = memory.index_operand
    else:
        vector_operand = memory.base_operand
    if vector_operand is None:
        return {}
    operand = row.operands[vector_operand]
    scaled = memory.index_shift != 0
    shift = memory.index_shift if scaled else 0
    signed = offsets_signed(memory, word)
    target = stream.below(lanes) if lane is None else lane
    values = []
    for current in range(lanes):
        if scalar_base(row):
            span = 0x400 if scaled else 0x2000
            offset = stream.below(span)
            if signed and stream.below(2):
                offset = -offset
            if mode == "negative":
                offset = -(1 + stream.below(span))
            elif mode == "repeat":
                offset = 0x40 >> shift
            elif mode == "out-of-range" and current == target:
                offset = 0x10000 >> shift
            elif mode == "out-of-range-low" and current == target:
                offset = -(0x10000 >> shift)
            if memory.index_bits == 32:
                value = offset & 0xFFFF_FFFF | (
                    int.from_bytes(stream.bytes(4), "little") << 32 if bits == 64 else 0
                )
            else:
                value = offset & ((1 << bits) - 1)
        else:
            offset = stream.below(0x2000)
            if mode == "negative":
                offset = -(1 + stream.below(0x2000))
            elif mode == "repeat":
                offset = 0x40
            elif mode == "out-of-range" and current == target:
                offset = 0x10000
            elif mode == "out-of-range-low" and current == target:
                offset = -0x10000
            value = (MIDDLE + offset) & ((1 << bits) - 1)
        values.append(value)
    raw = b"".join(value.to_bytes(width, "little") for value in values)
    return {number: raw for _kind, number in sme.occupied(operand, operand.number(word))}


GATHER_SHAPES = ("gather", "gather_first_fault", "gather_prefetch")

FFR_INITS = (("all-true", b"\xff\xff"), ("all-false", b"\x00\x00"), ("alternate", b"\x55\x55"))


def gather_variants(row, word: int) -> list[tuple[str, int, int]]:
    """The words of a gather or scatter row to exercise, with the offset
    register's value: each sign extension of a 32-bit offset, the
    immediates of a vector base (zero, one, middle, largest) and the scalar
    offsets of a vector base's non-temporal forms (zero, one, large, XZR)."""
    memory = row.memory
    words = [("", sme.zero_offset(row, word) if memory.immediate else word)]
    if memory.index_sign is not None:
        segment = memory.index_sign
        words = [
            (f"{name} ", sme.with_run(word, (segment.low, segment.width), value))
            for name, value in (("UXTW", 0), ("SXTW", 1))
        ]
    if memory.immediate:
        segment = next(seg for seg in memory.immediate if seg.field)
        top = (1 << segment.width) - 1
        words = [
            (
                f"immediate {value} ",
                sme.with_run(sme.zero_offset(row, word), (segment.low, segment.width), value),
            )
            for value in dict.fromkeys((0, 1, top // 2, top))
        ]
    if scalar_base(row) or memory.index_operand is None:
        return [(tag, use, 1) for tag, use in words]
    variants = [(f"offset {value:#x} ", word, value) for value in (0, 1, 0x100)]
    zero_register = sme.encode(word, row.operands[memory.index_operand], 31)
    if zero_register is not None:
        variants.append(("offset XZR ", zero_register, 0))
    return variants


def memory_drafts(row, word: int, index) -> list[Draft]:
    """The memory cases of a row, one instruction each."""
    memory = row.memory
    drafts: list[Draft] = []
    shape = memory.shape
    gather = shape in GATHER_SHAPES
    store = memory.direction == "store"
    size = footprint(row, word)
    wide = wire.Region(G, WIDE, READ_WRITE, seed=1)
    first = wire.Region(G, PAGE, READ_WRITE, seed=2)
    second = wire.Region(BOUNDARY, PAGE, READ_WRITE, seed=3)
    base_word = sme.zero_offset(row, word) if memory.immediate else word
    # A scalar index register of a contiguous access is zero, so the
    # address is the base's and the cases that put it at a page boundary do.
    contiguous_index = 0

    def add(
        label: str,
        base: int,
        regions,
        predicates: str = "all",
        mode: str | None = None,
        ffr: bytes | None = None,
        variant_word: int | None = None,
        offset: int | None = None,
        lane: int | None = None,
    ) -> None:
        use = variant_word if variant_word is not None else base_word
        draft = fresh(row, use, f"memory {label}", next(index), predicates=predicates)
        draft.regions = tuple(regions)
        xm = contiguous_index if offset is None else offset
        for number, value in memory_registers(row, use, base, xm).items():
            draft.state.x[number] = value
        if gather:
            draft.state.z.update(gather_vectors(row, use, draft.stream, mode or "in-range", lane))
        if ffr is not None:
            draft.state.ffr = ffr
        drafts.append(draft)

    if gather:
        lanes = 128 // memory.element_bits(word)
        for tag, use, xm in gather_variants(row, word):

            def put(
                label,
                base,
                regions,
                predicates="all",
                mode=None,
                ffr=None,
                lane=None,
                *,
                tag=tag,
                use=use,
                xm=xm,
            ):
                add(tag + label, base, regions, predicates, mode, ffr, use, xm, lane)

            put("gather aligned", MIDDLE, (wide,))
            put("random predicate", MIDDLE, (wide,), "random")
            put("alternate predicate", MIDDLE, (wide,), "alternate")
            if not scalar_base(row) or offsets_signed(memory, use):
                put("negative offsets", MIDDLE, (wide,), mode="negative")
            put("repeated addresses", MIDDLE, (wide,), mode="repeat")
            put("one lane out of range", MIDDLE, (wide,), mode="out-of-range")
            put("first lane out of range", MIDDLE, (wide,), mode="out-of-range", lane=0)
            put("last lane out of range", MIDDLE, (wide,), mode="out-of-range", lane=lanes - 1)
            put(
                "one lane out of range, random predicate",
                MIDDLE,
                (wide,),
                "random",
                mode="out-of-range",
            )
            put("one lane out of range, none active", MIDDLE, (wide,), "none", mode="out-of-range")
            if not scalar_base(row) or offsets_signed(memory, use):
                put("one lane out of range below", MIDDLE, (wide,), mode="out-of-range-low")
            put("nothing mapped", MIDDLE, (), "all")
            if store:
                put("read-only page", MIDDLE, (wire.Region(G, WIDE, READ_ONLY, seed=1),))
            if shape == "gather_first_fault":
                put("partial first-fault register", MIDDLE, (wide,), "all", ffr=b"\xff\x00")
                put(
                    "out of range, partial first-fault register",
                    MIDDLE,
                    (wide,),
                    "all",
                    mode="out-of-range",
                    ffr=b"\x0f\x00",
                )
                for name, ffr in FFR_INITS:
                    for lane in sorted({1, lanes - 1}):
                        put(
                            f"lane {lane} out of range, first-fault register {name}",
                            MIDDLE,
                            (wide,),
                            "all",
                            mode="out-of-range",
                            ffr=ffr,
                            lane=lane,
                        )
                    put(
                        f"one lane out of range, random predicate, first-fault register {name}",
                        MIDDLE,
                        (wide,),
                        "random",
                        mode="out-of-range",
                        ffr=ffr,
                    )
        return drafts
    if shape == "prefetch":
        add("aligned", MIDDLE, (wide,))
        return drafts
    add("aligned", MIDDLE, (wide,))
    add("random predicate", MIDDLE, (wide,), "random")
    add("alternate predicate", MIDDLE, (wide,), "alternate")
    add("misaligned by 3", MIDDLE + 3, (wide,))
    add("misaligned by 1, random predicate", MIDDLE + 1, (wide,), "random")
    crossing = BOUNDARY - max(size // 2, 1)
    add("across a page", crossing, (first, second))
    add("across a page, misaligned by 1", crossing + 1, (first, second))
    add("across a page, random predicate", crossing, (first, second), "random")
    add("across into an unmapped page", crossing, (first,))
    add("across from an unmapped page", crossing, (second,))
    add("active only below an unmapped page", crossing, (first,), "ends:1")
    add("inactive over unmapped memory", crossing, (), "none")
    add("nothing mapped", MIDDLE, (), "all")
    if memory.index_operand is not None:
        add("index register 3", MIDDLE, (wide,), offset=3)
        add("index register 3, random predicate", MIDDLE, (wide,), "random", offset=3)
    if shape in ("first_fault", "non_fault"):
        add("partial first-fault register", MIDDLE, (wide,), "all", ffr=b"\xff\x00")
        add(
            "across into an unmapped page, partial first-fault register",
            crossing,
            (first,),
            "all",
            ffr=b"\x0f\xf0",
        )
        # A load that faults part-way: the first elements in the mapped page
        # (or the last of them straddling its end), the rest past it. The
        # first-fault register starts all true, all false and alternating.
        lanes = element_count(row, word)
        step = memory.msize // 8
        for count in sorted({1, max(lanes // 2, 1), lanes - 1}):
            for shift in (0, step // 2) if step > 1 else (0,):
                where = f"{count} elements below an unmapped page" + (
                    ", the last straddling it" if shift else ""
                )
                address = BOUNDARY - count * step + shift
                for name, ffr in FFR_INITS:
                    add(f"{where}, first-fault register {name}", address, (first,), "all", ffr=ffr)
                add(
                    f"{where}, random predicate, first-fault register all-true",
                    address,
                    (first,),
                    "random",
                    ffr=FFR_INITS[0][1],
                )
    if store:
        add("read-only page", MIDDLE, (wire.Region(G, WIDE, READ_ONLY, seed=1),))
    return drafts


def fpcr_variants(row) -> list[tuple[str, int]]:
    if not floating(row):
        return []
    return [(name, value) for name, value in ROUNDING[1:]] + [
        ("FZ+DN", FZ_DN),
        ("FZ+DN+FZ16+RZ", FLUSH_FPCR),
    ]


def extra_fpcr_variants() -> list[tuple[str, int]]:
    """More modes for the rows only an SVE host executes: flushing without
    rounding toward zero, the half-precision controls alone and together,
    and each flush control by itself."""
    return [
        ("FZ+DN+RZ", FZ_DN | 3 << 22),
        ("FZ+DN+FZ16", FZ_DN | FZ16),
        ("FZ", 0x0100_0000),
        ("DN", 0x0200_0000),
        ("AHP", AHP),
        ("AHP+FZ16", AHP | FZ16),
    ]


# The operand fields of rows the encoding table lists with no operands
# (their registers are Zd or Zdn, Zn or Zm at bits 4:0, 9:5 and 20:16).
OPERAND_FIELDS = {
    "bdep_z_zz_": (0, 5, 16),
    "bext_z_zz_": (0, 5, 16),
    "bgrp_z_zz_": (0, 5, 16),
    "sm4e_z_zz_": (0, 5),
    "sm4ekey_z_zz_": (0, 5, 16),
}
SIZE_RUNS = ((22, 2), (22, 1), (23, 1))
FFR_PATTERNS = (
    ("all-true", b"\xff\xff"),
    ("all-false", b"\x00\x00"),
    ("alternate", b"\x55\x55"),
    ("alternate-high", b"\xaa\xaa"),
    ("low half", b"\xff\x00"),
    ("high half", b"\x00\xff"),
    ("ends", b"\x01\x80"),
)


def effective_row(row):
    """The row, with the operands OPERAND_FIELDS gives where the table has
    none."""
    fields = OPERAND_FIELDS.get(row.encoding)
    if fields is None or row.operands:
        return row
    segments = table_module.Segment
    operands = tuple(
        table_module.Operand("z", 1, 1, (segments(low, 5, 0, True),)) for low in fields
    )
    return dataclasses.replace(row, operands=operands)


def cloud_only(row) -> bool:
    """Whether only an SVE host executes the row outside streaming mode (the
    rows the archive covers most thoroughly)."""
    return not row.requirement and bool(
        row.non_streaming_requirement or row.encoding in OPERAND_FIELDS
    )


def row_drafts(row, index_by_word) -> list[Draft]:
    row = effective_row(row)
    counter = iter(range(1 << 30))
    drafts: list[Draft] = []
    witness = row.witness
    low = sme.allocate(row, witness, list(range(len(row.operands))), False)
    seen = {low}
    cloud = cloud_only(row)

    def add_word(word: int, variant: str, **kwargs) -> Draft:
        draft = fresh(row, word, variant, next(counter), **kwargs)
        undefined = sme.undefined_everywhere(index_by_word, word)
        draft.undefined = undefined
        if row.memory is not None and row.memory.shape != "prefetch" and not undefined:
            for number, value in memory_registers(row, word, MIDDLE).items():
                draft.state.x[number] = value
            draft.regions = (wire.Region(G, WIDE, READ_WRITE, seed=1),)
            if row.memory.shape in GATHER_SHAPES:
                # The index or base vector names addresses in the region, so
                # a case that is not about the addresses still accesses
                # memory in every active lane.
                draft.state.z.update(gather_vectors(row, word, draft.stream, "in-range"))
        drafts.append(draft)
        return draft

    def sweep(wit: int, tag: str) -> None:
        """Registers, data, predicates and fields around one word."""
        prefix = f"{tag} " if tag else ""
        base = sme.allocate(row, wit, list(range(len(row.operands))), False)
        seen.add(base)
        for name, order, high in operand_orders(row):
            word = sme.allocate(row, wit, order, high)
            if word in seen and name != "low":
                continue
            seen.add(word)
            add_word(word, f"{prefix}registers {name}", predicates="all")
        aliased = alias_word(row, base)
        if aliased is not None:
            add_word(
                aliased, f"{prefix}operands on one register", predicates="random", nzcv=0xF000_0000
            )
        for width in (1, 2, 4, 8):
            add_word(
                base, f"{prefix}integer edge {width}", data=f"integer:{width}", predicates="all"
            )
        if floating(row):
            for width in (2, 4, 8):
                add_word(
                    base, f"{prefix}floating edge {width}", data=f"float:{width}", predicates="all"
                )
                add_word(
                    base,
                    f"{prefix}floating edge {width}, random predicate",
                    data=f"float:{width}",
                    predicates="random",
                )
            for name, fpcr in fpcr_variants(row):
                add_word(base, f"{prefix}FPCR {name}", data="float:4", predicates="all", fpcr=fpcr)
                add_word(
                    base, f"{prefix}FPCR {name}, half", data="float:2", predicates="all", fpcr=fpcr
                )
        add_word(base, f"{prefix}sparse", data="sparse", predicates="all")
        if sme.predicated(row):
            for profile in PREDICATE_PROFILES[1:]:
                add_word(base, f"{prefix}predicate {profile}", predicates=profile)
        for run in sme.free_runs(row):
            start, width = run
            values = (
                range(1 << width)
                if width <= 3
                else (0, (1 << width) - 1, 0x15 & ((1 << width) - 1))
            )
            for value in values:
                word = sme.with_run(base, run, value)
                found = index_by_word.row_for(word)
                if found is not None and found.index != row.index:
                    continue
                if word in seen:
                    continue
                seen.add(word)
                add_word(
                    word,
                    f"{prefix}bits {start + width - 1}:{start} = {value:#x}",
                    predicates="random",
                )
        if row.encoding in sme.BITMASK_ROWS:
            for value in (0x103F, 0x003E, 0x003F, 0x003D, 0x003B, 0x0037, 0x002F, 0x001F):
                add_word(
                    sme.with_run(base, (5, 13), value),
                    f"{prefix}reserved bitmask immediate {value:#06x}",
                )

    def deeper(wit: int, tag: str) -> None:
        """What only an SVE host can be asked, for one word of a row it
        alone executes: more FPCR modes, narrow integer data that makes
        lanes equal, predicates that name lanes of each element size, the
        coefficient of FTMAD, and the first-fault register of its readers."""
        prefix = f"{tag} " if tag else ""
        base = sme.allocate(row, wit, list(range(len(row.operands))), False)
        if floating(row):
            for name, fpcr in extra_fpcr_variants():
                for width in (2, 4, 8):
                    add_word(
                        base,
                        f"{prefix}FPCR {name}, float {width}",
                        data=f"float:{width}",
                        predicates="all",
                        fpcr=fpcr,
                    )
        for width in (1, 2, 4, 8):
            add_word(
                base, f"{prefix}small integer {width}", data=f"small:{width}", predicates="all"
            )
            add_word(
                base,
                f"{prefix}small integer {width}, random predicate",
                data=f"small:{width}",
                predicates="random",
            )
        for width in (1, 2, 4, 8):
            for fixed in ("0", "1", ""):
                add_word(
                    base,
                    f"{prefix}constant integer {width} {fixed or 'drawn'}",
                    data=f"constant:{width}:{fixed}" if fixed else f"constant:{width}",
                    predicates="all",
                )
            add_word(
                base,
                f"{prefix}constant integer {width}, random predicate",
                data=f"constant:{width}",
                predicates="random",
            )
        for number in range(3):
            add_word(base, f"{prefix}random data {number}", predicates="all")
            add_word(base, f"{prefix}random data {number}, random predicate", predicates="random")
        if sme.predicated(row):
            for size in (2, 4, 8):
                for pattern in ("even", "odd", "first", "second", "last"):
                    add_word(
                        base,
                        f"{prefix}lanes of {size} bytes: {pattern}",
                        predicates=f"lanes:{size}:{pattern}",
                    )
        if row.encoding.startswith("ftmad"):
            for coefficient in range(8):
                word = sme.with_run(base, (16, 3), coefficient)
                for width in (2, 4, 8):
                    for mode, fpcr in (("", 0), (" RZ", 3 << 22), (" FZ+DN", FZ_DN)):
                        add_word(
                            word,
                            f"{prefix}coefficient {coefficient}, float {width}{mode}",
                            data=f"float:{width}",
                            predicates="all",
                            fpcr=fpcr,
                        )
                add_word(word, f"{prefix}coefficient {coefficient}", predicates="all")
        if re.match(r"^(rdffr|setffr|wrffr)", row.encoding):
            for name, ffr in FFR_PATTERNS:
                for profile in ("all", "none", "alternate", "random"):
                    add_word(
                        base,
                        f"{prefix}first-fault register {name}, predicate {profile}",
                        predicates=profile,
                    ).state.ffr = ffr

    sweep(witness, "")
    if row.memory is not None:
        drafts.extend(memory_drafts(row, low, counter))
    variants = []
    if cloud:
        for run in sme.free_runs(row):
            if run not in SIZE_RUNS:
                continue
            for value in range(1 << run[1]):
                word = sme.with_run(witness, run, value)
                if word == witness or any(word == other for _, other in variants):
                    continue
                found = index_by_word.row_for(word)
                if found is not None and found.index == row.index:
                    variants.append((f"size {run[0] + run[1] - 1}:{run[0]} = {value}", word))
        for tag, word in variants:
            sweep(word, tag)
        for tag, word in [("", witness), *variants]:
            deeper(word, tag)
    return drafts


@functools.cache
def table():
    return table_module.load()


@functools.cache
def drafts() -> tuple[Draft, ...]:
    tab = table()
    index = sme.RowIndex(tab)
    out: list[Draft] = []
    for row in tab.rows:
        if row.stable_id.startswith("SVE"):
            out.extend(row_drafts(row, index))
    return tuple(out)


def case_of(draft: Draft) -> wire.Case:
    return wire.Case(words=draft.words, state=draft.state, regions=draft.regions)


def request_bytes() -> bytes:
    return wire.write_request([case_of(draft) for draft in drafts()])


# --------------------------------------------------------------------------
# Archive


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def summarize(host: dict, cases, results) -> dict:
    events = collections.Counter(result.event for result in results)
    rows = collections.defaultdict(collections.Counter)
    for draft, result in zip(drafts(), results, strict=True):
        rows[draft.row.stable_id][result.event] += 1
    legal = sum(1 for counts in rows.values() if counts["system-call"] or counts["memory-fault"])
    return {
        "events": dict(sorted(events.items())),
        "rows": len(rows),
        "rows_executed": legal,
        "host_vl": host["vl"],
    }


def compare(first: bytes, second: bytes) -> tuple[list[int], list[int]]:
    """The indices of the cases whose two runs differ, and of those that
    differ only in the level of a translation fault."""
    cases = [case_of(draft) for draft in drafts()]
    _host, one = wire.read_response(first, cases)
    _host, two = wire.read_response(second, cases)
    differing = [i for i, (a, b) in enumerate(zip(one, two, strict=True)) if a != b]
    level = [i for i in differing if wire.translation_level_only(one[i], two[i])]
    return [i for i in differing if i not in level], level


def archive(options: argparse.Namespace) -> int:
    request = request_bytes()
    first = pathlib.Path(options.response).read_bytes()
    second = pathlib.Path(options.repeat).read_bytes()
    cases = [case_of(draft) for draft in drafts()]
    host, results = wire.read_response(first, cases)
    unstable, level = compare(first, second)
    output = pathlib.Path(options.output)
    output.mkdir(parents=True, exist_ok=True)
    (output / "response.xz").write_bytes(lzma.compress(first, preset=9 | lzma.PRESET_EXTREME))
    manifest = {
        "schema": SCHEMA,
        "script": SITE,
        "inputs": native_archive.freeze([native_archive.TABLE_NAME]),
        "cases": len(cases),
        "request_sha256": digest(request),
        "request_bytes": len(request),
        "response_sha256": digest(first),
        "response_bytes": len(first),
        "host": native_archive.host_record(host, options.host),
        "runs": 2,
        "unstable_cases": unstable,
        "translation_level_cases": level,
        "summary": summarize(host, cases, results),
    }
    (output / "manifest.json").write_text(json.dumps(manifest, indent=1, sort_keys=True) + "\n")
    print(
        f"{len(cases)} cases; {len(unstable)} differ between the runs "
        f"({len(level)} only in a translation fault's level); "
        f"response.xz {(output / 'response.xz').stat().st_size} bytes"
    )
    return 0


def load_archive(path: pathlib.Path):
    manifest = json.loads((path / "manifest.json").read_text())
    response = lzma.decompress((path / "response.xz").read_bytes())
    return manifest, response


def archive_failures(manifest: dict, response: bytes) -> list[str]:
    """What is wrong with an archive's response and manifest, against the
    request this script writes from the inputs in force."""
    request = request_bytes()
    cases = [case_of(draft) for draft in drafts()]
    host, results = wire.read_response(response, cases)
    failures = native_archive.manifest_failures(manifest, request, response, host)
    failures += native_archive.stale_failures(results)
    if sorted(manifest.get("inputs", {})) != [native_archive.TABLE_NAME]:
        failures.append("the manifest does not list the encoding table as an input")
    if len(cases) != manifest["cases"]:
        failures.append("case count")
    if manifest["unstable_cases"]:
        failures.append("the archive records cases that differ between the runs")
    if summarize(host, cases, results) != manifest["summary"]:
        failures.append("the summary is not the response's")
    for index in manifest.get("translation_level_cases", []):
        result = results[index]
        if result.event != "memory-fault" or result.esr & 0x3C != wire.TRANSLATION_FAULT:
            failures.append(f"case {index} is not a translation fault")
    return failures


def check(options: argparse.Namespace) -> int:
    path = pathlib.Path(options.archive)
    manifest, response = load_archive(path)
    try:
        with native_archive.using(manifest["inputs"], table, drafts):
            failures = archive_failures(manifest, response)
    except ValueError as error:
        failures = [str(error)]
    for failure in failures:
        print(failure, file=sys.stderr)
    if not failures:
        print(f"{manifest['cases']} cases; request and response agree")
    return 1 if failures else 0


def write_request(options: argparse.Namespace) -> int:
    data = request_bytes()
    pathlib.Path(options.output).write_bytes(data)
    print(f"{len(drafts())} cases, {len(data)} bytes, sha256 {digest(data)}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    commands = parser.add_subparsers(dest="command", required=True)
    request = commands.add_parser("request", help="write the oracle request")
    request.add_argument("--output", required=True)
    request.set_defaults(run=write_request)
    pack = commands.add_parser("archive", help="keep a response")
    pack.add_argument("--response", required=True)
    pack.add_argument("--repeat", required=True, help="the second run's response, to compare")
    pack.add_argument("--output", default=str(ARCHIVE))
    pack.add_argument("--host", default="an arm64 Linux host with SVE2 (Neoverse V2)")
    pack.set_defaults(run=archive)
    verify = commands.add_parser("check", help="verify an archive")
    verify.add_argument("archive", nargs="?", default=str(ARCHIVE))
    verify.set_defaults(run=check)
    options = parser.parse_args()
    return options.run(options)


if __name__ == "__main__":
    sys.exit(main())
