# SPDX-License-Identifier: GPL-2.0-or-later
"""A debugger that serves the JIT's request for executable memory on an iOS
device, so a harness can run a development build on the JIT without a person
and without StikDebug.

On an iOS device the runtime's executable memory is a region it maps read and
execute, which a debugger attached to the process makes runnable once
(darwin/cpu/jit_memory/executable_memory.cpp, docs/architecture.md). The
process asks with ``brk #0xf00d`` and registers ``x16`` (the command), ``x0``
(an address) and ``x1`` (a length):

  - ``x16 == 1`` prepares the region at ``x0`` of ``x1`` bytes: the debugger
    writes one byte into each 16 KiB page of it through its own memory access,
    which is what makes the pages runnable, and resumes past the ``brk``. The
    address and the length are read as 40 bits, so the region is below 1 TiB.
  - ``x16 == 0`` asks the debugger to detach, after which the pages stay
    runnable and the process runs with no debugger.

How the debugger makes a page runnable is a choice of the caller
(``--bless-mode``): ``packet``, the default and what a published debugger does,
sends one ``M`` packet for one byte of each page through lldb's command
interpreter; ``sbwrite`` writes that byte through the scripting API; and
``chunk:N`` writes N zero-filled pages at once through it. Only ``packet`` has
been used for a run of record, and the modes that write many pages need a
build that runs code in every page afterwards (``UML_JIT_MEASUREMENT``).
``--rtt-probe K`` times K one-byte reads and K packets that do nothing before
the process runs, and ``--lazy-symbols`` has lldb load symbols only when it
needs them.

This module is that debugger for a harness, in two parts. ``JitService``
decides each request and touches nothing but what it is given, so a test can
drive it. ``serve`` is the command lldb runs once attached (``jit_serve``).
``main`` launches the application on a device stopped, attaches lldb to the
process that launch made, serves it until it detaches and then holds the
console; the lease on the device, the application's install and everything
else a run needs stay with the caller. It writes nothing into the
application's container. The process of the launch is the one the device lists
that no earlier listing held: devicectl does not say, because with ``--console``
it writes its report only when the application ends, and the newest listed
instance can be an older one that is still on its way out.

Andarium makes its request as soon as it opens, so the debugger is attached
and serving before the application's first line runs: the process is launched
stopped, and lldb continues it.
"""

from __future__ import annotations

# Imported support must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
from collections.abc import Callable, Iterator
from dataclasses import dataclass
import json
import os
import pathlib
import re
import shlex
import statistics
import subprocess
import sys
import time

import andarium
import ios_device
import ios_device_reports

# ``brk #0xf00d``.
REQUEST_WORD = 0xD43E01A0
PREPARE = 1
DETACH = 0
LOG_REDACTION = "UML_IOS_JIT_LOG_REDACTION"

# The host page of the devices that need this route.
PAGE_BYTES = 0x4000
# The debugger reads the address and the length as 40 bits.
ADDRESS_LIMIT = 1 << 40
# The byte the debugger writes into each page.
BLESSING_BYTE = 0x69
PACKET_RETRIES = 3
# The ways of making a page runnable.
BLESS_PACKET = "packet"
BLESS_SBWRITE = "sbwrite"
BLESS_CHUNK = "chunk"
# The most pages one write of ``chunk:N`` takes (16 MiB).
MAXIMUM_CHUNK_PAGES = 1024
# The most reads and packets a round-trip probe times.
MAXIMUM_PROBES = 10000
# How long to wait for the launched process to be listed.
PID_TIMEOUT = 90
# The debugger's own setting that the round-trip probe turns on for its reads.
READ_CACHE_SETTING = "target.process.disable-memory-cache"
BUNDLE_IDENTIFIER = re.compile(r"[A-Za-z0-9-]+(?:\.[A-Za-z0-9-]+)*")


