#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Author seeded random cases for the A64 classes the engines implement.

The corpus holds a handful of cases per instruction. An arm64 Linux host with
SVE2 (a Neoverse V2) executes the same register-only classes with its own
ALUs, FP unit and crypto units, so many more seeded cases give an independent
observation of what the engines must do. This script writes the request for
tools/arm64-tests/sve_native_oracle.cpp, which runs each case on such a host,
and keeps the response as an archive, as sve-native-corpus.py does:

    a64-differential-corpus.py request --output diff.request
    sve_native_oracle diff.request diff.response          (on the SVE host)
    a64-differential-corpus.py archive --response diff.response \\
        --repeat diff.again --output tests/unit/arm64/native_oracle/a64-differential
    a64-differential-corpus.py check tests/unit/arm64/native_oracle/a64-differential

`pack` then turns an archive into a corpus pack that tools/arm64-tests/
build-unit-corpus.py reads, and tests/unit/arm64/instruction_corpus_runner.cpp
runs on both engines. The cases are not part of the accepted corpus.

The classes are the entries of tests/unit/arm64/a64_instruction_inventory.tsv
that the virtual CPU implements, in the data-processing suites (integer,
scalar floating-point, Advanced SIMD and the crypto and dot-product
extensions) and whose features the host has; the host has no FEAT_CSSC, so
those are left out, and PAC and the system and memory classes are not
register-only. Each allocation of the encoding table gives its canonical
witness, register-field walks (the lowest and highest registers, a register
repeated) and seeded words with the free bits random. Each word runs with
zero, all-one, sparse, random, integer-edge and floating-point-edge inputs,
random NZCV, the four rounding modes with flush-to-zero and default NaN, and
FPSR with cumulative bits set. A word the host rejects is a case too: the
host says whether a random encoding is allocated.

The seed of an input is the allocation, the word and the input's index, hashed
with SHA-256, so a case does not depend on another allocation's.

