#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Author the native oracle archive for A64 extensions the Apple hosts lack.

An arm64 Linux host with SVE2 (a Neoverse V2) executes extensions that
neither Apple host does and that the virtual CPU leaves undefined and does
not advertise: SM3 and SM4 (the Advanced SIMD instructions), the limited
ordering loads and stores LDLAR and STLLR, and the random number registers
RNDR and RNDRRS. This script writes the request for
tools/arm64-tests/sve_native_oracle.cpp, which runs each case on such a
host, and keeps what the hardware did as an archive, as sve-native-corpus.py
does for SVE:

    a64-cloud-corpus.py request --output cloud.request
    sve_native_oracle cloud.request cloud.response       (on the SVE host)
    a64-cloud-corpus.py archive --response cloud.response \\
        --repeat cloud.again --output tests/unit/arm64/native_oracle/a64-cloud
    a64-cloud-corpus.py check tests/unit/arm64/native_oracle/a64-cloud

The request is a pure function of this script, the encoding table's
Advanced SIMD classes and the seeds, so `check` regenerates it from the
frozen copy of the table the archive keeps (native_archive.py), compares its
digest with the archive's and recomputes the manifest's summary.

- SM3 and SM4: every encoding the table lists (FPSIMD-0307 to 0315), with the
  lowest and highest registers, rotated and coinciding operands, every
  immediate, and the zero, all-ones, sparse and random inputs.
- LDLAR and STLLR, each with its byte, halfword, word and doubleword form:
  aligned and misaligned addresses, across and at the ends of pages,
  mapped, read-only and unmapped memory, the stack pointer as base (aligned
  and not), the zero register and a transfer register that is the base,
  stored values of several shapes, and each value of the two should-be-one
  fields from 0 to 31 in four steps.
- RNDR and RNDRRS: several destination registers, XZR, and each initial NZCV.
  The value is random and either read may fail (zero and NZCV 0100), so the
  destination register and NZCV are volatile: the archive records the
  outcome of every read in both runs, and the rest of the state, which must
  not differ between the runs.
