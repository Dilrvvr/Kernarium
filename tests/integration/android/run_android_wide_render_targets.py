#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the image's 10-bit and half-float render-target check in an Android guest.

The check is `kernarium_wide_render_targets`
(android/lineage-24/overlay/tools/kernarium_wide_render_targets.cpp), run as the
shell user over adb, then `kernarium_image_reader`
(android/lineage-24/overlay/image_reader). Fourteen config rows check which EGL configs an ordinary
request, a recorder's and the composer's get; sixteen more render into
RGBA_1010102 and RGBA_FP16 targets through EGL and Vulkan and read the values
back, {egl, vulkan} x {rgba1010102, rgba16f} x {clear, draw, sample, compose};
seven read rows read images on the CPU through an AImageReader: {egl, vulkan} x
{rgba1010102, rgba16f}, egl-rgba16f-padded and egl-rgba8888 render the six
patches into its window, and yuv420-read writes a YV12 frame there.

The Java check reads an RGBA_FP16, an RGBA_8888, an RGBA_1010102 and a
YUV_420_888 image, and an RGBA_FP16 one of an odd width, through ImageReader and
Image.getPlanes(). Each row must read exactly the format, plane strides and
lengths written here and every pixel it expects; the YUV row's checksums of the
samples it read must be those of the pattern it writes. That row checks the
round trip and the layout, since its writer and reader share one description of
the planes: the native yuv420-read is the row that proves the order of U and V.

The two padded rows read buffers whose rows are longer than their pixels. How
much longer is the allocator's choice: the Java row's buffer is drawn by the CPU
and its line is written here, while the native row's, rendered by the GPU, is
held to what it reports: a stride above the width, rows of that stride in bytes
and a length of all of them. Both buffers have one pixel of a colour of its own
in the bottom-right corner, which the row must read there.

For each compose row the tool shows six patches on a full-screen layer of the
format, prints a SHOWING line and waits for a line on standard input. The runner
then reads the guest's composed screen from the launcher's VNC display, which is
the scanout the host presents, and judges the patch centres: the screen is 8-bit
SDR, so each shows the patch's colour clamped to it, within one code. Each
compose row starts the patches at the next colour, so that a screen that still
shows the row before does not pass.

A read row judges its own pixels and the runner requires the plane it read: the
NDK's strides and length of an RGBA_FP16 or RGBA_8888 plane, the three planes of
a YUV image, or for RGBA_1010102 the NDK's refusal of a plane with its exact
code, which is not a pass of pixels. The padded row also requires the corner's
colour in the last pixel of its last row. A row that read a window also
requires that the plane call leaves the process's descriptors as they were.
Each read row unlocks its buffer once more after its images are deleted, and
the mapper must log for every such probe that the buffer was not locked. It
prints "READING <row>" before the lock, which can end the tool: the tool then
exits with a signal's status (128 + the signal) and prints no last line, and
that is the failure of the row named by the last READING line, not a lost tool.
The runner says the tool died during that row: the lock, the judge and the
teardown that follow are all within it.

The runner fails when:

- the tool exits non-zero or its last line is not PASS, or a line is none of the
  layout the tool documents (the tool's output and this parser change together;
  tests/tooling/android/test_wide_render_targets_runner.py reads captured
  output of both);
- any row says FAIL, or a row has no line, or has two, or one the runner does
  not know, or the rows are not in the tool's order, or the tool died in a read
  row;