@dataclass(frozen=True)
class BlessMode:
    """How the pages of a region are made runnable: the kind, and the pages
    one write covers (more than one only for ``chunk``)."""

    kind: str = BLESS_PACKET
    pages: int = 1

    def __str__(self) -> str:
        return f"{self.kind}:{self.pages}" if self.kind == BLESS_CHUNK else self.kind


def parse_bless_mode(text: str) -> BlessMode:
    if text in (BLESS_PACKET, BLESS_SBWRITE):
        return BlessMode(text)
    kind, _, count = text.partition(":")
    if (
        kind == BLESS_CHUNK
        and re.fullmatch(r"[0-9]+", count)
        and 1 <= int(count) <= MAXIMUM_CHUNK_PAGES
    ):
        return BlessMode(kind, int(count))
    raise argparse.ArgumentTypeError(
        f"a blessing mode is {BLESS_PACKET}, {BLESS_SBWRITE} or "
        f"{BLESS_CHUNK}:N (1 to {MAXIMUM_CHUNK_PAGES} pages), not {text!r}"
    )


def parse_probe_count(text: str) -> int:
    if re.fullmatch(r"[0-9]+", text) and int(text) <= MAXIMUM_PROBES:
        return int(text)
    raise argparse.ArgumentTypeError(f"a probe count is 0 to {MAXIMUM_PROBES}, not {text!r}")


def write_spans(address: int, length: int, pages: int) -> Iterator[tuple[int, int]]:
    """The writes that cover a region of ``length`` bytes at a page-aligned
    ``address`` with ``pages`` pages in each: their addresses and their bytes,
    which end where the region does."""
    span = pages * PAGE_BYTES
    for offset in range(0, length, span):
        yield address + offset, min(span, length - offset)


def page_count(size: int) -> int:
    return (size + PAGE_BYTES - 1) // PAGE_BYTES


@dataclass(frozen=True)
class Request:
    command: int
    address: int
    length: int


@dataclass(frozen=True)
class Reply:
    """What the debugger does about one request."""

    # The value left in ``x0`` when the process resumes: the region's address
    # when it was prepared, zero when it was refused.
    x0: int
    # Detach after resuming past the request.
    detach: bool = False


class JitService:
    """Decides each request. ``write(address, size)`` makes the ``size`` bytes
    at an address runnable, through the debugger as ``mode`` says, and says
    whether it did; the sizes it is given are those of ``write_spans``."""

    def __init__(
        self,
        write: Callable[[int, int], bool],
        log: Callable[[str], None] = lambda _message: None,
        mode: BlessMode = BlessMode(),
    ) -> None:
        self._write = write
        self._log = log
        self._mode = mode
        self.prepared_pages = 0
        self.detached = False

    def handle(self, request: Request) -> Reply | None:
        """The reply to a request, or None for a command this does not know
        (the process resumes past it and nothing else happens)."""
        if request.command == DETACH:
            self.detached = True
            self._log("detach requested")
            return Reply(x0=0, detach=True)
        if request.command == PREPARE:
            return Reply(x0=self._prepare(request.address, request.length))
        self._log(f"unknown command {request.command}")
        return None

    def _prepare(self, address: int, length: int) -> int:
        if length == 0:
            return address
        problem = None
        if address == 0:
            problem = "no address: this debugger prepares only a region the process mapped"
        elif address % PAGE_BYTES != 0:
            problem = f"address {address:#x} is not page aligned"
        elif address + length > ADDRESS_LIMIT:
            problem = f"{address:#x}+{length:#x} reaches past 40 bits"
        if problem is not None:
            self._log(f"refused: {problem}")
            return 0
        pages = page_count(length)
        writes = 0
        started = time.monotonic()
        for start, size in write_spans(address, length, self._mode.pages):
            if not self._write(start, size):
                self._log(f"the write at page {(start - address) // PAGE_BYTES} of {pages} failed")
                return 0
            writes += 1
            self.prepared_pages += page_count(size)
        seconds = time.monotonic() - started
        self._log(
            f"prepared {address:#x}+{length:#x}: {pages} pages in {seconds:.1f} s "
            f"({self._mode}, {writes} writes)"
        )
        return address