What it does not cover: the allocation table binds one encoding per form for
most instructions, so a base form whose allocation has a clear sf bit has no
64-bit case and a floating-point form has the scalar or the vector encoding of
its allocation, not both, and not every element size. FPCR.AHP and FPCR.FZ16
are never set, and PSTATE.DIT, floating-point traps, FEAT_AFP, FEAT_RPRES and
instruction sequences are not exercised. The three DCPS forms trap in every
case. `check` recomputes the request from the inputs the archive keeps, the
manifest's digests and summary, the differences table and the engine pack's
digest.
"""

from __future__ import annotations

import argparse
import csv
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
sve = _load("sve_native_corpus", HERE / "sve-native-corpus.py")
replay = _load("native_corpus_replay", HERE / "native-corpus-replay.py")
corpus = _load("build_unit_corpus", HERE / "build-unit-corpus.py")

SITE = "tools/arm64-tests/a64-differential-corpus.py"
SCHEMA = 1
ARCHIVE = REPOSITORY / "tests/unit/arm64/native_oracle/a64-differential"
INPUTS = [
    "a64_instruction_inventory.tsv",
    "a64_instruction_allocations.tsv",
    native_archive.HEADER_NAME,
]
SUITES = frozenset(
    ("shared-base-data-processing", "shared-floating-scalar", "shared-simd-data-processing")
)
# Features the host has but whose results the architecture leaves to the
# implementation (a pointer authentication code), or which are not data
# processing the host and the engines can compare.
LEFT_OUT = frozenset(("pauth", "pauth_lr", "gcie", "sme", "chk", "asmv8p2", "sm3", "sm4"))
REGISTER_PATTERNS = ((0, 1, 2, 3), (31, 30, 29, 28), (7, 7, 8, 9), (9, 10, 9, 11), (12, 12, 12, 12))
RANDOM_WORDS = 5
PROFILES = (
    "zero",
    "ones",
    "sparse",
    "random",
    "integer:4",
    "integer:8",
    "float:2",
    "float:4",
    "float:8",
)
FPCR_CHOICES = tuple(
    rounding | flush | default_nan
    for rounding in (0, 1 << 22, 2 << 22, 3 << 22)
    for flush in (0, 1 << 24)
    for default_nan in (0, 1 << 25)
)
FPSR_BITS = 0x0800_009F
EDGE_X = (0, 1, 0x7FFF_FFFF, 0x8000_0000, 0xFFFF_FFFF, 0x7FFF_FFFF_FFFF_FFFF, 0x8000_0000_0000_0000)


class Draft:
    def __init__(self, row: dict, word: int, label: str, state: wire.State) -> None:
        self.row = row
        self.word = word
        self.label = label
        self.state = state

    def name(self) -> str:
        return (
            f"{self.row['stable_id']} {self.row['architectural_form']} {self.word:08x} {self.label}"
        )


@functools.cache
def classes() -> tuple[dict, ...]:
    """The allocation rows the request covers, in table order."""
    inventory = {
        row["stable_id"]: row
        for row in csv.DictReader(
            native_archive.PATHS["a64_instruction_inventory.tsv"].open(), delimiter="\t"
        )
    }
    chosen = []
    allocations = csv.DictReader(
        native_archive.PATHS["a64_instruction_allocations.tsv"].open(), delimiter="\t"
    )
    for row in allocations:
        entry = inventory[row["stable_id"]]
        if entry["current_suite"] not in SUITES or entry["engine_status"] != "verified":
            continue
        if not usable(entry["native_feature_requirements"]):
            continue
        chosen.append(row)
    return tuple(chosen)


def usable(requirement: str) -> bool:
    """Whether the host has the features of one alternative of a requirement."""
    text = requirement.removeprefix("per_variant(").removesuffix(")")
    for alternative in text.split("|"):
        tokens = {token for token in alternative.split("+") if token != "baseline"}
        if not tokens & LEFT_OUT and tokens <= replay.HOST_FEATURES:
            return True
    return False


def words_of(row: dict) -> list[tuple[str, int]]:
    mask = int(row["encoding_mask"], 16)
    value = int(row["encoding_value"], 16)
    free = ~mask & 0xFFFF_FFFF
    witness = int(row["binding_encoding"], 16)
    found: dict[int, str] = {witness: "witness"}
    fields = ((0, 0), (5, 1), (16, 2), (10, 3))
    for number, pattern in enumerate(REGISTER_PATTERNS):
        word = witness
        for shift, index in fields:
            if free & (0x1F << shift) == 0x1F << shift:
                word = word & ~(0x1F << shift) | pattern[index] << shift
        found.setdefault(word, f"registers{number}")
    stream = sve.Stream(row["stable_id"], row["encoding_value"], "words")
    for number in range(RANDOM_WORDS):
        word = value | int.from_bytes(stream.bytes(4), "little") & free
        found.setdefault(word, f"free{number}")
    return [(label, word) for word, label in found.items()]


def inputs(row: dict, word: int, index: int, profile: str) -> wire.State:
    stream = sve.Stream(row["stable_id"], row["encoding_value"], f"{word:08x}", index)
    state = wire.State()
    for number in range(32):
        if profile == "zero":
            state.z[number] = bytes(16)
            value = 0
        elif profile == "ones":
            state.z[number] = b"\xff" * 16
            value = 0xFFFF_FFFF_FFFF_FFFF
        else:
            state.z[number] = sve.vector(stream, profile if profile != "random" else "random")
            value = (
                stream.choice(EDGE_X)
                if stream.below(3) == 0
                else int.from_bytes(stream.bytes(8), "little")
            )
        state.x[number] = value
    state.x[31] = state.x[31] & ~0xF  # an aligned stack pointer
    state.nzcv = stream.below(16) << 28
    state.fpcr = FPCR_CHOICES[(index + stream.below(len(FPCR_CHOICES))) % len(FPCR_CHOICES)]
    state.fpsr = int.from_bytes(stream.bytes(4), "little") & FPSR_BITS if index % 4 == 3 else 0
    return state


@functools.cache
def drafts() -> tuple[Draft, ...]:
    out = []
    for row in classes():
        for label, word in words_of(row):
            for index, profile in enumerate(PROFILES):
                out.append(
                    Draft(row, word, f"{label} {profile}", inputs(row, word, index, profile))
                )
    return tuple(out)


def case_of(draft: Draft) -> wire.Case:
    return wire.Case(words=(draft.word, wire.SVC), state=draft.state)


def request_bytes() -> bytes:
    return wire.write_request([case_of(draft) for draft in drafts()])


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def summarize(host: dict, results) -> dict:
    events: dict[str, int] = {}
    classes_run = set()
    for draft, result in zip(drafts(), results, strict=True):
        events[result.event] = events.get(result.event, 0) + 1
        if result.event == "system-call":
            classes_run.add(draft.row["stable_id"])
    return {
        "events": dict(sorted(events.items())),
        "allocations": len(classes()),
        "forms": len({row["stable_id"] for row in classes()}),
        "forms_executed": len(classes_run),
        "host_vl": host["vl"],
    }


def compare(first: bytes, second: bytes) -> list[int]:
    cases = [case_of(draft) for draft in drafts()]
    _host, one = wire.read_response(first, cases)
    _host, two = wire.read_response(second, cases)
    return [index for index, (a, b) in enumerate(zip(one, two, strict=True)) if a != b]


def manifest_core(request: bytes, response: bytes) -> dict:
    """The manifest fields a pack records of the capture."""
    return {"request_sha256": digest(request), "response_sha256": digest(response)}


def archive(options: argparse.Namespace) -> int:
    request = request_bytes()
    first = pathlib.Path(options.response).read_bytes()
    second = pathlib.Path(options.repeat).read_bytes()
    cases = [case_of(draft) for draft in drafts()]
    host, results = wire.read_response(first, cases)
    unstable = compare(first, second)
    output = pathlib.Path(options.output)
    output.mkdir(parents=True, exist_ok=True)
    extreme = 9 | lzma.PRESET_EXTREME
    (output / "response.xz").write_bytes(lzma.compress(first, preset=extreme))
    engines = None
    if options.stderr:
        rows, totals = differences(
            pathlib.Path(options.stderr).read_text(), pathlib.Path(options.stdout).read_text()
        )
        table = render(rows)
        (output / "differences.tsv.xz").write_bytes(lzma.compress(table, preset=extreme))
        engines = {
            "runner": "uml_arm64_instruction_corpus_tests",
            "lanes": ["gadgets", "jit"],
            "pack_sha256": digest(
                pack_bytes(
                    first, {**manifest_core(request, first), "host": {"description": options.host}}
                )
            ),
            "differences_sha256": digest(table),
            **totals,
        }
    manifest = {
        "schema": SCHEMA,
        "script": SITE,
        "inputs": native_archive.freeze(INPUTS),
        "cases": len(cases),
        "request_sha256": digest(request),
        "request_bytes": len(request),
        "response_sha256": digest(first),
        "response_bytes": len(first),
        "host": native_archive.host_record(host, options.host),
        "runs": 2,
        "unstable_cases": unstable,
        "summary": summarize(host, results),
    }
    if engines is not None:
        manifest["engines"] = engines
    (output / "manifest.json").write_text(json.dumps(manifest, indent=1, sort_keys=True) + "\n")
    print(
        f"{len(cases)} cases; {len(unstable)} differ between the runs; "
        f"response.xz {(output / 'response.xz').stat().st_size} bytes"
    )
    return 0


def check_differences(path: pathlib.Path, engines: dict) -> list[str]:
    """What an archive's engine comparison claims: the table matches its
    digest, each row names a case of the request, and each rule still
    accounts for its row."""
    table = lzma.decompress((path / "differences.tsv.xz").read_bytes())
    failures = []
    if digest(table) != engines["differences_sha256"]:
        failures.append("the differences table does not match its digest")
    rows = [line.split("\t") for line in table.decode().splitlines()[1:]]
    known = {
        (draft.row["stable_id"], f"{draft.word:08x}", draft.label): draft for draft in drafts()
    }
    explained = 0
    for row in rows:
        draft = known.get((row[0], row[2], row[3]))
        if draft is None or len(row) != 7:
            failures.append(f"a difference names no case of the request: {row[:4]}")
            continue
        reason = explain(draft, set(row[4].split(",")), set(row[5].split("; ")))
        if (reason or "") != row[6]:
            failures.append(f"the rule for {row[:4]} no longer says what the table says")
        explained += bool(row[6])
    if len(rows) != engines["differing_cases"] or explained != engines["explained"]:
        failures.append("the differences table does not hold the counts the manifest states")
    if engines["unexplained"] or len(rows) != explained:
        failures.append("an engine difference has no rule")
    return failures


_PACK_DIGESTS: dict[tuple[str, str, str], str] = {}


def engine_pack_digest(request: bytes, response: bytes, description: str) -> str:
    """The digest of the corpus pack an archive's response makes."""
    key = (digest(request), digest(response), description)
    if key not in _PACK_DIGESTS:
        core = {**manifest_core(request, response), "host": {"description": description}}
        _PACK_DIGESTS[key] = digest(pack_bytes(response, core))
    return _PACK_DIGESTS[key]


