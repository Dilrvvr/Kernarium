#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The B1 driver never touches Settings or screenshots and dry-runs cleanly (sound-only)."""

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
    def test_each_language_names_an_expectation_that_exists(self) -> None:
        for language in drive_b1.EXPECTATIONS:
            self.assertIn(drive_b1.EXPECTATIONS[language], ear_compare.EXPECTATIONS)

    def test_no_settings_no_screenshot_no_tree_in_any_step(self) -> None:
        for language in drive_b1.EXPECTATIONS:
            for step in plan(language):
                self.assertNotEqual(step.bundle, ear_driver.SETTINGS)
                self.assertNotEqual(step.front, ear_driver.SETTINGS)
                if step.kind == ear_driver.KIT:
                    self.assertNotIn(step.argv[0], ("screenshot", "tree", "siri"))

    def test_the_card_is_waited_for_focused_and_pressed_with_voiceovers_gesture(self) -> None:
        steps = plan("zh-Hans")
        self.assertEqual(argv_of(steps, "wait-card")[:3], ("wait", "--id", "screen-reader-card"))
        self.assertEqual(
            argv_of(steps, "card-focus"), ("tap", "--id", "screen-reader-card-turn-on")
        )
        self.assertEqual(
            argv_of(steps, "card-activate"), ("key", "space", "--modifiers", "control,option")
        )

    def test_a_new_erased_test_guest_is_started_and_cleaned_up_only_if_launched(self) -> None:
        steps = plan("en")
        first = argv_of(steps, "launch")
        again = argv_of(steps, "erase-guest")
        for argv in (first, again):
            self.assertIn("ANDARIUM_GUEST_INSTANCE=ear-guest", argv)
            self.assertIn("ANDARIUM_ERASE=1", argv)
        self.assertIn("ANDARIUM_START=normal", first)
        self.assertNotIn("ANDARIUM_START=normal", again)
        self.assertEqual(first[-2:], ("--arg=-AppleLanguages", "--arg=(en)"))
        self.assertNotIn("--ordinary-vm", first + again)
        for cleanup in (s for s in steps if s.cleanup):
            self.assertEqual(cleanup.requires, "launch")

    def test_the_recording_ends_before_any_cleanup_and_the_clip_steps_exist(self) -> None:
        steps = plan("zh-Hans")
        ids = [s.id for s in steps]
        self.assertLess(
            ids.index("recorder-stop"), min(i for i, s in enumerate(steps) if s.cleanup)
        )
        self.assertIn(drive_b1.CLIP_FIRST, ids)
        self.assertIn(drive_b1.CLIP_LAST, ids)


class CommandLineTests(unittest.TestCase):
    def dry_run(self, *extra: str) -> tuple[int, dict, Path]:
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        out = Path(scratch.name) / "run"
        printed = io.StringIO()
        with contextlib.redirect_stdout(printed):
            code = drive_b1.main(
                ["--language", "zh-Hans", "--guest", "ear-guest", "--out", str(out), *extra]
            )
        return code, json.loads(printed.getvalue()), out

    def test_a_dry_run_writes_private_step_log_and_names_digest_only(self) -> None:
        code, summary, out = self.dry_run("--capture-device", "SECRET-CAP-ID")
        self.assertEqual(code, 0)
        self.assertEqual(summary["mode"], "dry-run")
        self.assertEqual(summary["clip"]["expect"], "b1-card-handover-zh-hans")
        self.assertNotIn("SECRET-CAP-ID", json.dumps(summary))
        self.assertTrue(summary["device_digest"].startswith("sha256:"))
        self.assertEqual(out.stat().st_mode & 0o777, 0o700)
        events_path = out / "events.jsonl"
        self.assertEqual(events_path.stat().st_mode & 0o777, 0o600)
        self.assertNotIn("SECRET-CAP-ID", events_path.read_text(encoding="utf-8"))
        steps = ear_clock.read_jsonl(events_path)
        self.assertEqual(len(steps), summary["steps"])
        stop_step = next(s for s in steps if s["step"] == "recorder-stop")
        stop_digest = json.loads(stop_step["reply"])["audio_sha256"]
        capture = [
            {
                "kind": "start",
                "audio_first_pts_ns": steps[0]["t_push_start_mono_ns"],
                "sample_rate": 1,
                "run_id": summary["run_id"],
            },
            {
                "kind": "end",
                "host_ns": steps[-1]["t_reply_mono_ns"],
                "ok": True,
                "reason": "stop",
                "incomplete": False,
                "run_id": summary["run_id"],
                "audio_sha256": stop_digest,
            },
        ]
        window = ear_clock.window_for(
            steps, capture, summary["clip"]["first"], summary["clip"]["through"]
        )
        self.assertGreater(window.end_ns - window.start_ns, 30 * 10**9)
        self.assertEqual(summary["clip"]["step"], window.step)

    def test_existing_out_directory_is_refused_without_touching_mode(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            existing = Path(scratch) / "existing"
            existing.mkdir(mode=0o755)
            existing.chmod(0o755)
            with contextlib.redirect_stderr(io.StringIO()):
                code = drive_b1.main(
                    ["--language", "en", "--guest", "ear-guest", "--out", str(existing)]
                )
            self.assertEqual(code, 2)
            self.assertEqual(existing.stat().st_mode & 0o777, 0o755)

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
            [
                "--language",
                "en",
                "--guest",
                "ok",
                "--out",
                "/nonexistent",
                "--execute",
                "--recorder-socket",
                "/s",
                "--recorder-dir",
                "/d",
            ],
        ):
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as caught:
                drive_b1.parse_arguments(argv)
            self.assertEqual(caught.exception.code, 2)


if __name__ == "__main__":
    unittest.main()