def decode(x16: int, x0: int, x1: int) -> Request:
    """A request from the three registers, as the process leaves them."""
    return Request(x16 & 0xFFFFFFFF, x0, x1)


# --- lldb ---------------------------------------------------------------


def _packet(interpreter: object, text: str) -> tuple[str, bool]:
    import lldb

    result = lldb.SBCommandReturnObject()
    interpreter.HandleCommand(  # type: ignore[attr-defined]
        f'process plugin packet send "{text}" --', result
    )
    out = (result.GetOutput() or "") + (result.GetError() or "")
    found = re.search(r"response: (.*)", out)
    return (found.group(1).strip() if found else ""), result.Succeeded()


def rtt_probe(
    count: int, calls: list[tuple[str, Callable[[], bool]]], log: Callable[[str], None]
) -> None:
    """Time ``count`` of each of the named calls to the process's debug server
    and log their median and mean; a call that fails ends its own series."""
    for name, call in calls:
        times = []
        for _ in range(count):
            started = time.monotonic()
            if not call():
                log(f"round trip probe: a {name} failed")
                break
            times.append(time.monotonic() - started)
        if times:
            log(
                f"round trip probe: {len(times)} {name}s: median "
                f"{statistics.median(times) * 1000:.3f} ms, mean "
                f"{statistics.fmean(times) * 1000:.3f} ms"
            )


def serve(debugger, command, _context, _result, _internal) -> None:  # noqa: ANN001
    """``jit_serve [--log FILE] [--timeout SECONDS] [--bless-mode MODE]
    [--rtt-probe K]``: continue the attached process and serve its requests
    until it detaches, exits or the time is up."""
    options = argparse.ArgumentParser(prog="jit_serve")
    options.add_argument("--log", type=pathlib.Path)
    options.add_argument("--timeout", type=float, default=900)
    options.add_argument("--bless-mode", type=parse_bless_mode, default=BlessMode())
    options.add_argument("--rtt-probe", type=parse_probe_count, default=0)
    parsed = options.parse_args(shlex.split(command))
    log_file = parsed.log.open("ab") if parsed.log else None
    pattern = os.environ.get(LOG_REDACTION)
    redact = re.compile(pattern.encode(), re.IGNORECASE) if pattern else None

    def log(message: str) -> None:
        line = time.strftime("%H:%M:%S ") + message
        sys.stderr.write(line + "\n")
        if log_file is not None:
            data = (line + "\n").encode()
            log_file.write(redact.sub(ios_device.DEVICE_PLACEHOLDER, data) if redact else data)
            log_file.flush()

    try:
        _serve(debugger, parsed.timeout, log, mode=parsed.bless_mode, probes=parsed.rtt_probe)
    except Exception:  # noqa: BLE001 - lldb would swallow it silently
        import traceback

        log("the debugger script failed:\n" + traceback.format_exc())
        raise
    finally:
        if log_file is not None:
            log_file.close()


def _writer(
    process,
    interpreter: object,  # noqa: ANN001
    mode: BlessMode,
) -> Callable[[int, int], bool]:
    """The write ``JitService`` calls for a mode, each tried
    ``PACKET_RETRIES`` times."""
    import lldb

    def once(address: int, size: int) -> bool:
        if mode.kind == BLESS_PACKET:
            reply, ok = _packet(interpreter, f"M{address:x},1:{BLESSING_BYTE:02x}")
            return ok and reply in ("OK", "")
        data = bytes([BLESSING_BYTE]) if mode.kind == BLESS_SBWRITE else bytes(size)
        failure = lldb.SBError()
        written = process.WriteMemory(address, data, failure)
        return failure.Success() and written == len(data)

    def write(address: int, size: int) -> bool:
        return any(once(address, size) for _ in range(PACKET_RETRIES))

    return write