def archive_failures(path: pathlib.Path, manifest: dict, response: bytes) -> list[str]:
    """What is wrong with an archive, against the request this script writes
    from the inputs in force."""
    request = request_bytes()
    cases = [case_of(draft) for draft in drafts()]
    host, results = wire.read_response(response, cases)
    failures = native_archive.manifest_failures(manifest, request, response, host)
    failures += native_archive.stale_failures(results)
    if sorted(manifest.get("inputs", {})) != sorted(INPUTS):
        failures.append(
            "the manifest does not list the inventory, the allocations and the features"
        )
    if len(cases) != manifest["cases"]:
        failures.append("case count")
    if manifest["unstable_cases"]:
        failures.append("the archive records cases that differ between runs")
    if summarize(host, results) != manifest["summary"]:
        failures.append("the summary is not the response's")
    if "engines" in manifest:
        failures.extend(check_differences(path, manifest["engines"]))
        # The pack takes seconds to build, so only an archive that is
        # otherwise sound gets that far.
        if not failures:
            description = manifest["host"].get("description", "")
            if (
                engine_pack_digest(request, response, description)
                != (manifest["engines"]["pack_sha256"])
            ):
                failures.append("the engine pack is not the one the response makes")
    return failures


def check(options: argparse.Namespace) -> int:
    path = pathlib.Path(options.archive)
    manifest = json.loads((path / "manifest.json").read_text())
    response = lzma.decompress((path / "response.xz").read_bytes())
    try:
        with native_archive.using(manifest.get("inputs", {}), classes, drafts):
            failures = archive_failures(path, manifest, response)
    except ValueError as error:
        failures = [str(error)]
    for failure in failures:
        print(failure, file=sys.stderr)
    if not failures:
        print(f"{manifest['cases']} cases; request and response agree")
    return 1 if failures else 0


