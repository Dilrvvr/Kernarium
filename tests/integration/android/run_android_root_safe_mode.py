#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Qualify the safe start of a rooted Android guest: Home's "Start in safe mode".

The safe start is one launch argument on a run's first boot (`--android-safe-mode`,
`androidboot.kernarium.safe_mode=1`). The release's system_ext init file turns it into
`ro.sys.safemode`, which Magisk follows by turning its modules and Zygisk off for the boot and
Android follows by starting in its own safe mode. The runner shows the chain on the release under
test, an image that carries root files and `boot_options: ["safe_mode"]`:

1. fixture: two rooted boots on a fresh data disk, the release's Magisk app installed and set up, and
   Shell granted `su` in the app's Superuser tab (Grant Superuser, Shell), as the person does;
2. a module that breaks the boot: `/data/adb/modules/boot_breaker/` replaces
   `framework.jar` with 35 bytes, through `su`;
3. a rooted boot without the flag never finishes while adbd answers, and `ro.sys.safemode` is empty;
4. a rooted boot with the flag finishes: `ro.boot.kernarium.safe_mode` and `ro.sys.safemode` are 1,
   the window manager logged safe mode, the module is disabled and not deleted, Zygisk is off,
   `su` still works, no SELinux denial names `ro.sys.safemode`, and the installed Magisk app does
   not start;
5. Android's own restart in the same run boots without the argument: the properties are empty, the
   module stays disabled, `su` works, and the launcher said "safe mode" once;
