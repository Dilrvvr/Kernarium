# SPDX-License-Identifier: GPL-2.0-or-later
"""The test device that carries the device rows of a campaign, and the guest it
runs a row on.

A device guest is Andarium on a connected iOS device, started with a test
guest of its own (never the ordinary virtual machine) by the harness settings
of tests/integration/support/andarium.py. The campaign's worker holds the
device lease for as long as it runs, checks before every guest that the device
is unlocked, has a free report slot and is at thermal state nominal (after a
guest ended, held without a break for NOMINAL_HOLD_SECONDS, and read nominal
again as the launch is prepared, or held again), launches the
installed build, reaches the guest's adbd through a loopback tunnel on the
shared adb server, and ends the guest with its test guest erased on every path.
A row the device cannot take is NOT RUN, with the reason (DeviceUnavailable).

Everything the worker does to the device itself goes through DeviceControl,
which the tests replace with a stand-in device, and every command through
DeviceControl.command.
"""

from __future__ import annotations

import argparse
import contextlib
import dataclasses
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import types
from collections.abc import Callable, Sequence
from pathlib import Path
from typing import Any

HERE = Path(__file__).resolve().parent
REPOSITORY = HERE.parents[3]
sys.path.insert(0, str(REPOSITORY / "tests/integration/support"))
sys.path.insert(0, str(REPOSITORY / "tools"))
import android_provision  # noqa: E402
import cts_guest  # noqa: E402
import ios_device  # noqa: E402
import ios_device_alert  # noqa: E402
import ios_device_reports  # noqa: E402

import andarium  # noqa: E402

# The state a thermal command prints as `thermal=STATE`.
THERMAL_TOKEN = re.compile(r"\bthermal=(\S*)")
THERMAL_STATES = ("nominal", "fair", "serious", "critical")
LSOF = shutil.which("lsof") or "/usr/sbin/lsof"
# How often an erase of a test guest is tried before it is left for the next run.
ERASE_ATTEMPTS = 3
# How long the erase of a campaign told to stop waits for the answer to its
# question about a system alert. A stopping worker gives every step of its end
# `cts_guest.HURRY_SECONDS` (the guest's own end twice that), because what
# ended the campaign may kill the runner a minute later: the question gets the
# longest of those steps, and an unanswered one refuses the erase.
HURRY_ASK_SECONDS = 2 * cts_guest.HURRY_SECONDS
# How long the device must read thermal nominal without a break after a guest
# ended before the next guest boots, and the least a run may set: the state
# lags a guest's heat, so one nominal reading right after the end proves nothing.
NOMINAL_HOLD_SECONDS = 10 * 60
# The line the Android runtime prints when it has composed the guest's cameras;
# a switch that is off, and an iOS access that is denied, both say "blocked".
CAMERA_LINE = re.compile(
    r"^Kernarium: cameras: layout .*?, (?:small|large) tier, (live|blocked), device turned",
    re.MULTILINE,
)
START_FAILURE = re.compile(r"^Andarium: cannot start the guest: [^\r\n]*", re.MULTILINE)
# The first-boot service that settles the guest's apps after its provisioning.
SETTLED = "getprop init.svc.kernarium_reclaim_boot_apps"
TEST_GUESTS = "Library/TestGuests"
# What a test guest's directory holds while it has a guest: its choices, its
# disk and its record.
GUEST_FILES = ("settings.json", "data.img", "instance.json")
# The Android camera mode of a row (cts_list.Module.camera) and the Camera
# switch of the test guest that gives it.
CAMERA_SWITCH = {"on": True, "blocked": False}
CAMERA_MODE = {"on": "live", "blocked": "blocked"}
# What the first start of a guest with no data does before Android is up.
INSTANCE_PREFIX = "ctscts"
# The language a test guest starts in. Andarium starts a guest that has not
# finished its first boot in the first language of the device that Android
# supports, and the suite's UI selectors are English text.
DEFAULT_LANGUAGE = "en"
LANGUAGE_TAG = re.compile(r"[A-Za-z]{2,3}(?:-[A-Za-z0-9]{2,8})*")


def language_arguments(tag: str) -> tuple[str, ...]:
    """The launch arguments that put the application's first language at `tag`,
    which is an Android language tag such as en or zh-Hans."""
    if LANGUAGE_TAG.fullmatch(tag) is None:
        raise ValueError(f"not a language tag: {tag!r}")
    return ("-AppleLanguages", f"({tag})")


class DeviceUnavailable(cts_guest.GuestError):
    """The device cannot take a job now: the job is NOT RUN, with this reason.
    A `fatal` reason is one a person must act on (an alert, a report store that
    is short, a camera that is not shared); the worker runs nothing more. The
    `status` is the exit status the device tools share for that reason, which
    the campaign ends with when it left rows NOT RUN for it."""

    def __init__(self, reason: str, *, fatal: bool = False, status: int | None = None) -> None:
        super().__init__(reason)
        self.reason, self.fatal, self.status = reason, fatal, status


@dataclasses.dataclass(frozen=True)
class DeviceSpec:
    """What every guest of the device worker is started with, and how long the
    worker waits for each step."""

    device: str
    app: Path
    adb: str
    iproxy: str
    release_id: str
    label: str
    cpus: int
    memory_mib: int
    port_base: int
    lease: tuple[str, ...] = ()
    lease_wait_seconds: float = 2 * 3600
    thermal: tuple[str, ...] = ()
    # The network relay program of a device that is not on this Mac's USB; it
    # replaces iproxy (Tunnel).
    relay: str = ""
    # The command that reaches the UI automation host, which the check for a
    # system alert asks (ios_device_alert); empty is the repository's own.
    automation: tuple[str, ...] = ()
    # The language every test guest starts in (`language_arguments`).
    language: str = DEFAULT_LANGUAGE
    lock_wait_seconds: float = 15 * 60
    # How long a device above nominal is waited for before a guest; after a
    # guest ended, the nominal hold comes on top.
    cooldown_seconds: float = 15 * 60
    # The least time between two guest boots, and how long the device must show
    # nominal after a boot before the first job's tests start.
    boot_gap_seconds: float = 5 * 60
    # After a guest ended, the next boot waits until the device has read nominal
    # without a break for this long (a reading above nominal starts it again).
    nominal_hold_seconds: float = NOMINAL_HOLD_SECONDS
    quiet_seconds: float = 3 * 60
    launch_seconds: float = 10 * 60
    boot_seconds: float = cts_guest.BOOT_TIMEOUT
    settle_seconds: float = 400
    active_seconds: float = 120
    heartbeat_seconds: float = 120
    heartbeats: int = 5
    poll_seconds: float = 2.0
    # How long a guest that the device's heat ends may take to power off before
    # the application is ended, and the pause between two tries of an erase.
    hot_off_seconds: float = 45
    erase_retry_seconds: float = 10
    lock_poll_seconds: float = 60
    cool_poll_seconds: float = 30
    # How long a guest serves jobs: then it is ended, and the row it was on
    # continues in a new guest, so that a long row loses at most this much.
    # `clock` is what the time a guest has served and the waits before a boot
    # are read from.
    guest_seconds: float = 2 * 3600
    clock: Callable[[], float] = time.monotonic
    # The campaign's options, which carry the device-report ones; a spec with
    # none counts the report slots and moves no report.
    reports: Any = None


