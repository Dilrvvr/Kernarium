# SPDX-License-Identifier: GPL-2.0-or-later
"""The guest, the phone stand-in and the boots of the biometric runner.

`Guest` is one booted Android reached through adb: shell commands, the probe application's commands and state, the
lock screen and the interface. `ResponderHandle` is the phone stand-in (responder.py) as a process the runner drives
through its control socket. `Session` boots the release with a product SKU, installs the probe, connects the responder
once boot has completed, and stops everything it started. The runner's stages (biometric_stages.py) use only these.

Every wait has a deadline. The guest's launcher and the responder are stopped through their own processes on any exit.
A launcher that ends by SIGILL, or a host or guest log that reports an illegal instruction, is a `SigillFound`: the run
ends there.
"""

from __future__ import annotations

import argparse
import contextlib
import importlib.util
import os
import pathlib
import re
import shlex
import signal
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable
from dataclasses import dataclass, field

# Standalone runners must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True
HERE = pathlib.Path(__file__).resolve().parent
REPOSITORY = HERE.parents[4]
sys.path.insert(0, str(HERE))
import biometric_parsers as parsers  # noqa: E402
import biometric_wire as wire  # noqa: E402
import responder as responder_module  # noqa: E402

PROBE_PACKAGE = "org.example.andarium.biometricprobe"
PROBE_ACTIVITY = f"{PROBE_PACKAGE}/.BiometricActivity"
PROBE_FOCUS = f"{PROBE_PACKAGE}/{PROBE_PACKAGE}.BiometricActivity"
PROBE_ACTION = f"{PROBE_PACKAGE}.COMMAND"
CALLER_CLASS = f"{PROBE_PACKAGE}.CallerProbe"
SHELL_APK = "/data/local/tmp/andarium-biometric-probe.apk"

SKUS = ("none", "haptics", "biometric", "haptics_biometric")
SENSOR_SKUS = ("biometric", "haptics_biometric")
SKU_ARGUMENT = "androidboot.product.hardware.sku="
FORWARD = re.compile(r"vsock forward (\S+):(\d+) -> guest port (\d+)")

FORWARD_SECONDS = 60
COMMAND_SECONDS = 120
PROBE_SECONDS = 30
SETTLE_SECONDS = 20
UI_DUMP_SECONDS = 60
UI_DUMP_PATH = "/data/local/tmp/andarium-biometric-ui.xml"
KEYGUARD_SECONDS = 60
RESPONDER_START_SECONDS = 20
PIN_SETTLE_SECONDS = 1.5


class Blocked(Exception):
    """A stage that cannot run: a prerequisite is missing (a SKU, a responder, a baseline, a readable log)."""


class SigillFound(parsers.Failure):
    """An illegal instruction was reported: the run ends here (a guest SIGILL is a correctness blocker)."""


def load_boot_android():
    """tools/boot_android.py, the launcher's own start-up logic (the Bluetooth runner loads it the same way)."""
    spec = importlib.util.spec_from_file_location(
        "boot_android", REPOSITORY / "tools" / "boot_android.py"
    )
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# ---- The guest.


@dataclass
class PromptOutcome:
    """What one BiometricPrompt command did, from the events of its id, in order."""

    events: list[dict]

    def kinds(self) -> list[str]:
        return [str(event.get("k")) for event in self.events]

    def first(self, kind: str) -> dict | None:
        return next((event for event in self.events if event.get("k") == kind), None)

    @property
    def outcome(self) -> str:
        """succeeded, error, not-started or open (no terminal event yet)."""
        if self.first("promptNotStarted"):
            return "not-started"
        done = self.first("promptDone")
        return str(done.get("outcome")) if done else "open"

    @property
    def error_code(self) -> int | None:
        event = self.first("onAuthenticationError")
        return int(event["code"]) if event and "code" in event else None

    @property
    def failed_scans(self) -> int:
        return len([event for event in self.events if event.get("k") == "onAuthenticationFailed"])

    @property
    def crypto(self) -> dict | None:
        event = self.first("cryptoResult")
        return parsers.result_of(event) if event else None

    @property
    def after(self) -> list[dict]:
        return [parsers.result_of(event) for event in self.events if event.get("k") == "usekey"]

    def time_of(self, kind: str) -> int | None:
        event = self.first(kind)
        return int(event["t"]) if event and "t" in event else None


