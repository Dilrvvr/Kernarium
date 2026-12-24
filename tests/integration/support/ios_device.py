# SPDX-License-Identifier: GPL-2.0-or-later
"""Drive one of our iOS applications on a connected device with devicectl.

The plumbing every device runner shares: install an application, list and
copy files in its container's Documents directory, and launch it with
settings in its environment while holding its console until the run ends.
What differs between the applications (Kernarium, Andarium) is one
``Application``: its bundle identifier, the families of settings a launch
clears from the inherited environment, and the console line that reports the
run's result. tests/integration/support/kernarium.py holds Kernarium's boot
payloads and tests/integration/support/andarium.py Andarium's staging and
console lines; both build on this module.

``devicectl`` has no command that removes a file from an application
container and none that replaces one safely, so these helpers never
overwrite a file on a device, and never pass ``--remove-existing-content``,
which empties the whole container.
"""

from __future__ import annotations

# Imported support must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

from collections.abc import Callable, Mapping
from dataclasses import dataclass
import json
import os
import pathlib
import plistlib  # noqa: E402
import re
import signal
import subprocess
import threading
import time
from typing import IO
from xml.parsers.expat import ExpatError  # noqa: E402

import aot_start


PROGRESS_INTERVAL_SECONDS = 60
# What a launch gets to end by itself after the run's end, when its exit status
# is asked for.
LAUNCH_END_SECONDS = 60
DEVICE_ID = (
    rb"(?<![0-9a-f])[0-9a-f]{8}-(?:[0-9a-f]{16}|(?:[0-9a-f]{4}-){3}[0-9a-f]{12})(?![0-9a-f])"
)
Redact = re.Pattern[bytes]
DEVICE_PLACEHOLDER = b"<device>"


class DeviceError(RuntimeError):
    pass


@dataclass(frozen=True)
class Application:
    """What the plumbing needs to know about the application it drives.

    ``setting_prefixes`` name the settings a launch clears from the inherited
    environment (``DEVICECTL_CHILD_`` followed by a prefix), because an
    inherited one would select a different guest. ``runtime_result`` matches
    the console line that ends a run and has one group, the runtime's result.
    ``process_name`` is the process's name on the device, which names its
    diagnostic reports (tests/integration/support/ios_device_reports.py).
    """

    bundle_id: str
    setting_prefixes: tuple[str, ...]
    runtime_result: re.Pattern[str]
    process_name: str


# The device route: when the device is cabled to another Mac, this names an executable
# that takes devicectl's own words for the closed set the runners use and prints
# devicectl's own shapes (the program is the site's, kept outside the repository). Set,
# every devicectl call of the runners goes through it, and a summary says so.
ROUTE_VARIABLE = "UML_IOS_DEVICE_ROUTE"
# The transport the route reports: the device is not on this Mac's USB cable.
ROUTE_TRANSPORT = "route"


def device_route() -> str | None:
    """The device route's executable, or None when devices are on this Mac's cable."""
    return os.environ.get(ROUTE_VARIABLE) or None


def device_command(*arguments: str) -> list[str]:
    route = device_route()
    if route is not None:
        return [route, *arguments]
    return ["xcrun", "devicectl", *arguments]


def route_record(wall_clock_fields: tuple[str, ...]) -> dict[str, object] | None:
    """What a summary says of a run made through the device route, or None for a run
    that was not: the fields named are wall clock on this Mac around a device call, so
    they include the hop to the other Mac and are not comparable with earlier rows."""
    if device_route() is None:
        return None
    return {
        "routed": True,
        "comparable_wall_clock": False,
        "wall_clock_includes_the_hop": list(wall_clock_fields),
    }


def require_bundle_identifier(
    app: pathlib.Path, expected: str, error: type[Exception] = DeviceError
) -> None:
    """Refuse an application the run would not launch: one of another
    identifier installs beside the one the runner launches, and the run would
    measure that one. A bundle whose identifier cannot be read is refused
    too."""
    try:
        with (app / "Info.plist").open("rb") as stream:
            identifier = plistlib.load(stream).get("CFBundleIdentifier")
    except (OSError, ValueError, ExpatError, AttributeError) as failure:
        raise error(f"cannot read the Info.plist of {app}: {failure}") from None
    if identifier != expected:
        raise error(f"{app} is {identifier!r}, but the runner launches {expected!r}")


