#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare two LTP campaign result directories written by run_guest_ltp.py.

Each directory holds the campaign's summary.json. The report lists, for the
cases both campaigns ran, those that were accepted before and are rejected now
(the ones to triage), those rejected before and accepted now, the cases whose
observed outcome changed while both were accepted, and the cases only one
campaign ran. A case's observed outcome is a class of its LTP result counts,
independent of the manifest's expectation.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import json
import pathlib
import sys


def load_summary(directory: pathlib.Path) -> dict[str, dict]:
    path = directory / "summary.json"
    data = json.loads(path.read_text(encoding="utf-8"))
    if data.get("schema_version") != 1:
        raise ValueError(f"{path}: unsupported schema_version")
    cases: dict[str, dict] = {}
    for record in data["cases"]:
        if record["case"] in cases:
            raise ValueError(f"{path}: duplicate case {record['case']}")
        cases[record["case"]] = record
    return cases


def outcome(record: dict) -> str:
    """The observed result class, whatever the expectation was."""
    if record["error"] is not None or record["return_code"] is None:
        return "error"
    summary = record["summary"]
    passed = summary.get("passed", 0)
    failed = summary.get("failed", 0) + summary.get("broken", 0)
    skipped = summary.get("skipped", 0)
    if failed:
        return "fail"
    if skipped and not passed:
        return "skip"
    if skipped:
        return "pass-with-skip"
    if passed and record["return_code"] == 0:
        return "pass"
    if passed:
        return "pass-nonzero-exit"
    return "no-result"


def describe(record: dict) -> str:
    text = f"rc={record['return_code']} {outcome(record)} {record['summary']}"
    if record["error"]:
        text += f" error={record['error']}"
    return text


def totals(cases: dict[str, dict]) -> str:
    accepted = sum(record["accepted"] for record in cases.values())
    classes: dict[str, int] = {}
    for record in cases.values():
        classes[outcome(record)] = classes.get(outcome(record), 0) + 1
    detail = ", ".join(f"{name} {count}" for name, count in sorted(classes.items()))
    return f"{len(cases)} cases, {accepted} accepted, {len(cases) - accepted} rejected ({detail})"


def section(title: str, lines: list[str]) -> None:
    print(f"\n== {title}: {len(lines)}")
    for line in lines:
        print(f"  {line}")


def compare(old: dict[str, dict], new: dict[str, dict]) -> None:
    print(f"old: {totals(old)}")
    print(f"new: {totals(new)}")
    both = sorted(old.keys() & new.keys())
    regressions = []
    recovered = []
    both_rejected = []
    changed = []
    for key in both:
        before, after = old[key], new[key]
        if before["accepted"] and not after["accepted"]:
            regressions.append(f"{key}: old {describe(before)} | new {describe(after)}")
        elif not before["accepted"] and after["accepted"]:
            recovered.append(f"{key}: old {describe(before)} | new {describe(after)}")
        elif not before["accepted"] and not after["accepted"]:
            both_rejected.append(f"{key}: old {describe(before)} | new {describe(after)}")
        elif outcome(before) != outcome(after):
            changed.append(f"{key}: old {describe(before)} | new {describe(after)}")
    section("accepted before, rejected now (triage these)", regressions)
    section("rejected before, accepted now", recovered)
    section("rejected in both", both_rejected)
    section("accepted in both, observed outcome changed", changed)
    section("only in the old campaign", sorted(old.keys() - new.keys()))
    section("only in the new campaign", sorted(new.keys() - old.keys()))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("old", type=pathlib.Path, help="results directory of the baseline")
    parser.add_argument("new", type=pathlib.Path, help="results directory to compare")
    arguments = parser.parse_args()
    try:
        compare(load_summary(arguments.old), load_summary(arguments.new))
    except (OSError, ValueError, KeyError) as error:
        print(f"compare_ltp_results.py: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