class Guest:
    """A booted Android: adb, the probe application and the lock screen."""

    def __init__(
        self,
        adb: str,
        serial: str,
        process: subprocess.Popen | None,
        log: pathlib.Path | None,
        forward_port: int,
        sku: str,
    ) -> None:
        self.adb = adb
        self.serial = serial
        self.process = process
        self.log = log
        self.forward_port = forward_port
        self.sku = sku
        self.launched_at = time.monotonic()
        self.adb_at: float | None = None
        self.booted_at: float | None = None
        self.sequence = 0
        self._host_log_offset = 0

    # -- adb
    def adb_run(
        self, *arguments: str, timeout: float = COMMAND_SECONDS
    ) -> subprocess.CompletedProcess:
        return subprocess.run(
            [self.adb, "-s", self.serial, *arguments],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=timeout,
            check=False,
        )

    def shell(self, command: str, timeout: float = COMMAND_SECONDS) -> str:
        result = self.adb_run("shell", command, timeout=timeout)
        if result.returncode != 0:
            raise parsers.Failure(
                f"'{command}' exited {result.returncode}: {result.stdout.strip()[-500:]}"
            )
        return result.stdout

    def try_shell(self, command: str, timeout: float = COMMAND_SECONDS) -> str:
        """The output of a command whose exit status does not matter (a probe for something that may be absent)."""
        return self.adb_run("shell", command, timeout=timeout).stdout

    def alive(self) -> None:
        """The guest's launcher is running and its log says nothing of an illegal instruction."""
        if self.process is not None:
            status = self.process.poll()
            if status is not None:
                if status == -signal.SIGILL:
                    raise SigillFound("the launcher died of SIGILL")
                tail = self.log.read_text(errors="replace")[-3000:] if self.log else ""
                raise parsers.Failure(f"the guest exited with status {status}:\n{tail}")
        self.scan_host_log()

    def scan_host_log(self) -> None:
        """The part of the launcher's log written since the last look, for an illegal instruction."""
        if self.log is None or not self.log.exists():
            return
        with self.log.open("rb") as stream:
            stream.seek(self._host_log_offset)
            data = stream.read()
            self._host_log_offset += len(data)
        found = parsers.sigill_lines(data.decode(errors="replace"))
        if found:
            raise SigillFound(f"the host log reports an illegal instruction: {found[0]}")

    # -- the probe application
    def broadcast(self, cmd: str, **extras: object) -> str:
        """Sends one command to the probe application with a fresh id, which comes back on the events it produces."""
        self.sequence += 1
        command_id = f"c{self.sequence}"
        arguments = [
            "am",
            "broadcast",
            "-a",
            PROBE_ACTION,
            "-p",
            PROBE_PACKAGE,
            "--es",
            "cmd",
            cmd,
            "--es",
            "id",
            command_id,
        ]
        for name, value in extras.items():
            if value is None:
                continue
            if isinstance(value, bool):
                flag, text = "--ez", "true" if value else "false"
            elif isinstance(value, int):
                flag, text = "--ei", str(value)
            else:
                flag, text = "--es", str(value)
            arguments += [flag, name, text]
        self.shell(" ".join(shlex.quote(item) for item in arguments))
        return command_id

    def state(self) -> dict:
        """Asks the probe application to write its state and reads it once its nonce comes back."""
        nonce = f"n{time.monotonic_ns()}"
        self.shell(
            " ".join(
                shlex.quote(item)
                for item in (
                    "am",
                    "broadcast",
                    "-a",
                    PROBE_ACTION,
                    "-p",
                    PROBE_PACKAGE,
                    "--es",
                    "cmd",
                    "dump",
                    "--es",
                    "nonce",
                    nonce,
                )
            )
        )
        deadline = time.monotonic() + PROBE_SECONDS
        asked = time.monotonic()
        text = ""
        while time.monotonic() < deadline:
            result = self.adb_run("exec-out", f"run-as {PROBE_PACKAGE} cat files/state.json")
            text = result.stdout
            if result.returncode == 0 and f'"nonce":"{nonce}"' in text.replace(" ", ""):
                return parsers.parse_probe_state(text)
            if time.monotonic() - asked > 4:
                # The activity is recreated when the system changes its resources, which unregisters its receivers:
                # a command that arrived then is asked again.
                self.shell(
                    f"am broadcast -a {PROBE_ACTION} -p {PROBE_PACKAGE} --es cmd dump --es nonce {nonce}"
                )
                asked = time.monotonic()
            time.sleep(0.3)
        raise parsers.Failure(
            f"the probe wrote no state with its nonce in {PROBE_SECONDS} s: {text[:200]!r}"
        )

    def events(self, command_id: str) -> list[dict]:
        return [event for event in self.state()["events"] if event.get("id") == command_id]

    def wait_for(
        self,
        command_id: str,
        description: str,
        seconds: float,
        done: Callable[[list[dict]], bool],
    ) -> list[dict]:
        """The events of a command once `done` of them is true; the failure names the kinds that did come."""
        deadline = time.monotonic() + seconds
        while True:
            self.alive()
            events = self.events(command_id)
            if done(events):
                return events
            if time.monotonic() > deadline:
                kinds = ", ".join(str(event.get("k")) for event in events) or "none"
                raise parsers.Failure(
                    f"{description}: not done after {seconds:.0f} s (events: {kinds})"
                )
            time.sleep(0.5)

    def command(self, cmd: str, kind: str, wait: float = PROBE_SECONDS, **extras: object) -> dict:
        """One command whose answer is a single event of kind `kind`, waited for `wait` seconds; the event. The
        extras are the command's own (a key's `seconds` is one of them)."""
        command_id = self.broadcast(cmd, **extras)
        events = self.wait_for(
            command_id,
            f"the probe's {cmd}",
            wait,
            lambda found: any(event.get("k") == kind for event in found),
        )
        return next(event for event in events if event.get("k") == kind)

    def make_key(self, alias: str, algo: str, auth: str, seconds: int = 0) -> dict:
        event = self.command(
            "makekey", "makekey", alias=alias, algo=algo, auth=auth, seconds=seconds
        )
        return parsers.result_of(event)

    def use_key(self, alias: str, op: str, store: bool = False) -> dict:
        event = self.command("usekey", "usekey", alias=alias, op=op, store=store)
        return parsers.result_of(event)

    def list_keys(self, aliases: list[str]) -> dict[str, dict]:
        event = self.command("listkeys", "listkeys", aliases=",".join(aliases))
        return {str(item.get("alias")): item for item in event.get("keys", [])}

    def availability(self) -> dict:
        return parsers.result_of(self.command("availability", "availability"))

    def prompt(
        self,
        alias: str | None,
        op: str = "decrypt",
        auth: str = "biometric",
        *,
        nocrypto: bool = False,
        store: bool = False,
        delay_ms: int = 0,
        after: list[str] | None = None,
        cancel_ms: int = 0,
        pin: str | None = None,
        seconds: float = 90,
        wait: bool = True,
    ) -> PromptOutcome | str:
        """Starts BiometricPrompt.authenticate in the probe. With `wait`, returns what happened once the prompt is done
        (and its crypto operation, and the keys of `after`); without, the command id, to wait for later. `pin` is typed
        into the sheet's credential view when it shows one."""
        command_id = self.broadcast(
            "prompt",
            alias=alias,
            op=op,
            auth=auth,
            nocrypto=nocrypto,
            store=store,
            delay_ms=delay_ms,
            after=",".join(after) if after else None,
            cancel_ms=cancel_ms,
        )
        if pin is not None:
            self.wait_for(command_id, "the prompt starting", PROBE_SECONDS, started)
            self.type_pin_when_asked(pin)
        if not wait:
            return command_id
        return self.finish_prompt(command_id, seconds, bool(alias) and not nocrypto, after or [])

    def finish_prompt(
        self, command_id: str, seconds: float, with_crypto: bool, after: list[str]
    ) -> PromptOutcome:
        def finished(events: list[dict]) -> bool:
            outcome = PromptOutcome(events)
            if outcome.outcome == "open":
                return False
            if outcome.outcome == "succeeded":
                if with_crypto and outcome.crypto is None:
                    return False
                if len(outcome.after) < len(after):
                    return False
            return True

        return PromptOutcome(self.wait_for(command_id, "the prompt finishing", seconds, finished))

    # -- the screen, the keyguard and the interface
    def key(self, name: str) -> None:
        self.shell(f"input keyevent {name}")

    def tap(self, x: int, y: int) -> None:
        self.shell(f"input tap {x} {y}")

    def keyguard(self) -> parsers.Keyguard | None:
        return parsers.parse_keyguard(self.try_shell("dumpsys window policy", timeout=60))

    def wait_keyguard(self, showing: bool, seconds: float = KEYGUARD_SECONDS) -> float:
        """Seconds until the keyguard's showing flag is `showing`; the failure says what it read."""
        started = time.monotonic()
        last = "no reading"
        while time.monotonic() - started < seconds:
            self.alive()
            state = self.keyguard()
            if state is None:
                last = "the policy dump has no keyguard state"
            elif state.showing == showing:
                return time.monotonic() - started
            else:
                last = f"showing={state.showing}"
            time.sleep(0.5)
        raise parsers.Failure(
            f"the keyguard did not reach showing={showing} in {seconds:.0f} s: {last}"
        )

    def go_home(self) -> None:
        self.key("KEYCODE_HOME")
        time.sleep(1)

    def sleep_locked(self) -> None:
        """Home, then the power key: the screen is off and the keyguard is showing (it locks at once)."""
        self.go_home()
        self.key("KEYCODE_POWER")
        time.sleep(2)
        self.wait_keyguard(True, 30)

    def wake(self) -> None:
        self.key("KEYCODE_WAKEUP")

    def lock(self) -> None:
        """The screen off and on with the keyguard showing and nothing to open it."""
        self.sleep_locked()
        self.wake()

    def unlock_with_pin(self, pin: str) -> float:
        """Brings up the bouncer, types the PIN and waits for the keyguard to go; the seconds from the typing to the
        keyguard's end (the `input` commands' own start-up is part of it)."""
        state = self.keyguard()
        if state is not None and not state.showing:
            return 0.0
        self.key("KEYCODE_WAKEUP")
        self.shell("wm dismiss-keyguard")
        time.sleep(PIN_SETTLE_SECONDS)
        started = time.monotonic()
        self.shell(f"input text {pin}")
        self.key("KEYCODE_ENTER")
        self.wait_keyguard(False, 30)
        return time.monotonic() - started

    def ui(self) -> list[parsers.UiNode]:
        return parsers.parse_ui_dump(
            self.try_shell(
                f"rm -f {UI_DUMP_PATH}; uiautomator dump {UI_DUMP_PATH} 2>&1; cat {UI_DUMP_PATH} 2>/dev/null; "
                f"rm -f {UI_DUMP_PATH}",
                timeout=UI_DUMP_SECONDS,
            )
        )

    def type_pin_when_asked(self, pin: str, seconds: float = 30) -> None:
        """Types the PIN into the first PIN entry the interface shows (the prompt's credential view)."""
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            self.alive()
            try:
                entry = parsers.pin_entry(self.ui())
            except parsers.Failure:
                entry = None
            if entry is not None:
                time.sleep(PIN_SETTLE_SECONDS)
                self.shell(f"input text {pin}")
                self.key("KEYCODE_ENTER")
                return
            time.sleep(1)
        raise parsers.Failure(f"no PIN entry showed in {seconds:.0f} s")

    def focus(self) -> str | None:
        return parsers.parse_focus(self.try_shell("dumpsys window", timeout=60))

    def foreground_probe(self) -> None:
        self.shell(f"am start -n {PROBE_ACTIVITY}")
        deadline = time.monotonic() + PROBE_SECONDS
        while time.monotonic() < deadline:
            self.alive()
            if self.focus() == PROBE_FOCUS:
                return
            time.sleep(1)
        raise parsers.Failure(f"the probe did not take the focus (it is {self.focus()})")

    # -- logs and the caller probes
    def logcat(self) -> str:
        return self.try_shell("logcat -d -b all", timeout=180)

    def kernel_log(self) -> str | None:
        """The guest kernel's log, from whichever of dmesg and the kernel buffer the shell may read, or None."""
        for command in ("dmesg", "logcat -d -b kernel"):
            result = self.adb_run("shell", command, timeout=120)
            if (
                result.returncode == 0
                and result.stdout.strip()
                and "denied" not in result.stdout[:200]
            ):
                return result.stdout
        return None

    def processes(self) -> set[str]:
        return parsers.process_names(self.try_shell("ps -A -o NAME", timeout=60))

    def shell_callers(self, apk: pathlib.Path) -> dict:
        """The caller probe as the shell uid: the APK on the guest, CallerProbe run through app_process."""
        pushed = self.adb_run("push", str(apk), SHELL_APK, timeout=COMMAND_SECONDS)
        if pushed.returncode != 0:
            raise parsers.Failure(f"pushing the probe failed: {pushed.stdout.strip()[-300:]}")
        try:
            self.shell(f"chmod 444 {SHELL_APK}")
            output = self.try_shell(
                f"CLASSPATH={SHELL_APK} app_process /system/bin {CALLER_CLASS} 2>&1", timeout=120
            )
        finally:
            self.try_shell(f"rm -f {SHELL_APK}", timeout=30)
        return parsers.parse_caller_probe(output)

    def app_callers(self) -> dict:
        """The caller probe in the probe application's uid (the `callers` command)."""
        event = self.command("callers", "callers")
        return parsers.check_caller_probe(parsers.result_of(event))


