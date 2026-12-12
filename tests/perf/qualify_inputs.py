#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Read and check the inputs of the release performance judge.

The manifest (qualification.json, tracked) names the workloads, margins, floors,
screen profiles and the controlled names of devices, displays and protocols.
Every other file is local: measured numbers never enter the repository. Every
file is a JSON object; a repeated key, an unknown field or a number that is not
finite is refused.

A build record, BUILD, says what one application is made of. The runner writes
it for every run, the baseline holds the published package's and the archive
step writes the archive's. Every field is required::

    {"commit": 40 hex, "tree": 40 hex,
     "configuration": "Debug", "Release" or "AltStore",
     "artifacts": {"android-release": release ID, "kernel-android": release ID,
                   "android-aot": SHA-256, where the application carries it},
     "gpuPrefixes": {"apple-gpu-ios-device": SHA-256},
     "flags": {"automationHarness": false, "jitMeasurement": false,
               "noJit": false, "unsignedProof": false}}

A Deckarium record's artifacts are "deckarium-image" and "kernel-x86_64". The
digest of a prefix is the SHA-256 of its
share/uml-dependencies/build-receipt.tsv.

A results file::

    {"schema": 1, "tier": "screen" or "full", "product": "andarium",
     "screenProfile": NAME, in a screen only,
     "conditions": {"deviceClass": ID, "os": "27.2", "vcpus": 6,
                    "memoryMiB": 3072, "display": ID, "protocol": ID},
     "runs": [{"workload": ID, "engine": "gadgets" or "jit", "arm": "A" or "B",
               "block": 1, "run": 1, "values": {METRIC: number},
               "windows": {METRIC: [[{"seconds": S, "count": N}, ...], ...]},
               "gates": {GATE: true}, "build": BUILD}],
     "modelDecisions": [{"workload": ID, "metric": METRIC, "engine": ENGINE,
                         "blocks": 4, 8 or 20, "reason": "skew",
                         "evidence": SHA-256}]}

A full tier holds, per workload, engine and block, `runsPerArm` runs of each
arm; a screen holds runs of arm B. The value of an audio metric is
{"events": N, "activeSeconds": S}. A voided run keeps its record and states
why in "void": "cause"; its replacement may then repeat its place. A gate is
true only when it passed: the validity gates of the manifest (and of the
workload) decide whether a run counts, and a health gate that is false is an
alert. "windows" is the evidence of a metric with "floorWindows": each inner
list is one stretch of consecutive steady foreground checkpoints.
"modelDecisions" (full tier, optional) records, by the runner or the operator,
a look whose statistical model does not hold; its reason is skew, clustering or
dependent-events. "evidence" is the digest the judge's report prints for that
look. It covers the cell, the conditions and the value and build record of each
counted run in the look's blocks, so a decision never carries to other
measurements: one that names other evidence, or a look the runs do not reach,
is not applied and holds the run. Decisions may stand in a file of their own,
with no runs.

The baseline file, the published package and what it measured::

    {"schema": 1, "product": "andarium",
     "key": {"build": BUILD, "deviceClass": ..., "os": ..., "vcpus": ...,
             "memoryMiB": ..., "display": ..., "protocol": ...},
     "entries": {"BASELINE-KEY/METRIC/ENGINE": {"median": N, "p95": N}}}

The archive step's file::

    {"schema": 1, "product": "andarium", "build": BUILD}

