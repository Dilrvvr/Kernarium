#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run a plan of steps against the test iPad through the automation kit, with step times.

A plan is a list of `Step`s. A kit step is the arguments of one
`Kernarium/scripts/ipad-automation.py` command, a pad is a wait while the
recorder listens, and a recorder step starts or stops the recorder. The runner
writes one record per step to `events.jsonl` (the fields `ear_clock.py`
reads), on the monotonic clock the recorder shares.

What the runner guarantees, whatever the plan says:

- Every kit command is validated against the kit's own parser before anything
  is sent (`validate_plan`); `siri` is refused, and an Andarium launch must
  name a test guest.
- The recorder is told which application is in front. It keeps video only
  while that application is in `ALLOWED_FRONT`; the runner says so before it
  pushes any step that takes another application to the front, or addresses
  one, and refreshes it at least every `HEARTBEAT_S` while it waits, so a
  driver that dies leaves the recorder to close its own gate.
- A failed step ends the main steps, and the cleanup steps then still run.

`DryTransport` and a virtual clock make a plan run without a device or a
recorder; a dry run is the default of `drive_b1.py`.
"""

from __future__ import annotations

import contextlib
import importlib.util
import io
import json
import re
import socket
import subprocess
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Protocol

REPOSITORY = Path(__file__).resolve().parents[2]
KIT_SCRIPT = REPOSITORY / "Kernarium/scripts/ipad-automation.py"
ANDARIUM = "com.imxieyi.andarium"
KERNARIUM = "com.imxieyi.Kernarium"
SETTINGS = "com.apple.Preferences"
SPRINGBOARD = "com.apple.springboard"
# The applications whose screen may be recorded; anything else (Settings, the
# home screen, a personal application) never is.
ALLOWED_FRONT = frozenset({ANDARIUM, KERNARIUM})
# How often the recorder is reminded while the runner waits; its own deadline
# (`RECORDER_TTL_S`) is a few times longer.
HEARTBEAT_S = 4.0
RECORDER_TTL_S = 15.0
GUEST_NAME = re.compile(r"[A-Za-z0-9_-]{1,64}")
PLACEHOLDER_DEVICE = "00000000-0000000000000000"
DRY_PUSH_S = 0.3
STEP_TIMEOUT_S = 90.0
# Commands that wait for the device or for a person get a longer limit than the
# rest: `start` is answered once sound is arriving, `stop` once the movies are
# finished, `authorize` once someone has answered macOS's two prompts.
RECORDER_SLOW_COMMAND_TIMEOUT_S = {"start": 30.0, "stop": 30.0, "quit": 30.0, "authorize": 300.0}

KIT = "kit"
PAD = "pad"
RECORDER = "recorder"


class PlanError(ValueError):
    """The plan breaks a rule; nothing was sent."""


@dataclass(frozen=True)
class Step:
    """One step. `front` is the application in front once it is done (None: unchanged)."""

    id: str
    kind: str
    argv: tuple[str, ...] = ()
    bundle: str | None = None
    front: str | None = None
    seconds: float = 0.0
    cleanup: bool = False
    note: str = ""


def kit_step(
    step_id: str,
    *argv: str,
    bundle: str | None = None,
    front: str | None = None,
    cleanup: bool = False,
    note: str = "",
) -> Step:
    return Step(step_id, KIT, tuple(argv), bundle, front, 0.0, cleanup, note)


def pad_step(step_id: str, seconds: float, note: str = "", cleanup: bool = False) -> Step:
    return Step(step_id, PAD, (), None, None, seconds, cleanup, note)


def recorder_step(step_id: str, command: str, *argv: str, cleanup: bool = False) -> Step:
    return Step(step_id, RECORDER, (command, *argv), None, None, 0.0, cleanup, "")


def load_kit() -> Any:
    spec = importlib.util.spec_from_file_location("ipad_automation", KIT_SCRIPT)
    if spec is None or spec.loader is None:
        raise PlanError(f"cannot load {KIT_SCRIPT}")
    module = importlib.util.module_from_spec(spec)
    sys.modules.setdefault("ipad_automation", module)
    spec.loader.exec_module(module)
    return module


def kit_argv(step: Step, device: str) -> list[str]:
    """The arguments after the script name for a kit step."""
    head = ["--device", device]
    if step.bundle:
        head += ["--bundle", step.bundle]
    return [*head, *step.argv]


def validate_step(kit: Any, step: Step) -> list[str]:
    """Problems with one step; the kit's own parser and command builder decide for kit steps."""
    if step.kind == PAD:
        return [] if step.seconds > 0 else [f"{step.id}: a pad needs seconds"]
    if step.kind == RECORDER:
        if not step.argv or step.argv[0] not in ("start", "stop", "mark"):
            return [f"{step.id}: unknown recorder command {step.argv[:1]}"]
        return []
    if step.kind != KIT or not step.argv:
        return [f"{step.id}: not a kit step"]
    problems = []
    if step.argv[0] == "siri":
        problems.append(f"{step.id}: siri is never used")
    if step.argv[0] in ("launch", "activate", "terminate") and step.front is None:
        problems.append(f"{step.id}: {step.argv[0]} changes what is in front; say which")
    if step.argv[0] == "launch" and step.bundle == ANDARIUM:
        names = [a.split("=", 1)[1] for a in step.argv if a.startswith("ANDARIUM_GUEST_INSTANCE=")]
        if not names or not GUEST_NAME.fullmatch(names[0]) or "--ordinary-vm" in step.argv:
            problems.append(
                f"{step.id}: an Andarium launch names a test guest, never the ordinary one"
            )
    captured = io.StringIO()
    try:
        with contextlib.redirect_stderr(captured):
            kit.build_command(kit.parse(kit_argv(step, PLACEHOLDER_DEVICE)))
    except SystemExit:
        problems.append(
            f"{step.id}: the kit refuses it: {captured.getvalue().strip().splitlines()[-1:]}"
        )
    except (ValueError, KeyError, OSError) as error:
        problems.append(f"{step.id}: the kit cannot build it: {error}")
    return problems


