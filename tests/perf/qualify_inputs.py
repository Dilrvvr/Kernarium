#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Read and check the inputs of the release performance judge.

The manifest (qualification.json, tracked) names the workloads, margins and
floors. The baseline and the results are local files: measured numbers never
enter the repository. Every file is a JSON object; a repeated key, an unknown
field or a number that is not finite is refused.

A results file::

    {"schema": 1, "tier": "screen" or "full", "product": "andarium",
     "conditions": {"deviceClass": "...", "os": "...", "vcpus": 6,
                    "memoryMiB": 3072, "display": "...", "protocol": "..."},
     "runs": [{"workload": ID, "engine": "gadgets" or "jit", "arm": "A" or "B",
               "block": 1, "run": 1, "values": {METRIC: number},
               "gates": {GATE: true},
               "build": {"commit": ..., "tree": ..., "configuration": "Release",
                         "artifacts": {NAME: identifier}}}]}

A full tier holds, per workload, engine and block, `runsPerArm` runs of each
arm; a screen holds runs of arm B. The value of an audio metric is
{"events": N, "activeSeconds": S}. A voided run keeps its record and states
why in "void": "cause"; its replacement may then repeat its place. A gate is
true only when it passed: the validity gates of the manifest (and of the
workload) decide whether a run counts, and a health gate that is false is an
alert.

The baseline file::

    {"schema": 1,
     "key": {"build": COMMIT, "deviceClass": ..., "os": ..., "vcpus": ...,
             "memoryMiB": ..., "display": ..., "protocol": ...},
     "entries": {"BASELINE-KEY/METRIC/ENGINE": {"median": N, "p95": N}}}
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
MAX_BLOCKS = 20

_IDENTIFIER = re.compile(r"[a-z0-9][a-z0-9-]{0,63}")
_HEX40 = re.compile(r"[0-9a-f]{40}")
_SHA256 = re.compile(r"[0-9a-f]{64}")
# Strings the receipt copies: short plain text, and none of the shapes that name
# one device or one host (a device UDID, a UUID, a dotted address).
_LABEL = re.compile(r"[A-Za-z0-9 ._,:+()-]{1,128}")
_PERSONAL = re.compile(
    r"[0-9A-Fa-f]{8}-[0-9A-Fa-f]{16}"
    r"|[0-9A-Fa-f]{8}(?:-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}"
    r"|(?<![0-9.])(?:[0-9]{1,3}\.){3}[0-9]{1,3}(?![0-9.])"
)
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


def _choice(value, where, choices):
    if value not in choices:
        raise InputError(f"{where}: {value!r} is not one of {', '.join(choices)}")
    return value


def _matching(value, where, pattern, what):
    if not isinstance(value, str) or not pattern.fullmatch(value):
        raise InputError(f"{where}: {value!r} is not {what}")
    return value


def _label(value, where):
    _matching(value, where, _LABEL, "a short plain label")
    if _PERSONAL.search(value):
        raise InputError(f"{where}: looks like a device identifier or an address")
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
        ("rule", "floor", "pending", "payloads"),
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
        floor=_floor(value["floor"], f"{where}.floor") if "floor" in value else None,
        pending=pending,
        baseline_key=workload["baselineKey"],
    )


def load_manifest(path: Path) -> Manifest:
    value, digest = _load(path)
    where = path.name
    _object(value, where, ("schema", "runsPerArm", "gates", "workloads"))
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
    return Manifest(
        metrics=tuple(metrics),
        validity_gates=validity,
        health_gates=names["health"],
        runs_per_arm=_integer(value["runsPerArm"], f"{where}.runsPerArm", 1, 9),
        digest=digest,
    )


# ---------------------------------------------------------------- Baseline --


@dataclass(frozen=True)
class Baseline:
    key: dict
    entries: dict
    digest: str

    @property
    def conditions(self) -> dict:
        return {name: self.key[name] for name in CONDITION_KEYS}


def _conditions(value, where):
    for name in ("deviceClass", "os", "display", "protocol"):
        _label(value[name], f"{where}.{name}")
    _integer(value["vcpus"], f"{where}.vcpus", 1, 256)
    _integer(value["memoryMiB"], f"{where}.memoryMiB", 1, 1 << 30)
    return value


