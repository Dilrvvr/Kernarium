#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Author the native oracle archive for the SM = 0 family of the A64 corpus.

usage: sm0-native-corpus.py request|archive|check ...

sm0-vl-corpus.py writes cases for the SVE instructions the virtual CPU
executes outside streaming mode with a constant vector length of 128 bits:
CNT, INC, DEC, RDVL, ADDVL, ADDPL, and LDR and STR of Z and P. Their
expectation is the pseudocode, because no Apple host runs them. An arm64
Linux host with SVE2 whose vector length is 16 bytes (a Neoverse V2) does,
so this script replays the same words and spill scenarios there and keeps
the result as an archive, as sve-native-corpus.py does for SVE:

    sm0-native-corpus.py request --output sm0.request
    sve_native_oracle sm0.request sm0.response           (on the SVE host)
    sm0-native-corpus.py archive --response sm0.response \\
        --repeat sm0.again --output tests/unit/arm64/native_oracle/sm0-vl16
    sm0-native-corpus.py check tests/unit/arm64/native_oracle/sm0-vl16

The request is a pure function of this script and sm0-vl-corpus.py, so
`check` regenerates it and compares it with the request the archive keeps
(request.xz, which also decodes the response if the generators change),
then compares the response with sm0-vl-corpus.py's expectation again. The spill
scenarios run twice, with every predicate register zero and with the
oracle's base predicates. The only difference the archive may record is the
one the engines choose: STR of P stores the predicate on the host and zeros
in the virtual CPU, which has no predicate state outside streaming mode.
The cases with ZA enabled cannot run on the host and are left out.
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
sm0 = _load("sm0_vl_corpus", HERE / "sm0-vl-corpus.py")

SITE = "tools/arm64-tests/sm0-native-corpus.py"
SCHEMA = 1
ARCHIVE = REPOSITORY / "tests/unit/arm64/native_oracle/sm0-vl16"
ZERO_PREDICATES = {number: bytes(2) for number in range(16)}


class Draft:
    def __init__(self, kind: str, label: str, word: int, scenario=None, zero: bool = True) -> None:
        self.kind = kind  # word, spill
        self.label = label
        self.word = word
        self.scenario = scenario  # the sm0-vl-corpus scenario of a spill
        self.zero = zero  # every predicate register is zero


def spill_state(scenario) -> wire.State:
    spill = scenario.spill
    registers = {}
    if spill.base == 31:
        registers[31] = scenario.sp
    else:
        value = (scenario.address - spill.offset) & sm0.MASK64
        registers[spill.base] = value | sm0.TAG if scenario.tagged else value
    return wire.State(x=registers)


@functools.cache
def drafts() -> tuple[Draft, ...]:
    out = [
        Draft("word", f"{word:08x} {sm0.operands(word)}", word)
        for word, svcr in sm0.words()
        if not svcr
    ]
    for zero in (True, False):
        for scenario in sm0.spills():
            if scenario.svcr:
                continue
            spill = scenario.spill
            kind = ("STR" if spill.store else "LDR") + (" P" if spill.predicate else " Z")
            where = scenario.where + (", zero predicates" if zero else "")
            label = f"{spill.word:08x} {kind}{spill.transfer} {where}"
            out.append(Draft("spill", label, spill.word, scenario, zero))
    return tuple(out)


def case_of(draft: Draft) -> wire.Case:
    state = wire.State() if draft.kind == "word" else spill_state(draft.scenario)
    if draft.zero:
        state.p = dict(ZERO_PREDICATES)
        state.ffr = bytes(2)
    if draft.kind == "word":
        return wire.Case(words=(draft.word, wire.SVC), state=state)
    regions = tuple(
        wire.Region(address, size, flags, seed=index + 1)
        for index, (address, size, flags) in enumerate(draft.scenario.regions)
    )
    return wire.Case(words=(draft.word, wire.SVC), state=state, regions=regions)


def request_bytes() -> bytes:
    return wire.write_request([case_of(draft) for draft in drafts()])


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def problems(draft: Draft, case: wire.Case, result: wire.Result) -> list[str]:
    """How the host's result differs from sm0-vl-corpus.py's expectation."""
    final = wire.final_state(case, result)
    found = []
    if draft.kind == "word":
        expected = sm0.execute(draft.word)
        if result.event != "system-call":
            return [f"event {result.event}, expected system-call"]
        for number in range(32):
            if final.x[number] != expected.value[number]:
                found.append(f"x{number} {final.x[number]:#x} not {expected.value[number]:#x}")
        for number in range(32):
            if final.z[number] != wire.base_z(number):
                found.append(f"z{number} changed")
        return found
    event, fault, regions, changes = sm0.run_scenario(draft.scenario)
    if result.event != event:
        return [f"event {result.event}, expected {event}"]
    if fault is not None:
        if result.fault_address != fault[0]:
            found.append(f"fault address {result.fault_address:#x} not {fault[0]:#x}")
        return found
    for region, memory in zip(regions, wire.final_memory(case, result), strict=True):
        if bytes(region.data) != memory:
            found.append(f"memory of the region at {region.address:#x}")
    for number in range(32):
        key = f"v{number}"
        expected = bytes.fromhex(changes[key]) if key in changes else wire.base_z(number)
        if final.z[number] != expected:
            found.append(f"z{number}")
    return found


