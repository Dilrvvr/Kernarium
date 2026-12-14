#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Read and check the inputs of the release performance judge.

The manifest (qualification.json, tracked) names the workloads, margins, floors,
screen profiles and the controlled names of devices, displays and protocols. A
metric of rule "memory" names a "point" and a "term" of the memory captures
below, and the manifest's "memory" block holds what all such rows share: the
MiB a WORSE one needs, the age a session record may have, and each point's
window.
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
{"events": N, "activeSeconds": S}; that of a memory metric never stands in
"values" and comes from the run's "memory". A voided run keeps its record and states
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

A run's "memory" is what the application and its guest held at fixed points.
An Android guest (andarium) and a Linux guest (deckarium) share one form, and
only the Android one has "dumpsys"::

    {"build": BUILD,
     "captures": [{"point": "boot", "steady", "closed" or "end",
                   "anchorAt": S, "takenAt": S,
                   "intervalEndAt": S, in a steady capture only,
                   "host": {"unit": "B", "at": S, "footprint": N, "peak": N},
                   "meminfo": {"unit": "kB", "MemTotal": N, "MemAvailable": N},
                   "dumpsys": {"unit": "K", "zramPhysical": N, "lostRam": N}}]}

"build" is that of the application the captures were read from, and must be the
run's. Every time is in seconds since the epoch on the device's clock.
"anchorAt" is when the point's event happened: boot completed (boot), the
workload's scored interval began (steady), the workload closed (closed), or the
last workload of the session closed (end); "takenAt" is when the capture was
read. "intervalEndAt" is when that scored interval ended. "host" is the memory
line of the application's session record, "at" being that line's time;
"meminfo" is the guest's /proc/meminfo; "dumpsys" holds the physical ZRAM and
the Lost RAM of dumpsys meminfo, which are recorded and not judged. A unit is B,
kB or K (KiB, as meminfo and dumpsys write it), KiB or MiB. A capture is taken
in its point's window after its event. The line it reads must itself be stamped
inside that window and within "maxRecordAgeSeconds" of the read, so the runner
waits for such a line. A steady capture and its line both precede the
interval's end, and the workload's close, where the run records it, is not
earlier than that end. A run that passes every gate holds each point its memory
rows use, and only such a run gives memory values; a screen asks for no point
that only rows it leaves out ("none") use. No two such runs of one workload,
engine and arm hold the same capture. The terms, in MiB, are the host's
"footprint" and "peak", "guest-used" (MemTotal less MemAvailable) and
"guest-available" (MemAvailable). "peak" is a row of the point "end" and is the
session's: the largest "peak" of any capture of a counted run at the same engine,
arm, block and run, which is one boot of the guest.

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
RULES = ("ratio", "audio", "memory")
MEMORY_POINTS = ("boot", "steady", "closed", "end")
# The terms a memory row may score; only the last is higher-is-better.
MEMORY_TERMS = ("footprint", "peak", "guest-used", "guest-available")
# The bytes of one of each unit; meminfo's "kB" and dumpsys's "K" are KiB.
MEMORY_UNITS = {"B": 1, "kB": 1024, "K": 1024, "KiB": 1024, "MiB": 1 << 20}
# The guest of each product, which decides what a capture holds.
GUESTS = {"andarium": "android", "deckarium": "linux"}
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
VERDICT_KEYS = (
    "workload",
    "metric",
    "engine",
    "outcome",
    "blocks",
    "interval",
    "excessMiB",
    "modelInvalid",
)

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


def _signed(value, where):
    """A finite number of either sign."""
    if type(value) not in (int, float) or not math.isfinite(value):
        raise InputError(f"{where}: {value!r} is not a finite number")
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
    point: str | None = None
    term: str | None = None

    def baseline_entry(self, engine: str) -> str:
        return f"{self.baseline_key}/{self.id}/{engine}"


@dataclass(frozen=True)
class Memory:
    """What every memory row shares."""

    worse_at_least_mib: float
    max_record_age: float
    windows: dict[str, tuple[float, float]]


