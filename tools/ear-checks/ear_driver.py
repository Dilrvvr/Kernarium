#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run a plan of steps against the test iPad through the automation kit, with step times.

A plan is a list of `Step`s. A kit step is the arguments of one
`Kernarium/scripts/ipad-automation.py` command, a pad is a wait while the
recorder listens, and a recorder step starts or stops the recorder. The runner
writes one record per step to `events.jsonl` in the run's new folder, on the
monotonic clock the recorder shares. Every time limit is measured on the clock
that goes on while the Mac sleeps (`ear_files.limit_ns`).

This version is sound-only: no video is recorded, no `front` command is sent to
the recorder, and no media gate exists. The driver's `state --host` reading
stays strictly as a step precondition and evidence in the step's record (was
our app in front when the step began and ended? if not, the step is marked
`not_judged`).

What the runner guarantees, whatever the plan says:

- Every kit command is validated against the kit's own parser before anything
  is sent (`validate_plan`); `siri`, iOS Settings, screenshots, whole
  accessibility trees outside our two apps, and `state` outside our two apps
  are refused, and an Andarium launch must name a test guest.
- Automated recording carries a `run_id`, a `max_duration_s`, a control
  `lease_s`, `manual: false`, and a required capture `device` (only its short
  SHA-256 digest ever enters logs). An empty reply, closed socket or reply
  after its limit is ambiguous: `start` and `stop` are reconciled by `run_id`
  through `status`, `start` is never retried, and the recording counts as
  running until the recorder says otherwise.
- A successful acquisition step (such as `launch`) is recorded BEFORE the
  post-step foreground probe, so a failed probe still cleans up what the run
  acquired. Refused or lost `recorder-start` runs zero device cleanup.