def _command(interpreter: object, text: str) -> tuple[str, bool]:
    import lldb

    result = lldb.SBCommandReturnObject()
    interpreter.HandleCommand(text, result)  # type: ignore[attr-defined]
    return result.GetOutput() or "", result.Succeeded()


def _read_cache_disabled(interpreter: object) -> str | None:
    """The debugger's setting, ``true`` or ``false``; None when it does not
    say."""
    shown, ok = _command(interpreter, f"settings show {READ_CACHE_SETTING}")
    found = re.search(r"= (true|false)\s*$", shown)
    return found[1] if ok and found else None


def _probe(
    process,
    interpreter: object,
    count: int,  # noqa: ANN001
    log: Callable[[str], None],
) -> None:
    """The round-trip probe over the stopped process: reads of the byte at its
    program counter, uncached, and ``qC`` packets, which change nothing. It
    times nothing unless the debugger's read cache is off, since a cached read
    is no round trip, and leaves the setting as it found it."""
    import lldb

    pc = process.GetSelectedThread().GetFrameAtIndex(0).GetPC()

    def read() -> bool:
        failure = lldb.SBError()
        process.ReadMemory(pc, 1, failure)
        return failure.Success()

    def no_op() -> bool:
        reply, ok = _packet(interpreter, "qC")
        return ok and reply.startswith("QC")

    saved = _read_cache_disabled(interpreter)
    if saved is None:
        log("round trip probe: the read cache setting could not be read; nothing was timed")
        return
    try:
        _, ok = _command(interpreter, f"settings set {READ_CACHE_SETTING} true")
        if not ok or _read_cache_disabled(interpreter) != "true":
            log("round trip probe: the read cache could not be turned off; nothing was timed")
            return
        rtt_probe(count, [("one-byte read", read), ("no-op packet", no_op)], log)
    finally:
        _, ok = _command(interpreter, f"settings set {READ_CACHE_SETTING} {saved}")
        if not ok:
            log(f"round trip probe: the read cache setting was not put back to {saved}")


def _serve(
    debugger,
    timeout: float,
    log: Callable[[str], None],
    *,  # noqa: ANN001
    mode: BlessMode = BlessMode(),
    probes: int = 0,
) -> None:
    import lldb

    interpreter = debugger.GetCommandInterpreter()
    process = debugger.GetSelectedTarget().GetProcess()
    deadline = time.monotonic() + timeout
    while (
        process.GetState() not in (lldb.eStateStopped, lldb.eStateExited, lldb.eStateDetached)
        and time.monotonic() < deadline
    ):
        time.sleep(0.2)
        # An attach may still be under way: its target and process are the
        # selected ones only once it is done.
        process = debugger.GetSelectedTarget().GetProcess()
    if process.GetState() != lldb.eStateStopped:
        log("the process is not stopped; nothing to serve")
        return
    log(f"attached to pid {process.GetProcessID()}")
    attached = time.monotonic()
    # Faults in the JIT's code are the process's to handle.
    for name in ("SIGBUS", "SIGSEGV", "SIGILL"):
        interpreter.HandleCommand(
            f"process handle {name} -p true -s false -n false",
            lldb.SBCommandReturnObject(),
        )

    if probes:
        _probe(process, interpreter, probes, log)
    service = JitService(_writer(process, interpreter, mode), log, mode)
    debugger.SetAsync(False)
    while time.monotonic() < deadline:
        error = process.Continue()
        if error.Fail():
            log(f"continue failed: {error.GetCString()}")
            return
        state = process.GetState()
        if state in (lldb.eStateExited, lldb.eStateDetached):
            log(f"the process ended (state {state})")
            return
        for thread in process:
            frame = thread.GetFrameAtIndex(0)
            pc = frame.GetPC()
            failure = lldb.SBError()
            word = process.ReadUnsignedFromMemory(pc, 4, failure)
            if failure.Fail() or word != REQUEST_WORD:
                continue
            request = decode(
                frame.FindRegister("x16").GetValueAsUnsigned(),
                frame.FindRegister("x0").GetValueAsUnsigned(),
                frame.FindRegister("x1").GetValueAsUnsigned(),
            )
            log(f"request {request} {time.monotonic() - attached:.1f} s after attaching")
            reply = service.handle(request)
            if reply is not None and not reply.detach:
                frame.FindRegister("x0").SetValueFromCString(f"{reply.x0:#x}")
            frame.SetPC(pc + 4)
            if reply is not None and reply.detach:
                outcome = process.Detach()
                log("detached" if outcome.Success() else f"detach failed: {outcome.GetCString()}")
                return
            break
        else:
            thread = process.GetSelectedThread()
            log(f"another stop: {thread.GetStopDescription(100)}")
    log("the time is up")