@dataclass(frozen=True)
class Manifest:
    metrics: tuple[Metric, ...]
    validity_gates: dict[str, tuple[str, ...]]
    health_gates: tuple[str, ...]
    runs_per_arm: int
    profiles: dict[str, tuple[str, ...]]
    screen_profiles: dict[str, dict[str, int]]
    digest: str
    memory: Memory | None = None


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
        ("rule", "point", "term", "floor", "floorWindows", "pending", "payloads"),
    )
    _text(value["name"], f"{where}.name")
    rule = _choice(value.get("rule", "ratio"), f"{where}.rule", RULES)
    direction = _choice(value["direction"], f"{where}.direction", ("higher", "lower"))
    if rule == "audio" and direction != "lower":
        raise InputError(f"{where}: the audio rule is for events, lower is better")
    point, term = _memory_place(value, where, rule, direction)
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
        point=point,
        term=term,
    )


def _memory_place(value, where, rule, direction):
    """The point and term of a memory metric; None, None for another."""
    if rule != "memory":
        if "point" in value or "term" in value:
            raise InputError(f"{where}: only a memory row has a point and a term")
        return None, None
    if "point" not in value or "term" not in value:
        raise InputError(f"{where}: a memory row names its point and its term")
    point = _choice(value["point"], f"{where}.point", MEMORY_POINTS)
    term = _choice(value["term"], f"{where}.term", MEMORY_TERMS)
    if term == "peak" and point != "end":
        raise InputError(f"{where}: the peak is the session's, a row of the point end")
    better = "higher" if term == "guest-available" else "lower"
    if direction != better:
        raise InputError(f"{where}: of {term}, {better} is better")
    return point, term