`DryTransport` and a virtual clock make a plan run without a device or a
recorder; a dry run is the default of `drive_b1.py`.
"""

from __future__ import annotations

import contextlib
import hashlib
import importlib.util
import io
import json
import re
import socket
import subprocess
import sys
import threading
import time
import uuid
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Protocol

import ear_files

REPOSITORY = Path(__file__).resolve().parents[2]
KIT_SCRIPT = REPOSITORY / "Kernarium/scripts/ipad-automation.py"
ANDARIUM = "com.imxieyi.andarium"
KERNARIUM = "com.imxieyi.Kernarium"
SETTINGS = "com.apple.Preferences"
SPRINGBOARD = "com.apple.springboard"
ALLOWED_FRONT = frozenset({ANDARIUM, KERNARIUM})
STATE_RUNNING_FOREGROUND = 4
# Single shared freshness and timing constants (imported by ear_clock.py).
HEARTBEAT_S = 4.0
KEEPALIVE_S = 4.0
RECORDER_LEASE_S = 15.0
RECORDER_MAX_DURATION_S = 180.0
FRONT_PROBE_MAX_S = 5.0
SHA256_HEX = re.compile(r"[0-9a-f]{64}")
GUEST_NAME = re.compile(r"[A-Za-z0-9_-]{1,64}")
PLACEHOLDER_DEVICE = "00000000-0000000000000000"
DRY_CAPTURE_DEVICE = "dry-run-capture-device"
DRY_PUSH_S = 0.3
STEP_TIMEOUT_S = 90.0
RECORDER_SLOW_COMMAND_TIMEOUT_S = {"start": 30.0, "stop": 30.0, "quit": 30.0, "authorize": 300.0}

KIT = "kit"
PAD = "pad"
RECORDER = "recorder"


def window_label(first: str, last: str) -> str:
    """The name of the step, or run of steps, a clip and its verdict are of."""
    return first if first == last else f"{first}..{last}"


class PlanError(ValueError):
    """The plan breaks a rule; nothing was sent."""


class AmbiguousReplyError(OSError):
    """The recorder closed its socket or returned no reply; outcome is unknown."""


def device_digest(identifier: str) -> str:
    """Short one-way digest for logging a device identifier without printing it raw."""
    return "sha256:" + hashlib.sha256(identifier.encode("utf-8")).hexdigest()[:12]


def _scrub(text: str, secret: str) -> str:
    if not secret:
        return text
    return text.replace(secret, device_digest(secret))


@dataclass(frozen=True)
class Step:
    """One step. `front` names the expected foreground application after the step.

    `requires` names an earlier main step that must have succeeded before a
    cleanup step runs.
    """

    id: str
    kind: str
    argv: tuple[str, ...] = ()
    bundle: str | None = None
    front: str | None = None
    seconds: float = 0.0
    cleanup: bool = False
    note: str = ""
    requires: str | None = None


def kit_step(
    step_id: str,
    *argv: str,
    bundle: str | None = None,
    front: str | None = None,
    cleanup: bool = False,
    note: str = "",
    requires: str | None = None,
) -> Step:
    return Step(step_id, KIT, tuple(argv), bundle, front, 0.0, cleanup, note, requires)


def pad_step(step_id: str, seconds: float, note: str = "", cleanup: bool = False) -> Step:
    return Step(step_id, PAD, (), None, None, seconds, cleanup, note, None)


def recorder_step(
    step_id: str, command: str, *argv: str, cleanup: bool = False, requires: str | None = None
) -> Step:
    return Step(step_id, RECORDER, (command, *argv), None, None, 0.0, cleanup, "", requires)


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


def resolve_wired_ipad(list_fn=None) -> str:
    """Resolve the single wired iPad through devicectl; refuse 0 or >= 2 matches."""
    if list_fn is None:
        done = subprocess.run(
            ["xcrun", "devicectl", "list", "devices", "--json-output", "-"],
            capture_output=True,
            text=True,
            timeout=30,
            stdin=subprocess.DEVNULL,
            check=False,
        )
        if done.returncode != 0:
            raise PlanError("cannot list connected devices through devicectl")
        payload = json.loads(done.stdout)
    else:
        payload = list_fn()
    devices = payload.get("result", {}).get("devices", []) if isinstance(payload, dict) else []
    matches: list[str] = []
    for entry in devices:
        hw = entry.get("hardwareProperties") or {}
        conn = entry.get("connectionProperties") or {}
        device_type = str(hw.get("deviceType", "")).casefold()
        transport = str(conn.get("transportType", "")).casefold()
        tunnel = str(conn.get("tunnelState", "")).casefold()
        if device_type == "ipad" and transport == "wired" and tunnel != "unavailable":
            udid = hw.get("udid") or entry.get("identifier")
            if isinstance(udid, str) and udid:
                matches.append(udid)
    if len(matches) != 1:
        raise PlanError(f"expected exactly one wired iPad, found {len(matches)}")
    return matches[0]


def validate_step(kit: Any, step: Step) -> list[str]:
    """Problems with one step; enforces R3 boundaries and the kit's own parser."""
    if step.kind == PAD:
        return [] if step.seconds > 0 else [f"{step.id}: a pad needs seconds"]
    if step.kind == RECORDER:
        if not step.argv or step.argv[0] not in ("start", "stop", "mark"):
            return [f"{step.id}: unknown recorder command {step.argv[:1]}"]
        return []
    if step.kind != KIT or not step.argv:
        return [f"{step.id}: not a kit step"]
    problems = []
    op = step.argv[0]
    if step.bundle == SETTINGS or step.front == SETTINGS:
        problems.append(f"{step.id}: iOS Settings is never opened or addressed")
    if op == "siri":
        problems.append(f"{step.id}: siri is never used")
    if op == "screenshot":
        problems.append(f"{step.id}: screenshots are never taken by this driver")
    if op == "tree" and step.bundle not in ALLOWED_FRONT:
        problems.append(f"{step.id}: tree is forbidden outside our two apps")
    if op == "state" and step.bundle not in ALLOWED_FRONT:
        problems.append(f"{step.id}: state probe is forbidden outside our two apps")
    if op in ("launch", "activate", "terminate") and step.front is None:
        problems.append(f"{step.id}: {op} changes what is in front; say which")
    if op == "launch" and step.bundle == ANDARIUM:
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
    main_ids: set[str] = set()
    for step in steps:
        if step.id in seen:
            problems.append(f"{step.id}: the id is used twice")
        seen.add(step.id)
        if step.requires is not None and step.requires not in main_ids:
            problems.append(f"{step.id}: requires unknown or later main step {step.requires!r}")
        if not step.cleanup:
            main_ids.add(step.id)
        problems += validate_step(kit, step)
    return problems


@dataclass
class Reply:
    ok: bool
    text: str = ""


class Clock(Protocol):
    def now_ns(self) -> int: ...  # the media clock: step times against the recorder's

    def limit_ns(self) -> int: ...  # the clock of limits: sleep counts

    def sleep(self, seconds: float) -> None: ...


