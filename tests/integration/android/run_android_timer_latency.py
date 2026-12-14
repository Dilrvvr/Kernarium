#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Measure added guest timer latency between two launchers in an Android guest.

Each launcher (tools/boot_android.py's --emulator) carries one kernel; arm A is
the control and arm B the candidate, and A/A is the same launcher twice.  A
block is four boots, ABBA or BAAB by turns, each on a fresh data disk.  Both
arms are prepared alike: after sys.boot_completed the guest settles, is
provisioned, keeps its screen on and is waited for until it is idle.  Then the
probe (tests/integration/kernel/timer_latency_probe.cpp, built here with the
host's clang++ and ld.lld) runs as the shell user under a kernel trace of
sched_switch and sched_waking on the monotonic clock, the probe's own.
timer_latency.py judges the blocks.

A boot that finished is kept in --out and not run again, so an interrupted run
resumes.  One guest runs at a time, every wait has a deadline, the guest is
stopped on any exit and is reached through the shared adb server, always named
with `-s`.
usage: run_android_timer_latency.py --arm-a BIN [--arm-b BIN] --out DIR
"""

from __future__ import annotations

import argparse
import gzip
import json
import pathlib
import re
import shutil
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
import slot_ports  # noqa: E402

import timer_latency  # noqa: E402

boot_android = home.boot_android
Failure = home.Failure

PROBE_PATH = "/data/local/tmp/timer-latency"
TRACING = "/sys/kernel/tracing"
EVENTS = ("sched/sched_switch", "sched/sched_waking")
BUFFER_KB = 16384
QUIET_SHARE = 0.10
QUIET_WINDOW_SECONDS = 3
QUIET_LIMIT_SECONDS = 180
PRESSURE_LIMIT_SECONDS = 600
COMPILE_SECONDS = 240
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
    enable = "; ".join(f"echo 1 > {TRACING}/events/{event}/enable" for event in EVENTS)
    return (
        f"set -e; echo 0 > {TRACING}/tracing_on; echo mono > {TRACING}/trace_clock; "
        f"echo {BUFFER_KB} > {TRACING}/buffer_size_kb; {enable}; : > {TRACING}/trace; "
        f"echo 1 > {TRACING}/tracing_on; set +e; "
        f"{PROBE_PATH} {reps} {spinner} > {PROBE_PATH}.txt; echo probe=$?; "
        f"echo 0 > {TRACING}/tracing_on; grep -o '\\[mono\\]' {TRACING}/trace_clock; "
        f"cat {TRACING}/trace > {PROBE_PATH}.trace; echo cat=$?; "
        f"cat {TRACING}/per_cpu/cpu*/stats"
    )


def check_trace_run(output: str) -> None:
    for wanted in ("probe=0", "[mono]", "cat=0"):
        if wanted not in output.split():
            raise Failure(f"the traced run did not report {wanted}: {output[-800:]}")
    lost = re.findall(r"^(?:commit )?(?:overrun|dropped events): (\d+)", output, re.M)
    if not lost or any(int(v) for v in lost):
        raise Failure(f"the trace lost events: {output[-800:]}")


def pull(guest, remote: str, local: pathlib.Path) -> None:
    result = guest.adb_run("pull", remote, str(local), timeout=180)
    if result.returncode != 0:
        raise Failure(f"pull {remote} failed: {result.stdout[-500:]}")


def run_boot(options, adb: str, probe: pathlib.Path, directory: pathlib.Path, meta: dict) -> None:
    """One boot: settle, provision, trace the probe and keep what it gave."""
    wait_for_memory()
    meta["load_start"] = sysctl("vm.loadavg")
    started = time.monotonic()
    private = pathlib.Path(tempfile.mkdtemp(prefix="uml-tl-"))
    work = directory.with_name(directory.name + ".partial")
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir()
    guest = None
    try:
        arm = SimpleNamespace(
            release=options.release,
            emulator=options.arms[meta["arm"]],
            adb_port=options.adb_port,
            cpus=options.cpus,
            memory=options.memory,
            engine=options.engine,
            boot_timeout=options.boot_timeout,
        )
        guest = home.start_guest(arm, adb, private)
        meta["boot_seconds"] = round(time.monotonic() - started, 1)
        if guest.shell("nproc").strip() != str(options.cpus):
            raise Failure("the guest does not have the vCPUs asked for")
        time.sleep(home.SETTLE_SECONDS)
        boot_android.provision_guest(adb, guest.serial)
        guest.shell("svc power stayon true")
        share, waited = wait_until_quiet(guest)
        meta.update(quiet_share=round(share, 3), quiet_seconds=round(waited, 1))
        meta["uname"] = guest.shell("uname -r").strip()
        meta["load_probe"] = sysctl("vm.loadavg")
        pushed = guest.adb_run("push", str(probe), PROBE_PATH, timeout=60)
        if pushed.returncode != 0:
            raise Failure(f"push failed: {pushed.stdout[-500:]}")
        guest.shell(f"chmod 755 {PROBE_PATH}")
        output = guest.adb_run(
            "shell",
            trace_script(options.reps, options.spinner),
            timeout=60 + 30 * options.reps,
        ).stdout
        (work / "run.txt").write_text(output)
        check_trace_run(output)
        pull(guest, f"{PROBE_PATH}.txt", work / "probe.txt")
        pull(guest, f"{PROBE_PATH}.trace", work / "trace.txt")
        guest.alive()
        log = guest.log.read_text(errors="replace") + guest.log_text()
        (work / "guest.log").write_text(log)
        fatal = FATAL.search(log)
        if fatal:
            raise Failure(f"the guest logged: {fatal.group(0)}")
        meta["load_end"] = sysctl("vm.loadavg")
    finally:
        try:
            if guest is not None:
                home.stop(guest)
        finally:
            shutil.rmtree(private, ignore_errors=True)
    # Judging the boot now stops the run on evidence that cannot be judged,
    # before the boot counts as finished.
    timer_latency.judge_boot(
        (work / "probe.txt").read_text(), (work / "trace.txt").read_text(errors="replace"), meta
    )
    with (work / "trace.txt").open("rb") as source, gzip.open(work / "trace.txt.gz", "wb") as sink:
        shutil.copyfileobj(source, sink)
    (work / "trace.txt").unlink()
    (work / "boot.json").write_text(json.dumps(meta, indent=1) + "\n")
    work.rename(directory)


def parse_arguments(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--arm-a", required=True, type=pathlib.Path, help="control launcher")
    parser.add_argument("--arm-b", type=pathlib.Path, help="candidate launcher (default: arm A)")
    parser.add_argument("--release", type=pathlib.Path, help="installed Android release")
    parser.add_argument("--out", required=True, type=pathlib.Path, help="evidence directory")
    parser.add_argument("--cpus", type=int, default=4)
    parser.add_argument("--memory", default="4G")
    parser.add_argument("--engine", choices=("gadgets", "jit"), default="gadgets")
    parser.add_argument("--blocks", type=int, default=6, help="last block to run")
    parser.add_argument("--first-block", type=int, default=1)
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
    if min(options.cpus, options.reps, options.blocks, options.first_block) <= 0:
        parser.error("counts must be positive")
    options.arms = {"A": options.arm_a, "B": options.arm_b or options.arm_a}
    return options


def main(argv: list[str]) -> int:
    options = parse_arguments(argv)
    clang = options.clang or shutil.which("clang++")
    lld = options.lld or shutil.which("ld.lld")
    if not clang or not lld:
        print("--clang and --lld (or clang++ and ld.lld on PATH) build the probe", file=sys.stderr)
        return 2
    adb = str(boot_android.resolve_executable(options.adb, sdk_fallback=True))
    options.out.mkdir(parents=True, exist_ok=True)
    scratch = pathlib.Path(tempfile.mkdtemp(prefix="uml-tlp-"))
    try:
        probe = build_probe(clang, lld, scratch)
        for block in range(options.first_block, options.blocks + 1):
            for position, arm in enumerate(timer_latency.ORDERS[block % 2], 1):
                name = f"{options.engine}-{options.cpus}-b{block:02d}-{position}{arm}"
                directory = options.out / name
                if (directory / "boot.json").is_file():
                    print(f"{name}: kept", flush=True)
                    continue
                meta = {
                    "arm": arm,
                    "block": block,
                    "position": position,
                    "engine": options.engine,
                    "cpus": options.cpus,
                    "reps": options.reps,
                    "spinner": options.spinner,
                    "emulator": str(options.arms[arm]),
                }
                run_boot(options, adb, probe, directory, meta)
                print(
                    f"{name}: boot {meta['boot_seconds']} s, quiet after {meta['quiet_seconds']} s, "
                    f"load {meta['load_start']} to {meta['load_end']}",
                    flush=True,
                )
    except (Failure, boot_android.LauncherError, timer_latency.Invalid) as problem:
        print(f"FAIL: {problem}", file=sys.stderr)
        return 1
    except subprocess.TimeoutExpired as problem:
        print(f"FAIL: timed out: {problem.cmd[:4]}", file=sys.stderr)
        return 1
    finally:
        shutil.rmtree(scratch, ignore_errors=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