def started(events: list[dict]) -> bool:
    return any(event.get("k") in ("promptStart", "promptNotStarted") for event in events)


# ---- The phone stand-in as a process.


class ResponderHandle:
    """responder.py as a child process, driven through its control socket. The socket lives in a short private
    directory (a Unix socket path has a small limit) and the log and the secret in the run's own directory."""

    def __init__(self, private: pathlib.Path, python: str = sys.executable) -> None:
        self.private = private
        self.python = python
        self.process: subprocess.Popen | None = None
        self.directory: pathlib.Path | None = None
        self.client: responder_module.ControlClient | None = None
        self.log_path = private / "responder-log.jsonl"
        self.output_path = private / "responder-output.txt"

    def start(self) -> None:
        self.directory = pathlib.Path(tempfile.mkdtemp(prefix="bio", dir="/tmp"))
        socket_path = self.directory / "c.sock"
        output = self.output_path.open("wb")
        self.process = subprocess.Popen(
            [
                self.python,
                "-B",
                str(HERE / "responder.py"),
                "--control",
                str(socket_path),
                "--log",
                str(self.log_path),
                "--secret-file",
                str(self.private / "responder-secret"),
                "--bound",
                "21600",
            ],
            stdin=subprocess.DEVNULL,
            stdout=output,
            stderr=subprocess.STDOUT,
            start_new_session=True,
        )
        output.close()
        self.client = responder_module.ControlClient(socket_path, timeout=60)
        deadline = time.monotonic() + RESPONDER_START_SECONDS
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                raise parsers.Failure(
                    f"the responder exited with status {self.process.returncode}: "
                    f"{self.output_path.read_text(errors='replace')[-500:]}"
                )
            if socket_path.exists():
                with contextlib.suppress(responder_module.ControlError, OSError):
                    self.client.status()
                    return
            time.sleep(0.2)
        raise parsers.Failure(
            f"the responder's control socket did not answer in {RESPONDER_START_SECONDS} s"
        )

    def call(self, command: str, timeout: float | None = None, **arguments: object) -> dict:
        assert self.client is not None
        return self.client.call(command, timeout=timeout, **arguments)

    def status(self) -> dict:
        assert self.client is not None
        return self.client.status()

    def log(self, since: int = 0) -> list[dict]:
        assert self.client is not None
        return self.client.log(since)

    def mark(self) -> int:
        """The length of the log now: the `since` of the events a step produces."""
        return len(self.log())

    def events(self, since: int, event: str | None = None, **match: object) -> list[dict]:
        return [
            entry
            for entry in self.log(since)
            if (event is None or entry.get("ev") == event)
            and all(entry.get(name) == value for name, value in match.items())
        ]

    def scenario(
        self,
        default: object = "match",
        enrol: object = None,
        auth: object = None,
        queue: list[object] | None = None,
    ) -> None:
        arguments: dict[str, object] = {"default": default, "queue": queue or []}
        if enrol is not None:
            arguments["enrol"] = enrol
        if auth is not None:
            arguments["auth"] = auth
        self.call("scenario", **arguments)

    def connect(self, port: int, seconds: float) -> float:
        """Connects to the launcher's forward until the sensor says HELLO and READY is answered; a forward that closes
        at once (the guest does not listen yet) is tried again. The seconds it took; a Failure past the deadline."""
        started = time.monotonic()
        last = "no attempt"
        while time.monotonic() - started < seconds:
            try:
                reply = self.call("connect", timeout=40, port=port, seconds=20)
            except responder_module.ControlError as problem:
                last = str(problem)
            else:
                if reply.get("ready"):
                    return time.monotonic() - started
                last = str(reply.get("error"))
                if reply.get("ended") not in (None, "closed-before-hello", "no-hello"):
                    raise parsers.Failure(f"the link to the sensor ended: {last}")
            time.sleep(1.0)
        raise parsers.Failure(f"the sensor did not answer the responder in {seconds:.0f} s: {last}")

    def attempt(self, port: int) -> dict:
        """One connect attempt, as the responder reports it."""
        try:
            return self.call("connect", timeout=40, port=port, seconds=10)
        except responder_module.ControlError as problem:
            return {"ready": False, "ended": None, "error": str(problem)}

    def stop(self) -> None:
        process = self.process
        if process is None:
            return
        if process.poll() is None:
            with contextlib.suppress(responder_module.ControlError, OSError):
                self.call("stop", timeout=10)
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=10)
        if self.directory is not None:
            with contextlib.suppress(OSError):
                for item in self.directory.iterdir():
                    item.unlink()
                self.directory.rmdir()
        self.process = None


