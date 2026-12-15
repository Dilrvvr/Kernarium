#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The 10-bit and half-float runner's reading of what the image's check prints.

run_android_wide_render_targets.py runs kernarium_wide_render_targets in an
Android guest, reads its lines and judges the screen at each of its compose
rows, then runs kernarium_image_reader and reads its lines. The fixtures in
wide_render_targets_output/ are the tools' output as guests printed it, each
with the exit marker the runner's shell wrapper appends: of the first tool, an
image that offers both formats, a guest that offers neither and the 8-bit
control run; of the Java one, its run and its run without the wide rows. A line
that no guest has printed yet is marked as such in its fixture. The fixtures
hold the lines alone, so they prove the reading of the lines and not the screen.
Every way a run can be wrong is a failure of the runner and not a pass; the
screen's judgment, the frame it is read from and the line-by-line exchange with
the tool are checked against a frame, a display server and a tool made here, and
the use of adb for the log and the Java step against an adb made here.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import contextlib
import importlib.util
import io
from pathlib import Path
import re
import shlex
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

HERE = Path(__file__).resolve().parent
SCRIPT = HERE.parents[1] / "integration/android/run_android_wide_render_targets.py"
FIXTURES = HERE / "wide_render_targets_output"
sys.path.insert(0, str(SCRIPT.parent))
SPEC = importlib.util.spec_from_file_location("run_android_wide_render_targets", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
runner = importlib.util.module_from_spec(SPEC)
# Dataclasses resolve their annotations through sys.modules.
sys.modules[SPEC.name] = runner
SPEC.loader.exec_module(runner)

ROWS = 37
FAILING_WITHHELD = 25
SUMMARY = f"PASS: {ROWS} rows, 0 failed\n"


def fixture(name: str) -> str:
    """The captured output. A line that starts with "# " is a note about the capture, not the tool's."""
    return "".join(
        line
        for line in (FIXTURES / name).read_text().splitlines(keepends=True)
        if not line.startswith("# ")
    )


def good_screens(report) -> dict[str, str]:
    return {showing.row: "" for showing in report.showing}


def problems(text: str, screens: dict[str, str] | None = None) -> list[str]:
    report = runner.parse(text)
    return runner.evaluate(report, good_screens(report) if screens is None else screens)


def replacing(text: str, prefix: str, new: str) -> str:
    """The output with the one line that starts with `prefix` replaced (removed when `new` is empty)."""
    lines = text.splitlines(keepends=True)
    (index,) = [number for number, line in enumerate(lines) if line.startswith(prefix)]
    lines[index] = new
    return "".join(lines)


def swapping(text: str, first: str, second: str) -> str:
    """The output with the two rows' lines in each other's place."""
    lines = text.splitlines(keepends=True)
    (one,) = [
        number
        for number, line in enumerate(lines)
        if line.startswith((f"PASS {first}:", f"FAIL {first}:"))
    ]
    (other,) = [
        number
        for number, line in enumerate(lines)
        if line.startswith((f"PASS {second}:", f"FAIL {second}:"))
    ]
    lines[one], lines[other] = lines[other], lines[one]
    return "".join(lines)


def java_fixture(withheld: bool = False) -> str:
    return fixture("java-without-formats.txt" if withheld else "java-with-formats.txt")


def frame_of(width: int, height: int, colours) -> bytearray:
    """A BGRX frame with the runner's patches, side by side, on every line."""
    line = bytearray()
    for x in range(width):
        red, green, blue = colours[min(x * len(colours) // width, len(colours) - 1)]
        line += bytes((blue, green, red, 0))
    return line * height


class OutputTests(unittest.TestCase):
    def test_a_guest_that_offers_both_formats_passes(self) -> None:
        report = runner.parse(fixture("with-formats.txt"))
        self.assertEqual([name for _, name, _ in report.rows], runner.required_rows())
        self.assertEqual(len(runner.required_rows()), ROWS)
        self.assertEqual(
            [showing.row for showing in report.showing],
            [name for name in runner.required_rows() if name.endswith("-compose")],
        )
        self.assertEqual(
            report.showing[0], runner.Showing("egl-rgba1010102-compose", 720, 1280, 200, 100)
        )
        self.assertEqual(report.final, ("PASS", ROWS, 0))
        self.assertEqual(report.exit_status, 0)
        self.assertEqual(report.reading, list(runner.READ_ROWS))
        self.assertEqual(
            runner.READ_ROWS,
            (
                "egl-rgba1010102-read",
                "egl-rgba16f-read",
                "vulkan-rgba1010102-read",
                "vulkan-rgba16f-read",
                "egl-rgba16f-padded-read",
                "egl-rgba8888-read",
                "yuv420-read",
            ),
        )
        self.assertEqual(runner.required_rows()[-7:], list(runner.READ_ROWS))
        # One extra unlock a read row, each from the tool's one process.
        self.assertEqual(len(report.probes), len(runner.READ_ROWS))
        self.assertEqual(len(set(report.probes)), 1)
        self.assertEqual(runner.evaluate(report, good_screens(report)), [])

    def test_a_guest_that_offers_neither_fails_every_row_of_the_formats(self) -> None:
        found = problems(fixture("without-formats.txt"))
        self.assertIn("the last line says FAIL", found)
        failing = [
            name for name in runner.required_rows() if runner.withheld_reason(name) is not None
        ]
        self.assertEqual(len(failing), FAILING_WITHHELD)
        for name in failing:
            self.assertTrue(any(problem.startswith(f"{name} FAIL: ") for problem in found), name)

    def test_the_control_run_is_not_a_proof(self) -> None:
        found = problems(fixture("control.txt"))
        self.assertIn("the row egl-rgba16f-draw has no line", found)
        self.assertTrue(
            any(
                problem.startswith("rows the runner does not know: egl-rgba8888-clear")
                for problem in found
            ),
            found,
        )

    def test_a_failed_row_under_a_passing_summary(self) -> None:
        text = replacing(
            fixture("with-formats.txt"),
            "PASS vulkan-rgba16f-draw:",
            "FAIL vulkan-rgba16f-draw: case 2 read 1; format 97\n",
        )
        found = problems(text)
        self.assertIn("vulkan-rgba16f-draw FAIL: case 2 read 1; format 97", found)
        self.assertTrue(
            any(f"the last line counts {ROWS} rows and 0 failed" in problem for problem in found)
        )

    def test_a_passing_summary_that_counts_failures(self) -> None:
        text = replacing(
            fixture("with-formats.txt"),
            "PASS vulkan-rgba16f-draw:",
            "FAIL vulkan-rgba16f-draw: case 2 read 1; format 97\n",
        )
        text = text.replace(SUMMARY, f"PASS: {ROWS} rows, 1 failed\n")
        self.assertIn("the last line says PASS with 1 rows failed", problems(text))

    def test_a_config_row_that_failed(self) -> None:
        text = replacing(
            fixture("with-formats.txt"),
            "PASS config-first-rgb888:",
            "FAIL config-first-rgb888: the first config's native visual is not 2\n",
        )
        self.assertIn(
            "config-first-rgb888 FAIL: the first config's native visual is not 2", problems(text)
        )
        self.assertIn(
            "the row config-attributes-rgba16f has no line",
            problems(replacing(fixture("with-formats.txt"), "PASS config-attributes-rgba16f:", "")),
        )

    def test_a_missing_and_a_repeated_row(self) -> None:
        text = fixture("with-formats.txt")
        self.assertIn(
            "the row egl-rgba16f-sample has no line",
            problems(replacing(text, "PASS egl-rgba16f-sample:", "")),
        )
        row = next(
            line
            for line in text.splitlines(keepends=True)
            if line.startswith("PASS egl-rgba16f-sample:")
        )
        self.assertIn(
            "egl-rgba16f-sample was printed 2 times",
            problems(replacing(text, "PASS egl-rgba16f-sample:", row + row)),
        )

    def test_rows_out_of_the_tools_order(self) -> None:
        rows = runner.required_rows()
        evaluations = (
            ("with-formats.txt", problems),
            ("without-formats.txt", lambda text: runner.evaluate_withheld(runner.parse(text))),
        )
        for name, evaluate in evaluations:
            # The first and the last row, the first two, the first and an RGBA read row, and the last two.
            for first, second in (
                (0, len(rows) - 1),
                (0, 1),
                (0, len(rows) - 2),
                (len(rows) - 2, len(rows) - 1),
            ):
                with self.subTest(capture=name, first=rows[first], second=rows[second]):
                    self.assertEqual(
                        evaluate(swapping(fixture(name), rows[first], rows[second])),
                        [
                            f"the rows are out of order: row {first + 1} is {rows[second]}, "
                            f"not {rows[first]}"
                        ],
                    )
        # A row that is missing is named as that, not as the disorder it leaves.
        found = problems(replacing(fixture("with-formats.txt"), "PASS config-first-rgb888:", ""))
        self.assertFalse([problem for problem in found if "out of order" in problem], found)

    def test_the_exit_status_must_match(self) -> None:
        text = fixture("with-formats.txt")
        self.assertIn(
            "the tool exited 1 but its last line says PASS",
            problems(replacing(text, runner.EXIT_MARKER, f"{runner.EXIT_MARKER}1\n")),
        )
        self.assertIn(
            "the exit status of the tool was not read",
            problems(replacing(text, runner.EXIT_MARKER, "")),
        )

    def test_a_tool_that_did_not_finish(self) -> None:
        text = replacing(fixture("with-formats.txt"), "PASS: ", "")
        self.assertEqual(problems(text), ["the tool printed no last line (it did not finish)"])

    def test_a_read_row_that_failed_or_passed_without_reading(self) -> None:
        text = fixture("with-formats.txt")
        failed = replacing(
            text, "PASS vulkan-rgba16f-read:", "FAIL vulkan-rgba16f-read: patch 0 is (0, 0, 0)\n"
        )
        self.assertIn("vulkan-rgba16f-read FAIL: patch 0 is (0, 0, 0)", problems(failed))
        for row in runner.READ_ROWS:
            with self.subTest(row=row):
                self.assertIn(
                    f"{row} passed without reading its window",
                    problems(replacing(text, f"READING {row}", "")),
                )

    def test_a_read_row_that_passed_must_say_what_it_read_and_judged(self) -> None:
        text = fixture("with-formats.txt")
        lines = {
            row: next(
                line for line in text.splitlines(keepends=True) if line.startswith(f"PASS {row}:")
            )
            for row in runner.READ_ROWS
            if row != "yuv420-read"
        }
        for row, line in lines.items():
            with self.subTest(row=row, what="a fence"):
                self.assertEqual(problems(text), [])
                for broken in (
                    re.sub(r"\d+ with an acquire fence", "0 with an acquire fence", line),
                    re.sub(r"\d+ with an acquire fence", "images without a fence", line),
                ):
                    self.assertEqual(
                        problems(replacing(text, f"PASS {row}:", broken)),
                        [f"{row} passed without an image that carried an acquire fence"],
                    )
            with self.subTest(row=row, what="its drained frames"):
                for broken in (
                    re.sub(r"\d+ frames drained in", "0 frames drained in", line),
                    re.sub(r"\d+ frames drained in \d+ listener calls[^,]*, ", "", line),
                ):
                    self.assertEqual(
                        problems(replacing(text, f"PASS {row}:", broken)),
                        [f"{row} passed without draining the frames its reader queued"],
                    )
            with self.subTest(row=row, what="its fences closed"):
                for broken in (
                    re.sub(
                        r"\d+ sync files open before the window and \d+ after",
                        "0 sync files open before the window and 3 after",
                        line,
                    ),
                    re.sub(
                        r"\d+ sync files open before the window and \d+ after",
                        "2 sync files open before the window and 3 after",
                        line,
                    ),
                    re.sub(
                        r", \d+ sync files open before the window and \d+ after it closed", "", line
                    ),
                ):
                    self.assertEqual(
                        problems(replacing(text, f"PASS {row}:", broken)),
                        [f"{row} passed without closing the fence of every frame it drained"],
                    )
            with self.subTest(row=row, what="its judgment"):
                if "rgba1010102" in row:
                    cut = line.replace(
                        "refused the plane (-10004) after the lock", "refused the plane (-30003)"
                    )
                    expected = (
                        f"{row} passed without the plane's refusal (-10004) after a successful lock"
                    )
                else:
                    cut = line.replace("patches (", "pictures (")
                    expected = f"{row} passed without judging patches"
                    if row == runner.PADDED_ROW:
                        expected += " and the last pixel"
                self.assertEqual(problems(replacing(text, f"PASS {row}:", cut)), [expected])

    def test_an_rgba_read_row_must_report_the_planes_layout(self) -> None:
        text = fixture("with-formats.txt")
        for row, pixel in (
            ("egl-rgba16f-read", 8),
            ("vulkan-rgba16f-read", 8),
            ("egl-rgba8888-read", 4),
        ):
            line = next(
                line for line in text.splitlines(keepends=True) if line.startswith(f"PASS {row}:")
            )
            plane = f"NDK plane row stride {720 * pixel}, pixel stride {pixel}, length {720 * 400 * pixel}"
            self.assertIn(plane, line)
            # What the unchanged NDK answered for half-float, a stride in pixels, and a length short of the image.
            for broken in (
                "NDK plane row stride 720, pixel stride 1, length 288000",
                # One digit too many, which holds the right line as its beginning (length 23040001).
                plane + "1",
                plane.replace(f"row stride {720 * pixel}", "row stride 720"),
                plane.replace(f"pixel stride {pixel}", "pixel stride 2"),
                plane.replace(f"length {720 * 400 * pixel}", f"length {720 * 399 * pixel}"),
            ):
                with self.subTest(row=row, plane=broken):
                    self.assertEqual(
                        problems(replacing(text, f"PASS {row}:", line.replace(plane, broken))),
                        [f"{row} passed without the plane '{plane}'"],
                    )

    def test_the_padded_read_row_must_report_rows_longer_than_its_pixels(self) -> None:
        text = fixture("with-formats.txt")
        row = "egl-rgba16f-padded-read"
        line = next(
            line for line in text.splitlines(keepends=True) if line.startswith(f"PASS {row}:")
        )
        sizes = "hardware buffer format 22 721x401 stride {} pixels, NDK plane row stride {}, pixel stride 8, length {}"
        captured = sizes.format(724, 5792, 2322592)
        self.assertIn(captured, line)

        def read(replacement: str) -> list[str]:
            return problems(replacing(text, f"PASS {row}:", line.replace(captured, replacement)))

        # How far the rows are padded is the allocator's choice.
        for stride in (722, 723, 736):
            with self.subTest(stride=stride):
                self.assertEqual(read(sizes.format(stride, 8 * stride, 8 * stride * 401)), [])
        for what, stride, row_stride, length in (
            ("rows as long as the pixels", 721, 5768, 5768 * 401),
            ("a stride short of the width", 720, 5760, 5760 * 401),
            ("a row stride of the width", 724, 5768, 5768 * 401),
            ("a row stride in pixels", 724, 724, 724 * 401),
            ("a length of one row less", 724, 5792, 5792 * 400),
            ("a length of the pixels alone", 724, 5792, 721 * 8 * 401),
            ("one digit too many", 724, 5792, 23225921),
        ):
            with self.subTest(what=what):
                self.assertEqual(
                    read(sizes.format(stride, row_stride, length)),
                    [
                        f"{row} passed with a stride of {stride} pixels, a row stride of {row_stride} and "
                        f"a length of {length}, which are not those of padded rows"
                    ],
                )
        missing = f"{row} passed without the plane of a 721x401 half-float buffer"
        for what, replacement in (
            ("the size of the other rows", captured.replace("721x401", "720x400")),
            ("another pixel stride", captured.replace("pixel stride 8", "pixel stride 4")),
            ("no plane", ""),
        ):
            with self.subTest(what=what):
                self.assertEqual(read(replacement), [missing])
        for what, broken in (
            ("no last pixel", line.replace(", last pixel (0,255,0)", "")),
            (
                "its neighbours' colour",
                line.replace("last pixel (0,255,0)", "last pixel (255,128,0)"),
            ),
            ("another colour", line.replace("last pixel (0,255,0)", "last pixel (0,0,0)")),
            ("a longer one", line.replace("last pixel (0,255,0)", "last pixel (0,255,0)9")),
        ):
            with self.subTest(what=what):
                self.assertNotEqual(broken, line)
                self.assertEqual(
                    problems(replacing(text, f"PASS {row}:", broken)),
                    [f"{row} passed without judging patches and the last pixel"],
                )

    def test_the_yuv_read_row_must_read_every_sample_of_three_planes(self) -> None:
        text = fixture("with-formats.txt")
        line = next(
            line for line in text.splitlines(keepends=True) if line.startswith("PASS yuv420-read:")
        )
        for old, new in (
            (", every sample as written", ""),
            ("planes 3", "planes 1"),
            ("image format 842094169", "image format 35"),
            ("plane 0 pixel stride 1 ", "plane 0 pixel stride 2 "),
            (
                "plane 0 pixel stride 1 row stride 736 length 294384",
                "plane 0 pixel stride 1 row stride 720 length 288000",
            ),
            (
                "plane 2 pixel stride 1 row stride 368 length 73592",
                "plane 2 pixel stride 1 row stride 368 length 73528",
            ),
        ):
            with self.subTest(new=new):
                self.assertEqual(
                    problems(replacing(text, "PASS yuv420-read:", line.replace(old, new))),
                    ["yuv420-read passed without every sample of the three planes of a YV12 image"],
                )

    def test_every_reader_must_have_released_its_locks(self) -> None:
        report = runner.parse(fixture("with-formats.txt"))
        said = "12-08 10:00:00.000  4242  4242 E kernarium_wide_render_targets: Buffer was not locked.\n"
        self.assertEqual(runner.lock_problems(report, said * 7), [])
        # A reader that locked twice and unlocked once: its probe releases the second lock, and nothing is logged.
        for lines in (6, 8, 0):
            with self.subTest(lines=lines):
                found = runner.lock_problems(report, said * lines)
                self.assertEqual(len(found), 1)
                self.assertIn(f"{lines} times for 7 probes", found[0])
        fewer = runner.parse(
            fixture("with-formats.txt").replace(f"UNLOCKPROBE {report.probes[0]}\n", "", 1)
        )
        self.assertEqual(
            runner.lock_problems(fewer, said * 6),
            ["egl-rgba1010102-read passed without probing its buffer's locks"],
        )
        # A log that was not read is not an empty one: the probes alone are judged.
        self.assertEqual(runner.lock_problems(report, None), [])
        self.assertEqual(
            runner.lock_problems(fewer, None),
            ["egl-rgba1010102-read passed without probing its buffer's locks"],
        )

    def test_every_probe_belongs_to_its_read_row(self) -> None:
        text = fixture("with-formats.txt")
        report = runner.parse(text)
        self.assertEqual(report.probed, list(runner.READ_ROWS))
        self.assertEqual(
            runner.parse(fixture("without-formats.txt")).probed, list(runner.CONTROL_READ_ROWS)
        )
        probe = f"UNLOCKPROBE {report.probes[0]}\n"
        said = "E kernarium_wide_render_targets: Buffer was not locked.\n" * 7
        yuv, first = "READING yuv420-read\n", "READING egl-rgba1010102-read\n"
        self.assertIn(yuv + probe, text)
        without = text.replace(yuv + probe, yuv)
        none = "yuv420-read passed without probing its buffer's locks"
        nowhere = "1 of the probes are in no read row's lines"
        # Seven probes and seven lines in the log each time: only the place of one probe has changed.
        cases = (
            (
                "in the first read row",
                without.replace(first, first + probe),
                [none, "egl-rgba1010102-read probed its buffer's locks 2 times"],
            ),
            ("before any read row", without.replace(first, probe + first), [none, nowhere]),
            (
                "after its row's line",
                without.replace(f"PASS: {ROWS} rows", probe + f"PASS: {ROWS} rows"),
                [none, nowhere],
            ),
        )
        for where, moved, expected in cases:
            with self.subTest(where=where):
                self.assertEqual(runner.lock_problems(runner.parse(moved), said), expected)
        # A probe after one row's line and before the next READING is neither row's.
        line = next(
            line
            for line in text.splitlines(keepends=True)
            if line.startswith("PASS egl-rgba8888-read:")
        )
        between = without.replace(line, line + probe)
        self.assertEqual(runner.lock_problems(runner.parse(between), said), [none, nowhere])
        # Another row's line between a probe and its own row's line: the first row line ends the READING line.
        other = next(
            line
            for line in text.splitlines(keepends=True)
            if line.startswith("PASS egl-rgba16f-draw:")
        )
        interrupted = text.replace(other, "").replace(yuv + probe, yuv + probe + other)
        self.assertEqual(runner.lock_problems(runner.parse(interrupted), said), [none, nowhere])
        # A probe under another row's READING line, before this row's line, is neither row's either.
        crossed = (
            text.replace(first, "READING another\n")
            .replace("READING egl-rgba16f-read\n", first)
            .replace("READING another\n", "READING egl-rgba16f-read\n")
        )
        self.assertEqual(
            runner.lock_problems(runner.parse(crossed), said),
            [
                "egl-rgba1010102-read passed without probing its buffer's locks",
                "egl-rgba16f-read passed without probing its buffer's locks",
                "2 of the probes are in no read row's lines",
            ],
        )

    def test_a_probe_moved_with_its_reading_line_is_no_rows(self) -> None:
        for capture in ("with-formats.txt", "without-formats.txt"):
            with self.subTest(capture=capture):
                lines = fixture(capture).splitlines(keepends=True)
                at = lines.index("READING yuv420-read\n")
                pair = lines[at : at + 2]
                self.assertTrue(pair[1].startswith("UNLOCKPROBE "), pair)
                del lines[at : at + 2]
                first = next(
                    number for number, line in enumerate(lines) if line.startswith("READING ")
                )
                lines[first:first] = (
                    pair  # before the first read row's own pair; every row line stays
                )
                moved = runner.parse("".join(lines))
                said = "E kernarium_wide_render_targets: Buffer was not locked.\n" * len(
                    moved.probes
                )
                self.assertEqual(
                    runner.lock_problems(moved, said),
                    [
                        "yuv420-read passed without probing its buffer's locks",
                        "1 of the probes are in no read row's lines",
                    ],
                )

    def test_a_tool_that_died_after_its_probe_is_still_charged_to_the_row(self) -> None:
        text = fixture("with-formats.txt")
        at = text.index("READING yuv420-read\n")
        kept = text[: text.index("PASS yuv420-read:", at)]
        self.assertIn("UNLOCKPROBE ", kept[at:])
        self.assertEqual(
            problems(kept + f"{runner.EXIT_MARKER}139\n"),
            [
                "yuv420-read FAIL: the tool died of SIGSEGV (exit status 139) during this row, "
                "which it had begun to read"
            ],
        )

    def test_a_tool_that_left_for_a_stalled_listener_failed_that_row(self) -> None:
        text = fixture("with-formats.txt")
        stalled = (
            "FAIL egl-rgba16f-read: the reader's listener was still inside a callback after the quiet wait "
            "of 3 s: the images and the reader were not deleted under it, and the tool leaves without "
            "teardown; config 97 (16/16/16/16 float), window format 22\n"
        )
        kept = text[: text.index("PASS egl-rgba16f-read:")] + stalled
        found = problems(kept + "FAIL: 31 rows, 1 failed\n" + f"{runner.EXIT_MARKER}1\n")
        self.assertIn(
            "egl-rgba16f-read FAIL: the reader's listener was still inside a callback after the quiet "
            "wait of 3 s: the images and the reader were not deleted under it, and the tool leaves "
            "without teardown; config 97 (16/16/16/16 float), window format 22",
            found,
        )
        self.assertTrue(any("vulkan-rgba16f-read" in problem for problem in found), found)

    def test_a_tool_that_died_in_a_read_row_failed_that_row(self) -> None:
        text = fixture("with-formats.txt")
        controls = "egl-rgba8888-read, yuv420-read"
        later_rows = f"egl-rgba16f-padded-read, {controls}"
        for row, later in (
            ("egl-rgba16f-read", f"vulkan-rgba1010102-read, vulkan-rgba16f-read, {later_rows}"),
            ("vulkan-rgba16f-read", later_rows),
            ("egl-rgba16f-padded-read", controls),
            ("yuv420-read", None),
        ):
            for status, name in ((134, "SIGABRT"), (139, "SIGSEGV")):
                with self.subTest(row=row, status=status):
                    kept = text[: text.index(f"READING {row}") + len(f"READING {row}\n")]
                    found = problems(kept + f"{runner.EXIT_MARKER}{status}\n")
                    expected = [
                        f"{row} FAIL: the tool died of {name} (exit status {status}) during this row, "
                        f"which it had begun to read"
                    ]
                    if later:
                        expected.append(f"not run, the tool had died: {later}")
                    self.assertEqual(found, expected)

    def test_a_tool_that_died_is_charged_to_the_row_it_was_reading_last(self) -> None:
        text = replacing(fixture("with-formats.txt"), "PASS egl-rgba1010102-read:", "")
        kept = text[: text.index("READING egl-rgba16f-read") + len("READING egl-rgba16f-read\n")]
        self.assertEqual(
            problems(kept + f"{runner.EXIT_MARKER}134\n")[0],
            "egl-rgba16f-read FAIL: the tool died of SIGABRT (exit status 134) during this row, "
            "which it had begun to read",
        )

    def test_a_tool_that_died_names_the_failures_before_it(self) -> None:
        text = replacing(
            fixture("with-formats.txt"),
            "PASS vulkan-rgba16f-draw:",
            "FAIL vulkan-rgba16f-draw: case 2 read 1; format 97\n",
        )
        kept = text[
            : text.index("READING vulkan-rgba1010102-read")
            + len("READING vulkan-rgba1010102-read\n")
        ]
        self.assertEqual(
            problems(kept + f"{runner.EXIT_MARKER}134\n")[:2],
            [
                "vulkan-rgba1010102-read FAIL: the tool died of SIGABRT (exit status 134) during this row, "
                "which it had begun to read",
                "vulkan-rgba16f-draw FAIL: case 2 read 1; format 97",
            ],
        )

    def test_a_death_is_the_rows_not_the_pixel_reads(self) -> None:
        # A signal in the judge or the teardown, after the plane was read, ends the tool before the row's line
        # as well: all the runner knows is the row. It must not say where in the row.
        text = fixture("with-formats.txt")
        kept = text[: text.index("READING yuv420-read") + len("READING yuv420-read\n")]
        found = problems(kept + f"{runner.EXIT_MARKER}139\n")
        self.assertEqual(len(found), 1)
        self.assertIn("yuv420-read FAIL: the tool died of SIGSEGV", found[0])
        for words in ("while it read", "in the lock", "reading the pixels"):
            self.assertNotIn(words, found[0])

    def test_the_signals_are_the_guests_not_the_hosts(self) -> None:
        # The guest is Linux on arm64. The host's numbering differs: 7 is SIGEMT here and SIGBUS there.
        expected = (
            "SIGHUP SIGINT SIGQUIT SIGILL SIGTRAP SIGABRT SIGBUS SIGFPE SIGKILL SIGUSR1 SIGSEGV SIGUSR2 "
            "SIGPIPE SIGALRM SIGTERM SIGSTKFLT SIGCHLD SIGCONT SIGSTOP SIGTSTP SIGTTIN SIGTTOU SIGURG "
            "SIGXCPU SIGXFSZ SIGVTALRM SIGPROF SIGWINCH SIGIO SIGPWR SIGSYS"
        ).split()
        for number, name in enumerate(expected, 1):
            with self.subTest(number=number):
                self.assertEqual(runner.signal_name(128 + number), name)
        for number, name in ((7, "SIGBUS"), (10, "SIGUSR1"), (12, "SIGUSR2"), (31, "SIGSYS")):
            self.assertEqual(runner.signal_name(128 + number), name)
        self.assertEqual(runner.signal_name(128 + 40), "signal 40")
        text = fixture("with-formats.txt")
        kept = text[: text.index("READING egl-rgba16f-read") + len("READING egl-rgba16f-read\n")]
        self.assertIn(
            "died of SIGBUS (exit status 135)", problems(kept + f"{runner.EXIT_MARKER}135\n")[0]
        )

    def test_a_death_that_is_not_in_a_read_row_is_an_unfinished_tool(self) -> None:
        text = fixture("with-formats.txt")
        unfinished = ["the tool printed no last line (it did not finish)"]
        # Dead before any read row, in a row with no READING line, with an ordinary status, or after the last row.
        before = text[: text.index("READING egl-rgba1010102-read")]
        self.assertEqual(problems(before + f"{runner.EXIT_MARKER}134\n"), unfinished)
        kept = text[: text.index("READING egl-rgba16f-read") + len("READING egl-rgba16f-read\n")]
        self.assertEqual(problems(kept + f"{runner.EXIT_MARKER}1\n"), unfinished)
        self.assertEqual(problems(kept + f"{runner.EXIT_MARKER}128\n"), unfinished)
        done = replacing(text, "PASS: ", "")
        self.assertEqual(problems(done), unfinished)
        self.assertEqual(
            problems(replacing(done, runner.EXIT_MARKER, f"{runner.EXIT_MARKER}134\n")), unfinished
        )

    def test_a_line_that_is_none_of_the_tools(self) -> None:
        text = fixture("with-formats.txt")
        for broken in (
            "Segmentation fault\n" + text,
            text + "PASS egl-rgba16f-sample: again\n",
            text.replace(SUMMARY, SUMMARY + "one more\n"),
            replacing(text, runner.EXIT_MARKER, f"{runner.EXIT_MARKER}\n"),
        ):
            with self.subTest(broken=broken[:30]), self.assertRaises(runner.Failure):
                runner.parse(broken)

    def test_a_compose_row_needs_its_screen(self) -> None:
        text = fixture("with-formats.txt")
        screens = good_screens(runner.parse(text))
        self.assertIn(
            "egl-rgba16f-compose: patch 0 is black",
            problems(text, {**screens, "egl-rgba16f-compose": "patch 0 is black"}),
        )
        del screens["vulkan-rgba16f-compose"]
        self.assertIn("vulkan-rgba16f-compose: the screen was not read", problems(text, screens))
        self.assertIn(
            "vulkan-rgba16f-compose passed without showing its window",
            problems(replacing(text, "SHOWING vulkan-rgba16f-compose", "")),
        )


class WithheldTests(unittest.TestCase):
    """The run on a host that cannot render to the two formats: the guest offers neither, for that reason."""

    def evaluate(self, text: str) -> list[str]:
        return runner.evaluate_withheld(runner.parse(text))

    def test_a_guest_that_offers_neither(self) -> None:
        self.assertEqual(self.evaluate(fixture("without-formats.txt")), [])

    def test_a_guest_that_still_offers_them(self) -> None:
        found = self.evaluate(fixture("with-formats.txt"))
        self.assertIn("egl-rgba16f-clear passed on a host that cannot render to its format", found)
        self.assertIn("vulkan-rgba16f-compose showed a window", found)

    def test_the_control_reads_must_pass_where_the_formats_are_withheld(self) -> None:
        text = fixture("without-formats.txt")
        found = self.evaluate(
            replacing(text, "PASS egl-rgba8888-read:", "FAIL egl-rgba8888-read: patch 0\n")
        )
        self.assertIn("egl-rgba8888-read FAIL: patch 0", found)
        self.assertEqual(
            self.evaluate(replacing(text, "READING yuv420-read", "")),
            ["yuv420-read passed without reading"],
        )
        line = next(
            line for line in text.splitlines(keepends=True) if line.startswith("PASS yuv420-read:")
        )
        self.assertEqual(
            self.evaluate(
                replacing(text, "PASS yuv420-read:", line.replace("planes 3", "planes 1"))
            ),
            ["yuv420-read passed without every sample of the three planes of a YV12 image"],
        )

    def test_a_read_row_that_began_to_read(self) -> None:
        text = fixture("without-formats.txt")
        found = self.evaluate(
            text.replace(
                "FAIL egl-rgba16f-read:", "READING egl-rgba16f-read\nFAIL egl-rgba16f-read:"
            )
        )
        self.assertEqual(
            found, ["egl-rgba16f-read began to read a window although its format is withheld"]
        )
        text = replacing(text, "FAIL vulkan-rgba1010102-read:", "READING vulkan-rgba1010102-read\n")
        text = text.replace("kernarium-exit=1", "kernarium-exit=134")
        text = text[: text.index("FAIL: ")] + "kernarium-exit=134\n"
        self.assertTrue(
            self.evaluate(text)[0].startswith(
                "vulkan-rgba1010102-read FAIL: the tool died of SIGABRT"
            )
        )

    def test_a_row_that_failed_for_another_reason(self) -> None:
        for row, seen in (
            ("vulkan-rgba16f-sample", "Vulkan does not start: no device"),
            # An allocation that failed although the allocator supports the buffer, or any buffer at all fails.
            (
                "vulkan-rgba16f-sample",
                "AHardwareBuffer_allocate returned -12 (isSupported 1, RGBA_8888 1); format 97",
            ),
            (
                "vulkan-rgba16f-clear",
                "AHardwareBuffer_allocate returned -12 (isSupported 0, RGBA_8888 0); format 97",
            ),
            # A surface that was not asked completely, or not at all.
            ("vulkan-rgba16f-compose", "queue family 0 does not present to the surface; format 97"),
            (
                "vulkan-rgba16f-compose",
                "vkGetPhysicalDeviceSurfaceFormatsKHR returned 5 after 64 formats; format 97",
            ),
            (
                "vulkan-rgba16f-compose",
                "the surface does not offer RGBA_8888 for sRGB among 0 formats; format 97",
            ),
            (
                "vulkan-rgba16f-compose",
                "the surface does not offer format 64 for sRGB among 3 formats; format 97",
            ),
            (
                "vulkan-rgba16f-read",
                "the surface does not offer format 64 for sRGB among 3 formats; format 97",
            ),
            (
                "egl-rgba16f-read",
                "no config of 16/16/16/16 among 1 (EGL_EXT_pixel_format_float not advertised)",
            ),
            (
                "egl-rgba16f-clear",
                "no config of 16/16/16/16 among 1 (EGL_EXT_pixel_format_float not advertised)",
            ),
            ("config-attributes-rgba16f", "no config of visual 43"),
        ):
            with self.subTest(row=row, seen=seen):
                text = replacing(
                    fixture("without-formats.txt"), f"FAIL {row}:", f"FAIL {row}: {seen}\n"
                )
                self.assertEqual(self.evaluate(text), [f"{row} failed for another reason: {seen}"])

    CENSUS = ", {before} sync files open before the window and {after} after it closed"

    def with_seen(self, row: str, seen: str) -> str:
        """The withheld capture with one required row's line replaced by FAIL row: seen."""
        text = fixture("without-formats.txt")
        line = next(line for line in text.splitlines() if line.startswith(f"FAIL {row}:"))
        return text.replace(line, f"FAIL {row}: {seen}")

    def census_free(self, row: str) -> str:
        """The row's withheld reason as the capture says it, without the census."""
        line = next(
            line
            for line in fixture("without-formats.txt").splitlines()
            if line.startswith(f"FAIL {row}:")
        )
        return re.sub(
            r", \d+ sync files open before the window and \d+ after it closed$",
            "",
            line[len(f"FAIL {row}: ") :],
        )

    def test_a_vulkan_read_row_ends_with_its_census_in_the_capture(self) -> None:
        for row in ("vulkan-rgba1010102-read", "vulkan-rgba16f-read"):
            with self.subTest(row=row):
                line = next(
                    line
                    for line in fixture("without-formats.txt").splitlines()
                    if line.startswith(f"FAIL {row}:")
                )
                self.assertRegex(
                    line,
                    r"; format \d+, 0 sync files open before the window and 0 after it closed$",
                )

    def test_a_withheld_vulkan_read_row_may_carry_its_census_or_not(self) -> None:
        for row in ("vulkan-rgba1010102-read", "vulkan-rgba16f-read"):
            reason = self.census_free(row)
            for before, after in ((0, 0), (5, 0), (3, 3), (5, 4)):
                with self.subTest(row=row, before=before, after=after):
                    seen = reason + self.CENSUS.format(before=before, after=after)
                    self.assertEqual(self.evaluate(self.with_seen(row, seen)), [])
            with self.subTest(row=row, census="none"):
                self.assertEqual(self.evaluate(self.with_seen(row, reason)), [])

    def test_a_withheld_read_row_that_left_a_fence_open_failed_for_another_reason(self) -> None:
        for row in ("vulkan-rgba1010102-read", "vulkan-rgba16f-read"):
            for before, after in ((0, 1), (5, 6), (0, 12)):
                with self.subTest(row=row, before=before, after=after):
                    seen = self.census_free(row) + self.CENSUS.format(before=before, after=after)
                    self.assertEqual(
                        self.evaluate(self.with_seen(row, seen)),
                        [f"{row} failed for another reason: {seen}"],
                    )

    def test_a_withheld_read_row_with_text_that_is_not_the_census(self) -> None:
        row = "vulkan-rgba16f-read"
        reason = self.census_free(row)
        census = self.CENSUS.format(before=0, after=0)
        for tail in (
            ", one more thing",
            census + ", one more thing",
            census + census,
            census + ".",
            ", 0 sync files open before the window",
            ", x sync files open before the window and 0 after it closed",
            ", 0 sync files open before the window and 0 after it closed ",
            "; " + census[2:],
        ):
            with self.subTest(tail=tail):
                self.assertEqual(
                    self.evaluate(self.with_seen(row, reason + tail)),
                    [f"{row} failed for another reason: {reason + tail}"],
                )

    def test_only_a_vulkan_read_row_has_a_census(self) -> None:
        census = self.CENSUS.format(before=0, after=0)
        # The EGL read rows fail at their config, before a window opens; a compose row is not a read row.
        for row in (
            "egl-rgba16f-read",
            "egl-rgba1010102-read",
            "egl-rgba16f-compose",
            "vulkan-rgba16f-compose",
        ):
            with self.subTest(row=row):
                reason = self.census_free(row)
                self.assertEqual(
                    self.evaluate(self.with_seen(row, reason + census)),
                    [f"{row} failed for another reason: {reason + census}"],
                )

    def test_a_config_an_ordinary_request_gets_must_pass(self) -> None:
        text = replacing(
            fixture("without-formats.txt"),
            "PASS config-first-hwui:",
            "FAIL config-first-hwui: no config: EGL error 0x3000\n",
        )
        text = text.replace(
            f"FAIL: {ROWS} rows, {FAILING_WITHHELD} failed",
            f"FAIL: {ROWS} rows, {FAILING_WITHHELD + 1} failed",
        )
        self.assertIn("config-first-hwui FAIL: no config: EGL error 0x3000", self.evaluate(text))

    def test_the_summary_and_the_status_are_those_of_the_withheld_run(self) -> None:
        text = fixture("without-formats.txt")
        passing = text.replace(
            f"FAIL: {ROWS} rows, {FAILING_WITHHELD} failed",
            f"PASS: {ROWS} rows, {FAILING_WITHHELD} failed",
        ).replace(f"{runner.EXIT_MARKER}1", f"{runner.EXIT_MARKER}0")
        found = self.evaluate(passing)
        self.assertIn(f"the last line says PASS with {FAILING_WITHHELD} rows failed", found)
        self.assertIn(f"the last line is not FAIL: {ROWS} rows, {FAILING_WITHHELD} failed", found)
        self.assertIn("the tool exited 0, not 1", found)
        self.assertIn(
            "the tool exited 139, not 1",
            self.evaluate(text.replace(f"{runner.EXIT_MARKER}1", f"{runner.EXIT_MARKER}139")),
        )

    def test_a_missing_row_and_an_unfinished_run(self) -> None:
        text = fixture("without-formats.txt")
        self.assertIn(
            "the row egl-rgba16f-draw has no line",
            self.evaluate(replacing(text, "FAIL egl-rgba16f-draw:", "")),
        )
        self.assertEqual(
            self.evaluate(replacing(text, f"FAIL: {ROWS} rows", "")),
            ["the tool printed no last line (it did not finish)"],
        )


class JavaTests(unittest.TestCase):
    """The Java check's lines: each row must read exactly what an application reads today, half-float included."""

    def evaluate(self, text: str, withheld: bool = False) -> list[str]:
        return runner.evaluate_java(runner.parse(text), withheld)

    def test_the_rows_and_their_planes(self) -> None:
        self.assertEqual(
            list(runner.java_rows()),
            [
                "java-rgba16f-read",
                "java-rgba16f-padded-read",
                "java-rgba8888-read",
                "java-rgba1010102-read",
                "java-yuv420-read",
            ],
        )
        self.assertEqual(list(runner.java_rows(True)), ["java-rgba8888-read", "java-yuv420-read"])
        # What the guest printed is what the runner requires, each row to the last character.
        for withheld in (False, True):
            with self.subTest(withheld=withheld):
                report = runner.parse(java_fixture(withheld))
                self.assertEqual(
                    {name: seen for _, name, seen in report.rows}, runner.java_rows(withheld)
                )
                self.assertEqual(self.evaluate(java_fixture(withheld), withheld), [])
        self.assertIn(
            "image format 22 720x400, planes 1, plane 0 pixel stride 8 row stride 5760 length 2304000, "
            "patches (0,128,255) ",
            runner.java_rows()["java-rgba16f-read"],
        )
        # Rows of 721 pixels that the plane makes 722 long, read down to the last pixel.
        padded = runner.java_rows()["java-rgba16f-padded-read"]
        self.assertIn(
            "image format 22 721x401, planes 1, plane 0 pixel stride 8 row stride 5776 length 2316176, ",
            padded,
        )
        self.assertTrue(padded.endswith("(255,128,0), last pixel (0,255,0)"), padded)

    def test_any_other_layout_is_a_failure(self) -> None:
        text = java_fixture()
        for old, new in (
            ("image format 22", "image format 35"),
            ("row stride 5760", "row stride 720"),
            ("pixel stride 8", "pixel stride 1"),
            ("length 2304000", "length 288000"),
            ("row stride 2880", "row stride 3072"),
            ("pixel stride 2", "pixel stride 1"),
            ("(64,128,191)", "(64,128,190)"),
            (", every sample as written", ""),
            # The padded row: rows as long as the pixels, a length short of them, no last pixel
            # and the colour that the corner's neighbours have in its place.
            ("row stride 5776", "row stride 5768"),
            ("length 2316176", "length 2312968"),
            (", last pixel (0,255,0)", ""),
            ("last pixel (0,255,0)", "last pixel (255,128,0)"),
            # The checksum of each plane of the YUV pattern.
            ("6ece29c7", "6ece29c8"),
            ("addbcfae", "addbcfaf"),
            ("6c5f4a6e", "6c5f4a6f"),
            ("addbcfae 6c5f4a6e", "6c5f4a6e addbcfae"),
        ):
            with self.subTest(old=old, new=new):
                found = self.evaluate(text.replace(old, new, 1))
                self.assertEqual(len(found), 1, found)
                self.assertIn(" read '", found[0])

    def test_rows_counts_and_status(self) -> None:
        text = java_fixture()
        failed = replacing(text, "PASS java-rgba16f-read:", "FAIL java-rgba16f-read: no planes\n")
        self.assertEqual(len(self.evaluate(failed)), 3)  # the row, the count and the status
        failed = failed.replace("PASS: 5 rows, 0 failed", "FAIL: 5 rows, 1 failed").replace(
            "exit=0", "exit=1"
        )
        self.assertEqual(self.evaluate(failed), ["java-rgba16f-read FAIL: no planes"])
        missing = replacing(text, "PASS java-yuv420-read:", "").replace("5 rows", "4 rows")
        self.assertTrue(
            self.evaluate(missing)[0].startswith("kernarium_image_reader printed the rows")
        )
        self.assertTrue(
            self.evaluate(java_fixture(True))[0].startswith(
                "kernarium_image_reader printed the rows"
            )
        )
        self.assertEqual(
            self.evaluate("kernarium-exit=127\n"),
            ["kernarium_image_reader printed no last line (it did not finish), exit status 127"],
        )


class CheckTests(unittest.TestCase):
    """The whole check against a guest made of captures: the tool, the log of its process and the Java check."""

    NOT_LOCKED = "E kernarium_wide_render_targets: Buffer was not locked."

    def run_check(
        self,
        log_lines: int = 7,
        java: str | BaseException | None = None,
        withheld: bool = False,
        log_error: BaseException | None = None,
    ) -> list[str]:
        report = runner.parse(fixture("without-formats.txt" if withheld else "with-formats.txt"))
        java_output = java_fixture(withheld) if java is None else java
        commands: list[str] = []
        test = self

        class Guest:
            adb, serial = "adb", "guest"

            def shell(self, command: str, timeout: int = 30) -> str:
                commands.append(command)
                return ""

            def run(self, *arguments: str, timeout: int = 30) -> subprocess.CompletedProcess:
                commands.append(arguments[-1])
                if arguments[-1].startswith("logcat"):
                    if log_error is not None:
                        raise log_error
                    said = arguments[-1] == f"logcat -d --pid={report.probes[0]}"
                    return subprocess.CompletedProcess(
                        arguments, 0, f"{test.NOT_LOCKED}\n" * log_lines * said, ""
                    )
                if isinstance(java_output, BaseException):
                    raise java_output
                return subprocess.CompletedProcess(arguments, 0, java_output, "")

        failure = self.check_against(Guest(), report, withheld)
        return commands + ([f"failed: {failure}"] if failure else [])

    def check_against(self, device, report, withheld: bool = False) -> str:
        """What check() raises against the device, with the first tool's run given; "" when it passes."""
        original = runner.run_tool
        runner.run_tool = lambda command, screen: (report, good_screens(report))
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                runner.check(device, 0, withheld)
        except runner.Failure as failure:
            return str(failure)
        finally:
            runner.run_tool = original
        return ""

    def run_with_adb(
        self,
        java: bytes,
        status: int = 0,
        log_lines: int = 7,
        gone: str = "",
        log_status: int = 0,
        log_tail: bytes = b"",
        report=None,
    ) -> str:
        """check() with the real Device over an adb made here.

        `gone` names the command after which it deletes itself: "svc", the last before the log is read, or "logcat".
        """
        with tempfile.TemporaryDirectory() as made:
            capture, log, adb = Path(made) / "java-output", Path(made) / "log", Path(made) / "adb"
            capture.write_bytes(java)
            log.write_bytes(f"{self.NOT_LOCKED}\n".encode() * log_lines + log_tail)
            adb.write_text(
                "\n".join(
                    ["#!/bin/sh", 'case "$4" in', "svc*)"]
                    + (['  rm "$0"'] if gone == "svc" else [])
                    + ["  ;;", "logcat*)", f"  cat {shlex.quote(str(log))}"]
                    + (['  rm "$0"'] if gone == "logcat" else [])
                    + (["  echo 'error: closed' >&2"] if log_status else [])
                    + [
                        f"  exit {log_status} ;;",
                        "kernarium_image_reader*)",
                        f"  cat {shlex.quote(str(capture))}",
                    ]
                    + (["  echo 'error: closed' >&2"] if status else [])
                    + [f"  exit {status} ;;", "esac", ""]
                )
            )
            adb.chmod(0o755)
            report = runner.parse(fixture("with-formats.txt")) if report is None else report
            return self.check_against(runner.guest_proc.Device(str(adb), "guest"), report)

    def test_a_good_guest(self) -> None:
        commands = self.run_check()
        probed = runner.parse(fixture("with-formats.txt")).probes[0]
        self.assertIn(f"logcat -d --pid={probed}", commands)
        self.assertEqual(commands[-1], "kernarium_image_reader; echo kernarium-exit=$?")
        commands = self.run_check(log_lines=2, withheld=True)
        self.assertEqual(
            commands[-1], "kernarium_image_reader --without-wide; echo kernarium-exit=$?"
        )

    def test_a_lock_left_held_and_a_java_row_that_reads_wrong_fail_the_run(self) -> None:
        self.assertIn("6 times for 7 probes", self.run_check(log_lines=6)[-1])
        wrong = java_fixture().replace("row stride 5760", "row stride 720")
        self.assertIn("java-rgba16f-read read '", self.run_check(java=wrong)[-1])

    def test_adbs_own_status_fails_a_java_check_that_reads_well(self) -> None:
        good = java_fixture().encode()
        self.assertEqual(self.run_with_adb(good), "")
        self.assertEqual(
            self.run_with_adb(good, status=1),
            "kernarium_image_reader: adb shell exited 1: error: closed",
        )

    def test_adbs_own_status_fails_a_log_read(self) -> None:
        # Every line is there and adb still failed: the log is not judged, and the failure is the run's.
        self.assertEqual(
            self.run_with_adb(java_fixture().encode(), log_status=1),
            "the log of kernarium_wide_render_targets was not read: adb shell exited 1: error: closed",
        )

    def test_a_log_that_cannot_be_read_hides_nothing(self) -> None:
        failed = replacing(
            fixture("with-formats.txt"),
            "PASS vulkan-rgba16f-draw:",
            "FAIL vulkan-rgba16f-draw: x\n",
        )
        failed = failed.replace(f"PASS: {ROWS} rows, 0 failed", f"FAIL: {ROWS} rows, 1 failed")
        report = runner.parse(failed.replace(f"{runner.EXIT_MARKER}0", f"{runner.EXIT_MARKER}1"))
        wrong = java_fixture().replace("row stride 5760", "row stride 720").encode()
        for what, options, said in (
            (
                "bytes that are not text",
                {"log_tail": b"\xff\n"},
                "'utf-8' codec can't decode byte 0xff",
            ),
            ("no adb to start", {"gone": "svc"}, "[Errno 2]"),
        ):
            with self.subTest(what=what):
                found = self.run_with_adb(wrong, report=report, **options)
                self.assertIn("vulkan-rgba16f-draw FAIL: x", found)
                self.assertIn(
                    f"the log of kernarium_wide_render_targets was not read: {said}", found
                )
                self.assertNotIn("times for", found)
                # The Java check still runs after it.
                self.assertIn(
                    "kernarium_image_reader: " if "gone" in options else "java-rgba16f-read read '",
                    found,
                )
        late = self.run_check(java=wrong.decode(), log_error=subprocess.TimeoutExpired("adb", 60))[
            -1
        ]
        self.assertIn("was not read: Command 'adb' timed out after 60 seconds", late)
        self.assertIn("java-rgba16f-read read '", late)
        self.assertNotIn("times for", late)

    def test_a_java_step_that_adb_cannot_deliver_hides_nothing(self) -> None:
        for what, java, gone, said in (
            (
                "bytes that are not text",
                b"\xff\n" + java_fixture().encode(),
                "",
                "kernarium_image_reader: 'utf-8' codec can't decode byte 0xff",
            ),
            (
                "no adb to start",
                java_fixture().encode(),
                "logcat",
                "kernarium_image_reader: [Errno 2]",
            ),
        ):
            with self.subTest(what=what):
                found = self.run_with_adb(java, log_lines=6, gone=gone)
                self.assertIn("6 times for 7 probes", found)
                self.assertIn(said, found)

    def test_a_java_step_that_cannot_be_read_hides_nothing(self) -> None:
        for what, java, said in (
            (
                "a line that is none of the tool's",
                "Aborted\nkernarium-exit=134\n",
                "kernarium_image_reader: line 1 is none of the tool's lines: 'Aborted'",
            ),
            (
                "no answer in time",
                subprocess.TimeoutExpired("adb", 300),
                "kernarium_image_reader: Command 'adb' timed out after 300 seconds",
            ),
        ):
            with self.subTest(what=what):
                found = self.run_check(log_lines=6, java=java)[-1]
                self.assertIn("6 times for 7 probes", found)
                self.assertIn(said, found)


class ScreenTests(unittest.TestCase):
    WIDTH, HEIGHT = 120, 320

    def showing(self) -> object:
        return runner.Showing("egl-rgba16f-compose", self.WIDTH, self.HEIGHT, 200, 100)

    def judge(self, colours, row: str = "egl-rgba1010102-compose") -> str:
        showing = runner.Showing(row, self.WIDTH, self.HEIGHT, 200, 100)
        return runner.judge_screen(
            showing, self.WIDTH, self.HEIGHT, bytes(frame_of(self.WIDTH, self.HEIGHT, colours))
        )

    def test_the_patches_within_one_code(self) -> None:
        self.assertEqual(self.judge(runner.PATCHES), "")
        near = [tuple(max(0, channel - 1) for channel in colour) for colour in runner.PATCHES]
        self.assertEqual(self.judge(near), "")

    def test_a_wrong_patch(self) -> None:
        colours = list(runner.PATCHES)
        colours[3] = (126, 128, 128)
        self.assertEqual(self.judge(colours), "patch 3 is (126, 128, 128), not (128, 128, 128)")
        # Red and blue the other way round.
        self.assertIn(
            "patch 0 is (255, 128, 0)", self.judge([colour[::-1] for colour in runner.PATCHES])
        )

    def test_the_screen_of_the_row_before_is_not_the_rows_own(self) -> None:
        self.assertEqual(
            runner.COMPOSE_ROWS,
            tuple(showing.row for showing in runner.parse(fixture("with-formats.txt")).showing),
        )
        for before, row in zip(runner.COMPOSE_ROWS, runner.COMPOSE_ROWS[1:]):
            with self.subTest(row=row):
                self.assertEqual(self.judge(runner.patches_of(row), row), "")
                self.assertNotEqual(self.judge(runner.patches_of(before), row), "")
        self.assertEqual(
            len({runner.patches_of(row) for row in runner.COMPOSE_ROWS}), len(runner.COMPOSE_ROWS)
        )

    def test_a_screen_of_another_size(self) -> None:
        frame = bytes(self.WIDTH * self.HEIGHT * 4)
        self.assertIn("the screen is 320x120", runner.judge_screen(self.showing(), 320, 120, frame))
        low = runner.Showing("egl-rgba16f-compose", self.WIDTH, 100, 200, 100)
        self.assertIn("do not reach the patches", runner.judge_screen(low, self.WIDTH, 100, frame))

    def test_a_frame_is_put_together_from_the_display_servers_rectangles(self) -> None:
        width, height = 12, 4
        frame = frame_of(width, height, runner.PATCHES)
        listener = socket.create_server(("127.0.0.1", 0))
        self.addCleanup(listener.close)
        asked: list[bytes] = []

        def serve() -> None:
            connection, _ = listener.accept()
            with connection:

                def read(count: int) -> bytes:
                    return runner.rfb.read_exactly(connection, count)

                connection.sendall(b"RFB 003.008\n")
                read(12)
                connection.sendall(b"\x01\x01")
                read(1)
                connection.sendall(struct.pack(">I", 0))
                read(1)
                connection.sendall(
                    struct.pack(">HH", width, height) + bytes(16) + struct.pack(">I", 0)
                )
                asked.append(read(20 + 8 + 10))
                # A bell and a clipboard text first, then the frame in two rectangles, bottom half first.
                connection.sendall(b"\x02" + b"\x03\x00\x00\x00" + struct.pack(">I", 2) + b"hi")
                half = width * 2 * 4
                for top, data in ((2, frame[half:]), (0, frame[:half])):
                    connection.sendall(
                        struct.pack(">BxH", 0, 1)
                        + struct.pack(">HHHHi", 0, top, width, 2, 0)
                        + data
                    )

        server = threading.Thread(target=serve, daemon=True)
        server.start()
        got = runner.grab_screen(listener.getsockname()[1], seconds=10)
        server.join(timeout=10)
        self.assertEqual(got, (width, height, bytes(frame)))
        # SetPixelFormat, SetEncodings (raw alone) and a request for the whole frame.
        self.assertEqual(asked[0][20:28], struct.pack(">BxHi", 2, 1, 0))
        self.assertEqual(asked[0][28:], struct.pack(">BBHHHH", 3, 0, 0, 0, width, height))

    def serve_slowly(self, greet: bytes, then: list[bytes]) -> int:
        """A display server that sends `greet`, then each of `then` 50 ms apart until the client goes; its port."""
        listener = socket.create_server(("127.0.0.1", 0))
        self.addCleanup(listener.close)

        def serve() -> None:
            connection, _ = listener.accept()
            with connection, contextlib.suppress(OSError):
                connection.sendall(greet)
                for chunk in then:
                    time.sleep(0.05)
                    connection.sendall(chunk)

        threading.Thread(target=serve, daemon=True).start()
        return listener.getsockname()[1]

    def test_a_display_server_that_never_sends_a_frame_is_left_at_the_deadline(self) -> None:
        handshake = (
            b"RFB 003.008\n"
            + b"\x01\x01"
            + struct.pack(">I", 0)
            + struct.pack(">HH", 4, 4)
            + bytes(16)
            + struct.pack(">I", 0)
        )
        for case, greet, then in (
            ("bells after the handshake", handshake, [b"\x02"] * 100),
            ("a handshake a byte at a time", b"", [bytes([byte]) for byte in handshake]),
        ):
            with self.subTest(case=case):
                port = self.serve_slowly(greet, then)
                started = time.monotonic()
                with self.assertRaisesRegex(runner.rfb.RfbError, "no whole frame within 1 s"):
                    runner.grab_screen(port, seconds=1)
                self.assertLess(time.monotonic() - started, 5)


# A tool that waits for the answer to its SHOWING line, as the image's does, and says what it was answered.
FAKE_TOOL = """
import sys
print("SHOWING egl-rgba16f-compose 120x320 patches 200 100", flush=True)
answer = sys.stdin.readline()
print("PASS egl-rgba16f-compose: answered %r" % answer, flush=True)
print("PASS: 1 rows, 0 failed")
print("kernarium-exit=0")
raise SystemExit(int(sys.argv[1]))
"""


# A tool that shows a SHOWING line after the given seconds, takes the answer and then never finishes.
LATE_TOOL = """
import sys, time
time.sleep(float(sys.argv[1]))
print("SHOWING egl-rgba16f-compose 120x320 patches 200 100", flush=True)
sys.stdin.readline()
time.sleep(60)
"""


# A tool that is killed by a signal in the middle of a read row, as the image's is by fdsan, behind the same
# wrapper as the adb shell command's. SIGTERM stands for SIGABRT, which would leave a crash report on the host.
DYING_TOOL = """
import os, signal
print("READING egl-rgba16f-read", flush=True)
os.kill(os.getpid(), signal.SIGTERM)
"""


def unused_port() -> int:
    """A loopback port with nothing listening: the display is unavailable."""
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


class ExchangeTests(unittest.TestCase):
    def run_fake(self, status: int = 0, source: str = FAKE_TOOL, seconds: float = 30):
        seen: list[str] = []

        def screen(showing, deadline: float) -> str:
            seen.append(showing.row)
            return ""

        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            report, screens = runner.run_tool(
                [sys.executable, "-B", "-c", source, str(status)], screen, seconds
            )
        return report, screens, seen

    def test_the_screen_is_read_before_the_tool_goes_on(self) -> None:
        report, screens, seen = self.run_fake()
        self.assertEqual(seen, ["egl-rgba16f-compose"])
        self.assertEqual(screens, {"egl-rgba16f-compose": ""})
        self.assertEqual(report.rows, [("PASS", "egl-rgba16f-compose", "answered '\\n'")])
        self.assertEqual(report.exit_status, 0)

    def test_the_screen_is_given_the_tools_deadline(self) -> None:
        budgets: list[float] = []

        def screen(showing, deadline: float) -> str:
            budgets.append(deadline - time.monotonic())
            return ""

        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            runner.run_tool([sys.executable, "-B", "-c", FAKE_TOOL, "0"], screen, 30)
        (budget,) = budgets
        self.assertTrue(0 < budget <= 30, budget)

    def test_a_late_showing_is_read_only_until_the_tools_deadline(self) -> None:
        # The screen's own bound is long and the display is gone: only the tool's deadline can end the read.
        port = unused_port()

        def screen(showing, deadline: float) -> str:
            return runner.read_screen(showing, port, seconds=20, tool_deadline=deadline)

        started = time.monotonic()
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaisesRegex(runner.Failure, "did not finish within 3 s"):
                runner.run_tool([sys.executable, "-B", "-c", LATE_TOOL, "2.5"], screen, 3)
        self.assertLess(time.monotonic() - started, 3 + 1.5)

    def test_a_retry_does_not_sleep_past_the_deadline(self) -> None:
        showing = runner.Showing("egl-rgba16f-compose", 120, 320, 200, 100)
        started = time.monotonic()
        problem = runner.read_screen(showing, unused_port(), seconds=1)
        self.assertLess(time.monotonic() - started, 1.5)
        self.assertIn("no frame from the VNC display", problem)

    def test_a_tool_that_dies_in_a_read_row_is_that_rows_failure(self) -> None:
        wrapper = [sys.executable, "-B", "-c", DYING_TOOL]
        command = [
            "sh",
            "-c",
            " ".join(shlex.quote(word) for word in wrapper) + f"; echo {runner.EXIT_MARKER}$?",
        ]
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            report, screens = runner.run_tool(command, lambda showing, deadline: "", 30)
        self.assertEqual(
            (report.reading, report.exit_status, screens), (["egl-rgba16f-read"], 143, {})
        )
        found = runner.layout_problems(report)
        self.assertEqual(
            found[0],
            "egl-rgba16f-read FAIL: the tool died of SIGTERM (exit status 143) during "
            "this row, which it had begun to read",
        )
        self.assertNotIn("the tool printed no last line (it did not finish)", found)

    def test_a_failing_adb(self) -> None:
        with self.assertRaisesRegex(runner.Failure, "adb shell exited 3"):
            self.run_fake(status=3)

    def test_a_tool_that_hangs(self) -> None:
        with self.assertRaisesRegex(runner.Failure, "did not finish within 1 s"):
            self.run_fake(source="import time; time.sleep(60)", seconds=1)


if __name__ == "__main__":
    unittest.main()
