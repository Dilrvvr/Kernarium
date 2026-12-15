#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Qualify the media bridge tool (`kernarium_media`) in a booted Android guest.

android/lineage-24/overlay/media_bridge is `kernarium_media serve 1`, a Java tool that Andarium starts as the adb
shell user over its adb connection: it reads the active media session of the guest and writes it, with its picture, as
binary frames on standard output, and carries out the host's commands from standard input. The tool has no service, file,
socket, property or SELinux rule of its own. The frames and their bounds are the header of the golden file
(tests/unit/andarium/fixtures/media-bridge-golden-frames.txt); this runner reads the stream with its own decoder
(media_bridge_wire.py), written from that header, and judges every frame it receives (bounds, order, serial, the picture
before the NOW that names it, rates). It boots the release with the macOS launcher (tools/boot_android.py) and checks,
as the adb shell user:

- the image: the wrapper and its jar are installed and the wrapper resolves on the shell's PATH, `ro.kernarium.media_bridge`
  is 1, and the shell is the shell domain;
- the command line: no arguments, a missing, unknown or extra argument, and a version that is not a digit are status 64
  with one line on standard error; a version the tool does not speak (2, 9) is status 2; neither writes a frame;
- the idle stream: with no media session HELLO (version 1, largest picture 512, no flags) comes first, then one NOW with no
  session and serial 0, then nothing while nothing changes; the end of the host's side of the stream ends the tool with
  status 0, an empty standard error and no process left;
- the host's bytes the tool must refuse (every `refuse-tool` vector of the golden file: a wrong magic, a reserved byte, a
  length over the bound, a truncated frame, a short or overrunning command, a package over 255 bytes, text that is not
  UTF-8): status 2, one line on standard error and no frame after it; and frames it must skip (an unknown type, a HELLO from
  the host) and a command split over two writes, after which it still answers;
- the commands with no session: every operation answers one RESULT with the id of its command (no such session for a
  valid operation, not supported for an operation that does not exist, failed for a seek outside its range, no such session
  for a name that is no package), at most 8 a second are carried out (a burst of 40 is answered in order and the excess
  fails), and the next second the tool answers again;
- the denials: no new `avc: denied` of the shell domain names the tool's own process while it ran.

With a media player in the guest (`--player-package`, default the image's own music app, Twelve) the runner also makes three
tracks (MP3 files that the runner writes, with tags and a picture; media_bridge_tones.py), has the player index them and plays
one by driving its screen (uiautomator and taps; a step that cannot find its way names what was on screen), and checks:

- the session: the platform lists it and the tool's first NOW with a playing session names the player's package, the tags
  as text (exactly), the usage and content type of music, a local playback, the speed 1.0, a duration near the file's, a
  position inside it, and actions that offer pause; its picture (if the session has one) is a whole ARTWORK before the NOW
  that names it, and its colour is reported; the stream then stays quiet while the playback goes on;
- the commands: pause, play and toggle change the player's state as the NOW and the platform's own dump show, a seek moves
  the position, next and previous reach the player, skip forward and backward answer what the actions offer, a command for
  another package or one that is no package name answers no such session and changes nothing, a stop is carried out;
- the end of the session: with the player stopped by `am force-stop` a NOW with no session follows, and the tool ends with
  status 0 when the host's side closes.

Not automated here: that a hostile application cannot make the tool write more than the bounds allow (the tool's JVM test
drives the production core with such sessions), the host client's own handling of these frames, and a guest suspend (the
position carried forward across it). The runner is opt-in: it needs the macos-android17 executable, an installed release
that carries the tool, and an adb client. Every wait has a deadline, the guest's launcher is stopped through its own process
on any exit, and the guest is reached through the shared adb server, always named with `-s`.
usage: run_android_media_bridge.py --emulator uml-darwin-android17 [--release DIR] [--serial HOST:PORT] [--no-player]
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import importlib.util
import os
import pathlib
import queue
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import xml.etree.ElementTree as ElementTree
from typing import Callable, NamedTuple

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import media_bridge_tones as tones  # noqa: E402
import media_bridge_wire as wire  # noqa: E402

# The orientation runner owns the guest: its launcher and its adb.
SPEC = importlib.util.spec_from_file_location(
    "run_android_orientation", HERE / "run_android_orientation.py"
)
assert SPEC is not None and SPEC.loader is not None
orient = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = orient  # dataclasses resolve their annotations through sys.modules
SPEC.loader.exec_module(orient)
Failure = orient.Failure
Report = orient.Report

GOLDEN = HERE.parents[1] / "unit" / "andarium" / "fixtures" / "media-bridge-golden-frames.txt"
COMMAND = "kernarium_media"
WRAPPER_PATH = "/system_ext/bin/kernarium_media"
JAR_PATH = "/system_ext/framework/kernarium_media.jar"
PROPERTY = "ro.kernarium.media_bridge"
SHELL_CONTEXT = "u:r:shell:s0"
EXIT_USAGE = 64
EXIT_REFUSED = 2
PLAYER = "org.lineageos.twelve"
NOBODY = "org.example.nobody"

#: The tool's own start: a JVM in a guest, from the adb command to the first frame.
START_SECONDS = 90
FRAME_SECONDS = 15
EXIT_SECONDS = 20
RESULT_SECONDS = 10
IDLE_SECONDS = 4
# How long the tool idles before it is measured, and what an idle tool may cost in private dirty memory: three times what a start
# measured (35 MiB), a trip-wire for a start that costs far more and not a limit that the tool states.
MEMORY_SETTLE_SECONDS = 5
IDLE_PRIVATE_DIRTY_KB = 105 * 1024
#: The state of the player after a command, as the NOW shows it.
EFFECT_SECONDS = 15
#: The tracks and what the player may take to index and play them.
MUSIC_DIRECTORY = "/sdcard/Music"
INDEX_SECONDS = 120
PLAY_SECONDS = 45
UI_DUMP = "/data/local/tmp/media-bridge-ui.xml"
BOUNDS = re.compile(r"\[(\d+),(\d+)\]\[(\d+),(\d+)\]")
#: Labels a music app's screens commonly carry on the way to a list of tracks, in the order tried.
NAVIGATION = (
    "Library",
    "Tracks",
    "Songs",
    "Audio",
    "Local",
    "Albums",
    "Probe Album",
    "Artists",
    "Probe Artist",
)
CRAWL_STEPS = 16
#: The tracks last 60 s; a player's estimate of an untagged constant-rate file is within this of it.
DURATION_SLACK_MS = 15000
SEEK_TARGET_MS = 30000
COMMAND_GAP_SECONDS = 0.2
#: Between two commands to a player: the tool carries out 8 a second, and a player's answers come at most 4 a second.
COMMAND_SPACING_SECONDS = 0.3
BURST = 40
SETTLE_SECONDS = 60
SETTLE_QUIET_SECONDS = 6
QUIET_SECONDS = 12

