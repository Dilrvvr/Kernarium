#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the Android CTS campaign an Andarium release is qualified with.

cts/modules.tsv lists the modules, in run order, with the place each runs: a
guest on a Mac, or a test device for the hardware it needs. A run carries the
modules of one place: the Mac's, or with --place device:camera the device's; a
module of the other place is reported NOT RUN and is never run in the wrong
place instead. On a Mac the release is booted on --guests N guests at once, each
on a fresh instance with the ahead-of-time component a product runs it with, and
tradefed runs one job per guest. On the device (--device, --device-app) one test
guest at a time runs on the installed Andarium build, under the device lease and
the device's thermal budget (cts/cts_device.py); a row the device cannot take is
NOT RUN, with the reason. Before each job that needs a live camera the device
worker measures what every lens sees (cts/cts_scene.py): a dark or covered lens
at the first of these looks ends the run before any camera test, unless
--allow-dark-scene, and the report names every later one. A failure that
cts/known-failures.tsv does not excuse runs alone twice before it counts, and
any guest illegal instruction stops the campaign (cts/cts_verdict.py).

--output is the campaign folder. It holds every job and result: the same
command resumes a campaign that stopped, and refuses one whose release,
launcher, suite, settings or evidence version differ. One process holds the
folder at a time. An attempt is recorded before its guest and tradefed run, so
that a resume first counts what an attempt that was cut off saw, and it stops
while the tradefed of one still runs. --place restricts it to the modules of one
place (a Mac folder and a device folder, one each, give the release verdict).
--shard K/N runs one of N balanced shares (K,K.../N several, for a host with
more guests), each in its own folder on any host, and --merge DIR... gives the
one verdict of several folders. The exit status is 0 for PASS, 1 for FAIL, 3 for INCOMPLETE
and 2 for a usage error.

It needs the macos-android17 launcher built with the release's ahead-of-time
component, an installed release, adb, a JDK (--java-home or JAVA_HOME) and the
Android CTS package the module list names (--cts or
UML_ANDROID_CTS_DIRECTORY), which the repository does not distribute. A module
with local media reads it below --media (UML_ANDROID_CTS_MEDIA). A guest
wrapper (--guest-wrapper or UML_ANDROID_CTS_GUEST_WRAPPER) is a command run as
`WRAPPER... LABEL COMMAND...` around each guest; without one the guest starts
directly, on the ports from --port-base. A device run takes its device from
--device (UML_ANDROID_CTS_DEVICE) and the Andarium build to install from
--device-app, and its lease and thermal commands from --device-lease and
--device-thermal, without which it does not run.

usage: run_android_cts_campaign.py --output DIR --cts DIR [--release DIR] [--guests N]
"""

from __future__ import annotations

import argparse
import contextlib
import dataclasses
import fcntl
import functools
import hashlib
import itertools
import json
import os
import pathlib
import re
import shlex
import shutil
import signal
import subprocess
import sys
import threading
import time
from collections.abc import Callable, Iterator, Sequence
from typing import Any

HERE = pathlib.Path(__file__).resolve().parent
REPOSITORY = HERE.parents[2]
# Standalone runners must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True
sys.path.insert(0, str(HERE / "cts"))
sys.path.insert(0, str(REPOSITORY / "tests/integration/support"))
import android_test_launcher  # noqa: E402
import cts_device  # noqa: E402
import cts_guest  # noqa: E402
import cts_list  # noqa: E402
import cts_plan  # noqa: E402
import cts_results  # noqa: E402
import cts_scene  # noqa: E402
import cts_tradefed  # noqa: E402
import cts_verdict  # noqa: E402
import slot_ports  # noqa: E402

boot_android = android_test_launcher.boot_android
android_instance = boot_android.android_instance
# What a folder's results were checked against; only a folder of this version
# resumes or merges.
SCHEMA = 2
PLATFORM = "macos"
# The place whose jobs a run's guests carry when --place names none.
PLACE = "mac"
# In a device campaign's folder: the test guests it made and has not erased.
GUESTS_FILE = "device-guests.json"
# The place a platform's folder holds the results of.
PLACE_OF = {platform: place for place, platform in cts_verdict.PLATFORMS.items()}
# How a job ends when the device could not take it: the job has its final
# result at once, with the reason.
NOT_RUN = cts_plan.NOT_RUN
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
    "language",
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


def check_version(state: dict[str, Any], name: str) -> None:
    if state.get("schema") != SCHEMA:
        raise CampaignError(
            f"{name} holds evidence of version {state.get('schema')} and this runner reads version "
            f"{SCHEMA}: its results were not checked as they are now; run the campaign again in a "
            "new --output"
        )


def check_filters(
    jobs: Sequence[cts_plan.Job], modules: Sequence[cts_list.Module], name: str
) -> None:
    """A folder's planned jobs ask for the tests its rows ask for now."""
    planned = cts_plan.row_filters(jobs)
    differs = [m.key for m in modules if m.key in planned and planned[m.key] != list(m.filters)]
    if differs:
        raise CampaignError(
            f"{name} was planned with another choice of tests for {', '.join(differs)}; "
            "give a new --output"
        )


