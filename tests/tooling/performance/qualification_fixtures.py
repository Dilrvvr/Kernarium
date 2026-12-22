#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Synthesized manifest, baseline and results for the qualification tests."""

from __future__ import annotations

import copy
import json
import sys
from pathlib import Path

PERF = Path(__file__).resolve().parents[2] / "perf"
sys.dont_write_bytecode = True  # no cache files beside the sources
sys.path.insert(0, str(PERF))

import qualify_inputs as inputs  # noqa: E402
import qualify_judge as judge  # noqa: E402

A_COMMIT = "a" * 40
CONDITIONS = {
    "deviceClass": "fixture-phone",
    "os": "1.0",
    "vcpus": 6,
    "memoryMiB": 3072,
    "display": "fixture-display",
    "protocol": "fixture-protocol",
}
PROFILES = {kind: [CONDITIONS[kind]] for kind in inputs.PROFILE_KEYS}
VALIDITY = ("device-gate", "engine-entry", "payload-verified", "scene")
HEALTH = ("no-stall", "no-memory-kill", "no-sigill", "clean-shutdown")
GATES = (*VALIDITY, *HEALTH, "hardware-decoder")
PAYLOADS = [{"name": "fixture image", "artifact": "android-release"}]
OLD_ARTIFACTS = {"android-release": "20260101-old", "kernel-android": "20260101-kernel"}
NEW_ARTIFACTS = {"android-release": "20260102-new", "kernel-android": "20260101-kernel"}
PREFIX = "1" * 64
RELEASE_FLAGS = {name: False for name in inputs.FLAGS}


def build(
    commit=A_COMMIT,
    tree="c" * 40,
    artifacts=None,
    configuration="Release",
    prefix=PREFIX,
    **flags,
):
    """A build record; keyword arguments are flags that are on."""
    return {
        "commit": commit,
        "tree": tree,
        "configuration": configuration,
        "artifacts": dict(OLD_ARTIFACTS if artifacts is None else artifacts),
        "gpuPrefixes": {"apple-gpu-ios-device": prefix},
        "flags": {**RELEASE_FLAGS, **flags},
    }


A_BUILD = build()
B_BUILD = build("b" * 40, "d" * 40, NEW_ARTIFACTS)


def metric(identifier, direction="lower", margin=0.12, state="frozen", **extra):
    return {
        "id": identifier,
        "name": f"fixture {identifier}",
        "direction": direction,
        "margin": margin,
        "state": state,
        "engines": ["gadgets"],
        "screen": "required",
        **extra,
    }


def workload(identifier, row, metrics, product="andarium", **extra):
    value = {
        "id": identifier,
        "row": row,
        "product": product,
        "driver": identifier,
        "baselineKey": identifier,
        "budget": {"seconds": 1},
        "metrics": metrics,
        **extra,
    }
    if "pending" not in value:
        value.setdefault("payloads", PAYLOADS)
    return value


def manifest(*workloads, screens=None):
    return {
        "schema": 1,
        "runsPerArm": 2,
        "gates": {"validity": list(VALIDITY), "health": list(HEALTH)},
        "profiles": PROFILES,
        "screenProfiles": screens or {"standard": {}},
        "workloads": list(workloads),
    }


def dex_manifest(margin=0.12, state="frozen", **extra):
    return manifest(
        workload("dex2oat", 1, [metric("dex64", margin=margin, state=state, **extra)]),
    )


def record(name, arm, block, run, values, engine="gadgets", gates=None, built=None, **extra):
    return {
        "workload": name,
        "engine": engine,
        "arm": arm,
        "block": block,
        "run": run,
        "values": values,
        "gates": {gate: True for gate in GATES} if gates is None else gates,
        "build": copy.deepcopy(built if built is not None else A_BUILD if arm == "A" else B_BUILD),
        **extra,
    }


def paired(blocks, name="dex2oat", metric_id="dex64", engine="gadgets", built=(None, None)):
    """Records of paired blocks given as ((a1, a2), (b1, b2)) per block. Each
    record owns its values, so that a test can change one run."""
    return [
        record(
            name,
            arm,
            number,
            run,
            {metric_id: copy.deepcopy(values[run - 1])},
            engine=engine,
            built=copy.deepcopy(built[index]),
        )
        for number, block in enumerate(blocks, 1)
        for index, (arm, values) in enumerate(zip("AB", block, strict=True))
        for run in (1, 2)
    ]


def steady(ratios, level=10.0):
    """Blocks of a lower-is-better metric with these ratios of B over A."""
    return [((level, level), (level * ratio, level * ratio)) for ratio in ratios]


def results(runs, tier="full", product="andarium", profile=None, decisions=None, **conditions):
    value = {
        "schema": 1,
        "tier": tier,
        "product": product,
        "conditions": {**CONDITIONS, **conditions},
        "runs": runs,
    }
    if tier == "screen" or profile is not None:
        value["screenProfile"] = profile or "standard"
    if decisions is not None:
        value["modelDecisions"] = decisions
    return value


def baseline(entries=None, commit=A_COMMIT, published=None, product="andarium", **conditions):
    return {
        "schema": 1,
        "product": product,
        "key": {"build": published or build(commit), **CONDITIONS, **conditions},
        "entries": entries or {},
    }


def archive(built, product="andarium"):
    return {"schema": 1, "product": product, "build": built}


def write(directory: Path, name: str, value) -> Path:
    path = directory / name
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(value if isinstance(value, str) else json.dumps(value), encoding="utf-8")
    return path


def judged(directory, runs, manifest_value=None, baseline_value=None, calibration=False, **header):
    """The report of these runs, judged through the same readers as the tool."""
    loaded = inputs.load_manifest(
        write(directory, "manifest.json", manifest_value or dex_manifest())
    )
    base = inputs.load_baseline(
        write(directory, "baseline.json", baseline_value or baseline()), loaded
    )
    found = inputs.load_results([write(directory, "results.json", results(runs, **header))], loaded)
    return judge.judge(loaded, base, found, calibration)


def cell_of(report, name="dex2oat/dex64", engine="gadgets"):
    found = [c for c in report.cells if c.name == f"{name} [{engine}]"]
    if len(found) != 1:
        raise AssertionError(f"{name} [{engine}]: {len(found)} cells")
    return found[0]
