#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Replay the A64 corpus on a second hardware family and compare.

The corpus's expectations come from architecture derivation and from Apple
hosts. An arm64 Linux host with SVE2 (a Neoverse V2) is independent
hardware: it runs the corpus cases whose instructions it implements with
its own ALUs, FP unit and crypto units, so a result that differs from a
case's expectation is a finding about the corpus, the host or an
implementation-defined behaviour, and a case that the host runs where the
virtual CPU omits the feature records what the architecture says there.

    native-corpus-replay.py request --pack P --output replay.request
    sve_native_oracle replay.request replay.response     (on the SVE host)
    native-corpus-replay.py compare --pack P --response replay.response \\
        [--repeat replay.again]

P is the pack tools/instruction-corpus/source.py generates from
tests/unit/arm64/corpus/source. A case is replayed when it ends in a system
call, a memory fault or an illegal instruction, holds only X, V, NZCV, FPCR,
FPSR and data regions the host can map (the harness's exclusive-monitor
state counts only for a program with a load/store-exclusive word, and Linux
always ignores the top byte), has no validator, needs only features the
host has, and its program holds no system instruction beyond
hints, barriers, cache maintenance and accesses to NZCV, FPCR and FPSR. The
oracle runs each SVC #0 as BRK #7; a program with any other SVC is not
replayed. The case's data regions are loaded from the pack's blobs.

`compare` classifies each replayed case: the same result, the same event
with different registers or memory, or a different event, and attributes
each difference to its record's producer. It reads two responses to
separate a result that changes between runs. The comparison covers the event,
the fault address, X, V, NZCV, FPCR, FPSR and memory; it does not see the pc,
the retired count, the access kind, the syndrome, DIT, TLS or the exclusive
monitor. A rule in `explain` applies only to the events and fields it names.