def device_redactor(device: str) -> Redact:
    """Keep the selector, reported name and device identifier forms out of logs."""
    names = {device}
    try:
        details = subprocess.run(
            device_command(
                "device",
                "info",
                "details",
                "--device",
                device,
                "--json-output",
                "-",
                "--quiet",
                "--timeout",
                "20",
            ),
            check=True,
            capture_output=True,
            stdin=subprocess.DEVNULL,
            timeout=30,
        )
        result = json.loads(details.stdout)["result"]
        properties = result.get("properties") or {}
        display_names = (
            (result.get("deviceProperties") or {}).get("name"),
            (properties.get("device") or {}).get("name"),
            properties.get("name"),
        )
        reported_names = {name for name in display_names if isinstance(name, str) and name.strip()}
        if not reported_names:
            raise ValueError
        names.update(reported_names)
        identifier = result.get("identifier")
        if isinstance(identifier, str):
            names.add(identifier)
        for hardware in (result.get("hardwareProperties") or {}, properties.get("hardware") or {}):
            for key in ("udid", "UDID", "serialNumber", "ecid", "ECID"):
                value = hardware.get(key)
                if isinstance(value, str) or type(value) is int:
                    names.add(str(value))
    except (OSError, subprocess.SubprocessError, ValueError, KeyError, AttributeError, TypeError):
        raise DeviceError("cannot resolve the device's display name") from None
    return device_pattern(*names)


def device_pattern(*names: str) -> Redact:
    tokens = {name for name in names if name}
    # A subprocess exception can quote its command's argument list.
    tokens.update(repr(name)[1:-1] for name in tuple(tokens))
    alternatives = [
        DEVICE_ID,
        *(
            rb"(?<![a-z0-9])" + re.escape(name.encode()) + rb"(?![a-z0-9])"
            for name in sorted(tokens, key=len, reverse=True)
        ),
    ]
    return re.compile(b"|".join(alternatives), re.IGNORECASE)


class DeviceLog:
    """Drain and redact a tool's console. A keep callback locates a validated frame suffix."""

    def __init__(
        self,
        output: IO[bytes],
        redact: Redact,
        *,
        retain: bool = False,
        keep: Callable[[bytes], int | None] | None = None,
    ) -> None:
        self.output = output
        self.redact = redact
        self.keep = keep
        self.raw = bytearray() if retain else None
        self.lock = threading.Lock()
        self.reader: threading.Thread | None = None
        self.error: OSError | None = None

    def start(
        self, command: list[str], *, env: Mapping[str, str] | None = None
    ) -> subprocess.Popen[bytes]:
        process = subprocess.Popen(
            command,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            stdin=subprocess.DEVNULL,
            env=env,
        )
        reader = None
        try:
            assert process.stdout is not None
            reader = threading.Thread(
                target=self.copy,
                args=(process.stdout,),
                daemon=True,
            )
            reader.start()
        except BaseException:
            self.reader = None
            self.abandon(process, reader)
            raise
        self.reader = reader
        return process

    @staticmethod
    def abandon(process: subprocess.Popen[bytes], reader: threading.Thread | None) -> None:
        """Ends a tool whose log could not be started. The tool is ended first:
        a reader that already waits for its next line holds the pipe, so
        closing it would wait for that line. A child of the tool can keep the
        pipe open, so the reader is waited for only so long, and the pipe is
        left to a reader that is still in it."""
        try:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
        except (OSError, subprocess.TimeoutExpired):
            pass  # The failure to start the log is what the caller hears.
        if reader is not None and reader.ident is not None:
            reader.join(timeout=5)
        if process.stdout is not None and (reader is None or not reader.is_alive()):
            try:
                process.stdout.close()
            except OSError:
                pass

    def copy(self, source: IO[bytes]) -> None:
        with source:
            try:
                for line in source:
                    offset = self.keep(line) if self.keep is not None else None
                    cut = offset if offset is not None else len(line)
                    filtered = self.redact.sub(DEVICE_PLACEHOLDER, line[:cut]) + line[cut:]
                    with self.lock:
                        self.output.write(filtered)
                        self.output.flush()
                        if self.raw is not None:
                            self.raw.extend(line)
            except OSError as error:
                self.error = error

    def transcript(self, check: Callable[[], object] | None = None) -> str:
        """Read the original stream alongside an optional evidence-file check."""
        assert self.raw is not None
        with self.lock:
            if check is not None:
                check()
            return self.raw.decode("utf-8", errors="replace")

    def size(self) -> int:
        assert self.raw is not None
        with self.lock:
            return len(self.raw)

    def finish(self) -> None:
        if self.reader is not None:
            self.reader.join(timeout=5)
            if self.reader.is_alive():
                raise DeviceError("the device log did not drain after the tool exited")
        if self.error is not None:
            raise self.error


