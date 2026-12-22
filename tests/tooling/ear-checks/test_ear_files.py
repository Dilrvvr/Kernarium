#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The one rule for files and the one clock for limits (`ear_files.py`).

Every tool that writes is run against folders and files that already exist: the
whole tree stays byte for byte as it was. No device, model or recorder.
"""

from __future__ import annotations

import ast
import contextlib
import hashlib
import io
import json
import os
import shlex
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

TOOLS = Path(__file__).resolve().parents[3] / "tools/ear-checks"
sys.path.insert(0, str(TOOLS))

import drive_b1  # noqa: E402
import ear_audio  # noqa: E402
import ear_clock  # noqa: E402
import ear_compare  # noqa: E402
import ear_controls  # noqa: E402
import ear_driver  # noqa: E402
import ear_files  # noqa: E402
import ear_judge  # noqa: E402
import test_ear_clock  # noqa: E402

# Every name one of the tools gives a file it makes.
OWN_NAMES = (
    "clip.wav",
    "clip.slice.json",
    "verdict.json",
    "judgement.json",
    "raw.txt",
    "events.jsonl",
    "manifest.json",
)


def tree(root: Path) -> dict[str, tuple[int, str]]:
    """Every entry's mode and content digest: a difference prints short."""
    return {
        str(path.relative_to(root)): (
            path.lstat().st_mode,
            hashlib.sha256(path.read_bytes()).hexdigest() if path.is_file() else "",
        )
        for path in sorted(root.rglob("*"))
    }


