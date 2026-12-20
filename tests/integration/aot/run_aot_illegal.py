#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""An I8MM word of a rewritten library, run in an Android guest on a host
without FEAT_I8MM, is that thread's illegal instruction and nothing more.

The guest program (aot_guest_illegal.cpp) maps libvpx.so and jumps to the
first native I8MM word the AOT artifact's manifest lists for it. On such a
host the word's SIGILL is the guest's: the program catches it with the right
fault address, registers and code, a forked child with the default disposition
ends of SIGILL, and a process that keeps the crash reporter's handler dies of
SIGILL with the crash logged, while the guest stays up, its launcher keeps
running and a second application still starts. Neither the launcher's console
nor the guest may show the host's fault taken as a kernel-mode signal.

On a host with the extension the word is a valid instruction and the guest
sees the feature in /proc/cpuinfo: the test ends with status 77 (skipped).

Every wait has a deadline; the guest's launcher is stopped through its own
process on any exit, and the guest is reached through the shared adb server,
always named with `-s`.
"""

from __future__ import annotations

import argparse
import importlib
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

# A standalone runner must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
LAUNCHER = REPOSITORY / "tools" / "boot_android.py"
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
aot_start = importlib.import_module("aot_start")
slot_ports = importlib.import_module("slot_ports")

DEFAULT_ADB_PORT = 5595
SKIPPED = 77
LIBRARY = "/apex/com.android.media.swcodec/lib64/libvpx.so"
PROGRAM = "/data/local/tmp/libaotillegal.so"
CASE_SECONDS = 120
CRASH_REPORT_SECONDS = 120
TERMINATION_SIGNALS = (signal.SIGTERM, signal.SIGINT, signal.SIGHUP)
# What the host's fault taken as a kernel-mode one prints on the launcher's console.
HOST_FAULT = re.compile(r"Darwin POSIX signal=|Kernel mode signal|Kernel panic|Darwin UML panic")
CAUGHT = re.compile(
    r"^caught signo=4 code=1 addr=libvpx\+0x(?P<addr>[0-9a-f]+) "
    r"pc=libvpx\+0x(?P<pc>[0-9a-f]+) regs_ok=(?P<ok>[01])$",
    re.MULTILINE,
)
# The wait status of a child that ended of SIGILL: the signal, with the
# core-dump flag (0x80) when the guest's limits allow a dump.
CHILD = re.compile(r"^child_status=(?:4|132) sig=4$", re.MULTILINE)
# The crash line bionic logs, as a pattern that its own text in a logged command does not match.
FATAL = "Fatal signal 4 [(]SIGILL[)], code 1 [(]ILL_ILLOPC[)]"
TOMBSTONE = "signal 4 [(]SIGILL[)], code 1 [(]ILL_ILLOPC[)]"


class Failure(RuntimeError):
    pass


class Skipped(RuntimeError):
    pass


def manifest_offset(artifact: pathlib.Path) -> int:
    """The library offset of libvpx.so's first native I8MM word."""
    manifest = json.loads((artifact / "manifest.json").read_text(encoding="utf-8"))
    for library in manifest["libraries"]:
        if library["path"] == LIBRARY:
            native = library["i8mm"]["native"]
            if not native:
                raise Failure(f"{LIBRARY} has no native I8MM word in the artifact's manifest")
            return int(native[0][0])
    raise Failure(f"{LIBRARY} is not a library of the artifact")


class Device:
    def __init__(self, adb: str, serial: str) -> None:
        self.adb = adb
        self.serial = serial

    def run(self, *arguments: str, timeout: int = 30) -> subprocess.CompletedProcess:
        return subprocess.run(
            [self.adb, *arguments],
            text=True,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=timeout,
            check=False,
        )

    def connect(self) -> bool:
        try:
            self.run("connect", self.serial, timeout=15)
            state = self.run("-s", self.serial, "get-state", timeout=15)
        except subprocess.TimeoutExpired:
            return False
        return state.returncode == 0 and state.stdout.strip() == "device"

    def shell(self, command: str, timeout: int = 30) -> str:
        return self.run("-s", self.serial, "shell", command, timeout=timeout).stdout.strip()