# ---- Boots.


@dataclass
class BootRecord:
    name: str
    sku: str
    adb_seconds: float
    boot_completed_seconds: float
    keyguard_seconds: float | None = None
    responder_seconds: float | None = None
    notes: list[str] = field(default_factory=list)


def vsock_forward_port(log: pathlib.Path, process: subprocess.Popen, guest_port: int) -> int:
    """The host port the launcher chose for the forward to a guest vsock port."""
    deadline = time.monotonic() + FORWARD_SECONDS
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise parsers.Failure(
                f"the guest exited with status {process.returncode}:\n"
                + log.read_text(errors="replace")[-3000:]
            )
        for _, port, found in FORWARD.findall(log.read_text(errors="replace")):
            if int(found) == guest_port:
                return int(port)
        time.sleep(0.2)
    raise parsers.Failure(f"the launcher reported no vsock forward to guest port {guest_port}")


def launcher_command(
    options: argparse.Namespace,
    boot_android,
    release: pathlib.Path,
    instance: pathlib.Path,
    sku: str,
) -> tuple[list[str], object]:
    """The launcher's command line for one boot, and the release's identity: boot_android's own, then the sensor's
    forward and, for a SKU but `none`, the SKU argument the guest's kernel command line takes."""
    arguments = [
        "--release",
        str(release),
        "--instance",
        str(instance),
        "--adb-port",
        str(options.adb_port),
        "--cpus",
        str(options.cpus),
        "--memory",
        options.memory,
        "--display",
        "offscreen",
        "--audio-output",
        options.audio_output,
        "--engine",
        options.engine,
    ]
    if options.emulator:
        arguments += ["--emulator", str(options.emulator)]
    boot_options = boot_android.parse_arguments(arguments)
    emulator = boot_android.resolve_executable(boot_options.emulator)
    release_dir = boot_android.release_path(boot_options.release)
    identity = boot_android.android_instance.read_release(release_dir)
    decision = boot_android.plan_start(boot_options, identity, instance)
    boot_android.android_instance.apply(instance, identity, decision)
    command = [
        *boot_android.emulator_command(
            boot_options,
            release_dir,
            instance / boot_android.android_instance.DATA_DISK,
            emulator,
            boot_android.data_capacity(boot_options, identity),
        ),
        f"--vsock-forward=127.0.0.1:0-{wire.PORT}",
        *([f"{SKU_ARGUMENT}{sku}"] if sku != "none" else []),
    ]
    return command, identity