class RealClock:
    def now_ns(self) -> int:
        return time.monotonic_ns()

    def limit_ns(self) -> int:
        return ear_files.limit_ns()

    def sleep(self, seconds: float) -> None:
        time.sleep(seconds)


class VirtualClock:
    """A clock that only moves when told: a dry run takes no time."""

    def __init__(self, start_ns: int = 1_000_000_000_000) -> None:
        self._now = start_ns
        self._asleep = 0

    def now_ns(self) -> int:
        return self._now

    def limit_ns(self) -> int:
        return self._now + self._asleep

    def sleep(self, seconds: float) -> None:
        self._now += round(seconds * 1e9)

    def suspend(self, seconds: float) -> None:
        """The Mac sleeps: only the limit clock moves."""
        self._asleep += round(seconds * 1e9)


class Transport(Protocol):
    def push(self, step: Step) -> Reply: ...


class DryTransport:
    """Sends nothing; tracks foreground state so `state --host` answers accurately."""

    def __init__(self, clock: Clock) -> None:
        self.clock = clock
        self.pushed: list[list[str]] = []
        self.front: str | None = None

    def push(self, step: Step) -> Reply:
        self.pushed.append(kit_argv(step, PLACEHOLDER_DEVICE))
        self.clock.sleep(DRY_PUSH_S)
        if step.argv == ("state", "--host"):
            state = STATE_RUNNING_FOREGROUND if step.bundle == self.front else 3
            return Reply(True, json.dumps({"ok": True, "state": state}))
        if step.argv and step.argv[0] in ("launch", "activate") and step.front:
            self.front = step.front
        elif step.argv and step.argv[0] == "terminate" and step.bundle == self.front:
            self.front = SPRINGBOARD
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
        started = ear_files.limit_ns()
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
        if ear_files.limit_ns() - started > self.timeout_s * 1e9:  # the Mac slept
            return Reply(False, f"the kit command took more than {self.timeout_s:.0f} s")
        return Reply(done.returncode == 0, (done.stdout + done.stderr).strip()[-400:])


class Recorder(Protocol):
    def command(self, message: dict) -> dict: ...


class DryRecorder:
    """Sound-only dry stand-in matching the strict recorder protocol."""

    def __init__(self, clock: Clock) -> None:
        self.clock = clock
        self.sent: list[dict] = []
        self.recording = False
        self.run_id: str | None = None

    def command(self, message: dict) -> dict:
        self.sent.append(message)
        cmd = message.get("cmd")
        now = self.clock.now_ns()
        if cmd == "status":
            return {"ok": True, "recording": self.recording, "run_id": self.run_id}
        if cmd == "start":
            for key in ("dir", "device", "run_id", "max_duration_s"):
                if not message.get(key):
                    return {"ok": False, "error": f"missing {key}"}
            if "allow" in message or "ttl_s" in message:
                return {"ok": False, "error": "video options are not accepted in sound-only mode"}
            self.recording = True
            self.run_id = str(message["run_id"])
            return {
                "ok": True,
                "recording": True,
                "run_id": self.run_id,
                "device_digest": device_digest(str(message["device"])),
                "manual": bool(message.get("manual", False)),
                "host_ns": now,
            }
        if cmd == "heartbeat":
            if not self.recording or message.get("run_id") != self.run_id:
                return {"ok": False, "error": "run_id mismatch"}
            return {"ok": True, "recording": True, "run_id": self.run_id, "host_ns": now}
        if cmd == "stop":
            if message.get("run_id") and message.get("run_id") != self.run_id:
                return {"ok": False, "error": "run_id mismatch"}
            self.recording = False
            rid = self.run_id
            self.run_id = None
            digest = hashlib.sha256(f"dry-audio:{rid}".encode()).hexdigest()
            return {
                "ok": True,
                "reason": "stop",
                "audio_seconds": 33.0,
                "audio_sha256": digest,
                "incomplete": False,
                "run_id": rid,
                "host_ns": now,
            }
        if cmd == "mark":
            if not self.recording:
                return {"ok": False, "error": "not recording"}
            return {"ok": True, "host_ns": now}
        return {"ok": False, "error": f"unknown cmd {cmd}"}


