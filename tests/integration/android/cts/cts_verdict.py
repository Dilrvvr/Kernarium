# SPDX-License-Identifier: GPL-2.0-or-later
"""The verdict of an Android CTS campaign, from the results of one or several
campaign folders (shards), and its report.

A campaign fails on any guest illegal instruction, and on any failure that the
known-failure list does not excuse and that fails again when the test is run
alone, twice. It is incomplete while a module row has not finished or has a job
that ended in an error, a failure has not passed or failed alone, a follow-up
job is due, or a job showed a failure in a module it was not run for (until
someone has looked at it); only a campaign that is neither passes. A known failure
that passes is reported so that its entry can be removed.
"""

from __future__ import annotations

from collections.abc import Mapping, Sequence
from typing import Any

import cts_list
import cts_plan
import cts_results
import cts_scene

PASS, FAIL, INCOMPLETE, NOT_RUN = "PASS", "FAIL", "INCOMPLETE", "NOT RUN"
# The platform a campaign folder records, per place a module list names. A
# result counts for a module only when it comes from the module's own place.
PLATFORMS = {"mac": "macos", "device:camera": "ios-device"}


# Why a run alone settled nothing, by the outcome it recorded.
SKIPPED_ALONE = {cts_results.ASSUMPTION: "assumption failure", cts_results.IGNORED: "ignored"}


def solo_state(
    queued: Mapping[tuple[int, str, str, str, str], Any],
    records: cts_plan.Records,
    failure: tuple[str, str, str, str],
) -> tuple[str, str]:
    """ "flaky", "confirmed" or "pending" for one unexcused failure of a module
    row in one folder, and what a run alone said instead of pass or fail."""
    test = failure[1:]
    for number in range(1, cts_plan.ROUNDS + 1):
        job = queued.get((number, *failure))
        record = None if job is None else records.get(job["id"])
        found = cts_plan.outcome(record, *test)
        if found == "pass":
            return "flaky", ""
        if found is None:
            return "pending", SKIPPED_ALONE.get(cts_plan.recorded(record, *test), "")
    return "confirmed", ""


def without_aot(
    jobs: Sequence[cts_plan.Job], records: cts_plan.Records, failure: tuple[str, str, str, str]
) -> str:
    row, *test = failure
    for job in jobs:
        if job["kind"] == "diagnose" and cts_plan.row_of(job) == row and test in job["tests"]:
            found = cts_plan.outcome(records.get(job["id"]), *test)
            if found is not None:
                return found
    return "not run"


class Row:
    """One module row over every folder."""

    def __init__(self, module: cts_list.Module) -> None:
        self.module = module
        self.unions: dict[str, cts_results.Union] = {}
        self.errors: list[str] = []
        # Why the jobs of the row that its place could not take were NOT RUN.
        self.refused: list[str] = []
        self.open = 0
        self.seen = False
        # The row's own guest memory in the plan that ran it, "" for none.
        self.memory = ""

    def add(self, finished: cts_plan.Finished) -> None:
        key = self.module.key
        if key not in finished.unions:
            return
        self.seen = True
        self.errors += finished.errors.get(key, [])
        self.refused += finished.refused.get(key, [])
        self.open += len(finished.open.get(key, []))
        for name, union in finished.unions[key].items():
            self.unions.setdefault(name, cts_results.Union()).merge(union)

    @property
    def missing(self) -> list[str]:
        """The single tests the row's filters ask for that no report holds: a
        report that says nothing of one does not count it."""
        held = {name for union in self.unions.values() for name in union.tests}
        return [
            item
            for item in self.module.filters
            if "#" in item
            and not item.startswith("!")
            and not any(name == item or name.startswith(f"{item}[") for name in held)
        ]

    @property
    def complete(self) -> bool:
        return (
            self.seen
            and not self.missing
            and not self.open
            and not self.errors
            and not self.refused
            # A row over no test would pass without a test.
            and any(union.tests for union in self.unions.values())
            and all(union.complete for union in self.unions.values())
        )

    def count(self, value: str) -> int:
        return sum(union.tally(value) for union in self.unions.values())

    def summary(self) -> dict[str, Any]:
        held = any(union.tests for union in self.unions.values())
        return {
            "key": self.module.key,
            "module": self.module.name,
            "abi": self.module.abi,
            "pass": self.count(cts_results.PASS),
            "fail": self.count(cts_results.FAIL),
            "assumption": self.count(cts_results.ASSUMPTION),
            "ignored": self.count(cts_results.IGNORED),
            "not_run": self.count(cts_results.NOT_RUN),
            "total": sum(union.total for union in self.unions.values()),
            "complete": self.complete,
            "memory": self.memory,
            "errors": [*self.errors, *(f"NOT RUN: {reason}" for reason in self.refused)],
            "unfinished": [
                *(
                    f"{name}: {union.reason}"
                    for name, union in self.unions.items()
                    if not union.finished
                ),
                *(f"asked for, not reported: {item}" for item in self.missing if held),
            ],
        }