#: Commands that the runner itself uses while the tool runs; a denial of theirs is not the tool's.
RUNNER_COMMANDS = {
    "dumpsys",
    "cmd",
    "logcat",
    "getprop",
    "ls",
    "cat",
    "ps",
    "sh",
    "toybox",
    "id",
    "date",
    "content",
    "settings",
    "pm",
    "am",
    "rm",
    "wm",
}
DENIAL = re.compile(r"avc:\s+denied")
SHELL_DOMAIN = re.compile(r"scontext=u:r:shell:")
COMMAND_NAME = re.compile(r'comm="([^"]*)"')


class Row(NamedTuple):
    status: int
    out: str
    err: str


# ---- A running tool.


class Event(NamedTuple):
    at: float
    frame: object


class Tool:
    """`kernarium_media serve 1` on the adb connection: its two streams read by threads, its stdout cut into frames and
    every frame judged as it arrives. Not thread safe: one test step drives it."""

    def __init__(self, command: list[str]) -> None:
        self.process = subprocess.Popen(
            command,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            bufsize=0,
        )
        self.chunks: queue.Queue = queue.Queue()
        self.error = bytearray()
        self.splitter = wire.Splitter()
        self.judge = wire.StreamJudge()
        self.events: list[Event] = []
        self.cursor = 0
        self.eof = False
        self.current: wire.Now | None = None
        self.threads = [
            threading.Thread(target=self.pump_out, daemon=True),
            threading.Thread(target=self.pump_err, daemon=True),
        ]
        for thread in self.threads:
            thread.start()

    def pump_out(self) -> None:
        descriptor = self.process.stdout.fileno()
        while True:
            try:
                data = os.read(descriptor, 65536)
            except OSError:
                data = b""
            self.chunks.put((time.monotonic(), data))
            if not data:
                return

    def pump_err(self) -> None:
        descriptor = self.process.stderr.fileno()
        while True:
            try:
                data = os.read(descriptor, 4096)
            except OSError:
                return
            if not data:
                return
            self.error += data

    def read_chunk(self, timeout: float) -> bool:
        """Takes the next chunk of the stream, if one arrives within `timeout`; False on a timeout or at the end."""
        if self.eof:
            return False
        try:
            at, data = self.chunks.get(timeout=max(timeout, 0.0))
        except queue.Empty:
            return False
        if not data:
            self.eof = True
            if self.splitter.pending:
                raise Failure(
                    f"the stream ended inside a frame ({self.splitter.pending} byte(s) of it)"
                )
            return False
        try:
            for kind, payload in self.splitter.feed(data):
                value = wire.decode(kind, payload)
                self.judge.accept(at, value)
                self.events.append(Event(at, value))
                if isinstance(value, wire.Now):
                    self.current = value
        except wire.FrameError as problem:
            raise Failure(f"the tool wrote a frame that breaks the protocol: {problem}") from None
        return True

    def mark(self) -> int:
        return len(self.events)

    def wait_for(
        self,
        predicate: Callable[[object], bool],
        seconds: float,
        what: str,
        since: int | None = None,
    ) -> Event:
        """The first frame at or after `since` (default: the ones not yet seen) for which `predicate` holds."""
        index = self.cursor if since is None else since
        deadline = time.monotonic() + seconds
        while True:
            while index < len(self.events):
                event = self.events[index]
                index += 1
                if predicate(event.frame):
                    self.cursor = max(self.cursor, index)
                    return event
            self.cursor = max(self.cursor, index)
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not self.read_chunk(remaining):
                if self.eof:
                    raise Failure(f"the stream ended before {what}: {self.describe()}")
                if time.monotonic() >= deadline:
                    raise Failure(f"no {what} within {seconds:g} s: {self.describe()}")

    def has_frame(self, seconds: float) -> bool:
        deadline = time.monotonic() + seconds
        while self.cursor >= len(self.events):
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not self.read_chunk(remaining):
                return self.cursor < len(self.events)
        return True

    def expect_quiet(self, seconds: float, what: str) -> None:
        """No frame arrives for `seconds`."""
        if self.has_frame(seconds):
            event = self.events[self.cursor]
            raise Failure(f"{what}: the tool wrote {event.frame!r}")

    def send(self, data: bytes) -> bool:
        try:
            self.process.stdin.write(data)
            self.process.stdin.flush()
            return True
        except (BrokenPipeError, OSError):
            return False

    def close_input(self) -> None:
        try:
            self.process.stdin.close()
        except OSError:
            pass

    def wait_exit(self, seconds: float) -> int | None:
        """The tool's exit status once it has ended and its output is read to the end, or None after `seconds`."""
        try:
            status = self.process.wait(timeout=seconds)
        except subprocess.TimeoutExpired:
            return None
        deadline = time.monotonic() + 10
        while not self.eof and time.monotonic() < deadline:
            self.read_chunk(deadline - time.monotonic())
        for thread in self.threads:
            thread.join(timeout=5)
        return status

    def stderr_text(self) -> str:
        return bytes(self.error).decode("utf-8", "replace")

    def describe(self) -> str:
        frames = ", ".join(type(event.frame).__name__ for event in self.events[-6:]) or "no frame"
        return f"{len(self.events)} frame(s), the last of them {frames}; standard error {self.stderr_text()[-200:]!r}"

    def finish(self) -> None:
        """Ends the stream the way a host does, requires status 0, no output on standard error, and the rates."""
        self.close_input()
        status = self.wait_exit(EXIT_SECONDS)
        if status is None:
            raise Failure("the tool did not end when the host's side of the stream closed")
        if status != 0 or self.stderr_text().strip():
            raise Failure(
                f"the tool ended with status {status} and standard error {self.stderr_text().strip()!r}"
            )
        try:
            self.judge.check_rates()
        except wire.FrameError as problem:
            raise Failure(f"the stream's rates: {problem}") from None

    def stop(self) -> None:
        """Whatever happened: the adb client of this tool ends (the exact process this runner started)."""
        self.close_input()
        if self.process.poll() is None:
            self.process.kill()
        try:
            self.process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            pass
        for stream in (self.process.stdout, self.process.stderr):
            try:
                stream.close()
            except OSError:
                pass


# ---- The guest.


class Serial:
    """A running guest named by its adb serial."""

    def __init__(self, adb: str, serial: str) -> None:
        self.adb, self.serial = adb, serial

    def adb_run(self, *arguments: str, timeout: float = 30) -> subprocess.CompletedProcess:
        return subprocess.run(
            [self.adb, "-s", self.serial, *arguments],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=timeout,
            check=False,
        )

    def run(self, command: str, timeout: float = 60) -> Row:
        result = self.adb_run("shell", command, timeout=timeout)
        return Row(result.returncode, result.stdout, result.stderr)

    def shell(self, command: str, timeout: float = 60) -> str:
        result = self.run(command, timeout)
        if result.status != 0:
            raise Failure(
                f"'{command}' exited {result.status}: {(result.out + result.err).strip()[-500:]}"
            )
        return result.out

    def open_tool(self, arguments: str = "serve 1") -> Tool:
        """The tool as Andarium starts it: a command of the shell, no terminal, both streams raw."""
        return Tool([self.adb, "-s", self.serial, "shell", "-T", f"{COMMAND} {arguments}"])