The judge writes the receipt; load_receipt reads it back.
"""

from __future__ import annotations

import hashlib
import math
import re
import sys
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.dont_write_bytecode = True  # no cache files beside the sources
sys.path.insert(0, str(ROOT / "kernel/common/artifacts"))

import contract_checks  # noqa: E402

MANIFEST_PATH = "tests/perf/qualification.json"
ENGINES = ("gadgets", "jit")
PRODUCTS = ("andarium", "deckarium")
TIERS = ("screen", "full")
SCREEN_MARKS = ("required", "optional", "none")
STATES = ("provisional", "frozen")
FLOORS = ("alertBelow", "alertAtLeast", "alertAboveBaselineP95Times")
CONDITION_KEYS = ("deviceClass", "os", "vcpus", "memoryMiB", "display", "protocol")
PROFILE_KEYS = ("deviceClass", "display", "protocol")
LOOK_SIZES = (4, 8, 20)
MAX_BLOCKS = LOOK_SIZES[-1]
OUTCOMES = ("WORSE", "ALERT", "INCOMPLETE", "UNDECIDED", "LEVEL", "BETTER", "NO-ALERT")
MODEL_REASONS = ("skew", "clustering", "dependent-events")
CONFIGURATIONS = ("Debug", "Release", "AltStore")
FLAGS = ("automationHarness", "jitMeasurement", "noJit", "unsignedProof")
# What no released application is built with.
NEVER_RELEASED_FLAGS = ("automationHarness", "jitMeasurement", "unsignedProof")
# The artifacts a build record names: those it must, and those an application
# may carry.
ARTIFACTS = {
    "andarium": (("android-release", "kernel-android"), ("android-aot",)),
    "deckarium": (("deckarium-image", "kernel-x86_64"), ()),
}
DIGEST_ARTIFACTS = ("android-aot",)
GPU_PREFIXES = {"andarium": ("apple-gpu-ios-device",), "deckarium": ("apple-gpu-ios-device",)}
BUILD_KEYS = ("commit", "tree", "configuration", "artifacts", "gpuPrefixes", "flags")
RECEIPT_KEYS = (
    "schema",
    "product",
    "commit",
    "tree",
    "artifacts",
    "measuredBuild",
    "manifestSha256",
    "baselineSha256",
    "baselineKey",
    "resultsSha256",
    "status",
    "verdicts",
)
VERDICT_KEYS = ("workload", "metric", "engine", "outcome", "blocks", "interval", "modelInvalid")

_IDENTIFIER = re.compile(r"[a-z0-9][a-z0-9-]{0,63}")
_HEX40 = re.compile(r"[0-9a-f]{40}")
_SHA256 = re.compile(r"[0-9a-f]{64}")
_RELEASE_ID = re.compile(r"[0-9]{8}-[a-z0-9_-]{1,64}")
_VERSION = re.compile(r"[0-9]{1,3}(?:\.[0-9]{1,3}){0,2}")
_PLACEHOLDERS = ("", "?", "tbd", "todo", "unknown", "placeholder", "pending")


class InputError(ValueError):
    """An input the judge refuses to read."""


# ------------------------------------------------------------------ Values --


def _object(value, where, required, optional=()):
    if not isinstance(value, dict):
        raise InputError(f"{where}: not an object")
    missing = [key for key in required if key not in value]
    unknown = sorted(set(value) - set(required) - set(optional))
    if missing or unknown:
        problems = [f"missing {key}" for key in missing] + [f"unknown {key}" for key in unknown]
        raise InputError(f"{where}: {', '.join(problems)}")
    return value


def _list(value, where, empty=False):
    if not isinstance(value, list) or not (value or empty):
        raise InputError(f"{where}: not a {'' if empty else 'non-empty '}list")
    return value


def _text(value, where):
    if not isinstance(value, str) or not value.strip():
        raise InputError(f"{where}: not a non-empty string")
    return value


def _look_size(value, where, choices):
    if type(value) is not int or value not in choices:
        raise InputError(f"{where}: {value!r} is not a look")
    return value


def _choice(value, where, choices):
    if value not in choices:
        raise InputError(f"{where}: {value!r} is not one of {', '.join(choices)}")
    return value


def _matching(value, where, pattern, what):
    if not isinstance(value, str) or not pattern.fullmatch(value):
        raise InputError(f"{where}: {value!r} is not {what}")
    return value


def _integer(value, where, low, high):
    if type(value) is not int or not low <= value <= high:
        raise InputError(f"{where}: {value!r} is not an integer from {low} to {high}")
    return value


def _number(value, where, positive=False):
    """A finite number that is not negative, or above zero when positive."""
    if type(value) not in (int, float) or not math.isfinite(value):
        raise InputError(f"{where}: {value!r} is not a finite number")
    if value < 0 or (positive and value == 0):
        raise InputError(f"{where}: {value!r} must be {'positive' if positive else 'non-negative'}")
    return float(value)


def _load(path: Path):
    """The file's object and the SHA-256 of the bytes read."""
    try:
        data = path.read_bytes()
    except OSError as failure:
        raise InputError(f"cannot read {path}: {failure.strerror}") from failure
    value = contract_checks.parse_json_object(data, path.name, InputError)
    return value, hashlib.sha256(data).hexdigest()