# One campaign folder: its platform, its jobs and their records.
Folder = tuple[str, Sequence[cts_plan.Job], cts_plan.Records]


def why_not_run(row: Row, present: set[str]) -> dict[str, str] | None:
    """Why no test of a row ran, None when one did. `present` holds the platforms
    of the folders; a row of another place, or one its place refused, is absent."""
    if any(union.tests for union in row.unions.values()):
        return None
    item = {"key": row.module.key, "where": row.module.where}
    if row.refused:
        return {**item, "reason": row.refused[0]}
    if PLATFORMS[row.module.where] not in present:
        return item
    if row.errors:
        statuses = ", ".join(sorted({error.rpartition(": ")[2] for error in row.errors}))
        return {**item, "reason": f"every attempt at it failed ({statuses})"}
    if not row.seen:
        return {**item, "reason": "no folder holds a job of it"}
    return {**item, "reason": "no job of it has a result"} if row.open else None


def evaluate(
    modules: Sequence[cts_list.Module],
    folders: Sequence[Folder],
    known: cts_list.KnownFailures,
    unerased: Sequence[str] = (),
    unerased_why: Sequence[str] = (),
    scenes: Sequence[Mapping[str, Any]] = (),
) -> dict[str, Any]:
    """The verdict of the folders. `unerased` names the test guests their runs
    left on a device: the verdict does not pass before they are erased.
    `unerased_why` says why the device would not erase them, when it said, and
    `scenes` what the cameras saw before the jobs (scenes_of)."""
    rows = [Row(module) for module in modules]
    # (module row, ABI, tradefed module name, test) -> its entry
    failures: dict[tuple[str, str, str, str], dict[str, Any]] = {}
    sigill: list[str] = []
    sigill_places: set[str] = set()
    # (place, ABI, tradefed module name, test) -> a failure of no module row
    outside: dict[tuple[str, str, str, str], dict[str, str]] = {}
    due = 0
    states = {"confirmed": 2, "pending": 1, "flaky": 0}
    for platform, jobs, records in folders:
        finished = cts_plan.Finished(jobs, records)
        memory = cts_plan.row_memory(jobs)
        for row in rows:
            if PLATFORMS[row.module.where] == platform:
                row.add(finished)
                row.memory = memory.get(row.module.key, row.memory)
        queued = cts_plan.rounds(jobs)
        for failure in cts_plan.candidates(finished, known):
            key, abi, module, test = failure
            state, alone = solo_state(queued, records, failure)
            entry = failures.get(failure)
            if entry is None or states[state] > states[entry["state"]]:
                failures[failure] = {
                    "row": key,
                    "abi": abi,
                    "module": module,
                    "test": test,
                    "message": finished.unions[key][module].failed[test],
                    "state": state,
                    "alone": alone,
                    "without_aot": without_aot(jobs, records, failure),
                }
        due += len(cts_plan.followups(jobs, records, known))
        for job in jobs:
            record = records.get(job["id"])
            if record and record.get("sigill"):
                sigill += [f"{job['id']}: {line}" for line in record["sigill"]]
                sigill_places.add(job["where"])
            for item in cts_plan.unasked(job, record) if record else ():
                name = (item["abi"], item["module"], item["test"])
                if name not in known:
                    outside.setdefault((job["where"], *name), {**item, "job": job["id"]})

    expected, fixed, flaky_known, unseen = [], [], [], []
    for (abi, module, test), reason in sorted(known.items()):
        entry = {"abi": abi, "module": module, "test": test, "reason": reason}
        # Every row of the module: two rows are two shares or configurations of
        # it, and a test one of them holds was seen.
        same = [
            row
            for row in rows
            if row.module.abi == abi and row.module.name == cts_plan.base_name(module)
        ]
        unions = [row.unions[module] for row in same if module in row.unions]
        seen = [union for union in unions if test in union.tests]
        failed = any(test in union.failed for union in seen)
        passed = any(union.tests[test] == cts_results.PASS for union in seen)
        if not seen:
            if unions and all(row.complete for row in same):
                unseen.append(entry)
        elif failed and passed:
            flaky_known.append(entry)
        elif failed:
            expected.append(entry)
        elif passed:
            fixed.append(entry)

    by_state = {
        name: [item for _, item in sorted(failures.items()) if item["state"] == name]
        for name in states
    }
    present = {platform for platform, _, _ in folders}
    not_run = [item for row in rows if (item := why_not_run(row, present)) is not None]
    absent = {
        row.module.key
        for row in rows
        if any(item["key"] == row.module.key for item in not_run)
        and (row.refused or PLATFORMS[row.module.where] not in present)
    }
    incomplete = [
        row.module.key for row in rows if not row.complete and row.module.key not in absent
    ]
    reasons = []
    if sigill:
        reasons.append(f"{len(sigill)} guest illegal-instruction line(s)")
    if by_state["confirmed"]:
        reasons.append(f"{len(by_state['confirmed'])} failure(s) not on the known list")
    if incomplete:
        reasons.append(f"{len(incomplete)} module row(s) not finished")
    if not_run:
        places = ", ".join(sorted({item["where"] for item in not_run if "reason" not in item}))
        refused = sorted({item["reason"] for item in not_run if "reason" in item})
        why = [f"no results from {places}"] if places else []
        reasons.append(f"{len(not_run)} module row(s) NOT RUN: {'; '.join([*why, *refused])}")
    if by_state["pending"]:
        reasons.append(f"{len(by_state['pending'])} failure(s) not settled by running alone")
    if outside:
        reasons.append(f"{len(outside)} failure(s) outside the requested modules")
    if due:
        reasons.append(f"{due} follow-up job(s) due")
    why = sorted(set(unerased_why))
    if unerased:
        reasons.append(
            f"{len(unerased)} test guest(s) on the device not erased"
            + (f" ({'; '.join(why)})" if why else "")
        )
    if sigill or by_state["confirmed"]:
        verdict = FAIL
    elif reasons:
        verdict = INCOMPLETE
    else:
        verdict = PASS
    by_place = {}
    for place in sorted({row.module.where for row in rows}):
        keys = {row.module.key for row in rows if row.module.where == place}
        if place in sigill_places or any(item["row"] in keys for item in by_state["confirmed"]):
            by_place[place] = FAIL
        elif keys <= absent:
            by_place[place] = NOT_RUN
        elif (
            keys & (absent | set(incomplete))
            or any(item["row"] in keys for item in by_state["pending"])
            or any(where == place for where, *_ in outside)
            or (unerased and place != "mac")
        ):
            by_place[place] = INCOMPLETE
        else:
            by_place[place] = PASS
    return {
        "verdict": verdict,
        "reasons": reasons,
        "by_place": by_place,
        "not_run": not_run,
        "confirmed": by_state["confirmed"],
        "pending": by_state["pending"],
        "flaky": by_state["flaky"],
        "outside": [item for _, item in sorted(outside.items())],
        "sigill": sigill,
        "scenes": list(scenes),
        "incomplete": incomplete,
        "unerased": list(unerased),
        "unerased_why": why,
        "known_still_failing": expected,
        "known_now_passing": fixed,
        "known_flaky": flaky_known,
        "known_not_seen": unseen,
        "modules": [row.summary() for row in rows],
    }