`archive` keeps the request and the differences table beside the response.
`check` decodes the response against the kept request, recounts the table and
the manifest's totals, and with `--pack` also requires the pack the archive
was captured from, rebuilds the request from it and classifies every case
again with the current rules.
"""

from __future__ import annotations

import argparse
import collections
import functools
import hashlib
import importlib.util
import json
import lzma
import pathlib
import re
import sys

sys.dont_write_bytecode = True

HERE = pathlib.Path(__file__).resolve().parent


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
corpus = _load("build_unit_corpus", HERE / "build-unit-corpus.py")

CODE_BASE = corpus.CODE_BASE
CODE_LIMIT = 0x800
# The features of the SVE host, by corpus token: ID_AA64ISAR0/1/2, PFR and
# MMFR values the host's kernel reports (AT_HWCAP and AT_HWCAP2).
HOST_FEATURES = frozenset(
    (
        "aes",
        "advanced_simd",
        "bf16",
        "bti",
        "crc32",
        "dgh",
        "dit",
        "dpb",
        "dpb2",
        "dotprod",
        "fcma",
        "fhm",
        "floating_point",
        "fp16",
        "frintts",
        "flag_m",
        "flag_m2",
        "i8mm",
        "jscvt",
        "lrcpc",
        "lrcpc2",
        "lse",
        "lse2",
        "pauth",
        "pmull",
        "rdm",
        "sb",
        "sha1",
        "sha256",
        "sha3",
        "sha512",
        "sm3",
        "sm4",
        "sve",
        "sve2",
        "sve_aes",
        "sve_pmull128",
        "sve_sha3",
    )
)
EVENTS = {"system-call", "memory-fault", "illegal-instruction"}
EVENT_NAMES = {
    "system-call": "system-call",
    "memory-fault": "memory-fault",
    "illegal-instruction": "illegal-instruction",
}


def safe_word(word: int) -> bool:
    """Whether the host may run a word with no side effect outside the
    case: no system call, no write to a system register the oracle needs."""
    if word & 0xFFE0_001F == 0xD400_0001:
        return word == wire.SVC
    if word >> 22 == 0x354:  # D5000000..D53FFFFF: the system instructions
        if word & 0xFFFF_F01F == 0xD503_201F:  # a hint
            return word not in (0xD503_205F, 0xD503_207F)  # WFE, WFI
        if word & 0xFFFF_F01F == 0xD503_301F:  # a barrier or CLREX
            return True
        if word & 0xFFF8_0000 == 0xD508_0000:  # SYS: cache maintenance
            return word >> 16 & 7 == 3 and word >> 12 & 15 in (7,)
        regs = word >> 5 & 0x7FFF
        # NZCV (S3_3_C4_C2_0), FPCR (C4_C4_0), FPSR (C4_C4_1)
        return (
            word & 0xFFD0_0000 == 0xD510_0000
            and regs in (0x5A10, 0x5A20, 0x5A21)
            or regs in (0x5A10, 0x5A20, 0x5A21)
            and word & 0xFFF0_0000 == 0xD530_0000
        )
    return True


def selection(record, case, program_words) -> str | None:
    """Why a case is not replayed, or None."""
    if record.svl:
        return "SME state"
    if case.validator is not None:
        return "validator"
    if case.event not in EVENTS:
        return f"event {case.event}"
    if any(token not in HOST_FEATURES for token in case.native):
        return "feature the host lacks"
    armed = False
    for name, value in case.initial[2]:
        if name in ("pc", "svcr", "tpidr2", "pacga_key_low", "pacga_key_high"):
            return f"initial {name}"
        if name == "tbi_enabled" and not value:
            return "top-byte ignore off"
        armed = armed or name == "exclusive_address"
    if armed and any(word >> 24 & 0x3F == 0x08 for _, word in program_words):
        return "exclusive monitor armed by the harness"
    offsets = [offset for offset, _ in program_words]
    if any(offset % 4 or offset >= CODE_LIMIT for offset in offsets):
        return "program outside the replay page"
    if case.entry % 4:
        return "unaligned entry"
    if not all(safe_word(word) for _, word in program_words):
        return "system instruction"
    for region in case.memory:
        if region.tags or region.expected_tags:
            return "allocation tags"
        if (
            region.flags & ~0x13
            or region.size % 0x1000
            or region.address % 0x1000
            or not region.flags & 3
        ):
            return "region the host cannot map"
        low, high = region.address, region.address + region.size
        if low < 0x1_0000 or high > 1 << 46 or low < 0x4F00_4000 and high > 0x4F00_0000:
            return "region the host cannot map"
    for left in range(len(case.memory)):
        for right in range(left):
            a, b = case.memory[left], case.memory[right]
            if a.address < b.address + b.size and b.address < a.address + a.size:
                return "overlapping regions"
    return None


def pack_cases(pack: pathlib.Path):
    """(record, program words, case) for every record case, in order."""
    data, _tokens = corpus.decode_pack(pack.read_bytes())
    return data


def overlay(base: dict, sparse: tuple) -> dict:
    """A state: the pack's base fills under a sparse state's entries."""
    gprs, vectors, others, _sme = sparse
    state = {
        "gpr": list(base["gpr"]),
        "vectors": list(base["vectors"]),
        "nzcv": base["nzcv"],
        "fpcr": base["fpcr"],
        "fpsr": base["fpsr"],
    }
    for index, value in gprs:
        state["gpr"][index] = value
    for index, value in vectors:
        state["vectors"][index] = value
    for name, value in others:
        if name in ("nzcv", "fpcr", "fpsr"):
            state[name] = value
    return state


def initial_state(case) -> dict:
    return overlay(
        {
            "gpr": list(corpus.FILL_REGISTERS),
            "vectors": list(corpus.FILL_VECTORS),
            "nzcv": 0,
            "fpcr": 0,
            "fpsr": 0,
        },
        case.initial,
    )


def case_state(case) -> wire.State:
    initial = initial_state(case)
    state = wire.State()
    for index in range(32):
        if initial["gpr"][index] != corpus.FILL_REGISTERS[index]:
            state.x[index] = initial["gpr"][index]
    for index in range(32):
        vector = initial["vectors"][index]
        # A vector register's upper bytes are zero at a length of 16 bytes.
        if vector != wire.base_z(index):
            state.z[index] = vector
    state.nzcv = initial["nzcv"] & 0xF000_0000
    state.fpcr = initial["fpcr"]
    state.fpsr = initial["fpsr"]
    return state


def dense_words(case) -> tuple[int, ...]:
    top = max(offset for offset, _ in case.words) // 4
    words = [0xD420_0240] * (top + 1)  # BRK #0x12: the oracle's filler
    for offset, word in case.words:
        words[offset // 4] = word
    return tuple(words)


def blob_table(corpus_data, chosen):
    """The distinct blobs the chosen cases' regions use, in first-use order,
    and the digest each maps to."""
    order: dict[str, int] = {}
    for _record, _case in chosen:
        for region in _case.memory:
            order.setdefault(region.blob, len(order))
    return order


def build(pack: pathlib.Path):
    data = pack_cases(pack)
    chosen = []
    skipped = collections.Counter()
    for record in data.records:
        for program, case in record.cases:
            words = record.programs[program][1]
            reason = selection(record, case, words)
            if reason is None:
                chosen.append((record, case))
            else:
                skipped[reason] += 1
    order = blob_table(data, chosen)
    cases = []
    for _record, case in chosen:
        regions = tuple(
            wire.Region(r.address, r.size, r.flags & 3, blob=order[r.blob]) for r in case.memory
        )
        cases.append(wire.Case(dense_words(case), case.entry // 4, case_state(case), regions))
    blobs = tuple(data.blobs[digest] for digest in order)
    return data, chosen, cases, blobs, skipped


@functools.lru_cache(maxsize=1)
def built(pack: str):
    """build() of a pack file the caller does not change meanwhile."""
    return build(pathlib.Path(pack))


def request(options: argparse.Namespace) -> int:
    _data, chosen, cases, blobs, skipped = build(pathlib.Path(options.pack))
    out = wire.write_request(cases, blobs)
    pathlib.Path(options.output).write_bytes(out)
    print(
        f"{len(cases)} cases replayed, {len(out)} bytes, sha256 {hashlib.sha256(out).hexdigest()}"
    )
    for reason, count in skipped.most_common():
        print(f"  skipped {count}: {reason}")
    return 0


def expected_memory(region, blobs) -> bytes:
    data = bytearray(blobs[region.blob])
    for offset, chunk in region.runs:
        data[offset : offset + len(chunk)] = chunk
    return bytes(data)


def expected_state(case) -> dict:
    return overlay(initial_state(case), case.expected)


def native_difference(
    case, wire_case, result, request_blobs, blobs
) -> list[tuple[str, object, object]]:
    """What differs between the host's result and the case's expectation,
    as (field, host value, expected value)."""
    if result.event != case.event:
        return [("event", result.event, case.event)]
    if result.event == "illegal-instruction":
        return []
    differences = []
    final = wire.final_state(wire_case, result)
    expected = expected_state(case)
    if (
        result.event == "memory-fault"
        and case.fault is not None
        and result.fault_address != case.fault[0]
    ):
        differences.append(("fault", result.fault_address, case.fault[0]))
    for index in range(32):
        if final.x[index] != expected["gpr"][index]:
            differences.append((f"x{index}", final.x[index], expected["gpr"][index]))
    for index in range(32):
        if final.z[index] != expected["vectors"][index]:
            differences.append(
                (f"v{index}", final.z[index].hex(), expected["vectors"][index].hex())
            )
    for name, got, want in (
        ("nzcv", final.nzcv, expected["nzcv"] & NZCV),
        ("fpcr", final.fpcr, expected["fpcr"]),
        ("fpsr", final.fpsr, expected["fpsr"]),
    ):
        if got != want:
            differences.append((name, got, want))
    memory = wire.final_memory(wire_case, result, request_blobs)
    for region, native in zip(case.memory, memory, strict=True):
        if native != expected_memory(region, blobs):
            differences.append(("memory", region.address, region.address))
    return differences


def describe(found) -> list[str]:
    return [
        f"{field} {got:#x} for {want:#x}" if isinstance(got, int) else f"{field} {got} for {want}"
        for field, got, want in found
    ]


# What the host's own implementation explains, by rule. A difference no rule
# explains is a finding to read. The writable masks are what the host's
# kernel reports (linux_cpu_snapshot).
NZCV = 0xF000_0000
HOST_FPCR_MASK = 0x07C8_0000
HOST_FPSR_MASK = 0xF800_009F
HOST_FPSR_EXTRA = 0xF000_0000
MASKS = {"fpcr": HOST_FPCR_MASK, "fpsr": HOST_FPSR_MASK}
CSSC_MOPS = re.compile(
    r"mops|min-max|bit-(allocation|behavior)|bc-cond|"
    r"lowered",
    re.I,
)
CSSC_MOPS_NAME = re.compile(r"CPY|SET|SMAX|UMAX|SMIN|UMIN|CTZ|CNT|ABS")
SBO = re.compile(r"reserved|multiply|ordered-allocation|exclusive")


def explain(record, case, result, found) -> str | None:
    """The rule that explains a difference, or None."""
    name, producer = case.name, record.producer
    fields = [field for field, _, _ in found]
    if fields == ["event"]:
        if producer.startswith("arm64-absent-") and case.event == "illegal-instruction":
            return "the virtual CPU omits a feature the host implements"
        if result.event == "illegal-instruction" and (
            CSSC_MOPS.search(producer) or CSSC_MOPS_NAME.search(name)
        ):
            return "FEAT_CSSC or FEAT_MOPS, which the host lacks"
        if (
            case.event == "illegal-instruction"
            and result.event in ("system-call", "memory-fault")
            and SBO.search(name + producer)
        ):
            return "a should-be-one field: UNDEFINED or ignored by choice"
        if case.event == "memory-fault" and result.event == "breakpoint":
            if "code-page-is-immutable" in name:
                return "the oracle's code page is writable"
        if (
            case.event == "memory-fault"
            and result.event == "system-call"
            and ("tbi" in producer or "top-byte ignore off" in name)
        ):
            return "the host always ignores the top byte"
        if (
            case.event == "memory-fault"
            and result.event == "system-call"
            and re.search(r"permission|protected", name)
        ):
            return "a write-only page, which the host cannot map"
        if case.event == "memory-fault" and result.event == "system-call" and "literal" in producer:
            return "the oracle's code page is 16 KiB, the guest's 4 KiB"
        if re.search(r"^dc-|dc_operation|ic_ivau|IC IVAU", name + producer):
            return "the host's cache maintenance faults differ"
        return None
    if all(field in MASKS or field.startswith("x") for field in fields) and any(
        field in MASKS for field in fields
    ):
        # A register or status field differs only in bits the host does not
        # implement, whether read directly or through MRS.
        if all(
            field not in MASKS or got == want & MASKS[field] for field, got, want in found
        ) and all(
            not field.startswith("x") or any(got == want & mask for mask in MASKS.values())
            for field, got, want in found
        ):
            return "FPCR or FPSR bits the host does not implement"
    if (
        all(field in MASKS or field.startswith("x") for field in fields)
        and "fpsr" in fields
        and all(
            got & ~want == got & HOST_FPSR_EXTRA
            and got & ~HOST_FPSR_EXTRA == want & ~HOST_FPSR_EXTRA
            for field, got, want in found
            if field == "fpsr"
        )
        and all(got == want & HOST_FPCR_MASK for field, got, want in found if field == "fpcr")
    ):
        # The host keeps FPSR's N, Z, C and V (AArch32 flags), which the
        # Apple hosts read as zero.
        return "FPSR bits 31:28, which the host keeps and the Apple hosts read as zero"
    if fields == ["memory"] and case.event == "memory-fault":
        return "a faulting store's partial write is implementation defined"
    if fields == ["fault"]:
        got, want = found[0][1:]
        if got == want & 0x00FF_FFFF_FFFF_FFFF:
            return "the host reports the fault address without its tag"
        if re.search(r"cache-zero", name) and got >> 6 == want >> 6:
            return "the fault address of DC ZVA is anywhere in the block"
    both_system_calls = case.event == result.event == "system-call"
    if (
        both_system_calls
        and "memory" in fields
        and all(field == "memory" or field.startswith("x") for field in fields)
        and re.search(r"(invalidates|invalidation)", name)
    ):
        return "an atomic of the same PE leaves the exclusive monitor"
    if (
        both_system_calls
        and all(field[0] in "xv" for field in fields)
        and re.search(r"code page", name)
    ):
        return "the oracle runs SVC #0 as BRK #7"
    return None


def compare(options: argparse.Namespace) -> int:
    data, chosen, cases, blobs, _skipped = build(pathlib.Path(options.pack))
    response = pathlib.Path(options.response).read_bytes()
    _host, results = wire.read_response(response, cases)
    unstable: set[int] = set()
    if options.repeat:
        _host, again = wire.read_response(pathlib.Path(options.repeat).read_bytes(), cases)
        unstable = {i for i, (a, b) in enumerate(zip(results, again, strict=True)) if a != b}
    report = []
    reasons = collections.Counter()
    totals = collections.Counter()
    by_producer: dict[str, collections.Counter] = collections.defaultdict(collections.Counter)
    shown: dict[str, list] = collections.defaultdict(list)
    for index, ((record, case), wire_case, result) in enumerate(
        zip(chosen, cases, results, strict=True)
    ):
        found = native_difference(case, wire_case, result, blobs, data.blobs)
        kind = "same" if not found else "event" if found[0][0] == "event" else "state"
        if index in unstable:
            kind = "unstable"
        reason = explain(record, case, result, found) if found else None
        if found and kind != "unstable":
            kind = "explained" if reason else kind
        totals[kind] += 1
        if reason:
            reasons[reason] += 1
        by_producer[record.producer][kind] += 1
        if found:
            report.append(
                "\t".join(
                    (
                        record.producer,
                        case.name,
                        case.event,
                        result.event,
                        kind,
                        "; ".join(describe(found)[:6]),
                        reason or "",
                    )
                )
            )
        if found and not reason and len(shown[record.producer]) < options.sample:
            shown[record.producer].append((case.name, describe(found)[:3]))
    if options.report:
        pathlib.Path(options.report).write_text("\n".join(report) + "\n")
    print(json.dumps({"cases": len(cases), **totals}, sort_keys=True))
    for reason, count in reasons.most_common():
        print(f"  explained {count}: {reason}")
    for producer in sorted(by_producer):
        counts = by_producer[producer]
        if counts.get("event", 0) or counts.get("state", 0) or counts.get("unstable", 0):
            print(f"{producer}: {dict(counts)}")
            for name, found in shown[producer]:
                print(f"    {name}: {'; '.join(found)}")
    return 0


ARCHIVE = HERE.parents[1] / "tests/unit/arm64/native_oracle/corpus-replay"
UNSTABLE_REASON = "a store-exclusive: the monitor can be lost between its instructions at any time"


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def pack_digest(path: pathlib.Path) -> str:
    return digest(path.read_bytes())


def store_exclusive(word: int) -> bool:
    """STXR, STLXR, STXP and STLXP."""
    return word & 0x3FC0_0000 == 0x0800_0000


def classify(
    data, chosen, cases, blobs, results
) -> tuple[collections.Counter, collections.Counter, list[str]]:
    """The totals, the reasons and the differences table of a response: every
    replayed case that differs from its expectation, with the rule that
    explains it."""
    totals = collections.Counter()
    reasons = collections.Counter()
    lines = []
    for index, ((record, case), wire_case, result) in enumerate(
        zip(chosen, cases, results, strict=True)
    ):
        found = native_difference(case, wire_case, result, blobs, data.blobs)
        if not found:
            totals["same"] += 1
            continue
        reason = explain(record, case, result, found)
        totals["explained" if reason else "unexplained"] += 1
        reasons[reason or "unexplained"] += 1
        lines.append(
            "\t".join(
                (
                    str(index),
                    record.producer,
                    case.name,
                    case.event,
                    result.event,
                    "; ".join(describe(found)[:6]),
                    reason or "",
                )
            )
        )
    return totals, reasons, lines


def archive(options: argparse.Namespace) -> int:
    """Keep a response with the differences classified against it."""
    pack = pathlib.Path(options.pack)
    data, chosen, cases, blobs, skipped = build(pack)
    request_data = wire.write_request(cases, blobs)
    first = pathlib.Path(options.response).read_bytes()
    host, results = wire.read_response(first, cases)
    _host, again = wire.read_response(pathlib.Path(options.repeat).read_bytes(), cases)
    unstable = [i for i, (a, b) in enumerate(zip(results, again, strict=True)) if a != b]
    for index in unstable:
        if not any(store_exclusive(word) for word in cases[index].words):
            raise SystemExit(f"case {index} differs between the runs and is no store-exclusive")
    totals, reasons, lines = classify(data, chosen, cases, blobs, results)
    table = ("\n".join(lines) + "\n").encode()
    output = pathlib.Path(options.output)
    output.mkdir(parents=True, exist_ok=True)
    extreme = 9 | lzma.PRESET_EXTREME
    (output / "response.xz").write_bytes(lzma.compress(first, preset=extreme))
    (output / "request.xz").write_bytes(lzma.compress(request_data, preset=extreme))
    (output / "differences.tsv.xz").write_bytes(lzma.compress(table, preset=extreme))
    meta = (
        json.loads((pack.parent / "provenance.json").read_text())
        if (pack.parent / "provenance.json").exists()
        else {}
    )
    manifest = {
        "schema": 1,
        "script": "tools/arm64-tests/native-corpus-replay.py",
        "pack_sha256": pack_digest(pack),
        "pack_cases": sum(len(r.cases) for r in data.records),
        "corpus_seed": meta.get("seed"),
        "cases": len(cases),
        "request_sha256": digest(request_data),
        "request_bytes": len(request_data),
        "response_sha256": digest(first),
        "response_bytes": len(first),
        "differences_sha256": digest(table),
        "host": native_archive.host_record(host, options.host),
        "runs": 2,
        "unstable_cases": unstable,
        "unstable_reason": UNSTABLE_REASON if unstable else None,
        "skipped": dict(skipped.most_common()),
        "totals": dict(totals),
        "explained_by": dict(reasons.most_common()),
    }
    (output / "manifest.json").write_text(json.dumps(manifest, indent=1, sort_keys=True) + "\n")
    print(json.dumps({"cases": len(cases), **totals}, sort_keys=True))
    return 0


@functools.lru_cache(maxsize=2)
def decoded_request(kept: bytes):
    return wire.read_request(kept)


def archive_failures(path: pathlib.Path, manifest: dict) -> list[str]:
    """What is wrong with an archive, from what it keeps: its request, its
    response and its differences table agree with the manifest, with each
    other and with the rules that classified them."""
    response = lzma.decompress((path / "response.xz").read_bytes())
    kept = lzma.decompress((path / "request.xz").read_bytes())
    table = lzma.decompress((path / "differences.tsv.xz").read_bytes())
    failures = []
    if digest(kept) != manifest["request_sha256"] or len(kept) != manifest["request_bytes"]:
        failures.append("the archive's request does not match its digest")
    if digest(response) != manifest["response_sha256"]:
        failures.append("the response does not match its digest")
    if len(response) != manifest["response_bytes"]:
        failures.append("the response's size is not the manifest's")
    if digest(table) != manifest["differences_sha256"]:
        failures.append("the differences table does not match its digest")
    if manifest["runs"] != 2:
        failures.append("the archive is not two runs")
    if failures:
        return failures
    cases, _blobs = decoded_request(kept)
    if len(cases) != manifest["cases"]:
        failures.append("the request does not hold the case count")
    host, results = wire.read_response(response, cases)
    failures += native_archive.stale_failures(results)
    if manifest["host"] != native_archive.host_record(host, manifest["host"]["description"]):
        failures.append("the manifest's host is not the one the response names")
    unstable = manifest["unstable_cases"]
    if unstable and (
        manifest["unstable_reason"] != UNSTABLE_REASON
        or not all(any(store_exclusive(word) for word in cases[i].words) for i in unstable)
    ):
        failures.append("a case that differs between the runs is no store-exclusive")
    rows = [line.split("\t") for line in table.decode().splitlines()]
    reasons = collections.Counter(row[6] or "unexplained" for row in rows)
    totals = manifest["totals"]
    if sum(totals.values()) != manifest["cases"] or totals.get("unexplained"):
        failures.append("the totals do not add up to the cases, or hold an unexplained difference")
    if (
        len(rows) != totals.get("explained", 0) + totals.get("unexplained", 0)
        or dict(reasons.most_common()) != manifest["explained_by"]
        or any(len(row) != 7 or not row[6] or not 0 <= int(row[0]) < len(cases) for row in rows)
    ):
        failures.append("the differences table does not hold what the manifest counts")
    return failures


def pack_failures(pack: pathlib.Path, path: pathlib.Path, manifest: dict) -> list[str]:
    """What the pack the archive was captured from says of it: it is that
    pack, it makes the archive's request, and the rules still classify the
    response as the table says."""
    if pack_digest(pack) != manifest["pack_sha256"]:
        return ["the pack is not the one the archive was captured from"]
    data, chosen, cases, blobs, skipped = built(str(pack))
    failures = []
    if digest(wire.write_request(cases, blobs)) != manifest["request_sha256"]:
        failures.append("the pack's request differs from the archive's")
    if dict(skipped.most_common()) != manifest["skipped"]:
        failures.append("the pack skips other cases than the archive's")
    response = lzma.decompress((path / "response.xz").read_bytes())
    _host, results = wire.read_response(response, cases)
    totals, reasons, lines = classify(data, chosen, cases, blobs, results)
    table = lzma.decompress((path / "differences.tsv.xz").read_bytes())
    if (
        dict(totals) != manifest["totals"]
        or dict(reasons.most_common()) != manifest["explained_by"]
        or ("\n".join(lines) + "\n").encode() != table
    ):
        failures.append("the rules no longer classify the response as the archive says")
    return failures


def check(options: argparse.Namespace) -> int:
    """Verify an archive from what it keeps, and with --pack against the
    pack it was captured from."""
    path = pathlib.Path(options.archive)
    manifest = json.loads((path / "manifest.json").read_text())
    try:
        failures = archive_failures(path, manifest)
        if options.pack and not failures:
            failures = pack_failures(pathlib.Path(options.pack), path, manifest)
    except (ValueError, KeyError, IndexError, lzma.LZMAError) as error:
        failures = [f"the archive cannot be read: {error}"]
    for failure in failures:
        print(failure, file=sys.stderr)
    if not failures:
        print(f"{manifest['cases']} cases; archive consistent")
    return 1 if failures else 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    commands = parser.add_subparsers(dest="command", required=True)
    make = commands.add_parser("request", help="write the oracle request")
    make.add_argument("--pack", required=True)
    make.add_argument("--output", required=True)
    make.set_defaults(run=request)
    diff = commands.add_parser("compare", help="compare a response")
    diff.add_argument("--pack", required=True)
    diff.add_argument("--response", required=True)
    diff.add_argument("--repeat")
    diff.add_argument("--sample", type=int, default=2)
    diff.add_argument("--report", help="write every difference as TSV")
    diff.set_defaults(run=compare)
    pack = commands.add_parser("archive", help="keep a response")
    pack.add_argument("--pack", required=True)
    pack.add_argument("--response", required=True)
    pack.add_argument("--repeat", required=True)
    pack.add_argument("--output", default=str(ARCHIVE))
    pack.add_argument("--host", default="an arm64 Linux host with SVE2 (Neoverse V2)")
    pack.set_defaults(run=archive)
    verify = commands.add_parser("check", help="verify an archive")
    verify.add_argument("archive", nargs="?", default=str(ARCHIVE))
    verify.add_argument("--pack")
    verify.set_defaults(run=check)
    options = parser.parse_args()
    return options.run(options)


if __name__ == "__main__":
    sys.exit(main())