def _schema(value, where):
    if type(value.get("schema")) is not int or value["schema"] != 1:
        raise InputError(f"{where}: unknown schema {value.get('schema')!r}")


# ---------------------------------------------------------------- Manifest --


@dataclass(frozen=True)
class Metric:
    """One scored metric of a workload: what the judge gives a verdict per engine."""

    workload: str
    id: str
    product: str
    direction: str
    rule: str
    margin: float
    state: str
    engines: tuple[str, ...]
    screen: str
    floor: tuple[str, float] | None
    floor_windows: tuple[int, int] | None
    pending: str | None
    baseline_key: str

    def baseline_entry(self, engine: str) -> str:
        return f"{self.baseline_key}/{self.id}/{engine}"


@dataclass(frozen=True)
class Manifest:
    metrics: tuple[Metric, ...]
    validity_gates: dict[str, tuple[str, ...]]
    health_gates: tuple[str, ...]
    runs_per_arm: int
    profiles: dict[str, tuple[str, ...]]
    screen_profiles: dict[str, dict[str, int]]
    digest: str


def _payloads(value, where):
    for index, payload in enumerate(_list(value, where)):
        at = f"{where}[{index}]"
        if isinstance(payload, dict) and "artifact" in payload:
            _object(payload, at, ("name", "artifact"))
            _text(payload["name"], f"{at}.name")
            _matching(payload["artifact"], f"{at}.artifact", _IDENTIFIER, "an artifact name")
            continue
        _object(payload, at, ("name", "version", "sha256"))
        _text(payload["name"], f"{at}.name")
        if str(payload["version"]).strip().lower() in _PLACEHOLDERS:
            raise InputError(f"{at}.version: a placeholder is not a version; mark the row pending")
        digest = _matching(payload["sha256"], f"{at}.sha256", _SHA256, "a SHA-256")
        if len(set(digest)) == 1:
            raise InputError(f"{at}.sha256: a placeholder is not a digest; mark the row pending")


def _floor(value, where):
    _object(value, where, (), FLOORS)
    if len(value) != 1:
        raise InputError(f"{where}: exactly one of {', '.join(FLOORS)}")
    ((kind, limit),) = value.items()
    return kind, _number(limit, f"{where}.{kind}", positive=True)


def _floor_windows(value, where, floor):
    if not isinstance(value, list) or len(value) != 2:
        raise InputError(f"{where}: not the smallest and largest number of checkpoints")
    low = _integer(value[0], where, 1, 100)
    high = _integer(value[1], where, low, 100)
    if floor is None or floor[0] != "alertBelow":
        raise InputError(f"{where}: windows need an alertBelow floor")
    return low, high


def _budget(value, where):
    _object(value, where, (), ("seconds", "shared"))
    if len(value) != 1:
        raise InputError(f"{where}: exactly one of seconds, shared")
    if "seconds" in value:
        _number(value["seconds"], f"{where}.seconds", positive=True)
    else:
        _text(value["shared"], f"{where}.shared")