def device_documents(device: str, application: Application, timeout: int = 120) -> dict[str, int]:
    """The files in the application's Documents directory and their sizes."""
    completed = subprocess.run(
        device_command(
            "device",
            "info",
            "files",
            "--device",
            device,
            "--domain-type",
            "appDataContainer",
            "--domain-identifier",
            application.bundle_id,
            "--subdirectory",
            "Documents",
            "--json-output",
            "-",
            "--quiet",
            "--timeout",
            str(timeout),
        ),
        check=True,
        capture_output=True,
        stdin=subprocess.DEVNULL,
        timeout=timeout + 30,
    )
    listing = json.loads(completed.stdout)
    return {
        entry["relativePath"]: entry["metadata"]["size"]
        for entry in listing["result"]["files"]
        if not entry["resources"]["isDirectory"]
    }


def copy_to_device(
    device: str,
    application: Application,
    source: pathlib.Path,
    name: str,
    timeout: int,
) -> None:
    """Copy ``source`` to ``Documents/name``, never replacing a file there.

    A file of the same name and size is taken to be this one: payload names
    carry their digest, and an image name is its release.
    """
    if not name or "/" in name or name in (".", ".."):
        raise DeviceError(f"not a plain Documents name: {name!r}")
    size = source.stat().st_size
    existing = device_documents(device, application).get(name)
    if existing == size:
        print(f"the device already holds Documents/{name}", flush=True)
        return
    if existing is not None:
        raise DeviceError(
            f"the device holds a different Documents/{name}; this lane "
            "never replaces a file on a device"
        )
    subprocess.run(
        device_command(
            "device",
            "copy",
            "to",
            "--device",
            device,
            "--domain-type",
            "appDataContainer",
            "--domain-identifier",
            application.bundle_id,
            "--user",
            "mobile",
            "--source",
            str(source),
            "--destination",
            f"Documents/{name}",
            "--quiet",
            "--timeout",
            str(timeout),
        ),
        check=True,
        stdin=subprocess.DEVNULL,
        timeout=timeout + 30,
    )


def device_lock_state(device: str, timeout: int = 60) -> str:
    """``unlocked``, ``locked`` or ``unknown`` (a failed or unreadable query).

    A passcode-locked device refuses every launch, and only its owner can
    unlock it.
    """
    try:
        completed = subprocess.run(
            device_command("device", "info", "lockState", "--device", device),
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
            timeout=timeout,
        )
    except (OSError, subprocess.SubprocessError):
        return "unknown"
    if completed.returncode != 0:
        return "unknown"
    if "passcodeRequired: false" in completed.stdout:
        return "unlocked"
    if "passcodeRequired: true" in completed.stdout:
        return "locked"
    return "unknown"


# What devicectl calls a device on this Mac's own USB cable; the other transport
# it reports is ``localNetwork``.
WIRED = "wired"
TRANSPORT_WORDS = {
    "localNetwork": "reached over the network",
    ROUTE_TRANSPORT: "on another Mac's cable (the device route)",
}


class NotOnCable(DeviceError):
    """A USB-only tool was refused for a device that is not on this Mac's USB
    cable. The message names no device, so a caller may repeat it."""


def transport_of(details: bytes | str) -> str | None:
    """The transport devicectl reports in the JSON of ``device info details``,
    or None when the text does not say. devicectl deprecates the
    ``connectionProperties`` key for the ``properties`` dictionary (and
    ``--omit-deprecated-fields-in-json`` leaves it out), so both are read."""
    try:
        result = json.loads(details)["result"]
        for node in (
            result.get("connectionProperties"),
            (result.get("properties") or {}).get("connection"),
        ):
            transport = (node or {}).get("transportType")
            if isinstance(transport, str) and transport:
                return transport
    except (ValueError, KeyError, TypeError, AttributeError):
        pass
    return None


def device_transport(device: str, timeout: int = 30) -> str | None:
    """``wired`` for a device on this Mac's USB cable, another word for a device
    reached some other way, None when devicectl does not say."""
    try:
        completed = subprocess.run(
            device_command(
                "device",
                "info",
                "details",
                "--device",
                device,
                "--json-output",
                "-",
                "--quiet",
                "--timeout",
                str(timeout),
            ),
            capture_output=True,
            stdin=subprocess.DEVNULL,
            timeout=timeout + 30,
        )
    except (OSError, subprocess.SubprocessError):
        return None
    return transport_of(completed.stdout) if completed.returncode == 0 else None


