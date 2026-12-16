#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Measure added guest timer latency between two launchers in an Android guest.

Each launcher (tools/boot_android.py's --emulator) carries one kernel; arm A is
the control and arm B the candidate, and A/A is the same launcher twice.  A
block is four boots, ABBA or BAAB by turns, each on a fresh data disk.  Both
arms are prepared alike: after sys.boot_completed the guest settles, is
provisioned, keeps its screen on and is waited for until it is idle.  Then the
probe (tests/integration/kernel/timer_latency_probe.cpp, built here with the
host's clang++ and ld.lld) runs as the shell user under a kernel trace of the
timers' arms and expiries and of sched_switch and sched_waking, on the
monotonic clock, the probe's own.  timer_latency.py judges the blocks, and
this runner ends with its verdict and exit status.

The policy keeps the timer events from the shell, so every guest boots as the
product boots a rooted one (--root): the release's Magisk app is set up and the
shell is granted su in it, which enables those two events.  The probe and the
rest of the trace stay the shell's.

--out holds one comparison.  Its plan (manifest.json: the arms' and the probe's
digests, the release, memory, vCPUs, spinner, repetitions, cells, blocks and
required statistics) is written before the first boot, and a run that differs
from it in any of them is refused.  The launchers and the release are resolved
to files when the run starts, and are checked around every boot.  A boot that
finished, with the guest's log read, is kept and not run again, so an
interrupted run resumes.  A failed or interrupted boot is kept in failed/ and
attempts.jsonl records it; one that a booted guest may have stalled, before the
probe ended, leaves the comparison inconclusive whatever a later boot gives.

One guest runs at a time, every wait has a deadline, the guest is stopped on
any exit, SIGINT, SIGTERM and SIGHUP included, and is reached through the
shared adb server, always named with `-s`.  guest.json in --out names the
running guest.  A runner that was killed, or that could not reap its guest,
leaves it, and a later run refuses to start while that process group lives.
usage: run_android_timer_latency.py --arm-a BIN [--arm-b BIN] --out DIR
"""

from __future__ import annotations

import argparse
import contextlib
import gzip
import hashlib
import json
import os
import pathlib
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from types import SimpleNamespace

# Standalone runners must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True

HERE = pathlib.Path(__file__).resolve().parent
KERNEL_TESTS = HERE.parent / "kernel"
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "support"))

import run_android_boot_home as home  # noqa: E402
import run_android_root_safe_mode as rooted  # noqa: E402
import slot_ports  # noqa: E402
import timer_latency  # noqa: E402

boot_android = home.boot_android
# Root setup's module loads the launcher's source a second time, with classes of
# its own.  One module serves both, so that a boot catches what setup raises.
rooted.boot_android = boot_android
Failure = home.Failure

PROBE_PATH = "/data/local/tmp/timer-latency"
TRACING = "/sys/kernel/tracing"
EVENTS = ("sched/sched_switch", "sched/sched_waking")
# The policy keeps these from the shell: root enables them.
TIMER_EVENTS = ("timer/hrtimer_start", "timer/hrtimer_expire_entry")
BUFFER_KB = 16384
QUIET_SHARE = 0.10
QUIET_WINDOW_SECONDS = 3
QUIET_LIMIT_SECONDS = 180
PRESSURE_LIMIT_SECONDS = 600
GUEST_RECORD = "guest.json"
INTERRUPTS = (signal.SIGINT, signal.SIGTERM, signal.SIGHUP)
COMPILE_SECONDS = 240
DEFAULT_CELLS = ["gadgets:4"]
DEFAULT_BLOCKS = 4
# The probe's exit statuses that mean a timer did not fire, or fired twice.
TIMER_FAULTS = {
    14: "a timerfd did not expire within 2 s",
    16: "a one-shot timerfd expired twice",
    21: "an interval timer's signal did not come within 2 s",
    22: "a one-shot interval timer signalled twice",
}
FREESTANDING = [
    "--target=aarch64-linux-gnu",
    "-std=c++20",
    "-O2",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-ffreestanding",
    "-fno-stack-protector",
    "-fno-exceptions",
    "-fno-rtti",
    "-fno-pic",
]
# What a guest log must not hold.
FATAL = re.compile(
    r"SIGILL|illegal instruction|undefined instruction|unexpected fatal signal 4\.|"
    r"rcu.*(?:detected stall|stall on CPU|self-detected stall)|soft lockup",
    re.IGNORECASE,
)


class Interrupted(BaseException):
    """A signal asked the runner to stop."""

    def __init__(self, signum: int) -> None:
        super().__init__(signum)
        self.signum = signum


class Guests:
    """The guest that is running, from its spawn until it is reaped.

    The first of INTERRUPTS raises Interrupted, which unwinds to stop(); one
    that arrives while a guest is being spawned or stopped is held until that
    is done, and later ones are ignored."""

    def __init__(self, out: pathlib.Path, adb: str) -> None:
        self.out, self.adb = out, adb
        self.process, self.serial, self.private = None, "", None
        self.held, self.pending, self.raised = 0, None, False

    def handle(self, signum: int, _frame: object) -> None:
        if self.raised:
            return
        if self.held:
            self.pending = signum
            return
        self.raised = True
        raise Interrupted(signum)

    @contextlib.contextmanager
    def deferred(self):
        self.held += 1
        try:
            yield
        finally:
            self.held -= 1
            if not self.held and self.pending is not None and not self.raised:
                self.raised = True
                raise Interrupted(self.pending)

    @contextlib.contextmanager
    def installed(self):
        previous = {signum: signal.signal(signum, self.handle) for signum in INTERRUPTS}
        try:
            yield
        finally:
            for signum, handler in previous.items():
                signal.signal(signum, handler)

    def expect(self, private: pathlib.Path) -> None:
        self.private = private

    def started(self, process: subprocess.Popen, serial: str) -> None:
        self.process, self.serial = process, serial
        record = {"pid": process.pid, "serial": serial, "private": str(self.private)}
        temporary = self.out / f"{GUEST_RECORD}.partial"
        temporary.write_text(json.dumps(record) + "\n")
        temporary.rename(self.out / GUEST_RECORD)

    def stop(self) -> str | None:
        """Stops the guest, if one runs, and removes its files once it is
        reaped.  Returns why it could not be; its record and files then stay."""
        with self.deferred():
            if self.process is not None:
                process, self.process = self.process, None
                boot_android.disconnect_adb(self.adb, self.serial)
                try:
                    boot_android.stop_guest(process)
                except (boot_android.LauncherError, OSError) as problem:
                    # Returned, not raised: the boot's own failure must stand.
                    message = (
                        f"{problem}; its record is {self.out / GUEST_RECORD} "
                        f"and its files are in {self.private}"
                    )
                    print(message, file=sys.stderr, flush=True)
                    self.private = None
                    return message
                (self.out / GUEST_RECORD).unlink(missing_ok=True)
            if self.private is not None:
                shutil.rmtree(self.private, ignore_errors=True)
                self.private = None
        return None


# The kernel takes a reaped group leader out of its process group a few
# milliseconds after wait() returned it (measured: 0.03 to 6 ms on an idle
# host, longer under load), and killpg answers until then for a group that has
# no process.  An answer therefore counts only once it has lasted this long.
GROUP_SETTLE_SECONDS = 0.5


def group_alive(group: int, settle: float = GROUP_SETTLE_SECONDS) -> bool:
    """Whether a process of the group lives: killpg still answered `settle`
    seconds after it first did."""
    deadline = time.monotonic() + settle
    while True:
        try:
            os.killpg(group, 0)
        except ProcessLookupError:
            return False
        except PermissionError:
            pass
        if time.monotonic() >= deadline:
            return True
        time.sleep(0.005)


def check_left_behind(out: pathlib.Path) -> None:
    """Refuses to start beside the guest that an earlier run left running."""
    path = out / GUEST_RECORD
    try:
        held = json.loads(path.read_text())
        group = int(held["pid"])
        if group <= 1:
            raise ValueError(f"process group {group}")
    except FileNotFoundError:
        return
    except (ValueError, KeyError, TypeError) as problem:
        raise timer_latency.Refused(
            f"{path} cannot be read ({problem!r}): see that no guest of this comparison "
            "runs, then remove it"
        ) from None
    if group_alive(group):
        raise timer_latency.Refused(
            f"a guest of an earlier run may still be running (process group {group}, files "
            f"in {held.get('private')}): stop it, then remove {path}"
        )
    path.unlink()


def build_probe(clang: str, lld: str, scratch: pathlib.Path) -> pathlib.Path:
    """The probe: static, no C library."""
    source = KERNEL_TESTS / "timer_latency_probe.cpp"
    obj, out = scratch / "timer_latency_probe.o", scratch / "timer_latency_probe"
    for command, what in (
        ([clang, *FREESTANDING, "-c", str(source), "-o", str(obj)], "compiling"),
        ([lld, "-static", "-nostdlib", "-o", str(out), str(obj)], "linking"),
    ):
        result = subprocess.run(
            command,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=COMPILE_SECONDS,
            check=False,
        )
        if result.returncode != 0:
            raise Failure(f"{what} the probe failed ({result.returncode}): {result.stdout[-1500:]}")
    return out


class TraceFailed(Failure):
    """The probe ran to its end and the run's evidence is bad: a failure of the
    harness."""


class BootFailed(Exception):
    """A boot that gave no evidence.  `category` is "fatal" (the guest showed a
    fault), "guest" (the guest failed some other way) or "harness"."""

    def __init__(self, category: str, reason: str) -> None:
        super().__init__(reason)
        self.category = category
        self.reason = reason


def digest(path: pathlib.Path) -> str:
    hasher = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            hasher.update(chunk)
    return hasher.hexdigest()


class SetupStalled(Failure):
    """Root setup failed as a stalled guest makes it fail: the guest's."""


class SetupGuest(rooted.Launch):
    """Root setup's adb, which notes a command that hung.  Its shell() reads one
    as a command that said nothing."""

    hung = False

    def run(self, *arguments: str, timeout: float = 60) -> subprocess.CompletedProcess:
        try:
            return super().run(*arguments, timeout=timeout)
        except subprocess.TimeoutExpired:
            self.hung = True
            raise


def release_identity(release: pathlib.Path | None) -> dict:
    """Which release the arms boot: its directory's name and manifest digest."""
    directory = boot_android.release_path(release)
    return {
        "name": directory.name,
        "manifest_sha256": digest(directory / "release-manifest.json"),
    }


def resolve_inputs(options: argparse.Namespace) -> None:
    """Fixes, once, what every boot hashes, boots and is set up from.  A
    launcher named without a directory is a file here, never one on PATH, and a
    release that is accepted later is not this run's."""
    options.arms = {arm: path.resolve(strict=True) for arm, path in options.arms.items()}
    options.release = boot_android.release_path(options.release)


def check_inputs(options, manifest: dict, arm: str, when: str) -> None:
    """Refuses a boot whose launcher or release is not the planned one."""
    if digest(options.arms[arm]) != manifest["arms"][arm]["launcher_sha256"]:
        raise timer_latency.Refused(f"arm {arm}'s launcher changed {when}")
    if release_identity(options.release) != manifest["release"]:
        raise timer_latency.Refused(f"the release changed {when}")


def plan(options, probe: pathlib.Path) -> dict:
    """The comparison's manifest: everything a later run has to repeat."""
    return {
        "format": timer_latency.MANIFEST_FORMAT,
        "bound_ns": timer_latency.BOUND_NS,
        "samples": timer_latency.SAMPLES,
        "arms": {arm: {"launcher_sha256": digest(path)} for arm, path in options.arms.items()},
        "probe_sha256": digest(probe),
        "release": release_identity(options.release),
        "memory": options.memory,
        "reps": options.reps,
        "spinner": options.spinner,
        "cells": [list(cell) for cell in options.cell],
        "blocks": options.blocks,
        "required": list(options.require),
    }


def adopt_plan(out: pathlib.Path, wanted: dict) -> None:
    """Writes the plan of a new comparison, or refuses a run that differs from
    the one that the directory already holds."""
    path = out / timer_latency.MANIFEST
    if not path.exists():
        if any(out.glob("*/boot.json")):
            raise timer_latency.Refused(f"{out} holds boots but no {timer_latency.MANIFEST}")
        temporary = path.with_name(path.name + ".partial")
        temporary.write_text(json.dumps(wanted, indent=1) + "\n")
        temporary.rename(path)
        return
    held = timer_latency.load_manifest(out)
    different = sorted(k for k in held.keys() | wanted.keys() if held.get(k) != wanted.get(k))
    if different:
        raise timer_latency.Refused(
            f"the comparison in {out} was planned with another {', '.join(different)}: "
            "use another --out"
        )


def record(out: pathlib.Path, name: str, event: str, **details) -> None:
    with (out / timer_latency.ATTEMPTS).open("a") as stream:
        stream.write(json.dumps({"boot": name, "event": event, **details}) + "\n")


def set_aside(out: pathlib.Path, directory: pathlib.Path) -> None:
    """Keeps what a failed boot left, where no later attempt overwrites it."""
    if not directory.exists():
        return
    failed = out / "failed"
    failed.mkdir(exist_ok=True)
    name = directory.name.removesuffix(".partial")
    number = 1
    while (failed / f"{name}-{number}").exists():
        number += 1
    directory.rename(failed / f"{name}-{number}")


def sysctl(name: str) -> str:
    return subprocess.run(
        ["sysctl", "-n", name],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=10,
        check=True,
    ).stdout.strip()


def wait_for_memory() -> None:
    deadline = time.monotonic() + PRESSURE_LIMIT_SECONDS
    while int(sysctl("kern.memorystatus_vm_pressure_level")) > 1:
        if time.monotonic() > deadline:
            raise Failure("the host stayed under memory pressure")
        time.sleep(15)


def cpu_times(guest) -> tuple[int, int]:
    """All CPUs' time and idle time, from /proc/stat."""
    fields = [int(v) for v in guest.shell("head -n 1 /proc/stat").split()[1:9]]
    return sum(fields), fields[3] + fields[4]


def wait_until_quiet(guest) -> tuple[float, float]:
    """Waits for two windows in a row of an idle guest; the last share and the wait."""
    started = time.monotonic()
    quiet, share = 0, 1.0
    before = cpu_times(guest)
    while quiet < 2:
        if time.monotonic() - started > QUIET_LIMIT_SECONDS:
            raise Failure(f"the guest stayed busy ({share:.2f}) for {QUIET_LIMIT_SECONDS} s")
        time.sleep(QUIET_WINDOW_SECONDS)
        after = cpu_times(guest)
        total = after[0] - before[0]
        share = 1 - (after[1] - before[1]) / total if total else 1.0
        quiet = quiet + 1 if share < QUIET_SHARE else 0
        before = after
    return share, time.monotonic() - started


def trace_script(reps: int, spinner: str) -> str:
    """The traced run: the probe between a start and an end marker, then the
    trace and every CPU's counters.  Any step but the probe's own that fails
    ends the script before its last line."""
    enable = "; ".join(f"echo 1 > {TRACING}/events/{event}/enable" for event in EVENTS)
    return "; ".join(
        (
            "set -e",
            f"echo 0 > {TRACING}/tracing_on",
            f"echo mono > {TRACING}/trace_clock",
            f"echo {BUFFER_KB} > {TRACING}/buffer_size_kb",
            enable,
            f": > {TRACING}/trace",
            f"echo 1 > {TRACING}/tracing_on",
            f"echo tl-start > {TRACING}/trace_marker",
            "set +e",
            f"{PROBE_PATH} {reps} {spinner} > {PROBE_PATH}.txt",
            "echo probe=$?",
            "set -e",
            f"echo tl-end > {TRACING}/trace_marker",
            f"echo 0 > {TRACING}/tracing_on",
            f"grep -o '\\[mono\\]' {TRACING}/trace_clock",
            f"cat {TRACING}/trace > {PROBE_PATH}.trace",
            "echo cat=$?",
            f'for c in {TRACING}/per_cpu/cpu*; do echo "cpustats ${{c##*/}}"; cat $c/stats; done',
            "echo tl-done",
        )
    )


def check_probe_status(output: str) -> None:
    status = re.search(r"^probe=(\d+)", output, re.M)
    if status and int(status[1]) != 0:
        fault = TIMER_FAULTS.get(int(status[1]))
        if fault:
            raise BootFailed("fatal", fault)
        raise BootFailed("guest", f"the probe exited with status {status[1]}")


def keep_guest_log(
    guest, private: pathlib.Path, work: pathlib.Path, required: bool = False
) -> str | None:
    """Saves the launcher's log and the guest's own, and returns the first fault
    either holds.  A boot that is to count `required`s the guest's; one that has
    already failed takes it only if the guest still answers."""
    launcher = private / "emulator.log" if guest is None else guest.log
    text = launcher.read_text(errors="replace") if launcher.is_file() else ""
    if guest is not None:
        try:
            text += guest.log_text()
        except (Failure, subprocess.TimeoutExpired, OSError):
            if required:
                raise
    (work / "guest.log").write_text(text)
    found = FATAL.search(text)
    return found.group(0) if found else None


def prepare_timer_trace(guest, release: pathlib.Path | None) -> None:
    """Gives the shell root as a person does, in the release's Magisk app, and
    enables the two timer events, which then stay enabled."""
    app = SetupGuest(guest.adb, guest.serial, guest.process, guest.log)
    options = SimpleNamespace(release=boot_android.release_path(release))
    try:
        rooted.set_up_magisk_app(app, options)
        identity = rooted.grant_shell_su(app)
        if "uid=0" not in identity:
            raise Failure(f"su did not give root: {identity!r}")
        files = " ".join(f"{TRACING}/events/{event}/enable" for event in TIMER_EVENTS)
        enabled = app.su(
            f"echo 0 > {TRACING}/tracing_on; for f in {files}; do echo 1 > $f; done; cat {files}"
        )
        if enabled.split() != ["1"] * len(TIMER_EVENTS):
            raise Failure(f"the timer events did not enable: {enabled!r}")
    except RuntimeError as problem:
        reason = f"setting up root: {problem}"
        # The launcher's provisioning reads a hang as silence too, and its
        # failure is the guest's wherever else a boot provisions.
        if app.hung or isinstance(problem, boot_android.LauncherError):
            raise SetupStalled(reason) from problem
        raise Failure(reason) from problem
    guest.shell(f"am force-stop {rooted.MAGISK_PACKAGE}")
    guest.shell("input keyevent KEYCODE_HOME")


def pull(guest, remote: str, local: pathlib.Path) -> None:
    result = guest.adb_run("pull", remote, str(local), timeout=180)
    if result.returncode != 0:
        raise Failure(f"pull {remote} failed: {result.stdout[-500:]}")


def collect(guest, options, work: pathlib.Path, cpus: int) -> None:
    """Runs the probe under the trace and keeps the run's report, the probe's
    output and the trace.  Every adb step must succeed.  Once the report shows
    that the probe ran to its end, a failure raises TraceFailed; until then
    nothing shows that the guest did not stop the probe."""
    result = guest.adb_run(
        "shell", trace_script(options.reps, options.spinner), timeout=60 + 30 * options.reps
    )
    (work / "run.txt").write_text(result.stdout)
    check_probe_status(result.stdout)
    if "probe=0" not in result.stdout.split():
        raise Failure(
            f"the traced run exited {result.returncode} before the probe ended: "
            f"{result.stdout[-800:]}"
        )
    try:
        if result.returncode != 0:
            raise Failure(f"the traced run exited {result.returncode}: {result.stdout[-800:]}")
        timer_latency.check_trace_run(result.stdout, cpus)
        pull(guest, f"{PROBE_PATH}.txt", work / "probe.txt")
        pull(guest, f"{PROBE_PATH}.trace", work / "trace.txt")
    except subprocess.TimeoutExpired as problem:
        raise TraceFailed(f"timed out: {problem.cmd[:4]}") from problem
    except (Failure, timer_latency.Invalid, OSError) as problem:
        raise TraceFailed(str(problem)) from problem


def run_boot(
    options, adb: str, probe: pathlib.Path, directory: pathlib.Path, meta: dict, guests: Guests
) -> None:
    """One boot: settle, provision, trace the probe and keep what it gave.  A
    failure leaves the boot's `.partial` directory and raises BootFailed."""
    meta["load_start"] = None
    private = pathlib.Path(tempfile.mkdtemp(prefix="uml-tl-"))
    guests.expect(private)
    work = directory.with_name(directory.name + ".partial")
    work.mkdir()
    guest = None
    stage = "harness"
    try:
        wait_for_memory()
        meta["load_start"] = sysctl("vm.loadavg")
        started = time.monotonic()
        arm = SimpleNamespace(
            release=options.release,
            emulator=options.arms[meta["arm"]],
            adb_port=options.adb_port,
            cpus=meta["cpus"],
            memory=options.memory,
            engine=meta["engine"],
            boot_timeout=options.boot_timeout,
            root=True,
        )
        stage = "guest"
        guest = home.start_guest(
            arm, adb, private, on_start=guests.started, spawning=guests.deferred
        )
        meta["boot_seconds"] = round(time.monotonic() - started, 1)
        if guest.shell("nproc").strip() != str(meta["cpus"]):
            raise Failure("the guest does not have the vCPUs asked for")
        stage = "harness"
        prepare_timer_trace(guest, options.release)
        stage = "guest"
        time.sleep(home.SETTLE_SECONDS)
        boot_android.provision_guest(adb, guest.serial)
        guest.shell("svc power stayon true")
        stage = "harness"
        share, waited = wait_until_quiet(guest)
        meta.update(quiet_share=round(share, 3), quiet_seconds=round(waited, 1))
        meta["uname"] = guest.shell("uname -r").strip()
        meta["load_probe"] = sysctl("vm.loadavg")
        pushed = guest.adb_run("push", str(probe), PROBE_PATH, timeout=60)
        if pushed.returncode != 0:
            raise Failure(f"push failed: {pushed.stdout[-500:]}")
        guest.shell(f"chmod 755 {PROBE_PATH}")
        stage = "guest"
        collect(guest, options, work, meta["cpus"])
        guest.alive()
        fault = keep_guest_log(guest, private, work, required=True)
        if fault:
            raise BootFailed("fatal", f"the guest logged: {fault}")
        meta["load_end"] = sysctl("vm.loadavg")
    except (
        Failure,
        boot_android.LauncherError,
        subprocess.TimeoutExpired,
        subprocess.CalledProcessError,
        OSError,
    ) as problem:
        if isinstance(problem, subprocess.TimeoutExpired):
            reason = f"timed out: {problem.cmd[:4]}"
        else:
            reason = str(problem)
        fault = keep_guest_log(guest, private, work)
        if fault:
            raise BootFailed("fatal", f"the guest logged: {fault}; {reason}") from problem
        category = "harness" if isinstance(problem, TraceFailed) else stage
        # A guest that ended by itself is the guest's failure, whatever the
        # runner was doing to it.  So is a command that hung on a booted guest,
        # whose fault is not ruled out: collect() wraps those that follow the
        # probe's end.
        hung = (subprocess.TimeoutExpired, SetupStalled)
        if guest is not None and (guest.process.poll() is not None or isinstance(problem, hung)):
            category = "guest"
        raise BootFailed(category, reason) from problem
    finally:
        # A failure above goes on to the caller; the guest's record says more.
        unreaped = guests.stop()
    if unreaped:
        raise BootFailed("harness", unreaped)
    # Judging the boot now stops the run on evidence that cannot be judged,
    # before the boot counts as finished.
    try:
        timer_latency.judge_boot(
            (work / "probe.txt").read_text(), (work / "trace.txt").read_text(errors="replace"), meta
        )
    except timer_latency.Early as problem:
        raise BootFailed("fatal", str(problem)) from problem
    except timer_latency.Invalid as problem:
        raise BootFailed("harness", str(problem)) from problem
    with (work / "trace.txt").open("rb") as source, gzip.open(work / "trace.txt.gz", "wb") as sink:
        shutil.copyfileobj(source, sink)
    (work / "trace.txt").unlink()
    (work / "boot.json").write_text(json.dumps(meta, indent=1) + "\n")
    work.rename(directory)


def run_cells(options, adb: str, probe: pathlib.Path, manifest: dict, guests: Guests) -> None:
    """Runs every planned boot that --out does not hold yet."""
    out = options.out
    for engine, cpus in options.only or options.cell:
        for block in range(1, options.blocks + 1):
            for position, arm in enumerate(timer_latency.ORDERS[block % 2], 1):
                name = timer_latency.boot_name(engine, cpus, block, position, arm)
                directory = out / name
                if (directory / "boot.json").is_file():
                    timer_latency.check_boot(
                        manifest, name, json.loads((directory / "boot.json").read_text())
                    )
                    print(f"{name}: kept", flush=True)
                    continue
                # What an interrupted run left is kept, not overwritten.
                partial = out / f"{name}.partial"
                if partial.exists():
                    record(out, name, "failed", category="harness", reason="interrupted")
                    set_aside(out, partial)
                set_aside(out, directory)
                check_inputs(options, manifest, arm, "during the run")
                meta = {
                    "arm": arm,
                    "block": block,
                    "position": position,
                    "engine": engine,
                    "cpus": cpus,
                    "reps": options.reps,
                    "spinner": options.spinner,
                    "memory": options.memory,
                    "launcher_sha256": manifest["arms"][arm]["launcher_sha256"],
                    "probe_sha256": manifest["probe_sha256"],
                    "release": manifest["release"],
                }
                record(out, name, "started")
                try:
                    run_boot(options, adb, probe, directory, meta, guests)
                    check_inputs(options, manifest, arm, "during a boot")
                except BootFailed as problem:
                    record(out, name, "failed", category=problem.category, reason=problem.reason)
                    set_aside(out, partial)
                    raise
                except BaseException as problem:
                    record(out, name, "failed", category="harness", reason=repr(problem))
                    set_aside(out, partial if partial.exists() else directory)
                    raise
                record(out, name, "finished")
                print(
                    f"{name}: boot {meta['boot_seconds']} s, quiet after {meta['quiet_seconds']} s, "
                    f"load {meta['load_start']} to {meta['load_end']}",
                    flush=True,
                )


def parse_cell(text: str) -> tuple[str, int]:
    engine, _, cpus = text.partition(":")
    if engine not in ("gadgets", "jit") or not cpus.isdigit() or int(cpus) <= 0:
        raise argparse.ArgumentTypeError(f"{text!r} is not ENGINE:CPUS, such as jit:4")
    return engine, int(cpus)


def parse_statistics(text: str) -> list[str]:
    chosen = text.split(",")
    if not set(chosen) <= set(timer_latency.STATISTICS):
        raise argparse.ArgumentTypeError(f"{text!r}: choose among {timer_latency.STATISTICS}")
    return chosen


def parse_arguments(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--arm-a", required=True, type=pathlib.Path, help="control launcher")
    parser.add_argument("--arm-b", type=pathlib.Path, help="candidate launcher (default: arm A)")
    parser.add_argument("--release", type=pathlib.Path, help="installed Android release")
    parser.add_argument(
        "--out", required=True, type=pathlib.Path, help="the comparison's directory"
    )
    parser.add_argument(
        "--cell",
        action="append",
        type=parse_cell,
        metavar="ENGINE:CPUS",
        help="a planned cell, repeatable (default: gadgets:4)",
    )
    parser.add_argument(
        "--only",
        action="append",
        type=parse_cell,
        metavar="ENGINE:CPUS",
        help="run only these planned cells now, repeatable",
    )
    parser.add_argument("--blocks", type=int, default=DEFAULT_BLOCKS, help="blocks of each cell")
    parser.add_argument(
        "--require",
        type=parse_statistics,
        default=list(timer_latency.REQUIRED),
        help="the statistics whose rows decide the verdict (default: max,p50)",
    )
    parser.add_argument("--memory", default="4G")
    parser.add_argument("--reps", type=int, default=5, help="probe repetitions in each boot")
    parser.add_argument("--spinner", choices=("syscall", "compute"), default="syscall")
    parser.add_argument("--adb", default="adb")
    parser.add_argument(
        "--adb-port",
        type=int,
        default=slot_ports.slot_port(slot_ports.ADB_OFFSET, home.DEFAULT_ADB_PORT),
    )
    parser.add_argument("--boot-timeout", type=int, default=900)
    parser.add_argument("--clang", help="clang++ that builds the probe (default: on PATH)")
    parser.add_argument("--lld", help="ld.lld that links it (default: on PATH)")
    options = parser.parse_args(argv)
    if min(options.reps, options.blocks) <= 0:
        parser.error("counts must be positive")
    options.cell = options.cell or [parse_cell(c) for c in DEFAULT_CELLS]
    if len(set(options.cell)) != len(options.cell):
        parser.error("a cell is named twice")
    if options.only and not set(options.only) <= set(options.cell):
        parser.error("--only names a cell that --cell does not plan")
    options.arms = {"A": options.arm_a, "B": options.arm_b or options.arm_a}
    return options


def main(argv: list[str]) -> int:
    options = parse_arguments(argv)
    clang = options.clang or shutil.which("clang++")
    lld = options.lld or shutil.which("ld.lld")
    if not clang or not lld:
        print("--clang and --lld (or clang++ and ld.lld on PATH) build the probe", file=sys.stderr)
        return timer_latency.REFUSED
    scratch = pathlib.Path(tempfile.mkdtemp(prefix="uml-tlp-"))
    try:
        adb = str(boot_android.resolve_executable(options.adb, sdk_fallback=True))
        options.out.mkdir(parents=True, exist_ok=True)
        guests = Guests(options.out, adb)
        with guests.installed():
            try:
                check_left_behind(options.out)
                resolve_inputs(options)
                probe = build_probe(clang, lld, scratch)
                manifest = plan(options, probe)
                adopt_plan(options.out, manifest)
                run_cells(options, adb, probe, manifest, guests)
            finally:
                guests.stop()
    except Interrupted as stopped:
        name = signal.Signals(stopped.signum).name
        print(f"VERDICT INCONCLUSIVE: stopped by {name}", flush=True)
        return timer_latency.INCONCLUSIVE
    except timer_latency.Refused as problem:
        print(f"REFUSED: {problem}", file=sys.stderr)
        return timer_latency.REFUSED
    except BootFailed as problem:
        print(f"FAIL ({problem.category}): {problem.reason}", file=sys.stderr)
    except (Failure, boot_android.LauncherError, OSError) as problem:
        print(f"FAIL: {problem}", file=sys.stderr)
        return timer_latency.INCONCLUSIVE
    finally:
        shutil.rmtree(scratch, ignore_errors=True)
    # The verdict is the judge's, on everything the directory now holds.
    return timer_latency.main([str(options.out)])


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