def _metric(value, where, workload):
    _object(
        value,
        where,
        ("id", "name", "direction", "margin", "state", "engines", "screen"),
        ("rule", "floor", "floorWindows", "pending", "payloads"),
    )
    _text(value["name"], f"{where}.name")
    rule = _choice(value.get("rule", "ratio"), f"{where}.rule", ("ratio", "audio"))
    direction = _choice(value["direction"], f"{where}.direction", ("higher", "lower"))
    if rule == "audio" and direction != "lower":
        raise InputError(f"{where}: the audio rule is for events, lower is better")
    engines = _list(value["engines"], f"{where}.engines")
    for engine in engines:
        _choice(engine, f"{where}.engines", ENGINES)
    if len(set(engines)) != len(engines):
        raise InputError(f"{where}.engines: repeated")
    if "payloads" in value:
        _payloads(value["payloads"], f"{where}.payloads")
    pending = value.get("pending", workload.get("pending"))
    if "pending" in value:
        _text(value["pending"], f"{where}.pending")
    if pending is None and "payloads" not in value and "payloads" not in workload:
        raise InputError(f"{where}: no payload; pin one or mark it pending")
    floor = _floor(value["floor"], f"{where}.floor") if "floor" in value else None
    windows = None
    if "floorWindows" in value:
        windows = _floor_windows(value["floorWindows"], f"{where}.floorWindows", floor)
    return Metric(
        workload=workload["id"],
        id=_matching(value["id"], f"{where}.id", _IDENTIFIER, "an identifier"),
        product=workload["product"],
        direction=direction,
        rule=rule,
        margin=_number(value["margin"], f"{where}.margin", positive=True),
        state=_choice(value["state"], f"{where}.state", STATES),
        engines=tuple(engines),
        screen=_choice(value["screen"], f"{where}.screen", SCREEN_MARKS),
        floor=floor,
        floor_windows=windows,
        pending=pending,
        baseline_key=workload["baselineKey"],
    )


def _profiles(value, where):
    _object(value, where, PROFILE_KEYS)
    profiles = {}
    for kind in PROFILE_KEYS:
        names = tuple(
            _matching(name, f"{where}.{kind}", _IDENTIFIER, "a profile name")
            for name in _list(value[kind], f"{where}.{kind}")
        )
        profiles[kind] = names
    return profiles


def _screen_profiles(value, where, metrics, runs_per_arm):
    """Name to {workload: the values of each engine a screen must hold}."""
    if not isinstance(value, dict) or not value:
        raise InputError(f"{where}: not a non-empty object")
    screened = {m.workload for m in metrics if m.screen != "none"}
    profiles = {}
    for name, rows in value.items():
        at = f"{where}.{_matching(name, where, _IDENTIFIER, 'a profile name')}"
        if not isinstance(rows, dict):
            raise InputError(f"{at}: not an object")
        for workload, count in rows.items():
            if workload not in screened:
                raise InputError(f"{at}: {workload!r} is not a screened workload")
            _integer(count, f"{at}.{workload}", 1, runs_per_arm)
        profiles[name] = dict(rows)
    return profiles