# ---- The image and the command line.


def check_image(guest) -> str:
    listing = guest.shell(f"ls -lZ {WRAPPER_PATH} {JAR_PATH}")
    if WRAPPER_PATH not in listing or JAR_PATH not in listing:
        raise Failure(f"the image lacks the tool: {listing.strip()[-300:]}")
    wrapper_line = next(line for line in listing.splitlines() if WRAPPER_PATH in line)
    if not wrapper_line.startswith("-rwxr-xr-x"):
        raise Failure(f"the wrapper is not an executable of mode 755: {wrapper_line.strip()}")
    resolved = guest.shell(f"command -v {COMMAND}").strip()
    if resolved != WRAPPER_PATH:
        raise Failure(f"{COMMAND} resolves to {resolved!r}, not {WRAPPER_PATH}")
    value = guest.shell(f"getprop {PROPERTY}").strip()
    if value != "1":
        raise Failure(f"{PROPERTY} is {value!r}, not 1")
    context = guest.shell("id -Z").strip()
    if not context.startswith(SHELL_CONTEXT):
        raise Failure(f"adb shell runs in {context!r}, not {SHELL_CONTEXT}")
    return f"{resolved}; {PROPERTY}=1; adb shell is {context}"


#: arguments -> expected status. The ones before `serve 2` never reach the platform.
USAGE_CASES = (
    ("", EXIT_USAGE),
    ("serve", EXIT_USAGE),
    ("serve 0", EXIT_USAGE),
    ("serve 10", EXIT_USAGE),
    ("serve x", EXIT_USAGE),
    ("serve 1 1", EXIT_USAGE),
    ("list", EXIT_USAGE),
    ("--help", EXIT_USAGE),
    ("serve 2", EXIT_REFUSED),
    ("serve 9", EXIT_REFUSED),
)


def check_usage(guest) -> str:
    for arguments, expected in USAGE_CASES:
        result = guest.run(f"{COMMAND} {arguments}", timeout=60)
        if result.status != expected:
            raise Failure(
                f"'{COMMAND} {arguments}' exits {result.status}, expected {expected}: {result.err.strip()[-200:]}"
            )
        if result.out:
            raise Failure(
                f"'{COMMAND} {arguments}' writes {len(result.out)} byte(s) on standard output"
            )
        if len(result.err.strip().splitlines()) != 1:
            raise Failure(
                f"'{COMMAND} {arguments}' writes {result.err.strip()!r} on standard error, not one line"
            )
    return f"{len(USAGE_CASES)} command lines answered with their status and one line"


# ---- A stream.


def media_packages(guest) -> list[str]:
    """The packages that own a media session now, from `cmd media_session list-sessions`."""
    return re.findall(r"package=([A-Za-z0-9_.]+)", guest.shell("cmd media_session list-sessions"))


def open_stream(guest) -> tuple[Tool, wire.Hello]:
    """Starts the tool and reads its HELLO; the caller ends the tool."""
    tool = guest.open_tool()
    try:
        event = tool.wait_for(lambda frame: True, START_SECONDS, "HELLO")
        return tool, event.frame
    except BaseException:
        tool.stop()
        raise


def first_absent(guest) -> tuple[Tool, wire.Hello]:
    """A stream with no session: HELLO, then the NOW that says so."""
    tool, hello = open_stream(guest)
    try:
        event = tool.wait_for(
            lambda frame: isinstance(frame, wire.Now), FRAME_SECONDS, "the first NOW"
        )
        if event.frame != wire.Now(0, False):
            raise Failure(f"the first NOW is {event.frame!r}, not serial 0 and no session")
        return tool, hello
    except BaseException:
        tool.stop()
        raise


def tool_processes(guest) -> list[str]:
    """The processes of the tool in the guest (the class that the wrapper starts)."""
    result = guest.run("ps -A -o PID,ARGS")
    return [line.strip() for line in result.out.splitlines() if "com.kernarium.media.Main" in line]


def no_leftover(guest) -> None:
    deadline = time.monotonic() + 15
    while True:
        left = tool_processes(guest)
        if not left:
            return
        if time.monotonic() >= deadline:
            raise Failure(f"a process of the tool is left after its stream ended: {left}")
        time.sleep(1)


def tool_memory(rollup: str, regions: str) -> tuple[dict[str, int], int | None]:
    """What `smaps_rollup` says the process costs (Rss, Pss and Private_Dirty, in kB), and the size in MiB of the address
    space that the runtime reserved for the Java heap, from the header lines of `smaps` that name its region space; None
    when there is none."""
    costs = {
        name: int(value)
        for name, value in re.findall(r"^(Rss|Pss|Private_Dirty):\s+(\d+) kB", rollup, re.MULTILINE)
    }
    reserved = 0
    for start, end in re.findall(
        r"^([0-9a-f]+)-([0-9a-f]+) .*dalvik-main space", regions, re.MULTILINE
    ):
        reserved += int(end, 16) - int(start, 16)
    return costs, (reserved >> 20) or None


def heap_cap_mib(wrapper: str) -> int | None:
    """The Java heap cap (-Xmx) that a wrapper script passes to the runtime, in MiB; None when it passes none."""
    found = re.search(r"\s-Xmx(\d+)([kKmMgG]?)\b", wrapper)
    if found is None:
        return None
    size, unit = int(found.group(1)), found.group(2).lower()
    return max(1, size >> 10) if unit == "k" else size << 10 if unit == "g" else size


