# SPDX-License-Identifier: GPL-2.0-or-later
"""The request and response formats of sve_native_oracle.cpp.

The oracle runs the cases of a request on an arm64 Linux host with FEAT_SVE,
at a vector length of 16 bytes and outside streaming mode, and answers with
what the hardware did. This module writes the request and reads the response;
tools/arm64-tests/sve-native-corpus.py authors the cases and
tests/tooling/arm64/test_native_oracle_archives.py checks the formats against
recorded data.

Request (little-endian):

    "UMLSVEQ\\0" u32 version, u32 vl, u32 count, [blobs,] count * case
    blobs  = u32 n, n * (u32 size, size bytes)             (version 2 only)
    case   = u32 words, u32 entry, words * u32, state, u8 regions, region*
    state  = u32 X mask (bit i: Xi, bit 31: SP), each set one follows as u64;
             u32 nzcv, u32 fpcr, u32 fpsr;
             u32 Z mask, 16 bytes per set Z; u16 P mask, 2 bytes per set P;
             u8 FFR flag, then 2 bytes
    region = u64 address, u32 size, u8 flags (1 readable, 2 writable,
             0x80 explicit, 0x40 blob), then size bytes if explicit, u32 blob
             index if a blob (version 2), else u32 seed

`entry` is the index of the word the case starts at. A state is encoded
against the base fills below, which the oracle holds too. A region without
explicit bytes holds byte fill_hash(seed * 0x01000193 + offset) at each
offset. The oracle replaces every SVC #0 word with BRK #7, which ends the
case as a system call.

Response:

    "UMLSVER\\0" u32 version=1, u32 vl, u64 AT_HWCAP, u64 AT_HWCAP2, u64 MIDR,
    u32 count, count * result
    result = u32 event, u32 pc offset, u64 fault address, u32 ESR,
             u32 signal, u32 si_code, u8 SVE registers in the frame, state,
             per request region: u32 runs, runs * (u32 offset, u32 length,
             bytes)

A response state is encoded against its case's initial state: the registers
that differ, then NZCV, FPCR and FPSR (always), the Z registers that
differ, the P registers that differ, and FFR if it differs. Events are
numbered as in the corpus pack, with 8 for a run the oracle could not
attribute. The pc offset is the final PC less the code page's base, or
0xffffffff outside it.
"""

from __future__ import annotations

import functools
import struct
import sys
from dataclasses import dataclass, field, replace

sys.dont_write_bytecode = True

REQUEST_MAGIC = b"UMLSVEQ\0"
RESPONSE_MAGIC = b"UMLSVER\0"
REQUEST_VERSION = 1
REQUEST_VERSION_BLOBS = 2
RESPONSE_VERSION = 1
VL = 16
SVC = 0xD400_0001
SENTINEL = 0xD420_00E0  # BRK #7, which the oracle runs each SVC as
CODE_BASE = 0x4F00_0000
EVENTS = {
    0: "system-call",
    1: "memory-fault",
    3: "illegal-instruction",
    4: "breakpoint",
    5: "floating-point-trap",
    8: "fatal",
}
REGION_READABLE = 1
REGION_WRITABLE = 2
REGION_EXPLICIT = 0x80
REGION_BLOB = 0x40
SIGNALS = {4: "SIGILL", 5: "SIGTRAP", 7: "SIGBUS", 8: "SIGFPE", 11: "SIGSEGV", 14: "SIGALRM"}


def fill_hash(index: int) -> int:
    return ((index * 0x9E3779B1) & 0xFFFFFFFF) >> 24


@functools.cache
def region_fill(seed: int, size: int) -> bytes:
    start = (seed * 0x01000193) & 0xFFFFFFFF
    return bytes(fill_hash((start + offset) & 0xFFFFFFFF) for offset in range(size))


def base_x(index: int) -> int:
    index &= 31
    return 0x5EED_0000_0000_0000 | index << 40 | 0x0101_0101 * (index + 1)


def base_z(index: int) -> bytes:
    index &= 31
    return bytes((((index * 16 + byte) * 0x9D) + 0x3B) & 0xFF for byte in range(16))


def base_p(index: int) -> bytes:
    return bytes(fill_hash(0x2000 | index << 5 | byte) for byte in range(2))


def base_ffr() -> bytes:
    return bytes([fill_hash(0x3000), fill_hash(0x3001)])


@dataclass
class State:
    """A sparse state: the entries a case sets over the base fill."""

    x: dict[int, int] = field(default_factory=dict)  # 31 is SP
    nzcv: int = 0
    fpcr: int = 0
    fpsr: int = 0
    z: dict[int, bytes] = field(default_factory=dict)
    p: dict[int, bytes] = field(default_factory=dict)
    ffr: bytes | None = None


