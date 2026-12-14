#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The guest a campaign worker runs its jobs on.

The guest is tools/boot_android.py on a fresh instance, one process group of
this runner's, started under the guest wrapper the campaign was given (a
command run as `WRAPPER... LABEL COMMAND...`, which may hold host capacity for
as long as the command runs) or directly. Run as a script, this file is that
command: it takes the guest's ports from the slot the wrapper holds, or from
its arguments, says which, and becomes boot_android.py.
"""

from __future__ import annotations

import contextlib
import dataclasses
import os
import re
import shutil
import signal
import subprocess
import sys
import threading
import time
from collections.abc import Callable
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPOSITORY = HERE.parents[3]
sys.path.insert(0, str(REPOSITORY / "tests/integration/support"))
import android_test_launcher  # noqa: E402
import aot_start  # noqa: E402
import cts_results  # noqa: E402
import cts_tradefed  # noqa: E402
import slot_ports  # noqa: E402

boot_android = android_test_launcher.boot_android
BOOT = REPOSITORY / "tools/boot_android.py"
PORTS = re.compile(r"^cts-session: adb-port ([0-9]+) vnc-port ([0-9]+)$", re.MULTILINE)
PROVISIONED = re.compile(r"^Guest (?:provisioned|was already provisioned)\.$", re.MULTILINE)
REFUSED = re.compile(
    r"^(?:boot_android\.py: .+|Android did not reach sys\.boot_completed\.)$", re.MULTILINE
)
ADB_TIMEOUT, BOOT_TIMEOUT = 1800, 1500
PRESSURE_WAIT_SECONDS = 30 * 60
# How long a guest may take to answer for its crash records, to power off and,
# asked a second time, to end. A campaign told to stop gives each only
# HURRY_SECONDS (twice to end): what ends it may kill the runner a minute later,
# and the guest, in a session of its own, would be left running.
RECORDS_SECONDS = 120
# The bound of each command that reads a guest's crash records just before the
# runner ends it: they are lost with the guest, and it is not waited on long.
LAST_RECORDS_SECONDS = 30
POWER_OFF_SECONDS = 150
TERMINATE_SECONDS = 90
HURRY_SECONDS = 8
# What keeps a guest awake, unlocked, silent and on an unrestricted network for
# the hours a campaign runs.
SETTINGS = (
    "svc power stayon true",
    "settings put system screen_off_timeout 2147483647",
    "settings put global stay_on_while_plugged_in 15",
    "input keyevent KEYCODE_WAKEUP",
    "wm dismiss-keyguard",
    "cmd lock_settings set-disabled true",
    "settings put system sound_effects_enabled 0",
    "settings put global restricted_networking_mode 0",
    "input keyevent KEYCODE_HOME",
    "logcat -b all -c",
)


class GuestError(Exception):
    """No usable guest came up."""


@dataclasses.dataclass(frozen=True)
class GuestSpec:
    """What every guest of one worker is started with."""

    release: Path
    release_id: str
    emulator: Path
    adb: str
    cpus: int
    memory: str
    wrapper: tuple[str, ...]
    label: str
    port_offset: int
    fallback_port: int
    port_stride: int
    slot_wait_seconds: float
    max_load: float | None = None


def boot_arguments(spec: GuestSpec, instance: Path) -> list[str]:
    return [
        "--release",
        str(spec.release),
        "--instance",
        str(instance),
        "--reset",
        "--provision",
        "--emulator",
        str(spec.emulator),
        "--adb",
        spec.adb,
        "--display",
        "vnc",
        "--width",
        "720",
        "--height",
        "1280",
        "--cpus",
        str(spec.cpus),
        "--memory",
        spec.memory,
        "--engine",
        "gadgets",
        "--audio-output",
        "null",
        "--adb-timeout",
        str(ADB_TIMEOUT),
        "--boot-timeout",
        str(BOOT_TIMEOUT),
    ]


def memory_pressure() -> int:
    """macOS's memory pressure level: 1 normal, 2 warning, 4 critical."""
    result = subprocess.run(
        ["sysctl", "-n", "kern.memorystatus_vm_pressure_level"],
        capture_output=True,
        text=True,
        timeout=30,
    )
    return int(result.stdout.strip() or 1) if result.returncode == 0 else 1