class SocketRecorder:
    """The recorder's control channel: JSON lines over a Unix-domain socket."""

    def __init__(self, path: str, timeout_s: float = 5.0) -> None:
        self.path = path
        self.timeout_s = timeout_s

    def command(self, message: dict) -> dict:
        timeout_s = max(
            self.timeout_s, RECORDER_SLOW_COMMAND_TIMEOUT_S.get(str(message.get("cmd")), 0.0)
        )
        started = ear_files.limit_ns()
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
        if ear_files.limit_ns() - started > timeout_s * 1e9:  # the Mac slept
            raise AmbiguousReplyError("recorder reply arrived after its limit")
        if not data.strip():
            raise AmbiguousReplyError("recorder closed socket without a reply")
        parsed = json.loads(data.decode("utf-8"))
        if not isinstance(parsed, dict):
            raise AmbiguousReplyError("recorder reply is not a JSON object")
        return parsed


@dataclass
class RunResult:
    ok: bool
    records: list[dict] = field(default_factory=list)
    failed: str | None = None
    run_id: str = ""


class StepRunner:
    def __init__(
        self,
        steps: list[Step],
        transport: Transport,
        recorder: Recorder,
        clock: Clock,
        folder: ear_files.RunFolder | None = None,
        recorder_dir: str = "",
        *,
        capture_device: str = "",
        run_id: str | None = None,
        max_duration_s: float = RECORDER_MAX_DURATION_S,
        lease_s: float = RECORDER_LEASE_S,
        use_keepalive: bool = False,
    ) -> None:
        self.steps = steps
        self.transport = transport
        self.recorder = recorder
        self.clock = clock
        self.recorder_dir = recorder_dir
        self.capture_device = capture_device
        self.run_id = run_id or f"ear-{uuid.uuid4().hex[:16]}"
        self.max_duration_s = max_duration_s
        self.lease_s = lease_s
        self.use_keepalive = use_keepalive
        self.expected_front: str | None = None
        self.recording = False
        self.acquired_steps: set[str] = set()
        self.records: list[dict] = []
        self._events = folder.create_text("events.jsonl") if folder else None
        self._keepalive_stop = threading.Event()
        self._keepalive_thread: threading.Thread | None = None

    def _start_keepalive(self) -> None:
        if not self.use_keepalive or self._keepalive_thread is not None:
            return
        self._keepalive_stop.clear()

        def loop() -> None:
            while not self._keepalive_stop.wait(KEEPALIVE_S):
                if not self.recording:
                    return
                try:
                    reply = self.recorder.command({"cmd": "heartbeat", "run_id": self.run_id})
                    if reply.get("ok") is not True:
                        return
                except (OSError, ValueError):
                    return

        self._keepalive_thread = threading.Thread(target=loop, daemon=True)
        self._keepalive_thread.start()

    def _stop_keepalive(self) -> None:
        self._keepalive_stop.set()
        if self._keepalive_thread is not None:
            self._keepalive_thread.join(timeout=2.0)
            self._keepalive_thread = None

    def _probe_front(self, bundle: str, probes: list[dict], *, phase: str) -> bool:
        """Ask the device directly whether `bundle` is runningForeground (state == 4)."""
        t_start, asked = self.clock.now_ns(), self.clock.limit_ns()
        reply = self.transport.push(kit_step(f"probe-{bundle}", "state", "--host", bundle=bundle))
        t_done = self.clock.now_ns()
        duration_s = (self.clock.limit_ns() - asked) / 1e9
        state: int | None = None
        if reply.ok:
            try:
                parsed = json.loads(reply.text)
                if isinstance(parsed, dict) and parsed.get("ok") is True:
                    raw_state = parsed.get("state")
                    if isinstance(raw_state, int) and not isinstance(raw_state, bool):
                        state = raw_state
            except ValueError:
                state = None
        good = (
            reply.ok and state == STATE_RUNNING_FOREGROUND and 0 <= duration_s <= FRONT_PROBE_MAX_S
        )
        probes.append(
            {
                "phase": phase,
                "bundle": bundle,
                "ok": bool(reply.ok),
                "state": state,
                "t_start_mono_ns": t_start,
                "t_done_mono_ns": t_done,
                "accepted": good,
            }
        )
        return good

    def _wait(self, seconds: float, probes: list[dict]) -> bool:
        """Wait, checking the foreground precondition on the device at heartbeats and end."""
        left = seconds
        while left > 1e-9:
            slice_s = min(left, HEARTBEAT_S)
            self.clock.sleep(slice_s)
            left -= slice_s
            if self.recording and self.expected_front in ALLOWED_FRONT:
                phase = "end" if left <= 1e-9 else "heartbeat"
                if not self._probe_front(self.expected_front, probes, phase=phase):
                    return False
        return True

    def _validate_stop_reply(self, reply: dict) -> tuple[bool, str]:
        text = _scrub(json.dumps(reply), self.capture_device)  # whole: ear_clock parses it
        if reply.get("ok") is not True:
            return False, text
        if reply.get("warning") or reply.get("error") or reply.get("incomplete") is True:
            return False, text
        if reply.get("reason") not in (None, "stop"):
            return False, text
        if reply.get("run_id") != self.run_id:
            return False, text
        audio_s = reply.get("audio_seconds")
        if audio_s is None or not isinstance(audio_s, (int, float)) or float(audio_s) <= 0:
            return False, text
        digest = reply.get("audio_sha256")
        if not isinstance(digest, str) or not SHA256_HEX.fullmatch(digest):
            return False, text
        return True, text

    def _ask(self, message: dict, log: list[dict]) -> dict | None:
        """One recorder command, logged; None when its outcome is unknown."""
        try:
            reply = self.recorder.command(message)
        except (OSError, ValueError) as error:
            reply = {"ok": False, "error": _scrub(str(error), self.capture_device)}
            unknown = True
        else:
            unknown = self._is_ambiguous_reply(reply)
        shown = json.loads(_scrub(json.dumps(reply), self.capture_device))
        log.append({"cmd": message["cmd"], "t_mono_ns": self.clock.now_ns(), "reply": shown})
        return None if unknown else reply

    def _says_not_ours(self, status: dict | None) -> bool:
        """Whether this is the recorder's own word that it is not recording this run."""
        if status is None or status.get("ok") is not True:
            return False
        return not (status.get("recording") and status.get("run_id") == self.run_id)

    def _stop_recording(self, log: list[dict]) -> dict | None:
        """Stop this run's recording and return the recorder's reply to `stop`.

        `self.recording` stays true until the recorder itself says this run is
        not recording. A lost reply is reconciled by `run_id` through `status`,
        with one more `stop` while the recorder still records this run.
        """
        stop = {"cmd": "stop", "run_id": self.run_id}
        reply = self._ask(stop, log)
        if reply is None:
            status = self._ask({"cmd": "status"}, log)
            if self._says_not_ours(status):
                self.recording = False
            elif status is not None and status.get("ok") is True:
                reply = self._ask(stop, log)
        if reply is not None:
            self.recording = False
        return reply

    def _is_ambiguous_reply(self, reply: Any) -> bool:
        if not isinstance(reply, dict) or not isinstance(reply.get("ok"), bool):
            return True
        if reply.get("ok") is False and not reply.get("error"):
            return True
        return False

    def _recorder_command(self, step: Step, log: list[dict]) -> tuple[bool, str]:
        command = step.argv[0]
        if command == "start":
            if not self.recorder_dir:
                return False, "no recorder folder"
            if not self.capture_device:
                return False, "no capture device named"
            message: dict[str, Any] = {
                "cmd": "start",
                "dir": self.recorder_dir,
                "device": self.capture_device,
                "run_id": self.run_id,
                "max_duration_s": self.max_duration_s,
                "lease_s": self.lease_s,
                "manual": False,
            }
            reply = self._ask(message, log)
            if reply is None:
                # It may be recording this run: that stands until the recorder says no.
                self.recording = not self._says_not_ours(self._ask({"cmd": "status"}, log))
                if self.recording:
                    self._stop_recording(log)
                return False, "ambiguous start reply from recorder"
            text = _scrub(json.dumps(reply), self.capture_device)[:300]
            if reply.get("ok") is True:
                self.recording = True
                self._start_keepalive()
                return True, text
            self.recording = False
            return False, text
        if command == "stop":
            self._stop_keepalive()
            reply = self._stop_recording(log)
            self.expected_front = None
            if reply is None:
                return False, "no reply from the recorder to stop"
            return self._validate_stop_reply(reply)
        if command == "mark":
            label = step.argv[1] if len(step.argv) > 1 else step.id
            try:
                reply = self.recorder.command(
                    {"cmd": "mark", "label": label, "run_id": self.run_id}
                )
            except (OSError, ValueError) as error:
                return False, _scrub(str(error), self.capture_device)
            return reply.get("ok") is True, _scrub(json.dumps(reply), self.capture_device)[:300]
        return False, f"unknown recorder command {command!r}"

    def _run_step(self, step: Step) -> bool:
        log: list[dict] = []
        probes: list[dict] = []
        front_verified: bool | None = None
        verdict_status: str | None = None

        # Precondition: when operating inside our app (not launching/terminating it),
        # confirm our app is in front on the device when the step BEGINS.
        needs_begin_probe = (
            self.recording
            and not step.cleanup
            and self.expected_front in ALLOWED_FRONT
            and step.kind in (KIT, PAD)
            and not (step.kind == KIT and step.argv and step.argv[0] in ("launch", "activate"))
        )
        ok = True
        text = ""
        if needs_begin_probe:
            if not self._probe_front(self.expected_front, probes, phase="start"):
                ok = False
                front_verified = False
                verdict_status = "not_judged"
                text = "foreground precondition failed at step start"

        started = self.clock.now_ns()
        if ok:
            if step.kind == KIT:
                reply = self.transport.push(step)
                ok, text = reply.ok, _scrub(reply.text, self.capture_device)
                # R3: record successful acquisition BEFORE any post-step state probe,
                # so a failed probe still cleans up what this run launched.
                if ok and not step.cleanup:
                    self.acquired_steps.add(step.id)
                if ok and step.front is not None:
                    self.expected_front = step.front
            elif step.kind == RECORDER:
                ok, text = self._recorder_command(step, log)
                if ok and not step.cleanup:
                    self.acquired_steps.add(step.id)
        done = self.clock.now_ns()

        # Postcondition/evidence: confirm our app is in front when the step ENDS.
        if ok and self.recording and not step.cleanup:
            if step.kind == KIT and self.expected_front in ALLOWED_FRONT:
                if not self._probe_front(self.expected_front, probes, phase="end"):
                    ok = False
                    front_verified = False
                    verdict_status = "not_judged"
                    text = ((text + "; ") if text else "") + "foreground check failed at step end"
                else:
                    front_verified = True
            elif step.kind == PAD:
                if not self._wait(step.seconds, probes):
                    ok = False
                    front_verified = False
                    verdict_status = "not_judged"
                    text = "foreground check failed during pad"
                elif self.expected_front in ALLOWED_FRONT:
                    front_verified = True
                if ok:
                    self.acquired_steps.add(step.id)
                done = self.clock.now_ns()
        elif ok and step.kind == PAD:
            self.clock.sleep(step.seconds)
            if not step.cleanup:
                self.acquired_steps.add(step.id)
            done = self.clock.now_ns()

        record: dict[str, Any] = {
            "step": step.id,
            "kind": step.kind,
            "op": step.argv[0] if step.argv else step.kind,
            "argv": [_scrub(arg, self.capture_device) for arg in step.argv],
            "bundle": step.bundle,
            "front": step.front,
            "cleanup": step.cleanup,
            "run_id": self.run_id,
            "t_push_start_mono_ns": started,
            "t_push_done_mono_ns": done,
            "t_reply_mono_ns": done,
            "ok": ok,
            "reply": text,
            "recorder": log,
            "front_probes": probes,
        }
        if front_verified is not None:
            record["front_verified"] = front_verified
        if verdict_status is not None:
            record["verdict_status"] = verdict_status
        self.records.append(record)
        if self._events:
            self._events.write(json.dumps(record, ensure_ascii=False) + "\n")
            self._events.flush()
        return ok

    def run(self) -> RunResult:
        failed: str | None = None
        try:
            for step in (s for s in self.steps if not s.cleanup):
                if not self._run_step(step):
                    failed = step.id
                    break
            if failed is not None and self.recording:
                self._run_step(recorder_step("recorder-stop-after-failure", "stop", cleanup=True))
            for step in (s for s in self.steps if s.cleanup):
                if step.requires is not None and step.requires not in self.acquired_steps:
                    continue
                if not self._run_step(step) and failed is None:
                    failed = step.id
        finally:
            self._stop_keepalive()
            if self.recording:
                self._stop_recording([])
            if self._events:
                self._events.close()
                self._events = None
        return RunResult(failed is None, self.records, failed, self.run_id)