class RunFolderTests(unittest.TestCase):
    def test_it_makes_a_private_folder_and_files_and_refuses_what_exists(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            folder = ear_files.RunFolder(Path(scratch) / "run")
            folder.write("a.txt", "one")
            self.assertEqual(folder.path.stat().st_mode & 0o777, 0o700)
            self.assertEqual((folder.path / "a.txt").stat().st_mode & 0o777, 0o600)
            with self.assertRaises(FileExistsError):
                folder.write("a.txt", "two")
            for name in ("../a.txt", "sub/a.txt", "..", ""):
                with self.assertRaises(ValueError):
                    folder.create(name)
            target = Path(scratch) / "elsewhere"
            target.write_text("kept")
            (folder.path / "link").symlink_to(target)
            with self.assertRaises(FileExistsError):
                folder.write("link", "over")
            (Path(scratch) / "dangling").symlink_to(Path(scratch) / "not-there")
            for taken in ("run", "elsewhere", "dangling"):
                with self.assertRaises(FileExistsError):
                    ear_files.RunFolder(Path(scratch) / taken)
            self.assertEqual((folder.path / "a.txt").read_text(), "one")
            self.assertEqual(target.read_text(), "kept")
            self.assertFalse((Path(scratch) / "not-there").exists())

    def test_it_writes_through_the_folder_it_made_not_through_its_name(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            folder = ear_files.RunFolder(Path(scratch) / "run")
            folder.path.rename(Path(scratch) / "moved")
            (Path(scratch) / "run").mkdir()
            folder.write("a.txt", "one")
            self.assertEqual((Path(scratch) / "moved/a.txt").read_text(), "one")
            self.assertEqual(list((Path(scratch) / "run").iterdir()), [])


class NoToolTouchesWhatItDidNotMakeTests(unittest.TestCase):
    def test_occupied_and_aliased_destinations_stay_as_they_were(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            runs = test_ear_clock.CommandLineTests("run")
            capture, events, audio, _ = runs._write_run(root, test_ear_clock.a_recording())
            taken = root / "taken"
            taken.mkdir(mode=0o755)
            for name in OWN_NAMES:
                (taken / name).write_text(f"an earlier {name}\n")
            wrapper = shlex.join([sys.executable, "-B", "-c", "raise SystemExit(9)"])
            before = tree(root)

            def tools(out: Path) -> dict:
                sliced = [
                    "slice", "--capture", str(capture), "--events", str(events),
                    "--audio", str(audio), "--step", "launch", "--out", str(out),
                ]  # fmt: skip
                compared = [
                    "--expect", "control-english-chinese", "--control", "--run-id", "r",
                    "--step", "s", "--clip", str(audio), "--out", str(out),
                ]  # fmt: skip
                judged = ["--clip", str(audio), "--backend", "command", "--command", wrapper]
                driven = ["--language", "en", "--guest", "ear-guest", "--out", str(out)]
                return {
                    "slice": lambda: ear_clock.main(sliced),
                    "compare": lambda: ear_compare.main(compared),
                    "judge": lambda: ear_judge.main([*judged, "--out", str(out)]),
                    "drive": lambda: drive_b1.main(driven),
                    "controls": lambda: ear_controls.write_controls(out, {}),
                }

            for out in (taken, audio, events, capture, root):
                for name, run in tools(out).items():
                    with self.subTest(tool=name, out=out.name):
                        output = io.StringIO()
                        with (
                            contextlib.redirect_stdout(output),
                            contextlib.redirect_stderr(output),
                        ):
                            if name == "controls":
                                with self.assertRaises(FileExistsError):
                                    run()
                            else:
                                self.assertEqual(run(), 2, output.getvalue())
                        self.assertEqual(tree(root), before)

    def test_only_ear_files_creates_and_nothing_removes(self) -> None:
        changes = {
            "chmod", "fchmod", "link", "makedirs", "mkdir", "mknod", "remove", "rename",
            "renames", "rmdir", "rmtree", "symlink", "touch", "truncate", "unlink",
            "write_bytes", "write_text",
        }  # fmt: skip
        found = []
        for source in sorted(TOOLS.glob("*.py")):
            if source.name == "ear_files.py":
                continue
            for node in ast.walk(ast.parse(source.read_text(encoding="utf-8"))):
                if not isinstance(node, ast.Call):
                    continue
                function = node.func
                name = getattr(function, "attr", getattr(function, "id", ""))
                owner = getattr(getattr(function, "value", None), "id", "")
                modes = [
                    arg.value
                    for arg in [*node.args, *(k.value for k in node.keywords if k.arg == "mode")]
                    if isinstance(arg, ast.Constant)
                    and isinstance(arg.value, str)
                    and arg.value[:1] in ("w", "a", "x", "r")
                    and len(arg.value) <= 3
                ]
                writes = name == "open" and any(m[0] != "r" or "+" in m for m in modes)
                in_memory = owner == "wave" and getattr(node.args[0], "id", "") == "buffer"
                if (
                    name in changes
                    or (owner == "os" and name == "open")
                    or (writes and not in_memory)
                ):
                    found.append(f"{source.name}:{node.lineno} {name}")
        self.assertEqual(found, [])


class LimitClockTests(unittest.TestCase):
    def test_limits_are_measured_on_the_clock_that_counts_sleep(self) -> None:
        # A test cannot make the Mac sleep: pin the clock the SDK documents as counting it.
        with mock.patch.object(time, "clock_gettime_ns", return_value=7) as read:
            self.assertEqual(ear_files.limit_ns(), 7)
        read.assert_called_once_with(time.CLOCK_MONOTONIC_RAW)

    def test_a_reply_after_a_sleep_past_the_limit_is_refused(self) -> None:
        hour = 3600 * 10**9
        done = mock.Mock(returncode=0, stdout="{}", stderr="")
        with (
            mock.patch("subprocess.run", return_value=done),
            mock.patch.object(ear_files, "limit_ns", side_effect=[0, hour]),
        ):
            reply = ear_driver.KitTransport().push(ear_driver.kit_step("p", "ping"))
        self.assertFalse(reply.ok, reply)
        with tempfile.TemporaryDirectory() as scratch:
            clip = Path(scratch) / "clip.wav"
            clip.write_bytes(ear_audio.wav_bytes(ear_audio.silence(1, 16000)))
            with (
                mock.patch("subprocess.run", return_value=done),
                mock.patch.object(ear_files, "limit_ns", side_effect=[0, hour]),
                self.assertRaisesRegex(ear_judge.BackendError, "after its limit"),
            ):
                ear_judge.ask_command(["wrapper", "{clip}"], clip, 300.0)

    def test_the_judges_deadline_passes_while_the_mac_sleeps(self) -> None:
        session = ear_judge.RpcSession.__new__(ear_judge.RpcSession)
        session._lines = mock.Mock()
        session._lines.get.return_value = {"method": "turn/completed"}
        with mock.patch.object(ear_files, "limit_ns", side_effect=[0, 10**12]):
            with self.assertRaisesRegex(ear_judge.BackendError, "deadline"):
                session._next_message(10**9, "the turn")

    def test_the_slice_record_on_stdout_matches_the_one_written(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            runs = test_ear_clock.CommandLineTests("run")
            capture, events, audio, _ = runs._write_run(root, test_ear_clock.a_recording())
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                code = ear_clock.main(
                    ["slice", "--capture", str(capture), "--events", str(events),
                     "--audio", str(audio), "--step", "launch", "--out", str(root / "cut")]
                )  # fmt: skip
            self.assertEqual(code, 0)
            record = json.loads((root / "cut/clip.slice.json").read_text(encoding="utf-8"))
            self.assertEqual(record, json.loads(out.getvalue()))
            self.assertEqual(sorted(os.listdir(root / "cut")), ["clip.slice.json", "clip.wav"])


if __name__ == "__main__":
    unittest.main()
