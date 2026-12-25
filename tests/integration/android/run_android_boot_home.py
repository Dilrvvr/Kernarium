#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Qualify the 32-bit zygote of an Android guest: it starts when a package needs the 32-bit ABI.

The release's routes p0007 and p0037 of android/lineage-24/patches start the secondary zygote of zygote64_32 when a
package needs the 32-bit ABI: no 32-bit zygote runs, and no 32-bit WebView relro process is forked, at a boot with no
such package; the first 32-bit application that is installed afterwards launches without a restart of Android, and a
boot with one installed starts the zygote.

The runner boots the release on a fresh data disk with the macOS launcher (tools/boot_android.py), without the
helper that skips the wizard, and reads what Android's own event log and `ps` say:

- the first boot: the boot completes once (one phase 1000, one user unlocking, in order), no zygote of the 32-bit ABI
  runs and init neither runs nor restarts it (sys.zygote_secondary.on_demand), and the log has no WebView relro error
  and no illegal instruction;
- a 32-bit application installed after that boot launches at once, with no restart of Android (the boot id and
  system_server are the same, the 32-bit zygote was not running before the install and runs after it), its second
  cold launch works, a 32-bit WebView works in a second 32-bit application, and an install, an uninstall and an
  install again work; the step fails when the 32-bit zygote already ran before the install; a launch five seconds
  after the install takes under two seconds, and a 64-bit application's cold start beside the late start does not
  wait for it (its process forks before the secondary zygote's preload ends);
- the boot after that, with the 32-bit package installed: the 32-bit zygote runs and the probe still reports;
- each of these starts from a boot with no 32-bit package and no 32-bit zygote: a 32-bit WebView in the first 32-bit
  application (the 32-bit relro file exists and is not empty, with no relro error, also when the launch raced the
  package preloader); an install while a 64-bit application cold-starts;
  two 32-bit applications installed back to back; a dual-ABI application installed with `--abi armeabi-v7a`; a
  foreground activity of the first 32-bit application with the USAP pool enabled; and, after a restart of the framework
  (`stop` and `start`, or the watchdog's restart where the shell may not stop it), a 32-bit launch with a package
  installed and a late install with none. The secondary zygote's restart restarts the primary (`onrestart restart
  zygote` on `zygote_secondary`), not the reverse, but init may start the secondary again with its class after a
  restart, so the 32-bit zygote may already run; the step then reports it and does not call the late start proven.

Every wait has a deadline. The guest's launcher is stopped through its own process on any exit, and the guest is
reached through the shared adb server, always named with `-s`. The 32-bit library needs `--clang` and `--lld`
(default: those on PATH).
usage: run_android_boot_home.py --emulator uml-darwin-android17 [--release DIR] [--engine gadgets|jit]
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import contextlib  # noqa: E402
import dataclasses
import importlib.util
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable

HERE = pathlib.Path(__file__).resolve().parent
REPOSITORY = HERE.parents[2]
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
sys.path.insert(0, str(HERE))
import slot_ports  # noqa: E402
from launcher_sample import sample_launcher  # noqa: E402

SPEC = importlib.util.spec_from_file_location(
    "run_android_getdents", HERE / "run_android_getdents.py"
)
assert SPEC is not None and SPEC.loader is not None
getdents = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = getdents  # dataclasses resolve their annotations through sys.modules
SPEC.loader.exec_module(getdents)
orient = getdents.orient
boot_android = orient.boot_android
probe = getdents.probe
import oldapp_probe_apk  # noqa: E402
import webview_probe_apk as webview  # noqa: E402

Failure = getdents.Failure
Report = getdents.Report

DEFAULT_ADB_PORT = 5591
SETTLE_SECONDS = 20
#: The package manager writes a user's package restrictions (the disabled wizard) up to 10 s after the change, and
#: an `adb reboot` does not flush it.
PACKAGE_WRITE_SECONDS = 15
#: The first launch of a 32-bit application at a boot with no 32-bit zygote includes the zygote's start; it must not
#: hang. The figure is reported, the limit only catches a hang.
LAUNCH_LIMIT_SECONDS = 30
#: A 64-bit application's cold start while a 32-bit package is installed and launched.
COLD_START_LIMIT_SECONDS = 30
#: A launch this long after the install finished finds the 32-bit zygote started and takes under two seconds.
SETTLED_AFTER_INSTALL_SECONDS = 5
SETTLED_LAUNCH_LIMIT_SECONDS = 2.0
#: A 64-bit application's cold start beside the late start of the 32-bit zygote does not wait for it: the start
#: forks before the secondary zygote's preload ends. That zygote writes `end preload` before it answers
#: system_server, so a start that waits for the late start (a lock held across it) forks after that line on any host,
#: however loaded. A cold start asked for after the preload ended, or one that forks just after it, is tried again
#: on a new boot.
LATE_START_ATTEMPTS = 3
#: How long the preload may take before the step calls it hung (system_server itself gives the start 100 s).
LATE_START_HANG_SECONDS = 180
#: A line of `logcat -v monotonic`: the stamp, the process, the tag (padded) and the message.
LOG_LINE = re.compile(r"^\s*(\d+\.\d+)\s+(\d+)\s+\d+\s+[VDIWEF]\s+([^:]*?)\s*:\s(.*)$")
#: The framework rereads the USAP pool setting at most once a minute.
USAP_PROPERTY = "persist.device_config.runtime_native.usap_pool_enabled"
USAP_REREAD_SECONDS = 65
FOREGROUND_ACTIVITY = "android.app.ListActivity"
SETTINGS_ACTIVITY = "com.android.settings/.Settings"
RELRO_FILE_32 = "/data/misc/shared_relro/libwebviewchromium32.relro"
#: How long the 32-bit relro file may take to appear after the late start of the 32-bit zygote.
RELRO_FILE_SECONDS = 30
#: A WebView relro error: the loader's own error lines of a relro process that could not make its file, or that
#: could not be started or heard from, and the update service's timeout.
RELRO_ERRORS = re.compile(
    r"WebViewLibraryLoader.*(can't create relro|failed to create relro|error starting relro|Cannot reach"
    r" WebViewUpdateService)|Timed out waiting for relro creation"
)
ILLEGAL = re.compile(r"SIGILL|illegal instruction", re.IGNORECASE)
PHASE_BOOT_COMPLETED = re.compile(r"SystemServiceManager.*Starting phase 1000")
PHASE_ERROR = re.compile(
    r"Next phase must be larger than previous|IllegalArgumentException.*[Pp]hase"
)


class Guest(getdents.Serial):
    """A guest of this runner: the launcher's process, its log and its adb serial."""

    def __init__(self, adb: str, serial: str, process: subprocess.Popen, log: pathlib.Path) -> None:
        super().__init__(adb, serial)
        self.process = process
        self.log = log

    def connect(self) -> None:
        """Connects the adb transport again: a guest that restarts in its own process drops the TCP transport."""
        try:
            subprocess.run(
                [self.adb, "connect", self.serial],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=10,
                check=False,
            )
        except subprocess.TimeoutExpired:
            pass

    def alive(self) -> None:
        if self.process.poll() is not None:
            raise Failure(
                f"the guest exited with status {self.process.returncode}:\n"
                + self.log.read_text(errors="replace")[-3000:]
            )

    def prop(self, name: str) -> str:
        return self.shell(f"getprop {name}").strip()

    def events(self) -> str:
        return self.shell("logcat -b events -d -v monotonic", timeout=90)

    def log_text(self) -> str:
        return self.shell("logcat -b main,system,crash -d -v monotonic", timeout=90)

    def processes(self) -> list[str]:
        return zygotes_of(self.shell("ps -A -o PID,PPID,NAME"))

    def boot_id(self) -> str:
        return self.shell("cat /proc/sys/kernel/random/boot_id").strip()


def zygotes_of(ps_text: str) -> list[str]:
    """The zygote processes in `ps -A -o PID,PPID,NAME` text: 'zygote64' is the 64-bit one, 'zygote' the secondary.
    Only init's children count; a fork of the 64-bit zygote carries its name until it renames itself."""
    rows = [line.split() for line in ps_text.splitlines()]
    return sorted(
        row[2]
        for row in rows
        if len(row) >= 3 and row[1] == "1" and row[2] in ("zygote", "zygote64")
    )


def start_guest(
    options: argparse.Namespace,
    adb: str,
    private: pathlib.Path,
    on_start: Callable[[subprocess.Popen, str], None] | None = None,
    spawning: Callable[[], contextlib.AbstractContextManager] = contextlib.nullcontext,
) -> Guest:
    """Boots the release on a fresh data disk (no helper skips the wizard) and waits for sys.boot_completed.

    A caller that stops the guest on a signal passes `spawning`, a context that holds the signal back, and
    `on_start`, which is told of the launcher's process inside it: no signal can then leave a process unknown."""
    private.mkdir(parents=True, exist_ok=True)
    instance = private / "instance"
    boot_options = boot_android.parse_arguments(
        [
            *(["--release", str(options.release)] if options.release else []),
            *(["--emulator", str(options.emulator)] if options.emulator else []),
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
            "null",
            "--engine",
            options.engine,
            *(["--root"] if getattr(options, "root", False) else []),
        ]
    )
    emulator = boot_android.resolve_executable(boot_options.emulator)
    release = boot_android.release_path(boot_options.release)
    identity = boot_android.android_instance.read_release(release)
    decision = boot_android.plan_start(boot_options, identity, instance)
    boot_android.android_instance.apply(instance, identity, decision)
    command = boot_android.emulator_command(
        boot_options,
        release,
        instance / boot_android.android_instance.DATA_DISK,
        emulator,
        boot_android.data_capacity(boot_options, identity),
    )
    log = private / "emulator.log"
    serial = f"127.0.0.1:{options.adb_port}"
    process = None
    try:
        with spawning(), log.open("wb") as stream:
            process = subprocess.Popen(
                command,
                stdin=subprocess.DEVNULL,
                stdout=stream,
                stderr=stream,
                start_new_session=True,
                env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1"},
            )
            if on_start is not None:
                on_start(process, serial)
        boot_android.wait_for_adb(adb, serial, process, options.boot_timeout)
        if not boot_android.wait_for_boot_completed(adb, serial, process, options.boot_timeout):
            raise Failure("Android did not reach sys.boot_completed")
        boot_android.android_instance.booted(instance, identity)
    except BaseException:
        if process is not None:
            boot_android.disconnect_adb(adb, serial)
            boot_android.stop_guest(process)
        raise
    return Guest(adb, serial, process, log)


def stop(guest: Guest) -> None:
    boot_android.disconnect_adb(guest.adb, guest.serial)
    boot_android.stop_guest(guest.process)


def reboot(guest: Guest, boot_timeout: int) -> None:
    """`adb reboot`: the launcher restarts the guest in its own process. Waits for a new kernel and sys.boot_completed."""
    old = guest.boot_id()
    guest.adb_run("reboot", timeout=30)
    deadline = time.monotonic() + boot_timeout
    while time.monotonic() < deadline:
        guest.alive()
        time.sleep(3)
        guest.connect()
        try:
            # An adb error text is not a boot id: the command's own exit status must be 0.
            reply = guest.adb_run("shell", "cat /proc/sys/kernel/random/boot_id", timeout=15)
            if (
                reply.returncode == 0
                and reply.stdout.strip() not in ("", old)
                and guest.adb_run("shell", "getprop sys.boot_completed", timeout=15).stdout.strip()
                == "1"
            ):
                time.sleep(SETTLE_SECONDS)
                return
        except subprocess.TimeoutExpired:
            continue
    sample_launcher(guest.process, guest.log.with_suffix(".sample.txt"))
    raise Failure("the guest did not boot again after `adb reboot`")


# ---- The checks.


def boot_completes_once(guest: Guest) -> str:
    """The boot completes once: one boot phase 1000, no phase error, and the user unlocks once after it starts; the log
    buffers still hold the boot (a probe's `logcat -c` comes later)."""
    text = guest.log_text()
    phases = [line for line in text.splitlines() if PHASE_BOOT_COMPLETED.search(line)]
    errors = [line.strip() for line in text.splitlines() if PHASE_ERROR.search(line)]
    events = guest.events()
    unlocking = re.findall(r"ssm_user_unlocking:\s*0\b", events)
    unlocked = re.findall(r"ssm_user_unlocked:\s*0\b", events)
    screens = re.findall(r"boot_progress_enable_screen", events)
    problems = []
    if len(phases) != 1:
        problems.append(f"{len(phases)} lines of boot phase 1000, not one")
    if errors:
        problems.append(f"boot phase errors: {errors[:2]}")
    if len(unlocking) != 1 or len(unlocked) != 1:
        problems.append(
            f"user 0 unlocking {len(unlocking)} times and unlocked {len(unlocked)} times, not once each"
        )
    if len(screens) != 1:
        problems.append(f"the screen was enabled {len(screens)} times, not once")
    if problems:
        raise Failure("; ".join(problems))
    return "boot phase 1000 once, the user unlocked once, the screen enabled once"


def no_secondary_zygote(guest: Guest) -> str:
    """No 32-bit zygote and no 32-bit WebView relro process at a boot with no 32-bit package."""
    problems = []
    if guest.prop("sys.zygote_secondary.on_demand") != "1":
        problems.append(
            "init does not hold the secondary zygote (sys.zygote_secondary.on_demand is not 1)"
        )
    state = guest.prop("init.svc.zygote_secondary")
    if state not in ("stopped", ""):
        problems.append(f"init.svc.zygote_secondary is {state}, not stopped")
    if guest.prop("sys.zygote_secondary.start") == "1":
        problems.append(
            "a start of the secondary zygote was requested (sys.zygote_secondary.start is 1)"
        )
    zygotes = guest.processes()
    if zygotes != ["zygote64"]:
        problems.append(f"the zygote processes are {zygotes}, not the 64-bit one alone")
    text = guest.log_text()
    errors = [line.strip() for line in text.splitlines() if RELRO_ERRORS.search(line)]
    if errors:
        problems.append(f"WebView relro errors: {errors[:3]}")
    if "WebViewLoader-armeabi" in text:
        problems.append("a 32-bit WebView relro process was started")
    illegal = [line.strip() for line in text.splitlines() if ILLEGAL.search(line)]
    if illegal:
        problems.append(f"illegal instruction lines: {illegal[:3]}")
    if problems:
        raise Failure("; ".join(problems))
    return "only zygote64 runs, init holds zygote_secondary stopped, no relro error, no illegal instruction"


def probe_launches(guest: Guest, apk: pathlib.Path) -> str:
    """The first 32-bit package is installed and launches without a restart of Android."""
    server = guest.shell("pidof system_server").strip()
    notes = [getdents.install(guest, apk), getdents.run_probe(guest)]
    if guest.shell("pidof system_server").strip() != server:
        raise Failure("system_server restarted")
    if guest.processes() != ["zygote", "zygote64"]:
        raise Failure(f"the 32-bit zygote is not running after the launch: {guest.processes()}")
    notes.append("the 32-bit zygote runs, system_server kept its pid")
    return "; ".join(notes)


def boot_with_package(guest: Guest, boot_timeout: int) -> str:
    """A boot with a 32-bit package installed starts the 32-bit zygote, and the probe still launches."""
    boot_android.provision_guest(
        guest.adb, guest.serial
    )  # the wizard is disabled for the boots that follow
    time.sleep(PACKAGE_WRITE_SECONDS)
    guest.shell("sync")
    reboot(guest, boot_timeout)
    zygotes = guest.processes()
    if zygotes != ["zygote", "zygote64"]:
        raise Failure(
            f"the zygote processes are {zygotes} at a boot with a 32-bit package installed"
        )
    return boot_completes_once(guest) + "; " + getdents.run_probe(guest)


# ---- The owner's requirement: a 32-bit application installed after a boot without the 32-bit zygote works at once.


def build_dual_apk(
    destination: pathlib.Path, library: pathlib.Path, *, clang: str, lld: str
) -> pathlib.Path:
    """The getdents probe with an arm64-v8a library beside its armeabi-v7a one: a dual-ABI package that the system
    runs as 64-bit, unless it is installed with `--abi armeabi-v7a`. The 64-bit library is an empty stand-in."""
    scratch = pathlib.Path(tempfile.mkdtemp(prefix="uml-dual-lib-"))
    try:
        empty = scratch / "empty.cpp"
        empty.write_text("")
        obj = scratch / "empty.o"
        stand_in = scratch / f"lib{probe.PROBE_LIBRARY}.so"
        for command in (
            [clang, "--target=aarch64-linux-android", "-c", str(empty), "-o", str(obj)],
            [lld, "-shared", "-soname", stand_in.name, "-o", str(stand_in), str(obj)],
        ):
            subprocess.run(
                command,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                timeout=120,
                check=True,
            )
        files = {
            "classes.dex": probe.getdents_probe_dex.build_dex(),
            f"{probe.ABI_DIRECTORY}/lib{probe.PROBE_LIBRARY}.so": library.read_bytes(),
            f"lib/arm64-v8a/lib{probe.PROBE_LIBRARY}.so": stand_in.read_bytes(),
        }
        return probe.binary_xml.build_apk(destination, None, probe.manifest_tree(), files)
    finally:
        shutil.rmtree(scratch, ignore_errors=True)


def build_foreground_apk(destination: pathlib.Path, library: pathlib.Path) -> pathlib.Path:
    """The getdents probe with a framework activity (`android.app.ListActivity`, exported) beside its receiver: a
    32-bit package whose activity the system starts in the foreground."""
    tree = probe.manifest_tree()
    application = tree.children[1]
    activity = probe.binary_xml.Element(
        "activity", (("name", FOREGROUND_ACTIVITY), ("exported", True))
    )
    tree = dataclasses.replace(
        tree,
        children=(
            tree.children[0],
            dataclasses.replace(application, children=(*application.children, activity)),
        ),
    )
    files = {
        "classes.dex": probe.getdents_probe_dex.build_dex(),
        f"{probe.ABI_DIRECTORY}/lib{probe.PROBE_LIBRARY}.so": library.read_bytes(),
    }
    return probe.binary_xml.build_apk(destination, None, tree, files)


class Apps:
    """The test packages: the getdents probe (32-bit), its dual-ABI variant, its variant with a foreground activity, and
    the WebView probe (32-bit)."""

    def __init__(
        self,
        getdents_apk: pathlib.Path,
        dual_apk: pathlib.Path,
        webview_apk: pathlib.Path,
        foreground_apk: pathlib.Path | None = None,
    ) -> None:
        self.getdents_apk, self.dual_apk, self.webview_apk = getdents_apk, dual_apk, webview_apk
        self.foreground_apk = foreground_apk

    packages = (probe.PACKAGE, webview.PACKAGE)


def install_package(guest: Guest, package: str, apk: pathlib.Path, *flags: str) -> float:
    """Installs a package (an earlier copy goes first: each run signs with a key of its own); the seconds it took."""
    guest.adb_run("uninstall", package, timeout=60)
    start = time.monotonic()
    result = guest.adb_run("install", "-r", *flags, str(apk), timeout=getdents.INSTALL_SECONDS)
    if result.returncode != 0 or "Success" not in result.stdout:
        raise Failure(f"installing {package}: {result.stdout.strip()[-400:]}")
    return time.monotonic() - start


def run_webview_probe(guest: Guest) -> str:
    """The WebView probe's report: a 32-bit process created a WebView and got its user agent."""
    guest.adb_run("shell", f"am force-stop {webview.PACKAGE}", timeout=30)
    output = guest.shell(
        f"am broadcast -n {webview.component()}", timeout=getdents.BROADCAST_SECONDS
    )
    result = getdents.parse_result(getdents.broadcast_data(output))
    if "done" not in result:
        log = guest.adb_run("logcat", "-d", "-b", "all", "-v", "threadtime", timeout=90).stdout
        lines = [
            line.strip()[-200:]
            for line in log.splitlines()
            if webview.PACKAGE in line
            and any(word in line for word in ("FATAL", "WebView", "chromium", "relro"))
        ]
        raise Failure(
            f"the WebView probe did not finish: {sorted(result.items())}; the log: {' | '.join(lines[-5:])}"
        )
    if result.get("is64") != "false" or not result.get("agent"):
        raise Failure(
            f"the WebView probe read {sorted(result.items())}; expected a 32-bit process with a user agent"
        )
    return f"a WebView in a 32-bit process (is64=false), agent {result['agent'][:60]}..."


def android_identity(guest: Guest) -> tuple[str, str]:
    return guest.boot_id(), guest.shell("pidof system_server").strip()


def no_log_problems(guest: Guest) -> str:
    text = guest.log_text()
    problems = [
        line.strip()
        for line in text.splitlines()
        if RELRO_ERRORS.search(line) or ILLEGAL.search(line)
    ]
    if problems:
        raise Failure(f"relro or illegal-instruction lines: {problems[:3]}")
    return "no relro error and no illegal instruction in the log"


def only_primary(guest: Guest) -> str:
    zygotes = guest.processes()
    if zygotes != ["zygote64"]:
        raise Failure(
            f"the zygote processes are {zygotes} before the install, not the 64-bit one alone"
        )
    return "only zygote64 runs"


def reset_without_secondary(guest: Guest, boot_timeout: int) -> str:
    """The state each scenario starts from: no 32-bit package, a boot, and no secondary zygote at it."""
    for package in Apps.packages:
        guest.adb_run("uninstall", package, timeout=60)
    reboot(guest, boot_timeout)
    return only_primary(guest) + "; " + no_log_problems(guest)


def late_launch(
    guest: Guest,
    install: Callable[[], float],
    launch: Callable[[], str],
    *,
    settle: float = 0,
    limit: float = LAUNCH_LIMIT_SECONDS,
) -> str:
    """Install a 32-bit package and launch it, with no restart of Android: the secondary zygote was not running
    before and runs after, system_server kept its pid, and the launch took under the limit. With no `settle` the
    launch follows the install at once (only a hang or a failure fails it); after a `settle` of seconds the late
    start has finished and the launch is quick."""
    only_primary(guest)
    before = android_identity(guest)
    install_seconds = install()
    if settle:
        time.sleep(settle)
    start = time.monotonic()
    note = launch()
    launch_seconds = time.monotonic() - start
    if android_identity(guest) != before:
        raise Failure(
            "Android restarted (boot id or system_server changed) between the install and the launch"
        )
    if guest.processes() != ["zygote", "zygote64"]:
        raise Failure(f"the 32-bit zygote is not running after the launch: {guest.processes()}")
    if launch_seconds > limit:
        raise Failure(f"the first launch took {launch_seconds:.1f} s (limit {limit} s); {note}")
    return f"{note}; install {install_seconds:.1f} s, first launch {launch_seconds:.1f} s, no restart of Android"


def cold_launch(guest: Guest, launch: Callable[[], str]) -> str:
    start = time.monotonic()
    note = launch()
    seconds = time.monotonic() - start
    if seconds > LAUNCH_LIMIT_SECONDS:
        raise Failure(f"the launch took {seconds:.1f} s (limit {LAUNCH_LIMIT_SECONDS} s)")
    return f"{note}; {seconds:.1f} s"


def reinstall_cycle(guest: Guest, apps: Apps) -> str:
    guest.adb_run("uninstall", probe.PACKAGE, timeout=60)
    install_package(guest, probe.PACKAGE, apps.getdents_apk)
    return cold_launch(guest, lambda: getdents.run_probe(guest))


def install_during_64bit_cold_start(guest: Guest, apps: Apps) -> str:
    """A 32-bit install and launch while a 64-bit application cold-starts: neither waits for the other beyond a
    few seconds."""
    only_primary(guest)

    def cold_start() -> float:
        guest.adb_run("shell", f"am force-stop {SETTINGS_ACTIVITY.split('/')[0]}", timeout=30)
        start = time.monotonic()
        output = guest.adb_run("shell", f"am start -W -n {SETTINGS_ACTIVITY}", timeout=120).stdout
        if "Complete" not in output and "Status: ok" not in output:
            raise Failure(f"a 64-bit cold start said: {output.strip()[-200:]}")
        return time.monotonic() - start

    alone = cold_start()
    guest.adb_run("shell", f"am force-stop {SETTINGS_ACTIVITY.split('/')[0]}", timeout=30)
    process = subprocess.Popen(
        [guest.adb, "-s", guest.serial, "shell", f"am start -W -n {SETTINGS_ACTIVITY}"],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    started = time.monotonic()
    time.sleep(0.3)
    install_seconds = install_package(guest, probe.PACKAGE, apps.getdents_apk)
    note = getdents.run_probe(guest)
    try:
        output, _ = process.communicate(timeout=COLD_START_LIMIT_SECONDS + 60)
    except subprocess.TimeoutExpired:
        process.kill()
        raise Failure(
            "a 64-bit cold start did not finish while a 32-bit package was installed and launched"
        )
    concurrent = time.monotonic() - started
    if "Status: ok" not in output and "Complete" not in output:
        raise Failure(f"the concurrent 64-bit cold start said: {output.strip()[-200:]}")
    if concurrent > COLD_START_LIMIT_SECONDS:
        raise Failure(
            f"the 64-bit cold start took {concurrent:.1f} s beside the install (alone {alone:.1f} s)"
        )
    return (
        f"{note}; the 64-bit cold start took {concurrent:.1f} s beside the install and first launch "
        f"(alone {alone:.1f} s), install {install_seconds:.1f} s"
    )


def cold_start_seconds(guest: Guest) -> float:
    """A 64-bit application's cold start: the system's own TotalTime of `am start -W` (the wall time when it prints
    none)."""
    guest.adb_run("shell", f"am force-stop {SETTINGS_ACTIVITY.split('/')[0]}", timeout=30)
    wall = time.monotonic()
    output = guest.adb_run("shell", f"am start -W -n {SETTINGS_ACTIVITY}", timeout=120).stdout
    wall = time.monotonic() - wall
    if "Status: ok" not in output and "Complete" not in output:
        raise Failure(f"a 64-bit cold start said: {output.strip()[-200:]}")
    total = re.search(r"TotalTime:\s*(\d+)", output)
    return int(total.group(1)) / 1000 if total else wall


@dataclasses.dataclass(frozen=True)
class LateStart:
    """The stamps, from one boot's log, of the late start of the 32-bit zygote and of the 64-bit cold start beside it:
    system_server asking init for that zygote, the start of the cold start and the fork of its process, and the end of
    the secondary zygote's preload. None where the log has no such line."""

    begun: float | None
    requested: float | None
    forked: float | None
    ended: float | None


def late_start(log: str, package: str) -> LateStart:
    """Reads the lines of a late start, in the order of their stamps; everything before the late start is left out,
    and the preload's end is that of the process whose preload began after it."""
    lines = sorted(
        (float(match[1]), match[2], match[3], match[4])
        for match in (LOG_LINE.match(line) for line in log.splitlines())
        if match
    )
    begun = requested = forked = ended = None
    preloading = None
    for stamp, pid, tag, message in lines:
        if begun is None:
            if tag == "ZygoteProcess" and message == "Starting the secondary zygote":
                begun = stamp
        elif tag == "Zygote" and message == "begin preload" and preloading is None:
            preloading = pid
        elif tag == "Zygote" and message == "end preload" and pid == preloading and ended is None:
            ended = stamp
        elif (
            tag == "ActivityTaskManager"
            and requested is None
            and message.startswith("START u")
            and f"cmp={SETTINGS_ACTIVITY}" in message
        ):
            requested = stamp
        elif (
            tag == "ActivityManager"
            and forked is None
            and re.match(rf"Start proc \d+:{re.escape(package)}/", message)
        ):
            forked = stamp
    return LateStart(begun, requested, forked, ended)


def wait_for_late_start(guest: Guest, package: str) -> LateStart:
    """The late start of the boot, once its preload has ended."""
    deadline = time.monotonic() + LATE_START_HANG_SECONDS
    while True:
        run = late_start(guest.log_text(), package)
        if run.ended is not None:
            return run
        if time.monotonic() >= deadline:
            if run.begun is None:
                raise Failure(
                    "system_server did not start the secondary zygote for the package installed"
                )
            raise Failure(
                f"the secondary zygote's preload did not end in {LATE_START_HANG_SECONDS} s"
            )
        time.sleep(2)


def late_start_miss(run: LateStart) -> str | None:
    """Why a run does not show that the 64-bit cold start did not wait for the late start, or None when it does."""
    assert run.ended is not None
    if run.forked is None:
        return "no 64-bit process of the application started after the late start began"
    if run.forked < run.ended:
        return None
    if run.requested is None or run.requested >= run.ended:
        return "the cold start was asked for after the preload ended"
    return (
        f"the cold start, asked for {run.ended - run.requested:.2f} s before the preload ended, forked "
        f"{run.forked - run.ended:.2f} s after it"
    )


def cold_start_beside_late_start(guest: Guest, apps: Apps, boot_timeout: int) -> str:
    """A 64-bit cold start asked for while the 32-bit zygote starts for the package just installed forks before the
    secondary zygote's preload ends, so it did not wait for the late start; the package still launches."""
    package = SETTINGS_ACTIVITY.split("/")[0]
    misses: list[str] = []
    for attempt in range(1, LATE_START_ATTEMPTS + 1):
        if attempt > 1:
            reset_without_secondary(guest, boot_timeout)
        only_primary(guest)
        install_seconds = install_package(guest, probe.PACKAGE, apps.getdents_apk)
        seconds = cold_start_seconds(guest)
        run = wait_for_late_start(guest, package)
        miss = late_start_miss(run)
        if miss is None:
            return (
                f"{getdents.run_probe(guest)}; the 64-bit cold start forked {run.ended - run.forked:.2f} s before "
                f"the secondary zygote's preload ended (attempt {attempt}); it took {seconds:.2f} s, install "
                f"{install_seconds:.1f} s"
            )
        misses.append(miss)
    raise Failure(
        f"none of {LATE_START_ATTEMPTS} boots showed a 64-bit cold start that did not wait for the late start: "
        + "; ".join(misses)
    )


def process_parent(guest: Guest, package: str) -> tuple[str, str]:
    """The pid of a package's process and the name of the zygote it descends from ('zygote' is the 32-bit one)."""
    rows = [line.split() for line in guest.shell("ps -A -o PID,PPID,NAME").splitlines()]
    zygotes = {
        row[0]: row[2]
        for row in rows
        if len(row) >= 3 and row[1] == "1" and row[2] in ("zygote", "zygote64")
    }
    for row in rows:
        if len(row) >= 3 and row[2] == package:
            return row[0], zygotes.get(row[1], f"pid {row[1]}")
    raise Failure(f"no process of {package}")


def usap_foreground_launch(guest: Guest, apps: Apps) -> str:
    """With the USAP pool enabled, a foreground activity of the first 32-bit package launches (it neither hangs on the
    secondary zygote's pool nor fails), and its process descends from the 32-bit zygote."""
    if apps.foreground_apk is None:
        raise Failure("no package with a foreground activity")
    only_primary(guest)
    guest.shell("device_config put runtime_native usap_pool_enabled true", timeout=30)
    try:
        deadline = time.monotonic() + 15
        while guest.prop(USAP_PROPERTY) != "true":
            if time.monotonic() > deadline:
                raise Failure(
                    f"the shell could not enable the USAP pool ({USAP_PROPERTY} stays {guest.prop(USAP_PROPERTY)!r})"
                )
            time.sleep(1)
        time.sleep(USAP_REREAD_SECONDS)
        cold_start_seconds(guest)  # a start reads the setting again and tells the zygotes that run
        if "usapPoolEnabled = true" not in guest.log_text():
            raise Failure(
                "the framework did not enable the USAP pool: no 'usapPoolEnabled = true' line"
            )
        install_seconds = install_package(guest, probe.PACKAGE, apps.foreground_apk)
        start = time.monotonic()
        output = guest.adb_run(
            "shell",
            f"am start -W -n {probe.PACKAGE}/{FOREGROUND_ACTIVITY}",
            timeout=LAUNCH_LIMIT_SECONDS + 60,
        ).stdout
        seconds = time.monotonic() - start
        if "Status: ok" not in output and "Complete" not in output:
            raise Failure(f"the foreground launch said: {output.strip()[-300:]}")
        if seconds > LAUNCH_LIMIT_SECONDS:
            raise Failure(
                f"the foreground launch took {seconds:.1f} s (limit {LAUNCH_LIMIT_SECONDS} s)"
            )
        pid, parent = process_parent(guest, probe.PACKAGE)
        if parent != "zygote":
            raise Failure(
                f"the foreground application (pid {pid}) descends from {parent}, not the 32-bit zygote"
            )
        return (
            f"a foreground 32-bit activity with the USAP pool enabled: {seconds:.1f} s after install "
            f"{install_seconds:.1f} s, process {pid} from the 32-bit zygote"
        )
    finally:
        guest.adb_run("shell", "device_config delete runtime_native usap_pool_enabled", timeout=30)
        guest.adb_run("shell", f"am force-stop {probe.PACKAGE}", timeout=30)


def relro_file_size(guest: Guest) -> int | None:
    """The size of the 32-bit WebView relro file, or None while it does not exist. The shell user cannot list the
    directory, so the file is stat'ed by name; any other failure (a permission error, no adb) is a Failure, not "absent"."""
    reply = guest.adb_run("shell", f"stat -c %s {RELRO_FILE_32}", timeout=30)
    text = reply.stdout.strip()
    if reply.returncode == 0 and text.isdigit():
        return int(text)
    if "No such file" in text:
        return None
    raise Failure(f"could not stat {RELRO_FILE_32}: exit {reply.returncode}: {text[:200]}")


def late_relro_ran(guest: Guest) -> str:
    """The late start made the 32-bit WebView relro file, also when the launch that started the zygote got there before
    the package preloader: the file exists and is not empty (polled, as its process runs after the start), and the log
    has no relro error."""
    deadline = time.monotonic() + RELRO_FILE_SECONDS
    size = relro_file_size(guest)
    while not size and time.monotonic() < deadline:
        time.sleep(3)
        size = relro_file_size(guest)
    if not size:
        raise Failure(
            f"no 32-bit WebView relro file ({RELRO_FILE_32}) {RELRO_FILE_SECONDS} s after the late start of the "
            "32-bit zygote"
        )
    errors = [line.strip() for line in guest.log_text().splitlines() if RELRO_ERRORS.search(line)]
    if errors:
        raise Failure(f"WebView relro errors after the late start: {errors[:3]}")
    return f"the late start made the 32-bit WebView relro file ({size} bytes), with no relro error"


def two_apps_back_to_back(guest: Guest, apps: Apps) -> str:
    only_primary(guest)
    before = android_identity(guest)
    start = time.monotonic()
    install_package(guest, probe.PACKAGE, apps.getdents_apk)
    install_package(guest, webview.PACKAGE, apps.webview_apk)
    first = getdents.run_probe(guest)
    second = run_webview_probe(guest)
    seconds = time.monotonic() - start
    if android_identity(guest) != before or guest.processes() != ["zygote", "zygote64"]:
        raise Failure(
            "Android restarted, or the 32-bit zygote is not running, after two installs and launches"
        )
    return f"{first}; {second}; both installed and launched in {seconds:.1f} s"


def user_unlocked(guest: Guest) -> bool:
    """Whether the running system_server has unlocked user 0: `am get-started-user-state` prints RUNNING_UNLOCKED. While
    it boots the command prints BOOTING or RUNNING_LOCKED, or an error before the activity manager runs."""
    return (
        "RUNNING_UNLOCKED"
        in guest.adb_run("shell", "am get-started-user-state 0", timeout=15).stdout
    )


def framework_restart(guest: Guest, boot_timeout: int) -> str:
    """Restarts the framework: `stop` and `start` where the shell may (a debuggable image), else the watchdog's restart
    of a hung system_server (`am hang --allow-restart`; `stop` is for root on a user image). system_server is a new
    process afterwards and Android has finished its boot: user 0 is unlocked again. sys.boot_completed keeps its value
    across a restart of the framework, so it cannot tell the new boot from the old one; the activity manager's user
    state can (BOOTING, RUNNING_LOCKED, RUNNING_UNLOCKED). A broadcast to a stopped application is dropped while the
    user is locked."""
    old = guest.shell("pidof system_server").strip()
    stopped = guest.adb_run("shell", "stop", timeout=60)
    if stopped.returncode == 0 and "Must be root" not in stopped.stdout:
        guest.adb_run("shell", "start", timeout=60)
        route = "`stop` and `start`"
    else:
        subprocess.Popen(
            [guest.adb, "-s", guest.serial, "shell", "am hang --allow-restart"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        route = "the watchdog's restart (`am hang --allow-restart`)"
    deadline = time.monotonic() + boot_timeout
    while time.monotonic() < deadline:
        guest.alive()
        time.sleep(5)
        guest.connect()
        try:
            new = guest.adb_run("shell", "pidof system_server", timeout=15).stdout.strip()
            if (
                new
                and new != old
                and user_unlocked(guest)
                and guest.adb_run("shell", "getprop sys.boot_completed", timeout=15).stdout.strip()
                == "1"
            ):
                time.sleep(SETTLE_SECONDS)
                return f"system_server restarted by {route} ({old} -> {new}); zygotes {guest.processes()}"
        except subprocess.TimeoutExpired:
            continue
    raise Failure(f"Android did not come back after {route}")


def after_restart_with_package(guest: Guest, boot_timeout: int) -> str:
    restarted = framework_restart(guest, boot_timeout)
    return f"{restarted}; {getdents.run_probe(guest)}; {no_log_problems(guest)}"


def after_restart_without_package(guest: Guest, apps: Apps, boot_timeout: int) -> str:
    """Nothing 32-bit is installed when the framework restarts; a package installed afterwards launches within the
    limit. The secondary zygote's restart restarts the primary (`onrestart restart zygote` on `zygote_secondary`), not
    the reverse, but init may start the secondary with its class after a restart, so the 32-bit zygote may run after
    the restart; leaving it running is right, and the late start is proven by the steps from a boot.
    The step fails when init reports the secondary as restarting, and it names what ran."""
    reset_without_secondary(guest, boot_timeout)
    restarted = framework_restart(guest, boot_timeout)
    state = guest.prop("init.svc.zygote_secondary")
    if state not in ("stopped", "running"):
        raise Failure(f"init.svc.zygote_secondary is {state} after the restart of the framework")
    ran = (
        "the 32-bit zygote runs after the restart (init started it again)"
        if state == "running"
        else "the 32-bit zygote does not run after the restart"
    )
    install_package(guest, probe.PACKAGE, apps.getdents_apk)
    start = time.monotonic()
    note = getdents.run_probe(guest)
    seconds = time.monotonic() - start
    if seconds > LAUNCH_LIMIT_SECONDS:
        raise Failure(
            f"the first launch after the restart took {seconds:.1f} s (limit {LAUNCH_LIMIT_SECONDS} s); {note}"
        )
    if guest.processes() != ["zygote", "zygote64"]:
        raise Failure(f"the 32-bit zygote is not running after the launch: {guest.processes()}")
    return f"{restarted}; {ran}; {note}; first launch {seconds:.1f} s; {no_log_problems(guest)}"


def run(options: argparse.Namespace, adb: str, private: pathlib.Path, report: Report) -> None:
    clang = options.clang or shutil.which("clang++")
    lld = options.lld or shutil.which("ld.lld")
    if not clang or not lld:
        raise Failure(
            "--clang and --lld (or clang++ and ld.lld on PATH) build the armeabi-v7a library"
        )
    private.mkdir(parents=True, exist_ok=True)
    library = probe.compile_library(private / f"lib{probe.PROBE_LIBRARY}.so", clang=clang, lld=lld)
    apk = probe.build_apk(private / "getdents-probe.apk", library)
    apps = Apps(
        apk,
        build_dual_apk(private / "getdents-probe-dual.apk", library, clang=clang, lld=lld),
        webview.build_apk(private / "webview-probe.apk", library),
        build_foreground_apk(private / "getdents-probe-foreground.apk", library),
    )
    timeout = options.boot_timeout
    guest = start_guest(options, adb, private / "guest")
    try:
        time.sleep(SETTLE_SECONDS)
        report.run(
            "the boot completes once: one boot phase 1000, one unlock, one screen enable",
            lambda: boot_completes_once(guest),
        )
        report.run(
            "no 32-bit zygote and no 32-bit WebView relro at a boot with no 32-bit package",
            lambda: no_secondary_zygote(guest),
        )
        report.run(
            "a 32-bit application installed after that boot launches at once, with no restart of Android",
            lambda: late_launch(
                guest,
                lambda: install_package(guest, probe.PACKAGE, apps.getdents_apk),
                lambda: getdents.run_probe(guest),
            ),
        )
        report.run(
            "the late start made the 32-bit WebView relro file, though the launch got there first",
            lambda: late_relro_ran(guest),
        )
        report.run(
            "its second cold launch works",
            lambda: cold_launch(guest, lambda: getdents.run_probe(guest)),
        )
        report.run(
            "a 32-bit WebView works in a second 32-bit application installed after the zygote started",
            lambda: (
                install_package(guest, webview.PACKAGE, apps.webview_apk),
                run_webview_probe(guest),
            )[1],
        )
        report.run(
            "install, uninstall and install again works", lambda: reinstall_cycle(guest, apps)
        )
        report.run(
            "the log of that boot has no relro error and no illegal instruction",
            lambda: no_log_problems(guest),
        )
        report.run(
            "a boot with a 32-bit package installed starts the 32-bit zygote",
            lambda: boot_with_package(guest, timeout),
        )
        report.run(
            "without a 32-bit package a boot starts no 32-bit zygote again",
            lambda: reset_without_secondary(guest, timeout),
        )
        report.run(
            "a 32-bit WebView in the first 32-bit application launches at once",
            lambda: late_launch(
                guest,
                lambda: install_package(guest, webview.PACKAGE, apps.webview_apk),
                lambda: run_webview_probe(guest),
            ),
        )
        report.run(
            "the 32-bit WebView launch that raced the preloader ends with the relro file present",
            lambda: late_relro_ran(guest),
        )
        report.run(
            "a launch five seconds after the install takes under two seconds",
            lambda: (
                reset_without_secondary(guest, timeout),
                late_launch(
                    guest,
                    lambda: install_package(guest, probe.PACKAGE, apps.getdents_apk),
                    lambda: getdents.run_probe(guest),
                    settle=SETTLED_AFTER_INSTALL_SECONDS,
                    limit=SETTLED_LAUNCH_LIMIT_SECONDS,
                ),
            )[1],
        )
        report.run(
            "a 64-bit cold start beside the late start does not wait for it",
            lambda: (
                reset_without_secondary(guest, timeout),
                cold_start_beside_late_start(guest, apps, timeout),
            )[1],
        )
        report.run(
            "a foreground 32-bit activity with the USAP pool enabled launches from the 32-bit zygote",
            lambda: (reset_without_secondary(guest, timeout), usap_foreground_launch(guest, apps))[
                1
            ],
        )
        report.run(
            "the same after a boot, with the install while a 64-bit application cold-starts",
            lambda: (
                reset_without_secondary(guest, timeout),
                install_during_64bit_cold_start(guest, apps),
            )[1],
        )
        report.run(
            "two 32-bit applications installed back to back launch",
            lambda: (reset_without_secondary(guest, timeout), two_apps_back_to_back(guest, apps))[
                1
            ],
        )
        report.run(
            "a dual-ABI application installed with --abi armeabi-v7a runs as 32-bit at once",
            lambda: (
                reset_without_secondary(guest, timeout),
                late_launch(
                    guest,
                    lambda: install_package(
                        guest, probe.PACKAGE, apps.dual_apk, "--abi", "armeabi-v7a"
                    ),
                    lambda: getdents.run_probe(guest),
                ),
            )[1],
        )
        report.run(
            "after a restart of the framework with a 32-bit package installed it still launches",
            lambda: after_restart_with_package(guest, timeout),
        )
        report.run(
            "after a restart of the framework with no 32-bit package a late install launches",
            lambda: after_restart_without_package(guest, apps, timeout),
        )
        guest.alive()
    finally:
        stop(guest)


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
        "--release", type=pathlib.Path, help="installed Android release (default: accepted)"
    )
    parser.add_argument("--engine", choices=("gadgets", "jit"), default="gadgets")
    parser.add_argument("--clang", help="clang++ that builds armv7 (default: on PATH)")
    parser.add_argument("--lld", help="ld.lld (default: on PATH)")
    parser.add_argument("--adb", default="adb", help="adb client to use")
    parser.add_argument(
        "--adb-port",
        type=int,
        default=slot_ports.slot_port(slot_ports.ADB_OFFSET, DEFAULT_ADB_PORT),
        help="loopback port the launcher forwards adbd to (default: the guest slot's first port "
        f"when GUEST_SLOT_PORT_BASE is set, else {DEFAULT_ADB_PORT})",
    )
    parser.add_argument("--cpus", type=int, default=4)
    parser.add_argument("--memory", default="4G")
    parser.add_argument(
        "--boot-timeout", type=int, default=900, help="seconds to wait for adbd and boot_completed"
    )
    return parser


def main() -> int:
    options = build_parser().parse_args()
    if options.cpus <= 0 or options.boot_timeout <= 0:
        print("counts and timeouts must be positive", file=sys.stderr)
        return 2
    adb = boot_android.resolve_executable(options.adb, sdk_fallback=True)
    # Short, so every socket path below it stays within sun_path.
    private = pathlib.Path(tempfile.mkdtemp(prefix="uml-boothome-"))
    report = Report()
    try:
        run(options, str(adb), private, report)
        print("\n".join(f"{status:4} {name}: {detail}" for name, status, detail in report.rows))
        print("FAIL" if report.failed else "PASS")
        return 1 if report.failed else 0
    except (Failure, boot_android.LauncherError, subprocess.TimeoutExpired, OSError) as problem:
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
    raise SystemExit(main())