@contextlib.contextmanager
def held(folder: pathlib.Path) -> Iterator[None]:
    """`folder` for this process alone: a second campaign in it would claim the
    same jobs and write over their results. The lock goes with the process."""
    folder.mkdir(parents=True, exist_ok=True)
    with open(folder / "campaign.lock", "a") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise CampaignError(
                f"another campaign process is using {folder.name} (its report.md is kept up to "
                "date); wait for it or stop it"
            ) from None
        yield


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
        # The place whose jobs this folder's guests carry.
        self.place = PLACE_OF[identity["platform"]]
        self.running: set[str] = set()
        self.stop = threading.Event()
        self.boot_failures = 0
        self.results: dict[str, dict[str, Any]] = {}
        stored = directory / "campaign.json"
        if stored.is_file():
            state = json.loads(stored.read_text())
            check_version(state, "this folder")
            differs = [k for k in SAME_RUN if state["identity"].get(k) != identity.get(k)]
            if not differs:
                # A stored job keeps the size it was planned with, so a row's
                # own memory is a setting of the folder too.
                saved = cts_plan.row_memory(state["jobs"])
                asked = {module.key: module.memory for module in modules if module.memory}
                differs = [
                    f"memory of {key}"
                    for key in sorted(saved.keys() | asked)
                    if saved.get(key) != asked.get(key)
                ]
            if differs:
                raise CampaignError(
                    f"this folder holds a campaign with another {', '.join(differs)}; give a new --output"
                )
            check_filters(state["jobs"], modules, "this folder")
            self.jobs: list[cts_plan.Job] = state["jobs"]
            for job in self.jobs:
                path = self.result_path(job["id"])
                if path.is_file():
                    self.results[job["id"]] = json.loads(path.read_text())
        else:
            self.jobs = cts_plan.plan_main(modules, identity["aot"])
            directory.mkdir(parents=True, exist_ok=True)
            self.save_jobs()
        self.recover()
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
        return {
            name: record
            for name, entry in self.results.items()
            if (record := cts_plan.record_of(entry))
        }

    def mark(self, identifier: str, **known: Any) -> None:
        """What is known of the attempt a worker is making, on disk before what
        it names starts."""
        with self.lock:
            entry = self.results.setdefault(identifier, {"attempts": [], "final": None})
            entry["running"] = {**entry.get("running", {}), **known}
            write_json(self.result_path(identifier), entry)

    def recover(self) -> None:
        """An attempt still recorded as running was cut off before the campaign
        looked at it: its failures and guest illegal instructions count before
        anything runs again. Nothing runs while its tradefed does."""
        cut = {
            name: entry["running"] for name, entry in self.results.items() if entry.get("running")
        }
        if not cut:
            return
        groups = [launch["pid"] for launch in cut.values() if "pid" in launch]
        if alive := cts_tradefed.living(self.directory, groups):
            raise CampaignError(
                f"the campaign was cut off and its tradefed still runs (pid "
                f"{', '.join(map(str, alive))}), writing into this folder: stop it (kill), and "
                "its guest, then run the same command again"
            )
        jobs = {job["id"]: job for job in self.jobs}
        for name, launch in cut.items():
            self.finish(jobs[name], self.left_by(jobs[name], launch))

    def left_by(self, job: cts_plan.Job, launch: dict[str, Any]) -> dict[str, Any]:
        """The attempt that `launch` records, from what it left on disk."""
        modules: list[dict[str, Any]] = []
        sigill: list[str] = []
        complete = False
        folders = []
        if "folder" in launch:
            attempt = self.directory / launch["folder"]
            folders.append(attempt)
            modules, sigill, problems, _ = cts_tradefed.collect(
                attempt,
                suite_root=self.directory / launch["suite"],
                line=launch["line"],
                since=launch["since"],
            )
            for problem in problems:
                self.note(f"{job['id']}: {problem}")
            log = attempt / "tradefed.log"
            complete = (
                not problems
                and log.is_file()
                and bool(cts_tradefed.REPORT.search(log.read_text(errors="replace")))
                and cts_plan.covered(job, modules)
            )
        if "session" in launch:
            folders.append(self.directory / "sessions" / launch["session"])
        # The log, and the guest's console and crash records.
        for folder in folders:
            for name in ("tradefed.log", "guest.log", "crash.txt", "dropbox.txt"):
                if (folder / name).is_file():
                    sigill += cts_results.illegal_instructions(
                        (folder / name).read_text(errors="replace")
                    )
        sigill = list(dict.fromkeys(sigill))[:50]
        self.note(
            f"{job['id']}: an attempt was cut off: {len(cts_results.failures(modules))} "
            f"failure(s) and {len(sigill)} illegal-instruction line(s) in what it left"
        )
        # A job with a signal never runs again, so a report tradefed had
        # finished writing is all there will be of it; any other job runs again.
        status = "ok" if sigill and complete else "interrupted"
        return {"status": status, "modules": modules, "sigill": sigill}

    def queue_followups(self) -> None:
        new = cts_plan.followups(self.jobs, self.records, self.known)
        if new:
            self.jobs += new
            self.save_jobs()

    def retry_errors(self) -> None:
        for name, entry in self.results.items():
            if entry["final"] and entry["final"]["status"] != "ok" and not entry["final"]["sigill"]:
                if seen := cts_plan.observed(entry):
                    entry["observed"] = seen
                entry["attempts"], entry["final"] = [], None
                write_json(self.result_path(name), entry)

    def add_scene(self, identifier: str, scene: dict[str, Any]) -> None:
        """What the cameras saw as a job's tests were about to start."""
        with self.lock:
            entry = self.results.setdefault(identifier, {"attempts": [], "final": None})
            entry.setdefault("scenes", []).append(scene)
            write_json(self.result_path(identifier), entry)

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
                    entry = self.results.get(job["id"], {})
                    # An attempt nothing looked at waits for the next resume.
                    done = entry.get("final") or "running" in entry
                    if job["where"] == self.place and job["id"] not in self.running and not done:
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
        """Lines a guest showed, stored as soon as it showed them: a result
        stored for its job, before or after, keeps them."""
        with self.lock:
            entry = self.results.setdefault(identifier, {"attempts": [], "final": None})
            final = entry["final"] or {"status": "sigill", "modules": [], "sigill": []}
            entry["final"] = {**final, "sigill": list(dict.fromkeys([*final["sigill"], *lines]))}
            write_json(self.result_path(identifier), entry)
            self.note(f"{identifier}: GUEST ILLEGAL INSTRUCTION; the campaign stops")
            self.stop.set()
            self.write_report()

    def finish(self, job: cts_plan.Job, attempt: dict[str, Any], *, looked_at: bool = True) -> None:
        """Stores what a job's attempt showed. Its record as running goes only
        when the attempt was looked at: a resume looks at the others."""
        with self.lock:
            self.running.discard(job["id"])
            stored = self.results.get(job["id"], {})
            launched = stored.pop("running", None) if looked_at else None
            # An interrupted run is not an attempt, but what it saw fail stays.
            if attempt["status"] != "interrupted" or attempt["sigill"]:
                entry = self.results.setdefault(job["id"], {"attempts": [], "final": None})
                entry["attempts"].append(attempt)
                if (
                    attempt["status"] in ("ok", NOT_RUN)
                    or attempt["sigill"]
                    or len(entry["attempts"]) >= ATTEMPTS
                ):
                    seen = list((entry["final"] or {}).get("sigill", ()))
                    seen += [line for item in entry["attempts"] for line in item["sigill"]]
                    entry["final"] = {**attempt, "sigill": list(dict.fromkeys(seen))}
                write_json(self.result_path(job["id"]), entry)
                if attempt["sigill"]:
                    self.note(f"{job['id']}: GUEST ILLEGAL INSTRUCTION; the campaign stops")
                    self.stop.set()
                if entry["final"]:
                    self.queue_followups()
            elif cts_results.failures(attempt["modules"]):
                entry = self.results.setdefault(job["id"], {"attempts": [], "final": None})
                attempts = [*entry["attempts"], attempt]
                entry["observed"] = cts_plan.observed({**entry, "attempts": attempts})
                write_json(self.result_path(job["id"]), entry)
            elif launched is not None:
                write_json(self.result_path(job["id"]), stored)
            self.write_report()
            self.lock.notify_all()

    def note(self, text: str) -> None:
        line = f"{time.strftime('%m-%d %H:%M:%S')} {text}"
        print(line, flush=True)
        with open(self.directory / "campaign.log", "a") as log:
            log.write(line + "\n")

    def evaluate(self) -> dict[str, Any]:
        return cts_verdict.evaluate(
            self.modules,
            [(self.identity["platform"], self.jobs, self.records)],
            self.known,
            cts_device.unerased(self.directory / GUESTS_FILE),
            cts_device.unerased_why(self.directory / GUESTS_FILE),
            cts_verdict.scenes_of(self.jobs, self.results),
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
        # The guest being started.
        self.starting: cts_guest.Guest | None = None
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
        # What the console still held; the guest tells of a new line itself.
        guest.scan_console()

    def publish(self, guest: cts_guest.Guest, lines: Sequence[str]) -> None:
        """A guest's new illegal-instruction lines stop the campaign at once,
        whenever it shows them, under the job it is starting for or ran last."""
        self.campaign.add_sigill(guest.job, lines)

    def aborted(self) -> bool:
        """Whether the running job must be cut at once."""
        return False

    def describe(self, error: Exception) -> str:
        """What a campaign folder may say of a failure."""
        return str(error)

    def fits(self, guest: cts_guest.Guest, job: cts_plan.Job) -> bool:
        """Whether a running guest is one the job can use as it is."""
        return guest.spec.memory == job.get("memory", self.spec.memory)

    def new_guest(self, directory: pathlib.Path, job: cts_plan.Job) -> cts_guest.Guest:
        spec = dataclasses.replace(self.spec, memory=job.get("memory", self.spec.memory))
        return cts_guest.Guest(spec, directory, job["aot"], self.campaign.note)

    def refused(self, error: Exception) -> dict[str, Any] | None:
        """The attempt of a job that a failed start leaves NOT RUN, None when
        the failure is an ordinary one."""
        return None

    def ended(self, guest: cts_guest.Guest, status: str) -> str:
        """How the job's tradefed ended, as this worker judges it."""
        return status

    def before_tests(self, guest: cts_guest.Guest, job: cts_plan.Job) -> dict[str, Any] | None:
        """What a worker asks of the job's guest before its tradefed: the attempt
        that ends the job there, None to go on."""
        return None

    def guest_for(self, job: cts_plan.Job) -> cts_guest.Guest:
        guest = self.guest
        limit = 60 * self.options.session_minutes
        if guest is not None and (
            not guest.alive()
            or guest.aot != job["aot"]
            or not self.fits(guest, job)
            or (job["own_guest"] and self.used)
            or time.monotonic() - guest.started > limit
        ):
            self.stop_guest()
        if self.guest is None:
            directory = (
                self.campaign.directory / "sessions" / f"{self.name}-{os.getpid()}-{self.sessions}"
            )
            self.sessions += 1
            guest = self.new_guest(directory, job)
            self.campaign.mark(job["id"], session=directory.name)
            guest.job, guest.on_sigill = job["id"], functools.partial(self.publish, guest)
            self.campaign.note(f"{self.name}: starting a guest ({directory.name})")
            self.starting = guest
            guest.start(self.campaign.stop)
            self.guest, self.used = guest, 0
        self.guest.job = job["id"]
        self.campaign.mark(job["id"], session=self.guest.directory.name)
        return self.guest

    def attempt(self, job: cts_plan.Job) -> dict[str, Any]:
        self.starting = None
        try:
            guest = self.guest_for(job)
        except (cts_guest.GuestError, OSError, subprocess.SubprocessError) as error:
            sigill = self.starting.sigill[:50] if self.starting else []
            if (not_run := self.refused(error)) is not None:
                return {**not_run, "sigill": sigill}
            # A start that showed an illegal instruction stops the campaign
            # itself, and failed all the same.
            status = "interrupted" if self.campaign.stop.is_set() and not sigill else "boot-failed"
            why = self.describe(error)
            self.campaign.note(f"{self.name}: {status}: {why}")
            if status == "boot-failed":
                self.campaign.boot_failures += 1
                if self.campaign.boot_failures >= BOOT_FAILURES:
                    self.campaign.note(
                        f"{BOOT_FAILURES} guests in a row did not come up; the campaign stops"
                    )
                    self.campaign.stop.set()
            return {"status": status, "modules": [], "sigill": sigill, "error": why}
        self.campaign.boot_failures = 0
        if (ending := self.before_tests(guest, job)) is not None:
            return ending
        self.used += 1
        # A folder no earlier launch used, whatever became of that one.
        runs = self.campaign.directory / "runs" / job["id"]
        for number in itertools.count(1):
            directory = runs / f"attempt-{number}"
            try:
                directory.mkdir(parents=True)
                break
            except FileExistsError:
                pass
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

        # Guest illegal instructions any report shows.
        reported: list[str] = []
        suite_root = pathlib.Path(self.environment["CTS_ROOT"])
        line = cts_tradefed.invocation(job, guest.serial, self.options.media)
        launched = time.time()
        try:
            self.campaign.mark(
                job["id"],
                session=guest.directory.name,
                folder=str(directory.relative_to(self.campaign.directory)),
                suite=str(suite_root.relative_to(self.campaign.directory)),
                line=line,
                since=launched,
            )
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
                abort=self.aborted,
                ready=guest.usable,
                started=lambda pid: self.campaign.mark(job["id"], pid=pid),
            )
            status = self.ended(guest, status)
            modules, reported, problems, remarks = cts_tradefed.collect(
                directory, suite_root=suite_root, line=line, since=launched
            )
            # These name report folders and nothing of the device.
            for text in (*problems, *remarks):
                self.campaign.note(f"{self.name}: {job['id']}: {text}")
        except (OSError, ValueError, SyntaxError) as error:
            status, modules, problems = "runner-error", [], []
            self.campaign.note(f"{self.name}: {job['id']}: {self.describe(error)}")
        if guest.alive():
            guest.collect_crashes(crashes)
        (directory / "console.log").write_text(guest.scan_console())
        sigill = list(guest.sigill) + reported
        log = directory / "tradefed.log"
        if log.is_file():
            sigill += cts_results.illegal_instructions(log.read_text(errors="replace"))
        if status == cts_tradefed.UNCLEAN:
            for module in modules:
                module["done"] = False
                module["reason"] = module["reason"] or "tradefed ended with an error"
            status = "ok"
        if status == "ok" and problems:
            status = "runner-error"
        elif status == "ok" and not cts_plan.covered(job, modules):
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
                looked_at = False
                try:
                    attempt = self.attempt(job)
                    looked_at = True
                finally:
                    self.campaign.finish(job, attempt, looked_at=looked_at)
                    if job["own_guest"] or attempt["status"] != "ok":
                        self.stop_guest()
        finally:
            self.stop_guest()