6. the Magisk app removed and installed again from the release's `root/`, as Home's Reinstall does,
   leaves `su` working (the app's own Complete Uninstall dialog is not driven).

Every wait has a deadline. The guest is reached through the shared adb server, always named with
`-s`, and stopped through its own process on any exit. A guest illegal instruction fails the run.

The runner is opt-in: it needs the macos-android17 executable, an installed release that carries
root files and the safe-mode init file, and an adb client.
usage: run_android_root_safe_mode.py --emulator uml-darwin-android17 [--release DIR]
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import importlib.util
import json
import os
import pathlib
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ElementTree
from dataclasses import dataclass

HERE = pathlib.Path(__file__).resolve().parent
REPOSITORY = HERE.parents[2]
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
import slot_ports  # noqa: E402
from launcher_sample import copy_sample, sample_launcher  # noqa: E402


def load_module(name: str, path: pathlib.Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


boot_android = load_module("boot_android", REPOSITORY / "tools" / "boot_android.py")

DEFAULT_ADB_PORT = 5588
BOOT_SECONDS = 900
# A broken framework never finishes the boot: how long the runner watches before it says so.
BROKEN_BOOT_SECONDS = 240
FINISH_SECONDS = 240
POWER_OFF_SECONDS = 180
POLL_SECONDS = 2.0
MAGISK_PACKAGE = "com.topjohnwu.magisk"
MODULE = "boot_breaker"
MODULE_DIR = f"/data/adb/modules/{MODULE}"
SU = "/debug_ramdisk/su"
MAGISK = "/debug_ramdisk/magisk"
KERNEL_LINE = re.compile(r"Linux version \S+")
BOUNDS = re.compile(r"\[(\d+),(\d+)\]\[(\d+),(\d+)\]")
UI_DUMP = "/data/local/tmp/root-safe-mode-ui.xml"
UI_SECONDS = 120
SAFE_BANNER = "the first boot starts in safe mode"
ILLEGAL = re.compile(r"SIGILL|illegal instruction", re.I)
SAFE_DENIAL = re.compile(r"avc:\s+denied\s+\{ set \}.*ro\.sys\.safemode")
SAFE_LOG = re.compile(r"SAFE MODE ENABLED|safe mode enabled", re.I)
NOT_STARTED = re.compile(r"Error|does not exist|Unable|not found|Exception", re.I)


class Failure(RuntimeError):
    pass


@dataclass
class Launch:
    adb: str
    serial: str
    process: subprocess.Popen
    log: pathlib.Path

    def text(self) -> str:
        return self.log.read_text(errors="replace")

    def kernel_starts(self) -> int:
        return len(KERNEL_LINE.findall(self.text()))

    def connect(self) -> None:
        subprocess.run(
            [self.adb, "connect", self.serial],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=30,
            check=False,
        )

    def run(self, *arguments: str, timeout: float = 60) -> subprocess.CompletedProcess:
        return subprocess.run(
            [self.adb, "-s", self.serial, *arguments],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            check=False,
            timeout=timeout,
        )

    def shell(self, command: str, timeout: float = 60) -> str:
        """What the command printed; "" when adb could not ask."""
        try:
            return (
                self.run("shell", command, timeout=timeout).stdout.decode(errors="replace").strip()
            )
        except subprocess.TimeoutExpired:
            return ""

    def su(self, command: str, timeout: float = 60) -> str:
        return self.shell(f"{SU} -c {shlex.quote(command)}", timeout)

    def prop(self, name: str) -> str:
        self.connect()
        return self.shell(f"getprop {name}", 30)

    def root_prop(self, name: str) -> str:
        """A property the shell may not read: ro.sys.safemode has its own SELinux label (safemode_prop), so the shell's getprop
        is denied and prints nothing whether or not it is set. Magisk's su reads it."""
        return self.su(f"getprop {name}", 30)

    def ui_nodes(self) -> list[tuple[str, str, tuple[int, int]]]:
        """(resource-id, text, centre) of every node of a `uiautomator dump` of the screen."""
        self.shell(f"rm -f {UI_DUMP}; uiautomator dump {UI_DUMP} >/dev/null 2>&1", 90)
        dump = self.run("shell", f"cat {UI_DUMP}", timeout=30).stdout.decode(errors="replace")
        try:
            root = ElementTree.fromstring(dump)
        except ElementTree.ParseError:
            return []
        nodes = []
        for node in root.iter("node"):
            match = BOUNDS.fullmatch(node.get("bounds", ""))
            if match:
                left, top, right, bottom = (int(group) for group in match.groups())
                nodes.append(
                    (
                        node.get("resource-id", ""),
                        node.get("text", "") or node.get("content-desc", ""),
                        ((left + right) // 2, (top + bottom) // 2),
                    )
                )
        return nodes

    def tap_node(self, matcher, seconds: float, what: str) -> tuple[str, str]:
        """Taps the first node `matcher(resource_id, text)` accepts once it is on the screen; the texts on screen are in the failure."""
        deadline = time.monotonic() + seconds
        seen: list[str] = []
        while time.monotonic() < deadline:
            self.check_no_illegal_instruction()
            nodes = self.ui_nodes()
            seen = [f"{rid.rsplit('/', 1)[-1]}:{text}" for rid, text, _ in nodes if text or rid][
                :40
            ]
            for rid, text, (x, y) in nodes:
                if matcher(rid, text):
                    self.shell(f"input tap {x} {y}")
                    return rid, text
            time.sleep(POLL_SECONDS)
        raise Failure(f"{what} did not show within {seconds:.0f} s; the screen held: {seen}")

    def screen_texts(self) -> list[str]:
        return [
            f"{rid.rsplit('/', 1)[-1]}:{text}" for rid, text, _ in self.ui_nodes() if text or rid
        ][:40]

    def completed(self) -> bool:
        return self.prop("sys.boot_completed") == "1"

    def check_no_illegal_instruction(self) -> None:
        match = ILLEGAL.search(self.text())
        if match:
            raise Failure(f"the guest hit an illegal instruction ({match.group(0)}): a blocker")


def launch(
    options: argparse.Namespace, adb: str, private: pathlib.Path, name: str, *, safe: bool
) -> Launch:
    """One launcher on the run's single instance, which the first launch makes."""
    boot_options = boot_android.parse_arguments(
        [
            "--release",
            str(options.release),
            *(["--emulator", str(options.emulator)] if options.emulator else []),
            "--instance",
            str(private / "instance"),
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
            "gadgets",
            "--root",
            *(["--safe-mode"] if safe else []),
        ]
    )
    instance = private / "instance"
    emulator = boot_android.resolve_executable(boot_options.emulator)
    release_directory = boot_android.release_path(boot_options.release)
    identity = boot_android.android_instance.read_release(release_directory)
    decision = boot_android.plan_start(boot_options, identity, instance)
    boot_android.android_instance.apply(instance, identity, decision)
    command = boot_android.emulator_command(
        boot_options,
        release_directory,
        instance / boot_android.android_instance.DATA_DISK,
        emulator,
        boot_android.data_capacity(boot_options, identity),
    )
    log = private / f"launcher-{name}.log"
    stream = log.open("wb")
    process = subprocess.Popen(
        command,
        stdin=subprocess.DEVNULL,
        stdout=stream,
        stderr=stream,
        start_new_session=True,
        env={**os.environ, "TMPDIR": str(private), "PYTHONDONTWRITEBYTECODE": "1"},
    )
    stream.close()
    return Launch(adb, f"127.0.0.1:{options.adb_port}", process, log)


def stop(guest: Launch) -> None:
    boot_android.disconnect_adb(guest.adb, guest.serial)
    boot_android.stop_guest(guest.process)


def wait_until(
    what: str, seconds: float, ready, guest: Launch, *, replacement_boot: bool = False
) -> None:
    """Polls `ready()` until it holds; a launcher that ended meanwhile is a failure."""
    deadline = time.monotonic() + seconds
    while True:
        guest.check_no_illegal_instruction()
        try:
            if ready():
                return
        except subprocess.TimeoutExpired:
            if replacement_boot:
                sample_launcher(guest.process, guest.log.with_suffix(".sample.txt"))
            raise
        if guest.process.poll() is not None:
            raise Failure(
                f"the launcher ended with status {guest.process.returncode} while waiting for {what}"
            )
        if time.monotonic() >= deadline:
            if replacement_boot:
                sample_launcher(guest.process, guest.log.with_suffix(".sample.txt"))
            raise Failure(f"{what} did not happen within {seconds:.0f} s")
        time.sleep(POLL_SECONDS)


def power_off(guest: Launch) -> None:
    """Ends the run: Android's own power-off, else the launcher by its own process."""
    guest.connect()
    try:
        guest.run("reboot", "-p", timeout=60)
    except subprocess.TimeoutExpired:
        pass
    deadline = time.monotonic() + POWER_OFF_SECONDS
    while guest.process.poll() is None and time.monotonic() < deadline:
        time.sleep(POLL_SECONDS)
    stop(guest)


def boot_to_completion(
    guest: Launch, seconds: float = BOOT_SECONDS, *, replacement_boot: bool = False
) -> None:
    try:
        boot_android.wait_for_adb(guest.adb, guest.serial, guest.process, int(seconds))
    except boot_android.LauncherError:
        if replacement_boot:
            sample_launcher(guest.process, guest.log.with_suffix(".sample.txt"))
        raise
    wait_until(
        "sys.boot_completed", seconds, guest.completed, guest, replacement_boot=replacement_boot
    )


def root_apk(release: pathlib.Path) -> pathlib.Path:
    apks = sorted((release / "root").glob("*.apk"))
    if len(apks) != 1:
        raise Failure(f"the release's root/ holds {len(apks)} apk files, not one")
    return apks[0]


def check_release(release: pathlib.Path) -> None:
    manifest = json.loads((release / "release-manifest.json").read_text())
    options = manifest.get("android", {}).get("boot_options", [])
    if "safe_mode" not in options:
        raise Failure("the release's manifest does not list the safe_mode boot option")
    root_apk(release)


def grant_shell_su(guest: Launch) -> str:
    """Grants root to Shell in the Magisk app as the person does: the Superuser tab, Grant Superuser, then the Shell entry. Magisk keeps
    the answer in its database. The app is opened again when a start right after the restart did not bring it to the front. Returns what
    `su -c id` printed once it gives root."""
    for attempt in range(3):
        guest.shell(f"am start -W -n {MAGISK_PACKAGE}/com.topjohnwu.magisk.ui.MainActivity", 90)
        try:
            guest.tap_node(lambda rid, text: text == "Superuser", 45, "the Superuser tab")
            break
        except Failure:
            if attempt == 2:
                raise
            print("     the app did not come to the front; it is opened again")
    time.sleep(2)
    guest.tap_node(
        lambda rid, text: text == "Grant Superuser", UI_SECONDS, "the Grant Superuser button"
    )
    output = ""
    for attempt in range(3):
        time.sleep(2)
        guest.tap_node(lambda rid, text: text == "Shell", UI_SECONDS, "the Shell entry")
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            output = guest.su("id")
            if "uid=0" in output:
                return output
            time.sleep(POLL_SECONDS)
        print(
            f"     Shell's grant did not take (try {attempt + 1}); su said {output!r}; the screen held: {guest.screen_texts()[:12]}"
        )
    return output


def set_up_magisk_app(guest: Launch, options: argparse.Namespace) -> None:
    """Installs the release's Magisk app, opens it and accepts its "Requires additional setup" (which restarts Android), as the person
    does. A fresh data disk starts the setup wizard: the launcher's own provisioning step (--provision) skips it first, so that the app is the foreground."""
    boot_android.provision_guest(pathlib.Path(guest.adb), guest.serial)
    installed = guest.run("install", "-r", str(root_apk(options.release)), timeout=300)
    if installed.returncode != 0 or b"Success" not in installed.stdout:
        raise Failure(
            "the Magisk app did not install: " + installed.stdout.decode(errors="replace")
        )
    print("ok   the Magisk app is installed")
    starts = guest.kernel_starts()
    opened = guest.shell(
        f"am start -W -n {MAGISK_PACKAGE}/com.topjohnwu.magisk.ui.MainActivity", 90
    )
    print(f"     the app opens as the person opens it: {opened[:200]!r}")
    deadline = time.monotonic() + UI_SECONDS
    texts: list[str] = []
    while time.monotonic() < deadline:
        guest.check_no_illegal_instruction()
        nodes = guest.ui_nodes()
        texts = [text for _, text, _ in nodes if text]
        allow = next(
            ((x, y) for rid, _, (x, y) in nodes if rid.endswith("permission_allow_button")), None
        )
        if allow is not None:
            # the notification permission the app asks for first, as the person answers it
            guest.shell(f"input tap {allow[0]} {allow[1]}")
            print("     the app asked to send notifications; Allow pressed")
            time.sleep(2)
            continue
        if any("additional setup" in text.lower() for text in texts):
            guest.tap_node(lambda rid, text: text.lower() == "ok", 30, "the setup dialog's OK")
            print("     the app asked for additional setup; OK pressed")
            wait_until(
                "Android to restart after the setup",
                BOOT_SECONDS,
                lambda: guest.kernel_starts() > starts,
                guest,
                replacement_boot=True,
            )
            boot_to_completion(guest, replacement_boot=True)
            return
        if guest.process.poll() is not None:
            raise Failure("the launcher ended while the Magisk app was opening")
        time.sleep(POLL_SECONDS)
    print(
        f"     the app asked for no additional setup within {UI_SECONDS} s; the screen held: {texts[:20]}"
    )


def fixture(options: argparse.Namespace, adb: str, private: pathlib.Path) -> None:
    print("fixture: a rooted boot, the Magisk app set up, Shell granted su, the breaking module")
    guest = launch(options, adb, private, "fixture", safe=False)
    try:
        boot_to_completion(guest)
        set_up_magisk_app(guest, options)
        identity = grant_shell_su(guest)
        if "uid=0" not in identity:
            raise Failure(f"su did not give root after the request was granted: {identity!r}")
        print(f"ok   su gives root once Shell is granted in the app: {identity}")
        again = guest.su("id")
        if "uid=0" not in again:
            raise Failure(f"the grant was not kept: {again!r}")
        guest.su(f"mkdir -p {MODULE_DIR}/system/framework")
        guest.su(
            f"printf 'id={MODULE}\\nname=boot breaker\\nversion=1\\nversionCode=1\\n"
            f"author=test\\ndescription=breaks the boot\\n' > {MODULE_DIR}/module.prop"
        )
        guest.su(f"head -c 35 /dev/zero > {MODULE_DIR}/system/framework/framework.jar")
        listing = guest.su(f"ls {MODULE_DIR} {MODULE_DIR}/system/framework")
        if "module.prop" not in listing or "framework.jar" not in listing:
            raise Failure(f"the module was not written: {listing!r}")
        print("ok   the boot-breaking module is in place")
    finally:
        power_off(guest)
        guest.check_no_illegal_instruction()


def broken_boot(options: argparse.Namespace, adb: str, private: pathlib.Path) -> None:
    print(f"without the flag: the boot must not finish within {BROKEN_BOOT_SECONDS} s")
    guest = launch(options, adb, private, "broken", safe=False)
    try:
        boot_android.wait_for_adb(guest.adb, guest.serial, guest.process, BOOT_SECONDS)
        deadline = time.monotonic() + BROKEN_BOOT_SECONDS
        while time.monotonic() < deadline:
            guest.check_no_illegal_instruction()
            if guest.process.poll() is not None:
                raise Failure(
                    f"the launcher ended with status {guest.process.returncode} during the broken boot"
                )
            if guest.completed():
                raise Failure(
                    "the boot finished with the breaking module: the fixture says nothing of safe mode"
                )
            time.sleep(POLL_SECONDS * 5)
        if guest.root_prop("ro.sys.safemode") != "":
            raise Failure("ro.sys.safemode is set on a boot that did not ask for safe mode")
        if guest.prop("ro.boot.kernarium.safe_mode") != "":
            raise Failure("the safe-mode argument reached a boot that did not ask for it")
        identity = guest.su("id")
        if "uid=0" not in identity:
            raise Failure(f"su does not give root on an ordinary rooted boot: {identity!r}")
        listing = guest.su(f"ls {MODULE_DIR}").split()
        if "disable" in listing or "module.prop" not in listing:
            raise Failure(f"the module is not enabled on an ordinary rooted boot: {listing!r}")
        count = guest.su(f'{MAGISK} --sqlite "SELECT * FROM strings"')
        print(
            f"ok   the boot did not finish while adbd answered, with root on ({identity}) and the module enabled "
            f"({' '.join(listing)}); Magisk's strings: {count or '(none)'}"
        )
    finally:
        power_off(guest)


def safe_boot(options: argparse.Namespace, adb: str, private: pathlib.Path) -> Launch:
    print("with the flag: the boot finishes in safe mode, modules disabled")
    guest = launch(options, adb, private, "safe", safe=True)
    try:
        boot_to_completion(guest, FINISH_SECONDS + BOOT_SECONDS)
        if guest.prop("ro.boot.kernarium.safe_mode") != "1":
            raise Failure("ro.boot.kernarium.safe_mode is not 1 on the safe start")
        if guest.root_prop("ro.sys.safemode") != "1":
            raise Failure("ro.sys.safemode is not 1 on the safe start (F12: init did not set it)")
        log = guest.shell("logcat -b all -d", 120)
        if not SAFE_LOG.search(log):
            raise Failure("the window manager did not log safe mode")
        if SAFE_DENIAL.search(log) or SAFE_DENIAL.search(guest.su("dmesg")):
            raise Failure("SELinux denied setting ro.sys.safemode")
        listing = guest.su(f"ls {MODULE_DIR}")
        if "disable" not in listing.split() or "module.prop" not in listing.split():
            raise Failure(f"the module is not disabled and kept: {listing!r}")
        settings = guest.su(f'{MAGISK} --sqlite "SELECT * FROM settings"')
        zygisk = " ".join(line for line in settings.splitlines() if "key=zygisk" in line)
        if "value=1" in zygisk:
            raise Failure(f"Zygisk is on in safe mode: {zygisk!r}")
        identity = guest.su("id")
        if "uid=0" not in identity:
            raise Failure(f"su does not give root in safe mode: {identity!r}")
        started = guest.shell(
            f"am start -W -n {MAGISK_PACKAGE}/com.topjohnwu.magisk.ui.MainActivity", 60
        )
        if not NOT_STARTED.search(started):
            raise Failure(f"the installed Magisk app started in safe mode: {started!r}")
        evidence = [
            line
            for line in log.splitlines()
            if SAFE_LOG.search(line)
            or "safemode" in line.lower()
            or "safe_mode" in line.lower()
            or ("magisk" in line.lower() and "safe" in line.lower())
        ][:12]
        window = guest.shell("dumpsys window | grep -i 'safe'", 60)
        print("evidence: logcat lines naming safe mode:")
        for line in evidence:
            print("  " + line[:300])
        print(f"evidence: dumpsys window safe lines: {window[:400]!r}")
        print(
            f"evidence: pm path {MAGISK_PACKAGE}: {guest.shell(f'pm path {MAGISK_PACKAGE}', 30)!r}; am start: {started[:300]!r}"
        )
        print(
            f"evidence: no avc denial of ro.sys.safemode in logcat -b all or dmesg ({len(log.splitlines())} logcat lines read)"
        )
        print(
            f"ok   safe mode: properties 1, module disabled and kept, Zygisk {zygisk or 'unset'}, "
            f"su {identity}, the app does not start"
        )
        return guest
    except BaseException:
        stop(guest)
        raise


def restart_in_run(guest: Launch) -> None:
    print("restart in the same run: no safe mode, modules still disabled")
    try:
        starts = guest.kernel_starts()
        guest.connect()
        if guest.run("reboot", timeout=30).returncode != 0:
            raise Failure("adb did not take the reboot")
        wait_until(
            "the restarted boot to start",
            BOOT_SECONDS,
            lambda: guest.kernel_starts() > starts,
            guest,
            replacement_boot=True,
        )
        boot_to_completion(guest, replacement_boot=True)
        if (
            guest.prop("ro.boot.kernarium.safe_mode") != ""
            or guest.root_prop("ro.sys.safemode") != ""
        ):
            raise Failure("the restarted boot is still a safe start")
        listing = guest.su(f"ls {MODULE_DIR}").split()
        if "disable" not in listing:
            raise Failure("the module is not disabled after the restart")
        if "uid=0" not in guest.su("id"):
            raise Failure("su does not give root after the restart")
        if guest.text().count(SAFE_BANNER) != 1:
            raise Failure(
                f"the launcher said the safe start {guest.text().count(SAFE_BANNER)} times, not once"
            )
        print("ok   the restarted boot left safe mode; the module stays disabled; su works")
    finally:
        # The module has `disable` and the framework is whole again only when it is removed.
        guest.su(f"rm -rf {MODULE_DIR}")
        power_off(guest)


def reinstall(options: argparse.Namespace, adb: str, private: pathlib.Path) -> None:
    print("the Magisk app removed and installed again leaves su working")
    guest = launch(options, adb, private, "reinstall", safe=False)
    try:
        boot_to_completion(guest)
        if (
            guest.prop("ro.boot.kernarium.safe_mode") != ""
            or guest.root_prop("ro.sys.safemode") != ""
        ):
            raise Failure("a start after the safe one is not an ordinary start")
        if "uid=0" not in guest.su("id"):
            raise Failure("su does not give root on the ordinary start after the safe one")
        print("ok   an ordinary start after the safe run: both properties empty, su works")
        guest.run("uninstall", MAGISK_PACKAGE, timeout=120)
        if guest.shell(f"pm path {MAGISK_PACKAGE}"):
            raise Failure("the Magisk app is still installed after the uninstall")
        print(
            f"     su with the app removed (Shell's grant is in Magisk's database): {guest.su('id')!r}"
        )
        guest.connect()
        if guest.run("reboot", timeout=30).returncode != 0:
            raise Failure("adb did not take the reboot")
        wait_until(
            "the restarted boot to start",
            BOOT_SECONDS,
            lambda: guest.kernel_starts() > 1,
            guest,
            replacement_boot=True,
        )
        boot_to_completion(guest, replacement_boot=True)
        installed = guest.run("install", "-r", str(root_apk(options.release)), timeout=300)
        if b"Success" not in installed.stdout:
            raise Failure(
                "the Magisk app did not install again: " + installed.stdout.decode(errors="replace")
            )
        identity = guest.su("id")
        if "uid=0" not in identity:
            raise Failure(f"su does not give root after the reinstall: {identity!r}")
        print(f"ok   reinstalled; su gives root: {identity}")
    finally:
        power_off(guest)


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
        "--release",
        type=pathlib.Path,
        help="installed Android release with root files and the safe_mode boot option "
        "(default: accepted)",
    )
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
        "--log-dir",
        type=pathlib.Path,
        help="directory to copy the launchers' logs to before the run's scratch is removed",
    )
    return parser


def main() -> int:
    options = build_parser().parse_args()
    if options.cpus <= 0:
        print("--cpus must be positive", file=sys.stderr)
        return 2
    adb = str(boot_android.resolve_executable(options.adb, sdk_fallback=True))
    # Short, so the management console's socket path stays within sun_path.
    private = pathlib.Path(tempfile.mkdtemp(prefix="uml-ars-"))
    failure: str | None = None
    try:
        options.release = boot_android.release_path(options.release)
        check_release(options.release)
        fixture(options, adb, private)
        broken_boot(options, adb, private)
        guest = safe_boot(options, adb, private)
        restart_in_run(guest)
        reinstall(options, adb, private)
    except (Failure, boot_android.LauncherError, subprocess.TimeoutExpired, OSError) as problem:
        failure = str(problem)
    finally:
        if options.log_dir is not None:
            options.log_dir.mkdir(parents=True, exist_ok=True)
            for log in private.glob("launcher-*.log"):
                shutil.copy(log, options.log_dir / log.name)
            for report in private.glob("launcher-*.sample.txt"):
                copy_sample(report, options.log_dir / report.name)
        shutil.rmtree(private, ignore_errors=True)
    if failure is not None:
        print(f"FAIL: {failure}", file=sys.stderr)
        return 1
    print("PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
