# SPDX-License-Identifier: GPL-2.0-or-later
"""The jobs of an Android CTS campaign and what one job's results add to them.

A job is one tradefed invocation. It is a plain dictionary, as the campaign
stores it: "main" jobs come from the module list, a "continuation" runs the
tests a job did not get to (or, where tradefed did not report a module finished
although every test has a result, what the job ran, once more), a "solo" runs
one failed test of a module row alone (or, for a row with many failures, those
tests alone together), twice, and a "diagnose" runs a confirmed failure once
without the ahead-of-time component. Failures belong to module rows: two rows
of one module are two configurations, each judged by its own results.
"""

from __future__ import annotations

import hashlib
import math
from collections.abc import Iterable, Mapping, Sequence
from typing import Any

import cts_list
import cts_results

Job = dict[str, Any]
# Results of the jobs that have one: job id to the record of its final attempt.
Records = Mapping[str, Mapping[str, Any]]

# A module at most this many minutes long, with no filter and no special need,
# shares a tradefed invocation with its neighbours of the same group and ABI.
SMALL_MINUTES = 4
BATCH_MODULES = 8
BATCH_MINUTES = 30
# Above this many failures of a module, each rerun takes several of them.
ALONE_LIMIT = 20
ALONE_GROUP = 100
# A module that does not finish is continued, while each continuation runs
# something new, at most this often.
CONTINUATIONS = 20
# A continuation names at most this many tests one by one; past it, their classes.
SINGLE_TESTS = 1500
# Modules whose test filters tradefed passes to the module (the others take
# tradefed's own include filters).
MODULE_FILTERS = ("CtsDeqpTestCases", "MctsMediaV2TestCases")
ROUNDS = 2
# The status of a job that its place could not take: it ran nothing, and says why
# in its "error" (a device that was locked, too warm or in use).
NOT_RUN = "not-run"


def observed(entry: Mapping[str, Any]) -> list[dict[str, str]]:
    """The failures any attempt at a job saw, those of attempts that did not
    count included: a later attempt does not take one back."""
    found = [*entry.get("observed", ())]
    for attempt in entry.get("attempts", ()):
        found += cts_results.failures(attempt["modules"])
    return list({(item["module"], item["abi"], item["test"]): item for item in found}.values())


def record_of(entry: Mapping[str, Any]) -> dict[str, Any] | None:
    """A job's final result as the plan and the verdict read it, None without
    one: it carries the failures every attempt saw."""
    final = entry.get("final")
    if not final:
        return None
    seen = observed(entry)
    return {**final, "observed": seen} if seen else dict(final)


def invocation_minutes(job: Job) -> int:
    return min(720, max(30, math.ceil(3 * job["minutes"])))


def base_name(module: str) -> str:
    """CtsOsTestCases[run-on-work-profile] is a parameter of CtsOsTestCases."""
    return module.partition("[")[0]


def digest(*parts: object) -> str:
    return hashlib.sha256(repr(parts).encode()).hexdigest()[:12]


def unit(module: cts_list.Module) -> dict[str, Any]:
    return {
        "key": module.key,
        "module": module.name,
        "filters": list(module.filters),
        "no_server_config": "no-server-config" in module.flags,
        "media": module.media,
        "reboot": "reboot" in module.flags,
    }


def make_job(
    identifier: str,
    kind: str,
    units: list[dict[str, Any]],
    abi: str,
    minutes: float,
    *,
    where: str,
    camera: str,
    own_guest: bool,
    aot: bool,
    memory: str = "",
    **extra: Any,
) -> Job:
    """`memory` is the guest's, "" for the campaign's."""
    return {
        "id": identifier,
        "kind": kind,
        "units": units,
        "abi": abi,
        "minutes": minutes,
        "where": where,
        "camera": camera,
        "own_guest": own_guest,
        "aot": aot,
        **({"memory": memory} if memory else {}),
        **extra,
    }


def small(module: cts_list.Module) -> bool:
    return (
        module.minutes <= SMALL_MINUTES
        and not module.filters
        and not module.memory
        and set(module.flags) <= {"no-server-config"}
    )


def plan_main(modules: Sequence[cts_list.Module], aot: bool) -> list[Job]:
    """One job per module in list order, the small ones batched."""
    jobs: list[Job] = []
    batches: dict[tuple[str, str, str], Job] = {}
    for module in modules:
        shared = (module.group, module.abi, module.where)
        batch = batches.get(shared) if small(module) else None
        if (
            batch is not None
            and len(batch["units"]) < BATCH_MODULES
            and batch["minutes"] + module.minutes <= BATCH_MINUTES
        ):
            batch["units"].append(unit(module))
            batch["minutes"] += module.minutes
            continue
        job = make_job(
            f"main-{len(jobs) + 1:03d}-{module.name}",
            "main",
            [unit(module)],
            module.abi,
            module.minutes,
            where=module.where,
            camera=module.camera,
            own_guest=module.own_guest,
            aot=aot,
            memory=module.memory,
            depth=0,
        )
        jobs.append(job)
        if small(module):
            batches[shared] = job
    return jobs