def __lldb_init_module(debugger, _internal) -> None:  # noqa: ANN001
    debugger.HandleCommand(f"command script add -f {pathlib.Path(__file__).stem}.serve jit_serve")


# --- the host side -------------------------------------------------------


class DebuggerError(RuntimeError):
    pass


def device_command(*arguments: str) -> list[str]:
    return ios_device.device_command(*arguments)


def attach_command(
    device: str,
    pid: int,
    log: pathlib.Path,
    timeout: float,
    *,
    bless_mode: BlessMode = BlessMode(),
    rtt_probe_count: int = 0,
    lazy_symbols: bool = False,
) -> list[str]:
    """lldb, attached to the process, serving it as this file's ``jit_serve``."""
    settings = ["-o", "settings set symbols.load-on-demand true"] if lazy_symbols else []
    serving = f"jit_serve --log {shlex.quote(str(log))} --timeout {timeout:g}"
    if bless_mode != BlessMode():
        serving += f" --bless-mode {bless_mode}"
    if rtt_probe_count:
        serving += f" --rtt-probe {rtt_probe_count}"
    return [
        "xcrun",
        "lldb",
        "-b",
        *settings,
        "-o",
        f"device select {device}",
        "-o",
        f"device process attach -p {pid}",
        "-o",
        f"command script import {pathlib.Path(__file__).resolve()}",
        "-o",
        serving,
    ]


def find_pids(listing: object, process_name: str) -> set[int]:
    """The pids of the processes whose executable is ``<process_name>.app`` in
    a ``devicectl device info processes`` listing, however it is nested."""
    found: set[int] = set()

    def walk(node: object) -> None:
        if isinstance(node, dict):
            executable = node.get("executable")
            pid = node.get("processIdentifier")
            if (
                isinstance(executable, str)
                and isinstance(pid, int)
                and f"/{process_name}.app/" in executable
            ):
                found.add(pid)
            for value in node.values():
                walk(value)
        elif isinstance(node, list):
            for value in node:
                walk(value)

    walk(listing)
    return found


def device_listing(
    device: str,
    subcommand: str,
    key: str,
    *options: str,
    before_command: Callable[[], None] | None = None,
) -> list[object]:
    """The list ``key`` of the result of ``devicectl device info <subcommand>``.

    The command has to succeed and its result has to hold the list: a failed
    command that printed ``{}`` is not an empty device. An empty list that the
    result does hold is returned as it is. ``before_command`` is called right
    before the device is asked, and what it raises ends the listing there."""
    if before_command is not None:
        before_command()
    completed = subprocess.run(
        device_command(
            "device",
            "info",
            subcommand,
            "--device",
            device,
            *options,
            "--json-output",
            "-",
            "--quiet",
            "--timeout",
            "30",
        ),
        capture_output=True,
        stdin=subprocess.DEVNULL,
        timeout=60,
    )
    failure = f"the device did not list its {subcommand}"
    if completed.returncode != 0:
        raise DebuggerError(f"{failure} (devicectl exit status {completed.returncode})")
    try:
        listing = json.loads(completed.stdout)
    except (TypeError, ValueError):
        raise DebuggerError(failure) from None
    result = listing.get("result") if isinstance(listing, dict) else None
    entries = result.get(key) if isinstance(result, dict) else None
    if not isinstance(entries, list):
        raise DebuggerError(f"{failure} (the reply has no {key})")
    return entries


