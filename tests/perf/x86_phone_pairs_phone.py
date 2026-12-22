# SPDX-License-Identifier: GPL-2.0-or-later
"""The phone x86_phone_pairs.py drives: a connected one, or a scripted one for
a dry run. Both answer the same five questions and hand back one boot's result
file and launcher output."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse  # noqa: E402
import pathlib  # noqa: E402
import random  # noqa: E402
import subprocess  # noqa: E402
import sys  # noqa: E402
import time  # noqa: E402
from collections.abc import Mapping  # noqa: E402

REPOSITORY = pathlib.Path(__file__).resolve().parents[2]
SUPPORT = REPOSITORY / "tests" / "integration" / "support"
sys.path.insert(0, str(SUPPORT))
import ios_device  # noqa: E402
import ios_device_reports  # noqa: E402
import x86_phone_pairs_leg as leg  # noqa: E402

import kernarium  # noqa: E402

DEBUGGER = SUPPORT / "ios_jit_debugger.py"
PROCESS = "X86Pair"
# The debugger holds the console until the carrier says how the run ended.
ENDED = "Kernarium: runtime returned"
INSTALL_SECONDS = 600
SERVE_SECONDS = 900
FETCH_SECONDS = 300


class DevicePhone:
    """A connected phone. devicectl goes through the repository's device
    helpers, so the device route applies to it; what the route does not carry,
    the debugger and the copy out of the container, goes to ``kit`` when one is
    named: a command that takes ``<seconds> jit-debug ...`` and
    ``<seconds> files-copy BUNDLE SOURCE DESTINATION``."""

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

    def ready(self) -> str | None:
        """Why the phone takes no launch now; raises ReportsShort."""
        ios_device_reports.preflight(self.options, [self.application])
        if ios_device.device_lock_state(self.options.device) == "locked":
            return "the phone is locked"
        return None

    def install(self, arm: str) -> None:
        ios_device.install_app(self.options.device, self.arms[arm], INSTALL_SECONDS)

    def put_payload(self, path: pathlib.Path, name: str) -> None:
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
        printed."""
        timeout = self.options.leg_timeout
        if not jit:
            transcript = ios_device.run_device_console(
                self.options.device,
                self.application,
                settings,
                log / "console.log",
                timeout=timeout,
                stall_timeout=timeout,
                label="the x86 pair boot",
                redact=self.redact,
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
            self._tool(command, timeout + SERVE_SECONDS + 300, log / "debugger.log", "the debugger")
            launcher = "".join(_read(log / name) for name in ("jit-debugger.log", "lldb.log"))
            return _read(log / "console.log"), launcher
        bound = timeout + SERVE_SECONDS + 120
        launcher = self._tool(
            [*self.kit, str(bound), "jit-debug", *words],
            bound + 60,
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
            FETCH_SECONDS + 60,
            log / "kit-files-copy.log",
            "the kit's files-copy",
        )
        return _read(fetched), launcher

    def _tool(self, command: list[str], timeout: float, log: pathlib.Path, what: str) -> str:
        """Run a launcher to its end; anything but status 0 is its refusal or
        failure, and ends the run."""
        try:
            done = subprocess.run(
                command,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                timeout=timeout,
            )
            status, output = done.returncode, done.stdout
        except subprocess.TimeoutExpired as error:
            status, output = None, error.stdout or b""
        output = self.redact.sub(ios_device.DEVICE_PLACEHOLDER, output)
        log.write_bytes(output)
        if status is None:
            raise ios_device.DeviceError(f"{what} exceeded {timeout:.0f} seconds; see {log}")
        if status:
            raise ios_device.DeviceError(f"{what} ended with status {status}; see {log}")
        return output.decode("utf-8", errors="replace")


def _read(path: pathlib.Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except FileNotFoundError:
        return ""


class ScriptedPhone:
    """A phone that answers from a scenario, on a clock of its own.

    The scenario's keys, all optional: ``seed``, ``noise`` (a share), ``ratio``
    (new over control, every judged row), ``ratios`` (by row name),
    ``rows`` (the ``kernel arm`` names each program prints), ``faults`` (by the
    boot's number, from 1): refused-thermal, refused-charge, hot, stale,
    sigill, no-jit, failed, missing-row, locked."""

    def __init__(
        self,
        scenario: Mapping[str, object],
        programs: list[leg.Program],
        copies: int,
        warm: int,
    ) -> None:
        self.scenario = scenario
        self.programs = programs
        self.copies = copies
        self.warm = warm
        self.clock = 0.0
        self.boots = 0
        self.installed: str | None = None
        self.calls: list[str] = []

    def _fault(self, boot: int) -> str | None:
        faults = self.scenario.get("faults", {})
        return faults.get(str(boot))  # type: ignore[union-attr]

    def ready(self) -> str | None:
        return "the phone is locked" if self._fault(self.boots + 1) == "locked" else None

    def install(self, arm: str) -> None:
        self.installed = arm
        self.calls.append(f"install {arm}")

    def put_payload(self, path: pathlib.Path, name: str) -> None:
        self.calls.append("payload")

    def sleep(self, seconds: float) -> None:
        self.clock += seconds

    def boot(
        self,
        arm: str,
        settings: Mapping[str, str],
        *,
        jit: bool,
        log: pathlib.Path,
    ) -> tuple[str, str]:
        if arm != self.installed:
            raise ios_device.DeviceError(f"{arm} is not installed")
        self.boots += 1
        self.calls.append(f"boot {arm}")
        self.clock += 60
        fault = self._fault(self.boots)
        nonce = "0" if fault == "stale" else settings["X86PAIR_RUN"]
        lines = [f"X86PAIR:run {nonce}", "X86PAIR:device thermal=nominal charge=80"]
        launcher = ""
        if fault in ("refused-thermal", "refused-charge"):
            lines.append(f"X86PAIR:refused {fault.removeprefix('refused-')}")
            return "\n".join(lines) + "\n", launcher
        if jit and fault != "no-jit":
            lines.append("X86PAIR:jit ready")
            launcher = "prepared 0x100000000+0x1000000: 1024 pages in 0.5 s\n"
        status = {"sigill": leg.SIGILL_STATUS, "failed": 1}.get(fault or "", 0)
        for number, program in enumerate(self.programs):
            for copy in range(1, self.copies + 1):
                lines.append(f"X86PAIR:program {program.name} copy {copy} status {status}")
                rows = self.scenario.get("rows", ["control scalar", "sample native"])
                if fault == "missing-row" and (number, copy) == (0, 1):
                    rows = list(rows)[:-1]  # type: ignore[call-overload]
                for row in rows:  # type: ignore[union-attr]
                    lines += self._values(arm, program.name, str(row), copy)
        lines.append(f"UML_SESSION_EXIT:{status}")
        thermal = "serious" if fault == "hot" else "nominal"
        lines.append(f"X86PAIR:device-end thermal={thermal} charge=80")
        lines.append("Kernarium: runtime returned 0")
        return "\n".join(lines) + "\n", launcher

    def _values(self, arm: str, program: str, row: str, copy: int) -> list[str]:
        ratios = self.scenario.get("ratios", {})
        ratio = 1.0
        if arm == "new" and not row.startswith(f"{leg.CONTROL} "):
            name = f"{program} {row}"
            ratio = ratios.get(name, self.scenario.get("ratio", 1.0))  # type: ignore[union-attr]
        noise = float(self.scenario.get("noise", 0.002))  # type: ignore[arg-type]
        source = random.Random(
            f"{self.scenario.get('seed', 1)}:{self.boots}:{program}:{row}:{copy}"
        )
        lines = []
        for _ in range(self.warm + 3):
            value = 1_000_000 * ratio * (1 + noise * (2 * source.random() - 1))  # type: ignore[operator]
            lines.append(f"bench {row} batch=100 ns_per_call={round(value)}")
        return lines
