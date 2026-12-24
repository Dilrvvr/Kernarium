#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The 24-bit RGB runner's reading of what the image's check prints.

run_android_rgb888_buffers.py runs kernarium_ahb_rgb888 in an Android guest and
reads its lines. The fixtures in rgb888_output/ are the tool's own output as a
guest printed it, each with the exit marker the runner's shell wrapper appends:
the accepted release (which has no GPU-only 24-bit buffer), an image whose
Vulkan driver refuses the buffer but leaves the caller's image-format output
alone, and an image that carries the allocator change and the refusals in full.
Every way a run can be wrong (a failed check, a
check that was never printed, a last line that disagrees with the lines, a
tool that did not finish, an exit marker that is not the terminal line, a
failing adb) is a failure of the runner and not a pass.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import contextlib
import importlib.util
import io
from pathlib import Path
import subprocess
import sys
import unittest

HERE = Path(__file__).resolve().parent
SCRIPT = HERE.parents[1] / "integration/android/run_android_rgb888_buffers.py"
FIXTURES = HERE / "rgb888_output"
sys.path.insert(0, str(SCRIPT.parent))
SPEC = importlib.util.spec_from_file_location("run_android_rgb888_buffers", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
runner = importlib.util.module_from_spec(SPEC)
# Dataclasses resolve their annotations through sys.modules.
sys.modules[SPEC.name] = runner
SPEC.loader.exec_module(runner)

CHECKS = 49
SUMMARY = f"PASS: {CHECKS} checks, 0 failed\n"
# The fixtures of the images before a CPU-only buffer was kept name the check they had in its place, and end before
# the checks that came after it.
LATER_CHECKS = ("front-buffer-refused", "cpu-reaches-host", "cpu-planes", "cpu-width-limit")
EARLIER_CHECKS = [
    name.replace("cpu-only-lockable", "cpu-only-unsupported")
    for name in runner.required_checks()
    if name not in LATER_CHECKS
]
EARLIER = len(EARLIER_CHECKS)


def fixture(name: str) -> str:
    return (FIXTURES / name).read_text()


def without_check(text: str, name: str) -> str:
    """The output with the line of the check `name` and the notes above it left out."""
    lines = text.splitlines(keepends=True)
    index = lines.index(f"PASS {name}\n")
    first = index
    while first > 0 and lines[first - 1].startswith("  "):
        first -= 1
    return "".join(lines[:first] + lines[index + 1 :])


def replacing(text: str, prefix: str, new: str) -> str:
    """The output with the one line that starts with `prefix` replaced."""
    lines = text.splitlines(keepends=True)
    found = [index for index, line in enumerate(lines) if line.startswith(prefix)]
    assert len(found) == 1, (prefix, found)
    lines[found[0]] = new + "\n"
    return "".join(lines)


def split_marker(text: str) -> tuple[str, str]:
    """The tool's output and the wrapper's exit marker line."""
    body, _, marker = text.rstrip("\n").rpartition("\n")
    assert marker.startswith(runner.EXIT_MARKER), marker
    return body + "\n", marker + "\n"


class FixtureTests(unittest.TestCase):
    def test_the_image_with_the_change_is_a_proof(self) -> None:
        report = runner.parse(fixture("fixed-image.txt"))
        self.assertEqual(runner.evaluate(report), [])
        self.assertEqual(report.final, ("PASS", CHECKS, 0))
        self.assertEqual(report.exit_status, 0)
        self.assertEqual([check.name for check in report.checks], runner.required_checks())
        self.assertIn(
            f"{CHECKS} of {CHECKS} checks passed ({CHECKS} required)", runner.summary(report)
        )

    def test_notes_belong_to_the_check_that_follows_them(self) -> None:
        by_name = {check.name: check for check in runner.parse(fixture("fixed-image.txt")).checks}
        self.assertEqual(
            by_name["described-241x400"].notes,
            ["described 241x400 layers 1 format 3 usage 0x300 stride 244"],
        )
        self.assertEqual(
            by_name["lock-refused-240x320"].notes, ["lock 0x2 -> -38, lock 0x20 -> -38"]
        )
        self.assertEqual(
            by_name["texture-format-240x400"].notes[0].split(" by ")[0], "internal format 0x8051"
        )
        self.assertEqual(len(by_name["gpu-cpu-refused"].notes), 5)
        self.assertEqual(len(by_name["cpu-only-lockable"].notes), 5)
        self.assertEqual(by_name["supported-240x400"].notes, [])

    def test_the_accepted_release_fails_where_it_did(self) -> None:
        """The accepted release as a guest ran it: no GPU-only buffer, and a CPU-only buffer reported supported."""
        report = runner.parse(fixture("accepted-image.txt"))
        self.assertEqual(report.final, ("FAIL", EARLIER, EARLIER - 4))
        self.assertEqual(report.exit_status, 1)
        verdicts = {check.name: check.verdict for check in report.checks}
        # The baseline outcomes of the global checks, as observed: every combination with the CPU is refused
        # already, and the CPU-only buffer is reported supported (its allocation then fails). The driver refuses
        # the image-format query of the format but leaves the output of an accepted query in the caller's
        # structure, where there is nothing to describe or import; its four-byte buffers are accepted, and no
        # buffer is described without the sampled-image feature.
        self.assertEqual(verdicts["gpu-cpu-refused"], "PASS")
        self.assertEqual(verdicts["cpu-only-unsupported"], "FAIL")
        self.assertEqual(verdicts["overlay-allocates"], "FAIL")
        self.assertEqual(verdicts["vulkan-query-refused"], "FAIL")
        self.assertEqual(verdicts["vulkan-controls-accepted"], "PASS")
        self.assertEqual(verdicts["vulkan-query-subset"], "PASS")
        self.assertEqual(verdicts["vulkan-properties-sampled"], "PASS")
        self.assertEqual(verdicts["vulkan-properties-refused"], "FAIL")
        self.assertEqual(verdicts["vulkan-import-fails"], "FAIL")
        for width, height in runner.SIZES:
            for check in runner.SIZE_CHECKS:
                self.assertEqual(
                    verdicts[f"{check}-{width}x{height}"], "FAIL", (check, width, height)
                )
        problems = runner.evaluate(report, EARLIER_CHECKS)
        self.assertIn(
            "allocated-240x400 FAIL: AHardwareBuffer_allocate -> -2147483648 (0x80000000)", problems
        )
        self.assertTrue(
            any(
                problem.startswith(
                    "cpu-only-unsupported FAIL: usage 0x33: supported 1, allocate -12"
                )
                for problem in problems
            ),
            problems,
        )
        self.assertFalse(
            any(problem.startswith("gpu-cpu-refused") for problem in problems), problems
        )
        self.assertIn(f"4 of {EARLIER} checks passed ({CHECKS} required)", runner.summary(report))
        self.assertIn("the check cpu-only-lockable has no line", runner.evaluate(report))

    def test_the_image_that_refuses_the_query_but_leaves_the_output_is_not_a_proof(self) -> None:
        """The second proof image: the Vulkan driver refuses the 24-bit buffer (the query, the properties and the
        import) and accepts the four-byte controls, but the refused query leaves the limits of the query that was
        accepted before it in the caller's output, where the specification says zeros."""
        report = runner.parse(fixture("uncleared-image.txt"))
        self.assertEqual(report.final, ("FAIL", EARLIER, 1))
        self.assertEqual(report.exit_status, 1)
        failed = sorted(check.name for check in report.checks if check.verdict != "PASS")
        self.assertEqual(failed, ["vulkan-query-refused"])
        problems = runner.evaluate(report, EARLIER_CHECKS)
        self.assertEqual(len(problems), 2, problems)
        self.assertEqual(problems[0], "the last line says FAIL")
        self.assertTrue(
            problems[1].startswith(
                "vulkan-query-refused FAIL: usage 0x4: the four-byte control gave VK_SUCCESS (max width 16384), the "
                "24-bit query VK_ERROR_FORMAT_NOT_SUPPORTED, output not zero: maxExtent.width 16384"
            ),
            problems,
        )
        by_name = {check.name: check for check in report.checks}
        self.assertEqual(len(by_name["vulkan-query-refused"].notes), 3)
        self.assertTrue(
            by_name["vulkan-import-fails"]
            .notes[0]
            .startswith(
                "import of the 24-bit buffer: base properties VK_SUCCESS (size 393216, memory type 0), vkCreateImage "
                "VK_SUCCESS, vkAllocateMemory VK_ERROR_INITIALIZATION_FAILED"
            )
        )
        self.assertEqual(len(by_name["vulkan-controls-accepted"].notes), 5)

    def test_each_vulkan_check_is_a_failure_when_it_fails(self) -> None:
        for name in (
            "vulkan-query-refused",
            "vulkan-properties-refused",
            "vulkan-import-fails",
            "vulkan-controls-accepted",
            "vulkan-query-subset",
            "vulkan-properties-sampled",
        ):
            with self.subTest(name=name):
                text = replacing(
                    replacing(fixture("fixed-image.txt"), f"PASS {name}", f"FAIL {name}: it did"),
                    "PASS: ",
                    f"FAIL: {CHECKS} checks, 1 failed",
                )
                text = replacing(text, runner.EXIT_MARKER, f"{runner.EXIT_MARKER}1")
                self.assertEqual(
                    runner.evaluate(runner.parse(text)),
                    ["the last line says FAIL", f"{name} FAIL: it did"],
                )

    def test_a_failed_check_is_a_problem_with_its_reason(self) -> None:
        text = replacing(
            fixture("fixed-image.txt"),
            "PASS alpha-clear-241x400",
            "FAIL alpha-clear-241x400: texture (64,128,192,64), renderbuffer (200,100,50,10)",
        )
        text = replacing(text, "PASS: ", f"FAIL: {CHECKS} checks, 1 failed")
        text = replacing(text, runner.EXIT_MARKER, f"{runner.EXIT_MARKER}1")
        problems = runner.evaluate(runner.parse(text))
        self.assertIn(
            "alpha-clear-241x400 FAIL: texture (64,128,192,64), renderbuffer (200,100,50,10)",
            problems,
        )
        self.assertIn("the last line says FAIL", problems)

    def test_views_over_independent_storage_are_a_failure(self) -> None:
        """What the tool printed on the image with the renderbuffer backed by storage of its own (every other check passed)."""
        reason = (
            "the renderbuffer cleared (200,100,50,10): read through the texture (64,128,192,255), sampled "
            "(64,128,192,255); then the texture cleared (64,128,192,64): read through the renderbuffer "
            "(200,100,50,255); GL errors 0x0 0x0 0x0 0x0; wanted (200,100,50,255) twice, then (64,128,192,255)"
        )
        text = fixture("fixed-image.txt")
        for width, height in runner.SIZES:
            text = replacing(
                text,
                f"PASS shared-storage-{width}x{height}",
                f"FAIL shared-storage-{width}x{height}: {reason}",
            )
        text = replacing(text, "PASS: ", f"FAIL: {CHECKS} checks, 3 failed")
        text = replacing(text, runner.EXIT_MARKER, f"{runner.EXIT_MARKER}1")
        problems = runner.evaluate(runner.parse(text))
        self.assertEqual(
            problems,
            ["the last line says FAIL"]
            + [f"shared-storage-{w}x{h} FAIL: {reason}" for w, h in runner.SIZES],
        )

    def test_a_sampler_that_never_drew_is_a_failure(self) -> None:
        """The sentinel the tool clears the sampling target to, read where the draw did not happen."""
        text = replacing(
            fixture("fixed-image.txt"),
            "PASS alpha-sampled-241x400",
            "FAIL alpha-sampled-241x400: sampled (1,2,3,4) with GL error 0x0, wanted (64,128,192,255) and none",
        )
        text = replacing(text, "PASS: ", f"FAIL: {CHECKS} checks, 1 failed")
        text = replacing(text, runner.EXIT_MARKER, f"{runner.EXIT_MARKER}1")
        self.assertIn(
            "alpha-sampled-241x400 FAIL: sampled (1,2,3,4) with GL error 0x0, wanted (64,128,192,255) and none",
            runner.evaluate(runner.parse(text)),
        )

    def test_a_failure_needs_a_reason(self) -> None:
        with self.assertRaises(runner.Failure):
            runner.parse(
                replacing(fixture("fixed-image.txt"), "PASS copy-240x320", "FAIL copy-240x320")
            )

    def test_every_check_is_required(self) -> None:
        for name in runner.required_checks():
            with self.subTest(check=name):
                text = replacing(
                    without_check(fixture("fixed-image.txt"), name),
                    "PASS: ",
                    f"PASS: {CHECKS - 1} checks, 0 failed",
                )
                self.assertEqual(
                    runner.evaluate(runner.parse(text)), [f"the check {name} has no line"]
                )

    def test_a_check_printed_twice_or_unknown_is_a_problem(self) -> None:
        body, marker = split_marker(fixture("fixed-image.txt"))
        body = (
            body[: -len(SUMMARY)]
            + f"PASS supported-240x400\nPASS invented-check\nPASS: {CHECKS + 2} checks, 0 failed\n"
        )
        problems = runner.evaluate(runner.parse(body + marker))
        self.assertIn("supported-240x400 was printed 2 times", problems)
        self.assertIn("checks the runner does not know: invented-check", problems)

    def test_the_exit_status_and_the_last_line_must_agree(self) -> None:
        text = replacing(fixture("fixed-image.txt"), runner.EXIT_MARKER, f"{runner.EXIT_MARKER}1")
        problems = runner.evaluate(runner.parse(text))
        self.assertTrue(
            any("exited 1 but its last line says PASS" in problem for problem in problems), problems
        )
        text = replacing(
            fixture("accepted-image.txt"), runner.EXIT_MARKER, f"{runner.EXIT_MARKER}0"
        )
        problems = runner.evaluate(runner.parse(text))
        self.assertTrue(
            any("exited 0 but its last line says FAIL" in problem for problem in problems), problems
        )

    def test_the_counts_of_the_last_line_must_match_the_lines(self) -> None:
        text = replacing(
            fixture("fixed-image.txt"), "PASS: ", f"PASS: {CHECKS - 1} checks, 0 failed"
        )
        problems = runner.evaluate(runner.parse(text))
        self.assertTrue(
            any(
                f"counts {CHECKS - 1} checks and 0 failed, the lines hold {CHECKS} and 0" in problem
                for problem in problems
            ),
            problems,
        )
        text = replacing(
            fixture("accepted-image.txt"), "FAIL: ", f"FAIL: {EARLIER} checks, 3 failed"
        )
        problems = runner.evaluate(runner.parse(text))
        self.assertTrue(
            any(
                f"counts {EARLIER} checks and 3 failed, the lines hold {EARLIER} and {EARLIER - 4}"
                in problem
                for problem in problems
            ),
            problems,
        )

    def test_a_tool_that_did_not_finish_has_no_proof(self) -> None:
        body, _ = split_marker(fixture("fixed-image.txt"))
        lines = body.splitlines(keepends=True)
        stopped = ["the tool printed no last line (it did not finish)"]
        for count in range(len(lines)):
            with self.subTest(lines=count):
                problems = runner.evaluate(
                    runner.parse("".join(lines[:count]) + f"{runner.EXIT_MARKER}139\n")
                )
                self.assertEqual(problems[:1], stopped)
                # Stopped after a note, before the check it belongs to: the note is reported.
                if count and lines[count - 1].startswith("  "):
                    self.assertEqual(
                        problems, stopped + [f"its last note: {lines[count - 1].strip()}"]
                    )
                else:
                    self.assertEqual(problems, stopped)

    def test_a_line_that_is_none_of_the_tools_is_refused(self) -> None:
        body, marker = split_marker(fixture("fixed-image.txt"))
        for line in (
            "surprise\n",
            "PASS: 3 checks\n",
            "FAIL supported-240x400\n",
            "pass supported-240x400\n",
        ):
            with self.subTest(line=line), self.assertRaises(runner.Failure):
                runner.parse(line + body + marker)

    def test_a_check_after_the_last_line_is_refused(self) -> None:
        body, marker = split_marker(fixture("fixed-image.txt"))
        with self.assertRaises(runner.Failure):
            runner.parse(body + "PASS supported-240x400\n" + marker)

    def test_notes_without_a_check_are_refused(self) -> None:
        body, marker = split_marker(fixture("fixed-image.txt"))
        with self.assertRaises(runner.Failure):
            runner.parse(body[: -len(SUMMARY)] + "  a note\n" + SUMMARY + marker)


class ExitMarkerTests(unittest.TestCase):
    """The shell wrapper appends one marker after the tool's last line; nothing else may stand where it does."""

    def test_two_markers_are_refused_whatever_their_order(self) -> None:
        text = fixture("fixed-image.txt")
        for first, second in ((1, 0), (0, 1), (0, 0)):
            with self.subTest(first=first, second=second), self.assertRaises(runner.Failure):
                runner.parse(
                    replacing(text, runner.EXIT_MARKER, f"{runner.EXIT_MARKER}{first}")
                    + f"{runner.EXIT_MARKER}{second}\n"
                )

    def test_a_marker_before_the_summary_is_refused(self) -> None:
        body, marker = split_marker(fixture("fixed-image.txt"))
        with self.assertRaises(runner.Failure):
            runner.parse(body[: -len(SUMMARY)] + marker + SUMMARY)

    def test_a_marker_among_the_checks_is_refused(self) -> None:
        body, marker = split_marker(fixture("fixed-image.txt"))
        lines = body.splitlines(keepends=True)
        with self.assertRaises(runner.Failure):
            runner.parse("".join(lines[:5]) + marker + "".join(lines[5:]))

    def test_nothing_may_follow_the_marker(self) -> None:
        for extra in ("PASS supported-240x400\n", "  a note\n", "surprise\n"):
            with self.subTest(extra=extra), self.assertRaises(runner.Failure):
                runner.parse(fixture("fixed-image.txt") + extra)

    def test_a_malformed_marker_is_refused(self) -> None:
        body, _ = split_marker(fixture("fixed-image.txt"))
        for marker in (
            f"{runner.EXIT_MARKER}\n",
            f"{runner.EXIT_MARKER}x\n",
            f"{runner.EXIT_MARKER}0 0\n",
            f"{runner.EXIT_MARKER}-1\n",
        ):
            with self.subTest(marker=marker), self.assertRaises(runner.Failure):
                runner.parse(body + marker)

    def test_no_marker_is_not_a_proof(self) -> None:
        body, _ = split_marker(fixture("fixed-image.txt"))
        self.assertEqual(
            runner.evaluate(runner.parse(body)), ["the exit status of the tool was not read"]
        )


class AdbStatusTests(unittest.TestCase):
    """run_tool reads the tool through adb; a failing adb is a failure whatever it printed."""

    class Device:
        serial = "127.0.0.1:1"

        def __init__(self, output: str, returncode: int, stderr: str = "") -> None:
            self.result = subprocess.CompletedProcess([], returncode, output, stderr)

        def run(self, *arguments: str, timeout: int = 30) -> subprocess.CompletedProcess:
            self.arguments = arguments
            return self.result

    def run_tool(self, device: "AdbStatusTests.Device") -> object:
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            return runner.run_tool(device)

    def test_a_complete_run_with_a_zero_status_is_read(self) -> None:
        device = self.Device(fixture("fixed-image.txt"), 0)
        report = self.run_tool(device)
        self.assertEqual(runner.evaluate(report), [])
        self.assertEqual(device.arguments[:3], ("-s", "127.0.0.1:1", "shell"))
        self.assertTrue(device.arguments[3].startswith(runner.TOOL))
        self.assertTrue(device.arguments[3].endswith(f"echo {runner.EXIT_MARKER}$?"))

    def test_a_non_zero_adb_status_is_a_failure_even_for_a_complete_run(self) -> None:
        for status in (1, 255):
            with self.subTest(status=status), self.assertRaises(runner.Failure) as raised:
                self.run_tool(
                    self.Device(fixture("fixed-image.txt"), status, "error: device offline")
                )
            self.assertIn(f"adb shell exited {status}", str(raised.exception))
            self.assertIn("device offline", str(raised.exception))

    def test_a_non_zero_adb_status_is_a_failure_with_no_output(self) -> None:
        with self.assertRaises(runner.Failure):
            self.run_tool(self.Device("", 1, "adb: no devices/emulators found"))


if __name__ == "__main__":
    unittest.main()