class DeviceWorker(Worker):
    """The device place's worker: one test guest at a time on the test device,
    under the device lease the worker holds from its start to its end. When the
    device cannot take a job (no lease, locked, too warm, an alert, a camera
    that is not shared) the job and every later one is NOT RUN, with the
    reason."""

    def __init__(
        self,
        campaign: Campaign,
        spec: cts_device.DeviceSpec,
        options: argparse.Namespace,
        tools: tuple[pathlib.Path, pathlib.Path],
        control: cts_device.DeviceControl,
        probe: pathlib.Path,
    ) -> None:
        super().__init__(campaign, 1, spec, options, tools)  # type: ignore[arg-type]
        self.control, self.unavailable = control, ""
        # The application that shows what the cameras see; whether this run has
        # looked at a scene it started camera tests on; and why it did not start.
        self.probe, self.looked, self.refused_scene = probe, False, ""
        # The status the device tools share for the reason the device refused.
        self.status: int | None = None
        self.guests_file = campaign.directory / GUESTS_FILE

    def aborted(self) -> bool:
        return self.control.lease.lost.is_set()

    def stop_guest(self) -> None:
        guest = self.guest
        super().stop_guest()
        # A device that would not take the erase of the guest takes no other
        # launch: the next row is NOT RUN with that reason, and does not wait
        # out a hold to be refused for it.
        refusal = getattr(guest, "refusal", None)
        if refusal is not None and not self.unavailable:
            self.unavailable, self.status = refusal.reason, refusal.status or self.status

    def describe(self, error: Exception) -> str:
        """A guest's failure is in the worker's words; a tool's can hold the
        device's selector or a path of this Mac."""
        return str(error) if isinstance(error, cts_guest.GuestError) else cts_device.describe(error)

    def attempt(self, job: cts_plan.Job) -> dict[str, Any]:
        attempt = super().attempt(job)
        if attempt["status"] == NOT_RUN:
            return attempt
        try:
            self.control.lease.check()
        except cts_device.DeviceUnavailable as error:
            # What ran while the lease went says nothing of the row; what it
            # saw fail stays.
            self.unavailable = error.reason
            self.campaign.note(f"{self.name}: NOT RUN: {error.reason}")
            return {**attempt, "status": NOT_RUN, "error": error.reason}
        return attempt

    def fits(self, guest: cts_guest.Guest, job: cts_plan.Job) -> bool:
        return getattr(guest, "camera", None) == job["camera"]

    def before_tests(self, guest: cts_guest.Guest, job: cts_plan.Job) -> dict[str, Any] | None:
        """The scene before a job with a live camera. The run's first look that
        finds a lens dark, or no picture to judge, ends the campaign before any
        camera test; --allow-dark-scene goes on, and every result says so."""
        if job["camera"] != "on":
            return None
        allowed = self.options.allow_dark_scene
        lenses, failed = [], ""
        try:
            lenses = cts_scene.measure(guest, self.probe, self.campaign.stop)
        except (cts_guest.GuestError, OSError, subprocess.SubprocessError) as error:
            failed = f"the scene was not looked at: {self.describe(error)}"
        ending = {"status": "interrupted", "modules": [], "sigill": list(guest.sigill[:50])}
        if self.campaign.stop.is_set():
            return ending
        seen = failed or cts_scene.describe(lenses)
        self.campaign.note(f"{self.name}: camera scene before {job['id']}: {seen}")
        if failed and not allowed:
            return {**ending, "status": "runner-error", "error": failed}
        if not self.looked and not allowed and (why := cts_scene.refusal(lenses)):
            self.refused_scene = why
            self.campaign.note(f"{self.name}: {why}")
            self.campaign.stop.set()
            return ending
        self.looked = True
        self.campaign.add_scene(job["id"], {"lenses": lenses, "allowed": allowed})
        return None

    def new_guest(self, directory: pathlib.Path, job: cts_plan.Job) -> cts_guest.Guest:
        if self.unavailable:
            # The guest this job's stop ended was refused its erase: no other
            # guest is started, and nothing waits for the device's heat first.
            raise cts_device.DeviceUnavailable(self.unavailable, fatal=True, status=self.status)
        name = f"{cts_device.INSTANCE_PREFIX}-{time.strftime('%m%d%H%M%S')}-{self.sessions}"
        return cts_device.DeviceGuest(
            self.spec,  # type: ignore[arg-type]
            self.control,
            directory,
            job["aot"],
            job["camera"],
            self.campaign.note,
            name,
            self.guests_file,
        )

    @staticmethod
    def not_run(reason: str) -> dict[str, Any]:
        return {"status": NOT_RUN, "modules": [], "sigill": [], "error": reason}

    def refused(self, error: Exception) -> dict[str, Any] | None:
        if not isinstance(error, cts_device.DeviceUnavailable):
            return None
        self.unavailable, self.status = error.reason, error.status or self.status
        self.campaign.note(f"{self.name}: NOT RUN: {error.reason}")
        return self.not_run(error.reason)

    def ended(self, guest: cts_guest.Guest, status: str) -> str:
        """A guest ended for the device's heat, or for its time, leaves the rest
        of the row to a continuation: in a new guest, once the device is cool."""
        if status == "guest-lost":
            if getattr(guest, "thermal_stop", ""):
                self.campaign.note(
                    f"{self.name}: the guest was ended at thermal state {guest.thermal_stop}"
                )  # type: ignore[attr-defined]
                return cts_tradefed.UNCLEAN
            if getattr(guest, "time_stop", False):
                self.campaign.note(f"{self.name}: the guest was ended at its time limit")
                return cts_tradefed.UNCLEAN
        return status

    def run(self) -> None:
        try:
            try:
                cts_device.open_device(
                    self.control,
                    self.spec,  # type: ignore[arg-type]
                    self.campaign.stop,
                    self.guests_file,
                    self.campaign.directory,
                    self.campaign.note,
                )
            except cts_device.DeviceUnavailable as error:
                self.unavailable, self.status = error.reason, error.status or self.status
                self.campaign.note(f"{self.name}: NOT RUN: {error.reason}")
            while (job := self.campaign.claim(self.stop_guest)) is not None:
                attempt = {"status": "runner-error", "modules": [], "sigill": []}
                looked_at = False
                try:
                    attempt = (
                        self.not_run(self.unavailable) if self.unavailable else self.attempt(job)
                    )
                    looked_at = True
                finally:
                    self.campaign.finish(job, attempt, looked_at=looked_at)
                    if job["own_guest"] or attempt["status"] != "ok":
                        self.stop_guest()
        finally:
            try:
                self.stop_guest()
            finally:
                cts_device.close_device(self.control)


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


