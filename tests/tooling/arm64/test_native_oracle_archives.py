#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the native-oracle formats, generators, archives and snapshot.

The archives under tests/unit/arm64/native_oracle hold what an arm64 Linux
host with SVE2 did with the cases of tools/arm64-tests/sve-native-corpus.py,
a64-cloud-corpus.py, a64-differential-corpus.py, sm0-native-corpus.py and
native-corpus-replay.py, and the kernel-visible snapshot of that host. None of
this needs that host: the test runs each archive's check (which regenerates
its request from the inputs the archive keeps, compares the digests and
decodes the response against it; the replay check also rebuilds the corpus
pack), and then breaks each part in turn (a flipped response or request byte,
one changed digest, size, host, run count, summary or input, an altered
frozen copy, a changed generator constant, a changed classification rule),
each of which must be refused or must change what the tool reports.
"""

from __future__ import annotations

import argparse
import contextlib
import importlib.util
import io
import json
import lzma
import pathlib
import shutil
import struct
import subprocess
import sys
import tempfile
import types

sys.dont_write_bytecode = True

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
TOOLS = REPOSITORY / "tools" / "arm64-tests"
ARCHIVES = REPOSITORY / "tests" / "unit" / "arm64" / "native_oracle"
NAMES = ("sve-vl16", "a64-cloud", "a64-differential", "sm0-vl16", "corpus-replay")


def load(name: str, path: pathlib.Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


wire = load("sve_native_wire", TOOLS / "sve_native_wire.py")
snapshot_tool = load("native_snapshot", TOOLS / "native_snapshot.py")
sve = load("sve_native_corpus", TOOLS / "sve-native-corpus.py")
cloud = load("a64_cloud_corpus", TOOLS / "a64-cloud-corpus.py")
corpus = load("build_unit_corpus", TOOLS / "build-unit-corpus.py")
replay = load("native_corpus_replay", TOOLS / "native-corpus-replay.py")
differential = load("a64_differential_corpus", TOOLS / "a64-differential-corpus.py")
sm0native = load("sm0_native_corpus", TOOLS / "sm0-native-corpus.py")
native_archive = load("native_archive", TOOLS / "native_archive.py")
table_module = load("sme_encoding_table", TOOLS / "sme_encoding_table.py")


def refused(call, *arguments) -> bool:
    try:
        call(*arguments)
    except ValueError:
        return True
    return False


def run_check(module, path: pathlib.Path, **extra) -> tuple[int, str]:
    errors = io.StringIO()
    with contextlib.redirect_stderr(errors), contextlib.redirect_stdout(io.StringIO()):
        status = module.check(argparse.Namespace(archive=str(path), **extra))
    return status, errors.getvalue()


# --------------------------------------------------------------------------
# Wire formats


def sample_cases() -> list:
    state = wire.State(
        x={0: 1, 31: 0x1234},
        nzcv=0xA000_0000,
        fpcr=0x400000,
        fpsr=3,
        z={3: bytes(range(16))},
        p={5: b"\x55\xaa"},
        ffr=b"\x01\x80",
    )
    regions = (
        wire.Region(0x5100_0000, 0x1000, 3, seed=7),
        wire.Region(0x5100_1000, 16, 1, data=bytes(range(16))),
        wire.Region(0x5100_2000, 0x1000, 3, blob=1),
    )
    return [wire.Case((0x04200000, wire.SVC), 0, state, regions), wire.Case((wire.SVC,), 0)]


def encode_response(cases, results, host) -> bytes:
    out = bytearray(wire.RESPONSE_MAGIC)
    out += struct.pack("<II", wire.RESPONSE_VERSION, host["vl"])
    out += struct.pack("<QQQ", host["hwcap"], host["hwcap2"], host["midr"])
    out += struct.pack("<I", len(results))
    codes = {name: number for number, name in wire.EVENTS.items()}
    for result in results:
        out += struct.pack(
            "<IIQIII",
            codes[result.event],
            result.pc_offset,
            result.fault_address,
            result.esr,
            result.signal,
            result.si_code,
        )
        out += struct.pack("<B", result.sve_registers)
        wire._put_state(out, result.state)
        for runs in result.runs:
            out += struct.pack("<I", len(runs))
            for offset, data in runs:
                out += struct.pack("<II", offset, len(data)) + data
    return bytes(out)


def wire_failures() -> list[str]:
    failures = []
    cases = sample_cases()
    blobs = (b"zero", bytes(0x1000))
    request = wire.write_request(cases, blobs)
    again, again_blobs = wire.read_request(request)
    if again != cases or again_blobs != blobs:
        failures.append("a request does not survive its own encoding")
    plain = wire.write_request([cases[1]])
    if wire.read_request(plain)[0] != [cases[1]] or plain[8:12] != struct.pack(
        "<I", wire.REQUEST_VERSION
    ):
        failures.append("a request without blobs is not version 1")
    for damaged in (
        request[:-1],
        request + b"\0",
        b"X" + request[1:],
        request[:8] + struct.pack("<I", 9) + request[12:],
    ):
        if not refused(wire.read_request, damaged):
            failures.append("a damaged request was accepted")
    state = wire.State(x={1: 5}, nzcv=0x4000_0000, z={0: bytes(16)})
    results = [
        wire.Result("system-call", 8, 0, 0, 0, 0, True, state, (((0, b"ab"),), (), ((4, b"xyz"),))),
        wire.Result(
            "memory-fault", 4, 0x5100_3000, 0x92000047, 11, 2, False, wire.State(), ((), (), ())
        ),
    ]
    host = {"vl": 16, "hwcap": 0xEFFFFFFF, "hwcap2": 0x3F3FF, "midr": 0x410FD4F1}
    shaped = sample_cases()[:1] * 2
    response = encode_response(shaped, results, host)
    got_host, got = wire.read_response(response, shaped)
    if got_host != host or got != results:
        failures.append("a response does not survive its own encoding")
    for damaged in (response[:-1], response + b"\0", b"X" + response[1:]):
        if not refused(wire.read_response, damaged, shaped):
            failures.append("a damaged response was accepted")
    if not refused(wire.read_response, response, shaped[:1]):
        failures.append("a response for another request was accepted")
    case = wire.Case((wire.SVC,), 0, wire.State(x={2: 9}, z={1: b"\1" * 16}))
    final = wire.final_state(
        case,
        wire.Result(
            "system-call", 0, 0, 0, 0, 0, True, wire.State(x={3: 4}, z={1: b"\2" * 16}), ()
        ),
    )
    if (
        final.x[2] != 9
        or final.x[3] != 4
        or final.z[1] != b"\2" * 16
        or final.x[4] != wire.base_x(4)
        or final.z[0] != wire.base_z(0)
    ):
        failures.append("the final state is not the initial one overlaid")
    memory = wire.final_memory(
        wire.Case((wire.SVC,), 0, regions=(wire.Region(0, 8, 3, data=b"abcdefgh"),)),
        wire.Result("system-call", 0, 0, 0, 0, 0, True, wire.State(), (((2, b"ZZ"),),)),
    )
    if memory != [b"abZZefgh"]:
        failures.append("the final memory does not apply the changed runs")
    # A syndrome or a fault address belongs to a memory fault only.
    fault = wire.Result("memory-fault", 0, 0x1000, 0x92000007, 11, 1, True, wire.State(), ())
    plain = wire.Result("system-call", 0, 0, 0, 5, 1, True, wire.State(), ())
    if native_archive.stale_failures([fault, plain]):
        failures.append("a memory fault's syndrome was taken for a stale one")
    for stale in (
        wire.Result("system-call", 0, 0, 0x92000007, 5, 1, True, wire.State(), ()),
        wire.Result("illegal-instruction", 0, 0x1000, 0, 4, 1, True, wire.State(), ()),
    ):
        if not native_archive.stale_failures([fault, stale]):
            failures.append(f"a {stale.event} with a syndrome or fault address was accepted")
    return failures


def base_fill_failures() -> list[str]:
    """The oracle starts every case from the corpus's own register fill."""
    failures = []
    for index in range(32):
        if wire.base_x(index) != corpus.fill_register(index) or wire.base_z(
            index
        ) != corpus.fill_vector(index):
            failures.append(f"the oracle's fill of register {index} is not the corpus's")
    for index in range(0, 0x10000, 997):
        if wire.fill_hash(index) != corpus.fill_hash(index):
            failures.append("the oracle's region fill hash is not the corpus's")
            break
    return failures