def judge_tool_memory(
    costs: dict[str, int], reserved: int | None, growth: int | None, cap: int | None
) -> tuple[str, str]:
    """The row for the tool's idle process: its cost for the record; and, when the wrapper claims a heap cap, FAIL unless the
    ceiling that the runtime really gives the tool (the Java heap it reserved, or the platform's growth limit when that is
    lower) is no higher. The runtime appends its own heap options after the ones that a wrapper passes, so a flag in the
    wrapper holds only if this says so. An idle process that costs far more than a start measured fails too."""
    names = (("Rss", "Rss"), ("Pss", "Pss"), ("Private_Dirty", "private dirty"))
    text = ", ".join(f"{costs.get(name, '?')} kB {label}" for name, label in names)
    ceiling = min([size for size in (reserved, growth) if size is not None], default=None)
    heap = (
        f"the Java heap reserves {reserved if reserved is not None else '?'} MiB under a platform growth limit of "
        f"{growth if growth is not None else '?'} MiB"
    )
    if "Private_Dirty" not in costs:
        return "NOTE", f"{text}; the process could not be measured"
    if cap is not None:
        if ceiling is None:
            return (
                "FAIL",
                f"{text}; the wrapper caps the Java heap at {cap} MiB and no heap region was found to hold it to",
            )
        if ceiling > cap:
            return (
                "FAIL",
                f"{text}; {heap}, above the wrapper's cap of {cap} MiB: the flag is not in force",
            )
    if costs["Private_Dirty"] > IDLE_PRIVATE_DIRTY_KB:
        return (
            "FAIL",
            f"{text}; an idle tool costs more than {IDLE_PRIVATE_DIRTY_KB >> 10} MiB of private dirty memory",
        )
    if cap is not None:
        return "PASS", f"{text}; {heap}, under the wrapper's cap of {cap} MiB"
    return "PASS", f"{text}; {heap}; the wrapper sets no cap of its own"


def check_tool_memory(guest, report: "Report") -> None:
    """The tool's process while it idles: its cost, and the ceiling of its Java heap against the cap that its wrapper claims, if
    it claims one (see judge_tool_memory)."""
    tool, _ = first_absent(guest)
    try:
        time.sleep(MEMORY_SETTLE_SECONDS)
        found = tool_processes(guest)
        if not found:
            report.add("the tool's memory", "NOTE", "no process of the tool was found to measure")
        else:
            pid = found[0].split()[0]
            rollup = guest.run(f"cat /proc/{pid}/smaps_rollup").out
            regions = guest.run(
                f"grep -E '^[0-9a-f]+-[0-9a-f]+ .*dalvik-main space' /proc/{pid}/smaps"
            ).out
            costs, reserved = tool_memory(rollup, regions)
            limit = re.fullmatch(
                r"(\d+)m", guest.run("getprop dalvik.vm.heapgrowthlimit").out.strip()
            )
            status, detail = judge_tool_memory(
                costs,
                reserved,
                int(limit.group(1)) if limit else None,
                heap_cap_mib(guest.run(f"cat {WRAPPER_PATH}").out),
            )
            report.add("the tool's memory", status, detail)
        tool.finish()
    finally:
        tool.stop()
    no_leftover(guest)


def check_idle_stream(guest) -> str:
    present = media_packages(guest)
    if present:
        raise Failure(f"a media session exists before the test starts: {present}")
    tool, hello = first_absent(guest)
    try:
        if hello != wire.Hello(wire.VERSION, wire.MAX_ARTWORK_SIDE, 0):
            raise Failure(f"HELLO is {hello!r}")
        tool.expect_quiet(IDLE_SECONDS, "nothing changes")
        tool.finish()
    finally:
        tool.stop()
    no_leftover(guest)
    return f"HELLO {hello.version}/{hello.side}/{hello.flags}, NOW 0 without a session, quiet {IDLE_SECONDS} s, status 0"


def refusal_vectors(golden: dict[str, tuple[str, bytes]]) -> dict[str, bytes]:
    return {name: data for name, (_, data) in golden.items() if name.startswith("refuse-tool-")}


def refuses(guest, name: str, data: bytes) -> str:
    tool, _ = first_absent(guest)
    try:
        sent_at = time.monotonic()
        tool.send(data)
        status = tool.wait_exit(3)
        if status is None and "truncated" in name:
            tool.close_input()  # a frame that is cut short is known only when the stream ends
        if status is None:
            status = tool.wait_exit(EXIT_SECONDS)
        if status is None:
            raise Failure(f"{name}: the tool did not end")
        if status != EXIT_REFUSED:
            raise Failure(f"{name}: the tool ended with status {status}, not {EXIT_REFUSED}")
        lines = tool.stderr_text().strip().splitlines()
        if len(lines) != 1:
            raise Failure(f"{name}: standard error is {tool.stderr_text()!r}, not one line")
        late = [event.frame for event in tool.events if event.at > sent_at]
        if late:
            raise Failure(f"{name}: the tool wrote {late!r} after the bytes it refused")
        return lines[0]
    finally:
        tool.stop()


def check_hostile_host(guest, golden: dict[str, tuple[str, bytes]]) -> str:
    vectors = refusal_vectors(golden)
    if not vectors:
        raise Failure("the golden file has no refuse-tool vector")
    for name, data in vectors.items():
        refuses(guest, name, data)
    no_leftover(guest)
    return f"{len(vectors)} refusals: status 2, one line on standard error, nothing written after"


def check_skips_and_splits(guest, golden: dict[str, tuple[str, bytes]]) -> str:
    tool, _ = first_absent(guest)
    try:
        notes = []
        for number, name in enumerate(
            sorted(name for name in golden if name.startswith("skip-")), start=1
        ):
            ident = 700 + number
            tool.send(golden[name][1] + wire.command(ident, wire.OP_PLAY, 0, NOBODY))
            result = result_of(tool, ident)
            if result.status != wire.STATUS_NO_SESSION:
                raise Failure(f"{name}: the command after it is answered {result.status}")
            notes.append(name)
            time.sleep(COMMAND_GAP_SECONDS)
        request = wire.command(790, wire.OP_PAUSE, 0, NOBODY)
        tool.send(request[:5])
        time.sleep(0.5)
        tool.send(request[5:11])
        time.sleep(0.5)
        tool.send(request[11:])
        result = result_of(tool, 790)
        if result.status != wire.STATUS_NO_SESSION:
            raise Failure(f"a command in three writes is answered {result.status}")
        tool.finish()
        return f"skipped {', '.join(notes)}; a command in three writes was answered"
    finally:
        tool.stop()


def result_of(tool: Tool, ident: int, seconds: float = RESULT_SECONDS) -> wire.Result:
    event = tool.wait_for(
        lambda frame: isinstance(frame, wire.Result) and frame.id == ident,
        seconds,
        f"the RESULT of command {ident}",
    )
    return event.frame


#: (operation, argument, package) -> the status with no session.
def no_session_cases() -> list[tuple[str, int, int, str, int]]:
    cases = [
        (f"op {op}", op, 0, NOBODY, wire.STATUS_NO_SESSION)
        for op in range(wire.OP_PLAY, wire.OP_STOP + 1)
    ]
    cases += [
        ("seek to 5 s", wire.OP_SEEK, 5000, NOBODY, wire.STATUS_NO_SESSION),
        ("seek to -1", wire.OP_SEEK, -1, NOBODY, wire.STATUS_FAILED),
        ("seek past 10^12", wire.OP_SEEK, wire.MAX_MS + 1, NOBODY, wire.STATUS_FAILED),
        ("op 0", 0, 0, NOBODY, wire.STATUS_NOT_SUPPORTED),
        ("op 10", 10, 0, NOBODY, wire.STATUS_NOT_SUPPORTED),
        ("op 200", 200, 0, NOBODY, wire.STATUS_NOT_SUPPORTED),
        ("a name that is no package", wire.OP_PLAY, 0, "not-a-package", wire.STATUS_NO_SESSION),
        ("an empty name", wire.OP_PLAY, 0, "", wire.STATUS_NO_SESSION),
    ]
    return cases