PRODUCER = "a64-native-differential"


def native_features(row: dict) -> tuple[str, ...]:
    """The features a case needs of the machine that runs it natively."""
    alternative = row["architecture_native_feature_alternatives"]
    return tuple(token for token in alternative.split("+") if token != "baseline")


ORDER = {"pc": 1, "nzcv": 2, "fpcr": 3, "fpsr": 4}


def sparse(state: dict, base: dict) -> tuple:
    """The entries of a register state that differ from a base, in the pack's
    canonical order: the unit corpus's fill under a case's registers."""
    gprs = tuple(
        (index, value) for index, value in enumerate(state["gpr"]) if value != base["gpr"][index]
    )
    vectors = tuple(
        (index, value)
        for index, value in enumerate(state["vectors"])
        if value != base["vectors"][index]
    )
    others = tuple(
        (name, state[name]) for name in sorted(ORDER, key=ORDER.get) if state[name] != base[name]
    )
    return gprs, vectors, others, corpus.NO_SME


def machine_state(state: wire.State, pc: int) -> dict:
    return {
        "gpr": [state.x[index] for index in range(32)],
        "vectors": [state.z[index] for index in range(32)],
        "pc": pc,
        "nzcv": state.nzcv,
        "fpcr": state.fpcr,
        "fpsr": state.fpsr,
    }