def load_baseline(path: Path) -> Baseline:
    value, digest = _load(path)
    where = path.name
    _object(value, where, ("schema", "key", "entries"))
    _schema(value, where)
    key = _object(value["key"], f"{where}.key", ("build", *CONDITION_KEYS))
    _matching(key["build"], f"{where}.key.build", _HEX40, "a commit")
    _conditions(key, f"{where}.key")
    if not isinstance(value["entries"], dict):
        raise InputError(f"{where}.entries: not an object")
    for name, entry in value["entries"].items():
        at = f"{where}.entries[{name}]"
        _object(entry, at, ("median",), ("p95",))
        for field in entry:
            _number(entry[field], f"{at}.{field}")
    return Baseline(key=dict(key), entries=value["entries"], digest=digest)


# ----------------------------------------------------------------- Results --


@dataclass(frozen=True)
class Build:
    commit: str
    tree: str
    configuration: str
    artifacts: tuple[tuple[str, str], ...]


@dataclass(frozen=True)
class Run:
    workload: str
    engine: str
    arm: str
    block: int
    run: int
    values: dict
    gates: dict
    build: Build
    void: str | None

    def place(self) -> str:
        return f"arm {self.arm} block {self.block} run {self.run}"


@dataclass(frozen=True)
class Results:
    tier: str
    product: str
    conditions: dict
    runs: tuple[Run, ...]
    digests: tuple[str, ...]


def _build(value, where):
    _object(value, where, ("commit", "tree", "configuration", "artifacts"))
    if not isinstance(value["artifacts"], dict):
        raise InputError(f"{where}.artifacts: not an object")
    artifacts = tuple(
        (
            _label(name, f"{where}.artifacts"),
            _label(identifier, f"{where}.artifacts.{name}"),
        )
        for name, identifier in sorted(value["artifacts"].items())
    )
    return Build(
        commit=_matching(value["commit"], f"{where}.commit", _HEX40, "a commit"),
        tree=_matching(value["tree"], f"{where}.tree", _HEX40, "a tree"),
        configuration=_label(value["configuration"], f"{where}.configuration"),
        artifacts=artifacts,
    )


def _value(value, where, rule):
    if rule == "audio":
        _object(value, where, ("events", "activeSeconds"))
        _integer(value["events"], f"{where}.events", 0, 1 << 30)
        _number(value["activeSeconds"], f"{where}.activeSeconds")
        return value
    return _number(value, where)


def _run(value, where, manifest, product):
    _object(
        value,
        where,
        ("workload", "engine", "arm", "block", "run", "values", "gates", "build"),
        ("void",),
    )
    workload = value["workload"]
    rules = {m.id: m for m in manifest.metrics if m.workload == workload and m.product == product}
    if not rules:
        raise InputError(f"{where}: {workload!r} is not a workload of {product}")
    engine = _choice(value["engine"], f"{where}.engine", ENGINES)
    if not isinstance(value["values"], dict) or not isinstance(value["gates"], dict):
        raise InputError(f"{where}: values and gates are objects")
    values = {}
    for name, number in value["values"].items():
        metric = rules.get(name)
        if metric is None or engine not in metric.engines:
            raise InputError(f"{where}: {workload} has no metric {name!r} on {engine}")
        values[name] = _value(number, f"{where}.values.{name}", metric.rule)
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
        gates=dict(value["gates"]),
        build=_build(value["build"], f"{where}.build"),
        void=_text(value["void"], f"{where}.void") if "void" in value else None,
    )


def load_results(paths: list[Path], manifest: Manifest) -> Results:
    header, runs, digests, places = None, [], [], set()
    for path in paths:
        value, digest = _load(path)
        where = path.name
        _object(value, where, ("schema", "tier", "product", "conditions", "runs"))
        _schema(value, where)
        tier = _choice(value["tier"], f"{where}.tier", TIERS)
        product = _choice(value["product"], f"{where}.product", PRODUCTS)
        conditions = _object(value["conditions"], f"{where}.conditions", CONDITION_KEYS)
        _conditions(conditions, f"{where}.conditions")
        if header is None:
            header = (tier, product, conditions)
        elif header != (tier, product, conditions):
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
    if header is None:
        raise InputError("no results file")
    return Results(*header, tuple(runs), tuple(digests))