@dataclass(frozen=True)
class Region:
    address: int
    size: int
    flags: int
    seed: int = 0
    data: bytes | None = None
    blob: int | None = None  # an index into the request's blob table

    def initial(self, blobs: tuple[bytes, ...] = ()) -> bytes:
        if self.blob is not None:
            return blobs[self.blob]
        return self.data if self.data is not None else region_fill(self.seed, self.size)


@dataclass
class Case:
    words: tuple[int, ...]
    entry: int = 0
    state: State = field(default_factory=State)
    regions: tuple[Region, ...] = ()


@dataclass
class Result:
    event: str
    pc_offset: int
    fault_address: int
    esr: int
    signal: int
    si_code: int
    sve_registers: bool
    state: State  # the registers that differ from the case's initial state
    runs: tuple[tuple[tuple[int, bytes], ...], ...]


@dataclass
class Dense:
    x: list[int]
    nzcv: int
    fpcr: int
    fpsr: int
    z: list[bytes]
    p: list[bytes]
    ffr: bytes

    @classmethod
    def base(cls) -> Dense:
        return Dense(
            x=[base_x(i) for i in range(32)],
            nzcv=0,
            fpcr=0,
            fpsr=0,
            z=[base_z(i) for i in range(32)],
            p=[base_p(i) for i in range(16)],
            ffr=base_ffr(),
        )

    def apply(self, state: State) -> Dense:
        x, z, p = list(self.x), list(self.z), list(self.p)
        for i, value in state.x.items():
            x[i] = value
        for i, value in state.z.items():
            z[i] = value
        for i, value in state.p.items():
            p[i] = value
        return Dense(
            x=x,
            nzcv=state.nzcv,
            fpcr=state.fpcr,
            fpsr=state.fpsr,
            z=z,
            p=p,
            ffr=state.ffr if state.ffr is not None else self.ffr,
        )


def _put_state(out: bytearray, state: State) -> None:
    out += struct.pack("<I", sum(1 << i for i in state.x))
    for i in sorted(state.x):
        out += struct.pack("<Q", state.x[i])
    out += struct.pack("<III", state.nzcv, state.fpcr, state.fpsr)
    out += struct.pack("<I", sum(1 << i for i in state.z))
    for i in sorted(state.z):
        out += state.z[i]
    out += struct.pack("<H", sum(1 << i for i in state.p))
    for i in sorted(state.p):
        out += state.p[i]
    out += b"\0" if state.ffr is None else b"\1" + state.ffr


def write_request(cases: list[Case], blobs: tuple[bytes, ...] = ()) -> bytes:
    out = bytearray(REQUEST_MAGIC)
    version = REQUEST_VERSION_BLOBS if blobs else REQUEST_VERSION
    out += struct.pack("<III", version, VL, len(cases))
    if blobs:
        out += struct.pack("<I", len(blobs))
        for blob in blobs:
            out += struct.pack("<I", len(blob)) + blob
    for case in cases:
        out += struct.pack("<II", len(case.words), case.entry)
        out += struct.pack(f"<{len(case.words)}I", *case.words)
        _put_state(out, case.state)
        out += struct.pack("<B", len(case.regions))
        for region in case.regions:
            explicit = region.data is not None
            flag = REGION_BLOB if region.blob is not None else REGION_EXPLICIT if explicit else 0
            out += struct.pack("<QIB", region.address, region.size, region.flags | flag)
            if region.blob is not None:
                out += struct.pack("<I", region.blob)
            else:
                out += region.data if explicit else struct.pack("<I", region.seed)
    return bytes(out)


class _Reader:
    def __init__(self, data: bytes) -> None:
        self.data = data
        self.offset = 0

    def take(self, size: int) -> bytes:
        if self.offset + size > len(self.data):
            raise ValueError("truncated oracle data")
        chunk = self.data[self.offset : self.offset + size]
        self.offset += size
        return chunk

    def unpack(self, form: str):
        values = struct.unpack("<" + form, self.take(struct.calcsize("<" + form)))
        return values if len(values) > 1 else values[0]


def _get_state(reader: _Reader) -> State:
    state = State()
    mask = reader.unpack("I")
    for i in range(32):
        if mask >> i & 1:
            state.x[i] = reader.unpack("Q")
    state.nzcv, state.fpcr, state.fpsr = reader.unpack("III")
    mask = reader.unpack("I")
    state.z = {i: reader.take(16) for i in range(32) if mask >> i & 1}
    mask = reader.unpack("H")
    state.p = {i: reader.take(2) for i in range(16) if mask >> i & 1}
    if reader.unpack("B"):
        state.ffr = reader.take(2)
    return state