def require_usb_cable(
    device: str,
    tool: str,
    *,
    transport: Callable[[str], str | None] | None = None,
) -> None:
    """Refuse a USB-only ``tool`` (``iproxy`` and ``idevicecrashreport`` are
    libimobiledevice clients, which reach a device through this Mac's usbmuxd)
    for a device that is not on this Mac's cable: started anyway it would
    time out. A transport that cannot be read refuses too. The message names no
    device."""
    found = (transport or device_transport)(device)
    if found == WIRED:
        return
    if found is None:
        reason = "the device's transport could not be read"
    else:
        reason = f"this device is {TRANSPORT_WORDS.get(found, 'not connected by it')}"
    raise NotOnCable(
        f"{tool} reaches a device only over this Mac's USB cable, and {reason}; "
        f"{tool} was not started"
    )


def install_app(
    device: str,
    app: pathlib.Path,
    timeout: int,
    before_install: Callable[[], None] | None = None,
) -> None:
    """Verifies the application's signature and installs it. `before_install`
    is asked between the two, and what it raises installs nothing."""
    subprocess.run(
        ["codesign", "--verify", "--deep", "--strict", str(app)],
        check=True,
        stdin=subprocess.DEVNULL,
        timeout=timeout,
    )
    if before_install is not None:
        before_install()
    subprocess.run(
        device_command(
            "device",
            "install",
            "app",
            "--device",
            device,
            str(app),
            "--quiet",
            "--timeout",
            str(timeout),
        ),
        check=True,
        stdin=subprocess.DEVNULL,
        timeout=timeout + 30,
    )


def device_launch_environment(
    application: Application, settings: Mapping[str, str]
) -> dict[str, str]:
    """devicectl forwards each ``DEVICECTL_CHILD_`` variable to the app.

    Inherited settings of the application's families are cleared, because one
    would select a different guest.
    """
    cleared = tuple(f"DEVICECTL_CHILD_{prefix}" for prefix in application.setting_prefixes)
    environment = {
        name: value for name, value in os.environ.items() if not name.startswith(cleared)
    }
    for name, value in settings.items():
        environment[f"DEVICECTL_CHILD_{name}"] = value
    return environment


def stop_console(process: subprocess.Popen[bytes]) -> None:
    if process.poll() is not None:
        return
    process.send_signal(signal.SIGINT)
    try:
        process.wait(timeout=30)
    except subprocess.TimeoutExpired:
        process.terminate()
        process.wait(timeout=10)


def runtime_result(application: Application, transcript: str) -> int | None:
    results = application.runtime_result.findall(transcript)
    return int(results[-1]) if results else None


def launch_command(
    device: str,
    application: Application,
    *,
    start_stopped: bool = False,
    arguments: tuple[str, ...] = (),
) -> list[str]:
    """The devicectl command that launches the application with its console held.

    ``arguments`` are the application's own command-line arguments; devicectl
    takes them only after ``--``, and reads them as its own options before it.
    """
    return device_command(
        "device",
        "process",
        "launch",
        "--device",
        device,
        "--console",
        "--terminate-existing",
        *(["--start-stopped"] if start_stopped else []),
        application.bundle_id,
        *(["--", *arguments] if arguments else []),
    )


