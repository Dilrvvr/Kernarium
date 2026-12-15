#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The display edges runner's pure parts, without a guest.

run_android_edges.py plays the host against a booted release: it reads the golden file, writes requests, waits for
answers and judges what `dumpsys display` shows. The tests here run those parts: the golden file's reading, the
runner's own model of what a body requires (checked against the cutout strings of the golden file through a path
reader of this test's, so that the model and the strings, which the helper's JVM test checks against the Java
builder, agree three ways), its comparison (containment, never short, up to two pixels beyond), its readers of the
guest's dumps against text captured from an Android 17 guest (`edges_android17/`: `dumpsys display`, `dumpsys
jobscheduler`, `cmd overlay list` and SystemUI's dump of its back handler), the padding the framework resolves (`cmd overlay lookup`), the hard-stop check on a scripted clock (the stop is timed from the
answer, every boot answer is judged, a display with one body starts from off), the request and answer protocol over a scripted guest, the checks that
a failure of an earlier one must not turn into an exception of the next, and the parser probe's DEX (read back with an
independent reader, as the property probe's is).
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import hashlib
import importlib.util
import math
from pathlib import Path
import re
import struct
import sys
import types
import unittest
from unittest import mock
import zlib

TESTS = Path(__file__).resolve().parents[2]
CAPTURES = Path(__file__).resolve().parent / "edges_android17"
sys.path.insert(0, str(TESTS / "integration/android"))
SPEC = importlib.util.spec_from_file_location(
    "run_android_edges", TESTS / "integration/android/run_android_edges.py"
)
assert SPEC is not None and SPEC.loader is not None
runner = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = runner
SPEC.loader.exec_module(runner)
import edges_boot  # noqa: E402
import edges_probe_dex  # noqa: E402


def path_bounds(spec: str, width: int, height: int) -> dict[str, tuple[int, int, int, int]]:
    """The bounds of the pieces of a cutout string, by a reader of the string's few commands (M, H, V, A, Z): the top
    piece's origin is the display's centre, or its left or right edge after `@left` or `@right`; the piece after
    `@bottom` has the bottom edge's centre as its origin. A capsule's arcs reach a radius beyond its straight edges, to
    the right when the arc runs down (clockwise) and to the left when it runs up."""
    result = {}
    top_text, _, bottom_text = spec.partition("@bottom")
    for name, text, origin_y in (("top", top_text, 0), ("bottom", bottom_text, height)):
        if not text.strip():
            continue
        origin_x = width / 2
        marker = re.search(r"@(left|right)", text)
        if marker:
            origin_x = 0 if marker.group(1) == "left" else width
            text = text.replace(marker.group(0), "")
        tokens = re.findall(r"[MHVAZ]|-?\d+(?:\.\d+)?(?:,-?\d+(?:\.\d+)?)?", text)
        xs, ys = [], []
        x = y = 0.0
        command = ""
        index = 0
        while index < len(tokens):
            token = tokens[index]
            index += 1
            if token in "MHVAZ":
                command = token
                continue
            if command == "M":
                x, y = (float(item) for item in token.split(","))
            elif command == "H":
                x = float(token)
            elif command == "V":
                y = float(token)
            elif command == "A":
                radius = float(token.split(",")[0])
                index += 3  # rotation, large arc and sweep flags
                end_x, end_y = (float(item) for item in tokens[index].split(","))
                index += 1
                xs.append(end_x + radius if end_y > y else end_x - radius)
                x, y = end_x, end_y
            xs.append(x)
            ys.append(y)
        rect = (
            math.floor(origin_x + min(xs)),
            math.floor(origin_y + min(ys)),
            math.ceil(origin_x + max(xs)),
            math.ceil(origin_y + max(ys)),
        )
        # A command letter with no numbers is an empty command to the framework's path parser, and a piece that
        # encloses no area has no bounds: it is no piece.
        if rect[2] > rect[0] and rect[3] > rect[1]:
            result[name] = rect
    return result


class GoldenTests(unittest.TestCase):
    def setUp(self) -> None:
        self.fixture = runner.Fixture.load()

    def test_the_golden_file_is_read_whole(self) -> None:
        self.assertEqual(len(self.fixture.displays), 8)
        self.assertGreaterEqual(len(self.fixture.shapes), 90)
        self.assertGreaterEqual(len(self.fixture.ranges), 70)
        self.assertGreaterEqual(len(self.fixture.syntax), 50)
        phone = self.fixture.displays["phone"]
        self.assertEqual((phone.width, phone.height, phone.dpi), (804, 1748, 320))

    def test_the_runners_model_equals_the_bounds_of_every_fixture_string(self) -> None:
        checked = 0
        for shape in self.fixture.shapes:
            if not shape.cutout:
                continue
            display = self.fixture.displays[shape.display]
            expected = runner.expected_for(shape.body, display)
            bounds = path_bounds(shape.cutout, display.width, display.height)
            for edge, name in ((1, "top"), (3, "bottom")):
                if expected.bounds[edge] is None:
                    self.assertNotIn(name, bounds, shape.name)
                else:
                    self.assertEqual(bounds[name], expected.bounds[edge], f"{shape.name} {name}")
                    checked += 1
        self.assertGreaterEqual(checked, 100)

    def test_the_models_dimensions_are_the_fixtures(self) -> None:
        for shape in self.fixture.shapes:
            display = self.fixture.displays[shape.display]
            expected = runner.expected_for(shape.body, display)
            if shape.radii is None:
                self.assertEqual(shape.cutout, "", shape.name)
            else:
                self.assertEqual(
                    (expected.radii[0], expected.radii[2], expected.padding),
                    shape.radii,
                    shape.name,
                )

    def test_request_and_answer_lines(self) -> None:
        self.assertEqual(
            runner.request_line("3f9a01c2", 1, "a", "off"), "v=1 n=3f9a01c2 g=1 m=a off"
        )
        parsed = runner.parse_answer("v=1 n=3f9a01c2 g=1 d=0a829a34 s=applied")
        self.assertEqual(
            parsed, {"id": "3f9a01c2", "generation": "1", "digest": "0a829a34", "state": "applied"}
        )
        self.assertIsNone(runner.parse_answer("v=1 n=3f9a01c2"))
        self.assertIsNone(runner.parse_answer(""))


class ComparisonTests(unittest.TestCase):
    DISPLAY = runner.Display("phone", 804, 1748, 320)
    BODY = "top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37"

    def observed(self, expected: "runner.Expected") -> "runner.Observed":
        centres = [
            runner.corner_center(corner, radius, expected.width, expected.height)
            if radius
            else None
            for corner, radius in enumerate(expected.radii)
        ]
        return runner.Observed(
            [None if b is None else tuple(b) for b in expected.bounds],
            list(expected.insets),
            list(expected.radii),
            "",
            centres,
            expected.padding,
        )

    def test_the_exact_shape_matches(self) -> None:
        expected = runner.expected_for(self.BODY, self.DISPLAY)
        self.assertIsNone(runner.mismatch(expected, self.observed(expected)))

    def test_containment_not_size(self) -> None:
        expected = runner.expected_for(self.BODY, self.DISPLAY)
        top = expected.bounds[1]
        assert top is not None

        def with_top(rect: tuple[int, int, int, int]) -> "runner.Observed":
            observed = self.observed(expected)
            observed.bounds[1] = rect
            return observed

        for rect, passes in (
            ((top[0] - 2, top[1], top[2] + 2, top[3]), True),
            ((top[0] - 3, top[1], top[2], top[3]), False),
            ((top[0] + 1, top[1], top[2], top[3]), False),
            ((top[0], top[1], top[2] - 1, top[3]), False),
            ((top[0] + 3, top[1], top[2] + 3, top[3]), False),
        ):
            problem = runner.mismatch(expected, with_top(rect))
            self.assertEqual(problem is None, passes, f"{rect}: {problem}")

    def test_an_inset_and_a_radius_pass_at_the_value_or_two_more_never_less(self) -> None:
        expected = runner.expected_for(self.BODY, self.DISPLAY)
        for delta, passes in ((0, True), (2, True), (3, False), (-1, False)):
            observed = self.observed(expected)
            observed.insets[1] += delta
            self.assertEqual(runner.mismatch(expected, observed) is None, passes, f"inset {delta}")
            observed = self.observed(expected)
            observed.radii[2] += delta
            # The display's centre follows the radius it shows.
            observed.centers[2] = runner.corner_center(
                2, observed.radii[2], expected.width, expected.height
            )
            self.assertEqual(runner.mismatch(expected, observed) is None, passes, f"radius {delta}")

    # C: all four insets are compared, as the helper's verifier does, whether or not the edge has a bounding rectangle.
    def test_an_inset_on_an_edge_that_has_no_bounds_is_compared_too(self) -> None:
        expected = runner.expected_for(self.BODY, self.DISPLAY)
        for edge, name in ((0, "left"), (2, "right")):
            for delta, passes in ((0, True), (2, True), (3, False), (20, False)):
                observed = self.observed(expected)
                observed.insets[edge] = delta
                problem = runner.mismatch(expected, observed)
                self.assertEqual(problem is None, passes, f"{name} inset {delta}: {problem}")
                if not passes:
                    self.assertIn(f"{name} inset {delta} is not 0", problem or "")

    def test_a_waterfall_inset_with_no_bounding_rectangle_is_an_inset_of_its_edge(self) -> None:
        expected = runner.expected_for(self.BODY, self.DISPLAY)
        text = capture("dumpsys-display.txt")
        waterfall = "waterfall=Insets{left=0, top=0, right=0, bottom=0}"
        self.assertIn(waterfall, text)
        observed = runner.parse_display_dump(
            text.replace(waterfall, "waterfall=Insets{left=20, top=0, right=0, bottom=0}")
        )
        self.assertEqual(observed.waterfall, [20, 0, 0, 0])
        self.assertEqual(observed.bounds[0], None)
        observed.padding = 37
        self.assertIn("left inset 20 is not 0", runner.mismatch(expected, observed) or "")
        observed.waterfall = [0, 0, 0, 0]
        self.assertIsNone(runner.mismatch(expected, observed))

    def test_a_piece_where_none_is_required_fails(self) -> None:
        expected = runner.expected_for("top=- bottom=- rt=64 rb=64 pad=19", self.DISPLAY)
        observed = self.observed(expected)
        self.assertIsNone(runner.mismatch(expected, observed))
        observed.bounds[1] = (0, 0, 10, 10)
        self.assertIn("where none is required", runner.mismatch(expected, observed) or "")


def capture(name: str) -> str:
    return (CAPTURES / name).read_text(encoding="utf-8")


class DumpTests(unittest.TestCase):
    def test_the_display_dump_gives_bounds_insets_corners_and_spec(self) -> None:
        observed = runner.parse_display_dump(capture("dumpsys-display.txt"))
        self.assertEqual(observed.bounds, [None, (307, 28, 497, 101), None, (241, 1680, 563, 1748)])
        self.assertEqual(observed.insets, [0, 101, 0, 68])
        self.assertEqual(observed.radii, [124, 124, 124, 124])
        self.assertTrue(observed.spec.startswith("M -58.5,28"))
        self.assertEqual(observed.centers, [(124, 124), (680, 124), (680, 1624), (124, 1624)])
        expected = runner.expected_for(
            "top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37",
            runner.Display("phone", 804, 1748, 320),
        )
        # The display prints no padding: it is the value the framework resolves (display_state attaches it), and a dump
        # without one is unverified.
        self.assertIn("padding was not read", runner.mismatch(expected, observed) or "")
        observed.padding = 37
        self.assertIsNone(runner.mismatch(expected, observed))

    def test_a_display_that_shows_nothing_of_the_shape_reads_as_none(self) -> None:
        # A real capture of Android 17 (the guest after a hard stop whose overlay files were empty): the device line has
        # no `cutout` field and no `roundedCorners` field at all.
        text = capture("dumpsys-display-no-cutout.txt")
        self.assertNotIn(
            "cutout", next(line for line in text.splitlines() if "DisplayDeviceInfo{" in line)
        )
        observed = runner.parse_display_dump(text)
        self.assertEqual(observed.bounds, [None] * 4)
        self.assertEqual(observed.insets, [0] * 4)
        self.assertEqual(observed.spec, "")
        self.assertEqual(observed.radii, [0] * 4)
        observed.padding = resolved_padding("dumpsys-display-no-cutout.txt")
        self.assertEqual(observed.padding, 0)
        self.assertIsNone(
            runner.mismatch(
                runner.expected_for("off", runner.Display("phone", 804, 1748, 320)), observed
            )
        )
        shape = runner.expected_for(
            "top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37",
            runner.Display("phone", 804, 1748, 320),
        )
        self.assertIn("bounds are empty", runner.mismatch(shape, observed) or "")

    def test_a_display_with_corners_and_no_cutout_keeps_its_corners(self) -> None:
        # The shape capture with its `cutout` field taken out, which is how the real line differs when there is none.
        observed = runner.parse_display_dump(capture("dumpsys-display-corners-only.txt"))
        self.assertEqual(observed.bounds, [None] * 4)
        self.assertEqual(observed.insets, [0] * 4)
        self.assertEqual(observed.spec, "")
        self.assertEqual(observed.radii, [124, 124, 124, 124])
        corners = runner.expected_for(
            "top=- bottom=- rt=124 rb=124 pad=37", runner.Display("phone", 804, 1748, 320)
        )
        observed.padding = 37
        self.assertIsNone(runner.mismatch(corners, observed))

    def test_the_logical_displays_lines_are_not_where_the_cutout_is_read_from(self) -> None:
        # Android 17's DisplayInfo lines carry no cutout; only the DisplayDeviceInfo line does.
        lines = [
            line
            for line in capture("dumpsys-display.txt").splitlines()
            if "DisplayDeviceInfo{" not in line
        ]
        self.assertEqual(len(lines), 2)
        for line in lines:
            self.assertTrue(
                line.lstrip().startswith(("mBaseDisplayInfo=", "mOverrideDisplayInfo=")), line[:40]
            )
            self.assertNotIn("DisplayCutout{", line)
            self.assertNotIn("RoundedCorner", line)
        with self.assertRaises(runner.Failure):
            runner.parse_display_dump("\n".join(lines))

    def test_a_dump_without_a_display_device_fails_loudly(self) -> None:
        with self.assertRaises(runner.Failure):
            runner.parse_display_dump("Logical Displays:\n  nothing here\n")
        with self.assertRaises(runner.Failure):
            runner.parse_display_dump(
                '  DisplayDeviceInfo{"Built-in Screen": 804 x 1748, cutout surprise, touch INTERNAL}\n'
            )

    def test_the_supported_modes_of_the_capture_are_the_one_mode(self) -> None:
        self.assertEqual(runner.parse_mode_sizes(capture("dumpsys-display.txt")), {(804, 1748)})

    def test_the_window_manager_rotation_is_read_from_its_own_line(self) -> None:
        zero = (
            "    mCurrentAppOrientation=SCREEN_ORIENTATION_NOSENSOR\n    mLastOrientation=5\n"
            "    mRotation=0 mDeferredRotationPauseCount=0\n"
            "    mLandscapeRotation=ROTATION_90 mSeascapeRotation=ROTATION_270\n"
        )
        turned = (
            "    mOriginalRotation=0\n    mRotation=1 mDeferredRotationPauseCount=0\n"
            "    mLandscapeRotation=ROTATION_90 mSeascapeRotation=ROTATION_270\n"
        )
        self.assertEqual(runner.parse_window_rotation(zero), 0)
        self.assertEqual(runner.parse_window_rotation(turned), 1)
        self.assertEqual(
            runner.parse_window_rotation(turned.replace("mRotation=1", "mRotation=3")), 3
        )
        with self.assertRaises(runner.Failure):
            runner.parse_window_rotation("nothing here\n")

    def test_insets_frames(self) -> None:
        frames = runner.parse_insets_frames(
            "  InsetsSource type=statusBars frame=[0,0][804,101] visible=true\n"
            "  InsetsSource id=2 type=navigationBars frame=[0,1680][804,1748] visible=true\n"
        )
        self.assertEqual(frames["statusBars"], (0, 0, 804, 101))
        self.assertEqual(frames["navigationBars"], (0, 1680, 804, 1748))

    def test_the_supported_modes_are_read_from_the_first_line_that_lists_them(self) -> None:
        line = (
            "mBaseDisplayInfo=DisplayInfo{real 804 x 1748, supportedModes [{id=1, parentModeId=-1, sfModeId=0, flags=, "
            "width=804, height=1748, fps=60.0, vsync=60.0, alternativeRefreshRates=[], supportedHdrTypes=[]}, "
            "{id=2, parentModeId=-1, sfModeId=1, flags=, width=804, height=1748, fps=120.0, vsync=120.0, "
            "alternativeRefreshRates=[], supportedHdrTypes=[]}], defaultModeId 1}"
        )
        self.assertEqual(runner.parse_mode_sizes("x\n" + line), {(804, 1748)})
        two = line.replace(
            "{id=2, parentModeId=-1, sfModeId=1, flags=, width=804",
            "{id=2, parentModeId=-1, sfModeId=1, flags=, width=402",
        )
        self.assertEqual(runner.parse_mode_sizes(two), {(804, 1748), (402, 1748)})
        with self.assertRaises(runner.Failure):
            runner.parse_mode_sizes("nothing")

    def test_the_overlay_list_and_the_users_and_the_probe_output(self) -> None:
        listing = (
            "android\n[x] android.kernarium.edges:edges_a\n[ ] android.kernarium.edges:edges_b\n"
            "[x] com.android.internal.display.cutout.emulation.tall\n"
        )
        slots = runner.helper_slots(runner.parse_overlay_list(listing))
        self.assertEqual(slots, {"edges_a": True, "edges_b": False})
        users = runner.parse_users(
            "Users:\n\tUserInfo{0:Owner:c13} running\n\tUserInfo{10:probe:400} \n"
        )
        self.assertEqual(users, [(0, True), (10, False)])
        rows = runner.parse_probe_output(
            "L=null T=Rect(1, 2 - 3, 4) R=null B=null S=Rect(0, 4 - 0, 0)\n"
        )
        self.assertEqual(
            rows,
            [{"L": None, "T": "Rect(1, 2 - 3, 4)", "R": None, "B": None, "S": "Rect(0, 4 - 0, 0)"}],
        )
        with self.assertRaises(runner.Failure):
            runner.parse_probe_output("garbage\n")


class ScriptedGuest:
    """A guest whose property follows a script: `settings put` writes the request, and the answers appear after it."""

    def __init__(self, answers: list[str], overlay_lists: list[str] | None = None) -> None:
        self.answers = list(answers)
        self.written: list[str] = []
        self.current = ""
        # What `cmd overlay list` prints at each call, the last one again after that.
        self.overlay_lists = list(overlay_lists or [""])

    def alive(self) -> None:
        pass

    def shell(self, command: str, timeout: float = 0) -> str:
        if command.startswith("settings put global"):
            self.written.append(command)
            return ""
        if command.startswith("cmd overlay list"):
            return (
                self.overlay_lists.pop(0) if len(self.overlay_lists) > 1 else self.overlay_lists[0]
            )
        if command.startswith("getprop"):
            if self.written and self.answers:
                self.current = self.answers.pop(0)
            return self.current + "\n"
        return ""


OVERLAYS_OFF = "[ ] android.kernarium.edges:edges_a\n"
OVERLAYS_A = "[x] android.kernarium.edges:edges_a\n"
OVERLAYS_B = "[x] android.kernarium.edges:edges_b\n"


class ProtocolTests(unittest.TestCase):
    def test_a_request_is_written_and_its_answers_are_followed_by_id_and_generation(self) -> None:
        display = runner.Display("phone", 804, 1748, 320)
        edges = runner.Edges(ScriptedGuest([]), display)
        request_id = edges.next_id()
        generation = edges.generation + 1
        guest = ScriptedGuest(
            [
                "v=1 n=ffffffff g=9 d=- s=applied",
                f"v=1 n={request_id} g={generation} d=0a829a34 s=pending",
                f"v=1 n={request_id} g={generation} d=0a829a34 s=applied",
            ],
            overlay_lists=[OVERLAYS_OFF, OVERLAYS_A],
        )
        edges = runner.Edges(guest, display)
        edges.counter = int(request_id[3:], 16) - 1
        answered = edges.apply("top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37")
        self.assertEqual(answered.state, "applied")
        self.assertEqual(answered.digest, "0a829a34")
        self.assertIsNotNone(answered.pending_seconds)
        self.assertEqual(len(guest.written), 1)
        self.assertIn("m=a top=0,28,189,73", guest.written[0])
        self.assertEqual(len(edges.commit_times), 1)

    def test_only_a_change_of_the_enabled_slot_is_a_commit(self) -> None:
        display = runner.Display("phone", 804, 1748, 320)
        body = "top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37"
        # A duplicate: the slot in force is the same before and after, however the request is answered.
        guest = ScriptedGuest(
            ["v=1 n=ffffffff g=9 d=0a829a34 s=applied"], overlay_lists=[OVERLAYS_A]
        )
        edges = runner.Edges(guest, display)
        edges.counter = 0
        request_id = edges.next_id()
        edges.counter = 0
        guest.answers = [f"v=1 n={request_id} g=1 d=0a829a34 s=applied"]
        self.assertEqual(edges.apply(body).state, "applied")
        self.assertEqual(edges.commit_times, [], "a duplicate is no commit")
        # A change of slot is one, and so is off.
        guest = ScriptedGuest([], overlay_lists=[OVERLAYS_A, OVERLAYS_B, OVERLAYS_B, OVERLAYS_OFF])
        edges = runner.Edges(guest, display)
        request_id = edges.next_id()
        edges.counter = 0
        guest.answers = [f"v=1 n={request_id} g=1 d=0a829a34 s=applied"]
        edges.apply(body)
        self.assertEqual(len(edges.commit_times), 1)
        request_id = edges.next_id()
        edges.counter = 1
        guest.answers = [f"v=1 n={request_id} g=2 d=off s=off"]
        edges.apply("off")
        self.assertEqual(len(edges.commit_times), 2, "off with a slot in force is a change")

    def test_a_check_a_refusal_and_a_duplicate_are_not_counted_when_the_caller_says_so(
        self,
    ) -> None:
        display = runner.Display("phone", 804, 1748, 320)
        guest = ScriptedGuest([], overlay_lists=[OVERLAYS_A, OVERLAYS_B])
        edges = runner.Edges(guest, display)
        request_id = edges.next_id()
        edges.counter = 0
        guest.answers = [f"v=1 n={request_id} g=1 d=0a829a34 s=applied"]
        edges.send("a", "top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37", count=False)
        self.assertEqual(edges.commit_times, [])
        self.assertIsNotNone(edges.last)

    def test_the_unchanged_id_is_written_again_with_another_generation(self) -> None:
        guest = ScriptedGuest([])
        edges = runner.Edges(guest, runner.Display("phone", 804, 1748, 320))
        edges.last = ("0a0b0c0d", 99999, "off")
        slept = []
        original = runner.time.sleep
        runner.time.sleep = slept.append
        try:
            edges.notify_unchanged(3)
        finally:
            runner.time.sleep = original
        lines = [command.split("'")[1] if "'" in command else command for command in guest.written]
        self.assertEqual(len(lines), 3)
        generations = [int(re.search(r" g=(\d+) ", line).group(1)) for line in lines]
        self.assertEqual(len(set(generations)), 3, "each write changes the value")
        self.assertTrue(all(1 <= generation <= 99999 for generation in generations))
        self.assertTrue(all(" n=0a0b0c0d " in line for line in lines), "the id never changes")

    def test_the_ids_are_eight_hex_digits_and_distinct(self) -> None:
        edges = runner.Edges(ScriptedGuest([]), runner.Display("phone", 804, 1748, 320))
        ids = [edges.next_id() for _ in range(300)]
        self.assertEqual(len(set(ids)), 300)
        self.assertTrue(all(re.fullmatch(r"[0-9a-f]{8}", item) for item in ids))

    def test_the_digest_of_a_body_and_the_literal_off(self) -> None:
        # The answer names the digest of a body and the literal `off` for off, whose own digest is b4dc66dd.
        self.assertEqual(
            runner.digest_of("top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37"), "0a829a34"
        )
        self.assertEqual(runner.digest_of("off"), "b4dc66dd")
        shapes = {shape.body: shape for shape in runner.Fixture.load().shapes}
        self.assertEqual(shapes["off"].digest, "b4dc66dd")
        for body, shape in shapes.items():
            self.assertEqual(runner.digest_of(shape.canonical), shape.digest, body)

    def test_the_churn_run_is_judged_on_real_changes_and_the_limit_a_trial_leaves(self) -> None:
        applied = ["applied"] * runner.CHURN_CHANGES
        self.assertEqual(runner.CHURN_CHANGES, 11)
        self.assertIsNone(runner.judge_churn(applied + ["refused:busy"], runner.CHURN_CHANGES))
        # A cap of twelve (a trial that does not count its rollback) is a defect, not a pass.
        self.assertIsNotNone(
            runner.judge_churn(applied + ["applied", "refused:busy"], runner.CHURN_CHANGES + 1)
        )
        self.assertIsNotNone(runner.judge_churn(applied + ["applied"], runner.CHURN_CHANGES))
        # Duplicates that answered applied are not changes.
        self.assertIsNotNone(
            runner.judge_churn(applied + ["refused:busy"], runner.CHURN_CHANGES - 1)
        )
        self.assertIsNotNone(runner.judge_churn(["applied"] * 5 + ["refused:busy"], 5))

    def test_the_strings_that_read_as_no_cutout_need_one_row_each(self) -> None:
        specs = runner.NO_CUTOUT_SPECS
        nothing = {"L": None, "T": None, "R": None, "B": None, "S": "Rect(0, 0 - 0, 0)"}
        self.assertIsNone(runner.malformed_problems(specs, [dict(nothing) for _ in specs]))
        self.assertIn("answered 0 lines", runner.malformed_problems(specs, []) or "")
        self.assertIn(
            f"answered {len(specs) - 1} lines",
            runner.malformed_problems(specs, [dict(nothing) for _ in specs[:-1]]) or "",
        )
        parsed = dict(nothing, T="Rect(0, 0 - 10, 10)")
        self.assertIn(
            "did not read as no cutout",
            runner.malformed_problems(specs, [parsed] + [dict(nothing)] * (len(specs) - 1)) or "",
        )

    def test_a_string_whose_second_piece_is_rejected_reads_as_no_cutout_at_all(self) -> None:
        # The first piece is complete and the second has a command the path parser does not know: p0007 reads the whole
        # string as no cutout, so the complete first piece must not show. The second piece must reach the path parser,
        # which the framework lets through only from five characters on (MINIMAL_ACCEPTABLE_PATH_LENGTH).
        rejected = [
            spec
            for spec in runner.NO_CUTOUT_SPECS
            if "@bottom" in spec and spec.startswith("M -10,0 H 10 V 30 H -10 Z")
        ]
        self.assertEqual(rejected, ["M -10,0 H 10 V 30 H -10 Z @bottom X 5 6"])
        for spec in rejected:
            self.assertGreaterEqual(len(spec.split("@bottom", 1)[1]), runner.MINIMAL_PIECE_LENGTH)

    def test_a_piece_the_framework_skips_for_its_length_is_not_a_string_the_path_parser_rejects(
        self,
    ) -> None:
        # CutoutSpecification.parseSvgPathSpec returns before the path parser for a piece under five characters: " X 5"
        # after `@bottom` is four, so the string reads as it does without the piece and the complete first piece stays.
        # The row is what the Android 17 guest answered for it.
        row = runner.parse_probe_output(
            "L=null T=Rect(392, 0 - 412, 30) R=null B=null S=Rect(0, 30 - 0, 0)\n"
        )[0]
        spec = "M -10,0 H 10 V 30 H -10 Z @bottom X 5"
        self.assertEqual(runner.SHORT_PIECE_SPECS, (spec,))
        self.assertNotIn(spec, runner.NO_CUTOUT_SPECS)
        self.assertEqual(runner.without_last_piece(spec), "M -10,0 H 10 V 30 H -10 Z")
        self.assertLess(len(spec.split("@bottom", 1)[1]), runner.MINIMAL_PIECE_LENGTH)
        self.assertIsNone(
            runner.bare_command_problems(
                runner.SHORT_PIECE_SPECS, [dict(row)], [dict(row)], "short piece"
            )
        )
        # The row of the guest is what a string that must read as no cutout may not answer.
        self.assertIsNotNone(runner.malformed_problems(runner.SHORT_PIECE_SPECS, [dict(row)]))
        nothing = {"L": None, "T": None, "R": None, "B": None, "S": "Rect(0, 0 - 0, 0)"}
        self.assertIn(
            "short piece",
            runner.bare_command_problems(
                runner.SHORT_PIECE_SPECS, [dict(nothing)], [dict(nothing)], "short piece"
            )
            or "",
        )

    def test_the_parser_check_passes_on_what_the_android_17_guest_answered(self) -> None:
        nothing = {"L": None, "T": None, "R": None, "B": None, "S": "Rect(0, 0 - 0, 0)"}
        kept = runner.parse_probe_output(
            "L=null T=Rect(392, 0 - 412, 30) R=null B=null S=Rect(0, 30 - 0, 0)\n"
        )[0]
        # What the guest answered: the strings the path parser rejects read as no cutout, and the strings that end in a bare
        # command letter or in a piece the framework skips read as they do without it.
        answers = {spec: nothing for spec in runner.NO_CUTOUT_SPECS}
        for spec in runner.BARE_COMMAND_SPECS + runner.SHORT_PIECE_SPECS:
            answers[spec] = kept
            answers[
                runner.without_bare_command(spec)
                if spec in runner.BARE_COMMAND_SPECS
                else runner.without_last_piece(spec)
            ] = kept

        def probe(answered):
            def run_probe(run, cases):
                rows = []
                for spec, width, height in cases:
                    if spec in answered:
                        rows.append(dict(answered[spec]))
                        continue
                    bounds = path_bounds(spec, width, height)
                    texts = {
                        name: "Rect(%d, %d - %d, %d)" % bounds[name] if name in bounds else None
                        for name in ("top", "bottom")
                    }
                    rows.append(
                        {
                            "L": None,
                            "T": texts["top"],
                            "R": None,
                            "B": texts["bottom"],
                            "S": "Rect(0, 0 - 0, 0)",
                        }
                    )
                return rows

            return run_probe

        def check(answered):
            notes: list[str] = []
            run = types.SimpleNamespace(
                fixture=runner.Fixture.load(), display=PHONE, note=notes.append
            )
            saved = runner.probe_run
            runner.probe_run = probe(answered)
            try:
                runner.check_parser(run)
            finally:
                runner.probe_run = saved
            return notes

        self.assertIn("parser:", check(answers)[-1])
        # The string with the short piece answered as no cutout, or a longer unknown piece answered as the first piece, fails.
        short = runner.SHORT_PIECE_SPECS[0]
        with self.assertRaises(runner.Failure):
            check({**answers, short: nothing})
        longer = runner.NO_CUTOUT_SPECS[-1]
        with self.assertRaises(runner.Failure) as raised:
            check({**answers, longer: kept})
        self.assertIn(longer, str(raised.exception))

    def test_a_bare_command_letter_is_an_empty_command_and_the_complete_piece_stays(self) -> None:
        # The row the Android 17 guest answered for the first of these (the parser probe's own output line).
        row = runner.parse_probe_output(
            "L=null T=Rect(392, 0 - 412, 30) R=null B=null S=Rect(0, 30 - 0, 0)\n"
        )[0]
        specs = runner.BARE_COMMAND_SPECS
        self.assertEqual(specs[0], "M -10,0 H 10 V 30 H -10 Z @bottom M 1,1 H")
        self.assertEqual(
            runner.without_bare_command(specs[0]), "M -10,0 H 10 V 30 H -10 Z @bottom M 1,1"
        )
        self.assertEqual(
            runner.without_bare_command(specs[1]), "M -10,0 H 10 V 30 H -10 Z @left @bottom M 4,4"
        )
        # The reader of this test, which stands in for the framework's path parser, reads the same bounds from the
        # string and from the string without the letter: the top piece, and no bottom piece (a point has no area).
        top = path_bounds(specs[0], 804, 1748)
        self.assertEqual(top, {"top": (392, 0, 412, 30)})
        self.assertEqual(path_bounds(runner.without_bare_command(specs[0]), 804, 1748), top)
        self.assertEqual(runner.rect_of(row["T"]), top["top"])
        self.assertEqual(row["B"], None)
        self.assertEqual(
            path_bounds(runner.without_bare_command(specs[1]), 804, 1748).keys(), {"top"}
        )
        # The judge: equal rows that keep a piece pass; a piece lost, or a row that differs from the trimmed string's,
        # does not.
        rows = [dict(row), dict(row)]
        self.assertIsNone(runner.bare_command_problems(specs, rows, [dict(row), dict(row)]))
        nothing = {"L": None, "T": None, "R": None, "B": None, "S": "Rect(0, 0 - 0, 0)"}
        self.assertIn(
            "lost the piece",
            runner.bare_command_problems(specs, [dict(nothing)] * 2, [dict(nothing)] * 2) or "",
        )
        self.assertIn(
            "not as it does without",
            runner.bare_command_problems(specs, rows, [dict(row), dict(nothing)]) or "",
        )
        self.assertIn("answered 1", runner.bare_command_problems(specs, rows[:1], rows[:1]) or "")

    def test_the_request_at_boot_is_a_shape_of_the_display_it_boots(self) -> None:
        fixture = runner.Fixture.load()
        for name, display in fixture.displays.items():
            if not any(shape.display == name and shape.body != "off" for shape in fixture.shapes):
                continue
            chosen = runner.boot_request_shape(fixture, display, None)
            self.assertEqual(chosen.display, name)
            self.assertNotEqual(chosen.body, "off")
            self.assertIn(chosen, fixture.shapes)
            # One that is not the shape in force, when the display has another.
            others = [
                shape
                for shape in fixture.shapes
                if shape.display == name and shape.body not in ("off", chosen.body)
            ]
            if others:
                self.assertNotEqual(
                    runner.boot_request_shape(fixture, display, chosen.body).body, chosen.body
                )
        # The island of the phone is not a shape of a display that takes corners only: the iPad's request carries none.
        ipad = runner.boot_request_shape(fixture, fixture.displays["ipad"], None)
        self.assertTrue(ipad.body.startswith("top=- bottom=- "), ipad.body)
        landscape = runner.boot_request_shape(fixture, fixture.displays["landscape"], None)
        self.assertTrue(landscape.body.startswith("top=- bottom=- "), landscape.body)
        with self.assertRaises(runner.Failure):
            runner.boot_request_shape(fixture, runner.Display("none", 1, 1, 1), None)

    def test_the_persistence_check_takes_its_own_budget(self) -> None:
        class Stop(Exception):
            pass

        calls: list[str] = []

        def apply(body: str):
            calls.append("apply")
            raise Stop()

        edges = types.SimpleNamespace(
            commit_times=[float(number) for number in range(runner.CHURN_CHANGES)], apply=apply
        )
        shape = runner.Shape(
            "island",
            "phone",
            "top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37",
            "",
            "00000000",
            "",
            None,
        )
        run = types.SimpleNamespace(edges=edges, shape_in_force=shape, note=lambda text: None)
        original = runner.restart
        runner.restart = lambda r, settle=True: (
            calls.append("restart"),
            r.edges.commit_times.clear(),
        )
        try:
            with self.assertRaises(Stop):
                runner.check_persistence(run)
        finally:
            runner.restart = original
        self.assertEqual(
            calls,
            ["restart", "apply"],
            "the churn left the boot's budget spent: a fresh boot comes first",
        )
        # With budget left nothing restarts.
        calls.clear()
        edges.commit_times[:] = [1.0]
        runner.restart = lambda r, settle=True: calls.append("restart")
        try:
            with self.assertRaises(Stop):
                runner.check_persistence(run)
        finally:
            runner.restart = original
        self.assertEqual(calls, ["apply"])

    def test_the_catalogue_names_each_check_once_and_has_the_partial_parse_cases(self) -> None:
        names = [name for name, _ in runner.CHECKS]
        self.assertEqual(len(names), len(set(names)))
        for needed in (
            "boot answer",
            "one mode",
            "parser",
            "shapes",
            "negative",
            "duplicates and checks",
            "kill in a trial",
            "churn",
            "persistence",
            "first request",
            "users",
            "helper",
            "process",
            "job",
        ):
            self.assertIn(needed, names)
        # The first piece of each string that has a bare command letter is complete, and the framework keeps it.
        self.assertTrue(
            all(
                "@bottom" in spec and spec.startswith("M -10,0 H 10 V 30 H -10 Z")
                for spec in runner.BARE_COMMAND_SPECS
            )
        )


class CapturedDumpTests(unittest.TestCase):
    """The readers against what an Android 17 guest printed (`edges_android17/`). Each file keeps only the lines its reader
    parses, and the neighbours that show what the reader must skip, verbatim from the command's output: `dumpsys display` (the
    built-in display device's line, with the logical display's two info lines beside it; the no-cutout file is that line from a
    guest that showed nothing of the shape after a hard stop; the corners-only file is the shape capture's device line with its
    cutout field cut out), `cmd overlay list` (the framework's overlays: the header, two other lines and the helper's two) and
    `dumpsys jobscheduler` (a setting header, the helper's entry of the quota table, one other job and the helper's two jobs)."""

    def test_the_overlay_list_of_the_guest_gives_the_helpers_slots(self) -> None:
        slots = runner.helper_slots(runner.parse_overlay_list(capture("cmd-overlay-list.txt")))
        self.assertEqual(slots, {"edges_a": True, "edges_b": False})

    def test_the_helpers_content_job_is_found_among_the_jobs_and_not_in_the_tables_above_them(
        self,
    ) -> None:
        jobs = runner.helper_jobs(capture("dumpsys-jobscheduler.txt"))
        self.assertEqual(sorted(jobs), ["7301", "7303"])
        self.assertIn("kernarium_display_edges", jobs["7301"])
        self.assertNotIn("kernarium_display_edges", jobs["7303"])
        self.assertTrue(jobs["7301"].lstrip().startswith("JOB #u0a89/7301"))

    def run_with(self, dump: str):
        notes: list[str] = []
        guest = types.SimpleNamespace(shell=lambda command, timeout=0: dump)
        return types.SimpleNamespace(guest=guest, note=notes.append), notes

    def test_the_job_check_passes_on_the_capture_and_names_the_content_job(self) -> None:
        run, notes = self.run_with(capture("dumpsys-jobscheduler.txt"))
        runner.check_job(run)
        self.assertEqual(len(notes), 1)
        self.assertIn("7301", notes[0])

    def test_the_job_check_fails_without_a_helper_job_or_a_trigger_or_with_two_watches(
        self,
    ) -> None:
        dump = capture("dumpsys-jobscheduler.txt")
        before_helper = dump[: dump.index("  JOB #u0a89/7301")]
        run, _ = self.run_with(before_helper)
        with self.assertRaises(runner.Failure) as raised:
            runner.check_job(run)
        self.assertIn("no job of the helper", str(raised.exception))
        # The helper's name in the quota tables above the jobs is no job: the header and the tables alone pass nothing.
        self.assertIn("android.kernarium.edges::", before_helper)
        run, _ = self.run_with(
            dump.replace(
                "content://settings/global/kernarium_display_edges",
                "content://settings/global/other",
            )
        )
        with self.assertRaises(runner.Failure) as raised:
            runner.check_job(run)
        self.assertIn("no content trigger", str(raised.exception))
        both = dump.replace("JOB #u0a89/7303", "JOB #u0a89/7302")
        run, _ = self.run_with(both)
        with self.assertRaises(runner.Failure) as raised:
            runner.check_job(run)
        self.assertIn("exactly one", str(raised.exception))

    def test_a_persisted_content_job_fails(self) -> None:
        dump = capture("dumpsys-jobscheduler.txt").replace(
            "      Trigger update delay:", "      PERSISTED\n      Trigger update delay:", 1
        )
        run, _ = self.run_with(dump)
        with self.assertRaises(runner.Failure) as raised:
            runner.check_job(run)
        self.assertIn("persisted", str(raised.exception))


class BackExclusionTests(unittest.TestCase):
    """The back handler check of the swipe region row against `dumpsys activity service SystemUIService` of a guest with
    a 68 px bottom band: the lines the reader parses, with their neighbours, after taps in the left edge at y=1615 and
    y=1616 of the 804x1748 display (`edges_android17/dumpsys-systemui-back-gesture.txt`)."""

    CAPTURE = "dumpsys-systemui-back-gesture.txt"

    def dump(
        self, above: list[int], others: list[int], inset: int = 68, gesture: str = "64.0"
    ) -> str:
        """The capture with these of its two logged downs, 0 and 1, in each log, and these values of the exclusion."""
        text = capture(self.CAPTURE)
        downs = re.findall(r"Gesture \[\d+ .*", text)
        self.assertEqual(len(downs), 2)
        logs = (
            f"      mGestureLogInsideInsets={chr(10).join(downs[index] for index in above)}\n"
            f"      mGestureLogOutsideInsets={chr(10).join(downs[index] for index in others)}\n"
        )
        text, replaced = re.subn(
            r"(?ms)^ *mGestureLogInsideInsets=.*?(?=^ *mTrackpadsConnected=)", lambda _: logs, text
        )
        self.assertEqual(replaced, 1)
        for name, value in (("mBottomSafeInset", str(inset)), ("mBottomGestureHeight", gesture)):
            text, replaced = re.subn(rf"(?m)^( *{name}=).*$", rf"\g<1>{value}", text)
            self.assertEqual(replaced, 1, name)
        return text

    def problem(self, before: str, after: str, x: int = 2) -> tuple[str | None, list[str]]:
        taps: list[str] = []
        dumps = [before, after]

        def shell(command: str, timeout: float = 0) -> str:
            if command.startswith("input tap "):
                taps.append(command)
                return ""
            return dumps.pop(0)

        return runner.back_exclusion_problem(types.SimpleNamespace(shell=shell), 1616, x), taps

    def test_the_capture_gives_one_down_on_each_side_of_the_dumped_exclusion(self) -> None:
        above, others = runner.parse_back_downs(capture(self.CAPTURE))
        self.assertEqual((len(above), len(others)), (1, 1))
        self.assertLess(max(above), min(others))
        self.assertEqual(runner.parse_back_line(capture(self.CAPTURE)), 1616)

    def test_an_exclusion_that_starts_at_the_swipe_region_passes(self) -> None:
        problem, taps = self.problem(self.dump([], []), capture(self.CAPTURE))
        self.assertIsNone(problem)
        self.assertEqual(taps, ["input tap 2 1615", "input tap 2 1616"])

    def test_the_taps_go_to_the_column_given(self) -> None:
        _, taps = self.problem(self.dump([], []), capture(self.CAPTURE), x=801)
        self.assertEqual(taps, ["input tap 801 1615", "input tap 801 1616"])

    def test_a_dumped_exclusion_elsewhere_fails(self) -> None:
        for inset, line in ((0, 1684), (109, 1575)):
            problem, _ = self.problem(self.dump([], [], inset), self.dump([0], [1], inset))
            self.assertIn(
                f"starts at y={line} before the taps and at y={line} after them, not at y=1616",
                problem or "",
            )

    def test_an_exclusion_that_moves_between_the_taps_fails(self) -> None:
        # At y=1684 the first tap is above it, at y=1575 the second in it: the taps alone would pass.
        problem, _ = self.problem(self.dump([], [], 0), self.dump([0], [1], 109))
        self.assertIn("starts at y=1684 before the taps and at y=1575 after them", problem or "")

    def test_the_dumped_exclusion_is_judged_before_and_after_the_taps(self) -> None:
        self.assertIsNotNone(self.problem(self.dump([], [], 0), self.dump([0], [1]))[0])
        self.assertIsNotNone(self.problem(self.dump([], []), self.dump([0], [1], 0))[0])

    def test_a_fraction_of_a_pixel_counts_for_the_row_below_it(self) -> None:
        self.assertIsNone(
            self.problem(self.dump([], [], gesture="64.5"), self.dump([0], [1], gesture="64.5"))[0]
        )
        self.assertIsNotNone(
            self.problem(self.dump([], [], gesture="63.5"), self.dump([0], [1], gesture="63.5"))[0]
        )

    def test_taps_counted_on_the_wrong_side_fail(self) -> None:
        for above, others, counted in (
            ([0, 1], [], "counted 2 above its bottom exclusion and 0 in it"),
            ([], [0, 1], "counted 0 above its bottom exclusion and 2 in it"),
        ):
            problem, _ = self.problem(self.dump([], []), self.dump(above, others))
            self.assertIn(counted, problem or "")

    def test_downs_in_the_wrong_order_fail(self) -> None:
        self.assertIsNotNone(self.problem(self.dump([], []), self.dump([1], [0]))[0])

    def test_downs_logged_before_the_taps_do_not_count(self) -> None:
        problem, _ = self.problem(capture(self.CAPTURE), capture(self.CAPTURE))
        self.assertIn("counted 0 above its bottom exclusion and 0 in it", problem or "")

    def test_a_dump_without_the_back_gesture_logs_fails_loudly(self) -> None:
        with self.assertRaises(runner.Failure):
            runner.parse_back_downs("SERVICE com.android.systemui/.SystemUIService\n")

    def test_a_dump_without_a_value_of_the_exclusion_fails_loudly(self) -> None:
        for name in ("displaySize", "mBottomSafeInset", "mBottomGestureHeight"):
            dump = "\n".join(
                line for line in capture(self.CAPTURE).splitlines() if f"{name}=" not in line
            )
            with self.assertRaises(runner.Failure, msg=name):
                runner.parse_back_line(dump)


class GestureLineWaitTests(unittest.TestCase):
    """The swipe region row's wait for Quickstep's region and SystemUI's back gesture, without a guest."""

    EXPECTED = (0, 1616, 804, 1748)

    def wait(self, regions: list, wrong_edge: int | None = None) -> list[int]:
        """Runs the wait over these answers of the launcher's dump (the last one stays); the columns tapped."""
        columns: list[int] = []

        def swipe_region(guest):
            answer = regions.pop(0) if len(regions) > 1 else regions[0]
            if isinstance(answer, Exception):
                raise answer
            return answer

        def back_exclusion_problem(guest, top, x):
            self.assertEqual(top, 1616)
            columns.append(x)
            return "elsewhere" if x == wrong_edge else None

        run = types.SimpleNamespace(guest=None, display=types.SimpleNamespace(width=804))
        with (
            mock.patch.object(runner, "swipe_region", swipe_region),
            mock.patch.object(runner, "back_exclusion_problem", back_exclusion_problem),
            mock.patch.object(runner, "LIVE_SETTLE_SECONDS", 0.05),
            mock.patch.object(runner.time, "sleep", lambda seconds: None),
        ):
            runner.await_gesture_lines(run, 7, self.EXPECTED, "step")
        return columns

    def test_both_side_edges_are_tapped(self) -> None:
        self.assertEqual(self.wait([(7, self.EXPECTED)]), [2, 801])

    def test_either_edge_alone_fails(self) -> None:
        for column in (2, 801):
            with self.assertRaisesRegex(runner.Failure, f"step: .*x={column}: elsewhere"):
                self.wait([(7, self.EXPECTED)], wrong_edge=column)

    def test_a_dump_without_a_region_for_a_moment_is_asked_again(self) -> None:
        self.assertEqual(self.wait([runner.Failure("no region"), (7, self.EXPECTED)]), [2, 801])

    def test_a_region_that_stays_elsewhere_fails_without_a_tap(self) -> None:
        with self.assertRaisesRegex(runner.Failure, r"step: Launcher3 swipe region \(0, 1584"):
            self.wait([(7, (0, 1584, 804, 1748))])

    def test_a_restarted_launcher_fails(self) -> None:
        with self.assertRaisesRegex(runner.Failure, "Launcher3 restarted"):
            self.wait([(8, self.EXPECTED)])


class RangeVectorTests(unittest.TestCase):
    def test_the_fixtures_range_rows_carry_the_digest_and_the_state(self) -> None:
        fixture = runner.Fixture.load()
        phone = [item for item in fixture.ranges if item[1] == "phone"]
        self.assertGreaterEqual(len(phone), 12)
        for name, _display, _body, digest, state in phone:
            self.assertEqual(state, "refused:range", name)
            self.assertRegex(digest, r"^[0-9a-f]{8}$", name)
        first = phone[0]
        self.assertEqual(first[0], "phone-x-below")
        self.assertEqual(first[3], "fed1d794")

    def test_the_negative_check_judges_the_answers_state_and_digest(self) -> None:
        fixture = runner.Fixture.load()
        name, _display, body, digest, state = [
            item for item in fixture.ranges if item[1] == "phone"
        ][0]
        display = fixture.displays["phone"]
        shape = runner.display_shapes(types.SimpleNamespace(fixture=fixture, display=display))[0]

        def run_with(answer_lines: list[str]):
            sent: list[str] = []

            class Edges:
                def check(self, text):
                    return runner.Answered(
                        "x", 1, None, 0.1, f"v=1 n=x g=1 d={shape.digest} s=applied"
                    )

                def send_line(self, line, request_id, generation, seconds=0):
                    return runner.Answered(request_id or "-", generation or 0, None, 0.1, "")

                def apply(self, text):
                    sent.append(text)
                    return runner.Answered("x", 1, None, 0.1, answer_lines.pop(0))

            fixture_no_syntax = runner.Fixture(
                fixture.displays, fixture.shapes, fixture.ranges[:1], []
            )
            run = types.SimpleNamespace(
                guest=types.SimpleNamespace(shell=lambda *a, **k: "", adb_run=None),
                edges=Edges(),
                fixture=fixture_no_syntax,
                display=display,
                shape_in_force=shape,
                note=lambda text: None,
            )
            return run, sent

        original = (runner.ensure_in_force, runner.overlays, runner.display_state)
        runner.ensure_in_force = lambda run: shape
        runner.overlays = lambda guest: {}
        runner.display_state = lambda guest: None
        try:
            run, _ = run_with([f"v=1 n=x g=1 d={digest} s={state}"])
            run.guest.adb_run = lambda *a, **k: types.SimpleNamespace(
                returncode=1, stdout=b"Non-root users cannot fabricate"
            )
            runner.check_negative(run)
            run, _ = run_with([f"v=1 n=x g=1 d={digest} s=applied"])
            with self.assertRaises(runner.Failure) as raised:
                runner.check_negative(run)
            self.assertIn(f"not {state} with digest {digest}", str(raised.exception))
            run, _ = run_with(["v=1 n=x g=1 d=00000000 s=refused:range"])
            with self.assertRaises(runner.Failure):
                runner.check_negative(run)
        finally:
            runner.ensure_in_force, runner.overlays, runner.display_state = original


class CascadeTests(unittest.TestCase):
    """A check that fails must not make the next one raise or fail for its own reasons."""

    SHAPE = runner.Shape(
        "island",
        "phone",
        "top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37",
        "",
        "0a829a34",
        "",
        None,
    )

    def run_for(self, answers: list[str], shape_in_force=None):
        calls: list[str] = []

        class Edges:
            commit_times: list[float] = []

            def apply(self, body):
                calls.append("apply")
                return runner.Answered("x", 1, None, 0.1, answers.pop(0))

        fixture = runner.Fixture(
            {"phone": runner.Display("phone", 804, 1748, 320)}, [self.SHAPE], [], []
        )
        run = types.SimpleNamespace(
            edges=Edges(),
            fixture=fixture,
            display=fixture.displays["phone"],
            shape_in_force=shape_in_force,
            note=lambda text: None,
        )
        return run, calls

    def test_the_shape_is_put_in_force_when_no_earlier_check_did(self) -> None:
        run, calls = self.run_for(["v=1 n=x g=1 d=0a829a34 s=applied"])
        self.assertIsNone(run.shape_in_force)
        shape = runner.ensure_in_force(run)
        self.assertEqual(shape, self.SHAPE)
        self.assertIs(run.shape_in_force, self.SHAPE)
        self.assertEqual(calls, ["apply"])

    def test_a_shape_that_cannot_be_put_in_force_is_a_failure_not_a_pass(self) -> None:
        run, _ = self.run_for(["v=1 n=x g=1 d=0a829a34 s=error:verify"])
        with self.assertRaises(runner.Failure):
            runner.ensure_in_force(run)
        run, _ = self.run_for(["v=1 n=x g=1 d=ffffffff s=applied"])
        with self.assertRaises(runner.Failure):
            runner.ensure_in_force(run)

    def test_the_duplicates_check_puts_its_shape_in_force_after_the_budget_and_before_it_looks(
        self,
    ) -> None:
        class Stop(Exception):
            pass

        order: list[str] = []
        original = (runner.budget, runner.ensure_in_force, runner.overlays)
        runner.budget = lambda run, count: order.append(f"budget {count}")
        runner.ensure_in_force = lambda run: (order.append("ensure"), self.SHAPE)[1]
        runner.overlays = lambda guest: (order.append("look"), (_ for _ in ()).throw(Stop()))[1]
        try:
            with self.assertRaises(Stop):
                runner.check_duplicates_and_check(types.SimpleNamespace(guest=None, edges=None))
            self.assertEqual(order, ["budget 2", "ensure", "look"])
            order.clear()
            with self.assertRaises(Stop):
                runner.check_disable_by_shell(types.SimpleNamespace(guest=None, edges=None))
            self.assertEqual(order[:2], ["budget 2", "ensure"])
        finally:
            runner.budget, runner.ensure_in_force, runner.overlays = original

    def test_the_persistence_check_takes_the_displays_first_shape_when_none_is_in_force(
        self,
    ) -> None:
        class Stop(Exception):
            pass

        bodies: list[str] = []
        order: list[str] = []
        run, _ = self.run_for([])
        run.edges.apply = lambda body: (
            bodies.append(body),
            runner.Answered("x", 1, None, 0.1, "v=1 n=x g=1 d=0a829a34 s=applied"),
        )[1]
        run.guest = types.SimpleNamespace(
            shell=lambda command, **kwargs: order.append(command) or ""
        )
        original = (runner.budget, runner.restart)
        runner.budget = lambda r, count: None
        runner.restart = lambda r, settle=True: (
            order.append("restart"),
            (_ for _ in ()).throw(Stop()),
        )[1]
        try:
            with self.assertRaises(Stop):
                runner.check_persistence(run)
        finally:
            runner.budget, runner.restart = original
        self.assertEqual(bodies, [self.SHAPE.body])
        # The files are written back before the restart: this check is about the state, not about the writeback.
        self.assertEqual(order, ["sync", "restart"])


class FakeClock:
    """time.monotonic and time.sleep of a run that costs what a test says: the clock moves only when something sleeps or a fake
    guest call takes its time."""

    def __init__(self) -> None:
        self.now = 1000.0
        self.slept: list[float] = []

    def monotonic(self) -> float:
        return self.now

    def sleep(self, seconds: float) -> None:
        self.slept.append(seconds)
        self.now += max(0.0, seconds)

    def namespace(self) -> types.SimpleNamespace:
        return types.SimpleNamespace(
            monotonic=self.monotonic, sleep=self.sleep, time=lambda: self.now
        )


PHONE = runner.Display("phone", 804, 1748, 320)
ISLAND = "top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37"


def resolved_padding(name: str) -> int | None:
    """What the framework resolves for the padding of the corners while the display shows the capture: the shape's own for the
    capture of a display that shows it, the framework's default (0dp) for the captures of a display whose overlay files
    were empty."""
    return runner.parse_resolved_padding(
        "37.0px\n" if name == "dumpsys-display.txt" else "0.0dip\n"
    )


def display_of(name: str) -> "runner.Observed":
    observed = runner.parse_display_dump(capture(name))
    observed.padding = resolved_padding(name)
    return observed


def shown(what) -> "runner.Observed":
    """A capture's name or an observation already made."""
    return what if isinstance(what, runner.Observed) else display_of(what)


class HardStopTests(unittest.TestCase):
    DIGEST = "0a829a34"
    BODY = ISLAND

    def shows(self, name: str) -> bool:
        return runner.mismatch(runner.expected_for(self.BODY, PHONE), display_of(name)) is None

    def test_the_captures_say_whether_the_display_shows_the_shape(self) -> None:
        self.assertTrue(self.shows("dumpsys-display.txt"))
        # The real capture of the guest whose overlay files were empty after a hard stop.
        self.assertFalse(self.shows("dumpsys-display-no-cutout.txt"))
        self.assertFalse(self.shows("dumpsys-display-corners-only.txt"))

    def test_applied_with_the_shape_and_lost_without_it_agree(self) -> None:
        applied = runner.parse_answer("v=1 n=boot g=- d=0a829a34 s=applied")
        lost = runner.parse_answer("v=1 n=boot g=- d=- s=lost")
        assert applied is not None and lost is not None
        self.assertIsNone(
            runner.boot_agreement_problem(applied, self.DIGEST, self.shows("dumpsys-display.txt"))
        )
        self.assertIsNone(
            runner.boot_agreement_problem(
                lost, self.DIGEST, self.shows("dumpsys-display-no-cutout.txt")
            )
        )

    def test_applied_with_nothing_shown_is_the_defect_this_check_exists_for(self) -> None:
        applied = runner.parse_answer("v=1 n=boot g=- d=0a829a34 s=applied")
        assert applied is not None
        problem = runner.boot_agreement_problem(
            applied, self.DIGEST, self.shows("dumpsys-display-no-cutout.txt")
        )
        self.assertIn("applied but the display shows nothing", problem or "")
        self.assertIn(
            "applied with digest ffffffff",
            runner.boot_agreement_problem({**applied, "digest": "ffffffff"}, self.DIGEST, True)
            or "",
        )

    def test_lost_with_the_shape_shown_and_any_other_state_do_not_agree(self) -> None:
        lost = runner.parse_answer("v=1 n=boot g=- d=- s=lost")
        assert lost is not None
        self.assertIn(
            "lost but the display shows the shape",
            runner.boot_agreement_problem(lost, self.DIGEST, True) or "",
        )
        for state in ("off", "refused:range", "pending", "error:commit"):
            self.assertIn(
                "neither applied nor lost",
                runner.boot_agreement_problem({**lost, "state": state}, self.DIGEST, False) or "",
                state,
            )

    def test_the_boot_answer_is_waited_for_and_a_missing_one_is_a_failure(self) -> None:
        lines = iter(["", "v=1 n=0000000a g=3 d=0a829a34 s=applied", "v=1 n=boot g=- d=- s=lost"])
        run = types.SimpleNamespace(edges=types.SimpleNamespace(property=lambda: next(lines)))
        original = runner.time.sleep
        runner.time.sleep = lambda seconds: None
        try:
            self.assertEqual(runner.boot_answer_at_start(run, 30.0)["state"], "lost")
            quiet = types.SimpleNamespace(edges=types.SimpleNamespace(property=lambda: ""))
            with self.assertRaises(runner.Failure):
                runner.boot_answer_at_start(quiet, 0.0)
        finally:
            runner.time.sleep = original


class HardStopCheckHarness(unittest.TestCase):
    """check_boot_after_hard_stop against a guest whose clock, answers and display are scripted. The fake Edges costs what the
    real one does: `send` returns when the answer is seen, and `apply` (a send that counts) then asks the overlay manager what
    is enabled, as the real `send` does."""

    QUERY_SECONDS = 4.0
    ADB_DISCONNECT_SECONDS = 2.0

    def run_the_check(
        self,
        boot_lines: list[str],
        captures: list[str],
        *,
        logcat: str = "",
        watch_lines=None,
        display: str = "phone",
        in_force: str | None = None,
        only_shape: bool = False,
        stops: int = 1,
        signal_delay: float = 0.0,
        survives: bool = False,
        slot_after_repair: str = "edges_a",
    ):
        """Runs the check for `stops` stops; each boot shows `captures[stop]`, whose `boot_lines[stop]` is the answer property.
        Returns (events, restarts, clock) where restarts is a list of (stop_at, seen_at, signalled)."""
        fixture = runner.Fixture.load()
        if only_shape:
            first = next(
                shape
                for shape in fixture.shapes
                if shape.display == display and shape.body != "off"
            )
            fixture.shapes = [shape for shape in fixture.shapes if shape.display != display] + [
                first
            ]
        shapes = [
            shape for shape in fixture.shapes if shape.display == display and shape.body != "off"
        ]
        clock = FakeClock()
        events: list[str] = []
        restarts: list[tuple[float | None, float | None, float | None]] = []
        state = {"stop": -1, "answered": None}
        digests = {shape.body: shape.digest for shape in fixture.shapes}

        class Edges:
            def send(self, mode, body, seconds=15.0, count=True):
                clock.sleep(0.4)  # the answer arrives
                seen = clock.now
                state["answered"] = seen
                if count:
                    events.append("overlay query")
                    clock.sleep(HardStopCheckHarness.QUERY_SECONDS)
                events.append(f"send {mode} {body.split()[0] if body != 'off' else 'off'}")
                digest = "off" if body == "off" else digests[body]
                answered_state = "off" if body == "off" else "applied"
                return runner.Answered(
                    "x", 1, None, 0.4, f"v=1 n=x g=1 d={digest} s={answered_state}", seen
                )

            def apply(self, body):
                if state["stop"] >= 0:
                    state["repaired"] = True
                return self.send("a", body)

            def check(self, body):
                events.append("check")
                return runner.Answered("x", 1, None, 0.1, "v=1 n=x g=2 d=- s=lost", clock.now)

            def property(self):
                return boot_lines[state["stop"]]

            def enabled_slots(self):
                # The slot in force: a request that changes it is a commit. `slot_after_repair` is what it is after the first
                # request that follows the restart.
                if state["stop"] >= 0 and "repaired" in state:
                    return (slot_after_repair,)
                return ("edges_a",)

        def restart(r, settle=True, stop_at=None):
            seen = state["answered"]
            if stop_at is not None:
                clock.sleep(stop_at - clock.now)
                clock.sleep(signal_delay)
                signalled = clock.now
                clock.sleep(HardStopCheckHarness.ADB_DISCONNECT_SECONDS)
            else:
                # The old stop: the adb client is disconnected first, then the emulator is signalled.
                clock.sleep(HardStopCheckHarness.ADB_DISCONNECT_SECONDS)
                signalled = None
                events.append(f"stopped without a time {clock.now - seen:.2f} s after the answer")
            restarts.append((stop_at, seen, signalled if signalled is not None else clock.now))
            state["stop"] += 1
            if watch_lines is None:
                seen_lines = [
                    runner.BootLine(boot_lines[state["stop"]], shown(captures[state["stop"]]))
                ]
            else:
                seen_lines = list(watch_lines[state["stop"]])
            r.boot_watch = types.SimpleNamespace(lines=seen_lines)
            events.append("restart")
            return signalled

        class Guest:
            def shell(self, command, timeout=0):
                return logcat if command.startswith("logcat") else ""

        run = types.SimpleNamespace(
            options=types.SimpleNamespace(hard_stops=stops, shape_survives_hard_stop=survives),
            shape_in_force=None
            if in_force is None
            else next(s for s in shapes if s.body == in_force),
            display=fixture.displays[display],
            fixture=fixture,
            guest=Guest(),
            edges=Edges(),
            note=lambda text: events.append("note: " + text),
            boot_watch=None,
        )
        saved = (
            runner.budget,
            runner.restart,
            runner.display_state,
            runner.settles_to,
            runner.time,
        )
        runner.budget = lambda r, count: events.append(f"budget {count}")
        runner.restart = restart
        runner.display_state = lambda guest: shown(captures[state["stop"]])
        runner.settles_to = lambda guest, expected, seconds=10.0: events.append("settled")
        runner.time = clock.namespace()
        try:
            runner.check_boot_after_hard_stop(run)
        finally:
            runner.budget, runner.restart, runner.display_state, runner.settles_to, runner.time = (
                saved
            )
        return events, restarts, clock


class HardStopCheckTests(HardStopCheckHarness):
    DIGEST = "0a829a34"

    def test_a_stop_that_left_the_shape_intact_is_applied_and_needs_no_repair_beyond_the_request(
        self,
    ) -> None:
        events, restarts, _ = self.run_the_check(
            [f"v=1 n=boot g=- d={self.DIGEST} s=applied"], ["dumpsys-display.txt"]
        )
        self.assertEqual(
            [e for e in events if not e.startswith("note")],
            [
                "budget 1",
                "send a top=0,28,189,73",
                "restart",
                "overlay query",
                "send a top=0,28,189,73",
                "settled",
            ],
        )
        self.assertEqual(len(restarts), 1)

    def test_a_stop_that_lost_the_files_is_lost_and_a_check_and_the_request_follow(self) -> None:
        events, _, _ = self.run_the_check(
            ["v=1 n=boot g=- d=- s=lost"], ["dumpsys-display-no-cutout.txt"]
        )
        order = [e for e in events if e in ("restart", "check") or e.startswith("send")]
        self.assertEqual(
            order, ["send a top=0,28,189,73", "restart", "check", "send a top=0,28,189,73"]
        )

    def test_the_boot_that_says_applied_with_nothing_on_the_display_fails_the_run(self) -> None:
        with self.assertRaises(runner.Failure) as raised:
            self.run_the_check(
                [f"v=1 n=boot g=- d={self.DIGEST} s=applied"], ["dumpsys-display-no-cutout.txt"]
            )
        self.assertIn("applied but the display shows nothing of the shape", str(raised.exception))

    def test_the_boot_that_says_lost_while_the_display_shows_the_shape_fails_the_run(self) -> None:
        with self.assertRaises(runner.Failure) as raised:
            self.run_the_check(["v=1 n=boot g=- d=- s=lost"], ["dumpsys-display.txt"])
        self.assertIn("lost but the display shows the shape", str(raised.exception))

    # R1: the stop is timed from the observed answer.
    def test_the_stop_signal_comes_one_second_after_the_answer_was_seen_whatever_the_queries_and_the_disconnect_cost(
        self,
    ) -> None:
        events, restarts, _ = self.run_the_check(
            [f"v=1 n=boot g=- d={self.DIGEST} s=applied"], ["dumpsys-display.txt"]
        )
        stop_at, seen, signalled = restarts[0]
        self.assertIsNotNone(stop_at, "the stop is given its time")
        self.assertAlmostEqual(stop_at - seen, runner.HARD_STOP_SECONDS, places=6)
        self.assertAlmostEqual(signalled - seen, runner.HARD_STOP_SECONDS, places=6)
        # No overlay query between the answer and the stop: the first query comes after the restart.
        self.assertLess(events.index("restart"), events.index("overlay query"))

    def test_a_stop_signal_that_comes_late_fails_the_run_and_names_the_delay(self) -> None:
        run = lambda late: self.run_the_check(
            [f"v=1 n=boot g=- d={self.DIGEST} s=applied"],
            ["dumpsys-display.txt"],
            signal_delay=late,
        )
        run(runner.HARD_STOP_TOLERANCE_SECONDS - 0.01)
        with self.assertRaises(runner.Failure) as raised:
            run(runner.HARD_STOP_TOLERANCE_SECONDS + 0.2)
        self.assertIn(
            "the signal came 1.70 s after the applied answer was seen", str(raised.exception)
        )

    def test_the_delay_of_each_stop_is_reported(self) -> None:
        events, _, _ = self.run_the_check(
            ["v=1 n=boot g=- d=- s=lost"] * 2,
            ["dumpsys-display-no-cutout.txt"] * 2,
            stops=2,
            signal_delay=0.02,
        )
        notes = [e for e in events if e.startswith("note: hard stop")]
        self.assertEqual(len(notes), 3, notes)
        self.assertIn("signal 1.02 s after the applied answer", notes[0])
        self.assertIn("signals 1.02 to 1.02 s after the answer", notes[2])
        self.assertIn("(2 lost, 0 applied)", notes[2])

    # R1: every boot answer of a start is judged against the display at that time.
    def test_a_false_first_applied_on_an_empty_display_followed_by_a_truthful_lost_fails_the_run(
        self,
    ) -> None:
        first = runner.BootLine(
            f"v=1 n=boot g=- d={self.DIGEST} s=applied", display_of("dumpsys-display-no-cutout.txt")
        )
        second = runner.BootLine(
            "v=1 n=boot g=- d=- s=lost", display_of("dumpsys-display-no-cutout.txt")
        )
        with self.assertRaises(runner.Failure) as raised:
            self.run_the_check(
                ["v=1 n=boot g=- d=- s=lost"],
                ["dumpsys-display-no-cutout.txt"],
                watch_lines=[[first, second]],
            )
        self.assertIn("boot answer 1", str(raised.exception))
        self.assertIn("applied but the display shows nothing of the shape", str(raised.exception))
        self.assertIn("as it was when the answer appeared", str(raised.exception))

    # A: an answer with no observation as it appeared is unverified, and no later dump stands in for it.
    def test_a_boot_answer_the_watch_missed_is_unverified_and_fails_the_run(self) -> None:
        logged = (
            f"11-24 05:00:01.000   500   500 I KernariumEdges: v=1 n=boot g=- d={self.DIGEST} s=applied\n"
            "11-24 05:00:02.000   500   500 I KernariumEdges: v=1 n=boot g=- d=- s=lost\n"
        )
        with self.assertRaises(runner.Failure) as raised:
            self.run_the_check(
                ["v=1 n=boot g=- d=- s=lost"],
                ["dumpsys-display-no-cutout.txt"],
                logcat=logged,
                watch_lines=[[]],
            )
        self.assertIn("boot answer 1", str(raised.exception))
        self.assertIn("unverified", str(raised.exception))
        self.assertNotIn("after the start", str(raised.exception))

    def test_a_boot_line_whose_display_read_failed_is_unverified_whatever_a_later_dump_shows(
        self,
    ) -> None:
        # The line is truthful against the display after the start; it is still not judged by it.
        for line, capture_name in (
            (f"v=1 n=boot g=- d={self.DIGEST} s=applied", "dumpsys-display.txt"),
            ("v=1 n=boot g=- d=- s=lost", "dumpsys-display-no-cutout.txt"),
        ):
            with self.assertRaises(runner.Failure) as raised:
                self.run_the_check(
                    [line], [capture_name], watch_lines=[[runner.BootLine(line, None)]]
                )
            self.assertIn("unverified", str(raised.exception), line)

    def test_one_unverified_line_among_verified_ones_fails_the_run(self) -> None:
        verified = runner.BootLine(
            "v=1 n=boot g=- d=- s=lost", display_of("dumpsys-display-no-cutout.txt")
        )
        unread = runner.BootLine(f"v=1 n=boot g=- d={self.DIGEST} s=applied", None)
        with self.assertRaises(runner.Failure) as raised:
            self.run_the_check(
                [f"v=1 n=boot g=- d={self.DIGEST} s=applied"],
                ["dumpsys-display.txt"],
                watch_lines=[[verified, unread]],
            )
        self.assertIn("boot answer 2", str(raised.exception))
        self.assertIn("unverified", str(raised.exception))

    def test_the_judgement_of_boot_lines_needs_the_observation_of_each(self) -> None:
        expected = runner.expected_for(ISLAND, PHONE)
        problems = runner.judge_boot_lines(
            [runner.BootLine("v=1 n=boot g=- d=- s=lost", None)], expected, self.DIGEST
        )
        self.assertEqual(len(problems), 1)
        self.assertIn("unverified", problems[0])

    def test_two_truthful_answers_pass_and_a_changing_display_is_judged_at_each_time(self) -> None:
        # The first answer came while the display did not yet show the shape (lost, truthful then); the second after it did.
        first = runner.BootLine(
            "v=1 n=boot g=- d=- s=lost", display_of("dumpsys-display-no-cutout.txt")
        )
        second = runner.BootLine(
            f"v=1 n=boot g=- d={self.DIGEST} s=applied", display_of("dumpsys-display.txt")
        )
        events, _, _ = self.run_the_check(
            [f"v=1 n=boot g=- d={self.DIGEST} s=applied"],
            ["dumpsys-display.txt"],
            watch_lines=[[first, second]],
        )
        self.assertIn("restart", events)
        # Judged against the display after the start alone, the first would be a lie.
        lie = runner.BootLine("v=1 n=boot g=- d=- s=lost", display_of("dumpsys-display.txt"))
        with self.assertRaises(runner.Failure):
            self.run_the_check(
                [f"v=1 n=boot g=- d={self.DIGEST} s=applied"],
                ["dumpsys-display.txt"],
                watch_lines=[[lie, second]],
            )

    # R2 at the check: a boot that says applied for a display with the shape's cutout and radii but not its corners' centres or
    # its padding is judged as the lie it is.
    def test_a_boot_applied_with_wrong_corner_centres_fails_the_run(self) -> None:
        wrong = runner.parse_display_dump(
            re.sub(
                r"center=Point\(-?\d+, -?\d+\)",
                "center=Point(0, 0)",
                capture("dumpsys-display.txt"),
            )
        )
        wrong.padding = 37
        with self.assertRaises(runner.Failure) as raised:
            self.run_the_check([f"v=1 n=boot g=- d={self.DIGEST} s=applied"], [wrong])
        self.assertIn("applied but the display shows nothing of the shape", str(raised.exception))

    def test_a_boot_applied_with_another_padding_fails_the_run(self) -> None:
        other = runner.parse_display_dump(capture("dumpsys-display.txt"))
        other.padding = 19
        with self.assertRaises(runner.Failure) as raised:
            self.run_the_check([f"v=1 n=boot g=- d={self.DIGEST} s=applied"], [other])
        self.assertIn("applied but the display shows nothing of the shape", str(raised.exception))

    def test_a_boot_applied_with_a_waterfall_inset_the_shape_does_not_have_fails_the_run(
        self,
    ) -> None:
        text = capture("dumpsys-display.txt").replace(
            "waterfall=Insets{left=0, top=0, right=0, bottom=0}",
            "waterfall=Insets{left=20, top=0, right=0, bottom=0}",
        )
        waterfall = runner.parse_display_dump(text)
        waterfall.padding = 37
        with self.assertRaises(runner.Failure) as raised:
            self.run_the_check([f"v=1 n=boot g=- d={self.DIGEST} s=applied"], [waterfall])
        self.assertIn("applied but the display shows nothing of the shape", str(raised.exception))

    # The shape survives the stop (an image whose overlay writer syncs the files): every boot answer of the start is applied,
    # and the request that follows commits nothing.
    def test_a_surviving_shape_is_applied_and_the_request_after_it_changes_nothing(self) -> None:
        events, _, _ = self.run_the_check(
            [f"v=1 n=boot g=- d={self.DIGEST} s=applied"], ["dumpsys-display.txt"], survives=True
        )
        notes = [e for e in events if e.startswith("note: hard stop")]
        self.assertIn("(0 lost, 1 applied)", notes[-1])
        self.assertIn("the shape survived each stop", notes[-1])

    def test_a_lost_shape_fails_a_run_that_expects_it_to_survive(self) -> None:
        with self.assertRaises(runner.Failure) as raised:
            self.run_the_check(
                ["v=1 n=boot g=- d=- s=lost"], ["dumpsys-display-no-cutout.txt"], survives=True
            )
        self.assertIn("did not survive the stop", str(raised.exception))
        self.assertIn("the overlay writer did not sync", str(raised.exception))
        # The same stop passes a run that does not expect it (an image without the sync).
        self.run_the_check(["v=1 n=boot g=- d=- s=lost"], ["dumpsys-display-no-cutout.txt"])

    def test_a_lost_line_before_an_applied_one_is_no_survival(self) -> None:
        first = runner.BootLine(
            "v=1 n=boot g=- d=- s=lost", display_of("dumpsys-display-no-cutout.txt")
        )
        second = runner.BootLine(
            f"v=1 n=boot g=- d={self.DIGEST} s=applied", display_of("dumpsys-display.txt")
        )
        with self.assertRaises(runner.Failure) as raised:
            self.run_the_check(
                [f"v=1 n=boot g=- d={self.DIGEST} s=applied"],
                ["dumpsys-display.txt"],
                watch_lines=[[first, second]],
                survives=True,
            )
        self.assertIn("did not survive the stop", str(raised.exception))

    def test_the_request_after_an_applied_boot_that_changes_the_slot_fails_the_run(self) -> None:
        with self.assertRaises(runner.Failure) as raised:
            self.run_the_check(
                [f"v=1 n=boot g=- d={self.DIGEST} s=applied"],
                ["dumpsys-display.txt"],
                slot_after_repair="edges_b",
            )
        self.assertIn("the boot answered applied", str(raised.exception))
        self.assertIn("edges_a", str(raised.exception))
        self.assertIn("edges_b", str(raised.exception))

    def test_the_request_after_a_lost_boot_may_change_the_slot(self) -> None:
        self.run_the_check(
            ["v=1 n=boot g=- d=- s=lost"],
            ["dumpsys-display-no-cutout.txt"],
            slot_after_repair="edges_b",
        )

    def test_the_survival_and_the_repair_judgements(self) -> None:
        applied = runner.BootLine(f"v=1 n=boot g=- d={self.DIGEST} s=applied", None)
        lost = runner.BootLine("v=1 n=boot g=- d=- s=lost", None)
        self.assertIsNone(runner.survival_problem([applied, applied]))
        self.assertIn("did not survive the stop", runner.survival_problem([applied, lost]) or "")
        self.assertIn("did not survive the stop", runner.survival_problem([]) or "")
        self.assertIsNone(runner.repair_problem("applied", ("edges_a",), ("edges_a",)))
        self.assertIn("edges_a", runner.repair_problem("applied", ("edges_a",), ("edges_b",)) or "")
        self.assertIsNone(runner.repair_problem("lost", ("edges_a",), ("edges_b",)))

    # R3: a display whose golden file has one body.
    def test_the_displays_that_have_one_body_in_the_golden_file(self) -> None:
        fixture = runner.Fixture.load()
        for name in ("notch", "ipad", "inner", "laptop"):
            self.assertEqual(
                len(
                    [
                        shape
                        for shape in fixture.shapes
                        if shape.display == name and shape.body != "off"
                    ]
                ),
                1,
                name,
            )

    def test_the_check_puts_the_one_body_out_and_applies_it_again_before_the_stop(self) -> None:
        fixture = runner.Fixture.load()
        for name in ("notch", "ipad", "inner", "laptop"):
            shape = next(
                item for item in fixture.shapes if item.display == name and item.body != "off"
            )
            events, restarts, _ = self.run_the_check(
                ["v=1 n=boot g=- d=- s=lost"],
                ["dumpsys-display-no-cutout.txt"],
                display=name,
                in_force=shape.body,
            )
            sends = [e for e in events if e.startswith("send")]
            self.assertEqual(sends[0], "send a off", name)
            self.assertTrue(sends[1].startswith("send a top="), (name, sends))
            self.assertEqual(events[0], "budget 2", name)
            self.assertEqual(len(restarts), 1)

    def test_a_display_with_one_body_not_in_force_needs_no_off(self) -> None:
        events, _, _ = self.run_the_check(
            ["v=1 n=boot g=- d=- s=lost"], ["dumpsys-display-no-cutout.txt"], display="notch"
        )
        self.assertEqual(events[0], "budget 1")
        self.assertNotIn("send a off", events)

    def test_the_plan_takes_the_displays_shapes_in_turn_and_off_only_for_the_one_in_force(
        self,
    ) -> None:
        shapes = [
            runner.Shape(
                f"s{n}", "d", f"top=- bottom=- rt={n} rb={n} pad=0", "", "00000000", "", None
            )
            for n in (1, 2, 3)
        ]
        self.assertEqual(runner.hard_stop_shape(shapes, 0, None), (shapes[0], False))
        self.assertEqual(runner.hard_stop_shape(shapes, 0, shapes[0].body), (shapes[1], False))
        self.assertEqual(runner.hard_stop_shape(shapes, 4, shapes[1].body), (shapes[2], False))
        self.assertEqual(runner.hard_stop_shape(shapes[:1], 0, shapes[0].body), (shapes[0], True))
        self.assertEqual(runner.hard_stop_shape(shapes[:1], 3, None), (shapes[0], False))


class BatterySaverTests(unittest.TestCase):
    """check_battery_saver against a guest whose battery state, clock and answers are scripted: saver is turned on, a request
    is written and must be answered in the normal time, and saver is turned off again whatever happens."""

    BATTERY_UNPLUGGED = (
        "Current Battery Service state:\n  AC powered: false\n  USB powered: false\n"
        "  Wireless powered: false\n  Dock powered: false\n  Max charging current: 0\n"
    )
    BATTERY_PLUGGED = BATTERY_UNPLUGGED.replace("AC powered: false", "AC powered: true")

    def test_the_state_of_saver_is_the_setting_with_no_source_of_power(self) -> None:
        self.assertTrue(runner.parse_saver_state("1\n", self.BATTERY_UNPLUGGED))
        self.assertFalse(runner.parse_saver_state("0\n", self.BATTERY_UNPLUGGED))
        self.assertFalse(runner.parse_saver_state("1\n", self.BATTERY_PLUGGED))
        self.assertFalse(runner.parse_saver_state("null\n", self.BATTERY_UNPLUGGED))
        self.assertFalse(runner.parse_saver_state("1\n", "no battery service"))

    def test_the_answer_must_be_in_the_normal_time(self) -> None:
        good = runner.Answered("x", 1, 0.8, 2.5, "v=1 n=x g=1 d=0a829a34 s=applied", 0.0)
        self.assertIsNone(runner.saver_answer_problem(good, "applied", "0a829a34"))
        slow = runner.Answered("x", 1, runner.PENDING_SECONDS + 0.1, 5.0, good.line, 0.0)
        self.assertIn(
            "`pending` after", runner.saver_answer_problem(slow, "applied", "0a829a34") or ""
        )
        late = runner.Answered("x", 1, 0.8, runner.FINAL_SECONDS + 1, good.line, 0.0)
        self.assertIn(
            "answered after", runner.saver_answer_problem(late, "applied", "0a829a34") or ""
        )
        refused = runner.Answered("x", 1, 0.8, 2.0, "v=1 n=x g=1 d=- s=refused:busy", 0.0)
        self.assertIn(
            "not applied", runner.saver_answer_problem(refused, "applied", "0a829a34") or ""
        )
        other = runner.Answered("x", 1, 0.8, 2.0, "v=1 n=x g=1 d=ffffffff s=applied", 0.0)
        self.assertIn("digest", runner.saver_answer_problem(other, "applied", "0a829a34") or "")

    WHITELIST = (
        "system-excidle,com.android.shell,2000\nsystem,com.android.shell,2000\n"
        "system-excidle,android.kernarium.edges,10089\nsystem,android.kernarium.edges,10089\n"
    )

    def test_the_exemption_is_the_helper_in_the_system_whitelist(self) -> None:
        self.assertIsNone(runner.exemption_problem(self.WHITELIST))
        for text in (
            "system,com.android.shell,2000\n",
            "",
            "system-excidle,android.kernarium.edges,10089\n",
            "user,android.kernarium.edges,10089\n",
            "system,android.kernarium.edgesx,10089\n",
        ):
            self.assertIn("allow-in-power-save", runner.exemption_problem(text) or "", text)

    def run_the_check(
        self,
        *,
        saver_comes_on: bool = True,
        answers=None,
        silent: bool = False,
        plugged_after_on: bool = False,
        display: str = "phone",
        whitelist: str | None = None,
    ):
        """Returns (commands, notes, requests): the guest's commands in order, the run's notes, and what was requested."""
        clock = FakeClock()
        commands: list[str] = []
        self.commands = commands
        requests: list[str] = []
        notes: list[str] = []
        guest_state = {"low_power": "0", "plugged": False}
        fixture = runner.Fixture.load()
        shapes = [
            shape for shape in fixture.shapes if shape.display == display and shape.body != "off"
        ]
        replies = list(answers or [(0.9, 2.4, "applied"), (0.4, 1.0, "applied")])

        class Guest:
            def alive(self):
                pass

            def shell(self, command, timeout=0):
                commands.append(command)
                if command == "cmd battery unplug":
                    guest_state["plugged"] = False
                elif command == "cmd battery reset":
                    guest_state["plugged"] = True
                elif command == "settings put global low_power 1":
                    guest_state["low_power"] = "1" if saver_comes_on else "0"
                    if plugged_after_on:
                        guest_state["plugged"] = True
                elif command == "settings put global low_power 0":
                    guest_state["low_power"] = "0"
                elif command == "settings get global low_power":
                    return guest_state["low_power"] + "\n"
                elif command == "cmd deviceidle whitelist":
                    return BatterySaverTests.WHITELIST if whitelist is None else whitelist
                elif command == "dumpsys battery":
                    return (
                        Saver.BATTERY_PLUGGED if guest_state["plugged"] else Saver.BATTERY_UNPLUGGED
                    )
                return ""

        Saver = BatterySaverTests

        class Edges:
            def answer(self, mode, body):
                clock.sleep(0.5)
                commands.append(f"request {mode}")
                requests.append(f"{mode} {body.split()[0] if body != 'off' else 'off'}")
                if silent:
                    raise runner.Failure(
                        "no final answer to request x in 15 s; the property holds 'v=1 n=boot g=- d=- s=off'"
                    )
                pending, final, answer_state = replies.pop(0)
                digest = next((shape.digest for shape in shapes if shape.body == body), "0a829a34")
                return runner.Answered(
                    "x", 1, pending, final, f"v=1 n=x g=1 d={digest} s={answer_state}", clock.now
                )

            def apply(self, body):
                return self.answer("a", body)

            def check(self, body):
                return self.answer("c", body)

        run = types.SimpleNamespace(
            display=fixture.displays[display],
            fixture=fixture,
            guest=Guest(),
            edges=Edges(),
            note=notes.append,
            shape_in_force=shapes[0],
        )
        saved = (runner.budget, runner.ensure_in_force, runner.settles_to, runner.time)
        runner.budget = lambda r, count: None
        runner.ensure_in_force = lambda r: shapes[0]
        runner.settles_to = lambda guest, expected, seconds=10.0: None
        runner.time = clock.namespace()
        try:
            runner.check_battery_saver(run)
        finally:
            runner.budget, runner.ensure_in_force, runner.settles_to, runner.time = saved
        return commands, notes, requests

    def test_saver_is_on_while_an_apply_and_a_check_are_answered_and_off_after(self) -> None:
        commands, notes, requests = self.run_the_check()
        on = commands.index("settings put global low_power 1")
        off = commands.index("settings put global low_power 0")
        self.assertLess(commands.index("cmd battery unplug"), on)
        self.assertLess(on, off)
        self.assertLess(off, commands.index("cmd battery reset"))
        self.assertEqual(
            commands[-1],
            "dumpsys battery",
            "and the state was read once more to see that saver is off",
        )
        self.assertEqual([r.split()[0] for r in requests], ["a", "c"])
        # The helper's uid is made idle before each request, so that saver restricts the jobs a request needs.
        idle = "am make-uid-idle android.kernarium.edges"
        self.assertEqual(
            [c for c in commands if c == idle or c.startswith("request")],
            [idle, "request a", idle, "request c"],
        )
        self.assertLess(on, commands.index(idle))
        self.assertIn("battery saver", notes[-1])
        self.assertIn("answered", notes[-1])

    def test_a_request_with_no_answer_fails_and_saver_is_turned_off_all_the_same(self) -> None:
        with self.assertRaises(runner.Failure) as raised:
            self.run_the_check(silent=True)
        text = str(raised.exception)
        self.assertIn("battery saver", text)
        self.assertIn("allow-in-power-save", text)
        self.assertIn("settings put global low_power 0", self.commands)
        self.assertIn("cmd battery reset", self.commands)

    def test_an_image_without_the_exemption_fails_before_saver_is_turned_on(self) -> None:
        with self.assertRaises(runner.Failure) as raised:
            self.run_the_check(whitelist="system,com.android.shell,2000\n")
        self.assertIn("allow-in-power-save", str(raised.exception))
        self.assertNotIn("settings put global low_power 1", self.commands)

    def test_saver_that_never_comes_on_is_a_failure_and_no_request_is_written(self) -> None:
        with self.assertRaises(runner.Failure) as raised:
            self.run_the_check(saver_comes_on=False)
        self.assertIn("battery saver did not turn on", str(raised.exception))

    def test_saver_that_a_source_of_power_turned_off_again_is_a_failure(self) -> None:
        with self.assertRaises(runner.Failure) as raised:
            self.run_the_check(plugged_after_on=True)
        self.assertIn("battery saver did not turn on", str(raised.exception))

    def test_a_slow_pending_fails(self) -> None:
        with self.assertRaises(runner.Failure) as raised:
            self.run_the_check(
                answers=[(runner.PENDING_SECONDS + 1, 5.0, "applied"), (0.4, 1.0, "applied")]
            )
        self.assertIn("`pending` after", str(raised.exception))

    def test_a_display_with_one_body_checks_the_shape_in_force_alone(self) -> None:
        commands, _, requests = self.run_the_check(display="notch", answers=[(0.4, 1.0, "applied")])
        self.assertEqual([r.split()[0] for r in requests], ["c"])
        self.assertIn("cmd battery reset", commands)


class StopTests(unittest.TestCase):
    """stop(): with a time, the emulator is signalled at that time and first."""

    def run_stop(self, at, clock):
        events: list[str] = []
        guest = types.SimpleNamespace(
            adb="adb",
            serial="s",
            process=types.SimpleNamespace(wait=lambda timeout: events.append(f"wait {timeout}")),
        )
        saved = (
            runner.boot_android.signal_guest,
            runner.boot_android.disconnect_adb,
            runner.boot_android.stop_guest,
            runner.time,
        )
        runner.boot_android.signal_guest = lambda process, signum: events.append(
            f"signal {signum} at {clock.now - 1000.0:.1f}"
        )
        runner.boot_android.disconnect_adb = lambda adb, serial: (
            events.append(f"disconnect at {clock.now - 1000.0:.1f}"),
            clock.sleep(2.0),
        )
        runner.boot_android.stop_guest = lambda process: events.append("stop_guest")
        runner.time = clock.namespace()
        try:
            signalled = runner.stop(guest, at)
        finally:
            (
                runner.boot_android.signal_guest,
                runner.boot_android.disconnect_adb,
                runner.boot_android.stop_guest,
                runner.time,
            ) = saved
        return events, signalled

    def test_the_signal_is_sent_at_the_time_and_before_the_adb_client_is_disconnected(self) -> None:
        clock = FakeClock()
        events, signalled = self.run_stop(clock.now + 1.0, clock)
        self.assertEqual(events[0], f"signal {runner.signal.SIGINT} at 1.0")
        self.assertEqual(events[1], "disconnect at 1.0")
        self.assertEqual(events[-1], "stop_guest")
        self.assertAlmostEqual(signalled, 1001.0)

    def test_a_stop_without_a_time_disconnects_first_and_signals_nothing_itself(self) -> None:
        clock = FakeClock()
        events, signalled = self.run_stop(None, clock)
        self.assertEqual(events, ["disconnect at 0.0", "stop_guest"])
        self.assertIsNone(signalled)

    def test_a_time_already_past_is_signalled_at_once(self) -> None:
        clock = FakeClock()
        events, signalled = self.run_stop(clock.now - 5.0, clock)
        self.assertEqual(events[0], f"signal {runner.signal.SIGINT} at 0.0")
        self.assertEqual(signalled, 1000.0)


class BootWatchTests(unittest.TestCase):
    """The reading of the helper's answers while a guest starts."""

    class Guest:
        def __init__(self, properties: list[str]) -> None:
            self.properties = list(properties)
            self.reads = 0

        def shell(self, command: str, timeout: float = 0) -> str:
            self.reads += 1
            value = self.properties.pop(0) if len(self.properties) > 1 else self.properties[0]
            if value == "FAIL":
                raise runner.Failure("device offline")
            return value + "\n"

    def watch(self, properties: list[str], display) -> tuple["runner.BootWatch", list[str]]:
        watch = runner.BootWatch()
        guest = self.Guest(properties)
        saved = runner.display_state
        runner.display_state = display
        try:
            for _ in properties:
                try:
                    watch.poll(guest)
                except runner.Failure:
                    pass
        finally:
            runner.display_state = saved
        return watch, guest.properties

    def test_each_distinct_boot_line_is_kept_with_the_display_read_when_it_appeared(self) -> None:
        first, second = "v=1 n=boot g=- d=0a829a34 s=applied", "v=1 n=boot g=- d=- s=lost"
        reads = iter(["after the first", "after the second"])
        watch, _ = self.watch(["", "FAIL", first, first, second], lambda guest: next(reads))
        self.assertEqual(
            [(line.text, line.observed) for line in watch.lines],
            [(first, "after the first"), (second, "after the second")],
        )

    def test_a_request_answer_is_no_boot_line_and_a_failed_display_read_leaves_the_line_with_none(
        self,
    ) -> None:
        def broken(guest):
            raise runner.Failure("dumpsys display is not ready")

        watch, _ = self.watch(
            ["v=1 n=0000000a g=3 d=0a829a34 s=applied", "v=1 n=boot g=- d=- s=lost"], broken
        )
        self.assertEqual(
            [(line.text, line.observed) for line in watch.lines],
            [("v=1 n=boot g=- d=- s=lost", None)],
        )


class ResolvedPaddingTests(unittest.TestCase):
    """The padding of the corners is the value the framework resolves (`cmd overlay lookup`, which loads the package with the
    overlays in force), not a value in the overlay's mapping."""

    def test_the_lookup_of_a_dimension_gives_pixels(self) -> None:
        self.assertEqual(runner.parse_resolved_padding("37.0px\n"), 37)
        self.assertEqual(
            runner.parse_resolved_padding("@dimen/rounded_corner_content_padding -> 19.0px\n"), 19
        )
        # The framework's own value is 0dp: nothing in force.
        self.assertEqual(runner.parse_resolved_padding("0.0dip\n"), 0)
        self.assertEqual(runner.parse_resolved_padding("0.0px"), 0)

    def test_anything_but_one_dimension_in_pixels_is_not_a_reading(self) -> None:
        for text in (
            "",
            "\n",
            "13.5dip\n",
            "37.0sp\n",
            "37\n",
            "Error: failed to get the resource android:dimen/x\n",
            "37.0px\n19.0px\n",
            "cmd: Can't find service: overlay\n",
        ):
            self.assertIsNone(runner.parse_resolved_padding(text), text)

    def test_a_padding_that_differs_or_was_not_read_fails_the_comparison(self) -> None:
        expected = runner.expected_for(ISLAND, PHONE)
        observed = runner.parse_display_dump(capture("dumpsys-display.txt"))
        for padding, problem in (
            (37, None),
            (39, None),
            (40, "padding 40 is not 37"),
            (19, "padding 19 is not 37"),
            (0, "padding 0 is not 37"),
        ):
            observed.padding = padding
            self.assertEqual(runner.mismatch(expected, observed), problem, padding)
        observed.padding = None
        self.assertIn("padding was not read", runner.mismatch(expected, observed) or "")
        self.assertIn("unverified", runner.mismatch(expected, observed) or "")
        # Nothing required, nothing shown: a flat shape; its padding of 0 is read too, and an unread one is unverified.
        flat = runner.expected_for("top=- bottom=- rt=0 rb=0 pad=0", PHONE)
        none_shown = runner.parse_display_dump(capture("dumpsys-display-no-cutout.txt"))
        none_shown.padding = 0
        self.assertIsNone(runner.mismatch(flat, none_shown))
        none_shown.padding = None
        self.assertIn("unverified", runner.mismatch(flat, none_shown) or "")

    def test_the_display_state_reads_the_resolved_value_and_not_the_overlays_mapping(self) -> None:
        # The overlay's mapping names 37 px, the framework resolves 19: bounds and centres match, the padding is another.
        commands: list[str] = []

        def shell(command: str, timeout: float = 0) -> str:
            commands.append(command)
            if command == "dumpsys display":
                return capture("dumpsys-display.txt")
            if command.startswith("cmd overlay lookup"):
                return "19.0px\n"
            raise AssertionError(f"the display state read {command!r}")

        observed = runner.display_state(types.SimpleNamespace(shell=shell))
        self.assertEqual(observed.padding, 19)
        self.assertIn(
            "padding 19 is not 37",
            runner.mismatch(runner.expected_for(ISLAND, PHONE), observed) or "",
        )
        self.assertNotIn("dumpsys overlay", commands)
        self.assertIn(
            "cmd overlay lookup --user 0 android android:dimen/rounded_corner_content_padding",
            commands,
        )

    def test_a_lookup_that_answers_nothing_leaves_the_padding_unread(self) -> None:
        guest = types.SimpleNamespace(
            shell=lambda command, timeout=0: (
                capture("dumpsys-display.txt")
                if command == "dumpsys display"
                else "Error: failed to get the resource\n"
            )
        )
        self.assertIsNone(runner.display_state(guest).padding)


class CentreTests(unittest.TestCase):
    def test_a_display_whose_corner_centres_are_not_where_the_radius_puts_them_is_another_shape(
        self,
    ) -> None:
        expected = runner.expected_for(ISLAND, PHONE)
        text = capture("dumpsys-display.txt")
        observed = runner.parse_display_dump(text)
        observed.padding = 37
        self.assertIsNone(runner.mismatch(expected, observed))
        zeroed = runner.parse_display_dump(
            re.sub(r"center=Point\(-?\d+, -?\d+\)", "center=Point(0, 0)", text)
        )
        zeroed.padding = 37
        self.assertEqual(zeroed.radii, [124] * 4)
        self.assertIn(
            "corner 0 centre (0, 0) is not (124, 124)", runner.mismatch(expected, zeroed) or ""
        )
        for corner, point in enumerate(
            ("Point(124, 124)", "Point(680, 124)", "Point(680, 1624)", "Point(124, 1624)")
        ):
            moved = runner.parse_display_dump(
                text.replace(
                    point, point.replace(")", " ").replace("Point(", "Point(1").rstrip() + ")"
                )
            )
            moved.padding = 37
            self.assertIn(f"corner {corner} centre", runner.mismatch(expected, moved) or "", corner)

    def test_a_missing_centre_fails_and_an_unwanted_corner_has_none_to_check(self) -> None:
        expected = runner.expected_for(ISLAND, PHONE)
        observed = runner.parse_display_dump(capture("dumpsys-display.txt"))
        observed.padding = 37
        observed.centers[3] = None
        self.assertIn("corner 3 centre None", runner.mismatch(expected, observed) or "")
        laptop = runner.expected_for(
            "top=- bottom=- rt=110 rb=0 pad=33", runner.Display("laptop", 1338, 911, 320)
        )
        self.assertEqual(laptop.radii, [110, 110, 0, 0])


class KillInATrialTests(unittest.TestCase):
    def test_the_killer_is_a_kill_as_root_and_the_activity_managers_crash_as_the_shell(
        self,
    ) -> None:
        root = runner.killer_command(True, 0.25)
        self.assertTrue(root.startswith("su 0 timeout 30 sh -c "))
        self.assertIn("kill -9 $(pidof android.kernarium.edges)", root)
        shell = runner.killer_command(False, 0.4)
        self.assertTrue(shell.startswith("timeout 30 sh -c "))
        self.assertNotIn("su 0", shell)
        self.assertIn("cmd activity crash android.kernarium.edges", shell)
        self.assertNotIn("force-stop", shell)
        for command in (root, shell):
            self.assertIn("grep -q pending", command)
        self.assertIn("sleep 0.4", shell)

    def test_su_is_present_only_when_it_answers_as_root(self) -> None:
        def guest(code: int, out: bytes):
            return types.SimpleNamespace(
                adb_run=lambda *a, **k: types.SimpleNamespace(returncode=code, stdout=out)
            )

        self.assertTrue(runner.has_su(guest(0, b"0\n")))
        self.assertFalse(
            runner.has_su(guest(127, b"/system/bin/sh: su: inaccessible or not found\n"))
        )
        self.assertFalse(runner.has_su(guest(0, b"2000\n")))

    BASE = "top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37"

    def run_the_check(self, answers: list[str], *, root: bool = False, answer_after: float = 6.0):
        """check_kill_in_trial against a guest on a scripted clock. `answers` are the final states the restarted helper gives
        to the request that was killed, in turn; "silent" is no answer within the wait. Returns (events, requests, crashes,
        commits, clock, run): the time of each request, of each crash and of each commit (the base shape's and those of an
        `applied` answer), as the clock reads them."""
        clock = FakeClock()
        events: list[str] = []
        requests: list[tuple[float, str]] = []
        crashes: list[float] = []
        commits: list[float] = []
        waits: list[tuple[float, float]] = []
        answers = list(answers)
        notes: list[str] = []

        class Edges:
            commit_times: list[float] = []
            generation = 0
            counter = 0

            def next_id(self):
                self.counter += 1
                return f"{self.counter:08x}"

            def write(self, line):
                requests.append((clock.now, line))
                events.append("write")

            def apply(self, body):
                clock.sleep(1.0)
                self.commit_times.append(clock.now)
                commits.append(clock.now)
                events.append("apply " + body.split()[0])
                return runner.Answered(
                    "x", 1, None, 0.1, "v=1 n=x g=1 d=0a829a34 s=applied", clock.now
                )

            def send(self, mode, body, seconds=0, count=True):
                # What the old check did after a kill: a second request. The new check writes one and waits for its answer.
                requests.append((clock.now, f"send {body}"))
                events.append("send")
                state = answers.pop(0)
                return runner.Answered(
                    "x", 1, None, 0.1, f"v=1 n=x g=2 d=0a829a34 s={state}", clock.now
                )

            def wait(self, request_id, generation, started, seconds):
                waits.append((started, seconds))
                clock.sleep(
                    answer_after
                )  # the helper is started again by its wake, finds the request and answers it
                state = answers.pop(0)
                events.append("wait " + state)
                if state == "silent":
                    raise runner.Failure(
                        f"no final answer to request {request_id} in {seconds:.0f} s"
                    )
                return runner.Answered(
                    request_id,
                    generation,
                    0.8,
                    6.0,
                    f"v=1 n={request_id} g={generation} d=0a829a34 s={state}",
                    clock.now,
                )

        edges = Edges()
        edges.commit_times = []

        def adb_run(*args, **kwargs):
            command = args[-1]
            if "cmd activity crash" in command or "kill -9" in command:
                crashes.append(clock.now)
            return types.SimpleNamespace(
                returncode=0 if root else 127, stdout=b"0\n" if root else b""
            )

        def restart(r, settle=True, stop_at=None):
            clock.sleep(100.0)
            edges.commit_times.clear()
            events.append("restart")

        guest = types.SimpleNamespace(adb_run=adb_run)
        run = types.SimpleNamespace(
            display=PHONE, guest=guest, edges=edges, note=notes.append, shape_in_force=None
        )
        saved = (runner.restart, runner.settles_to, runner.overlays, runner.time)
        runner.restart = restart
        runner.settles_to = lambda *a, **k: events.append("settled")
        runner.overlays = lambda g: {"edges_a": True}
        runner.time = clock.namespace()
        failure = None
        try:
            try:
                runner.check_kill_in_trial(run)
            except runner.Failure as problem:
                failure = problem
        finally:
            runner.restart, runner.settles_to, runner.overlays, runner.time = saved
        return types.SimpleNamespace(
            events=events,
            requests=requests,
            crashes=crashes,
            commits=commits,
            clock=clock,
            notes=notes,
            failure=failure,
            edges=edges,
            waits=waits,
        )

    def test_the_answer_is_judged_on_the_stated_bound_from_the_kill(self) -> None:
        result = self.run_the_check(["refused:quarantined"])
        self.assertEqual(len(result.waits), 1)
        started, seconds = result.waits[0]
        # The wait ends the stated bound after the kill, not a fixed time after the request: the job scheduler's restart of the
        # job (which does not always come) is not what the check relies on, the helper's own wake is.
        self.assertAlmostEqual(
            started + seconds, result.crashes[0] + runner.RECOVERY_ANSWER_SECONDS, places=3
        )
        self.assertLess(runner.RECOVERY_ANSWER_SECONDS, 30.0)

    def test_the_bound_covers_the_helpers_wake_and_a_start_after_it(self) -> None:
        text = (
            TESTS.parent
            / "android/lineage-24/overlay/edges/src/android/kernarium/edges/EdgesEngine.java"
        ).read_text()
        wake = int(re.search(r"static final long RECOVERY_MILLIS = (\d+);", text).group(1)) / 1000.0
        slack = 1.0  # the job's override deadline (EdgesJobService.WAKE_SLACK_MILLIS)
        self.assertGreaterEqual(runner.RECOVERY_ANSWER_SECONDS, 2 * (wake + slack))

    def test_an_answer_after_the_bound_fails_the_check_and_names_it(self) -> None:
        result = self.run_the_check(["silent", "applied"])
        self.assertIsNotNone(result.failure)
        self.assertIn(
            f"within {runner.RECOVERY_ANSWER_SECONDS:g} s of the kill", str(result.failure)
        )

    def test_the_note_says_how_long_after_the_kill_the_answer_came(self) -> None:
        result = self.run_the_check(["refused:quarantined"], answer_after=9.0)
        self.assertIsNone(result.failure)
        self.assertIn("answered 9.0 s after the kill", result.notes[-1])
        self.assertIn(f"bound {runner.RECOVERY_ANSWER_SECONDS:g} s", result.notes[-1])

    def test_the_check_says_how_it_kills_and_ends_at_the_quarantine(self) -> None:
        result = self.run_the_check(["refused:quarantined"])
        self.assertIsNone(result.failure)
        self.assertIn("no su", result.notes[0])
        self.assertIn("cmd activity crash", result.notes[0])
        self.assertIn("quarantined, the previous shape is back", result.notes[-1])
        self.assertIn("1 kill", result.notes[-1])
        root = self.run_the_check(["refused:quarantined"], root=True)
        self.assertIn("kill -9", root.notes[0])

    # E: the kill lands inside a trial, not in the wait for the commit spacing.
    def test_the_request_is_written_after_the_commit_spacing_of_the_base_shape(self) -> None:
        result = self.run_the_check(["refused:quarantined"])
        base = result.commits[0]
        self.assertGreaterEqual(result.requests[0][0], base + runner.COMMIT_SPACING_SECONDS)
        # The wait is not longer than the spacing needs.
        self.assertLess(result.requests[0][0], base + runner.COMMIT_SPACING_SECONDS + 3.0)

    def test_one_kill_in_a_trial_is_enough_and_leaves_no_request_unanswered(self) -> None:
        result = self.run_the_check(["refused:quarantined"])
        self.assertEqual(len(result.crashes), 1)
        # One request, the one that was killed; its answer is the quarantine, and nothing is written after it.
        self.assertEqual(len(result.requests), 1, result.requests)
        self.assertEqual(
            result.events,
            ["restart", "apply top=0,28,189,73", "write", "wait refused:quarantined", "settled"],
        )

    def test_a_kill_that_missed_the_trial_is_followed_by_one_at_least_65_seconds_after_it(
        self,
    ) -> None:
        self.assertGreaterEqual(runner.CRASH_SPACING_SECONDS, 65.0)
        result = self.run_the_check(["applied", "refused:quarantined"])
        self.assertEqual(len(result.crashes), 2)
        self.assertGreaterEqual(result.crashes[1] - result.crashes[0], runner.CRASH_SPACING_SECONDS)
        # The first request's shape was applied by the restarted helper: that is a commit, and the next request waits for it.
        self.assertEqual(len(result.edges.commit_times), 2)
        self.assertGreaterEqual(
            result.requests[1][0], result.edges.commit_times[-1] + runner.COMMIT_SPACING_SECONDS
        )
        self.assertEqual(len(result.requests), 2)
        self.assertIn("2 kills", result.notes[-1])

    def test_three_kills_that_miss_the_trial_fail_the_check_within_ten_minutes_with_every_request_answered(
        self,
    ) -> None:
        self.assertEqual(len(runner.KILL_HOLDS), 3)
        result = self.run_the_check(["applied", "applied", "applied"])
        self.assertIsNotNone(result.failure)
        self.assertIn("3 kills", str(result.failure))
        self.assertEqual(len(result.crashes), 3)
        self.assertEqual(len(result.requests), 3)
        self.assertEqual(
            [event for event in result.events if event.startswith("wait")], ["wait applied"] * 3
        )
        started = 1000.0
        self.assertLess(result.clock.now - started, 600.0)
        # The crashes are 65 s apart or more, all of them.
        self.assertTrue(
            all(
                b - a >= runner.CRASH_SPACING_SECONDS
                for a, b in zip(result.crashes, result.crashes[1:])
            )
        )

    def test_a_request_the_helper_never_answers_fails_the_check_and_is_replaced_by_the_base_shape(
        self,
    ) -> None:
        result = self.run_the_check(["silent", "applied"])
        self.assertIsNotNone(result.failure)
        self.assertIn("no answer", str(result.failure))
        # What the check leaves behind is answered: the guest starts again and the base shape is requested.
        tail = [event for event in result.events if event not in ("settled",)][-3:]
        self.assertEqual(tail, ["wait silent", "restart", "apply top=0,28,189,73"])

    def test_the_time_of_a_check_that_ends_at_the_first_kill(self) -> None:
        result = self.run_the_check(["refused:quarantined"])
        # The restart of the guest, the base shape, the commit spacing and the answer: about two minutes (guest start 100 s).
        self.assertLess(result.clock.now - 1000.0, 130.0)


class ChurnCheckTests(unittest.TestCase):
    """check_churn starts from a boot in which the helper has answered no request, whatever ran before it."""

    def run_the_check(self, leftovers: list[int]):
        """`leftovers[i]` is the number of requests the helper's log shows answered after the i-th restart of the guest (a
        request an earlier check left unanswered is applied at the boot that follows)."""
        clock = FakeClock()
        events: list[str] = []
        state = {"left": 0}
        leftovers = list(leftovers)

        class Edges:
            commit_times: list[float] = []

            def property(self):
                if state["left"]:
                    return "v=1 n=00000ce1 g=7 d=e7738a18 s=applied"
                return "v=1 n=boot g=- d=0a829a34 s=applied"

            def apply(self, body):
                events.append("apply")
                if len(self.commit_times) >= runner.CHURN_CHANGES:
                    return runner.Answered(
                        "x", 1, None, 0.1, "v=1 n=x g=1 d=- s=refused:busy", clock.now
                    )
                self.commit_times.append(clock.now)
                return runner.Answered(
                    "x", 1, None, 0.1, "v=1 n=x g=1 d=0a829a34 s=applied", clock.now
                )

        edges = Edges()
        edges.commit_times = []

        def restart(r, settle=True, stop_at=None):
            events.append("restart")
            edges.commit_times.clear()
            state["left"] = leftovers.pop(0)

        notes: list[str] = []
        run = types.SimpleNamespace(
            display=PHONE, guest=types.SimpleNamespace(), edges=edges, note=notes.append
        )
        saved = (runner.restart, runner.pending_lines, runner.settles_to, runner.time)
        runner.restart = restart
        runner.pending_lines = lambda guest: state["left"]
        runner.settles_to = lambda *a, **k: events.append("settled")
        runner.time = clock.namespace()
        failure = None
        try:
            try:
                runner.check_churn(run)
            except runner.Failure as problem:
                failure = problem
        finally:
            runner.restart, runner.pending_lines, runner.settles_to, runner.time = saved
        return events, notes, failure

    def test_a_boot_in_which_the_helper_answered_nothing_is_used_as_it_is(self) -> None:
        events, notes, failure = self.run_the_check([0])
        self.assertIsNone(failure)
        self.assertEqual(events.count("restart"), 1)
        self.assertEqual(events.count("apply"), runner.CHURN_CHANGES + 1)
        self.assertIn("churn:", notes[-1])

    def test_a_request_left_by_an_earlier_check_is_cleared_by_one_more_boot_before_the_count_starts(
        self,
    ) -> None:
        events, notes, failure = self.run_the_check([1, 0])
        self.assertIsNone(failure)
        self.assertEqual(events[:2], ["restart", "restart"])
        self.assertEqual(events.count("apply"), runner.CHURN_CHANGES + 1)

    def test_a_boot_that_keeps_having_a_request_applied_fails_the_check_before_any_change(
        self,
    ) -> None:
        events, notes, failure = self.run_the_check([1, 1])
        self.assertIsNotNone(failure)
        self.assertIn("answered a request before the check began", str(failure))
        self.assertNotIn("apply", events)
        self.assertEqual(events.count("restart"), 2)


class RotationTests(unittest.TestCase):
    SHAPE = runner.Shape(
        "island",
        "phone",
        "top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37",
        "",
        "0a829a34",
        "",
        None,
    )

    def guest_and_run(self, turns: bool, state: str):
        shells: list[str] = []
        rotation = {"now": 0}

        def shell(command, timeout=0):
            shells.append(command)
            if command.startswith("wm user-rotation lock") and turns:
                rotation["now"] = int(command.rsplit(" ", 1)[1])
            if command == "dumpsys window displays":
                return f"    mRotation={rotation['now']} mDeferredRotationPauseCount=0\n"
            return ""

        checks: list[str] = []

        class Edges:
            def check(self, body):
                checks.append(f"{body} at {rotation['now']}")
                return runner.Answered("x", 1, None, 0.1, f"v=1 n=x g=1 d=0a829a34 s={state}")

        notes: list[str] = []
        run = types.SimpleNamespace(
            guest=types.SimpleNamespace(shell=shell), edges=Edges(), note=notes.append
        )
        return run, shells, checks, notes

    def run_check(self, run) -> None:
        original = runner.time.sleep
        runner.time.sleep = lambda seconds: None
        try:
            runner.check_rotations(run, self.SHAPE)
        finally:
            runner.time.sleep = original

    def test_each_turn_is_followed_by_the_helpers_check_of_the_shape_in_force(self) -> None:
        run, shells, checks, notes = self.guest_and_run(True, "applied")
        self.run_check(run)
        self.assertEqual(checks, [f"{self.SHAPE.body} at 1", f"{self.SHAPE.body} at 3"])
        self.assertEqual(len(notes), 2)
        self.assertLess(
            shells.index("wm user-rotation lock 0"), shells.index("wm user-rotation free")
        )

    def test_a_check_that_is_not_applied_at_a_rotation_fails_and_the_display_is_turned_back(
        self,
    ) -> None:
        run, shells, _checks, _notes = self.guest_and_run(True, "lost")
        with self.assertRaises(runner.Failure) as raised:
            self.run_check(run)
        self.assertIn("answered", str(raised.exception))
        self.assertLess(
            shells.index("wm user-rotation lock 0"), shells.index("wm user-rotation free")
        )

    def test_a_display_that_does_not_turn_fails_and_names_what_the_window_manager_has(self) -> None:
        run, shells, _checks, _notes = self.guest_and_run(False, "applied")
        original = runner.time.monotonic
        clock = iter(x * 20.0 for x in range(1000))
        runner.time.monotonic = lambda: next(clock)
        try:
            with self.assertRaises(runner.Failure) as raised:
                self.run_check(run)
        finally:
            runner.time.monotonic = original
        self.assertIn("did not take", str(raised.exception))
        self.assertIn("wm user-rotation free", shells)


def uleb128(data: bytes, offset: int) -> tuple[int, int]:
    value = shift = 0
    while True:
        byte = data[offset]
        offset += 1
        value |= (byte & 0x7F) << shift
        shift += 7
        if not byte & 0x80:
            return value, offset


class ParserProbeDexTests(unittest.TestCase):
    """An independent reader of the probe's DEX: the layout rules and a walk of the instructions."""

    WIDTHS = {
        0x0E: 1,
        0x12: 1,
        0x1A: 2,
        0x22: 2,
        0x0A: 1,
        0x0C: 1,
        0x21: 1,
        0x29: 2,
        0x35: 2,
        0x46: 2,
        0x6E: 3,
        0x70: 3,
        0x71: 3,
        0x82: 1,
        0xD8: 2,
    }

    def setUp(self) -> None:
        self.data = edges_probe_dex.build_dex()

    def sections(self) -> dict[str, tuple[int, int]]:
        names = (
            "string_ids",
            "type_ids",
            "proto_ids",
            "field_ids",
            "method_ids",
            "class_defs",
            "data",
        )
        return {
            name: struct.unpack_from("<II", self.data, 0x38 + 8 * number)
            for number, name in enumerate(names)
        }

    def test_the_header_and_digests(self) -> None:
        data = self.data
        self.assertEqual(data[:8], b"dex\n035\0")
        (checksum,) = struct.unpack_from("<I", data, 8)
        self.assertEqual(checksum, zlib.adler32(data[12:]) & 0xFFFFFFFF)
        self.assertEqual(data[12:32], hashlib.sha1(data[32:]).digest())
        self.assertEqual(struct.unpack_from("<II", data, 32), (len(data), 0x70))
        sections = self.sections()
        self.assertEqual(sections["field_ids"][0], 0)
        self.assertEqual(sections["data"][0] + sections["data"][1], len(data))

    def test_the_tables_are_sorted_and_the_class_is_a_public_class_with_one_static_main(
        self,
    ) -> None:
        data = self.data
        sections = self.sections()
        count, offset = sections["string_ids"]
        strings = []
        for index in range(count):
            (position,) = struct.unpack_from("<I", data, offset + 4 * index)
            _, position = uleb128(data, position)
            strings.append(data[position : data.index(b"\0", position)])
        self.assertEqual(strings, sorted(set(strings)))
        count, offset = sections["type_ids"]
        types = [struct.unpack_from("<I", data, offset + 4 * i)[0] for i in range(count)]
        self.assertEqual(types, sorted(set(types)))
        count, offset = sections["method_ids"]
        methods = [struct.unpack_from("<HHI", data, offset + 8 * i) for i in range(count)]
        self.assertEqual(methods, sorted(methods, key=lambda m: (m[0], m[2], m[1])))
        descriptors = [strings[t].decode() for t in types]
        self.assertIn("Landroid/view/CutoutSpecification$Parser;", descriptors)
        class_def = struct.unpack_from("<IIIIIIII", data, sections["class_defs"][1])
        self.assertEqual(descriptors[class_def[0]], "Landroid/kernarium/edgesprobe/ParserProbe;")
        self.assertEqual(descriptors[class_def[2]], "Ljava/lang/Object;")
        self.assertEqual(class_def[1], 1)
        offset = class_def[6]
        sizes = []
        for _ in range(4):
            value, offset = uleb128(data, offset)
            sizes.append(value)
        self.assertEqual(sizes, [0, 0, 1, 0])
        _, offset = uleb128(data, offset)
        access, offset = uleb128(data, offset)
        code, offset = uleb128(data, offset)
        self.assertEqual(access, 0x9)
        registers, ins, outs, tries, debug, size = struct.unpack_from("<HHHHII", data, code)
        self.assertEqual((registers, ins, outs, tries, debug), (14, 1, 4, 0, 0))
        units = list(struct.unpack_from(f"<{size}H", data, code + 16))
        position, starts, branches = 0, set(), []
        while position < len(units):
            starts.add(position)
            opcode = units[position] & 0xFF
            self.assertIn(opcode, self.WIDTHS, f"opcode {opcode:#x}")
            if opcode in (0x29, 0x35):
                offset_signed = (
                    units[position + 1] - 0x10000
                    if units[position + 1] & 0x8000
                    else units[position + 1]
                )
                branches.append(position + offset_signed)
            position += self.WIDTHS[opcode]
        self.assertEqual(position, len(units))
        for target in branches:
            self.assertIn(target, starts)
        self.assertEqual(units[-1] & 0xFF, 0x0E)


class BootRowTests(unittest.TestCase):
    """The boot rows' reading and judgement (edges_boot.py) on text of the shapes the guest prints and on scripted facts: the
    events log, the framework's line, one poll of the guest, the configuration changes and what a boot must hold."""

    EVENTS = (
        "   12.500   630   630 I ssm_user_starting: 0\n"
        "   14.113   630   630 I configuration_changed: 536894968\n"
        "   15.625   630   630 I configuration_changed: 512\n"
        "   16.340   630   630 I configuration_changed: 268468224\n"
        "   33.105   769  1336 I wm_set_resumed_activity: [0,com.android.settings/.FallbackHome,realStartActivityLocked]\n"
        "   36.000   769  1336 I wm_boot_animation_done: 36000\n"
        "   48.676   769  1924 I wm_set_resumed_activity: [0,com.android.launcher3/.uioverrides.QuickstepLauncher,realStart]\n"
        "   48.900   630   676 I configuration_changed: -2147483648\n"
    )

    def test_the_events_log_gives_the_launchers_first_frame_and_the_configuration_values(
        self,
    ) -> None:
        self.assertEqual(edges_boot.first_launcher_resume(self.EVENTS), 48.676)
        self.assertEqual(
            edges_boot.configuration_values(self.EVENTS),
            [(14.113, 536894968), (15.625, 512), (16.34, 268468224), (48.9, -2147483648)],
        )
        self.assertEqual(edges_boot.event_time(self.EVENTS, "wm_boot_animation_done"), 36.0)
        self.assertIsNone(edges_boot.event_time(self.EVENTS, "boot_progress_enable_screen"))
        self.assertIsNone(
            edges_boot.first_launcher_resume(
                "   33.1   769  1336 I wm_set_resumed_activity: "
                "[0,com.android.settings/.FallbackHome,x]\n"
            )
        )

    def test_the_configuration_values_of_a_boot_are_the_controls_and_none_after_t_l_is_the_displays(
        self,
    ) -> None:
        control = edges_boot.configuration_values(self.EVENTS)
        problems = edges_boot.configuration_problems(control, control, 48.676)
        self.assertEqual(
            problems,
            [],
            "the launcher's own assets-paths line may straddle t_L, and the changes before it are the control's",
        )
        # The same list with the launcher's own line dropped, or another one added after it, is still the control's.
        without = [item for item in control if item[1] != edges_boot.ASSETS_PATHS]
        self.assertEqual(edges_boot.configuration_problems(without, control, 48.676), [])
        # A different list is not.
        other = control[:2] + [(16.5, 4)] + control[2:]
        self.assertTrue(
            any(
                "not" in problem
                for problem in edges_boot.configuration_problems(other, control, 48.676)
            )
        )
        # A display bit after t_L is the reflow the feature removes: the density, the size, the layout, the orientation.
        for mask in (0x80, 0x100, 0x400, 0x800, 0x1000, 0x1D80 | 0x200):
            late = control + [(49.0, mask)]
            problems = edges_boot.configuration_problems(late, None, 48.676)
            self.assertTrue(any("after t_L" in problem for problem in problems), hex(mask))
        # Others after t_L (the ui mode, the locale, the font scale, the assets paths) are not.
        for mask in (0x200, 0x4, 0x40000000, edges_boot.ASSETS_PATHS):
            self.assertEqual(
                edges_boot.configuration_problems(control + [(49.0, mask)], None, 48.676),
                [],
                hex(mask),
            )
        # The same bits before t_L are the boot's own.
        self.assertEqual(edges_boot.configuration_problems([(10.0, 0x1D80)], None, 48.676), [])

    def test_the_crash_reading_does_not_take_its_own_command_for_a_crash(self) -> None:
        own = (
            "11-28 20:19:30.820   553   553 I adbd    : adbd service requested 'shell,v2,raw:logcat -b all -d 2>&1 | grep -E "
            "'am_crash|am_anr|Fatal signal|SIGILL|Illegal instruction|FATAL EXCEPTION|ANR in ' | head"
        )
        real = "11-28 20:19:31.001  1234  1234 F libc    : Fatal signal 4 (SIGILL), code 1 in tid 1234 (system_server)"
        self.assertEqual(edges_boot.crash_lines(own), [])
        self.assertEqual(len(edges_boot.crash_lines(own + "\n" + real)), 1)
        # the command that reads the log does not match the words it names
        command = runner.CRASH_COMMAND
        pattern = command.split("grep -E '", 1)[1].split("'", 1)[0]
        import re as regex

        self.assertIsNone(regex.search(pattern, command))
        for word in (
            "am_crash",
            "am_anr",
            "Fatal signal",
            "SIGILL",
            "Illegal instruction",
            "FATAL EXCEPTION",
            "ANR in ",
        ):
            self.assertIsNotNone(regex.search(pattern, word), word)

    def test_a_slot_the_overlay_manager_does_not_list_is_a_slot_that_shows_nothing(self) -> None:
        self.assertEqual(
            edges_boot.slot_states({"edges_a": True}), {"edges_a": True, "edges_b": False}
        )
        self.assertEqual(edges_boot.slot_states({}), {"edges_a": False, "edges_b": False})
        self.assertEqual(
            edges_boot.slot_states({"edges_b": True, "edges_a": False}),
            {"edges_a": False, "edges_b": True},
        )
        # the one that is enabled is still seen: an enabled slot is never read as off
        self.assertNotEqual(edges_boot.slot_states({"edges_a": True}), edges_boot.slot_states({}))

    def test_a_safe_start_is_told_by_the_window_manager_and_not_by_a_property_the_shell_cannot_read(
        self,
    ) -> None:
        self.assertIsNone(edges_boot.safe_mode_problem("mSafeMode=true\n"))
        for reading in (
            "",
            "mSafeMode=false",
            "libc: Access denied finding property",
            "mSafeMode=truee",
        ):
            self.assertIsNotNone(edges_boot.safe_mode_problem(reading), reading)
        self.assertIn("mSafeMode", edges_boot.SAFE_MODE_COMMAND)
        self.assertIn("2>/dev/null", edges_boot.SAFE_MODE_COMMAND.split("|")[0])
        self.assertNotIn("ro.sys.safemode", edges_boot.SAFE_MODE_COMMAND)

    def test_the_recovery_row_reads_the_command_line_and_not_a_property_recoverys_shell_may_not_see(
        self,
    ) -> None:
        shape = types.SimpleNamespace(
            body="top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37", cutout="@bottom"
        )

        def run_row(cmdline: str, prop: str) -> None:
            class Guest:
                def adb_run(self, *args: str, timeout: float = 0) -> object:
                    return types.SimpleNamespace(stdout=b"recovery\n")

                def shell(self, command: str, timeout: float = 0) -> str:
                    return cmdline if "cmdline" in command else prop

            run = types.SimpleNamespace(
                guest=Guest(),
                options=None,
                adb="adb",
                private=None,
                display=types.SimpleNamespace(width=804, height=1748),
                instance=None,
                shape_in_force="x",
                note=lambda text: None,
            )
            saved = (runner.start_guest, runner.stop, runner.restart, runner.boot_shape)
            runner.start_guest = lambda *args, **kwargs: run.guest
            runner.stop = lambda *args, **kwargs: None
            runner.restart = lambda *args, **kwargs: None
            runner.boot_shape = lambda *args: shape
            try:
                runner.check_boot_recovery(run)
            finally:
                runner.start_guest, runner.stop, runner.restart, runner.boot_shape = saved

        plain = "ty=320 androidboot.serialno=1 virtio_uml.device=fd=10:16"
        denied = 'libc: Access denied finding property "ro.boot.kernarium.edges"'
        run_row(plain, denied)
        run_row(plain, "")
        # a command line that was read empty shows nothing about the value
        for empty in ("", "\n"):
            with self.assertRaises(runner.Failure):
                run_row(empty, denied)
        # the argument on the line, a value in a readable property, and a stray bare argument are each the shape's arrival
        with self.assertRaises(runner.Failure):
            run_row(
                plain + " androidboot.kernarium.edges=1/804x1748/0,28,189,73/322,68/124/124/37", ""
            )
        with self.assertRaises(runner.Failure):
            run_row(plain + " androidboot.kernarium.edges", "")
        with self.assertRaises(runner.Failure):
            run_row(plain, "1/804x1748/0,28,189,73/322,68/124/124/37")

    def test_a_real_crash_line_is_not_pushed_out_of_the_list_by_the_echoes_adbd_logs(self) -> None:
        import subprocess
        import tempfile

        echo = (
            "11-28 20:19:%02d.820   553   553 I adbd    : adbd service requested 'shell,v2,raw:logcat -b all -d 2>&1 | grep -E "
            "'am_crash|am_anr|Fatal signal|SIGILL|Illegal instruction|FATAL EXCEPTION|ANR in ' | head -40'"
        )
        real = "11-28 20:21:31.001  1234  1234 F libc    : Fatal signal 4 (SIGILL), code 1 in tid 1234 (system_server)"
        with tempfile.TemporaryDirectory() as folder:
            log = Path(folder) / "log.txt"
            log.write_text(
                "\n".join(
                    [echo % (index % 60) for index in range(50)]
                    + [real, "11-28 20:22:00.000 I x : fine"]
                )
                + "\n"
            )
            # the list as the tip cut it: 40 lines of the echoes, and the real line is the 51st
            old = f"cat {log} | grep -E '[S]IGILL|[F]atal signal' | head -40"
            cut = subprocess.run(
                ["sh", "-c", old], capture_output=True, text=True, check=True
            ).stdout
            self.assertEqual(edges_boot.crash_lines(cut), [])
            found = subprocess.run(
                ["sh", "-c", runner.crash_command(f"cat {log}")],
                capture_output=True,
                text=True,
                check=True,
            ).stdout
            self.assertEqual(edges_boot.crash_lines(found), [real.strip()[:200]])
            # the command reads nothing of its own text, and a log of only echoes lists nothing
            log.write_text("\n".join(echo % (index % 60) for index in range(50)) + "\n")
            only = subprocess.run(
                ["sh", "-c", runner.crash_command(f"cat {log}")], capture_output=True, text=True
            ).stdout
            self.assertEqual(only.strip(), "")
            self.assertEqual(edges_boot.crash_lines(only), [])

    def test_a_poll_whose_uptimes_were_not_measured_is_not_a_read_at_the_start_of_the_boot(
        self,
    ) -> None:
        good = 'U0=12.24\nSIZE=x|\nSTATE=none\nBC=\nPAD=\nSF=\nDisplayDeviceInfo{"Built-in Screen"}\nU1=13.18\n'
        poll = edges_boot.parse_poll(good, 100.0)
        assert poll is not None
        self.assertEqual((poll.before, poll.after), (12.24, 13.18))
        for text in (
            good.replace("U0=12.24", "U0="),
            good.replace("U1=13.18", "U1=oops"),
            good.replace("U0=12.24", "U0=\n"),
            good.replace("U1=13.18\n", ""),
        ):
            self.assertIsNone(edges_boot.parse_poll(text, 100.0), text)

    def test_the_frameworks_line_of_the_boot_is_read_in_both_forms(self) -> None:
        log = (
            "   12.703   630   700 I KernariumEdges: Andarium: Android is told the screen's shape at boot (0a829a34)\n"
            "   12.704   630   700 I KernariumEdges: Andarium: the screen's shape at boot: invalid:range\n"
            "   45.9   1936  1991 I KernariumEdges: v=1 n=boot g=- d=- s=lost\n"
        )
        self.assertEqual(
            edges_boot.hook_lines(log), [(12.703, "0a829a34"), (12.704, "invalid:range")]
        )

    def test_a_poll_of_the_guest_is_read_with_its_two_uptimes_and_the_display_devices_line(
        self,
    ) -> None:
        text = (
            "U0=12.24\nSIZE=Physical size: 804x1748|\nSTATE=applied:0a829a34\nBC=\nPAD=cmd: Can't find service: overlay|\n"
            "SF=StatusBar|NavigationBar|\n"
            'DisplayDeviceInfo{"Built-in Screen": uniqueId="local:1", 804 x 1748, modeId 1}\nU1=13.18\n'
        )
        poll = edges_boot.parse_poll(text, 100.0)
        assert poll is not None
        self.assertEqual(
            (poll.before, poll.after, poll.state, poll.completed),
            (12.24, 13.18, "applied:0a829a34", ""),
        )
        self.assertEqual(poll.size, "Physical size: 804x1748|")
        self.assertEqual(len(poll.devices), 1)
        self.assertIn("StatusBar", poll.layers)
        # A poll with no second uptime was cut off: it says nothing.
        self.assertIsNone(edges_boot.parse_poll("U0=1.0\nSTATE=none\n", 1.0))
        # The command that reads it keeps the newline translation a shell needs: `tr "\\n" "|"`, not a line break in the command.
        self.assertNotIn("\n", edges_boot.POLL_COMMAND)

    def test_the_navigation_mode_is_the_last_enabled_navbar_overlay(self) -> None:
        overlays = (
            "[ ] com.android.internal.systemui.navbar.twobutton\n[x] com.android.internal.systemui.navbar.gestural\n"
            "[x] com.android.internal.systemui.navbar.threebutton\n"
        )
        self.assertEqual(edges_boot.navigation_mode(overlays), "threebutton")
        self.assertEqual(
            edges_boot.navigation_mode(
                "[x] com.android.internal.systemui.navbar.gestural\n"
                "[ ] com.android.internal.systemui.navbar.threebutton\n"
            ),
            "gestural",
        )
        self.assertEqual(
            edges_boot.navigation_mode("[ ] com.android.internal.systemui.navbar.gestural\n"),
            "threebutton",
        )

    def test_the_boot_form_is_the_bodys_fields_after_the_size(self) -> None:
        self.assertEqual(
            edges_boot.boot_form("top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37", 804, 1748),
            "1/804x1748/0,28,189,73/322,68/124/124/37",
        )
        self.assertEqual(
            edges_boot.boot_form("top=- bottom=- rt=64 rb=64 pad=19", 780, 1688),
            "1/780x1688/-/-/64/64/19",
        )

    def facts(self, value: str | None, **changes) -> "edges_boot.Facts":
        digest = "0a829a34"
        # a boot with a value: the first read is before the framework's step (nothing shown yet), then the shape; a boot with none:
        # every read equals the geometry of a display that was told nothing
        base = dict(
            label="x",
            value=value,
            digest=digest if value else None,
            width=804,
            height=1748,
            sizes=["Physical size: 804x1748|"] * 3,
            states=[
                (12.5, ""),
                (12.9, f"applied:{digest}" if value else "none"),
                (20.0, f"applied:{digest}" if value else "none"),
            ],
            reads=[(12.2, 12.5, not value), (12.8, 13.1, True), (30.0, 30.2, True)],
            final_shows=True,
            t_l=48.0,
            marks={"wm_boot_animation_done": 36.0},
            configuration=[(14.1, 536894968), (15.6, 512), (48.5, edges_boot.ASSETS_PATHS)],
            hooks=[(12.7, digest if value else "none")],
            crashes=[],
            cmdline="console=ttyS0 androidboot.kernarium.edges=VALUE" if value else "console=ttyS0",
            mode="threebutton",
            frame="type=navigationBars frame=[0,1612][804,1748]",
            window_height="windowHeight=96",
        )
        base.update(changes)
        if value:
            base["cmdline"] = (
                base["cmdline"].replace("VALUE", value)
                if "VALUE" in base["cmdline"]
                else base["cmdline"]
            )
        return edges_boot.Facts(**base)

    VALUE = "1/804x1748/0,28,189,73/322,68/124/124/37"

    def test_a_boot_with_the_value_that_holds_every_criterion_has_no_problem(self) -> None:
        control = self.facts(None)
        problems, lines = edges_boot.judge_boot(self.facts(self.VALUE), control)
        self.assertEqual(problems, [])
        self.assertTrue(any("shows the shape from the read" in line for line in lines))
        self.assertEqual(edges_boot.judge_boot(control, None)[0], [])

    def test_each_criterion_of_a_boot_with_the_value_fails_on_its_own(self) -> None:
        control = self.facts(None)

        def problems_of(**changes) -> str:
            return "; ".join(edges_boot.judge_boot(self.facts(self.VALUE, **changes), control)[0])

        self.assertIn("not in force before t_L", problems_of(reads=[(47.0, 48.5, True)]))
        self.assertIn(
            "before the boot animation is done", problems_of(reads=[(35.0, 36.5, True)], t_l=60.0)
        )
        self.assertIn("no display read shows the shape", problems_of(reads=[(12.0, 12.3, False)]))
        self.assertIn(
            "loses the shape again", problems_of(reads=[(12.8, 13.1, True), (20.0, 20.1, False)])
        )
        self.assertIn("is 'none', not", problems_of(states=[(12.9, "none")]))
        self.assertIn(
            "changed", problems_of(states=[(12.9, "applied:0a829a34"), (20.0, "invalid:loop")])
        )
        self.assertIn("`wm size` is not", problems_of(sizes=["Physical size: 780x1688|"]))
        self.assertIn("no answer of `wm size`", problems_of(sizes=[]))
        self.assertIn("does not show the shape", problems_of(final_shows=False))
        self.assertIn("was not read", problems_of(final_shows=None, final_note="no dump"))
        self.assertIn("no `KernariumEdges` boot line", problems_of(hooks=[]))
        self.assertIn("is not before t_L", problems_of(hooks=[(49.0, "0a829a34")]))
        self.assertIn("names 'deadbeef'", problems_of(hooks=[(12.7, "deadbeef")]))
        self.assertIn(
            "configuration_changed values", problems_of(configuration=[(14.1, 536894968)])
        )
        self.assertIn(
            "after t_L carry a display",
            problems_of(configuration=[(14.1, 536894968), (15.6, 512), (50.0, 0x400)]),
        )
        self.assertIn("does not agree", problems_of(cmdline="console=ttyS0"))
        self.assertIn("no wm_set_resumed_activity", problems_of(t_l=None))
        self.assertIn("crash", problems_of(crashes=["F libc: Fatal signal 4 (SIGILL)"]))

    def test_a_boot_with_none_shows_nothing_and_lays_the_taskbar_out_as_the_control_does(
        self,
    ) -> None:
        control = self.facts(None)
        self.assertEqual(edges_boot.judge_boot(self.facts(None), control)[0], [])
        stale = self.facts(
            None,
            window_height="windowHeight=104",
            frame="type=navigationBars frame=[0,1612][804,1748]",
        )
        text = "; ".join(edges_boot.judge_boot(stale, control)[0])
        self.assertIn(
            "taskbar window height windowHeight=104 is not the control's windowHeight=96", text
        )
        framed = self.facts(None, frame="type=navigationBars frame=[0,1612][804,1748] X")
        self.assertIn("navigationBars frame", "; ".join(edges_boot.judge_boot(framed, control)[0]))
        # a read, or the display after the observation, that is not the geometry of a display told nothing: the shape, or a part of it
        shows = self.facts(
            None,
            reads=[(12.8, 13.1, False)],
            final_shows=False,
            final_note="corner 0 radius 124 is not 0",
        )
        text = "; ".join(edges_boot.judge_boot(shows, control)[0])
        self.assertIn("differ from the geometry of a display that was told nothing", text)
        self.assertIn("after the observation differs from the geometry", text)
        self.assertIn("corner 0 radius 124 is not 0", text)
        self.assertIn(
            "is 'applied:0a829a34', not 'none'",
            "; ".join(
                edges_boot.judge_boot(
                    self.facts(None, states=[(12.9, "applied:0a829a34")]), control
                )[0]
            ).replace('"', "'"),
        )

    def test_a_boot_with_none_is_judged_against_a_display_that_was_told_nothing_not_against_the_previous_shape(
        self,
    ) -> None:
        # What the old row compared with: the shape of the boot before. A display that shows only the corners (124 px, no cutout, no strip)
        # is not that shape, so the old row found nothing shown; it is not a display that was told nothing either.
        display = runner.Display("phone", 804, 1748, 320)
        previous = runner.expected_for(
            "top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37", display
        )
        told_nothing = runner.expected_for("off", display)
        corners = (
            'DisplayDeviceInfo{"Built-in Screen": uniqueId="local:0", 804 x 1748, roundedCorners RoundedCorners['
            "RoundedCorner{position=TopLeft, radius=124, center=Point(124, 124)}, "
            "RoundedCorner{position=TopRight, radius=124, center=Point(680, 124)}, "
            "RoundedCorner{position=BottomRight, radius=124, center=Point(680, 1624)}, "
            "RoundedCorner{position=BottomLeft, radius=124, center=Point(124, 1624)}], touch INTERNAL}"
        )
        poll = edges_boot.Poll(1.0, 12.0, 12.5, "", "none", "", "37.0px", [corners])
        self.assertFalse(
            runner.poll_shows(poll, previous),
            "the previous shape is not what a boot with only the corners shows",
        )
        self.assertFalse(
            runner.poll_shows(poll, told_nothing),
            "and it is not the geometry of a display told nothing either",
        )
        clean = edges_boot.Poll(
            1.0,
            12.0,
            12.5,
            "",
            "none",
            "",
            "0.0px",
            [
                'DisplayDeviceInfo{"Built-in Screen": uniqueId="local:0", 804 x 1748, touch INTERNAL}'
            ],
        )
        self.assertTrue(runner.poll_shows(clean, told_nothing))
        # The reads of such a boot are judged by what they equal: all of them the display's, or the boot has a problem.
        control = self.facts(None)
        partial = self.facts(
            None,
            reads=[
                (12.2, 12.5, True),
                (12.8, 13.1, runner.poll_shows(poll, told_nothing)),
                (30.0, 30.2, runner.poll_shows(poll, told_nothing)),
            ],
            final_shows=runner.poll_shows(poll, told_nothing),
        )
        self.assertTrue(
            any(
                "differ from the geometry" in problem
                for problem in edges_boot.judge_boot(partial, control)[0]
            )
        )

    def test_the_kernel_command_line_is_matched_by_whole_arguments(self) -> None:
        control = self.facts(None)
        for line in (
            "console=ttyS0 androidboot.kernarium.edges=1/804x1748/-/-/124/124/37",
            "console=ttyS0 androidboot.kernarium.edges=",
            "console=ttyS0 androidboot.kernarium.edges",
            "androidboot.kernarium.edges=None console=ttyS0",
        ):
            text = "; ".join(edges_boot.judge_boot(self.facts(None, cmdline=line), control)[0])
            self.assertIn("does not agree", text, line)
        self.assertEqual(
            edges_boot.cmdline_problem(
                "console=ttyS0 androidboot.kernarium.edges_other=1 androidboot.kernarium.edges",
                None,
            )
            is None,
            False,
        )
        self.assertIsNone(
            edges_boot.cmdline_problem("console=ttyS0 androidboot.kernarium.edgesx=1", None),
            "another argument of a longer name is not the argument",
        )
        # a value: exactly once, with exactly the value
        for line in (
            "console=ttyS0",
            f"androidboot.kernarium.edges={self.VALUE}x",
            f"androidboot.kernarium.edges={self.VALUE} androidboot.kernarium.edges={self.VALUE}",
            "androidboot.kernarium.edges=1/804x1748/-/-/0/0/0",
        ):
            self.assertIn(
                "does not agree",
                "; ".join(edges_boot.judge_boot(self.facts(self.VALUE, cmdline=line), control)[0]),
                line,
            )
        self.assertEqual(
            edges_boot.cmdline_problem(
                f"console=ttyS0 androidboot.kernarium.edges={self.VALUE}", self.VALUE
            ),
            None,
        )

    def test_a_boot_is_read_before_t_l_and_the_taskbar_is_measured(self) -> None:
        control = self.facts(None)
        # no read at all, or none that ended before t_L: nothing was observed of the boot
        for reads in ([], [(50.0, 50.2, True)]):
            self.assertIn(
                "no display read ends before t_L",
                "; ".join(edges_boot.judge_boot(self.facts(None, reads=reads), control)[0]),
            )
        # a measurement that is missing on both sides compares nothing
        missing = self.facts(None, window_height="(none)", frame="(none)")
        text = "; ".join(
            edges_boot.judge_boot(
                missing, self.facts(None, window_height="(none)", frame="(none)")
            )[0]
        )
        self.assertIn("window height was not measured", text)
        self.assertIn("navigationBars frame was not measured", text)
        self.assertIn("the control's navigationBars frame was not measured", text)
        self.assertIn(
            "window height was not measured", "; ".join(edges_boot.judge_boot(missing, None)[0])
        )

    def test_the_state_property_is_read_empty_before_the_frameworks_step_and_never_after_it(
        self,
    ) -> None:
        control = self.facts(None)
        # the readings that are empty before the framework's boot line (at 12.7) are the boot's; a reading that is empty after it
        # (a property that was not set) is not
        self.assertEqual(
            edges_boot.judge_boot(
                self.facts(None, states=[(11.0, ""), (12.0, ""), (13.5, "none")]), control
            )[0],
            [],
        )
        late = self.facts(None, states=[(12.0, ""), (13.5, "none"), (20.0, ""), (21.0, "none")])
        self.assertIn(
            "is empty at guest uptime", "; ".join(edges_boot.judge_boot(late, control)[0])
        )
        self.assertIn(
            "was empty at all",
            "; ".join(
                edges_boot.judge_boot(self.facts(None, states=[(12.0, ""), (30.0, "")]), control)[0]
            ),
        )
        self.assertIn(
            "was never read",
            "; ".join(edges_boot.judge_boot(self.facts(None, states=[]), control)[0]),
        )
        # the framework's boot line is required for none as well, says none, and is before t_L
        self.assertIn(
            "no `KernariumEdges` boot line",
            "; ".join(edges_boot.judge_boot(self.facts(None, hooks=[]), control)[0]),
        )
        self.assertIn(
            "names 'invalid:range'",
            "; ".join(
                edges_boot.judge_boot(self.facts(None, hooks=[(12.7, "invalid:range")]), control)[0]
            ),
        )
        self.assertIn(
            "is not before t_L",
            "; ".join(edges_boot.judge_boot(self.facts(None, hooks=[(49.0, "none")]), control)[0]),
        )

    def test_a_shape_taken_away_live_leaves_the_control_taskbar_and_keeps_it(self) -> None:
        control = ("windowHeight=96", "type=navigationBars frame=[0,1478][780,1526]")
        self.assertEqual(edges_boot.live_off_problems("x", control, [control, control]), [])
        inflated = ("windowHeight=96", "type=navigationBars frame=[0,1458][780,1526]")
        text = "; ".join(edges_boot.live_off_problems("x", control, [control, inflated]))
        self.assertIn("(measurement 2)", text)
        self.assertIn("not the control's", text)
        self.assertIn(
            "(measurement 1)",
            "; ".join(
                edges_boot.live_off_problems("x", control, [("windowHeight=104", control[1])])
            ),
        )
        # a measurement that is missing compares nothing: on the control's side, on the later side, or not made at all
        missing = ("windowHeight=96", "(none)")
        self.assertIn(
            "control's taskbar window height or navigationBars frame was not measured",
            "; ".join(edges_boot.live_off_problems("x", missing, [missing])),
        )
        self.assertIn(
            "was not measured after it",
            "; ".join(edges_boot.live_off_problems("x", control, [missing])),
        )
        self.assertIn(
            "nothing was measured", "; ".join(edges_boot.live_off_problems("x", control, []))
        )

    def test_the_checks_are_named_and_the_boot_rows_follow_the_persistence_rows(self) -> None:
        names = [name for name, _ in runner.CHECKS]
        self.assertEqual(len(names), len(set(names)))
        for name in (
            "boot shape",
            "live off",
            "boot upgrade",
            "boot shape in safe mode",
            "boot shape in recovery",
        ):
            self.assertIn(name, names)
        self.assertLess(names.index("persistence"), names.index("boot shape"))

    def test_the_persistence_check_tells_the_restart_the_shape_and_the_first_request_only_verifies(
        self,
    ) -> None:
        island = runner.Shape(
            "island",
            "phone",
            "top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37",
            "",
            "0a829a34",
            "",
            None,
        )
        corners = runner.Shape(
            "corners", "phone", "top=- bottom=- rt=64 rb=64 pad=19", "", "11111111", "", None
        )
        display = runner.Display("phone", 804, 1748, 320)
        state = {"slots": {"edges_a": True, "edges_b": False}, "boot": "", "answers": []}
        told: list[str | None] = []
        notes: list[str] = []

        def answered(shape, request_id):
            return runner.Answered(
                request_id, 1, 0.1, 0.5, f"v=1 n={request_id} g=1 d={shape.digest} s=applied"
            )

        class Edges:
            commit_times: list[float] = []
            last = None

            def apply(self, body):
                state["answers"].append(("apply", body))
                return answered(island if body == island.body else corners, "0000000a")

            def send(self, mode, body, seconds=15.0, count=True):
                state["answers"].append(("send", body, count))
                return answered(island if body == island.body else corners, "0000000b")

            def property(self):
                return state["boot"]

            def notify_unchanged(self, count):
                pass

        guest = types.SimpleNamespace(shell=lambda command, timeout=None: "")
        run = types.SimpleNamespace(
            edges=Edges(),
            shape_in_force=island,
            note=notes.append,
            display=display,
            guest=guest,
            boot_value=None,
        )
        original = {
            name: getattr(runner, name)
            for name in (
                "restart",
                "boot_answer_at_start",
                "overlays",
                "settles_to",
                "pending_lines",
                "display_shapes",
            )
        }

        def restart(r, settle=True):
            told.append(r.boot_value)
            state["boot"] = (
                f"v=1 n=boot g=- d={island.digest if r.boot_value else 'off'} s={'applied' if r.boot_value else 'off'}"
            )
            state["slots"] = {"edges_a": bool(r.boot_value), "edges_b": False}

        runner.restart = restart
        runner.boot_answer_at_start = lambda r, seconds=30.0: runner.parse_answer(state["boot"])
        runner.overlays = lambda g: dict(state["slots"])
        runner.settles_to = lambda g, expected, seconds=10.0: None
        runner.pending_lines = lambda g: 0
        runner.display_shapes = lambda r: [island, corners]
        try:
            runner.check_persistence(run)
        finally:
            for name, function in original.items():
                setattr(runner, name, function)
        self.assertEqual(
            told,
            [
                None,
                "1/804x1748/0,28,189,73/322,68/124/124/37",
                "1/804x1748/0,28,189,73/322,68/124/124/37",
            ],
            "a restart is told nothing, then the shape, then the shape again after another was committed",
        )
        self.assertIsNone(
            run.boot_value, "what the check told the restarts is not left for the next check"
        )
        self.assertIn(
            ("send", island.body, False),
            state["answers"],
            "the host's first request is not counted as a commit",
        )
        self.assertTrue(any("changes no slot" in note for note in notes), notes)
        # A restart that is told nothing and leaves a slot enabled fails the check.
        runner.restart = lambda r, settle=True: state.update(
            boot="v=1 n=boot g=- d=off s=off", slots={"edges_a": True, "edges_b": False}
        )
        runner.boot_answer_at_start = lambda r, seconds=30.0: runner.parse_answer(state["boot"])
        runner.overlays = lambda g: dict(state["slots"])
        runner.settles_to = lambda g, expected, seconds=10.0: None
        try:
            with self.assertRaises(runner.Failure):
                runner.check_persistence(run)
        finally:
            for name, function in original.items():
                setattr(runner, name, function)

    def test_the_catalogue_has_the_boot_rows_and_the_runner_reads_their_pure_parts_from_this_module(
        self,
    ) -> None:
        names = [name for name, _ in runner.CHECKS]
        for needed in ("boot shape", "boot shape in safe mode", "boot shape in recovery"):
            self.assertIn(needed, names)
        self.assertIs(runner.edges_boot, edges_boot)
        self.assertLess(names.index("hard stop"), names.index("boot shape"))


if __name__ == "__main__":
    unittest.main()
