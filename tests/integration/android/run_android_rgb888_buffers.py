#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the image's 24-bit RGB hardware-buffer check in an Android guest.

The check is `kernarium_ahb_rgb888`
(android/lineage-24/overlay/tools/kernarium_ahb_rgb888.cpp), run as the shell
user over adb. The host has no 24-bit pixel format, so the guest's buffer
allocator backs a 24-bit RGB buffer that only the GPU touches with the
four-byte X format, keeps one that only the CPU touches as three bytes a
pixel and refuses one that both share. For each of the sizes 240x400, 241x400
and 240x320 the tool allocates a GPU-only buffer, checks its stride, checks it
as a GL_RGB8 texture and renderbuffer over one storage, reads its alpha as 255,
uploads and copies pixels into and out of it, and finds a CPU lock refused;
beside them a buffer for the GPU and the CPU is refused, and one for the video
encoder, one for the CPU alone holds what is written to it, whole and in part,
and one for the GPU and the overlay allocates. What the CPU writes also reaches
the host's image and reads by AHardwareBuffer_lockPlanes, the widest CPU-only
buffer is a third of the host's largest texture, and a front buffer usage is
refused. The Vulkan driver
must not call such a buffer importable either: its image-format query and its
hardware-buffer properties refuse it, an import tried anyway fails without a
crash, and over the driver's equivalence table the buffer query accepts
nothing the plain query refuses and no buffer is described without the
sampled-image feature.

The runner reads the tool's lines and fails when:

- the tool exits non-zero or its last line is not PASS, or a line is none of the
  layout the tool documents (the tool's output and this parser change together;
  tests/tooling/android/test_rgb888_runner.py reads captured output of both);
- any check line says FAIL, or a check that this runner requires has no line
  (a tool that stops early, or that no longer prints a check, is not a proof);
- the last line's counts do not match the lines;
- the output does not end with exactly one exit marker after the last line (the
  shell wrapper appends it), or adb itself exits non-zero.

The guest is the release on a fresh data disk, started with the macOS launcher
(tools/boot_android.py), or any running guest named by --serial. Every wait has
a deadline and the launcher is stopped through its own process on any exit.
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import dataclasses
import os
import pathlib
import re
import shutil
import signal
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import run_android_guest_proc as guest_proc  # noqa: E402
from run_android_guest_proc import Failure  # noqa: E402

sys.path.insert(0, str(guest_proc.REPOSITORY / "tests" / "integration" / "support"))
import slot_ports  # noqa: E402

# Outside a guest slot: a forward of its own, beside the other runners' (test_slot_port_defaults.py).
DEFAULT_ADB_PORT = 5592
TOOL = "kernarium_ahb_rgb888"
EXIT_MARKER = "kernarium-exit="
# A few dozen allocations and some full-frame read-backs; the bound is generous for an interpreted guest.
TOOL_SECONDS = 900

SIZES = ((240, 400), (241, 400), (240, 320))
# The checks of each size, in the order the tool prints them, and the checks that stand alone.
SIZE_CHECKS = (
    "supported",
    "allocated",
    "described",
    "texture-format",
    "framebuffer-texture",
    "framebuffer-renderbuffer",
    "alpha-clear",
    "shared-storage",
    "alpha-sampled",
    "upload",
    "copy",
    "lock-refused",
)
GLOBAL_CHECKS = (
    "gpu-cpu-refused",
    "front-buffer-refused",
    "cpu-only-lockable",
    "cpu-reaches-host",
    "cpu-planes",
    "cpu-width-limit",
    "overlay-allocates",
    "vulkan-query-refused",
    "vulkan-properties-refused",
    "vulkan-import-fails",
    "vulkan-controls-accepted",
    "vulkan-query-subset",
    "vulkan-properties-sampled",
)

EXIT_LINE = re.compile(re.escape(EXIT_MARKER) + r"(\d+)")
CHECK_LINE = re.compile(r"^(PASS|FAIL) ([a-z][a-z0-9-]*)(?:: (.+))?$")
NOTE_LINE = re.compile(r"^  \S")
FINAL_LINE = re.compile(r"^(PASS|FAIL): (\d+) checks, (\d+) failed$")


def required_checks() -> list[str]:
    names = [f"{check}-{width}x{height}" for width, height in SIZES for check in SIZE_CHECKS]
    return names + list(GLOBAL_CHECKS)