class Console:
    """The console of a launched application, held until the block ends.

    ``devicectl device process launch --console`` stays attached for as long
    as the application runs and writes what it prints to ``log``; leaving the
    block interrupts it. ``start_stopped`` launches it stopped, for a debugger
    to attach to before it runs (tests/integration/support/ios_jit_debugger.py).

    Runners parse the in-memory original. The held file (aot_start.Capture)
    contains filtered evidence. ``mark`` pins its boot prefix, and ``lost``
    detects changes to the evidence. ``final`` returns the original transcript
    and the evidence verdict.
    """

    def __init__(
        self,
        device: str,
        application: Application,
        settings: Mapping[str, str],
        log: pathlib.Path,
        *,
        start_stopped: bool = False,
        redact: Redact | None = None,
        arguments: tuple[str, ...] = (),
    ) -> None:
        self.log = log
        self._redact = redact if redact is not None else device_redactor(device)
        self._command = launch_command(
            device, application, start_stopped=start_stopped, arguments=arguments
        )
        self._environment = device_launch_environment(application, settings)
        self._capture: aot_start.Capture | None = None
        self._output: DeviceLog | None = None
        self._process: subprocess.Popen[bytes] | None = None
        self._final: tuple[str, str | None] | None = None
        self._booted = ""

    def __enter__(self) -> "Console":
        self._capture = aot_start.Capture(self.log)
        self._output = DeviceLog(self._capture.file, self._redact, retain=True)
        try:
            self._process = self._output.start(self._command, env=self._environment)
        except BaseException:
            self._capture.finish()
            raise
        return self

    def detach(self) -> None:
        """Ends devicectl without interrupting it, which would end the
        application."""
        assert self._process is not None
        if self._process.poll() is None:
            self._process.kill()
            self._process.wait(10)

    def __exit__(self, *_exception: object) -> None:
        assert self._capture is not None and self._process is not None
        assert self._output is not None
        try:
            stop_console(self._process)
            self._output.finish()
        finally:
            _, lost = self._capture.finish()
            self._final = self._output.transcript(), lost

    def transcript(self) -> str:
        assert self._capture is not None
        if self._final is not None:
            return self._final[0]
        assert self._output is not None
        return self._output.transcript(self._capture.read)

    def size(self) -> int:
        assert self._output is not None
        return self._output.size()

    def mark(self) -> None:
        """What the run has judged so far must stay the console's start."""
        assert self._capture is not None
        assert self._output is not None
        if self._final is None:
            self._booted = self._output.transcript(self._capture.mark)

    def booted(self) -> str:
        """The console as it was when the run marked it (the boot it waited for)."""
        assert self._capture is not None
        return self._booted

    def lost(self) -> str | None:
        """Why the console file no longer holds what the launch wrote, if it does not."""
        assert self._capture is not None
        return self._final[1] if self._final is not None else self._capture.lost()

    def final(self) -> tuple[str, str | None]:
        """The transcript and the verdict of `lost`, once the block has ended."""
        assert self._final is not None
        return self._final

    def running(self) -> bool:
        assert self._process is not None and self._output is not None
        if self._process.poll() is None:
            return True
        self._output.finish()
        return False

    def exit_status(self, timeout: float) -> int | None:
        """The launch's exit status, if it ends by itself within ``timeout``."""
        assert self._process is not None
        try:
            return self._process.wait(timeout)
        except subprocess.TimeoutExpired:
            return None


def run_device_console(
    device: str,
    application: Application,
    settings: Mapping[str, str],
    log: pathlib.Path,
    *,
    timeout: int,
    stall_timeout: int,
    label: str,
    finished: Callable[[str], bool] | None = None,
    redact: Redact | None = None,
    ended: Callable[[int], None] | None = None,
) -> str:
    """Launch the application and hold its console until the run ends.

    The run ends at the application's own runtime-result line or when
    ``finished`` accepts the transcript. The wait is bounded by an overall
    deadline and by a stall deadline that only a growing console resets.

    With ``ended``, the launch then gets ``LAUNCH_END_SECONDS`` to end by
    itself, ``ended`` is told the exit status of one that did, and the
    transcript is the whole console.
    """
    console = Console(device, application, settings, log, redact=redact)
    started = time.monotonic()
    deadline = started + timeout
    stall_deadline = started + stall_timeout
    next_update = started + PROGRESS_INTERVAL_SECONDS
    observed = 0
    with console:
        while True:
            transcript = console.transcript()
            result = application.runtime_result
            if result.search(transcript) is not None or (
                finished is not None and finished(transcript)
            ):
                if ended is None:
                    return transcript
                status = console.exit_status(LAUNCH_END_SECONDS)
                break
            if not console.running():
                if ended is None:
                    return console.transcript()
                status = console.exit_status(0)
                break
            now = time.monotonic()
            size = console.size()
            if size > observed:
                observed = size
                stall_deadline = now + stall_timeout
            if now >= deadline:
                raise DeviceError(f"{label} exceeded {timeout} seconds; see {log}")
            if now >= stall_deadline:
                raise DeviceError(
                    f"the console of {label} stopped growing for {stall_timeout} seconds; see {log}"
                )
            if now >= next_update:
                print(
                    f"{label} is running; console_bytes={size}",
                    flush=True,
                )
                next_update = now + PROGRESS_INTERVAL_SECONDS
            time.sleep(1.0)
    if status is not None:
        ended(status)
    return console.final()[0]
