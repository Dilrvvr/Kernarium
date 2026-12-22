# SPDX-License-Identifier: GPL-2.0-or-later
"""Tradefed results of an Android CTS campaign: what a job's report says, the
guest illegal-instruction signatures, and what the jobs together show."""

from __future__ import annotations

import re
import xml.etree.ElementTree
from collections.abc import Iterable, Mapping
from pathlib import Path
from typing import Any

# A test's outcome in a job, best first: a later job of the same module (a
# continuation) that passes a test outweighs an earlier job that did not run it.
PASS, FAIL, ASSUMPTION, IGNORED, NOT_RUN = "P", "F", "A", "I", "N"
RANK = {PASS: 4, FAIL: 3, ASSUMPTION: 2, IGNORED: 1, NOT_RUN: 0}
OUTCOMES = {
    "pass": PASS,
    "fail": FAIL,
    "ASSUMPTION_FAILURE": ASSUMPTION,
    "IGNORED": IGNORED,
}
MESSAGE_CHARACTERS = 400

# A guest illegal instruction in a crash record, a console, a log or a failure.
SIGILL = re.compile(
    r"\bSIGILL\b|\bILL_(?:ILLOPC|ILLOPN|ILLADR|ILLTRP|PRVOPC|PRVREG|COPROC|BADSTK)\b"
    r"|illegal instruction|undefined instruction|signal 4 \(",
    re.IGNORECASE,
)


def illegal_instructions(text: str) -> list[str]:
    return [line.strip()[:300] for line in text.splitlines() if SIGILL.search(line)]


def signals_of(path: Path) -> list[str]:
    """The illegal instructions in the text of a file that may be cut off or not
    be what it says it is: each with what surrounds it, whatever the lines are."""
    try:
        text = path.read_bytes().decode("utf-8", "replace")
    except OSError:
        return []
    return [
        " ".join(text[max(found.start() - 100, 0) : found.end() + 100].split())
        for found in SIGILL.finditer(text)
    ]


class BrokenReport(ValueError):
    """A report that breaks off; `modules` holds what it showed before, none of
    them finished."""

    def __init__(self, modules: list[dict[str, Any]]) -> None:
        super().__init__("the report breaks off")
        self.modules = modules


def report_attributes(path: Path) -> dict[str, str]:
    """The attributes of a report's root, among them when tradefed started the
    run (`start`, in ms) and its command line (`command_line_args`)."""
    with open(path, "rb") as file:
        for _, element in xml.etree.ElementTree.iterparse(file, events=("start",)):
            return dict(element.attrib)
    return {}


def parse_report(path: Path) -> list[dict[str, Any]]:
    """The modules of a tradefed test_result.xml: name (with its parameter),
    ABI, whether it finished and, if not, why, the number of tests it announced,
    each test's outcome with the message of a failure, and the
    illegal-instruction lines of its failures. None finished when the summary
    does not count as done exactly the modules the report says are."""
    modules: list[dict[str, Any]] = []
    try:
        summary = read_modules(path, modules)
    except SyntaxError:
        for module in modules:
            module["done"] = False
            module["reason"] = "the report breaks off"
        raise BrokenReport(modules) from None
    counted = (str(sum(m["done"] for m in modules)), str(len(modules)))
    if summary != counted:
        for module in modules:
            module["done"] = False
            module["reason"] = module["reason"] or "the report's summary does not match its modules"
    return modules