def validate_plan(steps: list[Step], kit: Any | None = None) -> list[str]:
    kit = kit or load_kit()
    problems: list[str] = []
    seen: set[str] = set()
    for step in steps:
        if step.id in seen:
            problems.append(f"{step.id}: the id is used twice")
        seen.add(step.id)
        problems += validate_step(kit, step)
    return problems


@dataclass
class Reply:
    ok: bool
    text: str = ""


class Clock(Protocol):
    def now_ns(self) -> int: ...

    def sleep(self, seconds: float) -> None: ...


class RealClock:
    def now_ns(self) -> int:
        return time.monotonic_ns()

    def sleep(self, seconds: float) -> None:
        time.sleep(seconds)


class VirtualClock:
    """A clock that only moves when told: a dry run takes no time."""

    def __init__(self, start_ns: int = 1_000_000_000_000) -> None:
        self._now = start_ns

    def now_ns(self) -> int:
        return self._now

    def sleep(self, seconds: float) -> None:
        self._now += round(seconds * 1e9)


class Transport(Protocol):
    def push(self, step: Step) -> Reply: ...


class DryTransport:
    """Sends nothing; takes `DRY_PUSH_S` of the clock for every command."""

    def __init__(self, clock: Clock) -> None:
        self.clock = clock
        self.pushed: list[list[str]] = []

    def push(self, step: Step) -> Reply:
        self.pushed.append(kit_argv(step, PLACEHOLDER_DEVICE))
        self.clock.sleep(DRY_PUSH_S)
        return Reply(True, "dry run")


class KitTransport:
    """Runs the kit's script. The device is the caller's: it comes from the
    kit's own environment variable (and the lease wrapper the caller names
    there); this class never chooses one."""

    def __init__(self, device: str | None = None, timeout_s: float = STEP_TIMEOUT_S) -> None:
        self.device = device
        self.timeout_s = timeout_s

    def command(self, step: Step) -> list[str]:
        head = [sys.executable, "-B", str(KIT_SCRIPT)]
        if self.device:
            head += ["--device", self.device]
        if step.bundle:
            head += ["--bundle", step.bundle]
        return [*head, *step.argv]

    def push(self, step: Step) -> Reply:
        try:
            done = subprocess.run(
                self.command(step),
                capture_output=True,
                text=True,
                timeout=self.timeout_s,
                stdin=subprocess.DEVNULL,
                check=False,
            )
        except (OSError, subprocess.TimeoutExpired) as error:
            return Reply(False, f"{type(error).__name__}: {error}")
        return Reply(done.returncode == 0, (done.stdout + done.stderr).strip()[-400:])


class Recorder(Protocol):
    def command(self, message: dict) -> dict: ...


class DryRecorder:
    """Takes the commands and answers like a recorder that accepted them."""

    def __init__(self, clock: Clock, allowed: frozenset[str] = ALLOWED_FRONT) -> None:
        self.clock = clock
        self.allowed = allowed
        self.sent: list[dict] = []
        self.open = False

    def command(self, message: dict) -> dict:
        self.sent.append(message)
        if message.get("cmd") == "front":
            self.open = message.get("bundle") in self.allowed
        elif message.get("cmd") == "stop":
            self.open = False
        return {"ok": True, "host_ns": self.clock.now_ns(), "open": self.open}


class SocketRecorder:
    """The recorder's control channel: JSON lines over a Unix-domain socket."""

    def __init__(self, path: str, timeout_s: float = 5.0) -> None:
        self.path = path
        self.timeout_s = timeout_s

    def command(self, message: dict) -> dict:
        timeout_s = max(
            self.timeout_s, RECORDER_SLOW_COMMAND_TIMEOUT_S.get(str(message.get("cmd")), 0.0)
        )
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as channel:
            channel.settimeout(timeout_s)
            channel.connect(self.path)
            channel.sendall((json.dumps(message) + "\n").encode("utf-8"))
            data = b""
            while not data.endswith(b"\n"):
                chunk = channel.recv(4096)
                if not chunk:
                    break
                data += chunk
        return json.loads(data.decode("utf-8")) if data.strip() else {"ok": False}