def application_pids(device: str, process_name: str) -> set[int]:
    """The pids the device lists for the application now."""
    return find_pids(device_listing(device, "processes", "runningProcesses"), process_name)


def location(url: object) -> str | None:
    """The path of a ``file:`` URL of the device, ``/private/var`` and ``/var``
    spelled alike; none for anything else."""
    import urllib.parse

    if not isinstance(url, str):
        return None
    parts = urllib.parse.urlsplit(url)
    if parts.scheme != "file" or not parts.path.startswith("/"):
        return None
    path = urllib.parse.unquote(parts.path)
    return path[len("/private") :] if path.startswith("/private/var/") else path


def installed_application(
    device: str, bundle_id: str, *, before_command: Callable[[], None] | None = None
) -> str:
    """The directory of the application the device has installed under
    ``bundle_id``, with a trailing slash.

    The identifier is compared as it stands: an application's name and its
    identifier have nothing to do with each other. A device that lists none,
    or more than one, or one without a location, does not say where the
    application is, which raises."""
    found = [
        entry
        for entry in device_listing(
            device, "apps", "apps", "--include-all-apps", before_command=before_command
        )
        if isinstance(entry, dict) and entry.get("bundleIdentifier") == bundle_id
    ]
    if not found:
        raise DebuggerError(f"{bundle_id} is not installed on the device")
    if len(found) > 1:
        raise DebuggerError(f"the device lists {len(found)} installed applications as {bundle_id}")
    path = location(found[0].get("url"))
    if path is None:
        raise DebuggerError(f"the device gives no location for the installed {bundle_id}")
    return path.rstrip("/") + "/"


def main_executable_pids(processes: list[object], application: str) -> set[int]:
    """The pids of the processes whose executable lies directly in the
    application's directory: its main executable, not an extension's or a
    framework's, which a bundle holds in a directory of its own."""
    found: set[int] = set()
    for entry in processes:
        if not isinstance(entry, dict):
            continue
        path = location(entry.get("executable"))
        pid = entry.get("processIdentifier")
        if (
            path is not None
            and isinstance(pid, int)
            and path.startswith(application)
            and path[len(application) :]
            and "/" not in path[len(application) :]
        ):
            found.add(pid)
    return found


def bundle_pids(
    device: str, bundle_id: str, *, before_command: Callable[[], None] | None = None
) -> set[int]:
    """The pids the device lists for the main executable of the application
    installed as ``bundle_id``. It raises when the device does not say which
    application that is or does not list its processes; an empty set is an
    application with no process. ``before_command`` is called before each of
    the two device commands."""
    application = installed_application(device, bundle_id, before_command=before_command)
    return main_executable_pids(
        device_listing(device, "processes", "runningProcesses", before_command=before_command),
        application,
    )


def launched_pid(device: str, process_name: str, before: set[int], timeout: float) -> int:
    """The pid of the process a launch made: the one the device lists for the
    application that ``before``, the pids it listed ahead of the launch, did
    not hold. The newest listed pid is not it when an older instance is still
    on its way out, and attaching to that one leaves the new process stopped
    for ever."""
    deadline = time.monotonic() + timeout
    while True:
        try:
            new = application_pids(device, process_name) - before
        except (DebuggerError, subprocess.SubprocessError, ValueError):
            new = set()
        if new:
            return max(new)
        if time.monotonic() >= deadline:
            raise DebuggerError(
                f"no new {process_name} process on the device within {timeout:.0f} seconds"
            )
        time.sleep(1.0)


def launch_command(device: str, bundle_id: str) -> list[str]:
    """devicectl, launching the application stopped for a debugger and holding
    its console."""
    return device_command(
        "device",
        "process",
        "launch",
        "--device",
        device,
        "--terminate-existing",
        "--start-stopped",
        "--console",
        bundle_id,
    )