def wait_booted(device: Device, seconds: int, guest: subprocess.Popen) -> None:
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if guest.poll() is not None:
            raise Failure(f"the launcher exited ({guest.returncode}) before the guest booted")
        try:
            if device.connect() and device.shell("getprop sys.boot_completed") == "1":
                return
        except subprocess.TimeoutExpired:
            pass
        time.sleep(2)
    raise Failure(f"the guest was not booted within {seconds} s")


def launcher_text(path: pathlib.Path) -> str:
    return path.read_text(encoding="utf-8", errors="replace")


def judge_console(path: pathlib.Path) -> None:
    text = launcher_text(path)
    entered = [line for line in aot_start.starts(text) if line["release"] is not None]
    if not entered:
        raise Failure(
            "the emulator did not enter the translated libraries (no 'Darwin AOT: entered')"
        )
    fault = HOST_FAULT.search(text)
    if fault:
        line = text[text.rfind("\n", 0, fault.start()) + 1 :].splitlines()[0]
        raise Failure(
            f"the launcher's console shows the host fault as a guest kernel fault: {line}"
        )


def run_case(device: Device, name: str, offset: int) -> str:
    command = (
        f"cd /data/local/tmp && AOT_ILLEGAL_CASE={name} AOT_ILLEGAL_OFFSET={offset:#x} "
        f"LD_PRELOAD={PROGRAM} /system/bin/toybox true; echo rc=$?"
    )
    return device.shell(command, timeout=CASE_SECONDS)


def check(device: Device, guest: subprocess.Popen, log: pathlib.Path, offset: int) -> None:
    features = device.shell("grep -m1 '^Features' /proc/cpuinfo")
    print(f"guest: {features}")
    if "i8mm" in features.split():
        raise Skipped("the guest sees I8MM: the host runs the word")
    judge_console(log)
    print(f"entered: {device.shell('getprop ro.build.fingerprint')}")

    out = run_case(device, "caught", offset)
    print(f"caught:\n{out}")
    match = CAUGHT.search(out)
    if match is None or int(match["addr"], 16) != offset or int(match["pc"], 16) != offset:
        raise Failure(f"the SIGILL handler did not see the word's own address {offset:#x}:\n{out}")
    if match["ok"] != "1":
        raise Failure(f"the registers at the fault are not the seeds:\n{out}")
    if "rc=0" not in out:
        raise Failure(f"the process did not go on after the caught fault:\n{out}")

    out = run_case(device, "child", offset)
    print(f"child:\n{out}")
    if CHILD.search(out) is None or "rc=0" not in out:
        raise Failure(f"the child did not end of SIGILL:\n{out}")

    counting = f"logcat -d -b all | grep -cE '{FATAL}'"
    before = int(device.shell(counting, 60) or "0")
    out = run_case(device, "die", offset)
    print(f"die:\n{out}")
    if "about to run the word" not in out or "rc=132" not in out:
        raise Failure(f"the process did not end of SIGILL (status 128+4):\n{out}")
    deadline = time.monotonic() + CRASH_REPORT_SECONDS
    while int(device.shell(counting, 60) or "0") <= before:
        if time.monotonic() >= deadline:
            raise Failure("logcat shows no fatal SIGILL (ILL_ILLOPC) for the process that died")
        time.sleep(3)
    print(f"logcat: {device.shell(f'logcat -d -b all | grep -E {FATAL!r} | tail -n 1', 60)}")
    # The crash reporter writes the tombstone after the process is gone.
    found = ""
    while not found:
        found = device.shell(f"grep -lE '{TOMBSTONE}' /data/tombstones/tombstone_[0-9][0-9]", 60)
        if not found and time.monotonic() >= deadline:
            raise Failure("no tombstone records the signal 4 (SIGILL), code 1 (ILL_ILLOPC)")
        if not found:
            time.sleep(3)
    print(f"tombstone: {found.splitlines()[-1]}")

    if guest.poll() is not None:
        raise Failure(f"the launcher exited ({guest.returncode}) after the faults")
    if device.shell("getprop sys.boot_completed") != "1":
        raise Failure("the guest no longer reports sys.boot_completed")
    started = device.shell("am start -W -a android.settings.SETTINGS", 120)
    print(f"second application: {started.splitlines()[-1] if started else ''}")
    if "Status: ok" not in started:
        raise Failure(f"a second application did not start:\n{started}")
    judge_console(log)