@dataclasses.dataclass
class Check:
    name: str
    verdict: str
    why: str = ""
    notes: list[str] = dataclasses.field(default_factory=list)


@dataclasses.dataclass
class Report:
    checks: list[Check] = dataclasses.field(default_factory=list)
    final: tuple[str, int, int] | None = None
    exit_status: int | None = None
    stray_notes: list[str] = dataclasses.field(default_factory=list)


def parse(output: str) -> Report:
    """The tool's lines as a report. A line that is none of the documented ones is a failure."""
    report = Report()
    pending_notes: list[str] = []
    for number, line in enumerate(output.splitlines(), 1):
        if not line.strip():
            continue
        if report.exit_status is not None:
            # The marker is the terminal line: a second marker, or anything after it, is not the wrapper's output.
            raise Failure(f"line {number} follows the exit marker: {line!r}")
        if line.startswith(EXIT_MARKER):
            marker = EXIT_LINE.fullmatch(line)
            if not marker:
                raise Failure(f"line {number} is a malformed exit marker: {line!r}")
            report.exit_status = int(marker.group(1))
            continue
        if report.final is not None:
            raise Failure(f"line {number} follows the last line: {line!r}")
        if NOTE_LINE.match(line):
            # A note belongs to the check that follows it (the tool prints what it saw, then the verdict).
            pending_notes.append(line.strip())
            continue
        final = FINAL_LINE.match(line)
        if final:
            if pending_notes:
                raise Failure(
                    f"line {number}: notes without a check before the last line: {pending_notes!r}"
                )
            report.final = (final.group(1), int(final.group(2)), int(final.group(3)))
            continue
        check = CHECK_LINE.match(line)
        if check:
            if check.group(1) == "FAIL" and not check.group(3):
                raise Failure(f"line {number}: a failed check without a reason: {line!r}")
            report.checks.append(
                Check(check.group(2), check.group(1), check.group(3) or "", pending_notes)
            )
            pending_notes = []
            continue
        raise Failure(f"line {number} is none of the tool's lines: {line!r}")
    if pending_notes and report.final is None:
        # A tool that stopped after a note and before the check it belongs to: no last line, so evaluate says so.
        report.stray_notes = pending_notes
    return report


def evaluate(report: Report, required: list[str] | None = None) -> list[str]:
    """What is wrong with a report; nothing when it is a proof of the `required` checks."""
    required = required_checks() if required is None else required
    if report.final is None:
        stopped = ["the tool printed no last line (it did not finish)"]
        return (
            stopped + [f"its last note: {report.stray_notes[-1]}"]
            if report.stray_notes
            else stopped
        )
    problems: list[str] = []
    verdict, total, failed = report.final
    if report.exit_status is None:
        problems.append("the exit status of the tool was not read")
    elif (report.exit_status == 0) != (verdict == "PASS"):
        problems.append(f"the tool exited {report.exit_status} but its last line says {verdict}")
    if verdict != "PASS":
        problems.append(f"the last line says {verdict}")
    seen: dict[str, int] = {}
    for check in report.checks:
        seen[check.name] = seen.get(check.name, 0) + 1
        if check.verdict != "PASS":
            problems.append(f"{check.name} FAIL: {check.why}")
    for name, count in seen.items():
        if count > 1:
            problems.append(f"{name} was printed {count} times")
    for name in required:
        if name not in seen:
            problems.append(f"the check {name} has no line")
    unknown = sorted(set(seen) - set(required))
    if unknown:
        problems.append("checks the runner does not know: " + ", ".join(unknown))
    if (
        len(report.checks) != total
        or sum(1 for check in report.checks if check.verdict != "PASS") != failed
    ):
        problems.append(
            f"the last line counts {total} checks and {failed} failed, the lines hold "
            f"{len(report.checks)} and {sum(1 for check in report.checks if check.verdict != 'PASS')}"
        )
    return problems


def summary(report: Report, required: list[str] | None = None) -> str:
    required = required_checks() if required is None else required
    lines = [
        f"{check.verdict} {check.name}" + (f": {check.why}" if check.why else "")
        for check in report.checks
    ]
    passed = sum(1 for check in report.checks if check.verdict == "PASS")
    lines.append(f"{passed} of {len(report.checks)} checks passed ({len(required)} required)")
    return "\n".join(lines)


