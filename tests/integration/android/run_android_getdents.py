#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Qualify the 32-bit getdents call of an application process: the seccomp policy of zygote-spawned processes allows it.

Android's app seccomp policy is generated from bionic's SECCOMP_ALLOWLIST_APP.TXT and traps every system call it
does not list. Android 15 and 16 list the old getdents call (ARM number 141, the call that predates getdents64)
for 32-bit processes; Android 17's bionic dropped the line, so a 32-bit application that lists a directory with it
is killed with SIGSYS (route p0036 of android/lineage-24/patches restores the line). This runner installs the
probe application of getdents_probe_apk.py, a 32-bit package the zygote forks, starts it with an explicit
broadcast and reads what it reports:

- the process is 32-bit (pointer_bytes=4) and getdents64 on the application's task directory returns its entries
  (control_getdents64=pass), so the directory reads and a failure of the next line is the policy's;
- getdents (141) on the same directory, called in the application's own process, returns its entries, among them
  the process's own (getdents=pass).

On an image that lacks the route the call ends the process with SIGSYS instead, so the application reports
nothing: the runner then reads the guest's log for the platform's crash report (code SYS_SECCOMP and the system
call's number) and the kernel's audit record, and the failure names them.

Every wait has a deadline. The guest's launcher is stopped through its own process on any exit, and the guest is
reached through the shared adb server, always named with `-s`. The libraries need `--clang` and `--lld` (default:
those on PATH).
usage: run_android_getdents.py --emulator uml-darwin-android17 [--release DIR] [--serial HOST:PORT]
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import importlib.util
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "integration" / "support"))
sys.path.insert(0, str(HERE))
import getdents_probe_apk as probe  # noqa: E402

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

INSTALL_SECONDS = 180
BROADCAST_SECONDS = 90
#: What the probe must report. getdents_entries is recorded, not judged.
EXPECTED = {"pointer_bytes": "4", "control_getdents64": "pass", "getdents": "pass", "done": "1"}
DATA = re.compile(r'data="(.*)"', re.DOTALL)
#: The lines of the log that belong to a process the policy killed: the platform's crash report ("Fatal signal 31
#: (SIGSYS), code 1 (SYS_SECCOMP), syscall 141"), the kernel's audit record of the trap (type 1326, with the system
#: call and the architecture) and the crash dump's cause line.
SIGSYS_WORDS = ("SIGSYS", "SYS_SECCOMP", "type=1326", "syscall=141", "seccomp")


def parse_result(text: str) -> dict[str, str]:
    """The probe's ``key=value`` entries, separated by semicolons or lines."""
    result: dict[str, str] = {}
    for entry in re.split(r"[;\n]", text):
        key, separator, value = entry.strip().partition("=")
        if separator and key:
            result[key] = value
    return result


def broadcast_data(output: str) -> str:
    """The result data `am broadcast` prints after the receiver ran, or an empty string."""
    match = DATA.search(output)
    return match.group(1) if match else ""


def evidence_lines(log: str, limit: int = 8) -> str:
    """The lines of a log that tell of a kill by the policy, shortened, as one text."""
    lines = [
        line.strip()
        for line in log.splitlines()
        if " adbd " not in line and any(word in line for word in SIGSYS_WORDS)
    ]
    return " | ".join(line[-220:] for line in lines[-limit:])


def evaluate(result: dict[str, str], evidence: str = "") -> str:
    """The note of a passing probe. The failure names every line that differs from what the probe must report and, for
    a probe that never reported (the process ended), what the log says: the kill by the policy, or another end."""
    if "done" not in result:
        reason = (
            "the application process was killed by the seccomp policy "
            "(a 32-bit app process makes a system call that the app policy traps)"
            if "SYS_SECCOMP" in evidence or "SIGSYS" in evidence
            else "the application process ended before its last line"
        )
        raise Failure(
            f"{reason}; the probe read: {sorted(result.items())}"
            + (f"; the log: {evidence}" if evidence else "")
        )
    wrong = [
        f"{key}={result.get(key, '<missing>')} (expected {value})"
        for key, value in EXPECTED.items()
        if result.get(key) != value
    ]
    if wrong:
        raise Failure(
            ", ".join(wrong)
            + f"; the probe read: {sorted(result.items())}"
            + (f"; the log: {evidence}" if evidence else "")
        )
    return ", ".join(f"{key}={value}" for key, value in result.items())