def check_commands_without_session(guest) -> str:
    tool, _ = first_absent(guest)
    try:
        for number, (name, op, argument, package, expected) in enumerate(
            no_session_cases(), start=1
        ):
            tool.send(wire.command(number, op, argument, package))
            answer = result_of(tool, number)
            if answer.status != expected:
                raise Failure(f"{name}: answered {answer.status}, expected {expected}")
            time.sleep(COMMAND_GAP_SECONDS)
        # A burst: one write of BURST commands.
        base = 1000
        mark = tool.mark()
        tool.send(
            b"".join(
                wire.command(base + number, wire.OP_PLAY, 0, NOBODY) for number in range(BURST)
            )
        )
        answers = []
        for number in range(BURST):
            event = tool.wait_for(
                lambda frame, wanted=base + number: (
                    isinstance(frame, wire.Result) and frame.id == wanted
                ),
                RESULT_SECONDS * 3,
                f"the RESULT of burst command {number}",
                since=mark,
            )
            answers.append(event)
        statuses = [event.frame.status for event in answers]
        if any(status not in (wire.STATUS_NO_SESSION, wire.STATUS_FAILED) for status in statuses):
            raise Failure(f"the burst is answered with {sorted(set(statuses))}")
        span = answers[-1].at - answers[0].at
        carried = statuses.count(wire.STATUS_NO_SESSION)
        if statuses.count(wire.STATUS_FAILED) == 0 or carried > wire.COMMANDS_PER_SECOND * (
            int(span) + 2
        ):
            raise Failure(
                f"{carried} of {BURST} commands were carried out in {span:.1f} s: the rate is not kept"
            )
        time.sleep(1.5)
        tool.send(wire.command(2000, wire.OP_PLAY, 0, NOBODY))
        if result_of(tool, 2000).status != wire.STATUS_NO_SESSION:
            raise Failure("the tool does not answer a command after the burst has passed")
        tool.finish()
        return f"{len(no_session_cases())} answers as the contract says; burst of {BURST}: {carried} carried out in {span:.1f} s"
    finally:
        tool.stop()


# ---- Denials.


def denial_lines(guest) -> list[str]:
    log = guest.shell("logcat -d -b all -v threadtime", timeout=180)
    return [line for line in log.splitlines() if DENIAL.search(line)]


def judge_denials(lines: list[str]) -> tuple[list[str], list[str]]:
    """The new denials split into those that can be the tool's (the shell domain, a command the runner does not run) and
    the rest."""
    blocking, other = [], []
    for line in lines:
        if not SHELL_DOMAIN.search(line):
            other.append(line)
            continue
        name = COMMAND_NAME.search(line)
        if "kernarium" in line or name is None or name.group(1) not in RUNNER_COMMANDS:
            blocking.append(line)
        else:
            other.append(line)
    return blocking, other


def check_denials(guest, before: list[str]) -> str:
    known = set(before)
    new = [line for line in denial_lines(guest) if line not in known]
    blocking, other = judge_denials(new)
    if blocking:
        raise Failure("the shell domain was denied while the tool ran:\n" + "\n".join(blocking[:5]))
    return f"no new denial of the shell domain from the tool ({len(other)} other)"


# ---- A player.


class UiNode(NamedTuple):
    text: str
    description: str
    resource_id: str
    clickable: bool
    bounds: tuple[int, int, int, int]

    @property
    def center(self) -> tuple[int, int]:
        return (self.bounds[0] + self.bounds[2]) // 2, (self.bounds[1] + self.bounds[3]) // 2


def parse_ui(text: str) -> list[UiNode]:
    try:
        root = ElementTree.fromstring(text)
    except ElementTree.ParseError:
        return []
    nodes = []
    for node in root.iter("node"):
        match = BOUNDS.fullmatch(node.get("bounds", ""))
        if match:
            nodes.append(
                UiNode(
                    node.get("text", ""),
                    node.get("content-desc", ""),
                    node.get("resource-id", ""),
                    node.get("clickable") == "true",
                    tuple(int(group) for group in match.groups()),
                )
            )
    return nodes


def ui_nodes(guest) -> list[UiNode]:
    guest.adb_run("shell", f"uiautomator dump {UI_DUMP}", timeout=60)
    dump = guest.adb_run("shell", f"cat {UI_DUMP}", timeout=30)
    return parse_ui(dump.stdout) if dump.returncode == 0 else []


def labelled(nodes: list[UiNode], label: str) -> UiNode | None:
    """The node that carries `label` as its text (or its description), on screen."""
    for node in nodes:
        if (
            label in (node.text, node.description)
            and node.bounds[2] > node.bounds[0]
            and node.bounds[3] > node.bounds[1]
        ):
            return node
    return None


def visible_labels(nodes: list[UiNode]) -> str:
    return ", ".join(
        sorted({label for node in nodes for label in (node.text, node.description) if label})[:30]
    )


def push_tones(guest, directory: pathlib.Path) -> list[tones.Tone]:
    guest.shell(f"mkdir -p {MUSIC_DIRECTORY}")
    for tone in tones.TONES:
        local = directory / tone.file_name
        local.write_bytes(tones.mp3(tone))
        result = guest.adb_run(
            "push", str(local), f"{MUSIC_DIRECTORY}/{tone.file_name}", timeout=180
        )
        if result.returncode != 0:
            raise Failure(
                f"pushing {tone.file_name}: {(result.stdout + result.stderr).strip()[-300:]}"
            )
    return list(tones.TONES)


def index_tones(guest) -> str:
    """Has the media store index the files, and waits until every title is listed."""
    guest.run(
        "content call --uri content://media/ --method scan_volume --arg external_primary",
        timeout=120,
    )
    deadline = time.monotonic() + INDEX_SECONDS
    while True:
        listing = guest.run(
            "content query --uri content://media/external/audio/media --projection title",
            timeout=60,
        ).out
        missing = [tone.title for tone in tones.TONES if f"title={tone.title}" not in listing]
        if not missing:
            return f"{len(tones.TONES)} tracks indexed"
        if time.monotonic() >= deadline:
            raise Failure(f"the media store does not list {missing} after {INDEX_SECONDS} s")
        time.sleep(3)


