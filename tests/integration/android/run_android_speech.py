#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Qualify the speech engine on an enforcing unsigned Android proof image."""

from __future__ import annotations

import argparse
import array
from contextlib import contextmanager
from dataclasses import dataclass
from pathlib import Path
import os
import hashlib
import json
import math
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from typing import BinaryIO, Callable, TypeVar
import xml.etree.ElementTree as ET
import zipfile

sys.dont_write_bytecode = True

import run_android_video_suspend as guest_tools
import run_android_root_safe_mode as root_tools
import run_android_sms as sms_tools
from speech_stub_host import PORT as SPEECH_PORT
from speech_stub_host import (
    SAMPLE_RATE,
    STUB_PCM_BYTES,
    ProtocolError,
    StubHost,
    Trial,
    idle_hold,
    tone,
    tone_frequency,
)

boot_android = guest_tools.boot_android
Failure = guest_tools.Failure
Guest = guest_tools.Guest
ENGINE = "android.kernarium.speech"
ESPEAK = "com.reecedunn.espeak"
SERVICE = f"{ENGINE}/.SpeechService"
ENGINE_LABEL = "iOS voices"
ENGINE_PAGE = f"{ENGINE}/{ENGINE}.SpeechAboutActivity"
PAGE_STRINGS = (
    Path(__file__).resolve().parents[3] / "android/lineage-24/overlay/speech/res/values/strings.xml"
)
TALKBACK = "com.android.talkback"
TALKBACK_SERVICE = f"{TALKBACK}/com.google.android.marvin.talkback.TalkBackService"
PROBE = "org.example.andarium.speechprobe"
SPEECH_CONTEXT = re.compile(r"[^:]+:[^:]+:kernarium_speech(?:_relay)?:")
LOCK_SCREEN_SHOWN = re.compile(
    r"\bKeyguardTransitionRepository\s*:\s*FINISHED transition: "
    r"TransitionStep\(from=\w+, to=LOCKSCREEN\b"
)
SPEECH_SOCKET = "/dev/socket/kernarium_speech"
SPEECH_CANARY = b"SPEECHCANARY701874"
HOST_SAMPLE = SPEECH_CANARY + b" The blue train stops at the next station."
INDEPENDENT_SAMPLE = SPEECH_CANARY + b" The independent caller."
REPLACEMENT_SAMPLE = SPEECH_CANARY + b" The replacement caller."
PCM_TOLERANCE_MS = 5  # Separate eSpeak syntheses can differ slightly in duration.
COUNTERS = frozenset(
    {
        "requests",
        "nested",
        "completed",
        "failed",
        "cancelled",
        "chunks",
        "pending",
        "maxChunkBytes",
        "lastDeadlineMillis",
        "lastSubmissionMillis",
        "rebuilds",
        "engineIdentity",
        "ready",
        "innerError",
        "packageChange",
        "deadline",
        "clientReport",
        "byteLimit",
        "lastDeadlineAtMillis",
        "nowMillis",
        "pausedMillis",
    }
)
T = TypeVar("T")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise Failure(message)


def until(description: str, seconds: float, poll: Callable[[], T | None]) -> T:
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        result = poll()
        if result is not None:
            return result
        time.sleep(0.1)
    raise Failure(f"timed out waiting for {description}")


def adb_text(guest: Guest, *args: str, timeout: int = 15) -> str:
    result = guest.adb_run(*args, timeout=timeout)
    text = result.stdout.decode(errors="replace")
    require(result.returncode == 0, f"adb {args[0]} failed: {text[-400:]}")
    return text


def shell(guest: Guest, command: str, timeout: int = 15) -> str:
    return adb_text(guest, "shell", command, timeout=timeout)


def read_counters(text: str) -> dict[str, int]:
    counters: dict[str, int] = {}
    for line in text.splitlines():
        for field in line.split():
            key, sep, value = field.partition("=")
            if key not in COUNTERS or not sep:
                continue
            require(
                key not in counters and value.isascii() and value.isdecimal(),
                f"malformed speech counter {key}",
            )
            counters[key] = int(value)
    return counters if counters.keys() == COUNTERS else {}


def stats(guest: Guest) -> dict[str, int]:
    return read_counters(shell(guest, f"dumpsys -t 2 activity service {SERVICE}", timeout=4))


def read_replies(text: str) -> dict[int, dict[str, str]]:
    replies: dict[int, dict[str, str]] = {}
    current: dict[str, str] = {}
    for line in text.splitlines():
        key, sep, value = line.removeprefix("INSTRUMENTATION_STATUS: ").partition("=")
        if line.startswith("INSTRUMENTATION_STATUS: ") and sep:
            require(key not in current, f"duplicate instrumentation field {key}")
            current[key] = value
        elif line.startswith("INSTRUMENTATION_STATUS_CODE: "):
            if "verdict" in current:
                token = int(current.get("token", "0"))
                require(token not in replies, f"duplicate instrumentation token {token}")
                replies[token] = current
            current = {}
    return replies


class Probe:
    def __init__(self, guest: Guest, log: Path, *, user: int | None = None):
        self.guest = guest
        self.log = log
        self.token = 0
        self.user = user
        with log.open("wb") as stream:
            self.process = subprocess.Popen(
                [
                    guest.adb,
                    "-s",
                    guest.serial,
                    "shell",
                    "am",
                    "instrument",
                    "-w",
                    "-r",
                    *(["--user", str(user)] if user is not None else []),
                    f"{PROBE}/.SpeechProbe",
                ],
                stdin=subprocess.DEVNULL,
                stdout=stream,
                stderr=stream,
            )

    def await_reply(self, token: int, bound: int) -> dict[str, str]:
        def poll() -> dict[str, str] | None:
            output = self.log.read_text(errors="replace")
            reply = read_replies(output).get(token)
            if reply is not None:
                return reply
            require(self.process.poll() is None, f"speech probe ended: {output[-500:]}")
            return None

        return until("speech probe reply", bound, poll)

    def send(self, mode: str) -> int:
        self.token += 1
        user = "" if self.user is None else f"--user {self.user} "
        shell(
            self.guest,
            f"am broadcast {user}-a {PROBE}.COMMAND -p {PROBE} "
            f"--es mode {mode} --ei token {self.token}",
        )
        return self.token

    def result(self, token: int, bound: int) -> dict[str, str]:
        reply = self.await_reply(token, bound)
        require(reply["verdict"] == "PASS", reply.get("diagnostic", "speech probe failed"))
        return reply

    def run(self, mode: str, bound: int = 35) -> dict[str, str]:
        return self.result(self.send(mode), bound)

    def close(self) -> None:
        if self.process.poll() is None:
            try:
                self.send("close")
                self.process.wait(timeout=12)
            except (Failure, OSError, subprocess.TimeoutExpired):
                self.process.kill()
                self.process.wait(timeout=5)


class GuestLog:
    def __init__(self, guest: Guest, path: Path):
        self.guest = guest
        self.path = path
        self.sequence = 0

    @contextmanager
    def capture(self, *, drain: bool):
        with self.path.open("wb") as stream:
            self.process = subprocess.Popen(
                [
                    self.guest.adb,
                    "-s",
                    self.guest.serial,
                    "logcat",
                    "-b",
                    "all",
                    "-v",
                    "threadtime",
                ],
                stdin=subprocess.DEVNULL,
                stdout=stream,
                stderr=stream,
            )
        try:
            yield self
        finally:
            primary_failed = sys.exc_info()[0] is not None
            if not drain and self.process.poll() is None:
                self.process.terminate()
            try:
                self.process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=5)
                if drain and not primary_failed:
                    raise Failure(
                        "continuous guest log collection did not reach EOF after shutdown"
                    )

    def require_live(self) -> None:
        require(self.process.poll() is None, "continuous guest log collection ended")

    def mark(self, name: str) -> int:
        self.sequence += 1
        message = f"{name}-{self.sequence}"
        offset = self.path.stat().st_size
        shell(self.guest, f"log -t TtsProof {message}")

        def position() -> int | None:
            self.require_live()
            with self.path.open("rb") as stream:
                stream.seek(offset)
                for line in iter(stream.readline, b""):
                    if re.search(rb"\bTtsProof\s*:\s*" + message.encode() + rb"\n$", line):
                        return stream.tell()
            return None

        return until(f"guest log marker {name}", 8, position)

    def since(self, start: int, end: int | None = None) -> str:
        self.require_live()
        with self.path.open("rb") as stream:
            stream.seek(start)
            return stream.read(-1 if end is None else end - start).decode(errors="replace")