def corpus_case(draft: Draft, wire_case: wire.Case, result: wire.Result) -> corpus.Case:
    """What the host did with a draft, as a case of the unit corpus."""
    base = {
        "gpr": list(corpus.FILL_REGISTERS),
        "vectors": list(corpus.FILL_VECTORS),
        "pc": wire.CODE_BASE,
        "nzcv": 0,
        "fpcr": 0,
        "fpsr": 0,
    }
    initial = machine_state(draft.state, wire.CODE_BASE)
    if result.event == "system-call":
        final = wire.final_state(wire_case, result)
        expected = {
            "gpr": list(final.x),
            "vectors": list(final.z),
            "pc": wire.CODE_BASE + result.pc_offset + 4,  # an SVC leaves the next one
            "nzcv": final.nzcv & 0xF000_0000,
            "fpcr": final.fpcr,
            "fpsr": final.fpsr,
        }
        retired = ("exact", 2)
    elif result.event == "illegal-instruction":
        expected = initial
        retired = ("exact", 0)
    else:
        raise ValueError(f"{draft.name()}: the host ended in {result.event}")
    return corpus.Case(
        name=f"{draft.word:08x} {draft.label}",
        entry=0,
        words=((0, draft.word), (4, wire.SVC)),
        event=result.event,
        invalid_encoding=result.event == "illegal-instruction",
        minimization="narrow",
        retired=retired,
        fault=None,
        syndrome=0,
        native=native_features(draft.row),
        validator=None,
        initial=sparse(initial, base),
        expected=sparse(expected, initial),
        memory=(),
    )


def feature_tokens() -> tuple[str, ...]:
    """The corpus pack's feature tokens, from the header copy the archive
    keeps (the live header gains a token whenever a feature is added)."""
    live = corpus.FEATURES
    corpus.FEATURES = native_archive.PATHS[native_archive.HEADER_NAME]
    try:
        return corpus.feature_tokens()
    finally:
        corpus.FEATURES = live


def pack_bytes(response: bytes, manifest: dict) -> bytes:
    """The corpus pack of an archive's cases, one record per allocation, each
    expecting what the host did."""
    wire_cases = [case_of(draft) for draft in drafts()]
    _host, results = wire.read_response(response, wire_cases)
    records: dict[str, corpus.Record] = {}
    programs: dict[tuple[str, int], int] = {}
    for draft, wire_case, result in zip(drafts(), wire_cases, results, strict=True):
        stable_id = draft.row["stable_id"]
        record = records.get(stable_id)
        if record is None:
            record = records[stable_id] = corpus.Record(
                name=f"native-differential/{stable_id} {draft.row['architectural_form']}",
                producer=PRODUCER,
                site=SITE,
                options=0,
                profiles=2,
            )
        program = programs.get((stable_id, draft.word))
        if program is None:
            program = programs[(stable_id, draft.word)] = len(record.programs)
            record.programs.append((0, ((0, draft.word), (4, wire.SVC))))
        record.cases.append((program, corpus_case(draft, wire_case, result)))
    meta = {
        "producer": PRODUCER,
        "script": SITE,
        "request_sha256": manifest["request_sha256"],
        "response_sha256": manifest["response_sha256"],
        "host": manifest["host"]["description"],
    }
    return corpus.encode_pack(
        corpus.Corpus(meta=meta, blobs={}, records=list(records.values())),
        feature_tokens(),
    )


def pack(options: argparse.Namespace) -> int:
    path = pathlib.Path(options.archive)
    manifest = json.loads((path / "manifest.json").read_text())
    response = lzma.decompress((path / "response.xz").read_bytes())
    if digest(response) != manifest["response_sha256"]:
        print("the response does not match its digest", file=sys.stderr)
        return 1
    data = pack_bytes(response, manifest)
    pathlib.Path(options.output).write_bytes(data)
    print(f"{manifest['cases']} cases, {len(data)} bytes, sha256 {digest(data)}")
    return 0


# Words the host executes and both engines refuse. An encoding diagram's (0)
# and (1) bits are should-be-zero and should-be-one: with the wrong value the
# instruction is CONSTRAINED UNPREDICTABLE, either UNDEFINED or executed as if
# the field held its proper value. The engines choose UNDEFINED (the unit
# corpus pins that choice for the same fields) and the host executes them.
# stable id -> (the field's bits, the value it should hold).
SHOULD_BE = {
    "BASE-0033": (0x0F00, 0x0000),  # AXFLAG: CRm
    "BASE-0083": (0x0F00, 0x0000),  # CFINV: CRm
    "BASE-0514": (0x0F00, 0x0000),  # XAFLAG: CRm
    "BASE-0385": (0x7C00, 0x7C00),  # SMULH: Ra
    "BASE-0506": (0x7C00, 0x7C00),  # UMULH: Ra
}
ENGINE_REFUSES = "event expected system-call actual illegal-instruction (instructions 0, fault 0)"
FAILURE = re.compile(
    r"^FAIL native-differential/(?P<stable>\S+) (?P<form>.*?) case (?P<index>\d+) "
    r'"(?P<name>.*?)" \((?P<producer>[^)]*)\) entry 0x(?P<entry>[0-9a-f]+) '
    r"(?P<lane>gadgets|jit(?:-v2)?): (?P<message>.*)$"
)
RUN_LINE = re.compile(r"gadgets=(\d+) .*? jit=(\d+) .*? failures=(\d+)")