# --------------------------------------------------------------------------
# Archives and their generators


def mutated_copy(source: pathlib.Path, scratch: pathlib.Path, change):
    target = scratch / source.name
    shutil.copytree(source, target)
    change(target)
    return target


def flip_response(path: pathlib.Path) -> None:
    data = bytearray(lzma.decompress((path / "response.xz").read_bytes()))
    data[len(data) // 2] ^= 1
    (path / "response.xz").write_bytes(lzma.compress(bytes(data)))


def flip_request(path: pathlib.Path) -> None:
    """A kept request with one byte changed (its digest no longer fits)."""
    data = bytearray(lzma.decompress((path / "request.xz").read_bytes()))
    data[len(data) // 2] ^= 1
    (path / "request.xz").write_bytes(lzma.compress(bytes(data)))


def edit_manifest(**changes):
    def change(path: pathlib.Path) -> None:
        manifest = json.loads((path / "manifest.json").read_text())
        manifest.update(changes)
        (path / "manifest.json").write_text(json.dumps(manifest))

    return change


def edit_host(**changes):
    def change(path: pathlib.Path) -> None:
        manifest = json.loads((path / "manifest.json").read_text())
        manifest["host"].update(changes)
        (path / "manifest.json").write_text(json.dumps(manifest))

    return change


def flip_differences(path: pathlib.Path) -> None:
    """The differences table with its first rule struck out and its digest
    kept consistent, so only the rule check can refuse it."""
    table = lzma.decompress((path / "differences.tsv.xz").read_bytes()).decode().splitlines()
    first = table[1].split("\t")
    first[6] = ""
    table[1] = "\t".join(first)
    data = ("\n".join(table) + "\n").encode()
    (path / "differences.tsv.xz").write_bytes(lzma.compress(data))
    manifest = json.loads((path / "manifest.json").read_text())
    key = "engines" if "engines" in manifest else None
    if key:
        manifest["engines"]["differences_sha256"] = differential.digest(data)
    else:
        manifest["differences_sha256"] = replay.digest(data)
    (path / "manifest.json").write_text(json.dumps(manifest))


def edit_engines(**changes):
    def change(path: pathlib.Path) -> None:
        manifest = json.loads((path / "manifest.json").read_text())
        manifest["engines"].update(changes)
        (path / "manifest.json").write_text(json.dumps(manifest))

    return change


def drop_input(path: pathlib.Path) -> None:
    manifest = json.loads((path / "manifest.json").read_text())
    manifest["inputs"].pop(sorted(manifest["inputs"])[0])
    (path / "manifest.json").write_text(json.dumps(manifest))


def other_input(path: pathlib.Path) -> None:
    manifest = json.loads((path / "manifest.json").read_text())
    name = sorted(manifest["inputs"])[0]
    manifest["inputs"][name] = "0" * 64
    (path / "manifest.json").write_text(json.dumps(manifest))


def replay_pack(scratch: pathlib.Path) -> pathlib.Path | None:
    """The pack tools/instruction-corpus/source.py makes of the corpus
    source, when it is the one the replay archive was captured from; None
    once the corpus has moved on (the archive then stands on what it keeps)."""
    out = scratch / "corpus-pack"
    out.mkdir()
    command = [
        sys.executable,
        "-B",
        str(REPOSITORY / "tools/instruction-corpus/source.py"),
        "--source",
        str(REPOSITORY / "tests/unit/arm64/corpus/source"),
        "--output",
        str(out),
    ]
    subprocess.run(command, check=True, stdout=subprocess.DEVNULL, timeout=250)
    pack = out / "a64_instruction_corpus.pack"
    manifest = json.loads((ARCHIVES / "corpus-replay" / "manifest.json").read_text())
    return pack if replay.pack_digest(pack) == manifest["pack_sha256"] else None


# What a mutant that changes one digest must say, and what it must not.
DIGEST_WORDS = {"request": ("request", "response"), "response": ("response", "request")}


def archive_failures(scratch: pathlib.Path) -> list[str]:
    failures = []
    pack = replay_pack(scratch)
    for name, module, extra in (
        ("sve-vl16", sve, {}),
        ("a64-cloud", cloud, {}),
        ("a64-differential", differential, {}),
        ("sm0-vl16", sm0native, {}),
        ("corpus-replay", replay, {"pack": pack}),
    ):
        source = ARCHIVES / name
        status, errors = run_check(module, source, **extra)
        if status:
            failures.append(f"{name}: {errors.strip()}")
            continue
        # Each digest alone: the check must name that digest and no other.
        for which in ("request", "response"):
            directory = scratch / f"{name}-{which}-digest"
            directory.mkdir()
            target = mutated_copy(source, directory, edit_manifest(**{f"{which}_sha256": "0" * 64}))
            status, errors = run_check(module, target, **extra)
            named, other = DIGEST_WORDS[which]
            if status == 0 or named not in errors or other in errors:
                failures.append(f"{name}: another {which} digest was not refused by itself")
        mutants = {
            "a flipped response byte": flip_response,
            "a request size": edit_manifest(request_bytes=1),
            "a response size": edit_manifest(response_bytes=1),
            "a run count": edit_manifest(runs=1),
            "another host": edit_host(midr="0x0"),
            "an unstable case": edit_manifest(unstable_cases=[0]),
            "a case count": edit_manifest(cases=1),
        }
        if name in ("sm0-vl16", "corpus-replay"):
            mutants["a changed kept request"] = flip_request
        if name != "corpus-replay":
            mutants["a changed summary"] = edit_manifest(summary={})
        if name == "sve-vl16":
            # A case listed as differing only in a translation fault's level
            # must be one (case 0 is an ordinary case).
            mutants["a case that is no translation fault"] = edit_manifest(
                translation_level_cases=[0]
            )
        if name == "a64-cloud":
            mutants["a changed second summary"] = edit_manifest(summary_second_run={})
        if name in ("sve-vl16", "a64-cloud", "a64-differential"):
            mutants["no input listed"] = edit_manifest(inputs={})
            mutants["an input dropped"] = drop_input
            mutants["another input digest"] = other_input
        if name == "corpus-replay":
            mutants["a changed differences table"] = flip_differences
            mutants["a differences digest"] = edit_manifest(differences_sha256="0" * 64)
            mutants["other totals"] = edit_manifest(totals={"same": 1})
            mutants["other reasons"] = edit_manifest(explained_by={})
        if name == "a64-differential":
            mutants["a changed differences table"] = flip_differences
            mutants["a differences digest"] = edit_engines(differences_sha256="0" * 64)
            mutants["an unexplained difference"] = edit_engines(unexplained=1)
            mutants["another engine pack"] = edit_engines(pack_sha256="0" * 64)
        if name == "sm0-vl16":
            mutants["an explained difference dropped"] = edit_manifest(explained_cases=[])
            mutants["an unexplained difference"] = edit_manifest(unexplained_cases=[1])
        for label, change in mutants.items():
            directory = scratch / f"{name}-{label.replace(' ', '-')}"
            directory.mkdir()
            target = mutated_copy(source, directory, change)
            status, _errors = run_check(module, target, **extra)
            if status == 0:
                failures.append(f"{name}: {label} passed the check")
    failures += replay_pack_failures(scratch, pack)
    failures += frozen_input_failures(scratch)
    for name, key in (
        ("sve-vl16", "unstable_cases"),
        ("a64-cloud", "unstable_cases"),
        ("a64-differential", "unstable_cases"),
        ("sm0-vl16", "unstable_cases"),
        ("corpus-replay", "unstable_cases"),
    ):
        manifest = json.loads((ARCHIVES / name / "manifest.json").read_text())
        # Only the corpus replay may hold a case whose two runs differ: a
        # store-exclusive's monitor, which the hardware can lose at any time.
        allowed = name == "corpus-replay" and manifest.get("unstable_reason") == (
            replay.UNSTABLE_REASON
        )
        if (manifest[key] and not allowed) or manifest["runs"] != 2:
            failures.append(f"{name} was not two runs that agree")
    return failures


def replay_pack_failures(scratch: pathlib.Path, pack: pathlib.Path | None) -> list[str]:
    """The replay archive against the pack it was captured from: the pack
    makes its request and the rules classify its response as its table
    says, and a pack or a rule that differs is refused."""
    failures = []
    source = ARCHIVES / "corpus-replay"
    if pack is None:
        print("note: the corpus is no longer the replay archive's; it is checked as it stands")
        return failures
    other = scratch / "other-pack"
    other.mkdir()
    data = bytearray(pack.read_bytes())
    data[len(data) // 2] ^= 1
    (other / pack.name).write_bytes(bytes(data))
    status, errors = run_check(replay, source, pack=other / pack.name)
    if status == 0 or "not the one the archive was captured from" not in errors:
        failures.append("corpus-replay: another pack was accepted")
    original = replay.explain
    replay.explain = lambda record, case, result, found: None
    try:
        status, errors = run_check(replay, source, pack=pack)
    finally:
        replay.explain = original
    if status == 0 or "no longer classify" not in errors:
        failures.append("corpus-replay: a changed rule kept the archive valid")
    return failures


@contextlib.contextmanager
def other_live_file(name: str, scratch: pathlib.Path, text: bytes):
    """A generator input whose live copy is not the frozen one."""
    path = scratch / f"live-{name}"
    path.write_bytes(text)
    saved = native_archive.LIVE[name], native_archive.PATHS[name], table_module.TABLE
    native_archive.LIVE[name] = native_archive.PATHS[name] = path
    if name == native_archive.TABLE_NAME:
        table_module.TABLE = path
    try:
        yield
    finally:
        native_archive.LIVE[name], native_archive.PATHS[name], table_module.TABLE = saved


def frozen_input_failures(scratch: pathlib.Path) -> list[str]:
    """Each archive is checked from the inputs it kept, whatever the live
    files say, and a frozen copy that is altered or unlisted is refused."""
    failures = []
    manifests = [json.loads((ARCHIVES / n / "manifest.json").read_text()) for n in NAMES]
    if native_archive.unreferenced(manifests):
        failures.append(f"inputs no manifest lists: {native_archive.unreferenced(manifests)}")
    for manifest in manifests:
        for name, sha256 in manifest.get("inputs", {}).items():
            try:
                native_archive.frozen_bytes(name, sha256)
            except ValueError as error:
                failures.append(str(error))
    for archive, module, caches, names in (
        ("sve-vl16", sve, (sve.table, sve.drafts), [native_archive.TABLE_NAME]),
        ("a64-cloud", cloud, (cloud.crypto_rows, cloud.drafts), [native_archive.TABLE_NAME]),
        (
            "a64-differential",
            differential,
            (differential.classes, differential.drafts),
            [
                "a64_instruction_inventory.tsv",
                "a64_instruction_allocations.tsv",
                native_archive.HEADER_NAME,
            ],
        ),
    ):
        source = ARCHIVES / archive
        for name in names:
            with other_live_file(name, scratch, b"not what the archive was captured with\n"):
                status, errors = run_check(module, source)
                if status:
                    failures.append(f"{archive}: a changed live {name} broke the check: {errors}")
            for cache in caches:
                cache.cache_clear()
        # A frozen copy that is not what its name says is refused.
        manifest = json.loads((source / "manifest.json").read_text())
        for name, sha256 in sorted(manifest["inputs"].items()):
            altered = scratch / f"frozen-{archive}-{name}"
            shutil.copytree(native_archive.FROZEN, altered)
            (altered / native_archive.frozen_path(name, sha256).name).write_bytes(
                lzma.compress(b"another file\n")
            )
            saved = native_archive.FROZEN
            native_archive.FROZEN = altered
            try:
                with other_live_file(name, scratch, b"changed\n"):
                    status, errors = run_check(module, source)
            finally:
                native_archive.FROZEN = saved
            for cache in caches:
                cache.cache_clear()
            if status == 0 or "does not match its digest" not in errors:
                failures.append(f"{archive}: an altered frozen {name} was accepted")
    return failures


def generator_failures(scratch: pathlib.Path) -> list[str]:
    """A changed generator no longer reproduces the archived request."""
    failures = []
    source = ARCHIVES / "a64-cloud"
    for label, name, value in (
        ("a register pattern", "REGISTER_PATTERNS", cloud.REGISTER_PATTERNS[:-1]),
        ("the number of random inputs", "RANDOM_INPUTS", 9),
        ("the destination registers", "DESTINATIONS", (0, 1)),
        ("the repeats of a random read", "REPEATS", 2),
    ):
        original = getattr(cloud, name)
        setattr(cloud, name, value)
        cloud.drafts.cache_clear()
        try:
            status, _errors = run_check(cloud, source)
        finally:
            setattr(cloud, name, original)
            cloud.drafts.cache_clear()
        if status == 0:
            failures.append(f"a64-cloud: changing {label} kept the archive valid")
    first = {i: word for i, (_, word) in enumerate(cloud.crypto_words(cloud.crypto_rows()[3]))}
    immediates = {word >> 12 & 3 for word in first.values()}
    if immediates != {0, 1, 2, 3}:
        failures.append("an SM3TT class is not tried with every immediate")
    for row in cloud.crypto_rows():
        for _suffix, word in cloud.crypto_words(row):
            if word & row.mask != row.value:
                failures.append(f"{row.encoding}: a word is outside its class")
    families = {d.label.split()[0] for d in cloud.drafts()}
    if not {"RNDR", "RNDRRS"} <= families:
        failures.append("the cloud request lacks a family")
    limited = [d for d in cloud.drafts() if d.label.startswith(("LDLAR", "STLLR"))]
    fields = 0x1F << 16 | 0x1F << 10 | 0x3FF
    words = {d.words[0] & ~fields for d in limited}
    if words != {value & ~fields for _name, value, _size, _load in cloud.LIMITED_ORDERING}:
        failures.append("the limited-ordering cases do not cover the eight encodings")
    for name, value, size, _load in cloud.LIMITED_ORDERING:
        own = [d for d in limited if d.words[0] & 0xFFE0_0000 == value & 0xFFE0_0000]
        labels = {d.label.split(" ", 1)[1] for d in own}
        kinds = ("aligned +0", "nothing mapped", "read-only page", "stack pointer +8")
        kinds += ("zero register transfer", "transfer register is the base")
        kinds += ("misaligned by 1",) if size > 1 else ()
        missing = [kind for kind in kinds if kind not in labels]
        if missing:
            failures.append(f"{name}: no case for {missing}")
        sbo = {(d.words[0] >> 16 & 0x1F, d.words[0] >> 10 & 0x1F) for d in own}
        if len(sbo) != 16:
            failures.append(f"{name}: the should-be-one fields take {len(sbo)} of 16 values")
        if {d.words[0] & 0x1F for d in own} < {0, 31}:
            failures.append(f"{name}: the transfer register is never the zero register")
    # The SVE generator: every case's seed derives from its own row, so a
    # change to the random stream changes the request.
    original = sve.Stream.bytes
    sve.drafts.cache_clear()
    sve.Stream.bytes = lambda self, count: bytes(count)
    try:
        status, _errors = run_check(sve, ARCHIVES / "sve-vl16")
    finally:
        sve.Stream.bytes = original
        sve.drafts.cache_clear()
    if status == 0:
        failures.append("sve: a constant random stream kept the archive valid")
    return failures


def sm0_failures() -> list[str]:
    """The SM = 0 archive: its request, and an expectation or a rule that
    changes must no longer agree with the host."""
    failures = []
    source = ARCHIVES / "sm0-vl16"
    drafts = sm0native.drafts()
    kinds = {draft.kind for draft in drafts}
    if kinds != {"word", "spill"} or len(drafts) != 2721:
        failures.append("the SM = 0 request lacks a kind of case or has another size")
    if any(draft.scenario.svcr for draft in drafts if draft.scenario):
        failures.append("a case with ZA enabled is in the SM = 0 request")
    # The expectation: a changed one is a difference nothing explains.
    original = sm0native.sm0.execute

    def wrong(word: int):
        registers = original(word)
        registers.value[0] ^= 1
        return registers

    sm0native.sm0.execute = wrong
    try:
        status, _errors = run_check(sm0native, source)
    finally:
        sm0native.sm0.execute = original
    if status == 0:
        failures.append("sm0-vl16: another expectation for a word kept the archive valid")
    # The rule: without it the store of P is a difference nothing explains.
    original = sm0native.explained
    sm0native.explained = lambda *arguments: False
    try:
        status, _errors = run_check(sm0native, source)
    finally:
        sm0native.explained = original
    if status == 0:
        failures.append("sm0-vl16: dropping the rule kept the archive valid")
    # The rule accepts only the stored predicate, and only for a store of P.
    cases = [sm0native.case_of(draft) for draft in drafts]
    response = lzma.decompress((source / "response.xz").read_bytes())
    _host, results = wire.read_response(response, cases)
    marked = [
        index
        for index, draft in enumerate(drafts)
        if draft.scenario and draft.scenario.spill.store and draft.scenario.spill.predicate
    ]
    explained = [
        index
        for index in marked
        if sm0native.problems(drafts[index], cases[index], results[index])
        and sm0native.explained(
            drafts[index],
            cases[index],
            results[index],
            sm0native.problems(drafts[index], cases[index], results[index]),
        )
    ]
    if not explained or any(drafts[index].zero for index in explained):
        failures.append("the stored predicate is explained with every predicate zero")
    if any(
        sm0native.explained(drafts[index], cases[index], results[index], ["x0 changed"])
        for index in explained
    ):
        failures.append("a difference in a register was explained as a stored predicate")
    return failures


def differential_failures() -> list[str]:
    """The engine comparison of the A64 differential archive: its generator,
    its pack, its failure parser and its rules."""
    failures = []
    source = ARCHIVES / "a64-differential"
    for label, name, value in (
        ("a register pattern", "REGISTER_PATTERNS", differential.REGISTER_PATTERNS[:-1]),
        ("the random words of an allocation", "RANDOM_WORDS", 4),
        ("an input profile", "PROFILES", differential.PROFILES[:-1]),
    ):
        original = getattr(differential, name)
        setattr(differential, name, value)
        differential.drafts.cache_clear()
        try:
            status, _errors = run_check(differential, source)
        finally:
            setattr(differential, name, original)
            differential.drafts.cache_clear()
        if status == 0:
            failures.append(f"a64-differential: changing {label} kept the archive valid")
    drafts = differential.drafts()
    if len(drafts) != 46521 or len({d.row["stable_id"] for d in drafts}) != 485:
        failures.append("the differential request has another size than the archive's")
    for draft in drafts:
        mask = int(draft.row["encoding_mask"], 16)
        if draft.word & mask != int(draft.row["encoding_value"], 16):
            failures.append(f"{draft.name()}: a word is outside its allocation")
            break
    # What a host result becomes in the unit corpus.
    by_form = {d.row["stable_id"]: d for d in reversed(drafts)}
    draft = by_form["BASE-0002"]
    case = differential.case_of(draft)
    final = wire.State(x={1: 5}, nzcv=0x4000_0000, fpcr=draft.state.fpcr, fpsr=8)
    done = wire.Result("system-call", 4, 0, 0, 5, 1, True, final, ((), (), ()))
    made = differential.corpus_case(draft, case, done)
    expected = {name: value for name, value in made.expected[2]}
    if (
        made.event != "system-call"
        or made.retired != ("exact", 2)
        or made.invalid_encoding
        or expected != {"pc": wire.CODE_BASE + 8, "nzcv": 0x4000_0000, "fpsr": 8}
        or dict(made.expected[0]).get(1) != 5
        or made.words != ((0, draft.word), (4, wire.SVC))
    ):
        failures.append("a system call is not a case that ends after the SVC")
    refused_word = wire.Result(
        "illegal-instruction", 0, 0, 0, 4, 1, True, wire.State(), ((), (), ())
    )
    made = differential.corpus_case(draft, case, refused_word)
    if (
        made.event != "illegal-instruction"
        or made.retired != ("exact", 0)
        or not made.invalid_encoding
        or made.expected[:3] != ((), (), ())
    ):
        failures.append("an illegal instruction is not a case that leaves the state alone")
    if not refused(
        differential.corpus_case,
        draft,
        case,
        wire.Result("fatal", 0, 0, 0, 0, 0, True, wire.State(), ()),
    ):
        failures.append("a fatal result was made into a case")
    state = corpus_state_round_trip(draft, case, done)
    if state:
        failures.append(state)
    # The failure parser and the rules.
    sbo = by_form["BASE-0385"]
    word = next(
        d for d in drafts if d.row["stable_id"] == "BASE-0385" and d.word & 0x7C00 != 0x7C00
    )
    right = next(
        d for d in drafts if d.row["stable_id"] == "BASE-0385" and d.word & 0x7C00 == 0x7C00
    )
    both = {"gadgets", "jit"}
    refuses = {differential.ENGINE_REFUSES}
    if differential.explain(word, both, refuses) is None:
        failures.append("a wrong should-be-one field is not explained")
    if differential.explain(right, both, refuses) is not None:
        failures.append("a right should-be-one field is explained")
    if differential.explain(word, {"jit"}, refuses) is not None:
        failures.append("a difference of one lane only is explained")
    if differential.explain(word, both, {"x1 expected 0x1 actual 0"}) is not None:
        failures.append("another difference is explained as a should-be-one field")
    if differential.explain(sbo, both, refuses | {"x1 expected 0x1 actual 0"}) is not None:
        failures.append("a case with two differences is explained")
    other = next(d for d in drafts if d.row["stable_id"] == "BASE-0002")
    if differential.explain(other, both, refuses) is not None:
        failures.append("a form without a should-be field is explained")
    lines = []
    for lane in sorted(both):
        lines.append(
            f'FAIL native-differential/BASE-0385 SMULH case {_index(word)} "{word.word:08x} {word.label}" '
            f"(a64-native-differential) entry {word.word:#010x} {lane}: {differential.ENGINE_REFUSES}"
        )
    run = "arm64 instruction corpus (4 KiB pages): records=485 cases=46521 gadgets=46521 gadgets-skipped-by-host-feature=0 jit=46521 jit-skipped-by-host-feature=0 jit-unavailable=0 failures=2 0.3s"
    rows, totals = differential.differences("\n".join(lines), run)
    if totals["differing_cases"] != 1 or totals["explained"] != 1 or totals["unexplained"]:
        failures.append("one explained failure was not counted as one")
    if len(rows) != 1 or rows[0][2] != f"{word.word:08x}":
        failures.append("a failure did not find its case")
    for label, log, text in (
        ("a line that is no failure", "garbage", run),
        ("a count that is not its lines", "\n".join(lines[:1]), run),
        ("a missing summary", "\n".join(lines), "no summary"),
    ):
        if not refused(differential.differences, log, text):
            failures.append(f"{label} was accepted")
    other_lane = lines[0].replace(" gadgets:", " jit:")
    rows, totals = differential.differences(other_lane + "\n" + other_lane, run)
    if totals["unexplained"] != 1:
        failures.append("a failure of one lane was explained")
    return failures


def _index(draft) -> int:
    """The position of a draft among its allocation's cases."""
    same = [d for d in differential.drafts() if d.row["stable_id"] == draft.row["stable_id"]]
    return same.index(draft)


def corpus_state_round_trip(draft, case, result) -> str | None:
    """A case survives the pack's own encoding and decoding."""
    made = differential.corpus_case(draft, case, result)
    record = corpus.Record(
        name="native-differential/x",
        producer=differential.PRODUCER,
        site=differential.SITE,
        options=0,
        profiles=2,
        programs=[(0, made.words)],
        cases=[(0, made)],
    )
    tokens = corpus.feature_tokens()
    data = corpus.encode_pack(corpus.Corpus(meta={}, blobs={}, records=[record]), tokens)
    decoded, _tokens = corpus.decode_pack(data)
    got = decoded.records[0].cases[0][1]
    if got.identity() != made.identity():
        return "a case does not survive the pack's encoding"
    return None


def random_read_failures() -> list[str]:
    """RNDR and RNDRRS: a value or a failure are architected, nothing else."""
    failures = []
    drafts = cloud.drafts()
    index = next(i for i, d in enumerate(drafts) if d.label.startswith("RNDR x8 nzcv0"))
    draft = drafts[index]
    register = draft.register

    def result(nzcv: int, value: int, other: int | None = None):
        state = wire.State(nzcv=nzcv << 28, x={register: value})
        if other is not None:
            state.x[other] = 1
        return wire.Result("system-call", 4, 0, 0, 0, 0, True, state, ())

    success, failure = result(0, 0x1234), result(4, 0)
    odd = [result(8, 0x1234), result(0, 0), result(4, 5), result(2, 0)]
    if cloud.outcome(draft, success) != "success" or cloud.outcome(draft, failure) != "failure":
        failures.append("an architected random read is not recognized")
    for item in odd:
        if cloud.outcome(draft, item) != "unexpected":
            failures.append("an unarchitected random read was accepted")
    zeros = [None] * len(drafts)

    def pair(one, two):
        left, right = list(zeros), list(zeros)
        left[index], right[index] = one, two
        for i, d in enumerate(drafts):
            if i != index:
                left[i] = right[i] = wire.Result(
                    "system-call",
                    4,
                    0,
                    0,
                    0,
                    0,
                    True,
                    wire.State(x={0: 0})
                    if not d.random
                    else wire.State(nzcv=0, x={d.register: 3} if d.register is not None else {}),
                    (),
                )
        return cloud.compare_results(left, right)

    if pair(result(0, 1), result(0, 2)) != ([], []):
        failures.append("two different random values count as a difference")
    if pair(result(0, 1), result(4, 0)) != ([], []):
        failures.append("a success and a failure count as a difference")
    if pair(result(0, 1), result(0, 2, other=9))[0] != [index]:
        failures.append("a difference outside the random register was missed")
    if pair(result(0, 1), odd[0])[1] != [index]:
        failures.append("an unarchitected outcome was not reported")
    return failures


# --------------------------------------------------------------------------
# The replay's explanation rules


def fake_case(name="case", event="system-call"):
    return types.SimpleNamespace(name=name, event=event)


def fake_record(producer="arm64-base-x"):
    return types.SimpleNamespace(producer=producer, svl=0)


def fake_result(event="system-call"):
    return types.SimpleNamespace(event=event)


def rule_failures() -> list[str]:
    failures = []
    explain = replay.explain
    cases = [
        (
            "an absent feature the host implements",
            (
                fake_record("arm64-absent-sm3"),
                fake_case(event="illegal-instruction"),
                fake_result(),
                [("event", "system-call", "illegal-instruction")],
            ),
            True,
        ),
        (
            "an event difference with no rule",
            (
                fake_record(),
                fake_case(),
                fake_result("memory-fault"),
                [("event", "memory-fault", "system-call")],
            ),
            False,
        ),
        (
            "FPCR bits the host lacks",
            (fake_record(), fake_case(), fake_result(), [("fpcr", 0x0040_0000, 0x0840_0000)]),
            True,
        ),
        (
            "an FPCR difference inside the host's bits",
            (fake_record(), fake_case(), fake_result(), [("fpcr", 0x0040_0000, 0x0080_0000)]),
            False,
        ),
        (
            "the flags the host keeps in FPSR",
            (
                fake_record(),
                fake_case(),
                fake_result(),
                [("fpsr", 0x4000_0000, 0), ("fpcr", 0, 0x0000_0100)],
            ),
            True,
        ),
        (
            "an FPSR difference in the cumulative bits",
            (fake_record(), fake_case(), fake_result(), [("fpsr", 0x1, 0)]),
            False,
        ),
        (
            "a register difference with no rule",
            (fake_record(), fake_case(), fake_result(), [("x3", 1, 2)]),
            False,
        ),
        (
            "a tagged fault address",
            (
                fake_record(),
                fake_case(),
                fake_result(),
                [("fault", 0x5100_0000, 0xAB00_0000_5100_0000)],
            ),
            True,
        ),
    ]
    for label, arguments, wanted in cases:
        if bool(explain(*arguments)) != wanted:
            failures.append(f"explain: {label} is {'unexplained' if wanted else 'explained'}")
    # Words the host must not run: a system call other than the oracle's, a
    # wait for an event, a write to a register the oracle needs.
    for word, safe in (
        (0xD503_201F, True),
        (0xD503_205F, False),
        (0xD400_0001, True),
        (0xD400_0021, False),
        (0xD53B_4200, True),
        (0xD51B_4200, True),
        (0xD518_1000, False),
        (0xD500_401F, False),
    ):
        if replay.safe_word(word) != safe:
            failures.append(f"safe_word({word:#x}) is not {safe}")
    plain = types.SimpleNamespace(
        svl=0,
        validator=None,
        event="system-call",
        native=(),
        initial=((), (), ()),
        entry=0,
        memory=(),
    )
    record = fake_record()
    if replay.selection(record, plain, [(0, 0x8B01_0020)]) is not None:
        failures.append("an ordinary case is not replayed")
    for label, change in (
        ("a validator", {"validator": object()}),
        ("a feature the host lacks", {"native": ("sve2p1",)}),
        ("an unaligned entry", {"entry": 2}),
        ("an event it cannot reproduce", {"event": "undefined-event"}),
    ):
        mutated = types.SimpleNamespace(**{**vars(plain), **change})
        if replay.selection(record, mutated, [(0, 0x8B01_0020)]) is None:
            failures.append(f"a case with {label} is replayed")
    return failures


# --------------------------------------------------------------------------
# The kernel-visible snapshot


def snapshot_failures() -> list[str]:
    failures = []
    snapshot = snapshot_tool.load()
    found = snapshot_tool.problems(snapshot)
    if found:
        failures += [f"snapshot: {line}" for line in found]
        return failures
    if (
        snapshot_tool.sve_record_size(16, True) != 576
        or snapshot_tool.sve_record_size(16, False) != 16
    ):
        failures.append("the SVE record size model is wrong")

    def mutant(change) -> list[str]:
        copy = json.loads(json.dumps(snapshot))
        change(copy)
        return snapshot_tool.problems(copy)

    def drop_name(name):
        def change(copy):
            copy["auxv"]["AT_HWCAP_names"].remove(name)

        return change

    def set_register(name, value):
        def change(copy):
            for entry in copy["system_registers"]["readable"]:
                if entry["name"] == name:
                    entry["value"] = value

        return change

    def frame_size(copy):
        for frame in copy["signal_frames"]:
            for record in frame["records"]:
                if record["magic"] == "0x53564501":
                    record["size"] += 16

    def set_vl(copy):
        copy["ptrace"]["NT_ARM_SVE_live"]["header"]["vl"] = 32

    def bad_set_vl(copy):
        copy["prctl"]["PR_SVE_SET_VL"][0]["result"] = 16

    def lost_register(copy):
        copy["ptrace"]["NT_ARM_SVE_live"]["layout"] = "z_match=0 p_match=1 ffr_match=1"

    def forked_control(copy):
        copy["vector_length_inheritance"][2]["observed"]["in_a_forked_child"] = "0x10"

    def lost_inherit(copy):
        copy["vector_length_inheritance"][2]["observed"]["after_exec"] = "0x10"

    def accepted_flag(copy):
        copy["vector_length_inheritance"][10]["observed"]["steps"][0]["result"] = 16

    def kept_handler_change(copy):
        copy["signal_return"]["cases"][0]["after"]["z0"] = "00" * 16

    def sve_record_wins(copy):
        block = copy["signal_return"]
        block["cases"][1]["after"]["z0"] = block["edit"]["z0"]

    def lost_control(copy):
        copy["signal_return"]["cases"][4]["after"]["fpcr"] = "0x00000000"

    def survived_length(copy):
        copy["signal_return"]["cases"][6]["result"] = "exit 0"

    def written_length(copy):
        for entry in copy["ptrace_refusals"]["set"]:
            if entry["write"] == "vector length 17":
                entry["result"] = 0

    def unclamped(copy):
        for entry in copy["ptrace_refusals"]["set"]:
            if entry["write"] == "vector length 32":
                entry["header_after"]["vl"] = 32

    def kept_predicates(copy):
        for entry in copy["ptrace_refusals"]["set"]:
            if entry["write"] == "the header alone, in FPSIMD format":
                entry["p_all_zero"] = False

    def refused_aligned(copy):
        for entry in copy["ptrace_refusals"]["get"]:
            if entry["request"] == "buffer of 544 bytes":
                entry["result"], entry["errno"] = -1, 22

    def taken_odd(copy):
        for entry in copy["ptrace_refusals"]["get"]:
            if entry["request"] == "buffer of 591 bytes":
                entry["result"], entry["errno"] = 0, 0

    def taken_empty(copy):
        for entry in copy["ptrace_refusals"]["set"]:
            if entry["write"] == "no bytes":
                entry["result"], entry["errno"] = 0, 0

    def cut_write(name, field, value):
        def change(copy):
            for entry in copy["ptrace_refusals"]["set"]:
                if entry["write"] == name:
                    entry[field] = value

        return change

    def refused_extra_argument(copy):
        for entry in copy["vector_length_inheritance"]:
            if entry["scenario"] == "a nonzero third argument":
                entry["observed"]["steps"][0].update(result=-1, errno=22)

    def stopped_by_reserved_flag(copy):
        copy["signal_return"]["cases"][10]["result"] = "signal 11"

    mutants = {
        "a ptrace read of a multiple of 16 bytes refused": refused_aligned,
        "a ptrace read of 591 bytes taken": taken_odd,
        "a ptrace write of no bytes taken": taken_empty,
        "a write cut after P7 that sets no predicate": cut_write(
            "SVE format, 544 bytes: through P7", "p_filled", 0
        ),
        "a write cut after Z0 that sets two Z registers": cut_write(
            "SVE format, 32 bytes: the header and Z0", "z_filled", 2
        ),
        "a write through FFR that leaves FFR": cut_write(
            "SVE format, 576 bytes: through FFR", "ffr", "0000"
        ),
        "an FPSIMD write cut after V0 that keeps predicates": cut_write(
            "FPSIMD format, 32 bytes: the header and V0", "p_all_zero", False
        ),
        "a PR_SVE_SET_VL with a third argument refused": refused_extra_argument,
        "a reserved SVE record flag that stops the program": stopped_by_reserved_flag,
        "a forked child with another vector length control": forked_control,
        "an inherit flag lost by exec": lost_inherit,
        "a prctl flag nobody defines accepted": accepted_flag,
        "a handler's register change kept": kept_handler_change,
        "a Z register edit that beats the FPSIMD record": sve_record_wins,
        "an FPCR edit that is lost": lost_control,
        "a frame with another vector length that returns": survived_length,
        "a ptrace vector length of 17 written": written_length,
        "a ptrace vector length that is not clamped": unclamped,
        "an FPSIMD write that keeps the predicates": kept_predicates,
        "a missing capability name": drop_name("sm4"),
        "a missing SVE2 name": drop_name("sve2"),
        "a changed MIDR": set_register("S3_0_C0_C0_0", "0x00000000410fd4f2"),
        "a zeroed ZFR0": set_register("S3_0_C0_C4_4", "0x0"),
        "a zeroed ISAR0": set_register("S3_0_C0_C6_0", "0x0"),
        "a wrong SVE record size": frame_size,
        "a wrong ptrace vector length": set_vl,
        "a PR_SVE_SET_VL that accepts 0": bad_set_vl,
        "SVE registers lost through ptrace": lost_register,
    }
    for label, change in mutants.items():
        if not mutant(change):
            failures.append(f"snapshot: {label} went unnoticed")
    incomplete = json.loads(json.dumps(snapshot))
    incomplete["end"] = False
    with tempfile.TemporaryDirectory(prefix="snapshot-") as scratch:
        path = pathlib.Path(scratch) / "snapshot.json"
        path.write_text(json.dumps(incomplete))
        if not refused(snapshot_tool.load, path):
            failures.append("snapshot: an incomplete capture was accepted")
    if snapshot["machine"] != "an arm64 Linux host with SVE2 (Neoverse V2)" or any(
        word in json.dumps(snapshot).lower() for word in ("/home/", "/users/")
    ):
        failures.append("snapshot: it names the host or a path")
    return failures


def main() -> int:
    failures = []
    with tempfile.TemporaryDirectory(prefix="native-oracle-") as scratch:
        scratch = pathlib.Path(scratch)
        for name, run in (
            ("wire formats", wire_failures),
            ("base fills", base_fill_failures),
            ("archives", lambda: archive_failures(scratch)),
            ("generators", lambda: generator_failures(scratch)),
            ("differential", differential_failures),
            ("sm0", sm0_failures),
            ("random reads", random_read_failures),
            ("replay rules", rule_failures),
            ("snapshot", snapshot_failures),
        ):
            found = run()
            failures += [f"{name}: {line}" for line in found]
            print(f"{'FAIL' if found else 'PASS'} {name}")
    for line in failures:
        print(line, file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