def center(bounds: str) -> tuple[int, int]:
    match = re.fullmatch(r"\[(\d+),(\d+)\]\[(\d+),(\d+)\]", bounds)
    require(match is not None, "speech settings returned malformed bounds")
    x1, y1, x2, y2 = map(int, match.groups())
    require(x2 > x1 and y2 > y1, "speech settings target has empty bounds")
    return (x1 + x2) // 2, (y1 + y2) // 2


def node_center(hierarchy: str, attribute: str, expected: str) -> tuple[int, int] | None:
    root = ET.fromstring(hierarchy)
    for node in root.iter("node"):
        if node.get(attribute) == expected and node.get("enabled") == "true":
            return center(node.get("bounds", ""))
    return None


def select_engine(guest: Guest) -> None:
    def tap(attribute: str, value: str) -> None:
        def read() -> tuple[int, int] | None:
            path = "/data/local/tmp/kernarium-speech-settings.xml"
            report = shell(guest, f"uiautomator dump {path} && cat {path}", timeout=10)
            _, _, xml = report.partition("<?xml")
            if not xml:
                return None
            return node_center("<?xml" + xml, attribute, value)

        x, y = until(f"speech settings item {value}", 20, read)
        shell(guest, f"input tap {x} {y}")

    shell(guest, "am start -W -a com.android.settings.TTS_SETTINGS")
    tap("text", "Preferred engine")
    tap("text", "iOS voices")
    # A built-in privileged system engine is trusted by Settings and needs no dialog.
    until(
        "speech engine selected",
        10,
        lambda: (
            True
            if shell(guest, "settings get secure tts_default_synth").strip() == ENGINE
            else None
        ),
    )
    shell(guest, "input keyevent KEYCODE_HOME")


def process_context(guest: Guest, package: str) -> str:
    for line in shell(guest, "ps -A -o LABEL,NAME").splitlines():
        fields = line.split()
        if len(fields) != 2 or fields[1] != package:
            continue
        if re.fullmatch(r"u:r:[a-zA-Z][a-zA-Z0-9_]*:s0(?::[a-z0-9,]+)?", fields[0]):
            return fields[0]
    raise Failure(f"no SELinux process label for {package}")


def assert_identity(counters: dict[str, int]) -> None:
    require(
        bool(counters) and counters["nested"] == 0 and counters["engineIdentity"] in (0, 1),
        "nested request, unexpected bound engine, or missing counters",
    )


def check_shell_peer(guest: Guest, vsock_probe: Path) -> None:
    dex = "/data/local/tmp/speech-vsockprobe.dex"
    adb_text(guest, "push", str(vsock_probe), dex, timeout=60)
    try:
        result = shell(
            guest,
            f"CLASSPATH={dex} app_process /system/bin VsockProbe unix {SPEECH_SOCKET}",
            timeout=10,
        ).strip()
        require(
            result == "connect: errno=13 EACCES",
            "shell probe did not get EACCES from the speech socket",
        )
    finally:
        shell(guest, f"rm -f {dex}")


def restore_espeak(guest: Guest) -> None:
    result = shell(guest, f"cmd package install-existing --user 0 {ESPEAK}")
    require("installed for user: 0" in result or ESPEAK in result, "could not restore eSpeak NG")
    require("enabled" in shell(guest, f"pm enable {ESPEAK}"), "could not enable eSpeak NG")


def wait_for_rebuild(guest: Guest, rebuilds: int) -> None:
    def rebuilt() -> bool | None:
        current = stats(guest)
        return (
            True
            if (
                current
                and current["rebuilds"] > rebuilds
                and current["ready"] == 1
                and current["engineIdentity"] == 1
            )
            else None
        )

    until("ready eSpeak NG client after package broadcast", 10, rebuilt)


def guest_millis(uptime: str) -> int:
    value, *_ = uptime.split()
    seconds, dot, fraction = value.partition(".")
    require(dot == "." and seconds.isdecimal() and fraction.isdecimal(), "unexpected guest uptime")
    return int(seconds) * 1000 + int((fraction + "000")[:3])


class ClockDiscontinuity(Failure):
    pass


@dataclass(frozen=True)
class ClockMap:
    low: int
    high: int
    paused: int

    def verify(self, later: ClockMap) -> None:
        if self.paused != later.paused or max(self.low, later.low) > min(self.high, later.high):
            raise ClockDiscontinuity("guest clock changed across the speech row")


def clock_map(guest: Guest) -> ClockMap:
    report = shell(
        guest,
        f'echo "before_time=$(cat /proc/uptime)"; '
        f'dumpsys -t 2 activity service {SERVICE}; echo "after_time=$(cat /proc/uptime)"',
        timeout=6,
    )
    bracket = dict(
        line.split("=", 1)
        for line in report.splitlines()
        if line.startswith(("before_time=", "after_time="))
    )
    counters = read_counters(report)
    require(len(bracket) == 2 and bool(counters), "could not bracket the engine clock")
    clock = counters["nowMillis"]
    # /proc/uptime reports only centiseconds. Include its full quantization interval.
    return ClockMap(
        clock - guest_millis(bracket["after_time"]) - 9,
        clock - guest_millis(bracket["before_time"]),
        counters["pausedMillis"],
    )


def timed_row(guest: Guest, name: str, operation: Callable[[ClockMap], T]) -> T:
    try:
        return operation(clock_map(guest))
    except ClockDiscontinuity as problem:
        print(f"RETRY {name} {problem}", flush=True)
        return operation(clock_map(guest))