def test_line(item: Mapping[str, str]) -> str:
    line = f"- `{item['module']}` ({item['abi']}) `{item['test']}`"
    variant = item.get("row", "").split("/")[2:]
    if variant:
        line += f" [{variant[0]}]"
    if item.get("alone"):
        line += f" (alone: {item['alone']})"
    return line


def scenes_of(
    jobs: Sequence[Mapping[str, Any]], entries: Mapping[str, Mapping[str, Any]]
) -> list[dict[str, Any]]:
    """What the cameras saw before the tests of each job of a folder, from its
    result entry, one that has no final result included."""
    found = []
    for job in jobs:
        rows = [unit["key"] for unit in job["units"]]
        for scene in entries.get(job["id"], {}).get("scenes", ()):
            dark = [lens["lens"] for lens in scene["lenses"] if lens["dark"]]
            found.append({**scene, "job": job["id"], "rows": rows, "dark": dark})
    return found


def scene_summary(scenes: Sequence[Mapping[str, Any]]) -> str:
    """What the looks at the camera scene came to, in one line."""
    dark = [scene for scene in scenes if scene["dark"]]
    words = [f"looked at {len(scenes)} time(s) before camera tests"]
    if dark:
        names = sorted({name for scene in dark for name in scene["dark"]})
        words.append(f"DARK at {len(dark)}: {', '.join(names)}")
    lenses = [lens for scene in scenes for lens in scene["lenses"]]
    if blind := sorted({lens["lens"] for lens in lenses if lens["mean"] is None}):
        words.append(f"no picture from {', '.join(blind)}")
    if any(not scene["lenses"] for scene in scenes):
        words.append("not every look was possible")
    if any(scene["allowed"] for scene in scenes):
        words.append("run with --allow-dark-scene")
    return "; ".join(words)