def load_manifest(path: Path) -> Manifest:
    value, digest = _load(path)
    where = path.name
    _object(
        value,
        where,
        ("schema", "runsPerArm", "gates", "profiles", "screenProfiles", "workloads"),
    )
    _schema(value, where)
    gates = _object(value["gates"], f"{where}.gates", ("validity", "health"))
    names = {}
    for kind in ("validity", "health"):
        names[kind] = tuple(
            _matching(gate, f"{where}.gates.{kind}", _IDENTIFIER, "a gate name")
            for gate in _list(gates[kind], f"{where}.gates.{kind}")
        )
    metrics, validity, seen_rows, seen_keys = [], {}, set(), set()
    for index, workload in enumerate(_list(value["workloads"], f"{where}.workloads")):
        at = f"{where}.workloads[{index}]"
        _object(
            workload,
            at,
            ("id", "row", "product", "driver", "baselineKey", "budget", "metrics"),
            ("payloads", "pending", "gates"),
        )
        identifier = _matching(workload["id"], f"{at}.id", _IDENTIFIER, "an identifier")
        _choice(workload["product"], f"{at}.product", PRODUCTS)
        _matching(workload["driver"], f"{at}.driver", _IDENTIFIER, "a driver name")
        key = _matching(workload["baselineKey"], f"{at}.baselineKey", _IDENTIFIER, "a key")
        row = _integer(workload["row"], f"{at}.row", 1, 999)
        _budget(workload["budget"], f"{at}.budget")
        if "pending" in workload:
            _text(workload["pending"], f"{at}.pending")
        if "payloads" in workload:
            _payloads(workload["payloads"], f"{at}.payloads")
        extra = tuple(
            _matching(gate, f"{at}.gates", _IDENTIFIER, "a gate name")
            for gate in _list(workload.get("gates", []), f"{at}.gates", empty=True)
        )
        if identifier in validity or row in seen_rows or key in seen_keys:
            raise InputError(f"{at}: the id, row or baseline key repeats an earlier workload")
        seen_rows.add(row)
        seen_keys.add(key)
        validity[identifier] = names["validity"] + extra
        ids = set()
        for number, metric in enumerate(_list(workload["metrics"], f"{at}.metrics")):
            parsed = _metric(metric, f"{at}.metrics[{number}]", workload)
            if parsed.id in ids:
                raise InputError(f"{at}.metrics: {parsed.id} repeats")
            ids.add(parsed.id)
            metrics.append(parsed)
    runs_per_arm = _integer(value["runsPerArm"], f"{where}.runsPerArm", 1, 9)
    return Manifest(
        metrics=tuple(metrics),
        validity_gates=validity,
        health_gates=names["health"],
        runs_per_arm=runs_per_arm,
        profiles=_profiles(value["profiles"], f"{where}.profiles"),
        screen_profiles=_screen_profiles(
            value["screenProfiles"], f"{where}.screenProfiles", metrics, runs_per_arm
        ),
        digest=digest,
    )


# ------------------------------------------------------------ Build records --


@dataclass(frozen=True)
class Build:
    commit: str
    tree: str
    configuration: str
    artifacts: tuple[tuple[str, str], ...]
    gpu_prefixes: tuple[tuple[str, str], ...]
    flags: tuple[tuple[str, bool], ...]

    def record(self) -> dict:
        return {
            "commit": self.commit,
            "tree": self.tree,
            "configuration": self.configuration,
            "artifacts": dict(self.artifacts),
            "gpuPrefixes": dict(self.gpu_prefixes),
            "flags": dict(self.flags),
        }

    def differences(self, other: Build) -> list:
        """The record's fields in which the two builds differ."""
        mine, theirs = self.record(), other.record()
        return [name for name in BUILD_KEYS if mine[name] != theirs[name]]

    def unreleasable(self) -> list:
        """The flags set that no released application is built with."""
        flags = dict(self.flags)
        return [name for name in NEVER_RELEASED_FLAGS if flags[name]]


def parse_artifacts(value, where, product):
    required, optional = ARTIFACTS[product]
    _object(value, where, required, optional)
    for name, identifier in value.items():
        if name in DIGEST_ARTIFACTS:
            _matching(identifier, f"{where}.{name}", _SHA256, "a SHA-256")
        else:
            _matching(identifier, f"{where}.{name}", _RELEASE_ID, "a release ID")
    return tuple(sorted(value.items()))