def launch(guest, package: str) -> None:
    guest.run(f"pm grant {package} android.permission.READ_MEDIA_AUDIO")
    guest.run(f"pm grant {package} android.permission.POST_NOTIFICATIONS")
    guest.run(f"am force-stop {package}")
    started = guest.run(
        f"am start -W -a android.intent.action.MAIN -c android.intent.category.LAUNCHER -p {package}"
    )
    if started.status != 0 or "Error" in started.out + started.err:
        started = guest.run(f"monkey -p {package} -c android.intent.category.LAUNCHER 1")
        if started.status != 0:
            raise Failure(f"{package} does not start: {(started.out + started.err).strip()[-300:]}")


def start_playback(guest, package: str, tone: tones.Tone) -> str:
    """Opens the player and taps the track, by what is on screen: a bounded search through the navigation labels a music app
    commonly has. Ends when the platform shows a session of the package that plays: a player has a session, idle, from the
    moment it starts."""
    launch(guest, package)
    tried: set[str] = set()
    nodes: list[UiNode] = []
    for step in range(CRAWL_STEPS):
        time.sleep(3)
        if is_playing(guest, package):
            return f"{package} plays after {step} step(s)"
        nodes = ui_nodes(guest)
        track = labelled(nodes, tone.title)
        if track is not None and tone.title not in tried:
            tried.add(tone.title)
            guest.shell(f"input tap {track.center[0]} {track.center[1]}")
            deadline = time.monotonic() + PLAY_SECONDS
            while time.monotonic() < deadline:
                if is_playing(guest, package):
                    return f"{package} plays {tone.title!r} after {step + 1} step(s)"
                time.sleep(2)
            continue
        label = next(
            (
                label
                for label in NAVIGATION
                if label not in tried and labelled(nodes, label) is not None
            ),
            None,
        )
        if label is not None:
            tried.add(label)
            node = labelled(nodes, label)
            guest.shell(f"input tap {node.center[0]} {node.center[1]}")
            continue
        if nodes:
            width = max(node.bounds[2] for node in nodes)
            height = max(node.bounds[3] for node in nodes)
            guest.shell(
                f"input swipe {width // 2} {height * 3 // 4} {width // 2} {height // 4} 300"
            )
    raise Failure(
        f"no way to play {tone.title!r} in {package} was found; the screen shows: {visible_labels(nodes)}"
    )


def is_playing(guest, package: str) -> bool:
    """Whether the platform lists a session of `package` and a session plays."""
    return package in media_packages(guest) and wire.STATE_PLAYING in dump_states(guest)


def dump_states(guest) -> list[int]:
    """The playback states that `dumpsys media_session` shows (PlaybackState {state=PLAYING(3), ...})."""
    dump = guest.shell("dumpsys media_session", timeout=60)
    return [
        int(code) for code in re.findall(r"state=PlaybackState \{state=(?:[A-Z_]+\()?(\d+)", dump)
    ]


def judge_player_now(now: wire.Now, tone: tones.Tone, package: str) -> list[str]:
    """What is wrong with the NOW of a playing local track of `tone`, as a list of what differs."""
    problems = []
    expected = (
        ("package", package),
        ("state", wire.STATE_PLAYING),
        ("speed", 1.0),
        ("usage", 1),
        ("content", 2),
        ("playback_type", 1),
        ("title", tone.title),
        ("artist", tone.artist),
        ("album", tone.album),
    )
    for field, wanted in expected:
        if not now.present or getattr(now, field) != wanted:
            problems.append(f"{field} is {getattr(now, field, None)!r}, expected {wanted!r}")
    if now.present:
        length = tones.audio_seconds(tones.mp3(tone)) * 1000
        if not abs(now.duration - length) <= DURATION_SLACK_MS:
            problems.append(f"duration is {now.duration}, near {length:.0f} expected")
        if not 0 <= now.position <= max(now.duration, 0):
            problems.append(f"position {now.position} is outside the track")
        if not now.actions & (wire.ACTION_PAUSE | wire.ACTION_PLAY_PAUSE):
            problems.append(f"the actions {now.actions:#x} do not offer pause")
    return problems


def required_actions(op: int, state: int) -> int:
    """The actions of which one lets the tool carry out `op` (the contract's list; a toggle is a play or a pause)."""
    if op == wire.OP_TOGGLE:
        op = wire.OP_PAUSE if state == wire.STATE_PLAYING else wire.OP_PLAY
    return {
        wire.OP_PLAY: wire.ACTION_PLAY | wire.ACTION_PLAY_PAUSE,
        wire.OP_PAUSE: wire.ACTION_PAUSE | wire.ACTION_PLAY_PAUSE,
        wire.OP_NEXT: wire.ACTION_SKIP_TO_NEXT,
        wire.OP_PREVIOUS: wire.ACTION_SKIP_TO_PREVIOUS,
        wire.OP_SEEK: wire.ACTION_SEEK_TO,
        wire.OP_SKIP_FORWARD: wire.ACTION_FAST_FORWARD,
        wire.OP_SKIP_BACKWARD: wire.ACTION_REWIND,
        wire.OP_STOP: wire.ACTION_STOP,
    }[op]


def expected_status(op: int, now: wire.Now) -> int:
    return (
        wire.STATUS_SENT
        if now.actions & required_actions(op, now.state)
        else wire.STATUS_NOT_SUPPORTED
    )