def stop_launcher(guest: subprocess.Popen) -> None:
    if guest.poll() is None:
        guest.send_signal(signal.SIGTERM)
        try:
            guest.wait(timeout=120)
        except subprocess.TimeoutExpired:
            guest.kill()
            guest.wait(timeout=30)


def terminate_on_signal(signum: int, _frame: object) -> None:
    for name in TERMINATION_SIGNALS:
        signal.signal(name, signal.SIG_IGN)
    raise SystemExit(128 + signum)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--release", type=pathlib.Path, required=True)
    parser.add_argument("--emulator", type=pathlib.Path)
    parser.add_argument("--adb", default="adb")
    parser.add_argument("--program", type=pathlib.Path, required=True, help="libaotillegal.so")
    parser.add_argument("--artifact", type=pathlib.Path, required=True, help="the AOT artifact")
    parser.add_argument("--engine", choices=("gadgets", "jit"))
    parser.add_argument(
        "--adb-port",
        type=int,
        default=slot_ports.slot_port(slot_ports.ADB_OFFSET, DEFAULT_ADB_PORT),
    )
    parser.add_argument("--cpus", type=int, default=4)
    parser.add_argument("--memory", default="4G")
    parser.add_argument("--boot-timeout", type=int, default=900)
    return parser


def main() -> int:
    options = build_parser().parse_args()
    adb = shutil.which(options.adb) or options.adb
    guest: subprocess.Popen | None = None
    for name in TERMINATION_SIGNALS:
        signal.signal(name, terminate_on_signal)
    serial = f"127.0.0.1:{options.adb_port}"
    with tempfile.TemporaryDirectory(prefix="aot-illegal-") as scratch_name:
        scratch = pathlib.Path(scratch_name)
        log = scratch / "launcher.log"
        try:
            offset = manifest_offset(options.artifact)
            launch = [
                sys.executable,
                str(LAUNCHER),
                "--instance",
                str(scratch / "instance"),
                "--release",
                str(options.release),
                "--adb",
                adb,
                "--adb-port",
                str(options.adb_port),
                "--display",
                "offscreen",
                "--cpus",
                str(options.cpus),
                "--memory",
                options.memory,
                "--audio-output=null",
                "--boot-timeout",
                str(options.boot_timeout),
            ]
            if options.emulator:
                launch += ["--emulator", str(options.emulator)]
            if options.engine:
                launch += ["--engine", options.engine]
            with open(log, "wb") as console:
                guest = subprocess.Popen(
                    launch,
                    stdin=subprocess.DEVNULL,
                    stdout=console,
                    stderr=subprocess.STDOUT,
                    env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1", "DARWIN_UML_AOT": "1"},
                )
            device = Device(adb, serial)
            wait_booted(device, options.boot_timeout, guest)
            pushed = device.run("-s", serial, "push", str(options.program), PROGRAM, timeout=60)
            if pushed.returncode != 0:
                raise Failure(f"pushing the program exited {pushed.returncode}:\n{pushed.stdout}")
            check(device, guest, log, offset)
            print("PASS")
            return 0
        except Skipped as why:
            print(f"SKIP: {why}")
            return SKIPPED
        except (Failure, subprocess.TimeoutExpired, OSError, KeyError, ValueError) as problem:
            print(f"FAIL: {problem!r}", file=sys.stderr)
            if log.is_file():
                print(
                    "launcher log tail:\n" + "\n".join(launcher_text(log).splitlines()[-30:]),
                    file=sys.stderr,
                )
            return 1
        finally:
            for name in TERMINATION_SIGNALS:
                signal.signal(name, signal.SIG_IGN)
            if guest is not None:
                stop_launcher(guest)
                subprocess.run(
                    [adb, "disconnect", serial],
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    timeout=30,
                    check=False,
                )


if __name__ == "__main__":
    raise SystemExit(main())