def row_memory(jobs: Sequence[Job]) -> dict[str, str]:
    """Module row -> the guest memory its planned job states in place of the
    campaign's, for the rows that state one."""
    return {
        unit["key"]: job["memory"]
        for job in jobs
        if job["kind"] == "main" and "memory" in job
        for unit in job["units"]
    }


def unasked(job: Job, record: Mapping[str, Any]) -> list[dict[str, str]]:
    """The failures a job's record holds in a module, or an ABI, the job was not
    run for: no module row counts them."""
    asked = {unit["module"] for unit in job["units"]}
    seen = [*record.get("observed", ()), *cts_results.failures(record["modules"])]
    return [
        item for item in seen if base_name(item["module"]) not in asked or item["abi"] != job["abi"]
    ]


def row_filters(jobs: Sequence[Job]) -> dict[str, list[str]]:
    """Module row -> the tests its planned job asks for."""
    return {
        unit["key"]: list(unit["filters"])
        for job in jobs
        if job["kind"] == "main"
        for unit in job["units"]
    }


def unit_of(job: Job, module: str) -> dict[str, Any] | None:
    return next((u for u in job["units"] if u["module"] == base_name(module)), None)


def covers(item: str, cls: str) -> bool:
    """Whether an include filter asks for all of a class: the class itself, a
    package of it, or a dEQP pattern over it."""
    if item.endswith(".*"):
        return f"{cls}.".startswith(item[:-1])
    return cls == item or cls.startswith(f"{item}.")


def unrun_filters(
    module: Mapping[str, Any], remaining: Sequence[str], deqp: bool, asked: Sequence[str] = ()
) -> list[str]:
    """The filters that run what a module has not run. A class none of whose
    tests ran is named whole; of the others the tests are named one by one, so
    a test that ends its process is not run again ahead of the rest. `asked`
    holds the include filters of the job `module` is the report of: it lists no
    more than they asked for, so a class is whole only if they asked for all of
    it (none: the job ran the whole module)."""
    left = set(remaining)
    classes: dict[str, list[str]] = {}
    for name in module["tests"]:
        classes.setdefault(name.partition("#")[0], []).append(name)
    whole: list[str] = []
    single: list[str] = []
    for cls, names in classes.items():
        missing = [name for name in names if name in left]
        if len(missing) == len(names) and (not asked or any(covers(item, cls) for item in asked)):
            whole.append(cls)
        else:
            single += missing
    if len(single) > SINGLE_TESTS:
        whole = [cls for cls, names in classes.items() if left.intersection(names)]
        single = []
    if deqp:
        return sorted(f"{cls}.*" for cls in whole) + sorted(t.replace("#", ".") for t in single)
    return sorted(whole) + sorted(single)


def follow_job(job: Job, name: str, units: list[dict[str, Any]], minutes: float) -> Job:
    """A continuation of `job`, on a guest of its own."""
    return make_job(
        f"continuation-{name}",
        "continuation",
        units,
        job["abi"],
        minutes,
        where=job["where"],
        camera=job["camera"],
        own_guest=True,
        aot=job["aot"],
        memory=job.get("memory", ""),
        depth=job["depth"] + 1,
        parent=job["id"],
    )


def continuation(job: Job, module: Mapping[str, Any]) -> Job | None:
    target = unit_of(job, module["module"])
    if module["done"] or target is None or job["depth"] >= CONTINUATIONS:
        return None
    remaining = cts_results.not_run(module)
    if not remaining:
        # Every test it announced has a result, so there is none to name: a run
        # that ends clean is what is missing, and one more run is asked for it.
        if job.get("again"):
            return None
        return {
            **follow_job(job, digest(job["id"], target["key"], "again"), [target], job["minutes"]),
            "again": True,
            "remaining": module["total"] + 1,
        }
    # A continuation that ran nothing it was asked for would only repeat itself.
    if job["kind"] == "continuation" and len(remaining) >= job["remaining"]:
        return None
    excluded = [item for item in target["filters"] if item.startswith("!")]
    asked = [item for item in target["filters"] if not item.startswith("!")]
    left = [name for name in remaining if f"!{name.partition('#')[0]}" not in excluded]
    if not left:
        return None
    deqp = base_name(module["module"]) == "CtsDeqpTestCases"
    minutes = max(10, math.ceil(job["minutes"] * len(left) / max(module["total"], 1)))
    units = [
        {
            **target,
            "filters": [*unrun_filters(module, left, deqp, asked), *excluded],
            "module_name": module["module"],
        }
    ]
    return {
        **follow_job(job, digest(job["id"], module["module"]), units, minutes),
        "remaining": len(left),
    }