def read_modules(path: Path, modules: list[dict[str, Any]]) -> tuple[str | None, str | None] | None:
    """Fills `modules` from a report as far as it reads, and returns what its
    summary counts."""
    current: dict[str, Any] | None = None
    summary = None
    case = ""
    with open(path, "rb") as file:
        for event, element in xml.etree.ElementTree.iterparse(file, events=("start", "end")):
            if event == "start" and element.tag == "Summary":
                summary = (element.get("modules_done"), element.get("modules_total"))
            elif event == "start" and element.tag == "Module":
                current = {
                    "module": element.get("name", ""),
                    "abi": element.get("abi", ""),
                    "done": element.get("done") == "true",
                    "reason": "",
                    "total": int(element.get("total_tests") or 0),
                    "runtime_ms": int(element.get("runtime") or 0),
                    "tests": {},
                    "messages": {},
                    "sigill": [],
                }
                modules.append(current)
            elif event == "end" and element.tag == "Reason" and current is not None:
                message = element.get("message") or ""
                current["reason"] = shortened(message)
                current["sigill"] += illegal_instructions(message)
            elif event == "start" and element.tag == "TestCase":
                case = element.get("name", "")
            # Test by test, so that a report that breaks off keeps every test
            # before the break.
            elif event == "end" and element.tag == "Test" and current is not None:
                name = f"{case}#{element.get('name', '')}"
                outcome = OUTCOMES.get(element.get("result", ""), NOT_RUN)
                # A test reported twice that failed once has failed.
                if current["tests"].get(name) != FAIL:
                    current["tests"][name] = outcome
                if outcome == FAIL:
                    failure = element.find("Failure")
                    message = "" if failure is None else failure.get("message") or ""
                    trace = "" if failure is None else failure.findtext("StackTrace") or ""
                    current["messages"][name] = shortened(message)
                    current["sigill"] += [
                        f"{name}: {line}" for line in illegal_instructions(f"{message}\n{trace}")
                    ]
                element.clear()
    return summary


def shortened(message: str) -> str:
    return " ".join(message.split())[:MESSAGE_CHARACTERS]


def not_run(module: Mapping[str, Any]) -> list[str]:
    """The tests of one job's module that another job still has to run: those
    tradefed skipped. A test that failed, the one that ended its process
    included, has run."""
    return [name for name, outcome in module["tests"].items() if outcome == NOT_RUN]


def failures(modules: Iterable[Mapping[str, Any]]) -> list[dict[str, str]]:
    """Every failure the reports of one attempt at a job show."""
    return [
        {
            "module": module["module"],
            "abi": module["abi"],
            "test": name,
            "message": module.get("messages", {}).get(name, ""),
        }
        for module in modules
        for name, outcome in module["tests"].items()
        if outcome == FAIL
    ]


class Union:
    """What the jobs of one module together show."""

    def __init__(self) -> None:
        self.tests: dict[str, str] = {}
        self.failed: dict[str, str] = {}
        # Those an attempt that is not counted saw fail.
        self.observed: set[str] = set()
        self.total = 0
        # Whether a job's report has said the module finished, and why one that
        # did not say so said it did not.
        self.finished = False
        self.reason = ""

    def add(self, module: Mapping[str, Any], counts_total: bool) -> None:
        for name, outcome in module["tests"].items():
            if RANK[outcome] >= RANK[self.tests.get(name, NOT_RUN)]:
                self.tests[name] = outcome
            if outcome == FAIL:
                self.failed[name] = module["messages"].get(name, "")
        # A continuation announces only the classes it was asked for.
        if counts_total:
            self.total = max(self.total, module["total"])
        if module["done"]:
            self.finished = True
        else:
            self.reason = module.get("reason") or "not reported finished"

    def note_failure(self, name: str, message: str) -> None:
        """A failure an attempt saw: it stays one, and says nothing of what ran."""
        self.failed.setdefault(name, message)
        self.observed.add(name)
        self.reason = self.reason or "no report of it is counted"

    def merge(self, other: Union) -> None:
        for name, outcome in other.tests.items():
            if RANK[outcome] >= RANK[self.tests.get(name, NOT_RUN)]:
                self.tests[name] = outcome
        self.failed.update(other.failed)
        self.observed |= other.observed
        self.total = max(self.total, other.total)
        self.finished = self.finished or other.finished
        self.reason = other.reason or self.reason

    def count(self, outcome: str) -> int:
        return sum(1 for value in self.tests.values() if value == outcome)

    def tally(self, outcome: str) -> int:
        """`count` as a report states it: a test an attempt saw fail and a later
        one ran has failed, so a campaign that was cut off counts as one that
        ran through."""
        return sum(
            (FAIL if name in self.observed and value != NOT_RUN else value) == outcome
            for name, value in self.tests.items()
        )

    @property
    def complete(self) -> bool:
        # A parameter variant can hold no test: tradefed finishes it with none.
        empty = not (self.total or self.tests or self.failed)
        return (
            self.finished
            and (empty or bool(self.total))
            and self.count(NOT_RUN) == 0
            and len(self.tests) >= self.total
        )