def add_report_options(parser: argparse.ArgumentParser) -> None:
    """The options every device runner takes for the device's report slots."""
    ios_device_reports.add_arguments(parser)


def guest_record(camera: bool, cpus: int, memory_mib: int) -> dict[str, Any]:
    """The choices of a new test guest, as AndariumCore's Guest stores them
    (settings.json): the keys it must have, the Camera switch and the sizes. A
    key it may lack is left out and takes its default."""
    return {
        "cores": cpus,
        "memoryMiB": memory_mib,
        "capacityGiB": 8,
        "microphone": False,
        "includeInBackups": False,
        "camera": camera,
    }


def describe(error: BaseException) -> str:
    """A tool's failure by its exit status or kind alone: its own words can hold
    the device's selector or a path of this Mac, which no report may."""
    if isinstance(error, subprocess.CalledProcessError):
        return f"exit {error.returncode}"
    if isinstance(error, subprocess.TimeoutExpired):
        return "timed out"
    return type(error).__name__


def run(command: Sequence[str], timeout: float) -> subprocess.CompletedProcess[str]:
    """A bounded command; a timeout is returncode 124."""
    try:
        return subprocess.run(
            list(command),
            capture_output=True,
            text=True,
            errors="replace",
            stdin=subprocess.DEVNULL,
            timeout=timeout,
        )
    except subprocess.TimeoutExpired as error:
        out = error.stdout.decode(errors="replace") if isinstance(error.stdout, bytes) else ""
        return subprocess.CompletedProcess(list(command), 124, out or (error.stdout or ""), "")
    except OSError as error:
        return subprocess.CompletedProcess(list(command), 127, "", str(error))