def place_of(options: argparse.Namespace) -> str:
    """The place a run carries the jobs of."""
    return options.place or PLACE


def parse_arguments(arguments: Sequence[str] | None = None) -> argparse.Namespace:
    env = os.environ
    # No abbreviated options: --m would select --move-device-reports.
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        allow_abbrev=False,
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
    parser.add_argument(
        "--memory",
        default="4G",
        help="memory of each Mac guest, unless a module's row states its own",
    )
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
    device = parser.add_argument_group("the test device (--place device:camera)")
    device.add_argument(
        "--device",
        default=env.get("UML_ANDROID_CTS_DEVICE") or None,
        help="the device, as devicectl and iproxy take it (UML_ANDROID_CTS_DEVICE)",
    )
    device.add_argument(
        "--device-app",
        type=pathlib.Path,
        default=env.get("UML_ANDROID_CTS_DEVICE_APP") or None,
        help="the Andarium.app to install and run: the automation build that embeds --release",
    )
    device.add_argument(
        "--device-lease",
        default=env.get("UML_ANDROID_CTS_DEVICE_LEASE", ""),
        help="a command run as `LEASE... acquire|renew|release LABEL [SECONDS [WAIT]]`, "
        "which gives the device to one user at a time (UML_ANDROID_CTS_DEVICE_LEASE)",
    )
    device.add_argument(
        "--device-thermal",
        default=env.get("UML_ANDROID_CTS_DEVICE_THERMAL", ""),
        help="a command that prints `thermal=nominal|fair|serious|critical` for the device, "
        "read before every guest (UML_ANDROID_CTS_DEVICE_THERMAL)",
    )
    device.add_argument(
        "--device-automation",
        default=env.get("UML_ANDROID_CTS_DEVICE_AUTOMATION", ""),
        help="the command that reaches the UI automation host, asked for a system alert "
        "before a guest (default: Kernarium/scripts/ipad-automation.py; "
        "UML_ANDROID_CTS_DEVICE_AUTOMATION)",
    )
    device.add_argument("--device-iproxy", default="iproxy", help="the USB tunnel program")
    device.add_argument(
        "--device-relay",
        default="",
        help="the tunnel program of a device that is not on this Mac's USB, instead of "
        "--device-iproxy: run as `PROGRAM DEVICE PORT`, it listens on 127.0.0.1:PORT itself "
        "and carries the guest's adb to the device over the network",
    )
    device.add_argument(
        "--allow-dark-scene",
        action="store_true",
        help="start the camera tests although a lens is dark, covered or gives no picture; every "
        "camera result of the run says that this was given",
    )
    device.add_argument("--device-cpus", type=int, default=6, help="vCPUs of the test guest")
    device.add_argument(
        "--device-memory-mib", type=int, default=1536, help="memory of the test guest"
    )
    device.add_argument(
        "--device-language",
        default=cts_device.DEFAULT_LANGUAGE,
        help="the language of the test guests, an Android language tag such as en or zh-Hans "
        "(the suite's UI selectors are English)",
    )
    device.add_argument(
        "--device-lease-wait-minutes", type=int, default=120, help="how long to queue for the lease"
    )
    device.add_argument(
        "--device-lock-minutes", type=int, default=15, help="how long a locked device is waited for"
    )
    device.add_argument(
        "--device-cooldown-minutes",
        type=int,
        default=15,
        help="how long a device above thermal nominal is waited for before a guest; the "
        "nominal hold comes on top after a guest ended",
    )
    device.add_argument(
        "--device-nominal-hold-minutes",
        type=int,
        default=cts_device.NOMINAL_HOLD_SECONDS // 60,
        help="after a guest ended, how long the device must read thermal nominal without a "
        "break before the next guest boots; at least the default, which no run goes below",
    )
    device.add_argument(
        "--device-guest-minutes",
        type=int,
        default=120,
        help="how long one guest serves before the rest of its row continues in a new one",
    )
    cts_device.add_report_options(parser)
    options = parser.parse_args(arguments)
    if not options.dry_run and options.output is None:
        parser.error("--output is required")
    if not 1 <= options.guests <= MAXIMUM_GUESTS or options.cpus < 1:
        parser.error(f"--guests is 1..{MAXIMUM_GUESTS} and --cpus is positive")
    if place_of(options) != PLACE:
        if options.guests != 1:
            parser.error("the device runs one guest at a time: --guests is 1")
        if options.device_cpus < 1 or options.device_memory_mib < 1024:
            parser.error("--device-cpus is positive and --device-memory-mib at least 1024")
        if options.device_guest_minutes < 1:
            parser.error("--device-guest-minutes is positive")
        if cts_device.LANGUAGE_TAG.fullmatch(options.device_language) is None:
            parser.error("--device-language is a language tag such as en or zh-Hans")
        if 60 * options.device_nominal_hold_minutes < cts_device.NOMINAL_HOLD_SECONDS:
            parser.error(
                f"--device-nominal-hold-minutes is at least {cts_device.NOMINAL_HOLD_SECONDS // 60}"
            )
        if not options.dry_run and not options.merge:
            if options.device_app is None or (options.device is None and not options.report):
                parser.error("--place device:camera needs --device and --device-app")
            commands = (options.device_lease, options.device_thermal)
            if not options.report and not all(command.strip() for command in commands):
                parser.error("a run on the device needs --device-lease and --device-thermal")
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
    return selected(modules)


