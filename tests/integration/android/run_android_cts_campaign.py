#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the Android CTS campaign an Andarium release is qualified with.

cts/modules.tsv lists the modules, in run order, with the place each runs: a
guest on a Mac, or a test device for the hardware it needs. This runner carries
the Mac modules; a module that belongs on a device is reported NOT RUN and is
never run on a Mac instead. The release is booted on --guests N guests at once,
each on a fresh instance with the ahead-of-time component a product runs it
with, and tradefed runs one job per guest. A failure that
cts/known-failures.tsv does not excuse runs alone twice before it counts, and
any guest illegal instruction stops the campaign (cts/cts_verdict.py).

--output is the campaign folder. It holds every job and result: the same
command resumes a campaign that stopped, and refuses one whose release,
launcher, suite or settings differ. --place restricts it to the modules of one
place. --shard K/N runs one of N balanced shares (K,K.../N several, for a host
with more guests), each in its own folder on any host, and --merge DIR... gives
the one verdict of several folders. The exit status is 0 for PASS, 1 for FAIL, 3 for INCOMPLETE
and 2 for a usage error.

It needs the macos-android17 launcher built with the release's ahead-of-time
component, an installed release, adb, a JDK (--java-home or JAVA_HOME) and the
Android CTS package the module list names (--cts or
UML_ANDROID_CTS_DIRECTORY), which the repository does not distribute. A module
with local media reads it below --media (UML_ANDROID_CTS_MEDIA). A guest
wrapper (--guest-wrapper or UML_ANDROID_CTS_GUEST_WRAPPER) is a command run as
`WRAPPER... LABEL COMMAND...` around each guest; without one the guest starts
directly, on the ports from --port-base.

usage: run_android_cts_campaign.py --output DIR --cts DIR [--release DIR] [--guests N]
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import shlex
import signal
import subprocess
import sys
import threading
import time
from collections.abc import Callable, Sequence
from typing import Any

HERE = pathlib.Path(__file__).resolve().parent
REPOSITORY = HERE.parents[2]
# Standalone runners must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True
sys.path.insert(0, str(HERE / "cts"))
sys.path.insert(0, str(REPOSITORY / "tests/integration/support"))
import android_test_launcher  # noqa: E402
import cts_guest  # noqa: E402
import cts_list  # noqa: E402
import cts_plan  # noqa: E402
import cts_results  # noqa: E402
import cts_tradefed  # noqa: E402
import cts_verdict  # noqa: E402
import slot_ports  # noqa: E402

boot_android = android_test_launcher.boot_android
android_instance = boot_android.android_instance
SCHEMA = 1
PLATFORM = "macos"
# The place whose jobs this runner's guests carry.
PLACE = "mac"
# An infrastructure failure (no result, a lost guest, no boot) is tried this
# often; a campaign stops after this many guests in a row that did not come up.
ATTEMPTS = 2
BOOT_FAILURES = 3
# Guest start and end around a job, for the dry run's estimate.
BOOT_MINUTES = 6
# Two ports a guest, below the slot ports that private adb servers use.
MAXIMUM_GUESTS = slot_ports.PRIVATE_SERVER_FLOOR // 2
# The settings that must not change between the runs of one folder, and those
# that must not differ between the folders of one verdict.
SAME_RUN = (
    "platform",
    "release_id",
    "release_manifest_sha256",
    "emulator_sha256",
    "cts_build",
    "cts_tradefed_sha256",
    "aot",
    "cpus",
    "memory",
    "set",
    "modules",
)
SAME_VERDICT = ("release_id", "release_manifest_sha256", "cts_build", "cts_tradefed_sha256", "aot")
EXIT = {cts_verdict.PASS: 0, cts_verdict.FAIL: 1, cts_verdict.INCOMPLETE: 3}


class CampaignError(Exception):
    """The campaign cannot start or resume as asked."""


def digest_file(path: pathlib.Path) -> str:
    found = hashlib.sha256()
    with open(path, "rb") as file:
        while chunk := file.read(1 << 20):
            found.update(chunk)
    return found.hexdigest()