def explained(draft: Draft, case: wire.Case, result: wire.Result, found: list[str]) -> bool:
    """A difference the engines choose: STR of P stores the predicate (the
    oracle's base predicate of the transfer register) where the virtual CPU
    stores zeros, and nothing else differs."""
    spill = draft.scenario.spill if draft.scenario else None
    if spill is None or not (spill.store and spill.predicate) or draft.zero:
        return False
    if result.event != "system-call" or not found:
        return False
    if any(not item.startswith("memory of the region") for item in found):
        return False
    _event, _fault, regions, _changes = sm0.run_scenario(draft.scenario)
    stored = wire.base_p(spill.transfer)
    expected = [bytearray(region.data) for region in regions]
    for byte, value in enumerate(stored):
        address = draft.scenario.address + byte
        for region, data in zip(regions, expected, strict=True):
            if region.contains(address):
                data[address - region.address] = value
    return all(
        bytes(data) == memory
        for data, memory in zip(expected, wire.final_memory(case, result), strict=True)
    )


def classify(response: bytes) -> tuple[dict, list[int], list[int]]:
    """(host, explained cases, unexplained cases) of a response."""
    cases = [case_of(draft) for draft in drafts()]
    host, results = wire.read_response(response, cases)
    kept, unexplained = [], []
    for index, (draft, case, result) in enumerate(zip(drafts(), cases, results, strict=True)):
        found = problems(draft, case, result)
        if not found:
            continue
        (kept if explained(draft, case, result, found) else unexplained).append(index)
    return host, kept, unexplained


def summarize() -> dict:
    counts = {"word": 0, "spill, zero predicates": 0, "spill, base predicates": 0}
    for draft in drafts():
        if draft.kind == "word":
            counts["word"] += 1
        else:
            counts[f"spill, {'zero' if draft.zero else 'base'} predicates"] += 1
    return counts


def archive(options: argparse.Namespace) -> int:
    request = request_bytes()
    first = pathlib.Path(options.response).read_bytes()
    second = pathlib.Path(options.repeat).read_bytes()
    cases = [case_of(draft) for draft in drafts()]
    host, results = wire.read_response(first, cases)
    _host, again = wire.read_response(second, cases)
    unstable = [index for index, (a, b) in enumerate(zip(results, again, strict=True)) if a != b]
    _host, kept, unexplained = classify(first)
    output = pathlib.Path(options.output)
    output.mkdir(parents=True, exist_ok=True)
    (output / "response.xz").write_bytes(lzma.compress(first, preset=9 | lzma.PRESET_EXTREME))
    (output / "request.xz").write_bytes(lzma.compress(request, preset=9 | lzma.PRESET_EXTREME))
    manifest = {
        "schema": SCHEMA,
        "script": SITE,
        "cases": len(cases),
        "request_sha256": digest(request),
        "request_bytes": len(request),
        "response_sha256": digest(first),
        "response_bytes": len(first),
        "host": native_archive.host_record(host, options.host),
        "runs": 2,
        "unstable_cases": unstable,
        "summary": summarize(),
        "left_out_with_za": sum(1 for _word, svcr in sm0.words() if svcr)
        + sum(1 for scenario in sm0.spills() if scenario.svcr) * 2,
        "explained_cases": kept,
        "unexplained_cases": unexplained,
    }
    (output / "manifest.json").write_text(json.dumps(manifest, indent=1, sort_keys=True) + "\n")
    print(
        f"{len(cases)} cases; {len(unstable)} differ between the runs; "
        f"{len(kept)} differences explained, {len(unexplained)} not; "
        f"response.xz {(output / 'response.xz').stat().st_size} bytes"
    )
    return 0


def check(options: argparse.Namespace) -> int:
    path = pathlib.Path(options.archive)
    manifest = json.loads((path / "manifest.json").read_text())
    response = lzma.decompress((path / "response.xz").read_bytes())
    kept = lzma.decompress((path / "request.xz").read_bytes())
    failures = []
    if digest(kept) != manifest["request_sha256"]:
        failures.append("the archive's request does not match its digest")
    request = request_bytes()
    if request != kept:
        failures.append(
            "the request this script writes is not the one the archive was captured with"
        )
    if digest(response) != manifest["response_sha256"]:
        failures.append("the response does not match its digest")
    if len(response) != manifest["response_bytes"] or len(kept) != manifest["request_bytes"]:
        failures.append("a size is not the manifest's")
    if len(drafts()) != manifest["cases"]:
        failures.append("case count")
    if manifest["runs"] != 2 or manifest["unstable_cases"]:
        failures.append("the archive is not two runs that agree")
    if manifest["unexplained_cases"]:
        failures.append("the archive records differences nothing explains")
    if summarize() != manifest["summary"]:
        failures.append("the summary is not the generator's")
    if not failures:
        cases, _blobs = wire.read_request(kept)
        host, results = wire.read_response(response, cases)
        failures += native_archive.stale_failures(results)
        if manifest["host"] != native_archive.host_record(host, manifest["host"]["description"]):
            failures.append("the manifest's host is not the one the response names")
        _host, kept_cases, unexplained = classify(response)
        if unexplained:
            failures.append(f"{len(unexplained)} cases differ from the corpus's expectation")
        if kept_cases != manifest["explained_cases"]:
            failures.append("the explained differences are not the archive's")
    for failure in failures:
        print(failure, file=sys.stderr)
    if not failures:
        print(
            f"{len(drafts())} cases; request and response agree; "
            f"{len(manifest['explained_cases'])} explained differences"
        )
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
    keep = commands.add_parser("archive", help="keep a response")
    keep.add_argument("--response", required=True)
    keep.add_argument("--repeat", required=True, help="the second run's response, to compare")
    keep.add_argument("--output", default=str(ARCHIVE))
    keep.add_argument("--host", default="an arm64 Linux host with SVE2 (Neoverse V2)")
    keep.set_defaults(run=archive)
    verify = commands.add_parser("check", help="verify an archive")
    verify.add_argument("archive", nargs="?", default=str(ARCHIVE))
    verify.set_defaults(run=check)
    options = parser.parse_args()
    return options.run(options)


if __name__ == "__main__":
    sys.exit(main())