def parse_build(value, where, product) -> Build:
    _object(value, where, BUILD_KEYS)
    prefixes = _object(value["gpuPrefixes"], f"{where}.gpuPrefixes", GPU_PREFIXES[product])
    for name, digest in prefixes.items():
        _matching(digest, f"{where}.gpuPrefixes.{name}", _SHA256, "a SHA-256")
    flags = _object(value["flags"], f"{where}.flags", FLAGS)
    for name, state in flags.items():
        if type(state) is not bool:
            raise InputError(f"{where}.flags.{name}: not true or false")
    return Build(
        commit=_matching(value["commit"], f"{where}.commit", _HEX40, "a commit"),
        tree=_matching(value["tree"], f"{where}.tree", _HEX40, "a tree"),
        configuration=_choice(value["configuration"], f"{where}.configuration", CONFIGURATIONS),
        artifacts=parse_artifacts(value["artifacts"], f"{where}.artifacts", product),
        gpu_prefixes=tuple(sorted(prefixes.items())),
        flags=tuple(sorted(flags.items())),
    )


def load_archive_build(path: Path) -> tuple[str, Build]:
    value, _ = _load(path)
    where = path.name
    _object(value, where, ("schema", "product", "build"))
    _schema(value, where)
    product = _choice(value["product"], f"{where}.product", PRODUCTS)
    return product, parse_build(value["build"], f"{where}.build", product)


# ---------------------------------------------------------------- Baseline --


@dataclass(frozen=True)
class Baseline:
    product: str
    key: dict
    build: Build
    entries: dict
    digest: str

    @property
    def conditions(self) -> dict:
        return {name: self.key[name] for name in CONDITION_KEYS}


def _conditions(value, where, manifest):
    for name in PROFILE_KEYS:
        _choice(value[name], f"{where}.{name}", manifest.profiles[name])
    _matching(value["os"], f"{where}.os", _VERSION, "a version number")
    _integer(value["vcpus"], f"{where}.vcpus", 1, 256)
    _integer(value["memoryMiB"], f"{where}.memoryMiB", 1, 1 << 30)
    return value


def _baseline_key(value, where, manifest, product) -> Build:
    """The published package's build, checked with its conditions."""
    _object(value, where, ("build", *CONDITION_KEYS))
    _conditions(value, where, manifest)
    build = parse_build(value["build"], f"{where}.build", product)
    if build.configuration == "Debug" or build.unreleasable():
        raise InputError(f"{where}.build: not a released package's record")
    return build


def load_baseline(path: Path, manifest: Manifest) -> Baseline:
    value, digest = _load(path)
    where = path.name
    _object(value, where, ("schema", "product", "key", "entries"))
    _schema(value, where)
    product = _choice(value["product"], f"{where}.product", PRODUCTS)
    build = _baseline_key(value["key"], f"{where}.key", manifest, product)
    if not isinstance(value["entries"], dict):
        raise InputError(f"{where}.entries: not an object")
    for name, entry in value["entries"].items():
        at = f"{where}.entries[{name}]"
        _object(entry, at, ("median",), ("p95",))
        for field in entry:
            _number(entry[field], f"{at}.{field}")
    return Baseline(
        product=product,
        key=dict(value["key"]),
        build=build,
        entries=value["entries"],
        digest=digest,
    )


# ----------------------------------------------------------------- Results --


@dataclass(frozen=True)
class Run:
    workload: str
    engine: str
    arm: str
    block: int
    run: int
    values: dict
    windows: dict
    gates: dict
    build: Build
    void: str | None

    def place(self) -> str:
        return f"arm {self.arm} block {self.block} run {self.run}"


@dataclass(frozen=True)
class Results:
    tier: str
    product: str
    screen_profile: str | None
    conditions: dict
    runs: tuple[Run, ...]
    model_decisions: dict
    digests: tuple[str, ...]


def _value(value, where, rule):
    if rule == "audio":
        _object(value, where, ("events", "activeSeconds"))
        return {
            "events": _integer(value["events"], f"{where}.events", 0, 1 << 30),
            "activeSeconds": _number(value["activeSeconds"], f"{where}.activeSeconds"),
        }
    return _number(value, where)