- a compose row passed without a SHOWING line, or the screen never showed its
  patches, or a read row passed without a READING line, without an image that
  carried an acquire fence, without draining its frames, with a fence of them
  left open, or without what it judges (the plane and the patches or samples, or
  the 10-bit refusal's code);
- a passed read row has not exactly one probe of its own, between its READING
  line and its row line with no other of either between, or a probe is anywhere
  else, or the tool's log does not say "Buffer was not locked" exactly once for
  each probe;
- a Java row fails, is missing or is unknown, or reads anything but its line;
- the last line's counts do not match the lines;
- the output does not end with exactly one exit marker after the last line (the
  shell wrapper appends it), or adb itself exits non-zero in the run of either
  tool or in the read of the first one's log (whose locks are then not judged).

With --expect-withheld the host cannot render to the two formats (the test
launcher uml-darwin-android17-gpucaps-test), so the guest must offer neither:
the eight-bit config rows and the two control reads pass, the Java check runs
without its three wide rows, every other row fails for exactly that reason,
no EGL config and no EGL_EXT_pixel_format_float, no hardware buffer the
allocator supports (where it supports an ordinary one) and no swapchain format
among a surface's complete list, no window is shown, and the tool says FAIL and
exits 1.

The guest is the release on a fresh data disk, started with the macOS launcher
(tools/boot_android.py), or any running guest named by --serial together with
the VNC port of its launcher. Every wait has a deadline and the launcher is
stopped through its own process on any exit.
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import collections.abc
import dataclasses
import functools
import os
import pathlib
import queue
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import run_android_guest_proc as guest_proc  # noqa: E402
from run_android_guest_proc import Failure  # noqa: E402
import run_android_keymouse as rfb  # noqa: E402

sys.path.insert(0, str(guest_proc.REPOSITORY / "tests" / "integration" / "support"))
import slot_ports  # noqa: E402

# Outside a guest slot: ports of its own, beside the other runners' (test_slot_port_defaults.py).
DEFAULT_ADB_PORT = 5593
DEFAULT_VNC_PORT = 5995
VNC_OFFSET = 1
TOOL = "kernarium_wide_render_targets"
EXIT_MARKER = "kernarium-exit="
# The tool's own bound on each compose row's wait, the screen's bound to show the patches, and the whole run's.
HOLD_SECONDS = 120
GRAB_SECONDS = 60
TOOL_SECONDS = 900

APIS = ("egl", "vulkan")
FORMATS = ("rgba1010102", "rgba16f")
STEPS = ("clear", "draw", "sample", "compose")
# The rows that read on the CPU, in the tool's order (last, because their lock can end the tool): a window rendered in
# each wide format, then two controls, of an 8-bit window and of a YUV frame.
CONTROL_READ_ROWS = ("egl-rgba8888-read", "yuv420-read")
# A half-float window of an odd width, whose rows the allocator makes longer than their pixels.
PADDED_ROW = "egl-rgba16f-padded-read"
READ_ROWS = (
    tuple(f"{api}-{layout}-read" for api in APIS for layout in FORMATS)
    + (PADDED_ROW,)
    + CONTROL_READ_ROWS
)
# The plane the NDK reports for a 720x400 window of each format it has a layout for.
NDK_PLANES = {
    "rgba16f": "NDK plane row stride 5760, pixel stride 8, length 2304000",
    "rgba8888": "NDK plane row stride 2880, pixel stride 4, length 1152000",
}
# A row's report of its plane, each number to its last digit: it is compared as a whole, never as a part of the line.
NDK_PLANE = re.compile(r"NDK plane row stride \d+, pixel stride \d+, length \d+(?=,|$)")
# The padded window, and what its row reports of the buffer and the plane: the stride in pixels, the row stride and
# the length. The last pixel of its last row has a colour of its own, which neither of its neighbours has.
PADDED_WIDTH, PADDED_HEIGHT = 721, 401
PADDED_LAYOUT = re.compile(
    rf"hardware buffer format 22 {PADDED_WIDTH}x{PADDED_HEIGHT} stride (\d+) pixels, "
    r"NDK plane row stride (\d+), pixel stride 8, length (\d+)(?=,|$)"
)
CORNER = (0, 255, 0)
PADDED_LAST_PIXEL = re.compile(re.escape(", last pixel (%d,%d,%d)" % CORNER) + r"(?=,|$)")
# The pattern the Java check writes into its YUV image, for each plane (first, across, down): the sample at x, y is
# (first + across * x + down * y) modulo 256.
YUV_PATTERN = ((16, 7, 13), (64, 3, 11), (160, 5, 17))
# The YV12 frame the tool writes, as the image reports it: the format of the buffer, the luma stride the allocator
# picks and the half of it for each chroma plane.
YUV_READ = (
    "image format 842094169 720x400, planes 3, plane 0 pixel stride 1 row stride 736 length 294384, "
    "plane 1 pixel stride 1 row stride 368 length 73592, plane 2 pixel stride 1 row stride 368 length 73592, "
    "every sample as written"
)
# What the guest's mapper logs for an unlock of a buffer that holds no lock.
NOT_LOCKED = "Buffer was not locked"
JAVA_TOOL = "kernarium_image_reader"
JAVA_SECONDS = 300
# The requests of the config rows, each alone, as a recorder makes it and as the composer does.
REQUESTS = ("rgb888", "rgb565", "hwui")
REQUEST_VARIANTS = ("", "-recordable", "-target")
# Each wide format as the rows name it: its channel sizes, its HAL format (EGL's native visual), its Vulkan format.
WIDE = {"rgba1010102": ("10/10/10/2", 43, 64), "rgba16f": ("16/16/16/16", 22, 97)}
# The six patches of a compose row on the 8-bit screen, left to right, and the tolerance of each channel.
PATCHES = (
    (0, 128, 255),
    (0, 128, 255),
    (64, 128, 191),
    (128, 128, 128),
    (255, 128, 0),
    (255, 128, 0),
)
TOLERANCE = 1
# The compose rows in the tool's order: each starts the patches at the next of them.
COMPOSE_ROWS = tuple(f"{api}-{layout}-compose" for api in APIS for layout in FORMATS)

EXIT_LINE = re.compile(re.escape(EXIT_MARKER) + r"(\d+)")
ROW_LINE = re.compile(r"^(PASS|FAIL) ([a-z][a-z0-9-]*): (.+)$")
SHOWING_LINE = re.compile(r"^SHOWING ([a-z][a-z0-9-]*) (\d+)x(\d+) patches (\d+) (\d+)$")
READING_LINE = re.compile(r"^READING ([a-z][a-z0-9-]*)$")
PROBE_LINE = re.compile(r"^UNLOCKPROBE (\d+)$")
FINAL_LINE = re.compile(r"^(PASS|FAIL): (\d+) rows, (\d+) failed$")


def config_rows() -> list[str]:
    return (
        [f"config-first-{request}{variant}" for request in REQUESTS for variant in REQUEST_VARIANTS]
        + [f"config-wide-{layout}" for layout in FORMATS]
        + [f"config-attributes-{layout}" for layout in ("eight-bit",) + FORMATS]
    )


def required_rows() -> list[str]:
    return (
        config_rows()
        + [f"{api}-{layout}-{step}" for api in APIS for layout in FORMATS for step in STEPS]
        + list(READ_ROWS)
    )


@functools.lru_cache(maxsize=None)
def yuv_checksums() -> str:
    """The CRC-32 of the visible samples of each plane of the 720x400 pattern, as the Java check prints them."""
    sizes = ((720, 400), (360, 200), (360, 200))
    return " ".join(
        "%08x"
        % zlib.crc32(
            bytes(
                (first + across * x + down * y) & 0xFF for y in range(rows) for x in range(columns)
            )
        )
        for (first, across, down), (columns, rows) in zip(YUV_PATTERN, sizes)
    )


def java_rows(withheld: bool = False) -> dict[str, str]:
    """The Java check's rows in its order, each with the one line it may pass with."""
    patches = "patches " + " ".join("(%d,%d,%d)" % patch for patch in PATCHES)

    def plane(
        format_: int, pixel: int, width: int = 720, height: int = 400, stride: int = 720
    ) -> str:
        return (
            f"image format {format_} {width}x{height}, planes 1, plane 0 pixel stride {pixel} "
            f"row stride {stride * pixel} length {stride * height * pixel}, {patches}"
        )

    chroma = "pixel stride 2 row stride 720 length 143999"
    rows = {
        "java-rgba16f-read": plane(22, 8),
        # A buffer the CPU draws: the allocator pads its 721 pixels to 722.
        "java-rgba16f-padded-read": (
            plane(22, 8, PADDED_WIDTH, PADDED_HEIGHT, 722) + ", last pixel (%d,%d,%d)" % CORNER
        ),
        "java-rgba8888-read": plane(1, 4),
        "java-rgba1010102-read": plane(43, 4),
        # The round trip and the layout; the native check's yuv420-read is the one that proves the order of U and V.
        "java-yuv420-read": (
            "image format 35 720x400, planes 3, plane 0 pixel stride 1 row stride 720 length 288000, "
            f"plane 1 {chroma}, plane 2 {chroma}, crc32 of the planes {yuv_checksums()}, "
            "every sample as written"
        ),
    }
    if withheld:
        del rows["java-rgba16f-read"]
        del rows["java-rgba16f-padded-read"]
        del rows["java-rgba1010102-read"]
    return rows


def patches_of(row: str) -> tuple[tuple[int, int, int], ...]:
    """The colours a compose row draws, left to right."""
    shift = COMPOSE_ROWS.index(row) if row in COMPOSE_ROWS else 0
    return PATCHES[shift:] + PATCHES[:shift]


@dataclasses.dataclass(frozen=True)
class Showing:
    row: str
    width: int
    height: int
    top: int
    patch_height: int


@dataclasses.dataclass
class Report:
    rows: list[tuple[str, str, str]] = dataclasses.field(
        default_factory=list
    )  # verdict, name, what was seen
    showing: list[Showing] = dataclasses.field(default_factory=list)
    reading: list[str] = dataclasses.field(
        default_factory=list
    )  # the rows the tool began to read, in order
    probes: list[int] = dataclasses.field(default_factory=list)  # the process of each extra unlock
    # The read row of each of them, once that row's line closes the READING line before the probe.
    probed: list[str | None] = dataclasses.field(default_factory=list)
    final: tuple[str, int, int] | None = None
    exit_status: int | None = None


def showing_of(line: str) -> Showing | None:
    match = SHOWING_LINE.match(line)
    if not match:
        return None
    return Showing(match.group(1), *(int(match.group(index)) for index in range(2, 6)))


def parse(output: str) -> Report:
    """The tool's lines as a report. A line that is none of the documented ones is a failure."""
    report = Report()
    open_read: str | None = None  # the READING line since the last row line
    first_probe = 0  # the probes before that READING line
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
        final = FINAL_LINE.match(line)
        if final:
            report.final = (final.group(1), int(final.group(2)), int(final.group(3)))
            continue
        showing = showing_of(line)
        if showing:
            report.showing.append(showing)
            continue
        reading = READING_LINE.match(line)
        if reading:
            open_read = reading.group(1)
            report.reading.append(open_read)
            # What was probed before is no row's, also under a READING line that no row line has closed.
            first_probe = len(report.probes)
            continue
        probe = PROBE_LINE.match(line)
        if probe:
            report.probes.append(int(probe.group(1)))
            report.probed.append(None)
            continue
        row = ROW_LINE.match(line)
        if row:
            report.rows.append((row.group(1), row.group(2), row.group(3)))
            if row.group(2) == open_read:
                report.probed[first_probe:] = [open_read] * (len(report.probed) - first_probe)
            open_read = None
            continue
        raise Failure(f"line {number} is none of the tool's lines: {line!r}")
    return report


def died_reading(report: Report) -> str | None:
    """The row whose lock ended the tool: a READING line without its row line, and no last line."""
    if report.final is not None or report.exit_status is None or report.exit_status <= 128:
        return None
    printed = {name for _, name, _ in report.rows}
    pending = [name for name in report.reading if name not in printed]
    return pending[-1] if pending else None


# The guest is Linux on arm64: its numbers differ from the host's (7 is SIGBUS there, SIGEMT here).
LINUX_SIGNALS = {
    1: "SIGHUP",
    2: "SIGINT",
    3: "SIGQUIT",
    4: "SIGILL",
    5: "SIGTRAP",
    6: "SIGABRT",
    7: "SIGBUS",
    8: "SIGFPE",
    9: "SIGKILL",
    10: "SIGUSR1",
    11: "SIGSEGV",
    12: "SIGUSR2",
    13: "SIGPIPE",
    14: "SIGALRM",
    15: "SIGTERM",
    16: "SIGSTKFLT",
    17: "SIGCHLD",
    18: "SIGCONT",
    19: "SIGSTOP",
    20: "SIGTSTP",
    21: "SIGTTIN",
    22: "SIGTTOU",
    23: "SIGURG",
    24: "SIGXCPU",
    25: "SIGXFSZ",
    26: "SIGVTALRM",
    27: "SIGPROF",
    28: "SIGWINCH",
    29: "SIGIO",
    30: "SIGPWR",
    31: "SIGSYS",
}


def signal_name(status: int) -> str:
    return LINUX_SIGNALS.get(status - 128, f"signal {status - 128}")


def layout_problems(report: Report) -> list[str]:
    """Rows missing, repeated, unknown or out of order, and counts or a status that disagree with them."""
    if report.final is None:
        row = died_reading(report)
        if row is None:
            return ["the tool printed no last line (it did not finish)"]
        printed = {name for _, name, _ in report.rows}
        later = [name for name in required_rows() if name not in printed and name != row]
        return (
            [
                f"{row} FAIL: the tool died of {signal_name(report.exit_status)} (exit status "
                f"{report.exit_status}) during this row, which it had begun to read"
            ]
            + [f"{name} FAIL: {seen}" for outcome, name, seen in report.rows if outcome != "PASS"]
            + ([f"not run, the tool had died: {', '.join(later)}"] if later else [])
        )
    problems: list[str] = []
    verdict, total, failed = report.final
    if report.exit_status is None:
        problems.append("the exit status of the tool was not read")
    elif (report.exit_status == 0) != (verdict == "PASS"):
        problems.append(f"the tool exited {report.exit_status} but its last line says {verdict}")
    if (verdict == "PASS") != (failed == 0):
        problems.append(f"the last line says {verdict} with {failed} rows failed")
    counts: dict[str, int] = {}
    for _, name, _ in report.rows:
        counts[name] = counts.get(name, 0) + 1
    odd = [f"{name} was printed {count} times" for name, count in counts.items() if count > 1]
    odd += [f"the row {name} has no line" for name in required_rows() if name not in counts]
    unknown = sorted(set(counts) - set(required_rows()))
    if unknown:
        odd.append("rows the runner does not know: " + ", ".join(unknown))
    if not odd:
        # The same rows, once each: the tool prints them in one order, the rows whose lock can end it last.
        names = [name for _, name, _ in report.rows]
        for number, (name, wanted) in enumerate(zip(names, required_rows()), 1):
            if name != wanted:
                odd.append(f"the rows are out of order: row {number} is {name}, not {wanted}")
                break
    problems += odd
    failures = sum(1 for outcome, _, _ in report.rows if outcome != "PASS")
    if len(report.rows) != total or failures != failed:
        problems.append(
            f"the last line counts {total} rows and {failed} failed, the lines hold "
            f"{len(report.rows)} and {failures}"
        )
    return problems


def read_row_problem(name: str, seen: str) -> str | None:
    """What a passing read row's line does not say: it read an image that carried a fence, and what it judged."""
    if name == "yuv420-read":
        if YUV_READ in seen:
            return None
        return f"{name} passed without every sample of the three planes of a YV12 image"
    fenced = re.search(r"(\d+) with an acquire fence", seen)
    if fenced is None or int(fenced.group(1)) < 1:
        return f"{name} passed without an image that carried an acquire fence"
    drained = re.search(r"(\d+) frames drained in (\d+) listener calls", seen)
    if drained is None or int(drained.group(1)) < 1:
        return f"{name} passed without draining the frames its reader queued"
    kept = re.search(r"(\d+) sync files open before the window and (\d+) after it closed", seen)
    if kept is None or int(kept.group(2)) > int(kept.group(1)):
        return f"{name} passed without closing the fence of every frame it drained"
    if "rgba1010102" in name:
        if "refused the plane (-10004) after the lock" not in seen:
            return f"{name} passed without the plane's refusal (-10004) after a successful lock"
    elif name == PADDED_ROW:
        return padded_row_problem(seen)
    else:
        plane = NDK_PLANES[name.split("-")[1]]
        reported = NDK_PLANE.search(seen)
        if reported is None or reported.group(0) != plane:
            return f"{name} passed without the plane '{plane}'"
        if "patches (" not in seen:
            return f"{name} passed without judging patches"
    return None


def padded_row_problem(seen: str) -> str | None:
    """What the passing line of the padded row does not say: rows longer than their pixels, and what it judged."""
    layout = PADDED_LAYOUT.search(seen)
    if layout is None:
        return f"{PADDED_ROW} passed without the plane of a {PADDED_WIDTH}x{PADDED_HEIGHT} half-float buffer"
    stride, row, length = (int(number) for number in layout.groups())
    if stride <= PADDED_WIDTH or row != 8 * stride or length != row * PADDED_HEIGHT:
        return (
            f"{PADDED_ROW} passed with a stride of {stride} pixels, a row stride of {row} and a length of "
            f"{length}, which are not those of padded rows"
        )
    if "patches (" not in seen or PADDED_LAST_PIXEL.search(seen) is None:
        return f"{PADDED_ROW} passed without judging patches and the last pixel"
    return None


def lock_problems(report: Report, log: str | None) -> list[str]:
    """Whether every reader released the locks it took, from each row's probe and the log of the tool's process.

    With no log, one that could not be read, only the probes are judged.
    """
    problems = [
        f"{name} passed without probing its buffer's locks"
        for outcome, name, _ in report.rows
        if name in READ_ROWS and outcome == "PASS" and name not in report.probed
    ]
    problems += [
        f"{name} probed its buffer's locks {report.probed.count(name)} times"
        for name in READ_ROWS
        if report.probed.count(name) > 1
    ]
    if None in report.probed:
        problems.append(f"{report.probed.count(None)} of the probes are in no read row's lines")
    if log is None:
        return problems
    unlocked = log.count(NOT_LOCKED)
    if unlocked != len(report.probes):
        problems.append(
            f"the mapper logged '{NOT_LOCKED}' {unlocked} times for {len(report.probes)} probes: "
            "a reader left a lock held, or one was released twice"
        )
    return problems


def evaluate_java(report: Report, withheld: bool = False) -> list[str]:
    """What is wrong with the report of the Java check."""
    expected = java_rows(withheld)
    if report.final is None:
        return [
            f"{JAVA_TOOL} printed no last line (it did not finish), exit status {report.exit_status}"
        ]
    problems: list[str] = []
    names = [name for _, name, _ in report.rows]
    if names != list(expected):
        problems.append(f"{JAVA_TOOL} printed the rows {names}, not {list(expected)}")
    failed = sum(1 for outcome, _, _ in report.rows if outcome != "PASS")
    if report.final != ("FAIL" if failed else "PASS", len(report.rows), failed):
        problems.append(
            f"the last line of {JAVA_TOOL} does not count its {len(report.rows)} rows and {failed} failed"
        )
    if report.exit_status != (1 if failed else 0):
        problems.append(f"{JAVA_TOOL} exited {report.exit_status} with {failed} rows failed")
    for outcome, name, seen in report.rows:
        if outcome != "PASS":
            problems.append(f"{name} FAIL: {seen}")
        elif name in expected and seen != expected[name]:
            problems.append(f"{name} read '{seen}', not '{expected[name]}'")
    return problems


def evaluate(report: Report, screens: collections.abc.Mapping[str, str]) -> list[str]:
    """What is wrong with a report and the screens of its compose rows (a row's empty string is a good one)."""
    problems = layout_problems(report)
    if report.final is None:
        return problems
    if report.final[0] != "PASS":
        problems.append(f"the last line says {report.final[0]}")
    problems += [f"{name} FAIL: {seen}" for outcome, name, seen in report.rows if outcome != "PASS"]
    shown = {showing.row for showing in report.showing}
    for outcome, name, seen in report.rows:
        if name in READ_ROWS and outcome == "PASS" and name not in report.reading:
            problems.append(f"{name} passed without reading its window")
        elif name in READ_ROWS and outcome == "PASS":
            problem = read_row_problem(name, seen)
            if problem:
                problems.append(problem)
        if not name.endswith("-compose") or outcome != "PASS":
            continue
        if name not in shown:
            problems.append(f"{name} passed without showing its window")
        elif name not in screens:
            problems.append(f"{name}: the screen was not read")
        elif screens[name]:
            problems.append(f"{name}: {screens[name]}")
    return problems


# What a read row appends once its reader window has closed (the tool's checkNoFenceLeft): the sync files of the
# process before the window opened and after it closed, as the two groups.
CENSUS = r"(?:, (\d+) sync files open before the window and (\d+) after it closed)?"


def withheld_reason(name: str) -> str | None:
    """The pattern of what a required row says where the guest offers no wide format; None for a row that passes."""
    if (
        name.startswith("config-first-")
        or name == "config-attributes-eight-bit"
        or name in CONTROL_READ_ROWS
    ):
        return None
    sizes, visual, vulkan = next(WIDE[layout] for layout in FORMATS if layout in name)
    if name.startswith("config-attributes-"):
        return re.escape(f"no config of visual {visual}")
    if name.startswith(("config-wide-", "egl-")):
        # An EGL read row fails at its config, before any reader window opens: it has no census.
        return re.escape(
            f"no config of {sizes} among 0 (EGL_EXT_pixel_format_float not advertised)"
        )
    if name.endswith(("-compose", "-read")):
        reason = rf"the surface does not offer format {vulkan} for sRGB among \d+ formats; format {vulkan}"
        # A Vulkan read row opens its reader window before the surface refuses the format, so it ends with the
        # census; a row that fails before a window opens has none, and a compose row never has one.
        return reason + CENSUS if name.endswith("-read") else reason
    return (
        rf"AHardwareBuffer_allocate returned -?\d+ \(isSupported 0, RGBA_8888 1\); format {vulkan}"
    )


def evaluate_withheld(report: Report) -> list[str]:
    """What is wrong with the report of a guest whose host cannot render to the two formats."""
    problems = layout_problems(report)
    if report.final is None:
        return problems
    required = required_rows()
    failing = sum(1 for name in required if withheld_reason(name) is not None)
    if report.final != ("FAIL", len(required), failing):
        problems.append(f"the last line is not FAIL: {len(required)} rows, {failing} failed")
    if report.exit_status != 1:
        problems.append(f"the tool exited {report.exit_status}, not 1")
    for outcome, name, seen in report.rows:
        if name not in required:
            continue  # layout_problems() has named it.
        reason = withheld_reason(name)
        if reason is None:
            if outcome != "PASS":
                problems.append(f"{name} FAIL: {seen}")
        elif outcome != "FAIL":
            problems.append(f"{name} passed on a host that cannot render to its format")
        else:
            match = re.fullmatch(reason, seen)
            # A fence left open on a host that cannot render is still a leak: the census must not grow.
            if match is None or (match.lastindex and int(match.group(2)) > int(match.group(1))):
                problems.append(f"{name} failed for another reason: {seen}")
    problems += [f"{showing.row} showed a window" for showing in report.showing]
    problems += [
        f"{name} began to read a window although its format is withheld"
        for name in report.reading
        if name not in CONTROL_READ_ROWS
    ]
    problems += [
        f"{name} passed without reading"
        for outcome, name, _ in report.rows
        if name in CONTROL_READ_ROWS and outcome == "PASS" and name not in report.reading
    ]
    for outcome, name, seen in report.rows:
        if name in CONTROL_READ_ROWS and outcome == "PASS":
            problem = read_row_problem(name, seen)
            if problem:
                problems.append(problem)
    return problems


def summary(report: Report, screens: collections.abc.Mapping[str, str]) -> str:
    lines = [f"{outcome} {name}: {seen}" for outcome, name, seen in report.rows]
    lines += [
        f"screen of {name}: {problem or 'the six patches'}" for name, problem in screens.items()
    ]
    passed = sum(1 for outcome, _, _ in report.rows if outcome == "PASS")
    lines.append(f"{passed} of {len(report.rows)} rows passed ({len(required_rows())} required)")
    return "\n".join(lines)


def judge_screen(showing: Showing, width: int, height: int, frame: bytes) -> str:
    """What is wrong with the patch centres of a BGRX frame; the empty string when they are right."""
    if (width, height) != (showing.width, showing.height):
        return f"the screen is {width}x{height}, the window {showing.width}x{showing.height}"
    y = showing.top + showing.patch_height // 2
    if y >= height:
        return f"the screen's {height} lines do not reach the patches at line {y}"
    wrong = []
    for index, wanted in enumerate(patches_of(showing.row)):
        x = index * width // len(PATCHES) + width // (2 * len(PATCHES))
        offset = (y * width + x) * 4
        got = (frame[offset + 2], frame[offset + 1], frame[offset])
        if any(abs(seen - expected) > TOLERANCE for seen, expected in zip(got, wanted)):
            wrong.append(f"patch {index} is {got}, not {wanted}")
    return "; ".join(wrong)


def grab_screen(port: int, seconds: float = 30) -> tuple[int, int, bytes]:
    """One whole frame of the launcher's VNC display, as BGRX bytes, within the given seconds."""
    deadline = time.monotonic() + seconds
    with socket.create_connection(("127.0.0.1", port), timeout=seconds) as connection:

        def read(count: int) -> bytes:
            # The deadline is of the whole exchange and is checked at every receive: a server that keeps sending
            # bells, or a byte at a time, never lets a single receive time out.
            data = bytearray()
            while len(data) < count:
                left = deadline - time.monotonic()
                if left <= 0:
                    raise rfb.RfbError(f"no whole frame within {seconds:g} s")
                connection.settimeout(left)
                try:
                    chunk = connection.recv(count - len(data))
                except TimeoutError:
                    continue  # The deadline has passed.
                if not chunk:
                    raise rfb.RfbError("the server closed the connection")
                data += chunk
            return bytes(data)

        width, height, _ = rfb.handshake(read, connection.sendall)
        # SetPixelFormat (32 bits, little endian, red at bit 16), SetEncodings (raw), the whole frame.
        connection.sendall(
            struct.pack(">BxxxBBBBHHHBBBxxx", 0, 32, 24, 0, 1, 255, 255, 255, 16, 8, 0)
        )
        connection.sendall(struct.pack(">BxHi", 2, 1, 0))
        connection.sendall(rfb.update_request(False, 0, 0, width, height))
        frame = bytearray(width * height * 4)
        received = 0
        while received < width * height:
            message = read(1)[0]
            if message == 2:  # Bell
                continue
            if message == 3:  # ServerCutText
                read(struct.unpack(">3xI", read(7))[0])
                continue
            if message != 0:
                raise rfb.RfbError(f"unexpected server message {message}")
            (rectangles,) = struct.unpack(">xH", read(3))
            for _ in range(rectangles):
                x, y, wide, high, encoding = struct.unpack(">HHHHi", read(12))
                if encoding != 0 or x + wide > width or y + high > height:
                    raise rfb.RfbError(
                        f"unexpected rectangle {x},{y} {wide}x{high} encoding {encoding}"
                    )
                data = read(wide * high * 4)
                for line in range(high):
                    start = ((y + line) * width + x) * 4
                    frame[start : start + wide * 4] = data[line * wide * 4 : (line + 1) * wide * 4]
                received += wide * high
    return width, height, bytes(frame)


def read_screen(
    showing: Showing, port: int, seconds: float = GRAB_SECONDS, tool_deadline: float | None = None
) -> str:
    """The screen's judgment once it shows the patches, or its last one at the deadline.

    The deadline is `seconds` from now or the tool's own (a time.monotonic() value), whichever is earlier; no grab
    starts, and no sleep lasts, past it.
    """
    deadline = time.monotonic() + seconds
    if tool_deadline is not None:
        deadline = min(deadline, tool_deadline)
    problem = "no time was left to read the screen"
    while True:
        left = deadline - time.monotonic()
        if left <= 0:
            return problem
        try:
            problem = judge_screen(showing, *grab_screen(port, min(30.0, left)))
        except (OSError, rfb.RfbError) as error:
            problem = f"no frame from the VNC display: {error}"
        left = deadline - time.monotonic()
        if not problem or left <= 0:
            return problem
        time.sleep(min(2.0, left))


def run_tool(
    command: list[str],
    screen: collections.abc.Callable[[Showing, float], str],
    seconds: float = TOOL_SECONDS,
) -> tuple[Report, dict[str, str]]:
    """Runs the tool, reading the screen at each SHOWING line and then answering it.

    `screen` gets the line's row and the tool's deadline (a time.monotonic() value) and must not outlast it.
    """
    process = subprocess.Popen(
        command,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        errors="replace",
    )
    lines: queue.Queue[str | None] = queue.Queue()
    errors: list[str] = []

    def forward() -> None:
        for line in process.stdout:
            lines.put(line)
        lines.put(None)

    readers = [
        threading.Thread(target=forward, daemon=True),
        threading.Thread(target=lambda: errors.extend(process.stderr), daemon=True),
    ]
    for reader in readers:
        reader.start()
    output: list[str] = []
    screens: dict[str, str] = {}
    deadline = time.monotonic() + seconds
    try:
        while True:
            try:
                line = lines.get(timeout=max(0.0, deadline - time.monotonic()))
            except queue.Empty:
                raise Failure(f"the tool did not finish within {seconds:.0f} s") from None
            if line is None:
                break
            output.append(line)
            print(line, end="", flush=True)
            showing = showing_of(line.rstrip("\n"))
            if showing:
                screens[showing.row] = screen(showing, deadline)
                try:
                    process.stdin.write("\n")
                    process.stdin.flush()
                except OSError:
                    pass  # The tool gave up waiting; its lines say what happened.
        status = process.wait(timeout=max(1.0, deadline - time.monotonic()))
    finally:
        if process.poll() is None:
            process.kill()
            process.wait(timeout=30)
        for reader in readers:
            reader.join(timeout=10)
        for stream in (process.stdin, process.stdout, process.stderr):
            try:
                stream.close()
            except OSError:
                pass
    text = "".join(errors).strip()
    if text:
        print("stderr:\n" + text, file=sys.stderr)
    if status != 0:
        # The tool's own status is the marker's; a non-zero adb status is adb's (device gone, transport error).
        raise Failure(f"adb shell exited {status}: {text[-300:]}")
    return parse("".join(output)), screens


def read_log(device: guest_proc.Device, pids: list[int]) -> tuple[str | None, list[str]]:
    """The log of the tool's processes, or None and why it could not be read."""
    parts = []
    try:
        for pid in pids:
            # Not Device.shell(), which drops adb's own status: a log that was not read is not an empty one.
            ran = device.run("-s", device.serial, "shell", f"logcat -d --pid={pid}", timeout=60)
            if ran.returncode != 0:
                return None, [
                    f"the log of {TOOL} was not read: adb shell exited {ran.returncode}: "
                    f"{ran.stderr.strip()[-300:]}"
                ]
            parts.append(ran.stdout.strip())
    except (subprocess.TimeoutExpired, OSError, UnicodeError) as problem:
        return None, [f"the log of {TOOL} was not read: {problem}"]
    return "\n".join(parts), []


def check(device: guest_proc.Device, vnc_port: int, withheld: bool = False) -> None:
    print(f"guest: {device.shell('getprop ro.build.fingerprint')}")
    # A screen that is off shows no layer.
    device.shell("input keyevent KEYCODE_WAKEUP")
    device.shell("svc power stayon true")
    command = [
        device.adb,
        "-s",
        device.serial,
        "shell",
        f"{TOOL} --hold-seconds {HOLD_SECONDS}; echo {EXIT_MARKER}$?",
    ]
    report, screens = run_tool(
        command, lambda showing, deadline: read_screen(showing, vnc_port, tool_deadline=deadline)
    )
    print("-- report --\n" + summary(report, screens))
    problems = evaluate_withheld(report) if withheld else evaluate(report, screens)
    log, unread = read_log(device, sorted(set(report.probes)))
    problems += unread + lock_problems(report, log)
    command = f"{JAVA_TOOL}{' --without-wide' if withheld else ''}; echo {EXIT_MARKER}$?"
    try:
        # Not Device.shell(), which drops adb's own status: the exit marker is the guest's alone.
        ran = device.run("-s", device.serial, "shell", command, timeout=JAVA_SECONDS)
        if ran.returncode != 0:
            problems.append(
                f"{JAVA_TOOL}: adb shell exited {ran.returncode}: {ran.stderr.strip()[-300:]}"
            )
        java = parse(ran.stdout.strip())
    except (Failure, subprocess.TimeoutExpired, OSError, UnicodeError) as problem:
        # Beside what the first tool's run already found, which must be reported whatever this one does.
        problems.append(f"{JAVA_TOOL}: {problem}")
    else:
        print(
            "-- Java report --\n"
            + "\n".join(f"{outcome} {name}: {seen}" for outcome, name, seen in java.rows)
        )
        problems += evaluate_java(java, withheld)
    if problems:
        raise Failure("; ".join(problems))


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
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
        default=slot_ports.slot_port(slot_ports.ADB_OFFSET, DEFAULT_ADB_PORT),
        help="loopback port the launcher forwards adbd to (default: the guest slot's first port)",
    )
    parser.add_argument(
        "--vnc-port",
        type=int,
        default=slot_ports.slot_port(VNC_OFFSET, DEFAULT_VNC_PORT),
        help="loopback port of the launcher's VNC display (default: the guest slot's second port)",
    )
    parser.add_argument(
        "--expect-withheld",
        action="store_true",
        help="the host cannot render to the two formats: require that the guest offers neither",
    )
    parser.add_argument("--cpus", type=int, default=4)
    parser.add_argument("--boot-timeout", type=int, default=900)
    return parser


def main() -> int:
    options = build_parser().parse_args()
    adb = shutil.which(options.adb) or options.adb
    guest: subprocess.Popen | None = None
    for name in guest_proc.TERMINATION_SIGNALS:
        signal.signal(name, guest_proc.terminate_on_signal)
    with tempfile.TemporaryDirectory(prefix="android-wide-render-targets-") as scratch_name:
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
                    "vnc",
                    "--vnc-port",
                    str(options.vnc_port),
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
            check(device, options.vnc_port, options.expect_withheld)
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