def _memory_block(value, where):
    _object(value, where, ("worseAtLeastMiB", "maxRecordAgeSeconds", "points"))
    points = _object(value["points"], f"{where}.points", MEMORY_POINTS)
    windows = {}
    for name, window in points.items():
        at = f"{where}.points.{name}"
        if not isinstance(window, list) or len(window) != 2:
            raise InputError(f"{at}: not the earliest and the latest second")
        low, high = (_number(second, at) for second in window)
        if low > high:
            raise InputError(f"{at}: the window is reversed")
        windows[name] = (low, high)
    return Memory(
        worse_at_least_mib=_number(value["worseAtLeastMiB"], f"{where}.worseAtLeastMiB"),
        max_record_age=_number(
            value["maxRecordAgeSeconds"], f"{where}.maxRecordAgeSeconds", positive=True
        ),
        windows=windows,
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
        ("memory",),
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
    memory = _memory_block(value["memory"], f"{where}.memory") if "memory" in value else None
    if memory is None and any(metric.rule == "memory" for metric in metrics):
        raise InputError(f"{where}: memory rows need the manifest's memory block")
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
        memory=memory,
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


# ---------------------------------------------------------------- Captures --


@dataclass(frozen=True)
class Capture:
    """One point of a run's memory record; "mib" holds each term, and for an
    Android guest the recorded-only "zramPhysical" and "lostRam"."""

    point: str
    anchor_at: float
    taken_at: float
    record_at: float
    interval_end_at: float | None  # of the scored interval; a steady capture's
    mib: dict


def _figures(value, where, names, others=(), signed=()):
    """The named sizes of one source, in MiB by the unit it declares."""
    _object(value, where, ("unit", *others, *names))
    unit = value["unit"]
    if not isinstance(unit, str) or unit not in MEMORY_UNITS:
        raise InputError(f"{where}.unit: {unit!r} is not a known unit")
    scale = MEMORY_UNITS[unit] / MEMORY_UNITS["MiB"]
    return {
        name: (_signed if name in signed else _number)(value[name], f"{where}.{name}") * scale
        for name in names
    }


def _capture(value, where, product):
    android = GUESTS[product] == "android"
    sources = ("host", "meminfo", "dumpsys") if android else ("host", "meminfo")
    steady = isinstance(value, dict) and value.get("point") == "steady"
    times = ("anchorAt", "takenAt", *(("intervalEndAt",) if steady else ()))
    _object(value, where, ("point", *times, *sources))
    point = _choice(value["point"], f"{where}.point", MEMORY_POINTS)
    host = _figures(value["host"], f"{where}.host", ("footprint", "peak"), others=("at",))
    meminfo = _figures(value["meminfo"], f"{where}.meminfo", ("MemTotal", "MemAvailable"))
    if not (host["footprint"] and host["peak"] and meminfo["MemTotal"]):
        raise InputError(f"{where}: a footprint, peak or MemTotal of zero")
    if meminfo["MemAvailable"] > meminfo["MemTotal"]:
        raise InputError(f"{where}.meminfo: more memory is available than there is")
    mib = {
        "footprint": host["footprint"],
        "peak": host["peak"],
        "guest-used": meminfo["MemTotal"] - meminfo["MemAvailable"],
        "guest-available": meminfo["MemAvailable"],
    }
    if android:
        mib.update(
            _figures(
                value["dumpsys"],
                f"{where}.dumpsys",
                ("zramPhysical", "lostRam"),
                signed=("lostRam",),
            )
        )
    return Capture(
        point=point,
        anchor_at=_number(value["anchorAt"], f"{where}.anchorAt", positive=True),
        taken_at=_number(value["takenAt"], f"{where}.takenAt", positive=True),
        record_at=_number(value["host"]["at"], f"{where}.host.at", positive=True),
        interval_end_at=(
            _number(value["intervalEndAt"], f"{where}.intervalEndAt", positive=True)
            if steady
            else None
        ),
        mib=mib,
    )


def _memory_record(value, where, product) -> tuple[Build, dict]:
    """The build a run's captures were read from, and the captures by point."""
    _object(value, where, ("build", "captures"))
    captures = {}
    for index, record in enumerate(_list(value["captures"], f"{where}.captures")):
        capture = _capture(record, f"{where}.captures[{index}]", product)
        if capture.point in captures:
            raise InputError(f"{where}.captures: {capture.point} repeats")
        captures[capture.point] = capture
    return parse_build(value["build"], f"{where}.build", product), captures


def _check_captures(captures, where, memory: Memory):
    """Each capture in its window, with a record of its moment."""
    for point, capture in captures.items():
        low, high = memory.windows[point]
        after = capture.taken_at - capture.anchor_at
        if not low <= after <= high:
            raise InputError(
                f"{where}: the {point} capture was taken {after:g} s after its event,"
                f" outside its window of {low:g} to {high:g} s"
            )
        age = abs(capture.taken_at - capture.record_at)
        if age > memory.max_record_age:
            raise InputError(
                f"{where}: stale record: the {point} capture's session record is {age:g} s from it"
            )
        written = capture.record_at - capture.anchor_at
        if not low <= written <= high:
            raise InputError(
                f"{where}: the {point} capture's session record was written {written:g} s after"
                f" its event, outside its window of {low:g} to {high:g} s"
            )
    steady, closed = captures.get("steady"), captures.get("closed")
    if steady and max(steady.taken_at, steady.record_at) >= steady.interval_end_at:
        raise InputError(
            f"{where}: the steady capture was not read before its scored interval ended"
        )
    if steady and closed and closed.anchor_at < steady.interval_end_at:
        raise InputError(f"{where}: the workload closed before its scored interval ended")


def _memory_values(value, where, manifest, product, rows, build, counts, tier):
    """A run's memory metrics, and its captures. Only a run that counts yields
    values; the form of every record is checked."""
    found, captures = None, {}
    if "memory" in value:
        if not rows:
            raise InputError(f"{where}: this workload and engine take no memory captures")
        found, captures = _memory_record(value["memory"], f"{where}.memory", product)
    if not counts:
        return {}, captures
    needed = [metric for metric in rows if tier == "full" or metric.screen != "none"]
    if found is None:
        if needed:
            raise InputError(f"{where}: missing memory captures")
        return {}, captures
    if found != build:
        differs = ", ".join(found.differences(build))
        raise InputError(
            f"{where}.memory: the captures are of another build than the run: it differs in"
            f" {differs}"
        )
    _check_captures(captures, f"{where}.memory", manifest.memory)
    values = {}
    for metric in rows:
        capture = captures.get(metric.point)
        if capture is not None:
            values[metric.id] = capture.mib[metric.term]
        elif metric in needed:
            raise InputError(f"{where}.memory: missing point {metric.point!r}")
    return values, captures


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
    captures: dict
    counted: bool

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


def _run(value, where, manifest, product, tier):
    _object(
        value,
        where,
        ("workload", "engine", "arm", "block", "run", "values", "gates", "build"),
        ("windows", "void", "memory"),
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
        if metric.rule == "memory":
            raise InputError(f"{where}.values.{name}: a memory value comes from the captures")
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
    build = parse_build(value["build"], f"{where}.build", product)
    rows = [m for m in rules.values() if m.rule == "memory" and engine in m.engines]
    gates = (*manifest.validity_gates[workload], *manifest.health_gates)
    counts = "void" not in value and all(value["gates"].get(gate) is True for gate in gates)
    measured, captures = _memory_values(value, where, manifest, product, rows, build, counts, tier)
    values.update(measured)
    return Run(
        workload=workload,
        engine=engine,
        arm=_choice(value["arm"], f"{where}.arm", ("A", "B")),
        block=_integer(value["block"], f"{where}.block", 1, MAX_BLOCKS),
        run=_integer(value["run"], f"{where}.run", 1, manifest.runs_per_arm),
        values=values,
        windows=windows,
        gates=dict(value["gates"]),
        build=build,
        void=_text(value["void"], f"{where}.void") if "void" in value else None,
        captures=captures,
        counted=counts,
    )


def _score_session_peaks(runs, manifest, product):
    """Sets each peak value to the largest peak any capture of its session saw.
    The application's peak never falls, so the run's own capture could only
    under-read a later one."""
    scored = (m for m in manifest.metrics if m.product == product and m.term == "peak")
    rows = {(m.workload, m.id) for m in scored}
    peaks = {}
    for run in runs:
        if run.counted:
            session = (run.engine, run.arm, run.block, run.run)
            seen = [capture.mib["peak"] for capture in run.captures.values()]
            peaks[session] = max([peaks.get(session, 0.0), *seen])
    for run in runs:
        for name in run.values:
            if (run.workload, name) in rows:
                run.values[name] = peaks[(run.engine, run.arm, run.block, run.run)]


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
    moments = set()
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
            run = _run(record, at, manifest, product, tier)
            if tier == "screen" and run.arm != "B":
                raise InputError(f"{at}: a screen measures the candidate, arm B, alone")
            if run.void is None:
                place = (run.workload, run.engine, run.place())
                if place in places:
                    raise InputError(f"{at}: {run.place()} is recorded twice; void the earlier run")
                places.add(place)
            if run.counted:
                for point, capture in run.captures.items():
                    moment = (run.workload, run.engine, run.arm, point)
                    moment += (capture.taken_at, capture.record_at)
                    if moment in moments:
                        raise InputError(f"{at}: the {point} capture is another run's")
                    moments.add(moment)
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
    _score_session_peaks(runs, manifest, header[1])
    return Results(*header, tuple(runs), decisions, tuple(digests))


# ----------------------------------------------------------------- Receipt --


def _verdict(value, where):
    _object(value, where, VERDICT_KEYS)
    for name in ("workload", "metric"):
        _matching(value[name], f"{where}.{name}", _IDENTIFIER, "an identifier")
    _choice(value["engine"], f"{where}.engine", ENGINES)
    _choice(value["outcome"], f"{where}.outcome", OUTCOMES)
    _look_size(value["blocks"], f"{where}.blocks", (0, *LOOK_SIZES))
    if value["excessMiB"] is not None:
        _signed(value["excessMiB"], f"{where}.excessMiB")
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