def _stretches(value, where):
    """A metric's window evidence: per stretch, (seconds, count) checkpoints."""
    stretches = []
    for index, stretch in enumerate(_list(value, where, empty=True)):
        checkpoints = []
        for number, checkpoint in enumerate(_list(stretch, f"{where}[{index}]")):
            at = f"{where}[{index}][{number}]"
            _object(checkpoint, at, ("seconds", "count"))
            checkpoints.append(
                (
                    _number(checkpoint["seconds"], f"{at}.seconds", positive=True),
                    _integer(checkpoint["count"], f"{at}.count", 0, 1 << 30),
                )
            )
        stretches.append(tuple(checkpoints))
    return tuple(stretches)


def _run(value, where, manifest, product):
    _object(
        value,
        where,
        ("workload", "engine", "arm", "block", "run", "values", "gates", "build"),
        ("windows", "void"),
    )
    workload = value["workload"]
    rules = {m.id: m for m in manifest.metrics if m.workload == workload and m.product == product}
    if not rules:
        raise InputError(f"{where}: {workload!r} is not a workload of {product}")
    engine = _choice(value["engine"], f"{where}.engine", ENGINES)
    windowed = value.get("windows", {})
    if not all(isinstance(field, dict) for field in (value["values"], value["gates"], windowed)):
        raise InputError(f"{where}: values, windows and gates are objects")
    values = {}
    for name, number in value["values"].items():
        metric = rules.get(name)
        if metric is None or engine not in metric.engines:
            raise InputError(f"{where}: {workload} has no metric {name!r} on {engine}")
        values[name] = _value(number, f"{where}.values.{name}", metric.rule)
    windows = {}
    for name, evidence in windowed.items():
        metric = rules.get(name)
        if metric is None or engine not in metric.engines or metric.floor_windows is None:
            raise InputError(f"{where}: {workload} takes no windows for {name!r} on {engine}")
        windows[name] = _stretches(evidence, f"{where}.windows.{name}")
    for name, passed in value["gates"].items():
        if type(passed) is not bool:
            raise InputError(f"{where}.gates.{name}: not true or false")
    return Run(
        workload=workload,
        engine=engine,
        arm=_choice(value["arm"], f"{where}.arm", ("A", "B")),
        block=_integer(value["block"], f"{where}.block", 1, MAX_BLOCKS),
        run=_integer(value["run"], f"{where}.run", 1, manifest.runs_per_arm),
        values=values,
        windows=windows,
        gates=dict(value["gates"]),
        build=parse_build(value["build"], f"{where}.build", product),
        void=_text(value["void"], f"{where}.void") if "void" in value else None,
    )


def _decision(value, where, manifest, product):
    _object(value, where, ("workload", "metric", "engine", "blocks", "reason", "evidence"))
    cell = (value["workload"], value["metric"], value["engine"])
    cells = {
        (m.workload, m.id, engine)
        for m in manifest.metrics
        if m.product == product
        for engine in m.engines
    }
    if not all(isinstance(part, str) for part in cell) or cell not in cells:
        raise InputError(f"{where}: not a metric and engine of {product}")
    blocks = _look_size(value["blocks"], f"{where}.blocks", LOOK_SIZES)
    reason = _choice(value["reason"], f"{where}.reason", MODEL_REASONS)
    evidence = _matching(value["evidence"], f"{where}.evidence", _SHA256, "a SHA-256")
    return (*cell, blocks), (reason, evidence)