def write_json(path: pathlib.Path, value: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(path.name + ".new")
    temporary.write_text(json.dumps(value, indent=1) + "\n")
    os.replace(temporary, path)


def check_suite(cts: pathlib.Path, suite: cts_list.Suite) -> None:
    """The package at `cts` is the one the module list is for."""
    try:
        build = (cts / "tools/version.txt").read_text().strip()
        found = digest_file(cts / "tools/tradefed.jar")
    except OSError as error:
        raise CampaignError(f"no Android CTS package at --cts: {error}") from error
    if build != suite.build or found != suite.tradefed_sha256:
        raise CampaignError(
            f"--cts holds build {build} (tradefed {found[:12]}), and the module list is for {suite.name}, "
            f"build {suite.build} (tradefed {suite.tradefed_sha256[:12]})"
        )


class Campaign:
    """A campaign folder: its jobs, their results and the followups they ask for."""

    def __init__(
        self,
        directory: pathlib.Path,
        identity: dict[str, Any],
        modules: Sequence[cts_list.Module],
        known: cts_list.KnownFailures,
    ) -> None:
        self.directory, self.identity, self.modules, self.known = (
            directory,
            identity,
            modules,
            known,
        )
        self.lock = threading.Condition()
        self.running: set[str] = set()
        self.stop = threading.Event()
        self.boot_failures = 0
        self.results: dict[str, dict[str, Any]] = {}
        stored = directory / "campaign.json"
        if stored.is_file():
            state = json.loads(stored.read_text())
            differs = [
                k
                for k in SAME_RUN
                if state.get("schema") != SCHEMA or state["identity"].get(k) != identity[k]
            ]
            if differs:
                raise CampaignError(
                    f"this folder holds a campaign with another {', '.join(differs)}; give a new --output"
                )
            self.jobs: list[cts_plan.Job] = state["jobs"]
            for job in self.jobs:
                path = self.result_path(job["id"])
                if path.is_file():
                    self.results[job["id"]] = json.loads(path.read_text())
        else:
            self.jobs = cts_plan.plan_main(modules, identity["aot"])
            directory.mkdir(parents=True, exist_ok=True)
            self.save_jobs()
        if any(e["final"] and e["final"]["sigill"] for e in self.results.values()):
            self.note("this folder holds a guest illegal instruction; no job runs")
            self.stop.set()
        self.queue_followups()

    def result_path(self, identifier: str) -> pathlib.Path:
        return self.directory / "results" / f"{identifier}.json"

    def save_jobs(self) -> None:
        write_json(
            self.directory / "campaign.json",
            {"schema": SCHEMA, "identity": self.identity, "jobs": self.jobs},
        )

    @property
    def records(self) -> dict[str, Any]:
        return {name: entry["final"] for name, entry in self.results.items() if entry["final"]}

    def queue_followups(self) -> None:
        new = cts_plan.followups(self.jobs, self.records, self.known)
        if new:
            self.jobs += new
            self.save_jobs()

    def retry_errors(self) -> None:
        for name, entry in self.results.items():
            if entry["final"] and entry["final"]["status"] != "ok" and not entry["final"]["sigill"]:
                entry["attempts"], entry["final"] = [], None
                write_json(self.result_path(name), entry)

    def attempts(self, identifier: str) -> int:
        return len(self.results.get(identifier, {}).get("attempts", ()))

    def claim(self, release: Callable[[], None] = lambda: None) -> cts_plan.Job | None:
        """The next job for a guest of this runner, waiting while a running job
        may still add one; None when there is nothing left to do. `release` gives
        the caller's guest back before the first wait."""
        released = False
        while True:
            with self.lock:
                if self.stop.is_set():
                    return None
                for job in self.jobs:
                    final = self.results.get(job["id"], {}).get("final")
                    if job["where"] == PLACE and job["id"] not in self.running and not final:
                        self.running.add(job["id"])
                        return job
                if not self.running:
                    return None
                if released:
                    self.lock.wait(10)
                    continue
            # Outside the lock: ending a guest takes a while.
            release()
            released = True

    def add_sigill(self, identifier: str, lines: Sequence[str]) -> None:
        """Lines a guest showed after its last job's result was stored."""
        with self.lock:
            entry = self.results.setdefault(identifier, {"attempts": [], "final": None})
            final = entry["final"] or {"status": "sigill", "modules": [], "sigill": []}
            entry["final"] = {**final, "sigill": list(dict.fromkeys([*final["sigill"], *lines]))}
            write_json(self.result_path(identifier), entry)
            self.note(f"{identifier}: GUEST ILLEGAL INSTRUCTION; the campaign stops")
            self.stop.set()
            self.write_report()

    def finish(self, job: cts_plan.Job, attempt: dict[str, Any]) -> None:
        with self.lock:
            self.running.discard(job["id"])
            # An interrupted run is not an attempt.
            if attempt["status"] != "interrupted" or attempt["sigill"]:
                entry = self.results.setdefault(job["id"], {"attempts": [], "final": None})
                entry["attempts"].append(attempt)
                if (
                    attempt["status"] == "ok"
                    or attempt["sigill"]
                    or len(entry["attempts"]) >= ATTEMPTS
                ):
                    seen = [line for item in entry["attempts"] for line in item["sigill"]]
                    entry["final"] = {**attempt, "sigill": list(dict.fromkeys(seen))}
                write_json(self.result_path(job["id"]), entry)
                if attempt["sigill"]:
                    self.note(f"{job['id']}: GUEST ILLEGAL INSTRUCTION; the campaign stops")
                    self.stop.set()
                if entry["final"]:
                    self.queue_followups()
            self.write_report()
            self.lock.notify_all()

    def note(self, text: str) -> None:
        line = f"{time.strftime('%m-%d %H:%M:%S')} {text}"
        print(line, flush=True)
        with open(self.directory / "campaign.log", "a") as log:
            log.write(line + "\n")

    def evaluate(self) -> dict[str, Any]:
        return cts_verdict.evaluate(
            self.modules, [(self.identity["platform"], self.jobs, self.records)], self.known
        )

    def write_report(self) -> dict[str, Any]:
        result = self.evaluate()
        return write_verdict(self.directory, result, [self.identity])


def inputs_of(identities: Sequence[dict[str, Any]]) -> dict[str, str]:
    first = identities[0]
    return {
        "release": f"{first['release_id']} (manifest {first['release_manifest_sha256'][:12]})",
        "suite": f"{first['suite']}, build {first['cts_build']}",
        "ahead-of-time component": "on" if first["aot"] else "OFF (not as a product runs it)",
        "modules": f"{first['set']} set"
        + (", restricted (--module, --place or --shard)" if first["restricted"] else ""),
        "launchers": ", ".join(sorted({i["emulator_sha256"][:12] for i in identities})),
        "guests": ", ".join(
            sorted({f"{i['platform']} {i['cpus']} vCPUs {i['memory']}" for i in identities})
        ),
    }


def write_verdict(
    directory: pathlib.Path, result: dict[str, Any], identities: Sequence[dict[str, Any]]
) -> dict[str, Any]:
    """Saves report.md and result.json. A verdict qualifies a release only when
    it covers the whole release set with the ahead-of-time component."""
    first = identities[0]
    result["inputs"] = inputs_of(identities)
    result["release_qualifying"] = (
        result["verdict"] == cts_verdict.PASS
        and first["set"] == "release"
        and not first["restricted"]
        and first["aot"]
    )
    result["inputs"]["qualifies a release"] = "yes" if result["release_qualifying"] else "no"
    write_json(directory / "result.json", result)
    (directory / "report.md").write_text(cts_verdict.render(result))
    return result


class Worker(threading.Thread):
    """One guest at a time, running the campaign's jobs."""

    def __init__(
        self,
        campaign: Campaign,
        number: int,
        spec: cts_guest.GuestSpec,
        options: argparse.Namespace,
        tools: tuple[pathlib.Path, pathlib.Path],
    ) -> None:
        super().__init__(name=f"w{number}")
        self.campaign, self.spec, self.options = campaign, spec, options
        self.guest: cts_guest.Guest | None = None
        # The guest being started, and the job the current guest ran last.
        self.starting: cts_guest.Guest | None = None
        self.last_job = ""
        self.used = 0
        self.sessions = 0
        self.environment = cts_tradefed.environment(
            campaign.directory, self.name, tools[0], tools[1], options.java_home
        )

    def stop_guest(self) -> None:
        guest = self.guest
        if guest is None:
            return
        guest.stop()
        self.guest = None
        seen = len(guest.sigill)
        guest.scan_console()
        if guest.sigill[seen:] and self.last_job:
            self.campaign.add_sigill(self.last_job, guest.sigill[seen:])

    def guest_for(self, job: cts_plan.Job) -> cts_guest.Guest:
        guest = self.guest
        limit = 60 * self.options.session_minutes
        if guest is not None and (
            not guest.alive()
            or guest.aot != job["aot"]
            or (job["own_guest"] and self.used)
            or time.monotonic() - guest.started > limit
        ):
            self.stop_guest()
        if self.guest is None:
            directory = (
                self.campaign.directory / "sessions" / f"{self.name}-{os.getpid()}-{self.sessions}"
            )
            self.sessions += 1
            guest = cts_guest.Guest(self.spec, directory, job["aot"], self.campaign.note)
            self.campaign.note(f"{self.name}: starting a guest ({directory.name})")
            self.starting = guest
            guest.start(self.campaign.stop)
            self.guest, self.used = guest, 0
        return self.guest

    def attempt(self, job: cts_plan.Job) -> dict[str, Any]:
        self.starting = None
        try:
            guest = self.guest_for(job)
        except (cts_guest.GuestError, OSError, subprocess.SubprocessError) as error:
            status = "interrupted" if self.campaign.stop.is_set() else "boot-failed"
            self.campaign.note(f"{self.name}: {status}: {error}")
            if status == "boot-failed":
                self.campaign.boot_failures += 1
                if self.campaign.boot_failures >= BOOT_FAILURES:
                    self.campaign.note(
                        f"{BOOT_FAILURES} guests in a row did not come up; the campaign stops"
                    )
                    self.campaign.stop.set()
            sigill = self.starting.sigill[:50] if self.starting else []
            return {"status": status, "modules": [], "sigill": sigill, "error": str(error)}
        self.campaign.boot_failures = 0
        self.used += 1
        number = self.campaign.attempts(job["id"]) + 1
        directory = self.campaign.directory / "runs" / job["id"] / f"attempt-{number}"
        directory.mkdir(parents=True, exist_ok=True)
        self.last_job = job["id"]
        crashes = directory / "crash.txt"
        # What the guest did while it booted, or since its last job.
        guest.scan_console()
        guest.collect_crashes(crashes)
        if guest.sigill:
            return {
                "status": "sigill",
                "modules": [],
                "sigill": guest.sigill[:50],
                "guest": guest.directory.name,
            }
        guest.shell("logcat -b all -c")
        started = time.monotonic()
        self.campaign.note(f"{self.name}: {job['id']} attempt {number}")

        def power_off() -> None:
            guest.collect_crashes(crashes)
            guest.stop()

        try:
            status = cts_tradefed.run(
                job,
                directory,
                cts=self.options.cts,
                serial=guest.serial,
                media=self.options.media,
                env=self.environment,
                guest_alive=guest.alive,
                power_off=power_off,
                stop=self.campaign.stop,
                note=self.campaign.note,
            )
            modules = cts_tradefed.collect(directory / "tradefed.log", directory)
        except (OSError, ValueError, SyntaxError) as error:
            status, modules = "runner-error", []
            self.campaign.note(f"{self.name}: {job['id']}: {error}")
        if guest.alive():
            guest.collect_crashes(crashes)
        (directory / "console.log").write_text(guest.scan_console())
        sigill = list(guest.sigill)
        log = directory / "tradefed.log"
        if log.is_file():
            sigill += cts_results.illegal_instructions(log.read_text(errors="replace"))
        for module in modules:
            sigill += [f"{module['module']} {line}" for line in module["sigill"]]
        if status == cts_tradefed.UNCLEAN:
            for module in modules:
                module["done"] = False
                module["reason"] = module["reason"] or "tradefed ended with an error"
            status = "ok"
        if status == "ok" and not cts_plan.covered(job, modules):
            status = "no-result"
        self.campaign.note(
            f"{self.name}: {job['id']}: {status}, {int(time.monotonic() - started)} s"
        )
        return {
            "status": status,
            "modules": modules,
            "sigill": sigill[:50],
            "seconds": int(time.monotonic() - started),
            "guest": guest.directory.name,
        }

    def run(self) -> None:
        try:
            while (job := self.campaign.claim(self.stop_guest)) is not None:
                attempt = {"status": "runner-error", "modules": [], "sigill": []}
                try:
                    attempt = self.attempt(job)
                finally:
                    self.campaign.finish(job, attempt)
                    if job["own_guest"] or attempt["status"] != "ok":
                        self.stop_guest()
        finally:
            self.stop_guest()


def shard_option(value: str) -> tuple[tuple[int, ...], int]:
    """K/N, or K,K.../N for several shares at once."""
    shares, slash, count = value.partition("/")
    indices = shares.split(",")
    if not slash or not all(word.isdigit() for word in (count, *indices)):
        raise argparse.ArgumentTypeError("a shard is K[,K...]/N")
    chosen = tuple(sorted({int(word) for word in indices}))
    if not 1 <= chosen[0] <= chosen[-1] <= int(count):
        raise argparse.ArgumentTypeError("a shard is K[,K...]/N with 1 <= K <= N")
    return chosen, int(count)


def parse_arguments(arguments: Sequence[str] | None = None) -> argparse.Namespace:
    env = os.environ
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("--output", type=pathlib.Path, help="the campaign folder")
    parser.add_argument(
        "--release", type=pathlib.Path, help="installed Android release (default: accepted)"
    )
    parser.add_argument("--emulator", type=pathlib.Path, default=boot_android.DEFAULT_EMULATOR)
    parser.add_argument("--adb", default="adb")
    parser.add_argument("--java-home", type=pathlib.Path, default=env.get("JAVA_HOME") or None)
    parser.add_argument(
        "--cts",
        type=pathlib.Path,
        default=env.get("UML_ANDROID_CTS_DIRECTORY") or None,
        help="the Android CTS package (the directory that holds tools and testcases)",
    )
    parser.add_argument(
        "--media", type=pathlib.Path, default=env.get("UML_ANDROID_CTS_MEDIA") or None
    )
    parser.add_argument("--set", choices=("release", *cts_list.SETS, "all"), default="release")
    parser.add_argument(
        "--module", action="append", default=[], help="only this module (repeatable)"
    )
    parser.add_argument(
        "--place", choices=cts_list.PLACES, help="only the modules of one place (not qualifying)"
    )
    parser.add_argument(
        "--shard",
        type=shard_option,
        help="K/N: the K-th of N balanced shares of the chosen modules; K,K.../N for several",
    )
    parser.add_argument("--guests", type=int, default=1, help="guests at once on this host")
    parser.add_argument("--cpus", type=int, default=10, help="vCPUs of each guest")
    parser.add_argument("--memory", default="8G", help="memory of each guest")
    parser.add_argument("--guest-wrapper", default=env.get("UML_ANDROID_CTS_GUEST_WRAPPER", ""))
    parser.add_argument(
        "--label", default="android-cts", help="the guests' labels are this and a number"
    )
    parser.add_argument(
        "--slot-wait-minutes", type=int, default=720, help="how long a wrapper may queue"
    )
    parser.add_argument(
        "--max-load", type=float, help="start no guest while the 5-minute load is above this"
    )
    parser.add_argument(
        "--session-minutes",
        type=int,
        default=180,
        help="restart a guest after this long, so a wrapper's capacity is given back",
    )
    parser.add_argument(
        "--port-base", type=int, default=16700, help="adb and VNC ports without a slot"
    )
    parser.add_argument(
        "--without-aot", action="store_true", help="no ahead-of-time component (not qualifying)"
    )
    parser.add_argument(
        "--retry-errors", action="store_true", help="run again the jobs that ended in an error"
    )
    parser.add_argument("--dry-run", action="store_true", help="print the plan and change nothing")
    parser.add_argument(
        "--report", action="store_true", help="write the report of --output and run nothing"
    )
    parser.add_argument(
        "--merge", type=pathlib.Path, nargs="+", help="the one verdict of these campaign folders"
    )
    options = parser.parse_args(arguments)
    if not options.dry_run and options.output is None:
        parser.error("--output is required")
    if not 1 <= options.guests <= MAXIMUM_GUESTS or options.cpus < 1:
        parser.error(f"--guests is 1..{MAXIMUM_GUESTS} and --cpus is positive")
    return options


def chosen_modules(
    options: argparse.Namespace, suite: cts_list.Suite
) -> tuple[cts_list.Module, ...]:
    modules = cts_list.select(suite.modules, options.set, options.module)
    if options.place:
        modules = tuple(m for m in modules if m.where == options.place)
    if options.shard:
        indices, count = options.shard
        mine = {m.key for k in indices for m in cts_plan.shard(modules, k, count)}
        modules = tuple(m for m in modules if m.key in mine)
    return modules


def identity_of(
    options: argparse.Namespace,
    suite: cts_list.Suite,
    modules: Sequence[cts_list.Module],
    release: pathlib.Path,
) -> dict[str, Any]:
    emulator = boot_android.resolve_executable(options.emulator)
    return {
        "platform": PLATFORM,
        "release_id": android_instance.read_release(release).release_id,
        "release_manifest_sha256": digest_file(release / "release-manifest.json"),
        "emulator_sha256": digest_file(emulator),
        "suite": suite.name,
        "cts_build": suite.build,
        "cts_tradefed_sha256": suite.tradefed_sha256,
        "aot": not options.without_aot,
        "cpus": options.cpus,
        "memory": options.memory,
        "set": options.set,
        "restricted": bool(options.module or options.shard or options.place),
        "modules": [module.key for module in modules],
    }


def wall_minutes(jobs: Sequence[cts_plan.Job], guests: int) -> float:
    """The wall time of the planned jobs on `guests` guests, each taking the next
    job in list order as it falls free; reruns are not in it."""
    free = [0.0] * guests
    for job in jobs:
        first = free.index(min(free))
        free[first] += job["minutes"] + BOOT_MINUTES * job["own_guest"]
    return max(free) + BOOT_MINUTES


def describe_plan(options: argparse.Namespace, suite: cts_list.Suite, release: str) -> str:
    modules = chosen_modules(options, suite)
    jobs = cts_plan.plan_main(modules, not options.without_aot)
    lines = [
        f"release {release}",
        f"suite {suite.name}, build {suite.build}",
        f"{len(modules)} module rows in {len(jobs)} jobs, ahead-of-time component "
        f"{'off' if options.without_aot else 'on'}",
    ]
    for job in jobs:
        names = ", ".join(unit["key"] for unit in job["units"])
        own = " own-guest" if job["own_guest"] else ""
        lines.append(f"  {job['where']:13} {job['id']}: {names} ({job['minutes']} min{own})")
    for place in sorted({job["where"] for job in jobs}):
        here = [job for job in jobs if job["where"] == place]
        total = sum(job["minutes"] for job in here)
        lines.append(f"{place}: {len(here)} jobs, {total} measured guest minutes")
    mine = [job for job in jobs if job["where"] == PLACE]
    if mine:
        wall = wall_minutes(mine, options.guests)
        lines.append(f"on {options.guests} guest(s): about {wall / 60:.1f} h before reruns")
    if len(mine) != len(jobs):
        lines.append("device modules are not run by this runner: they are reported NOT RUN")
    return "\n".join(lines)


def merge(options: argparse.Namespace, suite: cts_list.Suite, known: cts_list.KnownFailures) -> int:
    identities, folders = [], []
    platforms = {module.key: cts_verdict.PLATFORMS[module.where] for module in suite.modules}
    ran: dict[str, str] = {}
    for directory in options.merge:
        state = json.loads((directory / "campaign.json").read_text())
        identity = state["identity"]
        if identities:
            differs = [k for k in SAME_VERDICT if identity[k] != identities[0][k]]
            if differs:
                raise CampaignError(f"{directory.name} differs in {', '.join(differs)}")
        records = {}
        for job in state["jobs"]:
            path = directory / "results" / f"{job['id']}.json"
            if path.is_file() and (final := json.loads(path.read_text())["final"]):
                records[job["id"]] = final
        # A row counts once: two folders' halves of it must not make one whole.
        for key in identity["modules"]:
            if platforms.get(key) != identity["platform"]:
                continue
            if key in ran:
                raise CampaignError(f"{ran[key]} and {directory.name} both ran {key}")
            ran[key] = directory.name
        identities.append(identity)
        folders.append((identity["platform"], state["jobs"], records))
    # A verdict over folders covers the whole set, so a missing share shows.
    modules = cts_list.select(suite.modules, options.set, options.module)
    if options.place:
        modules = tuple(m for m in modules if m.where == options.place)
    first = {
        **identities[0],
        "set": options.set,
        "restricted": bool(options.module or options.place),
    }
    result = write_verdict(
        options.output, cts_verdict.evaluate(modules, folders, known), [first, *identities[1:]]
    )
    print(f"{result['verdict']}: {options.output / 'report.md'}")
    return EXIT[result["verdict"]]


def run_campaign(
    options: argparse.Namespace, suite: cts_list.Suite, known: cts_list.KnownFailures
) -> int:
    release = boot_android.release_path(options.release)
    modules = chosen_modules(options, suite)
    identity = identity_of(options, suite, modules, release)
    campaign = Campaign(options.output.resolve(), identity, modules, known)
    if options.report:
        result = campaign.write_report()
        print(f"{result['verdict']}: {campaign.directory / 'report.md'}")
        return EXIT[result["verdict"]]
    if options.retry_errors:
        campaign.retry_errors()
    if options.cts is None or options.java_home is None:
        raise CampaignError(
            "--cts and --java-home (or UML_ANDROID_CTS_DIRECTORY and JAVA_HOME) are required"
        )
    options.cts = options.cts.resolve()
    options.media = options.media.resolve() if options.media else None
    check_suite(options.cts, suite)
    if not (options.java_home / "bin/java").is_file():
        raise CampaignError("no java below --java-home")
    missing = sorted(
        {
            m.media
            for m in modules
            if m.media
            and m.where == PLACE
            and (options.media is None or not (options.media / m.media).is_dir())
        }
    )
    if missing:
        raise CampaignError(f"missing local media below --media: {', '.join(missing)}")
    adb = str(boot_android.resolve_executable(options.adb, sdk_fallback=True))
    tools = cts_tradefed.install_tools(campaign.directory, adb, options.cts)
    emulator = boot_android.resolve_executable(options.emulator)

    def interrupt(signum: int, _frame: object) -> None:
        campaign.stop.set()

    signal.signal(signal.SIGINT, interrupt)
    signal.signal(signal.SIGTERM, interrupt)
    signal.signal(signal.SIGHUP, interrupt)
    wrapper = tuple(shlex.split(options.guest_wrapper))
    workers = []
    for number in range(1, options.guests + 1):
        # A wrapper gives each guest a slot of its own; without one the guests
        # share the runner's slot, a pair of ports each. A guest whose pair is
        # taken moves on by the stride, past the pairs of the others.
        spec = cts_guest.GuestSpec(
            release=release,
            release_id=identity["release_id"],
            emulator=emulator,
            adb=adb,
            cpus=options.cpus,
            memory=options.memory,
            wrapper=wrapper,
            label=f"{options.label}-{number}",
            port_offset=0 if wrapper else 2 * (number - 1),
            fallback_port=options.port_base + 2 * (number - 1),
            port_stride=2 if wrapper else 2 * options.guests,
            slot_wait_seconds=60 * options.slot_wait_minutes,
            max_load=options.max_load,
        )
        workers.append(Worker(campaign, number, spec, options, tools))
    for worker in workers:
        worker.start()
    # The main thread stays free for signals.
    while any(worker.is_alive() for worker in workers):
        time.sleep(1)
    result = campaign.write_report()
    campaign.note(f"{result['verdict']}: {'; '.join(result['reasons']) or 'no failure'}")
    return EXIT[result["verdict"]]


def main(arguments: Sequence[str] | None = None) -> int:
    options = parse_arguments(arguments)
    try:
        suite = cts_list.load_modules()
        known = cts_list.load_known()
        if options.dry_run:
            try:
                release = boot_android.release_path(options.release).name
            except boot_android.LauncherError:
                release = f"{boot_android.accepted_directory()} (not installed here)"
            print(describe_plan(options, suite, release))
            if options.cts is not None:
                check_suite(options.cts, suite)
            return 0
        if options.merge:
            return merge(options, suite, known)
        return run_campaign(options, suite, known)
    except (
        CampaignError,
        cts_list.ListError,
        boot_android.LauncherError,
        android_instance.InstanceError,
    ) as error:
        print(f"run_android_cts_campaign.py: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