def start_serving(
    device: str,
    pid: int,
    log: pathlib.Path,
    *,
    serve_timeout: float = 900,
    capture: ios_device.DeviceLog,
    bless_mode: BlessMode = BlessMode(),
    rtt_probe_count: int = 0,
    lazy_symbols: bool = False,
) -> subprocess.Popen[bytes]:
    """Start lldb serving the stopped process and record filtered diagnostics."""
    environment = {**os.environ, LOG_REDACTION: capture.redact.pattern.decode()}
    return capture.start(
        attach_command(
            device,
            pid,
            log,
            serve_timeout,
            bless_mode=bless_mode,
            rtt_probe_count=rtt_probe_count,
            lazy_symbols=lazy_symbols,
        ),
        env=environment,
    )


def parse_bundle_id(text: str) -> str:
    """``devicectl`` also takes a path to the application where the identifier
    goes, and a path names no identifier to judge the launch by."""
    if BUNDLE_IDENTIFIER.fullmatch(text) is None:
        raise argparse.ArgumentTypeError(
            "give the application's bundle identifier, not a path to it"
        )
    return text


def parse_process_name(text: str) -> str:
    if not text or "/" in text or text.casefold().endswith(".app"):
        raise argparse.ArgumentTypeError(
            "give the application's name alone, the <name> of <name>.app"
        )
    return text


def launch_settings(
    bundle_id: str, pairs: list[str], *, process_name: str, haptics: bool = False
) -> dict[str, str]:
    """The launch settings from the caller's NAME=VALUE pairs. A launch of
    Andarium names its test guest, and keeps the phone silent unless the run
    tests haptics."""
    settings = {}
    for pair in pairs:
        name, _, value = pair.partition("=")
        settings[name] = value
    if andarium.launches_andarium(bundle_id, process_name):
        andarium.require_test_instance(settings, "--env")
        if andarium.HAPTICS_SETTING in settings:
            raise andarium.AndariumError(
                f"{andarium.HAPTICS_SETTING} is the --haptics option's, not an --env pair"
            )
        if not haptics:
            settings[andarium.HAPTICS_SETTING] = andarium.HAPTICS_OFF
        # This helper is the debugger that serves the request: a Debug build
        # asks it unless the caller's own pairs say otherwise.
        settings.setdefault(andarium.JIT_DEBUGGER_SETTING, "1")
        # An unattended launch states its policy, so that it never waits at
        # the start question nor behind a greyed Start: a run that wants them
        # passes ``--env ANDARIUM_JIT=auto``.
        settings.setdefault(andarium.JIT_SETTING, "1")
    return settings


