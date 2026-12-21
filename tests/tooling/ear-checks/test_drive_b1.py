#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The B1 driver plans the card hand-over for each language and dry-runs without a device."""

from __future__ import annotations

import contextlib
import io
import json
import socket
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

TOOLS = Path(__file__).resolve().parents[3] / "tools" / "ear-checks"
sys.path.insert(0, str(TOOLS))
import drive_b1  # noqa: E402
import ear_clock  # noqa: E402
import ear_compare  # noqa: E402
import ear_driver  # noqa: E402


def plan(language: str):
    return drive_b1.plan(language, "ear-guest", Path("/nonexistent"))


def argv_of(steps, step_id: str) -> tuple[str, ...]:
    return next(s for s in steps if s.id == step_id).argv


class PlanTests(unittest.TestCase):
    def test_each_language_names_its_settings_rows_and_an_expectation_that_exists(self) -> None:
        for language, labels in drive_b1.LABELS.items():
            steps = plan(language)
            self.assertEqual(
                argv_of(steps, "voiceover-on-accessibility")[-1], labels["accessibility"]
            )
            self.assertEqual(argv_of(steps, "voiceover-on-voiceover-row")[-1], labels["voiceover"])
            self.assertIn(drive_b1.EXPECTATIONS[language], ear_compare.EXPECTATIONS)

    def test_the_card_is_waited_for_focused_and_pressed_with_voiceovers_gesture(self) -> None:
        steps = plan("zh-Hans")
        self.assertEqual(argv_of(steps, "wait-card")[:3], ("wait", "--id", "screen-reader-card"))
        self.assertEqual(
            argv_of(steps, "card-focus"), ("tap", "--id", "screen-reader-card-turn-on")
        )
        self.assertEqual(
            argv_of(steps, "card-activate"), ("key", "space", "--modifiers", "control,option")
        )

    def test_a_new_erased_test_guest_is_started_and_erased_again_afterwards(self) -> None:
        steps = plan("en")
        first = argv_of(steps, "launch")
        again = argv_of(steps, "erase-guest")
        for argv in (first, again):
            self.assertIn("ANDARIUM_GUEST_INSTANCE=ear-guest", argv)
            self.assertIn("ANDARIUM_ERASE=1", argv)
        self.assertIn("ANDARIUM_START=1", first)
        self.assertNotIn("ANDARIUM_START=1", again)
        self.assertNotIn("--ordinary-vm", first + again)

    def test_voiceover_is_turned_off_again_in_the_cleanup(self) -> None:
        steps = plan("zh-Hans")
        off = [s for s in steps if s.id.startswith("voiceover-off")]
        self.assertTrue(off and all(s.cleanup for s in off))
        self.assertTrue(any(s.argv[:2] == ("key", "space") for s in off))
        on = [s for s in steps if s.id.startswith("voiceover-on")]
        self.assertFalse(any(s.argv[:1] == ("key",) for s in on))

    def test_the_recording_ends_before_any_cleanup_and_the_clip_steps_exist(self) -> None:
        steps = plan("zh-Hans")
        ids = [s.id for s in steps]
        self.assertLess(
            ids.index("recorder-stop"), min(i for i, s in enumerate(steps) if s.cleanup)
        )
        self.assertIn(drive_b1.CLIP_FIRST, ids)
        self.assertIn(drive_b1.CLIP_LAST, ids)

    def test_no_step_leaves_a_personal_application_in_front(self) -> None:
        fronts = {s.front for s in plan("zh-Hans") if s.front}
        self.assertEqual(fronts, {ear_driver.SETTINGS, ear_driver.ANDARIUM, ear_driver.SPRINGBOARD})


class CommandLineTests(unittest.TestCase):
    def dry_run(self, *extra: str) -> tuple[int, dict, Path]:
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        out = Path(scratch.name)
        printed = io.StringIO()
        with contextlib.redirect_stdout(printed):
            code = drive_b1.main(
                ["--language", "zh-Hans", "--guest", "ear-guest", "--out", str(out), *extra]
            )
        return code, json.loads(printed.getvalue()), out

    def test_a_dry_run_writes_the_step_log_and_names_the_clip_to_cut(self) -> None:
        code, summary, out = self.dry_run()
        self.assertEqual(code, 0)
        self.assertEqual(summary["mode"], "dry-run")
        self.assertEqual(summary["clip"]["expect"], "b1-card-handover-zh-hans")
        steps = ear_clock.read_jsonl(out / "events.jsonl")
        self.assertEqual(len(steps), summary["steps"])
        capture = [
            {
                "kind": "start",
                "audio_first_pts_ns": steps[0]["t_push_start_mono_ns"],
                "sample_rate": 1,
            },
            {"kind": "end", "host_ns": steps[-1]["t_reply_mono_ns"]},
        ]
        window = ear_clock.window_for(
            steps, capture, summary["clip"]["first"], summary["clip"]["through"]
        )
        self.assertGreater(window.end_ns - window.start_ns, 30 * 10**9)

    def test_a_dry_run_touches_neither_a_device_nor_a_recorder(self) -> None:
        with (
            mock.patch.object(subprocess, "run", side_effect=AssertionError("ran a command")),
            mock.patch.object(subprocess, "Popen", side_effect=AssertionError("started a process")),
            mock.patch.object(socket, "socket", side_effect=AssertionError("opened a socket")),
        ):
            code, summary, _ = self.dry_run()
        self.assertEqual(code, 0)
        self.assertTrue(summary["ok"])

    def test_a_bad_guest_name_and_a_half_given_execute_are_usage_errors(self) -> None:
        for argv in (
            ["--language", "en", "--guest", "a b", "--out", "/nonexistent"],
            ["--language", "en", "--guest", "ok", "--out", "/nonexistent", "--execute"],
        ):
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as caught:
                drive_b1.parse_arguments(argv)
            self.assertEqual(caught.exception.code, 2)


if __name__ == "__main__":
    unittest.main()