def explain(draft: Draft, lanes: set, messages: set) -> str | None:
    """The rule that accounts for a case the engines fail, or None."""
    stable_id = draft.row["stable_id"]
    if stable_id in SHOULD_BE and messages == {ENGINE_REFUSES}:
        field, wanted = SHOULD_BE[stable_id]
        if draft.word & field != wanted and lanes == {"gadgets", "jit"}:
            return "a should-be-zero or should-be-one field: the engines refuse, the host executes"
    return None


def differences(log: str, run: str) -> tuple[list[list[str]], dict]:
    """The cases an engine run failed, with the rule for each, and the run's
    totals. `log` is the runner's standard error, `run` its standard output."""
    by_record: dict[str, list[Draft]] = {}
    for draft in drafts():
        by_record.setdefault(draft.row["stable_id"], []).append(draft)
    found: dict[tuple[str, int], tuple[set, set]] = {}
    for line in log.splitlines():
        match = FAILURE.match(line)
        if match is None:
            raise ValueError(f"a line of the runner's log is not a case failure: {line[:120]}")
        key = (match["stable"], int(match["index"]))
        lanes, messages = found.setdefault(key, (set(), set()))
        lanes.add(match["lane"])
        messages.add(match["message"])
    counts = RUN_LINE.search(run)
    if counts is None:
        raise ValueError("the runner's summary line is missing")
    rows = []
    for (stable_id, index), (lanes, messages) in sorted(found.items()):
        draft = by_record[stable_id][index]
        reason = explain(draft, lanes, messages)
        rows.append(
            [
                stable_id,
                draft.row["architectural_form"],
                f"{draft.word:08x}",
                draft.label,
                ",".join(sorted(lanes)),
                "; ".join(sorted(messages)),
                reason or "",
            ]
        )
    totals = {
        "gadgets_cases": int(counts[1]),
        "jit_cases": int(counts[2]),
        "failure_lines": int(counts[3]),
        "differing_cases": len(rows),
        "explained": sum(1 for row in rows if row[6]),
        "unexplained": sum(1 for row in rows if not row[6]),
    }
    if totals["failure_lines"] != len(log.splitlines()):
        raise ValueError("the runner's failure count is not its failure lines")
    return rows, totals


def render(rows: list[list[str]]) -> bytes:
    header = "stable_id\tform\tword\tcase\tlanes\tdifference\tbecause\n"
    return (header + "".join("\t".join(row) + "\n" for row in rows)).encode()


def compare_engines(options: argparse.Namespace) -> int:
    rows, totals = differences(
        pathlib.Path(options.stderr).read_text(), pathlib.Path(options.stdout).read_text()
    )
    pathlib.Path(options.output).write_bytes(render(rows))
    print(json.dumps(totals, sort_keys=True))
    return 1 if totals["unexplained"] else 0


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
    keep.add_argument("--stderr", help="an engine run of the pack: its standard error")
    keep.add_argument("--stdout", help="and its standard output")
    keep.set_defaults(run=archive)
    engines = commands.add_parser("compare", help="classify an engine run of the pack")
    engines.add_argument("--stderr", required=True, help="the runner's standard error")
    engines.add_argument("--stdout", required=True, help="the runner's standard output")
    engines.add_argument("--output", required=True)
    engines.set_defaults(run=compare_engines)
    packed = commands.add_parser("pack", help="write an archive as a corpus pack")
    packed.add_argument("--archive", default=str(ARCHIVE))
    packed.add_argument("--output", required=True)
    packed.set_defaults(run=pack)
    verify = commands.add_parser("check", help="verify an archive")
    verify.add_argument("archive", nargs="?", default=str(ARCHIVE))
    verify.set_defaults(run=check)
    options = parser.parse_args()
    return options.run(options)


if __name__ == "__main__":
    sys.exit(main())