class Session:
    """The boots of one run: the instance, the guest, the responder and the logs read from them."""

    def __init__(self, options: argparse.Namespace, adb: str, private: pathlib.Path) -> None:
        self.options = options
        self.adb = adb
        self.private = private
        self.instance = options.instance or private / "instance"
        self.guest: Guest | None = None
        self.responder: ResponderHandle | None = None
        self.boot_android = None
        self.identity = None
        self.boots: list[BootRecord] = []
        self.count = 0
        self.launcher_logs: list[pathlib.Path] = []
        self.sku = "none"
        self.connected = False
        self.log_notes: list[str] = []
        self.log_scans = 0

    @property
    def g(self) -> Guest:
        if self.guest is None:
            raise Blocked("no guest is running")
        return self.guest

    @property
    def r(self) -> ResponderHandle:
        if self.responder is None or self.responder.process is None:
            raise Blocked("no responder is running (the run was started without one)")
        return self.responder

    def need_sensor(self) -> None:
        if self.sku not in SENSOR_SKUS:
            raise Blocked(f"the SKU {self.sku} has no sensor (use biometric or haptics_biometric)")

    # -- boot and stop
    def boot(
        self,
        sku: str,
        *,
        connect: bool,
        keyguard: bool = False,
        probe: bool = True,
        name: str | None = None,
    ) -> BootRecord:
        """Boots the release on the run's instance with `sku`; with `connect` the responder connects once boot has
        completed. `keyguard` also times the lock screen."""
        self.stop_guest()
        self.count += 1
        label = name or f"boot{self.count}"
        if self.boot_android is None:
            self.boot_android = load_boot_android()
        boot_android = self.boot_android
        self.instance.mkdir(parents=True, exist_ok=True)
        release = pathlib.Path(self.options.release)
        command, identity = launcher_command(
            self.options, boot_android, release, self.instance, sku
        )
        self.identity = identity
        log = self.private / f"{label}-launcher.log"
        self.launcher_logs.append(log)
        with log.open("wb") as stream:
            process = subprocess.Popen(
                command,
                stdin=subprocess.DEVNULL,
                stdout=stream,
                stderr=stream,
                start_new_session=True,
                env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1"},
            )
        serial = f"127.0.0.1:{self.options.adb_port}"
        launched = time.monotonic()
        try:
            guest = Guest(
                self.adb, serial, process, log, vsock_forward_port(log, process, wire.PORT), sku
            )
            guest.launched_at = launched
            boot_android.wait_for_adb(self.adb, serial, process, self.options.boot_timeout)
            guest.adb_at = time.monotonic()
            if not boot_android.wait_for_boot_completed(
                self.adb, serial, process, self.options.boot_timeout
            ):
                guest.alive()
                raise parsers.Failure("Android did not reach sys.boot_completed")
            guest.booted_at = time.monotonic()
            boot_android.android_instance.booted(self.instance, identity)
            if not self.options.instance and not (self.instance / ".provisioned").exists():
                boot_android.provision_guest(self.adb, serial)
                (self.instance / ".provisioned").write_text("1\n")
        except BaseException:
            boot_android.disconnect_adb(self.adb, serial)
            boot_android.stop_guest(process)
            raise
        self.guest = guest
        self.sku = sku
        self.connected = False
        record = BootRecord(label, sku, guest.adb_at - launched, guest.booted_at - launched)
        self.boots.append(record)
        if keyguard:
            record.keyguard_seconds = self.time_keyguard(guest, launched, record)
        if probe:
            self.install_probe(guest)
        if connect:
            self.connect_responder(record)
        return record

    def time_keyguard(self, guest: Guest, launched: float, record: BootRecord) -> float | None:
        """Seconds from the launch to the first reading that says the keyguard is showing."""
        limit = launched + float(self.options.keyguard_cap)
        while time.monotonic() < limit:
            guest.alive()
            state = guest.keyguard()
            if state is not None and state.showing:
                return time.monotonic() - launched
            if state is None:
                record.notes.append("the policy dump has no keyguard state")
                return None
            time.sleep(1.0)
        record.notes.append(f"no keyguard within {self.options.keyguard_cap:.0f} s of the launch")
        return None

    def install_probe(self, guest: Guest) -> None:
        apk = self.options.probe_apk
        result = guest.adb_run("install", "-r", str(apk), timeout=COMMAND_SECONDS)
        if result.returncode != 0 or "Success" not in result.stdout:
            raise parsers.Failure(f"installing the probe failed: {result.stdout.strip()[-300:]}")
        guest.shell("svc power stayon true")
        guest.shell("input keyevent KEYCODE_WAKEUP")
        guest.shell(f"am start -n {PROBE_ACTIVITY}")
        deadline = time.monotonic() + PROBE_SECONDS
        while time.monotonic() < deadline:
            guest.alive()
            if guest.focus() == PROBE_FOCUS:
                break
            time.sleep(1)
        # The system recreates the activity a few times while the guest settles after boot.
        time.sleep(self.options.settle)
        guest.shell(f"am start -n {PROBE_ACTIVITY}")

    def start_responder(self) -> ResponderHandle:
        if self.responder is None:
            self.responder = ResponderHandle(self.private)
        if self.responder.process is None:
            self.responder.start()
        return self.responder

    def connect_responder(self, record: BootRecord | None = None) -> float:
        if not self.options.responder:
            raise Blocked("the run has no responder (--no-responder)")
        self.need_sensor()
        responder = self.start_responder()
        seconds = responder.connect(self.g.forward_port, self.options.connect_seconds)
        self.connected = True
        if record is not None:
            record.responder_seconds = seconds
        return seconds

    def ensure(self, sku: str, *, connect: bool, keyguard: bool = False) -> None:
        """The guest running with `sku` (and the responder connected when `connect` and the SKU has a sensor); boots when
        it is not."""
        wants = connect and sku in SENSOR_SKUS
        if wants and not self.options.responder:
            raise Blocked("the run has no responder (--no-responder)")
        if self.guest is None or self.sku != sku:
            self.boot(sku, connect=wants, keyguard=keyguard)
        elif wants and not self.connected:
            self.connect_responder()

    def reboot(self, *, connect: bool, keyguard: bool = False) -> BootRecord:
        """A cold restart on the same instance with the same SKU: the data disk keeps its state."""
        return self.boot(
            self.sku,
            connect=connect and self.options.responder and self.sku in SENSOR_SKUS,
            keyguard=keyguard,
        )

    def stop_guest(self) -> None:
        guest = self.guest
        if guest is None:
            return
        self.guest = None
        self.connected = False
        with contextlib.suppress(parsers.Failure, OSError, subprocess.SubprocessError):
            guest.scan_host_log()
        boot_android = self.boot_android
        if boot_android is not None and guest.process is not None:
            boot_android.disconnect_adb(self.adb, guest.serial)
            boot_android.stop_guest(guest.process)
        with contextlib.suppress(parsers.Failure, OSError):
            guest.scan_host_log()

    def stop(self) -> None:
        try:
            self.stop_guest()
        finally:
            if self.responder is not None:
                self.responder.stop()

    # -- the logs
    def scan_launcher_logs(self) -> list[str]:
        """The lines of every launcher log of the run that report an illegal instruction."""
        found: list[str] = []
        for log in self.launcher_logs:
            if log.exists():
                found += parsers.sigill_lines(log.read_text(errors="replace"))
        return found

    def collect_logs(self, label: str) -> list[str]:
        """Reads the guest's logs into the run's directory and returns the lines that report an illegal instruction;
        a log that cannot be read is noted (the sigill stage blocks on it)."""
        guest = self.guest
        found: list[str] = []
        if guest is None:
            return found
        self.log_scans += 1
        for name, reader in (("logcat", guest.logcat), ("kernel", guest.kernel_log)):
            try:
                text = reader()
            except (parsers.Failure, OSError, subprocess.SubprocessError) as problem:
                self.log_notes.append(f"{label}: {name} unreadable ({type(problem).__name__})")
                continue
            if text is None or not text.strip():
                self.log_notes.append(f"{label}: {name} unreadable or empty")
                continue
            (self.private / f"{label}-{name}.txt").write_text(text)
            found += parsers.sigill_lines(text)
        return found