def read_request(data: bytes) -> tuple[list[Case], tuple[bytes, ...]]:
    """The cases and blobs of a request; the inverse of write_request."""
    reader = _Reader(data)
    if reader.take(8) != REQUEST_MAGIC:
        raise ValueError("not an oracle request")
    version, vl, count = reader.unpack("III")
    if version not in (REQUEST_VERSION, REQUEST_VERSION_BLOBS) or vl != VL:
        raise ValueError("unsupported request")
    blobs = []
    if version == REQUEST_VERSION_BLOBS:
        for _ in range(reader.unpack("I")):
            blobs.append(reader.take(reader.unpack("I")))
    cases = []
    for _ in range(count):
        words, entry = reader.unpack("II")
        program = tuple(struct.unpack(f"<{words}I", reader.take(4 * words)))
        state = _get_state(reader)
        regions = []
        for _ in range(reader.unpack("B")):
            address, size, flags = reader.unpack("QIB")
            if flags & REGION_BLOB:
                regions.append(Region(address, size, flags & ~REGION_BLOB, blob=reader.unpack("I")))
            elif flags & REGION_EXPLICIT:
                regions.append(
                    Region(address, size, flags & ~REGION_EXPLICIT, data=reader.take(size))
                )
            else:
                regions.append(Region(address, size, flags, seed=reader.unpack("I")))
        cases.append(Case(program, entry, state, tuple(regions)))
    if reader.offset != len(data):
        raise ValueError("trailing bytes in the oracle request")
    return cases, tuple(blobs)


def region_counts(cases: list[Case]) -> list[int]:
    return [len(case.regions) for case in cases]


def read_response(data: bytes, cases: list[Case] | list[int]) -> tuple[dict, list[Result]]:
    """The host and the results of a response. cases are the request's
    cases, or just how many regions each has (region_counts)."""
    shape = [case if isinstance(case, int) else len(case.regions) for case in cases]
    reader = _Reader(data)
    if reader.take(8) != RESPONSE_MAGIC:
        raise ValueError("not an oracle response")
    version, vl = reader.unpack("II")
    hwcap, hwcap2, midr = reader.unpack("QQQ")
    count = reader.unpack("I")
    if version != RESPONSE_VERSION or count != len(shape):
        raise ValueError("the oracle response does not answer this request")
    host = {"vl": vl, "hwcap": hwcap, "hwcap2": hwcap2, "midr": midr}
    results = []
    for regions in shape:
        event, pc_offset, fault_address, esr, signal, si_code = reader.unpack("IIQIII")
        sve = bool(reader.unpack("B"))
        state = _get_state(reader)
        runs = []
        for _region in range(regions):
            region_runs = []
            for _ in range(reader.unpack("I")):
                offset, length = reader.unpack("II")
                region_runs.append((offset, reader.take(length)))
            runs.append(tuple(region_runs))
        results.append(
            Result(
                EVENTS.get(event, f"event-{event}"),
                pc_offset,
                fault_address,
                esr,
                signal,
                si_code,
                sve,
                state,
                tuple(runs),
            )
        )
    if reader.offset != len(data):
        raise ValueError("trailing bytes in the oracle response")
    return host, results


TRANSLATION_FAULT = 0x04  # DFSC bits 5:2 of a translation fault; bits 1:0 give its level


def translation_level_only(one: Result, two: Result) -> bool:
    """Whether two runs of a case differ only in the level of a translation
    fault: which page-table levels exist near an unmapped address depends on
    where the kernel placed the process's stack and libraries."""
    return (
        one.event == two.event == "memory-fault"
        and one.esr != two.esr
        and one.esr & 0x3C == two.esr & 0x3C == TRANSLATION_FAULT
        and (one.esr ^ two.esr) & ~3 == 0
        and replace(one, esr=two.esr) == two
    )


def final_state(case: Case, result: Result) -> Dense:
    """The registers a case ended with, whole."""
    initial = Dense.base().apply(case.state)
    final = initial.apply(
        State(
            x=result.state.x,
            nzcv=result.state.nzcv,
            fpcr=result.state.fpcr,
            fpsr=result.state.fpsr,
            z=result.state.z,
            p=result.state.p,
            ffr=result.state.ffr,
        )
    )
    return final


def final_memory(case: Case, result: Result, blobs: tuple[bytes, ...] = ()) -> list[bytes]:
    """The bytes each region held at the end."""
    memory = []
    for region, runs in zip(case.regions, result.runs, strict=True):
        data = bytearray(region.initial(blobs))
        for offset, chunk in runs:
            data[offset : offset + len(chunk)] = chunk
        memory.append(bytes(data))
    return memory


__all__ = [name for name in dir() if not name.startswith("_")]