class Guest:
    """One boot of a fresh instance below `directory`, and its end."""

    def __init__(
        self, spec: GuestSpec, directory: Path, aot: bool, note: Callable[[str], None]
    ) -> None:
        self.spec, self.directory, self.aot, self.note = spec, directory, aot, note
        self.log_path = directory / "guest.log"
        self.instance = directory / "instance"
        self.process: subprocess.Popen[bytes] | None = None
        self.serial = ""
        self.started = 0.0
        # Every illegal-instruction line this guest has shown, and how much of
        # its console has been searched.
        self.sigill: list[str] = []
        self.console_read = 0
        # The job the guest is starting for or ran last, and who is told at
        # once of a line it has not shown before.
        self.job = ""
        self.on_sigill: Callable[[list[str]], None] | None = None
        self.stopping: threading.Event | None = None

    def scan(self, text: str) -> None:
        found = [line for line in cts_results.illegal_instructions(text) if line not in self.sigill]
        if not found:
            return
        found = list(dict.fromkeys(found))
        self.sigill += found
        if self.on_sigill is not None:
            self.on_sigill(found)

    def scan_console(self) -> str:
        """What the console has said since the last call, searched and returned."""
        data = self.log_bytes(self.console_read)
        self.console_read += len(data)
        text = data.decode("utf-8", "replace")
        self.scan(text)
        return text

    def hurried(self) -> bool:
        return self.stopping is not None and self.stopping.is_set()

    def log_bytes(self, offset: int = 0) -> bytes:
        try:
            with open(self.log_path, "rb") as log:
                log.seek(offset)
                return log.read()
        except FileNotFoundError:
            return b""

    def log_text(self) -> str:
        return self.log_bytes().decode("utf-8", "replace")

    def wait_for_host(self, stop: threading.Event) -> None:
        """No guest starts under memory pressure, nor, with a load bound, while
        the five-minute load is above it."""
        deadline = time.monotonic() + max(PRESSURE_WAIT_SECONDS, self.spec.slot_wait_seconds)
        while True:
            reason = None
            if memory_pressure() >= 2:
                reason = "host memory pressure"
            elif self.spec.max_load is not None and os.getloadavg()[1] > self.spec.max_load:
                reason = "host load"
            if reason is None:
                return
            if time.monotonic() > deadline or stop.wait(60):
                raise GuestError(f"no guest started: {reason}")

    def start(self, stop: threading.Event) -> None:
        self.stopping = stop
        self.wait_for_host(stop)
        self.directory.mkdir(parents=True, exist_ok=True)
        wrapper = [*self.spec.wrapper, self.spec.label] if self.spec.wrapper else []
        command = [
            *wrapper,
            sys.executable,
            "-B",
            str(Path(__file__).resolve()),
            str(self.spec.port_offset),
            str(self.spec.fallback_port),
            str(self.spec.port_stride),
            *boot_arguments(self.spec, self.instance),
        ]
        environment = {**os.environ, "DARWIN_UML_AOT": "1" if self.aot else "0"}
        with open(self.log_path, "wb") as log:
            self.process = subprocess.Popen(
                command,
                stdin=subprocess.DEVNULL,
                stdout=log,
                stderr=subprocess.STDOUT,
                env=environment,
                start_new_session=True,
            )
        try:
            self.wait_ready(stop)
        except BaseException:
            self.abandon()
            raise

    def abandon(self) -> None:
        """Ends a guest that did not become usable, searching what it left."""
        if self.serial and self.alive():
            with contextlib.suppress(OSError):
                self.collect_crashes(self.directory / "crash.txt")
        self.stop()
        self.scan_console()

    def wait_ready(self, stop: threading.Event) -> None:
        # The wrapper may queue for capacity before the command runs.
        deadline = time.monotonic() + self.spec.slot_wait_seconds
        booting = False
        while True:
            text = self.log_text()
            ports = PORTS.search(text)
            if ports and not booting:
                booting = True
                self.serial = f"127.0.0.1:{ports.group(1)}"
                deadline = time.monotonic() + ADB_TIMEOUT + BOOT_TIMEOUT + 600
            if booting and PROVISIONED.search(text):
                break
            refused = REFUSED.search(text)
            if refused:
                raise GuestError(refused.group(0))
            if not self.alive():
                raise GuestError(f"the guest process ended: {text.strip().splitlines()[-1:]}")
            if time.monotonic() > deadline:
                raise GuestError(
                    "the guest did not come up in time" if booting else "no guest capacity in time"
                )
            if stop.wait(5):
                raise GuestError("interrupted")
        self.check_aot(text)
        # The boot's own records, before the settings clear the log buffers.
        self.scan_console()
        self.collect_crashes(self.directory / "crash.txt")
        code, output = self.shell("; ".join(SETTINGS), timeout=120)
        if code != 0:
            raise GuestError(f"cannot set up the guest: {output.strip()[-300:]}")
        self.started = time.monotonic()

    def check_aot(self, text: str) -> None:
        """A guest asked for the ahead-of-time component runs with it, as a
        product does, or is no guest of this campaign."""
        record = aot_start.record(True if self.aot else False, text, final=False)
        if not self.aot:
            if record["entered"]:
                raise GuestError(
                    "the guest entered the ahead-of-time component it was told to leave out"
                )
            return
        problem = aot_start.problem(record, "DARWIN_UML_AOT=1")
        if problem:
            raise GuestError(problem)
        if record["release"] != self.spec.release_id:
            raise GuestError(
                f"the launcher's ahead-of-time component is for {record['release']}, not {self.spec.release_id}"
            )

    def adb(self, *words: str, timeout: float = 60) -> tuple[int, str]:
        try:
            result = subprocess.run(
                [self.spec.adb, "-s", self.serial, *words],
                stdin=subprocess.DEVNULL,
                capture_output=True,
                timeout=timeout,
            )
        except subprocess.TimeoutExpired:
            return 124, "adb timed out"
        return result.returncode, (result.stdout + result.stderr).decode("utf-8", "replace")

    def shell(self, command: str, timeout: float = 60) -> tuple[int, str]:
        return self.adb("shell", command, timeout=timeout)

    def alive(self) -> bool:
        return self.process is not None and self.process.poll() is None

    def usable(self) -> bool:
        """Whether tests may be started on this guest now."""
        return True

    def collect_crashes(self, destination: Path, bound: float = RECORDS_SECONDS) -> None:
        """Appends the guest's crash log since the last call to `destination`,
        and searches it and the dropbox. The dropbox keeps a native crash's
        tombstone across a restart of the guest, which no log buffer does, and
        the adb shell of a user build may read it. It only grows, so it is saved,
        beside `destination`, only when it holds an illegal instruction."""
        timeout = HURRY_SECONDS if self.hurried() else bound
        code, output = self.adb("logcat", "-b", "crash", "-d", timeout=timeout)
        if code == 0:
            with open(destination, "a") as file:
                file.write(output)
            self.scan(output)
            if not self.hurried():
                self.adb("logcat", "-b", "crash", "-c", timeout=timeout)
        code, output = self.shell("dumpsys dropbox --print", timeout=timeout)
        if code == 0 and cts_results.illegal_instructions(output):
            destination.with_name("dropbox.txt").write_text(output)
            self.scan(output)

    def last_records(self) -> None:
        """What the guest shows of a crash, read before the runner ends it."""
        with contextlib.suppress(OSError, subprocess.SubprocessError):
            self.collect_crashes(self.directory / "crash.txt", LAST_RECORDS_SECONDS)

    def wait_end(self, seconds: float) -> bool:
        assert self.process is not None
        try:
            self.process.wait(seconds)
        except subprocess.TimeoutExpired:
            return False
        return True

    def stop(self) -> None:
        """Powers the guest off, then ends the process group, then whatever is
        left below it; the instance is removed."""
        if self.process is None:
            return
        if self.alive():
            hurried = self.hurried()
            if self.serial:
                self.last_records()
                self.adb("shell", "reboot", "-p", timeout=HURRY_SECONDS if hurried else 30)
                self.wait_end(HURRY_SECONDS if hurried else POWER_OFF_SECONDS)
            if self.alive():
                # boot_android.py stops its guest when it is asked to end.
                try:
                    os.killpg(self.process.pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass
                if not self.wait_end(2 * HURRY_SECONDS if hurried else TERMINATE_SECONDS):
                    self.note(f"{self.spec.label}: the guest did not stop; killing its processes")
                    cts_tradefed.kill_tree(self.process)
                    if self.serial:
                        with contextlib.suppress(OSError, subprocess.SubprocessError):
                            boot_android.disconnect_adb(Path(self.spec.adb), self.serial)
        self.process = None
        shutil.rmtree(self.instance, ignore_errors=True)


def session_ports(offset: int, fallback_adb: int, stride: int) -> tuple[int, int]:
    """The adb and VNC ports of a guest: the pair at its offset in the slot the
    process holds (above the fixed fallback outside one), or, while another
    process listens there, the pair a multiple of `stride` higher."""
    for shift in range(0, slot_ports.PRIVATE_SERVER_FLOOR - 1 - offset, stride):
        adb, vnc = (
            slot_ports.slot_port(offset + shift + index, fallback_adb + shift + index)
            for index in (0, 1)
        )
        try:
            boot_android.ensure_loopback_port_available(adb)
            boot_android.ensure_loopback_port_available(vnc)
        except boot_android.LauncherError:
            continue
        return adb, vnc
    raise SystemExit("cts-session: no free pair of ports for the guest")


def session(arguments: list[str]) -> None:
    """The process a guest wrapper runs: PORT-OFFSET FALLBACK-ADB-PORT STRIDE, then
    boot_android options."""
    adb_port, vnc_port = session_ports(*(int(word) for word in arguments[:3]))
    print(f"cts-session: adb-port {adb_port} vnc-port {vnc_port}", flush=True)
    os.execv(
        sys.executable,
        [
            sys.executable,
            "-B",
            str(BOOT),
            *arguments[3:],
            "--adb-port",
            str(adb_port),
            "--vnc-port",
            str(vnc_port),
        ],
    )


if __name__ == "__main__":
    session(sys.argv[1:])