def run_tool(device: guest_proc.Device, tool: str = TOOL) -> Report:
    result = device.run(
        "-s", device.serial, "shell", f"{tool}; echo {EXIT_MARKER}$?", timeout=TOOL_SECONDS
    )
    print(result.stdout, end="" if result.stdout.endswith("\n") else "\n")
    if result.stderr.strip():
        print("stderr:\n" + result.stderr.strip(), file=sys.stderr)
    if result.returncode != 0:
        # The tool's own status is the marker's; a non-zero adb status is adb's (device gone, transport error).
        raise Failure(f"adb shell exited {result.returncode}: {result.stderr.strip()[-300:]}")
    return parse(result.stdout)


def check(device: guest_proc.Device) -> None:
    print(f"guest: {device.shell('getprop ro.build.fingerprint')}")
    report = run_tool(device)
    print("-- report --\n" + summary(report))
    problems = evaluate(report)
    if problems:
        raise Failure("; ".join(problems))


def build_parser(
    default_port: int = DEFAULT_ADB_PORT, description: str | None = None
) -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=description or __doc__.splitlines()[0])
    parser.add_argument(
        "--release", type=pathlib.Path, help="release directory (default: the accepted release)"
    )
    parser.add_argument("--serial", help="a running guest (host:port); no guest is launched")
    parser.add_argument("--adb", default="adb")
    parser.add_argument(
        "--emulator",
        type=pathlib.Path,
        help="the Android macOS executable (the launcher's default)",
    )
    parser.add_argument(
        "--adb-port",
        type=int,
        default=slot_ports.slot_port(slot_ports.ADB_OFFSET, default_port),
        help="loopback port the launcher forwards adbd to (default: the guest slot's first port)",
    )
    parser.add_argument("--cpus", type=int, default=4)
    parser.add_argument("--boot-timeout", type=int, default=900)
    return parser


def main(run_check=check, parser=build_parser, prefix: str = "android-rgb888-buffers-") -> int:
    """Boot the guest (unless --serial names one) and hold `run_check` on it."""
    options = parser().parse_args()
    adb = shutil.which(options.adb) or options.adb
    guest: subprocess.Popen | None = None
    for name in guest_proc.TERMINATION_SIGNALS:
        signal.signal(name, guest_proc.terminate_on_signal)
    with tempfile.TemporaryDirectory(prefix=prefix) as scratch_name:
        scratch = pathlib.Path(scratch_name)
        serial = options.serial or f"127.0.0.1:{options.adb_port}"
        log_path = scratch / "launcher.log"
        try:
            if not options.serial:
                launch = [
                    sys.executable,
                    str(guest_proc.LAUNCHER),
                    "--instance",
                    str(scratch / "instance"),
                    "--adb",
                    adb,
                    "--adb-port",
                    str(options.adb_port),
                    "--display",
                    "offscreen",
                    "--cpus",
                    str(options.cpus),
                    "--boot-timeout",
                    str(options.boot_timeout),
                    "--audio-output",
                    "null",
                ]
                if options.release:
                    launch += ["--release", str(options.release)]
                if options.emulator:
                    launch += ["--emulator", str(options.emulator)]
                with open(log_path, "wb") as log:
                    guest = subprocess.Popen(
                        launch,
                        stdin=subprocess.DEVNULL,
                        stdout=log,
                        stderr=subprocess.STDOUT,
                        env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1"},
                    )
            device = guest_proc.Device(adb, serial)
            guest_proc.wait_booted(device, options.boot_timeout, guest)
            run_check(device)
            print("PASS")
            return 0
        except (Failure, subprocess.TimeoutExpired, OSError) as problem:
            print(f"FAIL: {problem!r}", file=sys.stderr)
            if log_path.is_file():
                print(
                    "launcher log tail:\n"
                    + "\n".join(log_path.read_text(errors="replace").splitlines()[-30:]),
                    file=sys.stderr,
                )
            return 1
        finally:
            for name in guest_proc.TERMINATION_SIGNALS:
                signal.signal(name, signal.SIG_IGN)
            if guest is not None:
                guest_proc.stop_launcher(guest)
                subprocess.run(
                    [adb, "disconnect", serial],
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    timeout=30,
                    check=False,
                )


if __name__ == "__main__":
    raise SystemExit(main())