class Lease:
    """The device lease, held while the worker runs. The command is run as
    `COMMAND... acquire LABEL SECONDS WAIT`, `renew LABEL SECONDS` and
    `release LABEL`; acquire exits 75 when the lease is not obtained in WAIT
    seconds, and renew and release refuse a label that does not hold it. A
    thread renews it, and `check` renews it before a device command; a renewal
    that fails means the lease is lost, and from then on the worker gives the
    device no command."""

    SECONDS = 3600
    RENEW_SECONDS = 60

    def __init__(
        self,
        command: Sequence[str],
        label: str,
        wait_seconds: float,
        note: Callable[[str], None],
        *,
        renew_seconds: float = RENEW_SECONDS,
    ) -> None:
        self.command, self.label, self.wait_seconds, self.note = command, label, wait_seconds, note
        self.renew_seconds = renew_seconds
        self.held = False
        self.lost = threading.Event()
        self.ended = threading.Event()
        self.renewer: threading.Thread | None = None

    def acquire(self, stop: threading.Event) -> None:
        if not self.command:
            raise DeviceUnavailable("there is no device lease command", fatal=True)
        self.lost.clear()
        self.ended.clear()
        process = subprocess.Popen(
            [*self.command, "acquire", self.label, str(self.SECONDS), str(int(self.wait_seconds))],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        deadline = time.monotonic() + self.wait_seconds + 120
        given_up = False
        try:
            while process.poll() is None:
                if stop.wait(2) or time.monotonic() > deadline:
                    given_up = True
                    break
        finally:
            if process.poll() is None:
                # Asked first, so the command can give up its place in a queue.
                process.terminate()
                try:
                    process.wait(15)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(30)
        # A grant stands even if the run was told to stop meanwhile: it is held
        # here, so that release gives it back.
        if process.returncode == 0:
            self.held = True
            self.renewer = threading.Thread(target=self.renew, name="lease", daemon=True)
            self.renewer.start()
        if given_up:
            if process.returncode != 0:
                # The command may have been granted the lease as it was ended.
                run([*self.command, "release", self.label], 120)
            raise DeviceUnavailable("the device lease was not obtained: interrupted or late")
        if process.returncode != 0:
            raise DeviceUnavailable(
                f"the device lease was not obtained in {int(self.wait_seconds / 60)} min "
                f"(exit {process.returncode})"
            )

    def renewal(self) -> list[str]:
        """The command that renews the lease."""
        return [*self.command, "renew", self.label, str(self.SECONDS)]

    def renew_once(self) -> None:
        result = run(self.renewal(), 120)
        if result.returncode != 0 and not self.ended.is_set():
            self.note(f"the device lease could not be renewed (exit {result.returncode})")
            self.lost.set()

    def renew(self) -> None:
        while not self.ended.wait(self.renew_seconds) and not self.lost.is_set():
            self.renew_once()

    def check(self) -> None:
        """Raises unless the lease is still this run's, which renewing it asks
        of its owner."""
        if self.held and not self.lost.is_set():
            self.renew_once()
        if self.lost.is_set():
            raise DeviceUnavailable("the device lease was lost", fatal=True)
        if not self.held:
            raise DeviceUnavailable("the device lease is not held", fatal=True)

    def release(self) -> None:
        """Always safe to call: it gives the lease back when it is held."""
        self.ended.set()
        if self.renewer is not None:
            self.renewer.join(5)
        if self.held:
            self.held = False
            result = run([*self.command, "release", self.label], 120)
            if result.returncode != 0:
                self.note(f"the device lease was not released (exit {result.returncode})")


class Tunnel:
    """The loopback tunnel from a port of this Mac to the guest's forward on the
    device, which a program keeps while the block runs: iproxy over USB, or the
    network relay of a device that is not on this Mac's USB (`network`)."""

    LISTEN_SECONDS = 15
    # Bounded ownership verification budget once a port is observed open; kept
    # as large as lsof needs on a loaded Mac instead of clamping to leftover
    # retry time.
    VERIFY_SECONDS = 20.0

    def __init__(
        self,
        program: str,
        device: str,
        port: int,
        log: Path,
        redact: Any,
        *,
        network: bool = False,
    ) -> None:
        # The USB form is iproxy's own. The network form is `PROGRAM DEVICE PORT`:
        # the program listens on this Mac's PORT itself (owns() reads its pid
        # off the listener) and carries what arrives to the guest's adbd over
        # the network, by whatever route it has to the device.
        self.command = (
            [program, device, str(port)] if network else [program, "-u", device, f"{port}:{port}"]
        )
        self.kind = "network relay" if network else "iproxy"
        self.port, self.log, self.redact = port, log, redact
        self.process: subprocess.Popen[bytes] | None = None

    @staticmethod
    def open(port: int) -> bool:
        with socket.socket() as probe:
            probe.settimeout(1)
            return probe.connect_ex(("127.0.0.1", port)) == 0

    def owns(self) -> bool:
        """Whether the port's listener is this tunnel's own process. An open port
        alone says nothing: another process may have taken it since it was
        looked at."""
        assert self.process is not None
        pid = str(self.process.pid)
        timeout = getattr(self, "_owns_timeout", self.VERIFY_SECONDS)
        found = run(
            [LSOF, "-nP", "-a", "-p", pid, f"-iTCP:{self.port}", "-sTCP:LISTEN", "-t"],
            timeout,
        )
        owned = pid in found.stdout.split()
        # lsof exits 0 with matching PIDs or 1 when no matching socket exists.
        # Timeouts (124), launch errors (127), other statuses, and exit 0 with
        # empty output are inconclusive, not proof that another process owns it.
        conclusive_negative = found.returncode == 1 or (
            found.returncode == 0 and bool(found.stdout.strip())
        )
        self._owns_inconclusive = not owned and not conclusive_negative
        self._owns_returncode = found.returncode
        return owned

    def running(self) -> bool:
        return self.process is not None and self.process.poll() is None

    def __enter__(self) -> Tunnel:
        if self.open(self.port):
            raise cts_guest.GuestError(f"port {self.port} on this Mac is already in use")
        self.output = self.log.open("wb")
        self.capture = ios_device.DeviceLog(self.output, self.redact)
        try:
            self.process = self.capture.start(self.command)
            deadline = time.monotonic() + self.LISTEN_SECONDS
            final_probe_done = False
            while True:
                if self.process.poll() is not None:
                    raise cts_guest.GuestError(
                        f"{self.kind} ended with status {self.process.returncode}"
                    )
                if time.monotonic() >= deadline:
                    if final_probe_done:
                        raise cts_guest.GuestError(
                            f"{self.kind} did not listen on port {self.port}"
                        )
                    # Always take one final readiness probe at the deadline.
                    final_probe_done = True
                if self.open(self.port):
                    # A probe begun before the deadline that finds the port open
                    # is finished and counted, with its own bounded verification
                    # budget (never attach on an open port alone).
                    verify_deadline = time.monotonic() + self.VERIFY_SECONDS
                    last_inconclusive = False
                    last_returncode = 0
                    while True:
                        verify_remaining = verify_deadline - time.monotonic()
                        if verify_remaining <= 0:
                            break
                        self._owns_timeout = min(self.VERIFY_SECONDS, verify_remaining)
                        self._owns_inconclusive = False
                        self._owns_returncode = 0
                        try:
                            owned = self.owns()
                        finally:
                            self._owns_timeout = self.VERIFY_SECONDS
                        if owned:
                            return self
                        last_inconclusive = bool(getattr(self, "_owns_inconclusive", False))
                        last_returncode = int(getattr(self, "_owns_returncode", 0))
                        if not last_inconclusive:
                            break
                        if self.process.poll() is not None:
                            if time.monotonic() >= deadline:
                                raise cts_guest.GuestError(
                                    f"{self.kind} did not listen on port {self.port}"
                                )
                            raise cts_guest.GuestError(
                                f"{self.kind} ended with status {self.process.returncode}"
                            )
                        if last_returncode == 127:
                            break
                        verify_remaining = verify_deadline - time.monotonic()
                        if verify_remaining <= 0:
                            break
                        time.sleep(min(0.1, verify_remaining))
                    if last_inconclusive:
                        raise cts_guest.GuestError(
                            f"{self.kind} ownership of port {self.port} could not be verified"
                        )
                    if time.monotonic() >= deadline:
                        raise cts_guest.GuestError(
                            f"{self.kind} did not listen on port {self.port}"
                        )
                    if self.process.poll() is not None:
                        raise cts_guest.GuestError(
                            f"{self.kind} ended with status {self.process.returncode}"
                        )
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    if final_probe_done:
                        raise cts_guest.GuestError(
                            f"{self.kind} did not listen on port {self.port}"
                        )
                    # A negative probe that began before the deadline already
                    # finished past it.
                    raise cts_guest.GuestError(f"{self.kind} did not listen on port {self.port}")
                time.sleep(min(0.1, remaining))
        except BaseException:
            self.__exit__()
            raise
        return self

    def __exit__(self, *_exception: object) -> None:
        try:
            process = self.process
            if process is not None and process.poll() is None:
                process.terminate()
                try:
                    process.wait(10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(10)
            with contextlib.suppress(ios_device.DeviceError, OSError):
                self.capture.finish()
        finally:
            self.output.close()


class DeviceControl:
    """What the worker does to the device: the checks before a guest, the test
    guest's files, the launch and the end of the application. The tests replace
    it with a stand-in."""

    def __init__(self, spec: DeviceSpec, note: Callable[[str], None]) -> None:
        self.spec, self.note = spec, note
        self.lease = Lease(spec.lease, spec.label, spec.lease_wait_seconds, note)
        # When the last guest was started, on the spec's clock.
        self.last_boot: float | None = None
        # Whether a guest ended since the device last held nominal for the
        # spec's hold: then the next boot waits for the hold.
        self.cooling = False
        # Whether the hold just completed is for the guest being prepared: the
        # check made right before its launch keeps it only while the device
        # still reads nominal.
        self.hold_completed = False
        self._redact: Any = None

    @property
    def redact(self) -> Any:
        if self._redact is None:
            try:
                self._redact = ios_device.device_redactor(self.spec.device)
            except ios_device.DeviceError as error:
                raise cts_guest.GuestError(str(error)) from None
        return self._redact

    def command(self, call: Callable[..., Any], *args: Any, **kwargs: Any) -> Any:
        """The one way a command reaches the device. Whatever ran since the
        lease was last asked about may have taken long enough to lose it, so
        its owner is asked again, right before `call` is made."""
        self.lease.check()
        return call(*args, **kwargs)

    def leave(self, console: Any) -> None:
        """Ends a console. Interrupting devicectl ends the application, a
        command to the device like any other: without the lease, devicectl is
        only detached, and the application is left to whoever holds the device
        now."""
        try:
            self.lease.check()
        except DeviceUnavailable:
            console.detach()
        console.__exit__(None, None, None)

    def lock_state(self) -> str:
        return ios_device.device_lock_state(self.spec.device)

    def system_alert(self, seconds: float | None = None) -> None:
        """A system alert covers the application until a person answers it: a
        device that shows one takes no job, and the worker runs nothing more. A
        host that cannot be asked is noted and the worker goes on. The client
        makes several device commands for the one question, so it renews the
        lease before each of them, and a renewal that fails ends it there.
        With `seconds` (a worker that is stopping) the host has that long to
        answer, and no answer in time is a refusal too."""
        try:
            ios_device_alert.require_no_system_alert(
                self.spec.device,
                host=self.spec.automation or None,
                before=self.lease.renewal(),
                note=self.note,
                **({} if seconds is None else {"seconds": seconds, "refuse_on_timeout": True}),
            )
        except ios_device_alert.SystemAlertUp as error:
            raise DeviceUnavailable(str(error), fatal=True) from None
        except ios_device_alert.QuestionTimedOut as error:
            raise DeviceUnavailable(str(error), fatal=True) from None
        except ios_device_alert.CommandRefused:
            self.note("the device lease could not be renewed during the system alert check")
            self.lease.lost.set()
            raise DeviceUnavailable("the device lease was lost", fatal=True) from None

    def require_cable(self) -> None:
        """iproxy reaches a device only over this Mac's USB cable. The network
        relay (`spec.relay`) reaches a device by its own route, so it is asked
        for no cable."""
        if self.spec.relay:
            return
        try:
            ios_device.require_usb_cable(self.spec.device, "iproxy")
        except ios_device.DeviceError as error:
            raise DeviceUnavailable(str(error), fatal=True) from None

    def thermal(self) -> str:
        """The device's thermal state from the thermal command: "unknown" unless
        there is one, it ends cleanly and all it prints agrees on one state."""
        if not self.spec.thermal:
            return "unknown"
        result = run([*self.spec.thermal], 120)
        found = set(THERMAL_TOKEN.findall(result.stdout))
        state = found.pop() if result.returncode == 0 and len(found) == 1 else ""
        return state if state in THERMAL_STATES else "unknown"

    def report_slots(self) -> bool:
        """Counts the device's diagnostic reports against the slots a run needs
        and moves none unless the run was asked to (a store that is short is a
        person's to deal with). True when it moved the store, which takes
        minutes."""
        chosen = self.spec.reports
        options = types.SimpleNamespace(
            device=self.spec.device,
            device_reports_dir=getattr(chosen, "device_reports_dir", None),
            leave_device_reports=getattr(chosen, "leave_device_reports", False),
            move_device_reports=getattr(chosen, "move_device_reports", False),
        )
        try:
            slots = ios_device_reports.preflight(
                options,
                [andarium.APPLICATION],
                emit=self.note,
                before_command=self.lease.check,
            )
            return slots.moved
        except ios_device_reports.ReportsShort as error:
            raise DeviceUnavailable(
                ios_device_reports.refusal_line(error),
                fatal=True,
                status=ios_device_reports.EXIT_REPORTS_SHORT,
            ) from None
        except ios_device.NotOnCable as error:
            # The mover's refusal names no device: it is the reason, as for iproxy.
            raise DeviceUnavailable(str(error), fatal=True) from None
        except (ios_device.DeviceError, OSError, subprocess.SubprocessError) as error:
            raise DeviceUnavailable(
                f"the device's reports could not be counted ({describe(error)})"
            ) from None

    def install(self) -> None:
        stage = "the application is not one this run installs"
        try:
            andarium.require_automation_app(self.spec.app)
            andarium.require_launched_identifier(self.spec.app)
            stage = "the application was not installed"
            ios_device.install_app(self.spec.device, self.spec.app, 900, self.lease.check)
        except (ios_device.DeviceError, OSError, subprocess.SubprocessError) as error:
            if isinstance(error, andarium.AndariumError):
                # What the check of the local application says, for its operator.
                self.note(str(error))
            raise DeviceUnavailable(f"{stage} ({describe(error)})") from None

    def copy_to_device(self, local: Path, remote: str) -> None:
        result = run(
            ios_device.device_command(
                "device", "copy", "to", "--device", self.spec.device,
                "--domain-type", "appDataContainer",
                "--domain-identifier", andarium.BUNDLE_ID,
                "--user", "mobile",
                "--source", str(local), "--destination", remote,
                "--quiet", "--timeout", "120",
            ),
            180,
        )  # fmt: skip
        if result.returncode != 0:
            raise cts_guest.GuestError(
                f"cannot copy {remote} to the device (exit {result.returncode})"
            )

    def instances(self) -> set[str]:
        """The names of the test guests the application still holds. An erased
        guest leaves its directory with a few bookkeeping files, so a guest is
        held while its choices or its data are."""
        result = run(
            ios_device.device_command(
                "device",
                "info",
                "files",
                "--device",
                self.spec.device,
                "--domain-type",
                "appDataContainer",
                "--domain-identifier",
                andarium.BUNDLE_ID,
                "--subdirectory",
                TEST_GUESTS,
                "--json-output",
                "-",
                "--quiet",
                "--timeout",
                "60",
            ),
            120,
        )
        try:
            if result.returncode != 0:
                raise ValueError
            files = json.loads(result.stdout)["result"]["files"]
            paths = [str(entry["relativePath"]).split("/") for entry in files]
            return {path[0] for path in paths if len(path) == 2 and path[1] in GUEST_FILES}
        except (ValueError, KeyError, TypeError):
            raise cts_guest.GuestError("the device did not list its test guests") from None

    def seed(self, instance: str, record: dict[str, Any]) -> None:
        """Creates the test guest with the given choices, before it first starts."""
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "settings.json"
            source.write_text(json.dumps(record, indent=1) + "\n")
            self.copy_to_device(source, f"{TEST_GUESTS}/{instance}/settings.json")

    def settings(self, aot: bool, instance: str, port: int) -> dict[str, str]:
        settings = andarium.settings_for(
            start="normal",
            erase=False,
            cpus=self.spec.cpus,
            memory_mib=self.spec.memory_mib,
            engine="gadgets",
            host_port=port,
            extra={
                andarium.INSTANCE_SETTING: instance,
                andarium.AOT_SETTING: "1" if aot else "0",
                "KERNARIUM_CAMERA_SOURCE": "host",
            },
        )
        andarium.require_test_instance(settings, "the worker")
        return settings

    def run_device_console(self, settings: dict[str, str], log: Path) -> Any:
        return ios_device.Console(
            self.spec.device,
            andarium.APPLICATION,
            settings,
            log,
            redact=self.redact,
            arguments=language_arguments(self.spec.language),
        )

    def tunnel(self, port: int, log: Path) -> Tunnel:
        if self.spec.relay:
            return Tunnel(self.spec.relay, self.spec.device, port, log, self.redact, network=True)
        # The program is not started for a device it cannot reach.
        self.require_cable()
        return Tunnel(self.spec.iproxy, self.spec.device, port, log, self.redact)

    def pids(self) -> set[int]:
        import ios_jit_debugger

        try:
            return ios_jit_debugger.application_pids(self.spec.device, "Andarium")
        except (ios_jit_debugger.DebuggerError, OSError, subprocess.SubprocessError):
            return set()

    def terminate(self, pid: int) -> None:
        run(
            ios_device.device_command(
                "device", "process", "terminate", "--device", self.spec.device, "--pid", str(pid)
            ),
            90,
        )

    def erase(self, instance: str, log: Path, ask_seconds: float | None = None) -> bool:
        """Erases a test guest: the application started with the erase setting
        and no start removes its data and its choices, and is ended. The
        launch is a start like any other, so a system alert refuses it, and so
        does the want of an answer within `ask_seconds`, when given."""
        self.command(self.system_alert, ask_seconds)
        settings = {
            andarium.INSTANCE_SETTING: instance,
            andarium.ERASE_SETTING: "1",
            andarium.HAPTICS_SETTING: andarium.HAPTICS_OFF,
        }
        before = self.command(self.pids)
        console = self.command(self.run_device_console, settings, log)
        self.command(console.__enter__)
        try:
            pid = None
            deadline = time.monotonic() + 120
            while time.monotonic() < deadline and console.running():
                new = self.command(self.pids) - before
                if new:
                    pid = max(new)
                    break
                time.sleep(self.spec.poll_seconds)
            gone = False
            for _ in range(30):
                try:
                    gone = instance not in self.command(self.instances)
                except DeviceUnavailable:
                    raise
                except cts_guest.GuestError:
                    gone = False
                if gone:
                    break
                time.sleep(self.spec.poll_seconds)
            if pid is not None:
                self.command(self.terminate, pid)
        finally:
            self.leave(console)
        return gone


class DeviceGuest(cts_guest.Guest):
    """One boot of a fresh test guest on the device, and its end."""

    def __init__(
        self,
        spec: DeviceSpec,
        control: DeviceControl,
        directory: Path,
        aot: bool,
        camera: str,
        note: Callable[[str], None],
        name: str,
        guests_file: Path,
    ) -> None:
        super().__init__(spec, directory, aot, note)  # type: ignore[arg-type]
        self.spec: DeviceSpec = spec
        self.control, self.camera, self.name, self.guests_file = control, camera, name, guests_file
        self.console: Any = None
        self.tunnel: Tunnel | None = None
        self.launched: set[int] = set()
        self.pid: int | None = None
        self.watched = 0
        self.thermal_stop = ""
        self.ready = 0.0
        self.time_stop = False
        self.powering = False
        self.returned = False
        self.heartbeat = 0.0
        self.misses = 0
        self.seeded = False
        self.erased = False
        # While the guest starts, heat and a start that failed end every command.
        self.starting = False
        # Whether the count of the reports moved the store, as the guest starts.
        self.moved = False
        # What kept the erase of this guest from being made, for the worker.
        self.refusal: DeviceUnavailable | None = None

    # -- before the guest -------------------------------------------------

    def wait(self, stop: threading.Event, seconds: float) -> None:
        if stop.wait(seconds):
            raise cts_guest.GuestError("interrupted")

    def check_lease(self) -> None:
        self.control.lease.check()

    def command(self, call: Callable[..., Any], *args: Any, **kwargs: Any) -> Any:
        """`DeviceControl.command` for this guest's commands. While the guest
        starts, the console is read after the lease and right before `call`: a
        device that warmed while the last command ran is asked nothing more."""

        def judged() -> Any:
            if self.starting and self.console is not None:
                self.guard()
            return call(*args, **kwargs)

        return self.control.command(judged)

    def owned(self) -> bool:
        """Whether the lease is still this run's, asked of its owner."""
        try:
            self.check_lease()
        except DeviceUnavailable:
            return False
        return True

    def cut(self) -> None:
        """Ends this Mac's way to the guest without touching the device: the
        tunnel and adb's entry for it."""
        tunnel, self.tunnel = self.tunnel, None
        if tunnel is None:
            return
        tunnel.__exit__()
        with contextlib.suppress(OSError, subprocess.SubprocessError):
            run([self.spec.adb, "disconnect", self.serial], 20)

    def adb(self, *words: str, timeout: float = 60) -> tuple[int, str]:
        """adb reaches a guest only through the tunnel this guest owns, and only
        under the lease. A lost lease fails a guest that is starting; one that
        is being ended only loses the command."""
        if self.tunnel is None or not self.tunnel.running():
            return 125, "no way to the guest"
        try:
            return self.command(super().adb, *words, timeout=timeout)
        except DeviceUnavailable:
            if self.starting:
                raise
            return 125, "no way to the guest"

    def usable(self) -> bool:
        """Whether tests may be started now: the lease is asked of its owner and
        the console read, after whatever took time since the guest started."""
        return self.owned() and self.alive()

    def wait_unlocked(self, stop: threading.Event) -> None:
        wait_unlocked(self.control, self.spec, stop)

    def wait_cool(self, stop: threading.Event, *, final: bool = False) -> bool:
        """At most one boot in `boot_gap_seconds`, and none unless the device is
        at nominal. After a guest ended it must have read nominal without a
        break for `nominal_hold_seconds`: a reading above nominal starts the
        hold again, and a device that does not manage it in time is refused.
        The `final` check, made as the launch is prepared, keeps a hold that
        completed before the preparation only while the device still reads
        nominal: a first reading of anything else (the device warmed while the
        guest was prepared) starts the hold again, within a bound of its own.
        True when it waited for another reading."""
        control, spec = self.control, self.spec
        last = control.last_boot
        waited = False
        if last is not None:
            self.wait(stop, max(0.0, last + spec.boot_gap_seconds - spec.clock()))
        kept = final and control.hold_completed
        control.hold_completed = False
        hold = spec.nominal_hold_seconds if control.cooling else 0.0
        started = spec.clock()
        deadline = started + spec.cooldown_seconds + hold
        since: float | None = None
        while True:
            state = self.command(control.thermal)
            now = spec.clock()
            if kept and state != "nominal":
                control.cooling = True
                hold = spec.nominal_hold_seconds
                deadline = started + spec.cooldown_seconds + hold
            if state == "nominal":
                since = now if since is None else since
                if now - since >= hold:
                    control.cooling = False
                    control.hold_completed = hold > 0 and not final
                    return waited
            else:
                since = None
            if now >= deadline:
                bound = int((deadline - started) / 60)
                if hold:
                    raise DeviceUnavailable(
                        f"the device did not hold thermal state nominal for {int(hold / 60)} min "
                        f"after the last guest ended within {bound} min (last reading {state}); "
                        "no guest was started"
                    )
                raise DeviceUnavailable(
                    f"the device was at thermal state {state} for {bound} min; no guest was started"
                )
            self.check_lease()
            self.wait(stop, spec.cool_poll_seconds)
            waited = True

    # -- the console ------------------------------------------------------

    def watch(self) -> str:
        """The console since the last watch: what it says of the guest's end and
        of the device's thermal state."""
        data = self.log_bytes(self.watched)
        # Whole lines only: a line the console is still writing is read next time.
        data = data[: data.rfind(b"\n") + 1]
        self.watched += len(data)
        text = data.decode("utf-8", "replace")
        self.scan(text)
        if andarium.runtime_result(text) is not None:
            self.returned = True
        for sample in andarium.thermal_samples(text):
            if sample.state != "nominal" and not self.thermal_stop:
                self.thermal_stop = sample.state
                self.note(f"{self.spec.label}: the device reached thermal state {sample.state}")
        return text

    def alive(self) -> bool:
        console = self.console
        if console is None:
            return False
        if self.control.lease.lost.is_set():
            self.cut()
            return False
        if not console.running() or (self.serial and self.tunnel is None):
            return False
        if self.tunnel is not None and not self.tunnel.running():
            return False
        self.watch()
        if self.returned or self.thermal_stop:
            self.power_down()
            return False
        if self.ready and self.spec.clock() - self.ready > self.spec.guest_seconds:
            if not self.time_stop:
                self.time_stop = True
                self.note(
                    f"{self.spec.label}: the guest served {int(self.spec.guest_seconds / 60)} min"
                )
            self.power_down()
            return False
        if self.serial and time.monotonic() - self.heartbeat > self.spec.heartbeat_seconds:
            self.heartbeat = time.monotonic()
            code, out = self.shell("echo alive", timeout=30)
            self.misses = 0 if code == 0 and "alive" in out else self.misses + 1
            if self.misses >= self.spec.heartbeats:
                self.note(f"{self.spec.label}: the guest has not answered adb {self.misses} times")
                return False
        return True

    def power_down(self) -> None:
        """Ends a guest the worker has decided to end, one that still runs, at
        once: its crash records are read, it is powered off and seen to be, and
        tradefed finds its device gone and writes the report of what it ran.
        Left running, the guest would go on serving tests, on a device that is
        too warm, until tradefed was cut off without a report."""
        if self.powering or self.returned or not self.serial:
            return
        if not self.owned():
            self.cut()
            return
        self.powering = True
        self.last_records()
        self.power_off(
            self.spec.hot_off_seconds if self.thermal_stop else cts_guest.POWER_OFF_SECONDS
        )

    def power_off(self, bound: float) -> None:
        """Asks the guest to power off and sees that it did. An application that
        still runs after `bound` is ended, under the lease, and one that even
        then runs loses its tunnel: no test goes on."""
        hurried = self.hurried()
        self.adb("shell", "reboot", "-p", timeout=cts_guest.HURRY_SECONDS if hurried else 30)
        if self.await_end(cts_guest.HURRY_SECONDS if hurried else bound):
            return
        self.note(f"{self.spec.label}: the guest did not power off; ending the application")
        self.end_application()
        if not self.await_end(cts_guest.HURRY_SECONDS):
            self.note(f"{self.spec.label}: the application still runs")
            self.cut()

    def await_end(self, seconds: float) -> bool:
        """Whether the launch ended, or its guest returned, within `seconds`."""
        deadline = time.monotonic() + seconds
        while self.console.running() and not self.returned:
            if time.monotonic() >= deadline:
                return False
            self.watch()
            time.sleep(self.spec.poll_seconds / 4)
        self.watch()
        return True

    def end_application(self) -> None:
        """Ends the application this guest launched, while the lease is held."""
        with contextlib.suppress(DeviceUnavailable):
            pid = self.pid if self.pid is not None else self.launch_pid()
            if pid is not None:
                self.command(self.control.terminate, pid)

    def guard(self) -> None:
        """Stops a start whose application ended, or could not start the guest."""
        text = self.watch()
        if self.control.lease.lost.is_set():
            raise DeviceUnavailable("the device lease was lost", fatal=True)
        if self.thermal_stop:
            raise cts_guest.GuestError(
                f"the device reached thermal state {self.thermal_stop} during the start"
            )
        failure = START_FAILURE.search(text) or START_FAILURE.search(self.log_text())
        if failure:
            raise cts_guest.GuestError(failure.group())
        if self.returned:
            raise cts_guest.GuestError("the guest ended on its own before it was used")
        if not self.console.running():
            raise cts_guest.GuestError("devicectl ended before the guest did")

    def wait_for(
        self, what: Callable[[], bool], seconds: float, stop: threading.Event, why: str
    ) -> None:
        deadline = time.monotonic() + seconds
        while not what():
            self.guard()
            if time.monotonic() >= deadline:
                raise cts_guest.GuestError(why)
            self.wait(stop, self.spec.poll_seconds)

    # -- start ------------------------------------------------------------

    def start(self, stop: threading.Event) -> None:
        self.stopping = stop
        self.directory.mkdir(parents=True, exist_ok=True)
        try:
            self.check_lease()
            self.wait_unlocked(stop)
            self.wait_cool(stop)
            self.command(self.control.system_alert)
            # A count that moved the store took minutes, as a hold does.
            self.moved = bool(self.command(self.control.report_slots))
            self.starting = True
            try:
                self.bring_up(stop)
            finally:
                self.starting = False
            self.ready = self.spec.clock()
        except BaseException:
            self.abandon()
            raise

    def bring_up(self, stop: threading.Event) -> None:
        control, spec = self.control, self.spec
        port = cts_guest.session_ports(0, spec.port_base, 2)[0]
        self.check_lease()
        remember(self.guests_file, self.name)
        # From here a guest may exist on the device, until an erase shows none.
        self.seeded = True
        self.command(
            control.seed,
            self.name,
            guest_record(CAMERA_SWITCH[self.camera], spec.cpus, spec.memory_mib),
        )
        settings = control.settings(self.aot, self.name, port)
        self.launched = self.command(control.pids)
        console = self.command(control.run_device_console, settings, self.log_path)
        # All that takes time before the launch is done: the device is asked
        # once more that it is at nominal, and a hold made before it is void
        # unless it still reads nominal.
        held = self.wait_cool(stop, final=True)
        # A wait or a move of the store may have lasted minutes: an alert may
        # have come up in it. With neither, the question of `start` stands.
        if held or self.moved:
            self.command(control.system_alert)
        control.last_boot = spec.clock()
        self.command(console.__enter__)
        self.console = console
        tunnel = self.command(control.tunnel, port, self.directory / "iproxy.log")
        self.command(tunnel.__enter__)
        # The port is this guest's only now: before this no adb command names it.
        self.tunnel, self.serial = tunnel, f"127.0.0.1:{port}"
        self.wait_for(
            lambda: any(s.phase == "start" for s in andarium.thermal_samples(self.log_text())),
            spec.launch_seconds, stop, "the application did not report the start of its run",
        )  # fmt: skip
        first = next(s for s in andarium.thermal_samples(self.log_text()) if s.phase == "start")
        if first.state != "nominal":
            raise cts_guest.GuestError(
                f"the device was at thermal state {first.state} at the launch"
            )
        self.wait_for(
            lambda: andarium.ADB_AUTH_OFF_LINE in self.log_text(),
            spec.launch_seconds, stop, "the application did not report ADB authorization off",
        )  # fmt: skip
        self.pid = self.launch_pid()
        self.wait_boot(stop)
        self.console.mark()
        self.check_aot(self.log_text())
        self.check_active(stop)
        self.check_camera(stop)
        self.settle(stop)
        self.scan_console()
        self.collect_crashes(self.directory / "crash.txt")
        code, output = self.shell("; ".join(cts_guest.SETTINGS), timeout=120)
        if code != 0:
            raise cts_guest.GuestError(f"cannot set up the guest: {output.strip()[-300:]}")
        self.quiet(stop)
        self.started = self.heartbeat = time.monotonic()

    def launch_pid(self) -> int | None:
        new = self.command(self.control.pids) - self.launched
        return max(new) if new else None

    def wait_boot(self, stop: threading.Event) -> None:
        """Until adb is a device and sys.boot_completed is 1."""
        deadline = time.monotonic() + self.spec.boot_seconds
        state = "not polled"
        while True:
            self.guard()
            self.command(run, [self.spec.adb, "connect", self.serial], 20)
            code, output = self.adb("get-state", timeout=20)
            state = output.strip() or "unreachable"
            if code == 0 and state == "device":
                code, output = self.shell("getprop sys.boot_completed", timeout=30)
                if code == 0 and output.strip() == "1":
                    # The query took time: the device may have warmed meanwhile.
                    self.guard()
                    return
            if time.monotonic() >= deadline:
                raise cts_guest.GuestError(
                    f"Android did not reach sys.boot_completed in {int(self.spec.boot_seconds)} s "
                    f"(adb: {state})"
                )
            self.wait(stop, self.spec.poll_seconds * 4)

    def check_aot(self, text: str) -> None:
        """The launch asked for the ahead-of-time component and says whether it
        entered it, or left it out and says so (andarium.aot_record)."""
        asked = {andarium.AOT_SETTING: "1" if self.aot else "0"}
        record = andarium.aot_record(asked, text, False, self.console.booted())
        problem = andarium.aot_problem(record)
        if problem:
            raise cts_guest.GuestError(problem)
        if not self.aot and record.get("entered"):
            raise cts_guest.GuestError(
                "the guest entered the ahead-of-time component it was told to leave out"
            )
        if self.aot and record.get("release") != self.spec.release_id:
            raise cts_guest.GuestError(
                f"the application's ahead-of-time component is for {record.get('release')}, "
                f"not {self.spec.release_id}"
            )

    def check_active(self, stop: threading.Event) -> None:
        """A system alert takes the application's focus until a person answers it."""
        deadline = time.monotonic() + self.spec.active_seconds
        while not andarium.application_is_active(self.log_text()):
            if time.monotonic() >= deadline:
                raise DeviceUnavailable(
                    "a system alert is waiting for a person to answer it on the device", fatal=True
                )
            self.guard()
            self.wait(stop, self.spec.poll_seconds)

    def check_camera(self, stop: threading.Event) -> None:
        """The guest's cameras are in the mode the row asks for."""
        want = CAMERA_MODE[self.camera]
        deadline = time.monotonic() + 60
        while (found := CAMERA_LINE.search(self.log_text())) is None:
            if time.monotonic() >= deadline:
                raise cts_guest.GuestError("the console did not say how the cameras were composed")
            self.guard()
            self.wait(stop, self.spec.poll_seconds)
        if found.group(1) != want:
            raise DeviceUnavailable(
                f"the guest's cameras are {found.group(1)}, not {want}: the test guest's Camera "
                "switch or the application's camera access is not as the row needs",
                fatal=True,
            )

    def settle(self, stop: threading.Event) -> None:
        """Provisions the guest as Setup Wizard's last step leaves it, then waits
        for the first boot's app work to end."""
        try:
            android_provision.provision(lambda command: self.shell(command, timeout=60)[1])
        except android_provision.ProvisionError as error:
            raise cts_guest.GuestError(str(error)) from None
        deadline = time.monotonic() + self.spec.settle_seconds
        while self.shell(SETTLED, timeout=30)[1].strip() != "stopped":
            if time.monotonic() >= deadline:
                break
            self.guard()
            self.wait(stop, 8)

    def quiet(self, stop: threading.Event) -> None:
        """No test starts before the device has shown nominal for the quiet time
        after the boot."""
        deadline = time.monotonic() + self.spec.quiet_seconds
        while time.monotonic() < deadline:
            self.guard()
            self.wait(stop, self.spec.poll_seconds)

    # -- end --------------------------------------------------------------

    def stop(self) -> None:
        """Reads the guest's crash records, powers it off, ends the application
        this lease launched, the tunnel and the console, and erases the test
        guest. With the lease lost nothing is done on the device."""
        console, tunnel = self.console, self.tunnel
        lost = (console is not None or self.seeded) and not self.owned()
        try:
            if console is not None and not lost:
                if self.serial and console.running() and not self.returned:
                    self.last_records()
                    self.power_off(cts_guest.POWER_OFF_SECONDS)
                if console.running():
                    self.end_application()
        finally:
            if console is not None:
                # The guest's heat outlasts it: the next boot waits for the hold.
                self.control.cooling = True
            tunnel = self.tunnel or tunnel
            self.console = self.tunnel = None
            with contextlib.suppress(ios_device.DeviceError, OSError):
                if console is not None:
                    self.control.leave(console)
            if tunnel is not None:
                tunnel.__exit__()
            if self.serial:
                with contextlib.suppress(OSError, subprocess.SubprocessError):
                    run([self.spec.adb, "disconnect", self.serial], 20)
            self.scan_console()
            if self.seeded and not lost:
                self.erase()

    def erase(self) -> None:
        """Erases the test guest and forgets its name once the device no longer
        lists it; a failure leaves the name, which keeps the campaign from
        passing until a later worker's sweep erased the guest."""
        hurried = self.hurried()
        log = self.directory / "erase.log"
        try:
            erased = erase_guest(
                self.control,
                self.spec,
                self.name,
                log,
                self.note,
                1 if hurried else ERASE_ATTEMPTS,
                hurried=hurried,
            )
        except DeviceUnavailable as error:
            # The device refused the launch (erase_guest said why): the name
            # stays, and the next worker's sweep or a person erases the guest.
            # The worker takes the reason as its own, so that no later row
            # waits out a hold to be refused for it again, and the campaign's
            # folder keeps it for the report of a run that has no later row.
            self.refusal = error
            refuse(self.guests_file, error.reason)
            return
        if erased:
            forget(self.guests_file, self.name)
            self.seeded = False


def erase_guest(
    control: DeviceControl,
    spec: DeviceSpec,
    name: str,
    log: Path,
    note: Callable[[str], None],
    attempts: int,
    *,
    hurried: bool = False,
) -> bool:
    """Erases a test guest while the lease is held, trying `attempts` times:
    True once the device no longer lists it. A device that refuses the launch
    (the lease is lost, a system alert is up, or, for a `hurried` worker, no
    answer about an alert within HURRY_ASK_SECONDS) is not tried again: the
    reason is noted and raised, for the caller to stop on or to leave the
    name."""
    for attempt in range(1, attempts + 1):
        try:
            control.lease.check()
            gone = control.erase(name, log, HURRY_ASK_SECONDS if hurried else None)
            # What was listed while the lease went is not accepted.
            control.lease.check()
            if gone:
                return True
            why = "the device still lists it"
        except DeviceUnavailable as error:
            note(f"{spec.label}: the test guest {name} was not erased: {error.reason}")
            raise
        except (cts_guest.GuestError, ios_device.DeviceError) as error:
            why = str(error)
        except (OSError, subprocess.SubprocessError) as error:
            why = describe(error)
        note(f"{spec.label}: the test guest {name} was not erased (try {attempt}): {why}")
        if attempt < attempts:
            time.sleep(spec.erase_retry_seconds)
    return False


def remember(path: Path, name: str) -> None:
    names = recorded(path)
    if name not in names:
        keep(path, sorted([*names, name]))


def forget(path: Path, name: str) -> None:
    names = sorted(set(recorded(path)) - {name})
    keep(path, names)
    if not names:
        with contextlib.suppress(OSError):
            why_path(path).unlink()


def why_path(path: Path) -> Path:
    """Where the reason the test guests of `path` were not erased is kept."""
    return path.with_name(path.name + ".why")


def refuse(path: Path, reason: str) -> None:
    """Keeps why the device would not erase the test guests `path` lists, where
    the verdict of the folder says it."""
    with contextlib.suppress(OSError):
        why_path(path).write_text(reason + "\n")


def unerased_why(path: Path) -> list[str]:
    """The reason the device would not erase the guests `path` lists, when it
    gave one and some are still listed."""
    try:
        text = why_path(path).read_text().strip()
    except OSError:
        return []
    return [text] if text and unerased(path) else []


def keep(path: Path, names: list[str]) -> None:
    temporary = path.with_name(path.name + ".new")
    temporary.write_text(json.dumps(names) + "\n")
    os.replace(temporary, path)


def unerased(path: Path) -> list[str]:
    """The test guests a campaign folder's runs may have left on the device; a
    list that cannot be read counts as one."""
    try:
        return [str(name) for name in json.loads(path.read_text())]
    except FileNotFoundError:
        return []
    except (OSError, ValueError, TypeError):
        return ["(the folder's list of test guests cannot be read)"]


def recorded(path: Path) -> list[str]:
    """The test guests this campaign made and has not erased."""
    try:
        return [str(name) for name in json.loads(path.read_text())]
    except (OSError, ValueError, TypeError):
        return []


def wait_unlocked(control: DeviceControl, spec: DeviceSpec, stop: threading.Event) -> None:
    """Until the device is unlocked, for a bounded time: only its owner unlocks it."""
    deadline = time.monotonic() + spec.lock_wait_seconds
    while True:
        state = control.command(control.lock_state)
        if state == "unlocked":
            return
        if time.monotonic() >= deadline:
            what = "locked" if state == "locked" else "not readable"
            raise DeviceUnavailable(
                f"the device was {what} for {int(spec.lock_wait_seconds / 60)} min "
                "(only its owner unlocks it)"
            )
        if stop.wait(spec.lock_poll_seconds):
            raise DeviceUnavailable("interrupted while the device was locked")


def open_device(
    control: DeviceControl,
    spec: DeviceSpec,
    stop: threading.Event,
    guests_file: Path,
    directory: Path,
    note: Callable[[str], None],
) -> None:
    """What the worker does before its first guest: takes the lease, waits for
    the device to be unlocked and free of a system alert, checks that iproxy
    can reach it, counts its report slots, installs the build and erases the
    test guests an earlier run of this folder left. It raises DeviceUnavailable,
    with the lease still held for `close_device`."""
    control.lease.acquire(stop)
    wait_unlocked(control, spec, stop)
    control.command(control.system_alert)
    control.command(control.require_cable)
    moved = control.command(control.report_slots)
    # Counting the reports may have moved a store, which takes minutes: an
    # alert may have come up. A count alone is as quick as the question.
    if moved:
        control.command(control.system_alert)
    control.command(control.install)
    for name in recorded(guests_file):
        note(f"{spec.label}: erasing the test guest {name} an earlier run left")
        log = directory / f"erase-{name}.log"
        if erase_guest(control, spec, name, log, note, ERASE_ATTEMPTS):
            forget(guests_file, name)


def close_device(control: DeviceControl) -> None:
    """Gives the device back; it never touches the device itself."""
    control.lease.release()