class Player:
    """The steps against a playing session, in the order that keeps its state meaningful."""

    def __init__(self, guest, package: str, tone: tones.Tone, report: Report) -> None:
        self.guest, self.package, self.tone, self.report = guest, package, tone, report
        self.tool: Tool | None = None
        self.ident = 0
        self.last_command = 0.0
        self.stop_mark = 0

    def command(self, op: int, argument: int = 0, package: str | None = None) -> wire.Result:
        pause = self.last_command + COMMAND_SPACING_SECONDS - time.monotonic()
        if pause > 0:
            time.sleep(pause)
        self.last_command = time.monotonic()
        self.ident += 1
        self.tool.send(
            wire.command(self.ident, op, argument, self.package if package is None else package)
        )
        return result_of(self.tool, self.ident)

    def wait_now(
        self,
        predicate: Callable[[wire.Now], bool],
        what: str,
        since: int | None = None,
        seconds: float = EFFECT_SECONDS,
    ) -> wire.Now:
        return self.tool.wait_for(
            lambda frame: isinstance(frame, wire.Now) and predicate(frame),
            seconds,
            what,
            since=since,
        ).frame

    def first_now(self) -> str:
        self.tool, hello = open_stream(self.guest)
        try:
            now = self.wait_now(
                lambda now: now.present and now.state == wire.STATE_PLAYING,
                "a NOW of a playing session",
                since=0,
                seconds=PLAY_SECONDS,
            )
        except Failure as failure:
            raise Failure(
                f"{failure}; the platform's own dump shows the states {self.guest_state()} and the sessions "
                f"{media_packages(self.guest)}; the stream's last NOW is {self.tool.current}"
            ) from failure
        problems = judge_player_now(now, self.tone, self.package)
        if problems:
            raise Failure("the NOW of the playing session differs: " + "; ".join(problems))
        if self.guest_state() != [wire.STATE_PLAYING]:
            raise Failure(
                f"the platform's own dump shows {self.guest_state()}, not one playing session"
            )
        self.now = now
        return (
            f"{now.package} {now.title!r} by {now.artist!r}, state {now.state}, position {now.position}, duration "
            f"{now.duration}, actions {now.actions:#x}, picture {now.artwork}"
        )

    def guest_state(self) -> list[int]:
        return dump_states(self.guest)

    def settle(self) -> str:
        """A player publishes a track in pieces (its picture loads after its text): the stream settles when six seconds
        pass with no frame, which it must do within SETTLE_SECONDS of the first NOW."""
        deadline = time.monotonic() + SETTLE_SECONDS
        frames = 0
        while self.tool.has_frame(SETTLE_QUIET_SECONDS):
            self.tool.cursor = len(self.tool.events)
            frames += 1
            if time.monotonic() >= deadline:
                raise Failure(
                    f"the stream does not settle: {frames} more frame(s) in {SETTLE_SECONDS} s while the "
                    "playback goes on"
                )
        return f"{frames} more frame(s), then {SETTLE_QUIET_SECONDS} quiet seconds"

    def picture(self) -> str:
        pictures = [
            event.frame for event in self.tool.events if isinstance(event.frame, wire.Picture)
        ]
        if not self.tool.current.artwork and not pictures:
            self.report.add(
                "the session's picture",
                "NOTE",
                "the session carries no picture (the player's own icon is what a host shows)",
            )
            return "no picture"
        picture = pictures[-1]
        wanted = self.tone.color
        pixels = [picture.rgba[index : index + 4] for index in range(0, len(picture.rgba), 4)]
        mean = tuple(sum(pixel[channel] for pixel in pixels) // len(pixels) for channel in range(4))
        near = (
            all(abs(mean[channel] - wanted[channel]) <= 16 for channel in range(3))
            and mean[3] >= 240
        )
        self.report.add(
            "the session's picture",
            "PASS" if near else "NOTE",
            f"{picture.width}x{picture.height}, mean {mean} against the tag's {wanted}",
        )
        return f"{picture.width}x{picture.height}"

    def quiet(self) -> str:
        self.tool.expect_quiet(QUIET_SECONDS, "the playback goes on and nothing changes")
        return f"no frame in {QUIET_SECONDS} s of playback"

    def pause_play_toggle(self) -> str:
        notes = []
        for op, name, state in (
            (wire.OP_PAUSE, "pause", wire.STATE_PAUSED),
            (wire.OP_PLAY, "play", wire.STATE_PLAYING),
            (wire.OP_TOGGLE, "toggle", wire.STATE_PAUSED),
            (wire.OP_TOGGLE, "toggle", wire.STATE_PLAYING),
        ):
            before = self.tool.current
            mark = self.tool.mark()
            result = self.command(op)
            if result.status != wire.STATUS_SENT:
                raise Failure(f"{name}: answered {result.status}, expected sent ({before})")
            now = self.wait_now(
                lambda now, state=state: now.present and now.state == state,
                f"state {state} after {name}",
                since=mark,
            )
            if self.guest_state() != [state]:
                raise Failure(
                    f"{name}: the platform's dump shows {self.guest_state()}, not {state}"
                )
            if state == wire.STATE_PAUSED and now.speed != 0.0:
                raise Failure(f"{name}: speed {now.speed} while paused")
            notes.append(f"{name} -> {state}")
        return ", ".join(notes)

    def seek(self) -> str:
        mark = self.tool.mark()
        result = self.command(wire.OP_SEEK, SEEK_TARGET_MS)
        wanted = expected_status(wire.OP_SEEK, self.tool.current)
        if result.status != wanted:
            raise Failure(f"seek: answered {result.status}, expected {wanted}")
        if result.status != wire.STATUS_SENT:
            return "the player offers no seek, and the tool said so"
        now = self.wait_now(
            lambda now: (
                now.present and SEEK_TARGET_MS - 1500 <= now.position <= SEEK_TARGET_MS + 20000
            ),
            f"a position near {SEEK_TARGET_MS}",
            since=mark,
        )
        for argument in (-1, wire.MAX_MS + 1):
            if self.command(wire.OP_SEEK, argument).status != wire.STATUS_FAILED:
                raise Failure(f"seek to {argument} is not refused as failed")
        return f"position {now.position} after the seek to {SEEK_TARGET_MS}"

    def skip(self) -> str:
        notes = []
        for op, name in (
            (wire.OP_NEXT, "next"),
            (wire.OP_PREVIOUS, "previous"),
            (wire.OP_SKIP_FORWARD, "skip forward"),
            (wire.OP_SKIP_BACKWARD, "skip backward"),
        ):
            mark = self.tool.mark()
            wanted = expected_status(op, self.tool.current)
            result = self.command(op)
            if result.status != wanted:
                raise Failure(
                    f"{name}: answered {result.status}, expected {wanted} for the actions "
                    f"{self.tool.current.actions:#x}"
                )
            if result.status != wire.STATUS_SENT:
                notes.append(f"{name}: not offered")
                continue
            # The tool writes a NOW only for a change: the one that follows the command is the player's answer.
            try:
                now = self.wait_now(lambda now: True, f"a NOW after {name}", since=mark, seconds=25)
                notes.append(f"{name}: {now.title!r} at {now.position}, state {now.state}")
            except Failure:
                self.report.add(
                    f"{name} changes what the session shows",
                    "NOTE",
                    "the command was sent and the NOW did not "
                    "change (a queue of one track, or a player that ignores it)",
                )
            self.wait_now(
                lambda now: now.present and now.state == wire.STATE_PLAYING,
                "playing again",
                since=mark,
                seconds=30,
            )
        return "; ".join(notes)

    def other_package(self) -> str:
        before = self.guest_state()
        for package in (NOBODY, "not-a-package", "", self.package + "x", self.package.upper()):
            result = self.command(wire.OP_PAUSE, 0, package)
            if result.status != wire.STATUS_NO_SESSION:
                raise Failure(
                    f"a command for {package!r} is answered {result.status}, not no such session"
                )
        time.sleep(2)
        if self.guest_state() != before:
            raise Failure(
                f"the playback changed after commands for other packages: {before} -> {self.guest_state()}"
            )
        return "5 names that are not the session answered no such session and changed nothing"

    def stop_command(self) -> str:
        self.stop_mark = self.tool.mark()
        wanted = expected_status(wire.OP_STOP, self.tool.current)
        result = self.command(wire.OP_STOP)
        if result.status != wanted:
            raise Failure(f"stop: answered {result.status}, expected {wanted}")
        return "stop answered " + ("sent" if result.status == wire.STATUS_SENT else "not supported")

    def session_ends(self) -> str:
        self.guest.run(f"am force-stop {self.package}")
        now = self.tool.wait_for(
            lambda frame: isinstance(frame, wire.Now) and not frame.present,
            30,
            "a NOW with no session after the player was stopped",
            since=self.stop_mark,
        ).frame
        self.tool.finish()
        no_leftover(self.guest)
        return f"NOW {now.serial} says no session; status 0 at the end of the stream"

    def stop(self) -> None:
        if self.tool is not None:
            self.tool.stop()


def check_player(guest, options: argparse.Namespace, private: pathlib.Path, report: Report) -> None:
    tone = tones.TONES[0]
    media = private / "media"
    media.mkdir(parents=True, exist_ok=True)
    before = denial_lines(guest)
    try:
        if not report.run(
            "the tracks are written and pushed",
            lambda: f"{len(push_tones(guest, media))} files in {MUSIC_DIRECTORY}",
        ):
            return
        if not report.run("the media store lists the tracks", lambda: index_tones(guest)):
            return
        if not report.run(
            f"{options.player_package} plays a track",
            lambda: start_playback(guest, options.player_package, tone),
        ):
            return
        before = denial_lines(guest)
        player = Player(guest, options.player_package, tone, report)
        try:
            if report.run(
                "a playing session is reported as the platform shows it", player.first_now
            ):
                report.run("the stream settles after the first NOW", player.settle)
                report.run("its picture is whole and comes before its NOW", player.picture)
                report.run("the stream stays quiet while the playback goes on", player.quiet)
                report.run("pause, play and toggle change the state", player.pause_play_toggle)
                report.run("seek moves the position; a seek out of range fails", player.seek)
                report.run(
                    "next, previous, skip forward and backward answer what the actions offer",
                    player.skip,
                )
                report.run("a command for any other name changes nothing", player.other_package)
                report.run("stop answers what the actions offer", player.stop_command)
                report.run(
                    "the end of the session is reported and the tool ends", player.session_ends
                )
        finally:
            player.stop()
        report.run(
            "no denial of the shell domain while the player was played",
            lambda: check_denials(guest, before),
        )
    finally:
        guest.run(f"am force-stop {options.player_package}")
        guest.run(f"rm -f {MUSIC_DIRECTORY}/kernarium-media-probe-*.mp3")
        guest.run(
            "content call --uri content://media/ --method scan_volume --arg external_primary",
            timeout=120,
        )


# ---- The run.


def open_guest(options: argparse.Namespace, adb: str, private: pathlib.Path):
    """The guest the steps drive, and what stops it."""
    if options.serial:
        return Serial(adb, options.serial), lambda: None
    settings = argparse.Namespace(
        release=options.release,
        emulator=options.emulator,
        instance=None,
        adb_port=options.adb_port,
        cpus=options.cpus,
        memory=options.memory,
        boot_timeout=options.boot_timeout,
        no_argument=True,
        extra_arguments=[],
    )
    launched = orient.start_guest(
        settings, adb, private / "guest", early=None, holder={}, provision=True
    )
    return Serial(adb, launched.serial), lambda: orient.stop_guest(adb, launched)


def run(options: argparse.Namespace, adb: str, private: pathlib.Path, report: Report) -> None:
    private.mkdir(parents=True, exist_ok=True)
    golden = wire.load_golden(GOLDEN)
    guest, stop = open_guest(options, adb, private)
    try:
        if not report.run("the tool is in the image", lambda: check_image(guest)):
            return
        before = denial_lines(guest)
        report.run("the command line", lambda: check_usage(guest))
        report.run(
            "an idle stream: HELLO, no session, quiet, status 0", lambda: check_idle_stream(guest)
        )
        check_tool_memory(guest, report)
        report.run(
            "the host's bytes that the tool must refuse", lambda: check_hostile_host(guest, golden)
        )
        report.run(
            "frames that are skipped, and a command in pieces",
            lambda: check_skips_and_splits(guest, golden),
        )
        report.run(
            "commands with no session; the rate", lambda: check_commands_without_session(guest)
        )
        report.run(
            "no denial of the shell domain while the tool ran", lambda: check_denials(guest, before)
        )
        if options.no_player:
            report.add("the player", "NOTE", "skipped by --no-player")
        else:
            check_player(guest, options, private, report)
    finally:
        stop()


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--emulator",
        type=pathlib.Path,
        help="the macos-android17 uml-darwin-android17 (the launcher's default)",
    )
    parser.add_argument(
        "--release", type=pathlib.Path, help="installed Android release built with the tool"
    )
    parser.add_argument("--serial", help="a running guest (host:port); no guest is launched")
    parser.add_argument(
        "--player-package", default=PLAYER, help="the media player the runner plays a track in"
    )
    parser.add_argument(
        "--no-player", action="store_true", help="only the steps that need no media session"
    )
    parser.add_argument("--adb", default="adb", help="adb client to use")
    parser.add_argument(
        "--adb-port",
        type=int,
        default=orient.slot_ports.slot_port(orient.slot_ports.ADB_OFFSET, orient.DEFAULT_ADB_PORT),
        help="loopback port the launcher forwards adbd to (default: the guest slot's first port "
        f"when GUEST_SLOT_PORT_BASE is set, else {orient.DEFAULT_ADB_PORT})",
    )
    parser.add_argument("--cpus", type=int, default=4)
    parser.add_argument("--memory", default="4G")
    parser.add_argument(
        "--boot-timeout", type=int, default=900, help="seconds to wait for adbd and boot_completed"
    )
    return parser


def main() -> int:
    parser = build_parser()
    options = parser.parse_args()
    if options.cpus <= 0 or options.boot_timeout <= 0:
        print("counts and timeouts must be positive", file=sys.stderr)
        return 2
    adb = orient.boot_android.resolve_executable(options.adb, sdk_fallback=True)
    # Short, so every socket path below it stays within sun_path.
    private = pathlib.Path(tempfile.mkdtemp(prefix="uml-mediabridge-"))
    report = Report()
    try:
        run(options, adb, private, report)
        print("\n".join(f"{status:4} {name}: {detail}" for name, status, detail in report.rows))
        print("FAIL" if report.failed else "PASS")
        return 1 if report.failed else 0
    except (
        Failure,
        orient.boot_android.LauncherError,
        subprocess.TimeoutExpired,
        OSError,
    ) as problem:
        print(f"FAIL: {problem}", file=sys.stderr)
        for log in sorted(private.glob("*/emulator.log")):
            print(
                f"{log.parent.name} launcher log tail:\n"
                + "\n".join(log.read_text(errors="replace").splitlines()[-30:]),
                file=sys.stderr,
            )
        return 1
    finally:
        shutil.rmtree(private, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