class Finished:
    """What the jobs of a campaign have shown so far, per module row."""

    def __init__(self, jobs: Sequence[Job], records: Records) -> None:
        # module row -> tradefed module name -> what its jobs show
        self.unions: dict[str, dict[str, cts_results.Union]] = {}
        # module row -> ids of its main and continuation jobs with no result
        self.open: dict[str, list[str]] = {}
        self.errors: dict[str, list[str]] = {}
        # module row -> why a job of it was NOT RUN (the place could not take it)
        self.refused: dict[str, list[str]] = {}
        self.job_of: dict[str, Job] = {}
        for job in jobs:
            if job["kind"] not in ("main", "continuation"):
                continue
            record = records.get(job["id"])
            for entry in job["units"]:
                key = entry["key"]
                self.job_of.setdefault(key, job)
                self.unions.setdefault(key, {})
                if record is None:
                    self.open.setdefault(key, []).append(job["id"])
                    continue
                for item in record.get("observed", ()):
                    if base_name(item["module"]) == entry["module"] and item["abi"] == job["abi"]:
                        union = self.unions[key].setdefault(item["module"], cts_results.Union())
                        union.note_failure(item["test"], item["message"])
                if record["status"] == NOT_RUN:
                    self.refused.setdefault(key, []).append(record.get("error", NOT_RUN))
                    continue
                if record["status"] != "ok":
                    self.errors.setdefault(key, []).append(f"{job['id']}: {record['status']}")
                    continue
                for module in record["modules"]:
                    if (
                        base_name(module["module"]) != entry["module"]
                        or module["abi"] != job["abi"]
                    ):
                        continue
                    union = self.unions[key].setdefault(module["module"], cts_results.Union())
                    union.add(module, job["kind"] == "main" or bool(job.get("again")))

    def settled(self, key: str, jobs: Sequence[Job], records: Records) -> bool:
        """Whether every main and continuation job of a row has a result and no
        further continuation is due."""
        if key in self.open:
            return False
        ids = {job["id"] for job in jobs}
        for job in jobs:
            if job["kind"] not in ("main", "continuation"):
                continue
            record = records.get(job["id"])
            if record is None or record["status"] != "ok" or unit_of_key(job, key) is None:
                continue
            for module in record["modules"]:
                follow = continuation(job, module)
                if (
                    follow is not None
                    and follow["units"][0]["key"] == key
                    and follow["id"] not in ids
                ):
                    return False
        return True


def unit_of_key(job: Job, key: str) -> dict[str, Any] | None:
    return next((u for u in job["units"] if u["key"] == key), None)


def candidates(
    finished: Finished, known: cts_list.KnownFailures
) -> list[tuple[str, str, str, str]]:
    """(module row, ABI, tradefed module name, test) of every failure the known
    list does not excuse."""
    return sorted(
        (key, finished.job_of[key]["abi"], module, test)
        for key, modules in finished.unions.items()
        for module, union in modules.items()
        for test in union.failed
        if (finished.job_of[key]["abi"], module, test) not in known
    )


def row_of(job: Job) -> str:
    """The module row a solo or diagnose job runs for."""
    return job["units"][0]["key"]


def rounds(jobs: Sequence[Job]) -> dict[tuple[int, str, str, str, str], Job]:
    """(round, module row, ABI, module, test) -> the solo job that runs it."""
    return {
        (job["round"], row_of(job), abi, module, test): job
        for job in jobs
        if job["kind"] == "solo"
        for abi, module, test in job["tests"]
    }


def recorded(record: Mapping[str, Any] | None, abi: str, module: str, test: str) -> str | None:
    """The outcome a job has for a test, None when it did not run it. A failure
    any attempt at the job saw is the outcome, whatever a later one showed."""
    if record is None:
        return None
    wanted = (module, abi, test)
    if any(
        (item["module"], item["abi"], item["test"]) == wanted for item in record.get("observed", ())
    ):
        return cts_results.FAIL
    if record["status"] != "ok":
        return None
    for found in record["modules"]:
        if found["module"] == module and found["abi"] == abi:
            result = found["tests"].get(test, cts_results.NOT_RUN)
            if result != cts_results.NOT_RUN:
                return result
    return None


def outcome(record: Mapping[str, Any] | None, abi: str, module: str, test: str) -> str | None:
    """ "fail" or "pass" as a solo job ran a test, None when it has no verdict on
    it: a test that was ignored or whose assumption did not hold is neither."""
    result = recorded(record, abi, module, test)
    return {cts_results.PASS: "pass", cts_results.FAIL: "fail", None: None}.get(result)