class Serial:
    """A running guest named by its adb serial: the part of the launcher's Guest that the steps use."""

    def __init__(self, adb: str, serial: str) -> None:
        self.adb, self.serial = adb, serial

    def adb_run(self, *arguments: str, timeout: float = 30) -> subprocess.CompletedProcess:
        return subprocess.run(
            [self.adb, "-s", self.serial, *arguments],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=timeout,
            check=False,
        )

    def shell(self, command: str, timeout: float = 30) -> str:
        result = self.adb_run("shell", command, timeout=timeout)
        if result.returncode != 0:
            raise Failure(f"'{command}' exited {result.returncode}: {result.stdout.strip()[-500:]}")
        return result.stdout


def thirty_two_bit(guest) -> str:
    """The image runs 32-bit applications: it lists a 32-bit ABI."""
    abis = guest.shell("getprop ro.product.cpu.abilist32").strip()
    if not abis:
        raise Failure("the image lists no 32-bit ABI (ro.product.cpu.abilist32 is empty)")
    return f"32-bit ABIs: {abis}"


def install(guest, apk: pathlib.Path) -> str:
    """Installs the probe. Each run signs with a key of its own, so an earlier copy goes first."""
    guest.adb_run("uninstall", probe.PACKAGE, timeout=60)
    result = guest.adb_run("install", "-r", str(apk), timeout=INSTALL_SECONDS)
    if result.returncode != 0 or "Success" not in result.stdout:
        raise Failure(f"installing {probe.PACKAGE}: {result.stdout.strip()[-400:]}")
    return f"{probe.PACKAGE} installed"


def run_probe(guest) -> str:
    """Starts the probe with `am broadcast` (the zygote forks an ordinary application process), reads its report from
    the result data the broadcast prints and judges it. A process the policy kills reports nothing: the guest's log
    is then searched for the kill and what else the process left."""
    guest.adb_run("logcat", "-c", timeout=30)
    guest.adb_run("shell", f"am force-stop {probe.PACKAGE}", timeout=30)
    output = guest.shell(f"am broadcast -n {probe.component()}", timeout=BROADCAST_SECONDS)
    if "Broadcast completed" not in output:
        raise Failure(
            f"the broadcast to {probe.PACKAGE} was not delivered: {output.strip()[-300:]}"
        )
    result = parse_result(broadcast_data(output))
    evidence = ""
    if result.get("getdents") != "pass" or "done" not in result:
        log = guest.adb_run("logcat", "-d", "-b", "all", "-v", "threadtime", timeout=90).stdout
        evidence = evidence_lines(log)
        if "done" not in result:
            words = ("FATAL EXCEPTION", "UnsatisfiedLinkError")
            others = [
                line.strip()[-160:]
                for line in log.splitlines()
                if any(word in line for word in words) and probe.PACKAGE in line
            ]
            evidence = " | ".join(part for part in (evidence, *others[-4:]) if part)
    return evaluate(result, evidence)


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
    if options.serial:
        guest = Serial(adb, options.serial)
        stop = lambda: None  # noqa: E731
    else:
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
        guest = orient.start_guest(
            settings, adb, private / "guest", early=None, holder={}, provision=True
        )
        stop = lambda: orient.stop_guest(adb, guest)  # noqa: E731
    try:
        report.run("the image runs 32-bit applications", lambda: thirty_two_bit(guest))
        report.run("install the 32-bit probe", lambda: install(guest, apk))
        report.run(
            "a 32-bit application process lists a directory with getdents (ARM 141)",
            lambda: run_probe(guest),
        )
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
        "--release", type=pathlib.Path, help="installed Android release (default: accepted)"
    )
    parser.add_argument("--serial", help="a running guest (host:port); no guest is launched")
    parser.add_argument("--clang", help="clang++ that builds armv7 (default: on PATH)")
    parser.add_argument("--lld", help="ld.lld (default: on PATH)")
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
    options = build_parser().parse_args()
    if options.cpus <= 0 or options.boot_timeout <= 0:
        print("counts and timeouts must be positive", file=sys.stderr)
        return 2
    adb = orient.boot_android.resolve_executable(options.adb, sdk_fallback=True)
    # Short, so every socket path below it stays within sun_path.
    private = pathlib.Path(tempfile.mkdtemp(prefix="uml-getdents-"))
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
    raise SystemExit(main())