def load_results(paths: list[Path], manifest: Manifest) -> Results:
    header, runs, decisions, digests, places = None, [], {}, [], set()
    for path in paths:
        value, digest = _load(path)
        where = path.name
        _object(
            value,
            where,
            ("schema", "tier", "product", "conditions", "runs"),
            ("screenProfile", "modelDecisions"),
        )
        _schema(value, where)
        tier = _choice(value["tier"], f"{where}.tier", TIERS)
        product = _choice(value["product"], f"{where}.product", PRODUCTS)
        conditions = _object(value["conditions"], f"{where}.conditions", CONDITION_KEYS)
        _conditions(conditions, f"{where}.conditions", manifest)
        profile = None
        if tier == "screen":
            if "screenProfile" not in value:
                raise InputError(f"{where}: a screen names its screenProfile")
            profile = _choice(
                value["screenProfile"], f"{where}.screenProfile", tuple(manifest.screen_profiles)
            )
            if "modelDecisions" in value:
                raise InputError(f"{where}: a screen has no looks to decide on")
        elif "screenProfile" in value:
            raise InputError(f"{where}: only a screen has a screenProfile")
        if header is None:
            header = (tier, product, profile, conditions)
        elif header != (tier, product, profile, conditions):
            raise InputError(f"{where}: tier, product or conditions differ from the first file")
        digests.append(digest)
        for index, record in enumerate(_list(value["runs"], f"{where}.runs", empty=True)):
            at = f"{where}.runs[{index}]"
            run = _run(record, at, manifest, product)
            if tier == "screen" and run.arm != "B":
                raise InputError(f"{at}: a screen measures the candidate, arm B, alone")
            if run.void is None:
                place = (run.workload, run.engine, run.place())
                if place in places:
                    raise InputError(f"{at}: {run.place()} is recorded twice; void the earlier run")
                places.add(place)
            runs.append(run)
        for index, record in enumerate(
            _list(value.get("modelDecisions", []), f"{where}.modelDecisions", empty=True)
        ):
            at = f"{where}.modelDecisions[{index}]"
            key, decision = _decision(record, at, manifest, product)
            if key in decisions:
                raise InputError(f"{at}: the look is decided twice")
            decisions[key] = decision
    if header is None:
        raise InputError("no results file")
    return Results(*header, tuple(runs), decisions, tuple(digests))


# ----------------------------------------------------------------- Receipt --


def _verdict(value, where):
    _object(value, where, VERDICT_KEYS)
    for name in ("workload", "metric"):
        _matching(value[name], f"{where}.{name}", _IDENTIFIER, "an identifier")
    _choice(value["engine"], f"{where}.engine", ENGINES)
    _choice(value["outcome"], f"{where}.outcome", OUTCOMES)
    _look_size(value["blocks"], f"{where}.blocks", (0, *LOOK_SIZES))
    interval = value["interval"]
    if interval is not None:
        if not isinstance(interval, list) or len(interval) != 2:
            raise InputError(f"{where}.interval: not two bounds")
        low, high = (_number(bound, f"{where}.interval", positive=True) for bound in interval)
        if low > high:
            raise InputError(f"{where}.interval: the bounds are reversed")
    if value["modelInvalid"] is not None:
        _choice(value["modelInvalid"], f"{where}.modelInvalid", MODEL_REASONS)
    return value


def load_receipt(path: Path, manifest: Manifest) -> tuple[dict, Build]:
    """The receipt and its measured build, every field checked for form; what it
    says is for verify-receipt to judge."""
    value, _ = _load(path)
    where = path.name
    _object(value, where, RECEIPT_KEYS)
    _schema(value, where)
    product = _choice(value["product"], f"{where}.product", PRODUCTS)
    for name in ("commit", "tree"):
        _matching(value[name], f"{where}.{name}", _HEX40, "a commit or tree")
    for name in ("manifestSha256", "baselineSha256"):
        _matching(value[name], f"{where}.{name}", _SHA256, "a SHA-256")
    for digest in _list(value["resultsSha256"], f"{where}.resultsSha256"):
        _matching(digest, f"{where}.resultsSha256", _SHA256, "a SHA-256")
    _choice(value["status"], f"{where}.status", ("clear", "held"))
    parse_artifacts(value["artifacts"], f"{where}.artifacts", product)
    build = parse_build(value["measuredBuild"], f"{where}.measuredBuild", product)
    _baseline_key(value["baselineKey"], f"{where}.baselineKey", manifest, product)
    for row in _list(value["verdicts"], f"{where}.verdicts", empty=True):
        _verdict(row, f"{where}.verdicts")
    return value, build