def main(argv: list[str] | None = None) -> int:
    """Launch an application stopped, serve its JIT request, hold its console."""
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--device", required=True, help="devicectl identifier or UDID")
    parser.add_argument(
        "--bundle-id",
        required=True,
        type=parse_bundle_id,
        help="the application's bundle identifier; a path to the application is refused",
    )
    parser.add_argument(
        "--process-name",
        required=True,
        type=parse_process_name,
        help="the application's name, as in <name>.app",
    )
    parser.add_argument(
        "--env",
        action="append",
        default=[],
        metavar="NAME=VALUE",
        help="a launch setting for the application; an Andarium "
        "launch needs ANDARIUM_GUEST_INSTANCE=NAME and "
        "states ANDARIUM_JIT=1 unless a pair says "
        "otherwise (ANDARIUM_JIT=auto reaches the start question)",
    )
    parser.add_argument(
        "--haptics",
        action="store_true",
        help="this run tests haptics: an Andarium launch then states no "
        "haptics setting, so its own Haptics switch decides (without it the "
        f"launch states {andarium.HAPTICS_SETTING}={andarium.HAPTICS_OFF})",
    )
    parser.add_argument(
        "--log",
        type=pathlib.Path,
        required=True,
        help="where the console and the debugger's log go (a directory)",
    )
    parser.add_argument(
        "--until",
        default=None,
        metavar="REGEX",
        help="stop holding the console at the first line that matches",
    )
    parser.add_argument(
        "--pid-timeout",
        type=float,
        default=PID_TIMEOUT,
        help="how long to wait for the launched process to be listed",
    )
    parser.add_argument("--hold-seconds", type=float, default=600)
    parser.add_argument("--serve-timeout", type=float, default=900)
    parser.add_argument(
        "--bless-mode",
        type=parse_bless_mode,
        default=BlessMode(),
        metavar="MODE",
        help=f"how the debugger makes each page runnable: {BLESS_PACKET} "
        f"(default), {BLESS_SBWRITE} or {BLESS_CHUNK}:N",
    )
    parser.add_argument(
        "--rtt-probe",
        type=parse_probe_count,
        default=0,
        metavar="K",
        help="time K one-byte reads and K no-op packets before the process runs",
    )
    parser.add_argument(
        "--lazy-symbols", action="store_true", help="lldb loads symbols only when it needs them"
    )
    ios_device_reports.add_arguments(parser)
    options = parser.parse_args(argv)
    if ios_device.device_route() is not None:
        # lldb attaches only to a device this Mac sees: it runs on the Mac the device is cabled to
        print(
            "ios_jit_debugger.py: the device is reached through the device route, and lldb "
            "attaches only to a device this Mac sees",
            file=sys.stderr,
        )
        return 2
    try:
        settings = launch_settings(
            options.bundle_id,
            options.env,
            process_name=options.process_name,
            haptics=options.haptics,
        )
    except andarium.AndariumError as error:
        parser.error(str(error))
    try:
        ios_device_reports.preflight(options, [], extra_processes=[options.process_name])
    except ios_device_reports.ReportsShort as short:
        print(f"ios_jit_debugger.py: {ios_device_reports.refusal_line(short)}", file=sys.stderr)
        return ios_device_reports.EXIT_REPORTS_SHORT
    options.log.mkdir(parents=True, exist_ok=True)
    console_log = options.log / "console.log"
    serve_log = options.log / "jit-debugger.log"
    # What the device lists before the launch is not the launch's process.
    before = application_pids(options.device, options.process_name)
    environment = dict(os.environ)
    # What the caller inherited is not the launch's statement of the haptics
    # setting: the options state it or leave it out.
    environment.pop(f"DEVICECTL_CHILD_{andarium.HAPTICS_SETTING}", None)
    for name, value in settings.items():
        environment[f"DEVICECTL_CHILD_{name}"] = value
    redact = ios_device.device_redactor(options.device)
    with console_log.open("wb") as console, (options.log / "lldb.log").open("wb") as lldb:
        console_capture = ios_device.DeviceLog(console, redact, retain=True)
        launch = console_capture.start(
            launch_command(options.device, options.bundle_id), env=environment
        )
        try:
            pid = launched_pid(options.device, options.process_name, before, options.pid_timeout)
            debugger_capture = ios_device.DeviceLog(lldb, redact)
            debugger = start_serving(
                options.device,
                pid,
                serve_log,
                serve_timeout=options.serve_timeout,
                capture=debugger_capture,
                bless_mode=options.bless_mode,
                rtt_probe_count=options.rtt_probe,
                lazy_symbols=options.lazy_symbols,
            )
            try:
                debugger.wait(timeout=options.serve_timeout + 60)
            finally:
                ios_device.stop_console(debugger)
                debugger_capture.finish()
            until = re.compile(options.until) if options.until else None
            deadline = time.monotonic() + options.hold_seconds
            while launch.poll() is None and time.monotonic() < deadline:
                if until is not None and until.search(console_capture.transcript()):
                    break
                time.sleep(1.0)
        finally:
            ios_device.stop_console(launch)
            console_capture.finish()
    print(f"console: {console_log}; debugger: {serve_log}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
