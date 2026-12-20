#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare two LTP campaign result directories written by run_guest_ltp.py.

Each directory holds the campaign's summary.json. A campaign that is partial,
empty, inconsistent with its own expected cases, or not the same architecture
(and, unless --across-engines, engine) as the other is refused: the exit
status is 2. Otherwise the report lists, for the cases both campaigns ran,
those accepted before and rejected now (the ones to triage), those rejected
before and accepted now, the cases whose observed outcome class changed, the
accepted cases whose individual counts (passed, failed, broken, skipped,
warnings), exit status or error changed, and the cases only one campaign ran.
--strict exits 1 on a regression, a case only one campaign ran, or a count
change for the worse; without it the exit status is 0 for a valid comparison.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import sys

SCHEMA_VERSION = 2
COUNT_NAMES = ("passed", "failed", "broken", "skipped", "warnings")
COUNT_LABELS = ("pass", "fail", "broken", "skip", "warn")


def load_summary(directory: pathlib.Path) -> dict:
    """The campaign's summary, refused unless it is complete and self-consistent."""
    path = directory / "summary.json"
    data = json.loads(path.read_text(encoding="utf-8"))
    if data.get("schema_version") != SCHEMA_VERSION:
        raise ValueError(f"{path}: unsupported schema_version (this tool reads {SCHEMA_VERSION})")
    for name in ("architecture", "engine"):
        if not isinstance(data.get(name), str) or not data[name]:
            raise ValueError(f"{path}: no {name}")
    expected = data.get("expected_cases")
    if not isinstance(expected, list) or not expected or len(set(expected)) != len(expected):
        raise ValueError(f"{path}: no expected cases, or a case twice")
    if data.get("complete") is not True:
        raise ValueError(f"{path}: the campaign did not complete")
    cases: dict[str, dict] = {}
    for record in data["cases"]:
        if record["case"] in cases:
            raise ValueError(f"{path}: duplicate case {record['case']}")
        if record["engine"] != data["engine"]:
            raise ValueError(f"{path}: case {record['case']} ran on another engine")
        cases[record["case"]] = record
    if cases.keys() != set(expected):
        missing = sorted(set(expected) - cases.keys())
        extra = sorted(cases.keys() - set(expected))
        raise ValueError(
            f"{path}: the cases are not the expected ones "
            f"(missing {len(missing)}: {', '.join(missing[:3])}; unexpected {len(extra)})"
        )
    if data.get("completed") != len(cases):
        raise ValueError(f"{path}: completed {data.get('completed')} but {len(cases)} cases")
    if data.get("failures") != sum(not record["accepted"] for record in cases.values()):
        raise ValueError(f"{path}: the failure count does not match the cases")
    data["cases"] = cases
    return data


def counts(record: dict) -> tuple[int, ...]:
    return tuple(int(record["summary"].get(name, 0)) for name in COUNT_NAMES)


def signature(record: dict) -> tuple:
    """Everything the case reported, normalized: counts, exit status and error."""
    return (*counts(record), record["return_code"], record["error"])


def outcome(record: dict) -> str:
    """The observed result class, whatever the expectation was."""
    if record["error"] is not None or record["return_code"] is None:
        return "error"
    passed, failed, broken, skipped, _ = counts(record)
    if failed or broken:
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
    detail = " ".join(
        f"{label}={value}" for label, value in zip(COUNT_LABELS, counts(record), strict=True)
    )
    text = f"rc={record['return_code']} {outcome(record)} {detail}"
    if record["error"]:
        text += f" error={record['error']}"
    return text


def worsened(before: dict, after: dict) -> bool:
    """Whether the counts, exit status or error moved for the worse."""
    old, new = counts(before), counts(after)
    return (
        new[0] < old[0]
        or any(new[index] > old[index] for index in range(1, 5))
        or before["return_code"] != after["return_code"]
        or before["error"] != after["error"]
    )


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


def check_compatible(old: dict, new: dict, across_engines: bool = False) -> None:
    if old["architecture"] != new["architecture"]:
        raise ValueError(
            f"the campaigns ran different architectures: {old['architecture']} and "
            f"{new['architecture']}"
        )
    if old["engine"] != new["engine"] and not across_engines:
        raise ValueError(
            f"the campaigns ran different engines: {old['engine']} and {new['engine']} "
            "(--across-engines compares them anyway)"
        )


def side_by_side(key: str, before: dict, after: dict) -> str:
    return f"{key}: old {describe(before)} | new {describe(after)}"


def compare(old: dict, new: dict) -> dict[str, list[str]]:
    """Print the report of two valid campaigns; return what --strict judges."""
    old_cases, new_cases = old["cases"], new["cases"]
    print(f"old: {old['architecture']} {old['engine']}: {totals(old_cases)}")
    print(f"new: {new['architecture']} {new['engine']}: {totals(new_cases)}")
    regressions = []
    recovered = []
    both_rejected = []
    changed = []
    count_changes = []
    worse = []
    for key in sorted(old_cases.keys() & new_cases.keys()):
        before, after = old_cases[key], new_cases[key]
        line = side_by_side(key, before, after)
        if before["accepted"] and not after["accepted"]:
            regressions.append(line)
        elif not before["accepted"] and after["accepted"]:
            recovered.append(line)
        elif not before["accepted"] and not after["accepted"]:
            both_rejected.append(line)
        elif outcome(before) != outcome(after):
            changed.append(line)
        elif signature(before) != signature(after):
            count_changes.append(line)
        else:
            continue
        if before["accepted"] and after["accepted"] and worsened(before, after):
            worse.append(key)
    only_old = [
        f"{key}: accepted={old_cases[key]['accepted']} {describe(old_cases[key])}"
        for key in sorted(old_cases.keys() - new_cases.keys())
    ]
    only_new = [
        f"{key}: accepted={new_cases[key]['accepted']} {describe(new_cases[key])}"
        for key in sorted(new_cases.keys() - old_cases.keys())
    ]
    section("accepted before, rejected now (triage these)", regressions)
    section("rejected before, accepted now", recovered)
    section("rejected in both", both_rejected)
    section("accepted in both, observed outcome changed", changed)
    section("accepted in both, same outcome, counts changed", count_changes)
    section("only in the old campaign", only_old)
    section("only in the new campaign", only_new)
    return {
        "regressions": regressions,
        "coverage": only_old + only_new,
        "worse": worse,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("old", type=pathlib.Path, help="results directory of the baseline")
    parser.add_argument("new", type=pathlib.Path, help="results directory to compare")
    parser.add_argument(
        "--strict",
        action="store_true",
        help="exit 1 on a regression, a case only one campaign ran, or a count change for the worse",
    )
    parser.add_argument(
        "--across-engines", action="store_true", help="compare campaigns of different engines"
    )
    arguments = parser.parse_args(argv)
    try:
        old = load_summary(arguments.old)
        new = load_summary(arguments.new)
        check_compatible(old, new, arguments.across_engines)
        findings = compare(old, new)
    except (OSError, ValueError, KeyError, json.JSONDecodeError) as error:
        print(f"compare_ltp_results.py: {error}", file=sys.stderr)
        return 2
    if arguments.strict and any(findings.values()):
        print(
            "compare_ltp_results.py: strict: "
            + ", ".join(f"{name} {len(items)}" for name, items in findings.items() if items),
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