def covered(job: Job, modules: Sequence[Mapping[str, Any]]) -> bool:
    """Whether a job's report holds what the job was run for: every module of a
    main or continuation job, every test of a solo or diagnose job."""
    if "tests" in job:
        record = {"status": "ok", "modules": modules}
        return all(
            recorded(record, abi, module, test) is not None for abi, module, test in job["tests"]
        )
    reported = {(base_name(m["module"]), m["abi"]) for m in modules}
    return all((unit["module"], job["abi"]) in reported for unit in job["units"])


def alone_jobs(
    finished: Finished,
    wanted: Iterable[tuple[str, str, str, str]],
    kind: str,
    number: int,
    totals: Mapping[str, int],
) -> list[Job]:
    """Solo (or diagnose) jobs for the tests wanted, one test each unless the
    module row has many failures. A solo job runs as the row's jobs do; a
    diagnose job runs without the ahead-of-time component."""
    by_row: dict[tuple[str, str], list[tuple[str, str, str]]] = {}
    for key, abi, module, test in wanted:
        by_row.setdefault((key, abi), []).append((abi, module, test))
    jobs = []
    for (key, abi), tests in sorted(by_row.items()):
        source = finished.job_of[key]
        size = ALONE_GROUP if totals[key] > ALONE_LIMIT else 1
        for start in range(0, len(tests), size):
            group = sorted(tests)[start : start + size]
            entry = dict(unit_of_key(source, key) or {})
            entry["filters"] = []
            label = f"{kind}{number if kind == 'solo' else ''}"
            jobs.append(
                make_job(
                    f"{label}-{digest(key, group)}",
                    kind,
                    [entry],
                    abi,
                    max(10, len(group)),
                    where=source["where"],
                    camera=source["camera"],
                    own_guest=True,
                    aot=source["aot"] if kind == "solo" else False,
                    memory=source.get("memory", ""),
                    tests=[list(item) for item in group],
                    round=number,
                )
            )
    return jobs


def followups(jobs: Sequence[Job], records: Records, known: cts_list.KnownFailures) -> list[Job]:
    """The jobs the results ask for and `jobs` does not hold yet. Calling it
    again with the same results adds nothing, so a campaign that stops between
    saving a result and queueing its follow-ups resumes them."""
    have = {job["id"] for job in jobs}
    new: list[Job] = []
    for job in jobs:
        record = records.get(job["id"])
        if job["kind"] not in ("main", "continuation") or not record or record["status"] != "ok":
            continue
        for module in record["modules"]:
            follow = continuation(job, module)
            if follow is not None and follow["id"] not in have:
                have.add(follow["id"])
                new.append(follow)
    everything = [*jobs, *new]
    finished = Finished(everything, records)
    ready = {key for key in finished.unions if finished.settled(key, everything, records)}
    failures = [item for item in candidates(finished, known) if item[0] in ready]
    totals: dict[str, int] = {}
    for key, *_ in failures:
        totals[key] = totals.get(key, 0) + 1
    queued = rounds(everything)
    for number in range(1, ROUNDS + 1):
        wanted = []
        for item in failures:
            _, abi, module, test = item
            if (number, *item) in queued:
                continue
            if number > 1:
                previous = queued.get((number - 1, *item))
                if (
                    previous is None
                    or outcome(records.get(previous["id"]), abi, module, test) != "fail"
                ):
                    continue
            wanted.append(item)
        new += alone_jobs(finished, wanted, "solo", number, totals) if wanted else []
    # A confirmed failure of an ahead-of-time campaign runs once without it.
    diagnosed = {
        (row_of(job), abi, module, test)
        for job in everything
        if job["kind"] == "diagnose"
        for abi, module, test in job["tests"]
    }
    wanted = []
    for item in failures:
        _, abi, module, test = item
        last = queued.get((ROUNDS, *item))
        if (
            last is not None
            and last["aot"]
            and item not in diagnosed
            and outcome(records.get(last["id"]), abi, module, test) == "fail"
        ):
            wanted.append(item)
    if wanted:
        new += alone_jobs(finished, wanted, "diagnose", 0, totals)
    return [job for job in new if job["id"] not in {item["id"] for item in jobs}]


def shard(
    modules: Sequence[cts_list.Module], index: int, count: int
) -> tuple[cts_list.Module, ...]:
    """The rows of shard `index` (from 1) of `count`, balanced by their minutes:
    each row, the longest first, goes to the lightest shard."""
    if not 1 <= index <= count:
        raise ValueError(f"shard {index}/{count} does not exist")
    loads = [0] * count
    mine: set[str] = set()
    for module in sorted(modules, key=lambda m: (-m.minutes, m.key)):
        lightest = loads.index(min(loads))
        loads[lightest] += module.minutes
        if lightest == index - 1:
            mine.add(module.key)
    return tuple(module for module in modules if module.key in mine)