def selected(modules: tuple[cts_list.Module, ...]) -> tuple[cts_list.Module, ...]:
    """A run or a verdict over no module row would pass without a test."""
    if not modules:
        raise CampaignError("no module row is selected")
    return modules


def check_device_app(app: pathlib.Path, manifest: str) -> pathlib.Path:
    """The executable of the application a device run installs, which must
    embed the release the campaign is for."""
    executable = app / "Andarium"
    try:
        embedded = digest_file(app / "andarium-system/release-manifest.json")
        digest_file(executable)
    except OSError as error:
        raise CampaignError(
            f"--device-app is not an Andarium.app that embeds a release: {error}"
        ) from None
    if embedded != manifest:
        raise CampaignError("--device-app embeds another release than --release")
    return executable


def identity_of(
    options: argparse.Namespace,
    suite: cts_list.Suite,
    modules: Sequence[cts_list.Module],
    release: pathlib.Path,
) -> dict[str, Any]:
    manifest = digest_file(release / "release-manifest.json")
    if place_of(options) == PLACE:
        platform, launcher = PLATFORM, boot_android.resolve_executable(options.emulator)
        cpus, memory = options.cpus, options.memory
    else:
        # The device runs the application it installs: its own launcher.
        platform, launcher = (
            cts_verdict.PLATFORMS[place_of(options)],
            check_device_app(options.device_app, manifest),
        )
        cpus, memory = options.device_cpus, f"{options.device_memory_mib}M"
    # Only a language other than the default is named: a folder of the default
    # keeps the identity it had before the language was an option.
    language = (
        {"language": options.device_language}
        if place_of(options) != PLACE and options.device_language != cts_device.DEFAULT_LANGUAGE
        else {}
    )
    return {
        "platform": platform,
        "release_id": android_instance.read_release(release).release_id,
        "release_manifest_sha256": manifest,
        "emulator_sha256": digest_file(launcher),
        "suite": suite.name,
        "cts_build": suite.build,
        "cts_tradefed_sha256": suite.tradefed_sha256,
        "aot": not options.without_aot,
        "cpus": cpus,
        "memory": memory,
        "set": options.set,
        "restricted": bool(options.module or options.shard or options.place),
        "modules": [module.key for module in modules],
        **language,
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
    reasons = {module.key: module.memory_reason for module in modules}
    for job in jobs:
        names = ", ".join(unit["key"] for unit in job["units"])
        own = " own-guest" if job["own_guest"] else ""
        if "memory" in job:
            own += f", {job['memory']}: {reasons[job['units'][0]['key']]}"
        lines.append(f"  {job['where']:13} {job['id']}: {names} ({job['minutes']} min{own})")
    for place in sorted({job["where"] for job in jobs}):
        here = [job for job in jobs if job["where"] == place]
        total = sum(job["minutes"] for job in here)
        lines.append(f"{place}: {len(here)} jobs, {total} measured guest minutes")
    mine = [job for job in jobs if job["where"] == place_of(options)]
    if mine:
        wall = wall_minutes(mine, options.guests)
        lines.append(f"on {options.guests} guest(s): about {wall / 60:.1f} h before reruns")
    if len(mine) != len(jobs):
        lines.append(
            "modules of the other place are not run by this run: they are reported NOT RUN"
        )
    return "\n".join(lines)


def merge(options: argparse.Namespace, suite: cts_list.Suite, known: cts_list.KnownFailures) -> int:
    identities, folders = [], []
    platforms = {module.key: cts_verdict.PLATFORMS[module.where] for module in suite.modules}
    ran: dict[str, str] = {}
    unerased: list[str] = []
    unerased_why: list[str] = []
    scenes: list[dict[str, Any]] = []
    for directory in options.merge:
        state = json.loads((directory / "campaign.json").read_text())
        check_version(state, directory.name)
        check_filters(state["jobs"], suite.modules, directory.name)
        identity = state["identity"]
        if identities:
            differs = [k for k in SAME_VERDICT if identity[k] != identities[0][k]]
            if differs:
                raise CampaignError(f"{directory.name} differs in {', '.join(differs)}")
        entries = {}
        for job in state["jobs"]:
            path = directory / "results" / f"{job['id']}.json"
            if path.is_file():
                entries[job["id"]] = json.loads(path.read_text())
        records = {
            name: record for name, entry in entries.items() if (record := cts_plan.record_of(entry))
        }
        scenes += cts_verdict.scenes_of(state["jobs"], entries)
        unerased += cts_device.unerased(directory / GUESTS_FILE)
        unerased_why += cts_device.unerased_why(directory / GUESTS_FILE)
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
    modules = selected(modules)
    first = {
        **identities[0],
        "set": options.set,
        "restricted": bool(options.module or options.place),
    }
    verdict = cts_verdict.evaluate(modules, folders, known, unerased, unerased_why, scenes)
    with held(options.output):
        result = write_verdict(options.output, verdict, [first, *identities[1:]])
    print(f"{result['verdict']}: {options.output / 'report.md'}")
    return EXIT[result["verdict"]]


def device_worker(
    options: argparse.Namespace,
    campaign: Campaign,
    identity: dict[str, Any],
    adb: str,
    tools: tuple[pathlib.Path, pathlib.Path],
) -> DeviceWorker:
    """The worker of a device campaign, from the options that name the device."""
    iproxy = relay = ""
    if options.device_relay:
        found = shutil.which(options.device_relay)
        if found is None:
            raise CampaignError(f"no {options.device_relay} program for the device's tunnel")
        relay = found
    else:
        found = shutil.which(options.device_iproxy)
        if found is None:
            raise CampaignError(f"no {options.device_iproxy} program for the device's tunnel")
        iproxy = found
    label = re.sub(r"[^A-Za-z0-9._-]", "-", f"{options.label}-{os.getpid()}")
    spec = cts_device.DeviceSpec(
        device=options.device,
        app=options.device_app.resolve(),
        adb=adb,
        iproxy=iproxy,
        relay=relay,
        release_id=identity["release_id"],
        label=label,
        cpus=options.device_cpus,
        memory_mib=options.device_memory_mib,
        port_base=options.port_base,
        lease=tuple(shlex.split(options.device_lease)),
        lease_wait_seconds=60 * options.device_lease_wait_minutes,
        thermal=tuple(shlex.split(options.device_thermal)),
        automation=tuple(shlex.split(options.device_automation)),
        language=options.device_language,
        lock_wait_seconds=60 * options.device_lock_minutes,
        cooldown_seconds=60 * options.device_cooldown_minutes,
        nominal_hold_seconds=60 * options.device_nominal_hold_minutes,
        guest_seconds=60 * options.device_guest_minutes,
        reports=options,
    )
    try:
        probe = cts_scene.build_probe(campaign.directory / "tools", options.java_home)
    except (OSError, subprocess.SubprocessError) as error:
        raise CampaignError(f"cannot build the camera probe: {error}") from error
    control = cts_device.DeviceControl(spec, campaign.note)
    return DeviceWorker(campaign, spec, options, tools, control, probe)


def end_status(result: dict[str, Any], workers: Sequence[Worker]) -> int:
    """The exit status of a campaign: its verdict's, except that rows the device
    refused for a reason the device tools give a status of their own (a short
    report store) end the campaign with that status."""
    refused = [w.status for w in workers if isinstance(w, DeviceWorker) and w.status]
    if refused and result["verdict"] != cts_verdict.PASS:
        return refused[0]
    return EXIT[result["verdict"]]


def run_campaign(
    options: argparse.Namespace, suite: cts_list.Suite, known: cts_list.KnownFailures
) -> int:
    release = boot_android.release_path(options.release)
    modules = chosen_modules(options, suite)
    identity = identity_of(options, suite, modules, release)
    output = options.output.resolve()
    if not options.report:
        # cts-tradefed splits its own paths at a space, and every job would fail.
        for name, path in (("--output", output), ("--cts", options.cts)):
            if path and len(str(path.resolve()).split()) > 1:
                raise CampaignError(f"{name} holds a space, which cts-tradefed cannot run from")
    with held(output):
        return run_folder(options, suite, known, release, modules, identity, output)


def run_folder(
    options: argparse.Namespace,
    suite: cts_list.Suite,
    known: cts_list.KnownFailures,
    release: pathlib.Path,
    modules: Sequence[cts_list.Module],
    identity: dict[str, Any],
    output: pathlib.Path,
) -> int:
    campaign = Campaign(output, identity, modules, known)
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
            and m.where == campaign.place
            and (options.media is None or not (options.media / m.media).is_dir())
        }
    )
    if missing:
        raise CampaignError(f"missing local media below --media: {', '.join(missing)}")
    adb = str(boot_android.resolve_executable(options.adb, sdk_fallback=True))
    tools = (cts_tradefed.install_tools(campaign.directory, adb), options.cts)

    def interrupt(signum: int, _frame: object) -> None:
        campaign.stop.set()

    signal.signal(signal.SIGINT, interrupt)
    signal.signal(signal.SIGTERM, interrupt)
    signal.signal(signal.SIGHUP, interrupt)
    wrapper = tuple(shlex.split(options.guest_wrapper))
    workers: list[Worker] = []
    if campaign.place != PLACE:
        workers.append(device_worker(options, campaign, identity, adb, tools))
    emulator = boot_android.resolve_executable(options.emulator) if not workers else pathlib.Path()
    for number in range(1, options.guests + 1 if not workers else 1):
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
    for worker in workers:
        if isinstance(worker, DeviceWorker) and worker.refused_scene:
            raise CampaignError(worker.refused_scene)
    return end_status(result, workers)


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