def expected_loss_duration(units: int) -> int:
    return max(2000, (3000 * units + 13) // 14)  # The loss fixtures are plain 1x chunks.


def loss_path(
    before: dict[str, int],
    after: dict[str, int],
    submitted: dict[str, int],
    error_at: int,
    command_start: int,
    command_end: int,
    units: int,
    disable: bool,
) -> str:
    assert_identity(after)
    keys = ("innerError", "packageChange", "deadline", "clientReport")
    changes = {name: after[name] - before[name] for name in keys}
    endings = [name for name, delta in changes.items() if delta]
    require(
        len(endings) == 1 and changes[endings[0]] == 1,
        f"expected one ending path, observed {changes}",
    )
    path = endings[0]
    duration = expected_loss_duration(units)
    expected = submitted["lastSubmissionMillis"] + duration
    require(
        submitted["lastDeadlineMillis"] == duration and after["lastDeadlineAtMillis"] == expected,
        "unexpected duration for the loss fixture",
    )
    require(
        submitted["lastSubmissionMillis"] <= command_start <= command_end,
        "guest command did not follow chunk submission",
    )
    require(command_start <= error_at, "error predates the loss command")
    if disable:
        require(
            path in ("innerError", "packageChange") and error_at <= command_end + 2000,
            "disable did not report an immediate service error",
        )
    elif path == "clientReport":
        require(error_at < expected, "late client error callback beat the deadline")
    else:
        require(
            path == "deadline" and expected <= error_at <= expected + 500,
            "process loss did not report a service error at the chunk deadline",
        )
    return path


def pid_values(pids: str) -> set[int]:
    require(all(pid.isdecimal() for pid in pids.split()), "invalid guest process IDs")
    return {int(pid) for pid in pids.split()}


def loss_bracket(output: str) -> tuple[int, int]:
    bracket = dict(
        line.split("=", 1)
        for line in output.splitlines()
        if line.startswith(("before_pid=", "after_pid=", "before_time=", "after_time="))
    )
    require(len(bracket) == 4, "loss command did not produce a complete guest bracket")
    prior, later = pid_values(bracket["before_pid"]), pid_values(bracket["after_pid"])
    require(
        bool(prior) and not prior.intersection(later),
        "the loss command did not remove the original process",
    )
    return guest_millis(bracket["before_time"]), guest_millis(bracket["after_time"])


def check_lost_window(guest: Guest, probe: Probe, deadline: int) -> None:
    until(
        "end of the lost ID's deadline window",
        35,
        lambda: True if stats(guest).get("nowMillis", 0) >= deadline + 500 else None,
    )
    probe.run("check-lost")


def espeak_loss(guest: Guest, probe: Probe, disable: bool, mapping: ClockMap) -> tuple[str, str]:
    before = stats(guest)
    assert_identity(before)
    token = probe.send("losing")

    def pending() -> dict[str, int] | None:
        now = stats(guest)
        return (
            now if now and now["pending"] == 1 and now["chunks"] == before["chunks"] + 1 else None
        )

    submitted = until("queued inner file synthesis", 10, pending)
    command = (
        f"pm disable-user --user 0 {ESPEAK}" if disable else f"am force-stop --user 0 {ESPEAK}"
    )
    command_result = shell(
        guest,
        f'echo "before_pid=$(pidof {ESPEAK})"; echo "before_time=$(cat /proc/uptime)"; '
        f'{command} && {{ echo "after_time=$(cat /proc/uptime)"; echo "after_pid=$(pidof {ESPEAK})"; }}',
    )
    shell_start, shell_end = loss_bracket(command_result)
    command_start, command_end = shell_start + mapping.low, shell_end + mapping.high
    if disable:
        require("disabled-user" in command_result, "guest shell refused to disable eSpeak NG")
    after = probe.result(token, 32)
    counters = stats(guest)
    if disable:
        probe.run("unusable", 12)
        require(
            "enabled" in shell(guest, f"pm enable {ESPEAK}"),
            "guest shell refused to enable eSpeak NG",
        )
        wait_for_rebuild(guest, counters["rebuilds"])
    pcm = probe.run("cold")["pcm"]
    recovered = stats(guest)
    assert_identity(recovered)
    require(
        recovered["rebuilds"] == counters["rebuilds"] + 1 and recovered["engineIdentity"] == 1,
        "eSpeak NG did not recover after exactly one rebuild",
    )
    deadline = counters["lastDeadlineAtMillis"]
    check_lost_window(guest, probe, deadline)
    mapping.verify(clock_map(guest))
    path = loss_path(
        before,
        counters,
        submitted,
        int(after["error_at_ms"]),
        command_start,
        command_end,
        int(after["utf16_units"]),
        disable,
    )
    print(
        f"loss command bracket {command_start}..{command_end} ms error={after['error_at_ms']} ms "
        f"deadline={deadline} ms",
        flush=True,
    )
    return path, pcm


def pipeline_outcome(
    before: dict[str, int],
    after: dict[str, int],
    units: int,
    start: int,
    error: int,
    first_audio: int,
) -> None:
    duration = expected_loss_duration(units)
    deadline = after["lastSubmissionMillis"] + duration
    require(
        after["chunks"] == before["chunks"] + 2
        and after["deadline"] == before["deadline"] + 1
        and after["lastDeadlineMillis"] == duration
        and after["lastDeadlineAtMillis"] == deadline,
        "the pipelined second chunk did not reach its independently computed deadline",
    )
    require(deadline <= error <= deadline + 1000, "pipelined error outside its deadline window")
    require(
        error <= start + first_audio - 5000,
        "VOID 4c: the older audio did not have five seconds left",
    )


def pipeline_loss(guest: Guest, probe: Probe, mapping: ClockMap) -> str:
    before = stats(guest)
    setup = probe.run("pipeline-start", 30)

    def first_pending() -> bool | None:
        now = stats(guest)
        return (
            True if now and now["chunks"] == before["chunks"] + 1 and now["pending"] == 1 else None
        )

    until("first wrapper chunk pending behind the short direct utterance", 10, first_pending)
    result = probe.run("pipeline-end", 35)
    after = stats(guest)
    assert_identity(after)
    pcm = probe.run("cold")["pcm"]
    recovered = stats(guest)
    require(
        recovered["rebuilds"] == before["rebuilds"] + 1 and recovered["engineIdentity"] == 1,
        "wrapper did not recover once after the pipeline deadline",
    )
    check_lost_window(guest, probe, after["lastDeadlineAtMillis"])
    mapping.verify(clock_map(guest))
    pipeline_outcome(
        before,
        after,
        int(setup["utf16_units"]),
        int(result["started_ms"]),
        int(result["error_at_ms"]),
        int(setup["first_chunk_ms"]),
    )
    return pcm


def talkback(guest: Guest, enabled: bool) -> None:
    service = TALKBACK_SERVICE if enabled else '""'
    shell(
        guest,
        f"settings put secure enabled_accessibility_services {service}; "
        f"settings put secure accessibility_enabled {int(enabled)}",
    )


def user_locked(guest: Guest) -> bool:
    return shell(guest, "am get-started-user-state 0").strip() == "RUNNING_LOCKED"


def talkback_spoke(output: str, uid: int, pids: set[int]) -> bool:
    for match in re.finditer(
        r"\btts_speak_success\s*:\s*\[([^,]+),\s*(\d+),\s*(\d+),\s*(\d+),", output
    ):
        engine, caller, pid, units = match.groups()
        if engine == ENGINE and int(caller) == uid and int(pid) in pids and int(units) > 0:
            return True
    return False


def talkback_failed_over(output: str, pids: set[int]) -> bool:
    # TextToSpeech logs the engine at the binding client, even with TalkBack's info logs disabled.
    switches = re.finditer(
        r"^\S+ \S+\s+(\d+)\s+\d+\s+I TextToSpeech\s*:"
        r"\s*Sucessfully bound to (\S+)",
        output,
        re.M,
    )
    return any(int(switch[1]) in pids and switch[2] != ENGINE for switch in switches)


def speech_from_talkback(guest: Guest, log: GuestLog, locked: bool) -> set[int]:

    def bound() -> bool | None:
        # The accessibility dump names bound services by their localized label.
        output = shell(guest, f"dumpsys -t 3 activity -a services {TALKBACK_SERVICE}", timeout=5)
        return (
            True if re.search(r"\brequested=true received=true hasBound=true\b", output) else None
        )

    until("bound TalkBack service", 18, bound)
    packages = shell(guest, f"pm list packages --user 0 -U {TALKBACK}")
    match = re.search(rf"^package:{re.escape(TALKBACK)} uid:(\d+)$", packages, re.M)
    require(match is not None, "could not identify the TalkBack UID")
    pids = pid_values(shell(guest, f"pidof {TALKBACK}"))
    require(bool(pids), "could not identify the TalkBack process")
    if locked:
        # A wake that cancels SystemUI's boot transition into the lock screen can leave TalkBack nothing to speak.
        until(
            "lock screen shown",
            20,
            lambda: True if LOCK_SCREEN_SHOWN.search(log.since(0)) else None,
        )
    mark = log.mark("talkback")
    # TalkBack speaks a screen transition. In Direct Boot the wake is the lock screen.
    if locked:
        shell(guest, "input keyevent KEYCODE_SLEEP")
        shell(guest, "input keyevent KEYCODE_WAKEUP")
    else:
        shell(guest, "am start -W -a android.settings.SETTINGS")
    until(
        "TalkBack playback through the selected engine",
        15,
        lambda: True if talkback_spoke(log.since(mark), int(match[1]), pids) else None,
    )
    return pids


def check_talkback_switches(log: GuestLog, start: int, end: int, pids: set[int]) -> None:
    require(
        not talkback_failed_over(log.since(start, end), pids),
        "TalkBack switched away from the selected engine",
    )


def talkback_cycle(guest: Guest, log: GuestLog) -> None:
    shell(guest, "input keyevent KEYCODE_HOME")
    start = log.mark("talkback-enable")
    talkback(guest, True)
    pids = speech_from_talkback(guest, log, locked=False)
    talkback(guest, False)
    shell(guest, f"am force-stop --user 0 {TALKBACK}")
    check_talkback_switches(log, start, log.mark("talkback-disabled"), pids)


def policy_denials(log: str, espeak_context: str) -> list[str]:
    return [
        line
        for line in log.splitlines()
        if re.search(r"\bavc:\s+denied\b", line)
        and re.search(r"\bpermissive=0\b", line)
        and any(
            SPEECH_CONTEXT.match(context) or context == espeak_context
            for context in re.findall(r"\b[st]context=(\S+)", line)
        )
    ]


def check_logs(log: GuestLog, espeak_context: str) -> None:
    require(log.process.poll() is not None, "continuous guest log collection is still running")
    denials = policy_denials(log.path.read_text(errors="replace"), espeak_context)
    require(not denials, f"SELinux denied speech operation: {denials[0] if denials else ''}")


def contains_canary(stream: BinaryIO, canary: bytes) -> bool:
    tail = b""
    for part in iter(lambda: stream.read(65536), b""):
        block = tail + part
        if canary in block:
            return True
        tail = block[-(len(canary) - 1) :] if len(canary) > 1 else b""
    return False


def check_canary(canary: bytes, captures: dict[str, Path], bugreport: Path) -> None:
    require(bool(canary), "missing speech privacy canary")
    for name, path in captures.items():
        with path.open("rb") as stream:
            require(not contains_canary(stream, canary), f"speech text leaked into {name}")
    with zipfile.ZipFile(bugreport) as report:
        members = [info for info in report.infolist() if not info.is_dir()]
        require(bool(members), "empty speech bugreport")
        for info in members:
            with report.open(info) as stream:
                require(
                    not contains_canary(stream, canary), "speech text leaked into the bugreport"
                )


@contextmanager
def forced_idle(guest: Guest):
    shell(guest, "dumpsys deviceidle force-idle")
    try:
        require(
            shell(guest, "cmd deviceidle get deep").strip() == "IDLE",
            "guest did not enter forced deep idle",
        )
        yield
    finally:
        shell(guest, "dumpsys deviceidle unforce")


def check_voices(probe: Probe) -> dict[str, str]:
    catalog = probe.run("voices")
    selections = int(catalog["selections"])
    require(selections > 0, "no voice selections to check")
    # TextToSpeech.getVoice() fetches and unmarshals the full catalogue.
    # Keep the exhaustive comparisons within the ordinary per-reply deadline.
    batch_size = 16
    for start in range(0, selections, batch_size):
        count = min(batch_size, selections - start)
        batch = probe.run(f"voice-selections:{start}:{count}")
        require(
            batch.get("selections") == str(count), f"incomplete voice selections at offset {start}"
        )
    return catalog


def rows(guest: Guest, probe: Probe, log: GuestLog) -> str:
    require(
        shell(guest, "getenforce").strip() == "Enforcing", "the proof image must enforce SELinux"
    )
    probe.run("fresh")
    select_engine(guest)
    probe.run("hold")
    probe.run("selected")
    pcm = probe.run("cold")["pcm"]
    control = probe.run("cold-controls")["pcm"]
    require(
        process_context(guest, ENGINE).split(":")[2] == "kernarium_speech",
        "speech engine is in the wrong SELinux domain",
    )
    espeak_context = process_context(guest, ESPEAK)
    assert_identity(stats(guest))
    print(
        f"PASS 1 fresh default and selected engine label; direct/delegated {pcm}; direct/direct {control}",
        flush=True,
    )

    before = stats(guest)
    times = probe.run("latency", 110)
    require(
        stats(guest)["completed"] >= before["completed"] + 7,
        "engine did not serve the latency samples",
    )
    print(
        f"PASS 2 latency direct={times['direct_ms']} ms delegated={times['delegated_ms']} ms; "
        f"direct/delegated {times['pcm']}",
        flush=True,
    )

    pcm = probe.run("memfd")
    before = stats(guest)
    probe.run("slow", 320)
    slow = stats(guest)
    require(
        slow["chunks"] - before["chunks"] >= 134
        and 0 < slow["maxChunkBytes"] < 4 * 1024 * 1024
        and slow["byteLimit"] == before["byteLimit"],
        "long, slow synthesis did not respect chunk bounds",
    )
    print(
        f"PASS 3 memfd matches callbacks and bounded slow chunks; direct/delegated {pcm['pcm']}",
        flush=True,
    )

    before = stats(guest)
    markup = probe.run("markup", 60)
    after = stats(guest)
    require(after["chunks"] == before["chunks"] + 1, "markup was not submitted as one chunk")
    probe.run("markup-limit", 32)
    limited = stats(guest)
    require(
        limited["chunks"] == after["chunks"] + 1 and limited["byteLimit"] == after["byteLimit"] + 1,
        "long markup did not fail at the byte limit",
    )
    print(f"PASS 3b whole markup and limit error; direct/delegated {markup['pcm']}", flush=True)

    try:
        require(
            "disabled-user" in shell(guest, f"pm disable-user --user 0 {ESPEAK}"),
            "guest shell refused to disable eSpeak NG",
        )
        probe.run("unusable")
        assert_identity(stats(guest))
    finally:
        restore_espeak(guest)
    probe.run("release")
    shell(guest, f"am force-stop --user 0 {ENGINE}")
    shell(guest, f"am force-stop --user 0 {ESPEAK}")
    require(
        not any(
            line.split()[-1:] == [ESPEAK] for line in shell(guest, "ps -A -o NAME").splitlines()
        ),
        "eSpeak NG was warm",
    )
    probe.run("hold")
    pcm = probe.run("cold")["pcm"]
    probe.run("busy", 45)
    assert_identity(stats(guest))
    print(
        f"PASS 4 no self-binding with eSpeak NG absent, disabled, cold and busy; direct/delegated {pcm}",
        flush=True,
    )

    try:
        path, pcm = timed_row(guest, "4a", lambda mapping: espeak_loss(guest, probe, True, mapping))
        print(
            f"PASS 4a package disabled mid-chunk, ended via {path}; recovery direct/delegated {pcm}",
            flush=True,
        )
    finally:
        restore_espeak(guest)
    path, pcm = timed_row(guest, "4b", lambda mapping: espeak_loss(guest, probe, False, mapping))
    print(f"PASS 4b process loss, ended via {path}; recovery direct/delegated {pcm}", flush=True)
    pcm = timed_row(guest, "4c", lambda mapping: pipeline_loss(guest, probe, mapping))
    print(
        f"PASS 4c pipelined deadline stopped older PCM and rebuilt once; recovery direct/delegated {pcm}",
        flush=True,
    )

    probe.run("flush", 55)
    print("PASS 6 caller-specific queue flush", flush=True)
    for _ in range(20):
        talkback_cycle(guest, log)
    print("PASS 7 twenty TalkBack init and speak cycles", flush=True)

    voices = check_voices(probe)
    print(
        f"PASS 8 eSpeak NG voice locales ({voices['voices']}) and selections ({voices['selections']})",
        flush=True,
    )
    return espeak_context


@contextmanager
def boot(
    options: argparse.Namespace,
    adb: Path,
    private: Path,
    attempt: str,
    *,
    locked: bool = False,
    root: bool = False,
    speech_forward: bool = False,
):
    launch = boot_android.parse_arguments(
        [
            "--release",
            str(options.release),
            "--emulator",
            str(options.emulator),
            "--instance",
            str(private / "instance"),
            "--adb-port",
            str(options.adb_port),
            "--cpus",
            "8",
            "--memory",
            options.memory,
            "--display",
            "offscreen",
            "--audio-output",
            "null",
            "--engine",
            "gadgets",
            *(["--root"] if root else []),
            f"--launcher-argument={guest_tools.console_argument(private)}",
        ]
    )
    emulator = boot_android.resolve_executable(launch.emulator)
    release = boot_android.release_path(launch.release)
    data = private / "instance"
    data.mkdir(exist_ok=True)
    command = boot_android.emulator_command(
        launch, release, data / boot_android.android_instance.DATA_DISK, emulator
    )
    if speech_forward:
        command.append(f"--vsock-forward=127.0.0.1:0-{SPEECH_PORT}")
    log = private / f"{attempt}.log"
    with log.open("wb") as stream:
        process = subprocess.Popen(
            command,
            stdin=subprocess.DEVNULL,
            stdout=stream,
            stderr=stream,
            env={**os.environ, "TMPDIR": str(private)},
            start_new_session=True,
        )
    serial = f"127.0.0.1:{launch.adb_port}"
    try:
        boot_android.wait_for_adb(adb, serial, process, options.boot_timeout)
        guest = Guest(
            str(adb),
            serial,
            process,
            log,
            private / "unused-video.log",
            guest_tools.Console(private),
        )
        with GuestLog(guest, private / f"{attempt}-logcat.log").capture(
            drain=not root
        ) as guest_log:
            try:
                if not boot_android.wait_for_boot_completed(
                    adb, serial, process, options.boot_timeout
                ):
                    raise Failure("guest did not complete boot")
                if not locked and not root:
                    boot_android.provision_guest(adb, serial)
                yield guest, guest_log
                if not root:
                    guest_log.require_live()
            finally:
                # Keep ADB and logcat attached while the emulator shuts down.
                boot_android.stop_guest(process)
        guest_tools.check_color_crashes(guest, primary_failed=False)
    finally:
        boot_android.disconnect_adb(adb, serial)
        if process.poll() is None:
            boot_android.stop_guest(process)


def install_probe(guest: Guest, apk: Path) -> None:
    shell(guest, "input keyevent KEYCODE_WAKEUP")
    shell(guest, "wm dismiss-keyguard")
    require(
        "Success" in adb_text(guest, "install", str(apk), timeout=90), "APK installation failed"
    )


def check_absent_package(options: argparse.Namespace, adb: Path) -> None:
    with tempfile.TemporaryDirectory(prefix="speech-root-", dir=options.work_dir) as directory:
        private = Path(directory)
        with boot(options, adb, private, "absent", root=True) as (guest, _):
            try:
                require(
                    shell(guest, "getenforce").strip() == "Enforcing",
                    "rooted proof boot must enforce SELinux",
                )
                rooted = root_tools.Launch(str(adb), guest.serial, guest.process, guest.log)
                root_tools.set_up_magisk_app(rooted, options)
                require(
                    "uid=0" in root_tools.grant_shell_su(rooted), "test shell did not gain root"
                )
                require(
                    shell(guest, "getenforce").strip() == "Enforcing",
                    "test root must preserve SELinux enforcing",
                )
                install_probe(guest, options.probe_apk)
                select_engine(guest)
                probe = Probe(guest, private / "instrumentation.log")
                try:
                    require(
                        probe.await_reply(0, 18)["verdict"] == "READY", "probe did not become ready"
                    )
                    probe.run("hold")
                    require(
                        rooted.su(f"pm uninstall --user 0 {ESPEAK}") == "Success",
                        "test root did not remove eSpeak NG for user 0",
                    )
                    packages = shell(guest, f"pm list packages --user 0 {ESPEAK}").splitlines()
                    require(
                        f"package:{ESPEAK}" not in packages,
                        "eSpeak NG is still installed for user 0",
                    )
                    probe.run("unusable")
                    assert_identity(stats(guest))
                    require(
                        shell(guest, "getenforce").strip() == "Enforcing",
                        "absence subcase must enforce SELinux",
                    )
                finally:
                    probe.close()
            finally:
                guest_tools.check_color_crashes(guest, primary_failed=sys.exc_info()[0] is not None)
    print(
        "PASS rooted absence subcase: eSpeak NG removed for user 0 under enforcing SELinux",
        flush=True,
    )


def host_stats(guest: Guest) -> dict[str, int]:
    text = shell(guest, f"dumpsys -t 2 activity service {SERVICE}", timeout=4)
    return {key: int(value) for key, value in re.findall(r"\b(host[A-Za-z0-9_]+)=(\d+)\b", text)}


def host_ready(guest: Guest, host: StubHost) -> None:
    def ready() -> bool | None:
        host.check()
        return (
            True if host.paired.is_set() and host_stats(guest).get("hostAvailable") == 1 else None
        )

    until("paired and available speech host", 36, ready)


def check_second_user_peer(guest: Guest, private: Path) -> None:
    created = shell(guest, "pm create-user SpeechProofPeer", timeout=20)
    match = re.search(r"Success: created user id (\d+)", created)
    require(
        match is not None and int(match[1]) > 0, "could not create disposable speech proof user"
    )
    user = int(match[1])
    try:
        require(
            "Success" in shell(guest, f"am start-user -w {user}", timeout=30),
            "could not start disposable speech proof user",
        )
        installed = shell(guest, f"cmd package install-existing --user {user} {PROBE}")
        require(
            f"installed for user: {user}" in installed,
            "probe was not installed for the second user",
        )
        peer = Probe(guest, private / "second-user-instrumentation.log", user=user)
        try:
            require(
                peer.await_reply(0, 18)["verdict"] == "READY", "second user probe did not start"
            )
            require(
                peer.run("relay-denied")["socket"] == "EACCES",
                "second user connected to the speech relay",
            )
        finally:
            peer.close()
    finally:
        require(
            "Success" in shell(guest, f"pm remove-user {user}", timeout=30),
            "could not remove disposable speech proof user",
        )


def check_host_tone(probe: Probe, host: StubHost) -> dict[str, str]:
    trial = host.plan("normal")
    reply = probe.run("host-tone")
    require(
        trial.phase == "done"
        and trial.tag == "en-US"
        and int(reply["sample_rate"]) == 22050
        and int(reply["bytes"]) == trial.byte_count
        and reply["pcm_sha256"] == trial.pcm_sha256,
        "the Android callbacks did not contain exactly this host tone",
    )
    return reply


def phase_reached(host: StubHost, trial: Trial, phase: str) -> None:
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        host.check()
        if trial.phase == phase:
            return
        time.sleep(0.005)
    raise Failure(f"stub {trial.mode} never reached {phase}")


def capture_host_pcm(
    guest: Guest, probe: Probe, private: Path, mode: str
) -> tuple[dict[str, str], bytes]:
    reply = probe.run(mode)
    capture = private / "host-callbacks.pcm"
    try:
        save_capture(
            guest, capture, "exec-out", "run-as", PROBE, "cat", "files/speech-host.pcm", timeout=15
        )
        require(
            capture.stat().st_size == int(reply["bytes"]) < 4 * 1024 * 1024
            and int(reply["sample_rate"]) == SAMPLE_RATE,
            "speech PCM capture has the wrong size or format",
        )
        pcm = capture.read_bytes()
        require(
            hashlib.sha256(pcm).hexdigest() == reply["pcm_sha256"],
            "speech PCM differs from its own callbacks",
        )
        return reply, pcm
    finally:
        shell(guest, f"run-as {PROBE} rm -f files/speech-host.pcm")
        capture.unlink(missing_ok=True)


def pcm_envelope(pcm: bytes) -> list[float]:
    samples = array.array("h", pcm)
    if sys.byteorder != "little":
        samples.byteswap()
    block = SAMPLE_RATE * PCM_TOLERANCE_MS // 1000
    return [
        math.sqrt(sum(sample * sample for sample in samples[start : start + block]) / block)
        for start in range(0, len(samples), block)
    ]


def verify_recovery_pcm(actual: bytes, trial: Trial, expected_suffix: bytes) -> tuple[int, int]:
    prefix_bytes = trial.byte_count
    if prefix_bytes and (
        len(actual) < prefix_bytes
        or hashlib.sha256(actual[:prefix_bytes]).hexdigest() != trial.pcm_sha256
    ):
        # Only the third frame of this abort can be missing. CREDIT for it
        # makes it mandatory too, even though the stub never sent DONE.
        confirmed = trial.confirmed_bytes
        require(
            trial.mode == "kill-before-done"
            and confirmed == 2 * STUB_PCM_BYTES
            and actual.startswith(tone(trial.request, 0, confirmed // 2)),
            "recovery did not preserve the exact host prefix",
        )
        prefix_bytes = confirmed
        # Detect the first 16 samples of frame three at the presumed fallback boundary.
        require(
            not actual.startswith(tone(trial.request, prefix_bytes // 2, 16), prefix_bytes),
            "recovery delivered a partial host PCM frame",
        )
    suffix = actual[prefix_bytes:]
    difference = abs(len(expected_suffix) - len(suffix))
    require(
        bool(suffix) and difference * 1000 <= PCM_TOLERANCE_MS * SAMPLE_RATE * 2,
        f"recovery suffix duration differs from the direct substring by {difference} PCM bytes",
    )
    # Independently rendered eSpeak samples can drift a few frames. Compare the short-time
    # amplitude envelope with up to one block of alignment instead of comparing sample bytes.
    expected, observed = pcm_envelope(expected_suffix), pcm_envelope(suffix)
    total = sum(expected) + sum(observed)
    require(total > 0, "recovery suffix was silent")
    expected = [0.0, *expected, 0.0]
    errors = []
    for shift in range(3):
        aligned = [0.0] * shift + observed
        count = max(len(expected), len(aligned))
        errors.append(
            sum(
                abs(left - right)
                for left, right in zip(
                    expected + [0.0] * (count - len(expected)),
                    aligned + [0.0] * (count - len(aligned)),
                )
            )
        )
    require(
        min(errors) <= total * 0.15, "recovery suffix does not match the direct substring's audio"
    )
    return prefix_bytes, difference


def verify_later_callers(result: dict[str, str], rendered: list[Trial]) -> None:
    for caller, text, trial in zip(
        ("independent", "replacement"), (INDEPENDENT_SAMPLE, REPLACEMENT_SAMPLE), rendered
    ):
        require(
            trial.text_sha256 == hashlib.sha256(text).hexdigest(),
            f"{caller} caller did not render its own text",
        )
        require(
            int(result[f"{caller}_bytes"]) == trial.byte_count
            and result[f"{caller}_pcm_sha256"] == trial.pcm_sha256,
            f"{caller} caller did not receive its own host PCM",
        )


def host_storm(
    guest: Guest, probe: Probe, host: StubHost, private: Path, *, row: int = 3
) -> list[tuple[int, int, int, int]]:
    cases = (
        "never-ack",
        "kill-before-ack",
        "kill-before-pcm",
        "kill-after-pcm",
        "kill-before-done",
        "stall-before-pcm",
        "stall-after-pcm",
        "stall-before-done",
        "truncate",
        "truncate-start",
        "range-ahead",
        "withdraw",
        "refuse-1",
        "refuse-2",
        "refuse-3",
        "refuse-4",
        "refuse-5",
    )
    _, direct_full = capture_host_pcm(guest, probe, private, "direct-host-text-pcm")
    _, direct_suffix = capture_host_pcm(guest, probe, private, "direct-host-suffix-pcm")
    for mode in cases:
        host_ready(guest, host)
        first = len(host.observed())
        trial = host.plan(mode)
        answer, pcm = capture_host_pcm(guest, probe, private, "host-recovery-pcm")
        require(
            trial.request > 0 and int(answer["bytes"]) > 0,
            f"{mode} did not qualify a host request and terminal",
        )
        if mode.startswith("kill-"):
            require(trial.phase == "killed", f"{mode} did not abort the host connection")
        if mode == "truncate":
            continued = host.observed()[first:]
            require(
                len(continued) == 2
                and continued[1].request == trial.request
                and continued[1].chunk == trial.chunk + 1
                and 0 < trial.marker < trial.units
                and continued[1].text_sha256
                == hashlib.sha256(HOST_SAMPLE[trial.marker :]).hexdigest(),
                "truncation did not send the suffix as the next chunk",
            )
            tail = continued[1]
            require(
                len(pcm) == trial.byte_count + tail.byte_count
                and hashlib.sha256(pcm[: trial.byte_count]).hexdigest() == trial.pcm_sha256
                and hashlib.sha256(pcm[trial.byte_count :]).hexdigest() == tail.pcm_sha256,
                "truncation did not deliver both host chunks in order",
            )
            proof = f"hostPrefix={trial.byte_count} hostSuffix={tail.byte_count}"
        else:
            require(len(host.observed()[first:]) == 1, f"{mode} submitted a second host chunk")
            require(
                trial.marker in (0, HOST_SAMPLE.index(b" ") + 1),
                "stub set an unexpected recovery checkpoint",
            )
            expected = direct_suffix if trial.marker else direct_full
            prefix_bytes, difference = verify_recovery_pcm(pcm, trial, expected)
            proof = (
                f"hostPrefix={prefix_bytes} delegatedSuffix={len(pcm) - prefix_bytes} "
                f"directSuffix={len(expected)} delta={difference}"
            )
            ranges = json.loads(answer["ranges"])
            require(
                ranges.count(trial.marker) >= (2 if prefix_bytes else 1),
                f"{mode} did not resume at the expected text offset {trial.marker}: {ranges}",
            )
        if mode in ("stall-before-pcm", "stall-after-pcm", "stall-before-done"):
            require(trial.stopped, f"{mode} did not send STOP before fallback")
        if mode == "withdraw":
            host.restore.set()
        print(
            f"PASS {row} {mode} bytes={answer['bytes']} {proof} ranges={answer['ranges']}",
            flush=True,
        )

    stopped = []
    for mode, phase in (
        ("flush-before-ack", "speak"),
        ("flush-before-pcm", "ack"),
        ("flush-after-pcm", "pcm"),
        ("flush-before-done", "pcm"),
    ):
        host_ready(guest, host)
        first = len(host.observed())
        trial = host.plan(mode)
        start = probe.send("host-start")
        phase_reached(host, trial, phase)
        flush = probe.send("host-flush")
        probe.result(start, 18)
        result = probe.result(flush, 35)
        rendered = host.observed()[first:]
        require(
            trial.stopped
            and int(result["independent_bytes"]) > 0
            and int(result["replacement_bytes"]) > 0,
            f"{mode} did not stop the tagged request and preserve both later requests",
        )
        require(
            len(rendered) == 3
            and rendered[0] is trial
            and all(item.phase == "done" for item in rendered[1:]),
            f"{mode} did not render both subsequent host tones",
        )
        verify_later_callers(result, rendered[1:])
        stopped.append(
            (
                trial.request,
                rendered[1].request,
                int(result["stopped_at_ms"]),
                int(result["replacement_at_ms"]),
            )
        )
        print(
            f"PASS {row} {mode} stopped={result['stopped_at_ms']} "
            f"independentBytes={result['independent_bytes']} replacementBytes={result['replacement_bytes']}",
            flush=True,
        )
    return stopped


def tone_is_present(pcm: array.array, sample_rate: int, request: int) -> bool:
    # Use overlapping blocks long enough to distinguish neighboring stub frequencies.
    block = sample_rate * 32 // 1000
    angle = 2 * math.pi * tone_frequency(request) / sample_rate
    cosines = tuple(math.cos(angle * index) for index in range(block))
    sines = tuple(math.sin(angle * index) for index in range(block))
    for first in range(0, len(pcm) - block + 1, block // 2):
        window = pcm[first : first + block]
        power = sum(sample * sample for sample in window)
        if power < 64 * 64 * block:
            continue
        sine = sum(sample * phase for sample, phase in zip(window, sines))
        cosine = sum(sample * phase for sample, phase in zip(window, cosines))
        if 2 * (sine * sine + cosine * cosine) >= 0.8 * block * power:
            return True
    return False


def verify_sink(
    pcm: array.array,
    sample_rate: int,
    anchor_frame: int,
    anchor_nanos: int,
    stopped: list[tuple[int, int, int, int]],
) -> None:
    for prior, later, stop_ms, done_ms in stopped:
        start = anchor_frame + (stop_ms * 1_000_000 - anchor_nanos) * sample_rate // 1_000_000_000
        end = anchor_frame + (done_ms * 1_000_000 - anchor_nanos) * sample_rate // 1_000_000_000
        require(0 <= start < end <= len(pcm), "playback capture did not span the stop interval")
        window = pcm[start:end]
        require(
            tone_is_present(window, sample_rate, later),
            "capture missed the independent caller's tone",
        )
        require(
            not tone_is_present(window, sample_rate, prior),
            "stopped request's tone followed onStop at the sink",
        )


def capture_sink(guest: Guest, probe: Probe, host: StubHost, private: Path) -> None:
    shell(guest, f"pm grant {PROBE} android.permission.RECORD_AUDIO")
    probe.run("capture-request")

    def approval_button() -> tuple[int, int] | None:
        shell(guest, "uiautomator dump /data/local/tmp/speech-capture.xml", timeout=8)
        tree = shell(guest, "cat /data/local/tmp/speech-capture.xml")
        if "screen_share_dialog_title" not in tree or "Speech proof" not in tree:
            return None
        return node_center(tree, "resource-id", "android:id/button1")

    try:
        x, y = until("speech proof MediaProjection prompt", 15, approval_button)
        shell(guest, f"input tap {x} {y}")
    finally:
        shell(guest, "rm -f /data/local/tmp/speech-capture.xml")
    probe.run("capture-start")
    try:
        stopped = host_storm(guest, probe, host, private, row=4)
    finally:
        summary = probe.run("capture-stop")
    recorded = private / "playback.pcm"
    try:
        save_capture(
            guest,
            recorded,
            "exec-out",
            "run-as",
            PROBE,
            "cat",
            "files/speech-playback.pcm",
            timeout=35,
        )
        data = array.array("h", recorded.read_bytes())
        if sys.byteorder != "little":
            data.byteswap()
        require(len(data) == int(summary["samples"]), "playback capture sample count differs")
        verify_sink(
            data,
            int(summary["sample_rate"]),
            int(summary["anchor_frame"]),
            int(summary["anchor_nanos"]),
            stopped,
        )
    finally:
        shell(guest, f"run-as {PROBE} rm -f files/speech-playback.pcm")
        recorded.unlink(missing_ok=True)
    print(
        f"PASS 4 independent tones seen and {len(stopped)} stopped tones absent at the sink",
        flush=True,
    )


def page_description() -> str:
    """The paragraph of the engine page in its default language, as the page shows it."""
    (string,) = ET.parse(PAGE_STRINGS).getroot().findall("string[@name='speech_about_description']")
    return (string.text or "").replace("\\'", "'")


def check_engine_page(hierarchy: str, description: str) -> None:
    """The view tree is the label as the title and, under it, the one paragraph, with nothing to press."""
    nodes = list(ET.fromstring(hierarchy).iter("node"))
    require(
        {node.get("package") for node in nodes} == {ENGINE},
        "the screen does not show only the engine page",
    )
    controls = [
        node.get("class")
        for node in nodes
        if "true" in (node.get("checkable"), node.get("clickable"), node.get("long-clickable"))
    ]
    require(not controls, f"the engine page has controls: {controls}")
    content = [node for node in nodes if node.get("resource-id") == "android:id/content"]
    require(len(content) == 1, "the engine page has no single content view")
    below = [(node.get("class"), node.get("text")) for node in content[0].iter("node")][1:]
    require(
        below == [("android.widget.ScrollView", ""), ("android.widget.TextView", description)],
        f"the engine page's content is not its one paragraph: {below}",
    )
    shown = [
        value for node in nodes for value in (node.get("text"), node.get("content-desc")) if value
    ]
    require(
        sorted(shown) == sorted([ENGINE_LABEL, description]),
        f"the engine page does not show exactly its two strings: {shown}",
    )
    # The theme draws edge to edge: the text alone would not show a paragraph hidden behind the title bar.
    spans = {
        node.get("text"): re.fullmatch(r"\[\d+,(\d+)\]\[\d+,(\d+)\]", node.get("bounds", ""))
        for node in nodes
        if node.get("text")
    }
    title, body = spans.get(ENGINE_LABEL), spans.get(description)
    require(
        title is not None and body is not None and int(title[2]) <= int(body[1]),
        "the engine page's paragraph is not below its title",
    )


def night_mode(guest: Guest, value: str = "") -> str:
    """Android's night mode as its uimode command reports it, after setting `value` if one is given."""
    report = shell(guest, f"cmd uimode night {value}".rstrip())
    mode = re.search(r"Night mode: (\w+)", report)
    require(
        mode is not None and value in ("", mode[1]),
        f"night mode is not {value or 'readable'}: {report!r}",
    )
    return mode[1]


def light_status_bars(report: str) -> bool | None:
    """Whether `dumpsys window windows` holds light status bars for the engine page; None without its window."""
    header = rf"^ *Window #\d+ Window\{{\S+ u\d+ {re.escape(ENGINE_PAGE)}\}}:\n"
    states = set()
    for window in re.finditer(header + r"((?: {4}.*\n)*)", report, re.M):
        if "mAttrs=" in window[1]:
            # The window manager prints no apr line for a window with no appearance flag.
            appearance = re.search(r"^ *apr=(.*)$", window[1], re.M)
            states.add(appearance is not None and "LIGHT_STATUS_BARS" in appearance[1].split())
    return states.pop() if len(states) == 1 else None


def expect_status_bars(guest: Guest, light: bool) -> None:
    until(
        f"{'light' if light else 'no light'} status bars on the engine page with night mode "
        f"{'off' if light else 'on'}",
        15,
        lambda: (
            True if light_status_bars(shell(guest, "dumpsys window windows")) is light else None
        ),
    )


def engine_page_row(guest: Guest, probe: Probe) -> None:
    shell(guest, "input keyevent KEYCODE_WAKEUP && wm dismiss-keyguard")
    prior = night_mode(guest)
    try:
        night_mode(guest, "no")
        component = probe.run("settings-page")["component"]
        require(component == ENGINE_PAGE, f"Android's speech settings would open {component}")

        def read() -> str | None:
            path = "/data/local/tmp/kernarium-speech-page.xml"
            report = shell(guest, f"uiautomator dump {path} && cat {path}", timeout=10)
            _, _, xml = report.partition("<?xml")
            return "<?xml" + xml if f'package="{ENGINE}"' in xml else None

        check_engine_page(until("the speech engine page", 20, read), page_description())
        # The page draws behind the status bar, so its theme decides whether the icons can be read.
        expect_status_bars(guest, light=True)
        night_mode(guest, "yes")
        expect_status_bars(guest, light=False)
    finally:
        night_mode(guest, prior)
    shell(guest, "input keyevent KEYCODE_HOME")
    print(
        "PASS 10 Android's settings intent opened the engine page with its title, one paragraph and "
        "status bars that follow night mode",
        flush=True,
    )


def expected_han(locale: str) -> str:
    language, *rest = locale.split("-")
    region = next((part for part in rest if len(part) == 2 or part.isdecimal()), "")
    if region in ("HK", "MO"):
        return "zh-HK"
    if region == "TW" or (not region and "Hant" in rest):
        return "zh-TW"
    return "ja" if language == "ja" else "zh-CN"


def save_capture(guest: Guest, path: Path, *arguments: str, timeout: int) -> None:
    with path.open("wb") as stream:
        result = subprocess.run(
            [guest.adb, "-s", guest.serial, *arguments],
            stdin=subprocess.DEVNULL,
            stdout=stream,
            stderr=subprocess.STDOUT,
            timeout=timeout,
        )
    require(result.returncode == 0, f"could not collect {path.name}")


def host_canary(guest: Guest, private: Path) -> None:
    captures = {name: private / f"privacy-{name}.log" for name in ("logcat", "dumpsys", "crash")}
    save_capture(guest, captures["logcat"], "logcat", "-b", "all", "-d", timeout=45)
    save_capture(guest, captures["dumpsys"], "shell", "dumpsys", timeout=60)
    prior = pid_values(shell(guest, f"pidof {ENGINE} || true"))
    require(bool(prior), "speech engine absent before the canary crash")
    save_capture(
        guest, captures["crash"], "shell", "am", "crash", "--user", "0", ENGINE, timeout=15
    )
    until(
        "forced speech engine crash",
        10,
        lambda: (
            True
            if not prior.intersection(pid_values(shell(guest, f"pidof {ENGINE} || true")))
            else None
        ),
    )
    with captures["crash"].open("ab") as stream:
        log = guest.adb_run("logcat", "-b", "crash", "-d", timeout=20)
        require(log.returncode == 0, "could not collect engine crash log")
        stream.write(log.stdout)
    report = private / "privacy-bugreport.zip"
    save_capture(guest, private / "privacy-bugreport.log", "bugreport", str(report), timeout=190)
    require(report.is_file(), "bugreportz did not return an archive")
    check_canary(SPEECH_CANARY, captures, report)
    print("PASS 9 canary absent from all logcat buffers, dumpsys, bugreport and crash", flush=True)


def host_profile_rows(
    guest: Guest, probe: Probe, private: Path, options: argparse.Namespace
) -> tuple[bool, str]:
    require(shell(guest, "getenforce").strip() == "Enforcing", "proof guest must enforce SELinux")
    require(
        shell(guest, "getprop ro.kernarium.speech").strip() == "1",
        "guest has no speech protocol 1 property",
    )
    require(
        probe.run("relay-denied")["socket"] == "EACCES",
        "ordinary app connected to the speech relay",
    )
    check_shell_peer(guest, options.vsockprobe_dex)
    check_second_user_peer(guest, private)
    port = sms_tools.vsock_forward_port(guest.log, guest.process, SPEECH_PORT)
    select_engine(guest)
    probe.run("hold")
    host = StubHost(port)
    try:
        host_ready(guest, host)
        require(
            process_context(guest, ENGINE).split(":")[2] == "kernarium_speech",
            "wrong speech engine domain",
        )
        require(
            process_context(guest, "kernarium_speech_relay").split(":")[2]
            == "kernarium_speech_relay",
            "wrong speech relay domain",
        )
        print(
            "PASS 1 right peer paired; shell and both ordinary app peers denied with EACCES",
            flush=True,
        )
        print("NOTE 1 system_server exclusion by policy, not by run", flush=True)
        baseline = check_host_tone(probe, host)
        espeak_context = process_context(guest, ESPEAK)
        rebuilds = stats(guest)["rebuilds"]
        try:
            changed = shell(guest, f"pm disable-user --user 0 {ESPEAK}")
            require("disabled-user" in changed, "eSpeak NG did not become disabled")
            disabled = check_host_tone(probe, host)
            probe.run("host-fallback-unusable")
        finally:
            restore_espeak(guest)
        wait_for_rebuild(guest, rebuilds)
        counters = host_stats(guest)
        gap = counters["hostLongestGapMillis"]
        measured_gap = (gap + 9) // 10 * 10
        embedded_gap = counters.get("hostDeliveryGapMillis")
        require(
            measured_gap == embedded_gap,
            f"relay gap {gap} ms rounds to {measured_gap} ms but embedded G is {embedded_gap} ms",
        )
        print(
            f"PASS 2 host tone {baseline['bytes']} bytes; first non-silent PCM "
            f"{baseline['first_non_silent_ms']} ms and {disabled['first_non_silent_ms']} ms with eSpeak NG disabled; "
            f"relay gap {gap} ms G={embedded_gap} ms",
            flush=True,
        )

        host_storm(guest, probe, host, private)
        if options.allow_playback_capture:
            capture_sink(guest, probe, host, private)
        else:
            print(
                "NOT SHOWN 4 MediaProjection approval for this disposable guest was not requested",
                flush=True,
            )
        for mode in ("over-credit", "flood"):
            host_ready(guest, host)
            baseline = host_stats(guest).get("hostProtocolErrors", 0)
            trial = host.plan(mode)
            probe.run("host-tone")
            require(
                trial.request > 0 and host_stats(guest).get("hostProtocolErrors", 0) > baseline,
                f"{mode} did not close for a protocol error",
            )
            print(f"PASS 5 {mode} closed and used eSpeak NG", flush=True)
    finally:
        host.close()
        probe.run("release")

    shell(guest, f"am force-stop --user 0 {ENGINE}")
    until(
        "engine absent before hold",
        10,
        lambda: True if not shell(guest, f"pidof {ENGINE} || true").strip() else None,
    )
    held = socket.create_connection(("127.0.0.1", port), timeout=4)
    try:
        seconds = idle_hold(held, 60)
        require(
            not shell(guest, f"pidof {ENGINE} || true").strip(), "engine started during the hold"
        )
        print(
            f"PASS 6 original host connection held for {seconds:.3f} s with no engine process",
            flush=True,
        )
        host = StubHost(port, connection=held)
        try:
            probe.run("hold")
            host_ready(guest, host)
            with forced_idle(guest):
                check_host_tone(probe, host)
            print("PASS 7 exact host tone while forced deep idle", flush=True)

            before = len(host.observed())
            probe.run("host-language")
            tags = [trial.tag for trial in host.observed()[before:]]
            require(
                tags == ["en-US", "fr-FR"], f"LocaleSpan selected the wrong host languages: {tags}"
            )
            before = len(host.observed())
            han = probe.run("host-han")
            tags = [trial.tag for trial in host.observed()[before:]]
            require(
                tags == ["en-US", expected_han(han["system_locale"])],
                f"Han was not sent under its system language rule: {tags}",
            )
            before = len(host.observed())
            probe.run("host-picker")
            picker = [trial.tag for trial in host.observed()[before:]]
            require(
                len(picker) == 2 and picker[0] == "en-US" and picker[1] in ("ja", "ja-JP"),
                f"the Japanese picker name used the wrong tag: {picker}",
            )
            before = len(host.observed())
            probe.run("host-character")
            runs = host.observed()[before:]
            require(
                len(runs) == 2
                and runs[1].tag == "en-US"
                and runs[1].text_sha256 == hashlib.sha256(b"LAO LETTER KO").hexdigest(),
                "the single character did not use its English Unicode name",
            )
            print(
                f"PASS 8 LocaleSpan, picker, Han and Unicode name; system Han tag {tags[1]}",
                flush=True,
            )
            # Before row 9, whose forced crash may leave a system dialog over the page.
            engine_page_row(guest, probe)
            host_canary(guest, private)
        finally:
            host.close()
    finally:
        held.close()
    return options.allow_playback_capture, espeak_context


def run_host_profile(options: argparse.Namespace, adb: Path) -> bool:
    private = Path(tempfile.mkdtemp(prefix="speech-host-proof-", dir=options.work_dir))
    print(f"Speech proof evidence in {private}", flush=True)
    try:
        with boot(options, adb, private, "host", speech_forward=True) as (guest, log):
            install_probe(guest, options.probe_apk)
            probe = Probe(guest, private / "host-instrumentation.log")
            try:
                require(
                    probe.await_reply(0, 18)["verdict"] == "READY", "speech probe did not start"
                )
                shown, espeak_context = host_profile_rows(guest, probe, private, options)
            finally:
                probe.close()
                guest_tools.check_color_crashes(guest, primary_failed=sys.exc_info()[0] is not None)
        check_logs(log, espeak_context)
        print("PASS 11 no enforcing denial in the complete speech profile capture", flush=True)
        return shown
    finally:
        disk = private / "instance"
        if disk.exists():
            shutil.rmtree(disk)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--release", type=Path, required=True)
    parser.add_argument("--probe-apk", type=Path, required=True)
    parser.add_argument("--emulator", type=Path, required=True)
    parser.add_argument("--adb", default="adb")
    parser.add_argument("--adb-port", type=int, default=guest_tools.slot_ports.slot_port(0, 5598))
    parser.add_argument("--boot-timeout", type=int, default=600)
    parser.add_argument("--memory", default="4G")
    parser.add_argument("--work-dir", type=Path)
    parser.add_argument(
        "--stage2b", action="store_true", help="qualify the host speech relay profile"
    )
    parser.add_argument("--vsockprobe-dex", type=Path)
    parser.add_argument(
        "--allow-playback-capture",
        action="store_true",
        help="approve the test-only MediaProjection prompt in this disposable guest",
    )
    options = parser.parse_args()
    if not options.probe_apk.is_file():
        parser.error("missing speech probe APK")
    if options.boot_timeout < 1:
        parser.error("--boot-timeout must be positive")
    if options.stage2b and (options.vsockprobe_dex is None or not options.vsockprobe_dex.is_file()):
        parser.error("stage 2b requires the sealed vsockprobe DEX")
    try:
        adb = boot_android.resolve_executable(options.adb, sdk_fallback=True)
        if options.stage2b:
            shown = run_host_profile(options, adb)
            print(
                "PASS Android host speech proof"
                if shown
                else "PASS Android host speech rows run; row 4 remains open"
            )
            return 0
        check_absent_package(options, adb)
        with tempfile.TemporaryDirectory(
            prefix="android-speech-", dir=options.work_dir
        ) as directory:
            private = Path(directory)
            with boot(options, adb, private, "first") as (guest, first_log):
                install_probe(guest, options.probe_apk)
                probe = Probe(guest, private / "instrumentation.log")
                try:
                    require(
                        probe.await_reply(0, 18)["verdict"] == "READY", "probe did not become ready"
                    )
                    first_espeak = rows(guest, probe, first_log)
                finally:
                    probe.close()
                    guest_tools.check_color_crashes(
                        guest, primary_failed=sys.exc_info()[0] is not None
                    )
                talkback(guest, True)
                # This credential exists only on the disposable test disk. The second boot never enters it.
                require(
                    "set" in shell(guest, "locksettings set-pin 4368"),
                    "could not arm Direct Boot test",
                )
                shell(guest, "sync")
            with boot(options, adb, private, "locked", locked=True) as (guest, locked_log):
                try:
                    require(
                        user_locked(guest),
                        "user was already unlocked at start of TalkBack Direct Boot row",
                    )
                    pids = speech_from_talkback(guest, locked_log, locked=True)
                    require(user_locked(guest), "user unlocked during the TalkBack Direct Boot row")
                    require(
                        process_context(guest, ENGINE).split(":")[2] == "kernarium_speech",
                        "wrong Direct Boot domain",
                    )
                    end = locked_log.mark("locked-row-end")
                    check_talkback_switches(locked_log, 0, end, pids)
                    print("PASS 5 TalkBack spoke before first unlock", flush=True)
                    locked_espeak = process_context(guest, ESPEAK)
                finally:
                    guest_tools.check_color_crashes(
                        guest, primary_failed=sys.exc_info()[0] is not None
                    )
            check_logs(first_log, first_espeak)
            check_logs(locked_log, locked_espeak)
            print("PASS 9 no SELinux denials in either complete unrooted capture", flush=True)
    except (
        Failure,
        root_tools.Failure,
        boot_android.LauncherError,
        sms_tools.Failure,
        ProtocolError,
        subprocess.SubprocessError,
        OSError,
        ValueError,
        ET.ParseError,
        zipfile.BadZipFile,
    ) as exc:
        print(f"FAIL Android speech proof: {exc}", file=sys.stderr)
        return 1
    print("PASS Android speech proof")
    return 0


if __name__ == "__main__":
    sys.exit(main())