def scene_notes(scenes: Sequence[Mapping[str, Any]], row: str) -> list[str]:
    """What the report says beside a module row whose tests ran on such a scene."""
    notes = []
    for scene in scenes:
        if row not in scene["rows"]:
            continue
        if scene["dark"]:
            notes.append(f"DARK SCENE before {scene['job']}: {', '.join(scene['dark'])}")
        if scene["allowed"]:
            notes.append("run with --allow-dark-scene")
    return list(dict.fromkeys(notes))


def render(result: Mapping[str, Any]) -> str:
    lines = [f"# Android CTS campaign: {result['verdict']}", ""]
    lines += [f"- modules on {place}: {value}" for place, value in result["by_place"].items()]
    for name, value in result.get("inputs", {}).items():
        lines.append(f"- {name}: {value}")
    lines += [
        f"- guest memory of `{row['key']}`: {row['memory']}, its own"
        for row in result["modules"]
        if row["memory"]
    ]
    scenes = result.get("scenes", [])
    if scenes:
        lines.append(f"- camera scene: {scene_summary(scenes)}")
    lines.append("")
    if result["reasons"]:
        lines += ["Why: " + "; ".join(result["reasons"]) + ".", ""]
    if result["not_run"]:
        lines += ["## Modules NOT RUN", ""]
        lines += [
            f"- `{item['key']}` belongs on {item['where']}: "
            + (item["reason"] if "reason" in item else "no results from there")
            for item in result["not_run"]
        ]
        lines.append("")
    if result.get("unerased"):
        lines += ["## Test guests not erased on the device", ""]
        lines += [f"- {name}" for name in result["unerased"]] + [""]
        if result.get("unerased_why"):
            lines += [
                "The device would not erase them: " + "; ".join(result["unerased_why"]) + ".",
                "",
            ]
    if result["sigill"]:
        lines += ["## Guest illegal instructions", ""] + [f"- {s}" for s in result["sigill"]] + [""]
    if result["confirmed"]:
        lines += ["## Failures not on the known list (failed alone twice)", ""]
        for item in result["confirmed"]:
            lines += [
                test_line(item) + f" (without AOT: {item['without_aot']})",
                f"  {item['message']}",
            ]
        lines.append("")
    if result["outside"]:
        lines += ["## Failures outside the requested modules (open until someone looks)", ""]
        for item in result["outside"]:
            lines += [test_line(item) + f" (job {item['job']})", f"  {item['message']}"]
        lines.append("")
    for title, key in (
        ("Not settled by running alone", "pending"),
        ("Passed when run alone (not a failure of the campaign)", "flaky"),
        ("Known failures that now pass: remove their entries", "known_now_passing"),
        ("Known failures that failed and passed", "known_flaky"),
        ("Known failures whose test did not run", "known_not_seen"),
    ):
        if result[key]:
            lines += [f"## {title}", ""] + [test_line(item) for item in result[key]] + [""]
    lines += [f"Known failures still failing: {len(result['known_still_failing'])}.", ""]
    if scenes:
        lines += ["## Camera scene", ""]
        lines += [
            f"- {scene['job']}: {cts_scene.describe(scene['lenses'])}" for scene in scenes
        ] + [""]
    lines += [
        "## Modules",
        "",
        "| module row | pass | fail | assumption | ignored | not run | total | finished |",
        "|---|---|---|---|---|---|---|---|",
    ]
    for row in result["modules"]:
        lines.append(
            f"| {row['key']} | {row['pass']} | {row['fail']} | {row['assumption']} | {row['ignored']} "
            f"| {row['not_run']} | {row['total']} | {'yes' if row['complete'] else 'NO'} |"
        )
        notes = (*row["errors"], *row["unfinished"], *scene_notes(scenes, row["key"]))
        lines += [f"| | {note} | | | | | | |" for note in notes]
    return "\n".join(lines) + "\n"
