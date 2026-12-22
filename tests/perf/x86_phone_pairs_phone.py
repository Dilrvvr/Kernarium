# SPDX-License-Identifier: GPL-2.0-or-later
"""The connected phone x86_phone_pairs.py drives. It answers one boot with the
result file and the launcher's output, as the scripted phone of a dry run does
(x86_phone_pairs_script.py). Everything that touches a device is here."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse  # noqa: E402
import contextlib  # noqa: E402
import os  # noqa: E402
import pathlib  # noqa: E402
import re  # noqa: E402
import signal  # noqa: E402
import subprocess  # noqa: E402
import sys  # noqa: E402
import tempfile  # noqa: E402
import time  # noqa: E402
from collections.abc import Mapping  # noqa: E402

REPOSITORY = pathlib.Path(__file__).resolve().parents[2]
SUPPORT = REPOSITORY / "tests" / "integration" / "support"
sys.path.insert(0, str(SUPPORT))
import ios_device  # noqa: E402
import ios_device_reports  # noqa: E402
import ios_jit_debugger  # noqa: E402
import x86_phone_pairs_leg as leg  # noqa: E402

import kernarium  # noqa: E402

DEBUGGER = SUPPORT / "ios_jit_debugger.py"
PROCESS = "X86Pair"
# The debugger holds the console until the carrier says how the run ended.
ENDED = "Kernarium: runtime returned"
INSTALL_SECONDS = 600
SERVE_SECONDS = 900
FETCH_SECONDS = 300
# One look at the phone's processes, or the end of ours.
CHECK_SECONDS = 120
# A launcher's own bound lies this far beyond what it is asked to do, and the
# wait for it this far beyond its bound.
LAUNCHER_MARGIN_SECONDS = 120
WAIT_MARGIN_SECONDS = 60
# The status with which the device route and the kit refuse a command.
REFUSED_STATUS = 64
# What a launcher that ran over its bound gets to end, after each signal.
GRACE_SECONDS = (60, 20, 10)
# A phone whose report store is too full is launched on no further.
ReportsShort = ios_device_reports.ReportsShort
SHORT_STATUS = ios_device_reports.EXIT_REPORTS_SHORT


def add_arguments(parser: argparse.ArgumentParser) -> None:
    """The options that name the phone of a run and what reaches it."""
    parser.add_argument("--device", help="devicectl identifier or name (with the route, its name)")
    parser.add_argument(
        "--device-kit",
        default="",
        metavar="COMMAND",
        help="a command that takes `<seconds>` and then `jit-debug ...`, `files-copy ...`, "
        "`processes` or `app-terminate ...`, for a phone the debugger cannot reach from here",
    )
    ios_device_reports.add_arguments(parser)


class LauncherFailed(ios_device.DeviceError):
    def __init__(self, reason: str, status: int | None) -> None:
        super().__init__(reason)
        self.status = status


def redactor(device: str) -> ios_device.Redact:
    return ios_device.device_redactor(device)


def scrub(redact: ios_device.Redact, text: str) -> str:
    return redact.sub(ios_device.DEVICE_PLACEHOLDER, text.encode()).decode()


def route_record() -> dict | None:
    return ios_device.route_record(("boot seconds",))


def end_launcher(process: subprocess.Popen, first: signal.Signals) -> None:
    """End a launcher's own process group: first the signal its clean up
    handles, so that it closes the console it holds, then harder ones."""
    for number, grace in zip((first, signal.SIGTERM, signal.SIGKILL), GRACE_SECONDS, strict=True):
        with contextlib.suppress(OSError):
            os.killpg(process.pid, number)
        with contextlib.suppress(subprocess.TimeoutExpired):
            process.wait(grace)
            break
    # What it started and left behind.
    with contextlib.suppress(OSError):
        os.killpg(process.pid, signal.SIGKILL)
    process.wait(GRACE_SECONDS[-1])


class DevicePhone:
    """A connected phone. devicectl goes through the repository's device
    helpers, so the device route applies to it; what the route does not carry,
    the debugger, the copy out of the container and the process list, goes to
    ``kit`` when one is named: a command that takes ``<seconds>`` and then
    ``jit-debug ...``, ``files-copy BUNDLE SOURCE DESTINATION``, ``processes``
    or ``app-terminate BUNDLE``."""

    def __init__(
        self,
        options: argparse.Namespace,
        arms: Mapping[str, pathlib.Path],
        kit: list[str],
        redact: ios_device.Redact,
        bundle_id: str,
    ) -> None:
        self.options = options
        self.arms = arms
        self.kit = kit
        self.redact = redact
        self.application = ios_device.Application(
            bundle_id, ("KERNARIUM_", "X86PAIR_"), kernarium.RUNTIME_RESULT, PROCESS
        )
        self.checked = False
        self.note = ""

    def _slots(self) -> None:
        """The report store's check, once for each launch; raises ReportsShort."""
        if not self.checked:
            ios_device_reports.preflight(self.options, [self.application])
            self.checked = True

    def ready(self) -> str | None:
        """Why the phone takes no launch now; raises ReportsShort."""
        self.checked = False
        self._slots()
        state = ios_device.device_lock_state(self.options.device)
        if state == "locked":
            return "the phone is locked"
        if state != "unlocked":
            return "the lock state of the phone could not be read"
        return None

    def install(self, arm: str) -> None:
        self._slots()
        ios_device.install_app(self.options.device, self.arms[arm], INSTALL_SECONDS)

    def put_payload(self, path: pathlib.Path, name: str) -> None:
        self._slots()
        ios_device.copy_to_device(
            self.options.device, self.application, path, name, INSTALL_SECONDS
        )

    def sleep(self, seconds: float) -> None:
        time.sleep(seconds)

    def boot(
        self,
        arm: str,
        settings: Mapping[str, str],
        *,
        jit: bool,
        log: pathlib.Path,
    ) -> tuple[str, str]:
        """One boot of the installed arm: the result file and what the launcher
        printed. ``note`` then says what became of an application that did not
        come to its end."""
        self._slots()
        self.checked = False
        self.note = ""
        try:
            result, launcher = self._launched(settings, jit=jit, log=log)
        except ios_device.DeviceError as error:
            if getattr(error, "status", None) == REFUSED_STATUS:
                raise
            raise ios_device.DeviceError(f"{error}; {self._gone(log)}") from error
        lines = result.splitlines()
        if not any(map(leg.ENDED.fullmatch, lines)) and not any(map(leg.REFUSED.fullmatch, lines)):
            self.note = self._gone(log)
        return result, launcher

    def _launched(
        self, settings: Mapping[str, str], *, jit: bool, log: pathlib.Path
    ) -> tuple[str, str]:
        timeout = self.options.leg_timeout
        if not jit:
            ended: list[int] = []
            transcript = ios_device.run_device_console(
                self.options.device,
                self.application,
                settings,
                log / "console.log",
                timeout=timeout,
                stall_timeout=timeout,
                label="the x86 pair boot",
                redact=self.redact,
                ended=ended.append,
            )
            # A carrier that refuses to boot says so and exits with a status.
            if any(ended) and not any(map(leg.REFUSED.fullmatch, transcript.splitlines())):
                raise LauncherFailed(
                    f"the launch ended with status {ended[0]}; see {log / 'console.log'}", ended[0]
                )
            return transcript, transcript
        words = ["--bundle-id", self.application.bundle_id, "--process-name", PROCESS]
        for name, value in settings.items():
            words += ["--env", f"{name}={value}"]
        words += ["--hold-seconds", str(timeout), "--serve-timeout", str(SERVE_SECONDS)]
        words += ["--until", ENDED]
        if not self.kit:
            command = [sys.executable, "-B", str(DEBUGGER), "--device", self.options.device]
            command += ["--log", str(log), *words]
            if self.options.leave_device_reports:
                command.append("--leave-device-reports")
            # The helper closes its console, and with it the application, on an interrupt.
            self._tool(
                command,
                timeout + SERVE_SECONDS + LAUNCHER_MARGIN_SECONDS + WAIT_MARGIN_SECONDS,
                log / "debugger.log",
                "the debugger",
                first=signal.SIGINT,
            )
            launcher = "".join(_read(log / name) for name in ("jit-debugger.log", "lldb.log"))
            return _read(log / "console.log"), launcher
        bound = timeout + SERVE_SECONDS + LAUNCHER_MARGIN_SECONDS
        launcher = self._tool(
            [*self.kit, str(bound), "jit-debug", *words],
            bound + WAIT_MARGIN_SECONDS,
            log / "kit-jit-debug.log",
            "the kit's jit-debug",
        )
        # The kit prints the last lines of the console only.
        fetched = log / leg.RESULT_NAME
        self._tool(
            [
                *self.kit,
                str(FETCH_SECONDS),
                "files-copy",
                self.application.bundle_id,
                f"Documents/{leg.RESULT_NAME}",
                str(fetched),
            ],
            FETCH_SECONDS + WAIT_MARGIN_SECONDS,
            log / "kit-files-copy.log",
            "the kit's files-copy",
        )
        return _read(fetched), launcher

    def _tool(
        self,
        command: list[str],
        timeout: float,
        log: pathlib.Path,
        what: str,
        *,
        first: signal.Signals = signal.SIGTERM,
    ) -> str:
        """Run a launcher to its end; anything but status 0 is its refusal or
        failure, and ends the run. One still running after ``timeout`` is ended
        with all it started, ``first`` being the signal its clean up handles."""
        with tempfile.TemporaryFile() as captured:
            process = subprocess.Popen(
                command,
                stdin=subprocess.DEVNULL,
                stdout=captured,
                stderr=subprocess.STDOUT,
                start_new_session=True,
            )
            status = None
            try:
                with contextlib.suppress(subprocess.TimeoutExpired):
                    status = process.wait(timeout)
            finally:
                if process.returncode is None:
                    end_launcher(process, first)
                captured.seek(0)
                output = self.redact.sub(ios_device.DEVICE_PLACEHOLDER, captured.read())
                log.write_bytes(output)
        if status is None:
            raise LauncherFailed(f"{what} exceeded {timeout:.0f} seconds; see {log}", None)
        if status:
            raise LauncherFailed(f"{what} ended with status {status}; see {log}", status)
        return output.decode("utf-8", errors="replace")

    def _gone(self, log: pathlib.Path) -> str:
        """After a launch that did not come to its end: what became of our
        application, ending it when it still runs, and nothing else."""
        try:
            if not self._runs(log):
                return "the application is gone from the phone"
            self._end(log)
            if not self._runs(log):
                return "the application was still running and was ended"
            return "the application still runs: end it on the phone"
        except (ios_device.DeviceError, OSError, subprocess.SubprocessError) as error:
            reason = scrub(self.redact, str(error))
            return f"whether the application still runs could not be checked: {reason}"

    def _runs(self, log: pathlib.Path) -> bool:
        bundle = self.application.bundle_id
        if not self.kit:
            return bool(ios_jit_debugger.bundle_pids(self.options.device, bundle))
        listing = self._tool(
            [*self.kit, str(CHECK_SECONDS), "processes"],
            CHECK_SECONDS + WAIT_MARGIN_SECONDS,
            log / "kit-processes.log",
            "the kit's processes",
        )
        if "installed: " not in listing:
            raise ios_device.DeviceError("the kit did not list the processes")
        return re.search(rf"^pid=[0-9]+ bundle={re.escape(bundle)} ", listing, re.M) is not None

    def _end(self, log: pathlib.Path) -> None:
        bundle = self.application.bundle_id
        if self.kit:
            self._tool(
                [*self.kit, str(CHECK_SECONDS), "app-terminate", bundle],
                CHECK_SECONDS + WAIT_MARGIN_SECONDS,
                log / "kit-app-terminate.log",
                "the kit's app-terminate",
            )
            return
        for pid in ios_jit_debugger.bundle_pids(self.options.device, bundle):
            subprocess.run(
                ios_device.device_command(
                    "device",
                    "process",
                    "terminate",
                    "--device",
                    self.options.device,
                    "--pid",
                    str(pid),
                ),
                stdin=subprocess.DEVNULL,
                capture_output=True,
                timeout=CHECK_SECONDS,
                check=True,
            )


def _read(path: pathlib.Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except FileNotFoundError:
        return ""