"""

from __future__ import annotations

import argparse
import functools
import hashlib
import importlib.util
import json
import lzma
import pathlib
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
sve = _load("sve_native_corpus", HERE / "sve-native-corpus.py")

SITE = "tools/arm64-tests/a64-cloud-corpus.py"
SCHEMA = 1
ARCHIVE = REPOSITORY / "tests/unit/arm64/native_oracle/a64-cloud"
MRS_RNDR = 0xD53B_2400
MRS_RNDRRS = 0xD53B_2420
REGISTER_PATTERNS = (
    (0, 1, 2, 3),
    (31, 30, 29, 28),
    (4, 4, 5, 6),
    (7, 8, 7, 9),
    (10, 11, 11, 12),
    (13, 13, 13, 13),
    (14, 14, 15, 15),
    (16, 17, 17, 17),
)
RANDOM_INPUTS = 10
DESTINATIONS = (0, 1, 8, 17, 29, 30, 31)
REPEATS = 3


class Draft:
    def __init__(
        self,
        label: str,
        words: tuple[int, ...],
        state: wire.State,
        random: bool = False,
        register: int | None = None,
        regions: tuple[wire.Region, ...] = (),
    ) -> None:
        self.label = label
        self.words = words
        self.state = state
        self.random = random  # a read of a random number register
        self.register = register  # its destination, None for XZR
        self.regions = regions


def _fields(mask: int):
    """The register and immediate fields a class leaves free: Rd, Rn, Rm,
    and bits 10 to 14 as Ra (SM3SS1) or, with two bits free, imm2 (SM3TT)."""
    free = ~mask & 0xFFFF_FFFF
    middle = free >> 10 & 0x1F
    return {
        "rd": free & 0x1F,
        "rn": free >> 5 & 0x1F,
        "rm": free >> 16 & 0x1F,
        "ra": middle if middle == 0x1F else 0,
        "imm2": 1 if middle == 0b01100 else 0,
    }


def crypto_words(row) -> list[tuple[str, int]]:
    """The words of a class: register patterns, and each immediate."""
    free = _fields(row.mask)
    words = []
    for pattern, (rd, rn, rm, ra) in enumerate(REGISTER_PATTERNS):
        for imm2 in range(4) if free["imm2"] else (None,):
            word = row.value
            word |= rd & free["rd"]
            word |= (rn & free["rn"]) << 5
            if imm2 is not None:
                word |= imm2 << 12
            word |= (ra & free["ra"]) << 10
            word |= (rm & free["rm"]) << 16
            suffix = f"r{pattern}" + ("" if imm2 is None else f"i{imm2}")
            words.append((suffix, word))
    return words


@functools.cache
def crypto_rows():
    tab = table_module.load()
    rows = [row for row in tab.fp_simd if row.encoding.startswith(("SM3", "SM4"))]
    return tuple(rows)


def crypto_drafts() -> list[Draft]:
    drafts = []
    for row in crypto_rows():
        for suffix, word in crypto_words(row):
            profiles = ["zero", "ones"] + ["sparse"] * 2 + ["random"] * RANDOM_INPUTS
            for index, profile in enumerate(profiles):
                stream = sve.Stream(row.stable_id, row.encoding, f"{word:08x}", profile, index)
                state = wire.State()
                for number in range(32):
                    if profile == "zero":
                        state.z[number] = bytes(16)
                    elif profile == "ones":
                        state.z[number] = b"\xff" * 16
                    else:
                        state.z[number] = sve.vector(stream, profile)
                drafts.append(
                    Draft(
                        f"{row.stable_id} {row.encoding} {word:08x} {suffix} {profile}{index}",
                        (word, wire.SVC),
                        state,
                    )
                )
    return drafts


def random_drafts() -> list[Draft]:
    drafts = []
    for name, word in (("RNDR", MRS_RNDR), ("RNDRRS", MRS_RNDRRS)):
        for rt in DESTINATIONS:
            for nzcv in (0x0, 0xF):
                for repeat in range(REPEATS):
                    state = wire.State(nzcv=nzcv << 28)
                    drafts.append(
                        Draft(
                            f"{name} x{rt} nzcv{nzcv:x} #{repeat}",
                            (word | rt, wire.SVC),
                            state,
                            True,
                            None if rt == 31 else rt,
                        )
                    )
    return drafts


# LDLAR{B,H,} and STLLR{B,H,}: the encoding with Rs (bits 20:16) and Rt2
# (bits 14:10) set, the access size in bytes, and whether it loads.
LIMITED_ORDERING = (
    ("LDLARB", 0x08DF_7C00, 1, True),
    ("LDLARH", 0x48DF_7C00, 2, True),
    ("LDLAR w", 0x88DF_7C00, 4, True),
    ("LDLAR x", 0xC8DF_7C00, 8, True),
    ("STLLRB", 0x089F_7C00, 1, False),
    ("STLLRH", 0x489F_7C00, 2, False),
    ("STLLR w", 0x889F_7C00, 4, False),
    ("STLLR x", 0xC89F_7C00, 8, False),
)
SHOULD_BE_ONE = (0x1F, 0x00, 0x15, 0x0A)
STORED_VALUES = (
    ("random", None),
    ("all ones", 0xFFFF_FFFF_FFFF_FFFF),
    ("sign bits", 0x8080_8080_8080_8080),
    ("zero", 0),
)


def limited_ordering_drafts() -> list[Draft]:
    drafts = []
    wide = wire.Region(sve.G, sve.WIDE, sve.READ_WRITE, seed=1)
    first = wire.Region(sve.G, sve.PAGE, sve.READ_WRITE, seed=2)
    second = wire.Region(sve.BOUNDARY, sve.PAGE, sve.READ_WRITE, seed=3)
    read_only = wire.Region(sve.G, sve.WIDE, sve.READ_ONLY, seed=1)
    for name, value, size, _load in LIMITED_ORDERING:
        mnemonic = name.replace(" ", "")

        def add(
            label: str,
            address: int,
            regions,
            rt: int = 0,
            rn: int = 1,
            nzcv: int = 0,
            data: int | None = None,
            rs: int = 0x1F,
            rt2: int = 0x1F,
            stack: bool = False,
            *,
            name: str = name,
            value: int = value,
            mnemonic: str = mnemonic,
        ) -> None:
            word = value & ~(0x1F << 16 | 0x1F << 10) | rs << 16 | rt2 << 10 | rn << 5 | rt
            stream = sve.Stream("lor", name, label, rt, rn, rs, rt2, nzcv)
            state = wire.State(nzcv=nzcv << 28)
            transfer = int.from_bytes(stream.bytes(8), "little") if data is None else data
            if rt != 31:
                state.x[rt] = transfer
            if rn == 31 or stack:
                state.x[31] = address
            else:
                state.x[rn] = address
            drafts.append(
                Draft(f"{mnemonic} {label}", (word, wire.SVC), state, regions=tuple(regions))
            )

        middle = sve.MIDDLE
        for offset in (0, size, 16):
            add(f"aligned +{offset}", middle + offset, (wide,))
        for shape, data in STORED_VALUES[1:]:
            add(f"aligned, {shape}", middle, (wide,), data=data)
        add("aligned, NZCV 1111", middle, (wide,), nzcv=0xF)
        add("aligned, NZCV 0101", middle, (wide,), nzcv=0x5)
        for offset in sorted({1, size // 2, size - 1} - {0}) if size > 1 else ():
            add(f"misaligned by {offset}", middle + offset, (wide,))
        if size > 1:
            add("misaligned across a page", sve.BOUNDARY - size // 2, (first, second))
            add("misaligned across into an unmapped page", sve.BOUNDARY - size // 2, (first,))
            add("misaligned, NZCV 1111", middle + 1, (wide,), nzcv=0xF)
        add("last element of a page", sve.BOUNDARY - size, (first, second))
        add("last element of a page, next unmapped", sve.BOUNDARY - size, (first,))
        add("first element of a page, previous unmapped", sve.BOUNDARY, (second,))
        add("nothing mapped", middle, ())
        add("nothing mapped, NZCV 1111", middle, (), nzcv=0xF)
        add("read-only page", middle, (read_only,))
        add("read-only page, NZCV 1111", middle, (read_only,), nzcv=0xF)
        for offset in (0, 8, 4, 1):
            add(f"stack pointer +{offset}", middle + offset, (wide,), rn=31)
        add("stack pointer misaligned, nothing mapped", middle + 8, (), rn=31)
        add("zero register transfer", middle, (wide,), rt=31)
        add("zero register transfer, stack pointer", middle, (wide,), rt=31, rn=31)
        add("transfer register is the base", middle, (wide,), rt=1)
        add("transfer register is the base, misaligned", middle + 1, (wide,), rt=1)
        for rs in SHOULD_BE_ONE:
            for rt2 in SHOULD_BE_ONE:
                if (rs, rt2) != (0x1F, 0x1F):
                    add(
                        f"should-be-one fields {rs:#04x} {rt2:#04x}",
                        middle,
                        (wide,),
                        rs=rs,
                        rt2=rt2,
                    )
        # x30 has no register 31 above it: its base is x0, so the access is
        # not a stack pointer access (which must be 16-byte aligned).
        for rt in (2, 17, 30):
            add(
                f"transfer register x{rt}",
                middle + size,
                (wide,),
                rt=rt,
                rn=rt + 1 if rt < 30 else 0,
            )
        add("transfer register x30, stack pointer aligned", middle, (wide,), rt=30, rn=31)
        add("transfer register x30, stack pointer misaligned", middle + size, (wide,), rt=30, rn=31)
    return drafts


@functools.cache
def drafts() -> tuple[Draft, ...]:
    return tuple(crypto_drafts() + limited_ordering_drafts() + random_drafts())


def case_of(draft: Draft) -> wire.Case:
    return wire.Case(words=draft.words, state=draft.state, regions=draft.regions)


def request_bytes() -> bytes:
    return wire.write_request([case_of(draft) for draft in drafts()])


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def outcome(draft: Draft, result) -> str | None:
    """What a random-number read did: a value and NZCV 0 on success, zero
    and NZCV 0100 on failure; None for any other case."""
    if not draft.random:
        return None
    nzcv = result.state.nzcv >> 28
    value = result.state.x.get(draft.register, 0)
    if nzcv == 0 and (draft.register is None or value != 0):
        return "success"
    if nzcv == 4 and value == 0:
        return "failure"
    return "unexpected"


def comparable(draft: Draft, result):
    """A result with what a random read may change between two runs, its
    register and NZCV, replaced by whether the outcome was architected."""
    if not draft.random:
        return result
    kept = {k: v for k, v in result.state.x.items() if k != draft.register}
    return (
        result.event,
        result.pc_offset,
        result.fault_address,
        result.esr,
        result.signal,
        result.si_code,
        result.sve_registers,
        kept,
        result.state.z,
        result.state.p,
        result.state.ffr,
        result.state.fpcr,
        result.state.fpsr,
        result.runs,
        outcome(draft, result) != "unexpected",
    )


def compare_results(one, two) -> tuple[list[int], list[int]]:
    """The cases that differ between two runs beyond a random read's value
    and outcome, and the random reads whose outcome is not an architected
    one."""
    differ, unexpected = [], []
    for index, (draft, a, b) in enumerate(zip(drafts(), one, two, strict=True)):
        if draft.random and "unexpected" in (outcome(draft, a), outcome(draft, b)):
            unexpected.append(index)
        if comparable(draft, a) != comparable(draft, b):
            differ.append(index)
    return differ, unexpected


def compare(first: bytes, second: bytes) -> tuple[list[int], list[int]]:
    cases = [case_of(draft) for draft in drafts()]
    _host, one = wire.read_response(first, cases)
    _host, two = wire.read_response(second, cases)
    return compare_results(one, two)


def summarize(host: dict, results) -> dict:
    families: dict[str, dict[str, int]] = {}
    for draft, result in zip(drafts(), results, strict=True):
        family = draft.label.split()[0]
        if family.startswith("FPSIMD"):
            family = draft.label.split()[1].split("_")[0]
        counts = families.setdefault(family, {})
        counts[result.event] = counts.get(result.event, 0) + 1
        if draft.random:
            kind = outcome(draft, result)
            counts[kind] = counts.get(kind, 0) + 1
    return {
        "families": {k: dict(sorted(v.items())) for k, v in sorted(families.items())},
        "host_vl": host["vl"],
    }


def archive(options: argparse.Namespace) -> int:
    request = request_bytes()
    first = pathlib.Path(options.response).read_bytes()
    second = pathlib.Path(options.repeat).read_bytes()
    cases = [case_of(draft) for draft in drafts()]
    host, results = wire.read_response(first, cases)
    unstable, unexpected = compare(first, second)
    _host, again = wire.read_response(second, cases)
    output = pathlib.Path(options.output)
    output.mkdir(parents=True, exist_ok=True)
    (output / "response.xz").write_bytes(lzma.compress(first, preset=9 | lzma.PRESET_EXTREME))
    manifest = {
        "schema": SCHEMA,
        "script": SITE,
        "inputs": native_archive.freeze([native_archive.TABLE_NAME]),
        "notes": [
            "RNDR and RNDRRS read a hardware random source: the destination "
            "register's value differs on every read, and a read may fail (zero "
            "and NZCV 0100); RNDRRS failed on almost every read. The archive keeps "
            "the first run's values; a consumer compares such a case by the relation "
            "(value nonzero and NZCV 0000, or value zero and NZCV 0100), never "
            "by the raw value."
        ],
        "cases": len(cases),
        "request_sha256": digest(request),
        "request_bytes": len(request),
        "response_sha256": digest(first),
        "response_bytes": len(first),
        "host": native_archive.host_record(host, options.host),
        "runs": 2,
        "unstable_cases": unstable,
        "unexpected_random_outcomes": unexpected,
        "summary": summarize(host, results),
        "summary_second_run": summarize(host, again),
    }
    (output / "manifest.json").write_text(json.dumps(manifest, indent=1, sort_keys=True) + "\n")
    print(
        f"{len(cases)} cases; {len(unstable)} differ between the runs "
        f"beyond a random read; {len(unexpected)} random reads with an "
        f"unarchitected outcome; response.xz "
        f"{(output / 'response.xz').stat().st_size} bytes"
    )
    return 0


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
    if manifest["unstable_cases"] or manifest["unexpected_random_outcomes"]:
        failures.append(
            "the archive records cases that differ between runs "
            "or random reads with an unarchitected outcome"
        )
    if summarize(host, results) != manifest["summary"]:
        failures.append("the summary is not the response's")
    if not any(draft.random for draft in drafts()) or not manifest.get("notes"):
        failures.append("the random reads or the note on their volatility are missing")
    if not second_run_agrees(manifest["summary"], manifest.get("summary_second_run")):
        failures.append("the second run's summary is not the first's apart from the random reads")
    return failures


def second_run_agrees(first: dict, second: dict | None) -> bool:
    """The second run's summary, whose response the archive does not keep,
    differs from the first's only in which random reads succeeded."""
    if not isinstance(second, dict) or second.get("host_vl") != first.get("host_vl"):
        return False
    if sorted(second.get("families", {})) != sorted(first.get("families", {})):
        return False
    for family, counts in first.get("families", {}).items():
        other = second["families"][family]
        outcomes = ("success", "failure")
        if {k: v for k, v in counts.items() if k not in outcomes} != {
            k: v for k, v in other.items() if k not in outcomes
        }:
            return False
        if sum(counts.get(k, 0) for k in outcomes) != sum(other.get(k, 0) for k in outcomes):
            return False
    return True


def check(options: argparse.Namespace) -> int:
    path = pathlib.Path(options.archive)
    manifest = json.loads((path / "manifest.json").read_text())
    response = lzma.decompress((path / "response.xz").read_bytes())
    try:
        with native_archive.using(manifest.get("inputs", {}), crypto_rows, drafts):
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