@dataclass
class RunResult:
    ok: bool
    records: list[dict] = field(default_factory=list)
    failed: str | None = None


class StepRunner:
    def __init__(
        self,
        steps: list[Step],
        transport: Transport,
        recorder: Recorder,
        clock: Clock,
        events: Path | None = None,
        recorder_dir: str = "",
    ) -> None:
        self.steps = steps
        self.transport = transport
        self.recorder = recorder
        self.clock = clock
        self.recorder_dir = recorder_dir
        self.front: str | None = None
        self.recording = False
        self.records: list[dict] = []
        self._events = events.open("w", encoding="utf-8") if events else None

    def _tell_recorder(self, bundle: str | None, log: list[dict]) -> None:
        sent = self.clock.now_ns()
        try:
            reply = self.recorder.command(
                {"cmd": "front", "bundle": bundle, "ttl_s": RECORDER_TTL_S}
            )
        except (OSError, ValueError) as error:
            reply = {"ok": False, "error": str(error)}
        log.append({"cmd": "front", "bundle": bundle, "t_mono_ns": sent, "reply": reply})

    def _wait(self, seconds: float, log: list[dict]) -> None:
        """Wait, reminding the recorder who is in front while it matters."""
        left = seconds
        while left > 1e-9:
            slice_s = min(left, HEARTBEAT_S)
            self.clock.sleep(slice_s)
            left -= slice_s
            if left > 1e-9 and self.front in ALLOWED_FRONT:
                self._tell_recorder(self.front, log)

    def _recorder_command(self, step: Step) -> tuple[bool, str]:
        command = step.argv[0]
        if command == "start" and not self.recorder_dir:
            return False, "no recorder folder"
        message: dict[str, Any] = {"cmd": command}
        if command == "start":
            message.update(dir=self.recorder_dir, allow=sorted(ALLOWED_FRONT), ttl_s=RECORDER_TTL_S)
        elif command == "mark":
            message["label"] = step.argv[1] if len(step.argv) > 1 else step.id
        try:
            reply = self.recorder.command(message)
        except (OSError, ValueError) as error:
            return False, str(error)
        return bool(reply.get("ok")), json.dumps(reply)[:300]

    def _run_step(self, step: Step) -> bool:
        log: list[dict] = []
        addressed = step.front or step.bundle
        if step.kind == KIT and addressed and addressed not in ALLOWED_FRONT:
            # Close the video gate before anything else is put in front or touched.
            self._tell_recorder(addressed, log)
            self.front = None
        started = self.clock.now_ns()
        ok, text = True, ""
        if step.kind == KIT:
            reply = self.transport.push(step)
            ok, text = reply.ok, reply.text
        elif step.kind == RECORDER:
            ok, text = self._recorder_command(step)
        done = self.clock.now_ns()
        record = {
            "step": step.id,
            "kind": step.kind,
            "op": step.argv[0] if step.argv else step.kind,
            "argv": list(step.argv),
            "bundle": step.bundle,
            "front": step.front,
            "cleanup": step.cleanup,
            "t_push_start_mono_ns": started,
            "t_push_done_mono_ns": done,
            "t_reply_mono_ns": done,
            "ok": ok,
            "reply": text,
        }
        if ok and step.kind == KIT and step.front is not None:
            self.front = step.front
        if ok and step.kind == KIT and self.front in ALLOWED_FRONT:
            # The push may have outlasted the recorder's deadline: open (again) now.
            self._tell_recorder(self.front, log)
        if step.kind == PAD:
            self._wait(step.seconds, log)
            record["t_push_done_mono_ns"] = record["t_reply_mono_ns"] = self.clock.now_ns()
        if ok and step.kind == RECORDER:
            self.recording = step.argv[0] == "start"
            if step.argv[0] == "stop":
                self.front = None
        record["recorder"] = log
        self.records.append(record)
        if self._events:
            self._events.write(json.dumps(record, ensure_ascii=False) + "\n")
            self._events.flush()
        return ok

    def run(self) -> RunResult:
        failed = None
        for step in (s for s in self.steps if not s.cleanup):
            if not self._run_step(step):
                failed = step.id
                break
        if failed is not None and self.recording:
            # Whatever failed, the recording ends before the cleanup begins.
            self._run_step(recorder_step("recorder-stop-after-failure", "stop", cleanup=True))
        for step in (s for s in self.steps if s.cleanup):
            if not self._run_step(step) and failed is None:
                failed = step.id
        if self._events:
            self._events.close()
        return RunResult(failed is None, self.records, failed)
