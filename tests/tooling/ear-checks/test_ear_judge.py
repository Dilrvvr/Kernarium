#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The judge hands an anonymous re-encoded PCM clip and one neutral question to a backend."""

from __future__ import annotations

import ast
import contextlib
import io
import json
import os
import shlex
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
TOOLS = HERE.parents[2] / "tools" / "ear-checks"
sys.path.insert(0, str(TOOLS))
import ear_audio  # noqa: E402
import ear_compare  # noqa: E402
import ear_judge  # noqa: E402

FAKE = HERE / "fake_appserver.py"


def fake_command(mode: str) -> str:
    return shlex.join([sys.executable, "-B", str(FAKE), mode])


def run_judge(clip: Path, mode: str, *extra: str, timeout: str = "20") -> tuple[int, dict, str]:
    out, err = io.StringIO(), io.StringIO()
    argv = [
        "--clip", str(clip),
        "--backend", "appserver",
        "--appserver-command", fake_command(mode),
        "--timeout", timeout,
        *extra,
    ]  # fmt: skip
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        code = ear_judge.main(argv)
    return code, json.loads(out.getvalue()) if out.getvalue().strip() else {}, err.getvalue()


class JudgeBase(unittest.TestCase):
    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.scratch = Path(scratch.name)
        self.clip = self.scratch / "sample-0badc0de.wav"
        ear_audio.write_wav(self.clip, ear_audio.silence(1, 16000))


class BlindnessTests(unittest.TestCase):
    def test_the_question_holds_no_expectation(self) -> None:
        for expectation in ear_compare.EXPECTATIONS.values():
            for stage in expectation.get("stages", []):
                for utterance in stage["utterances"]:
                    for phrase in utterance["any_of"]:
                        self.assertNotIn(phrase.casefold(), ear_judge.PROMPT.casefold())

    def test_the_judge_imports_neither_the_comparator_nor_the_audio_helpers(self) -> None:
        tree = ast.parse((TOOLS / "ear_judge.py").read_text(encoding="utf-8"))
        imported = set()
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                imported.update(alias.name.split(".")[0] for alias in node.names)
            elif isinstance(node, ast.ImportFrom) and node.module:
                imported.add(node.module.split(".")[0])
        self.assertFalse(
            imported & {"ear_compare", "ear_audio", "ear_controls", "ear_clock"}, imported
        )


class ShapeTests(unittest.TestCase):
    GOOD = {
        "has_speech": True,
        "utterances": [
            {
                "start_s": 0,
                "end_s": 1,
                "language": "en",
                "speaker_id": "S1",
                "verbatim_transcript": "hi",
                "intelligibility": "clear",
            }
        ],
        "overlaps": [],
        "overlap_count": 0,
        "notes": "",
    }

    def test_a_good_answer_is_normalized_without_problems(self) -> None:
        answer, problems = ear_judge.validate(self.GOOD, clip_seconds=2.0)
        self.assertEqual(problems, [])
        self.assertTrue(answer["has_speech"])
        self.assertEqual(answer["utterances"][0]["verbatim_transcript"], "hi")

    def test_each_wrong_shape_is_named(self) -> None:
        cases = {
            "has_speech": {**self.GOOD, "has_speech": "yes"},
            "utterances is not a list": {**self.GOOD, "utterances": "none"},
            "language": {
                **self.GOOD,
                "utterances": [{**self.GOOD["utterances"][0], "language": ""}],
            },
            "verbatim_transcript": {
                **self.GOOD,
                "utterances": [{**self.GOOD["utterances"][0], "verbatim_transcript": 3}],
            },
            "intelligibility": {
                **self.GOOD,
                "utterances": [{**self.GOOD["utterances"][0], "intelligibility": "loud"}],
            },
            "overlap_count": {**self.GOOD, "overlap_count": -1},
            "disagrees": {
                **self.GOOD,
                "overlaps": [{"start_s": 0.1, "end_s": 0.3}],
                "overlap_count": 0,
            },
            "overlaps is missing": {
                k: v for k, v in self.GOOD.items() if k not in ("overlaps", "overlap_count")
            },
            "start_s": {
                **self.GOOD,
                "utterances": [{**self.GOOD["utterances"][0], "start_s": "0"}],
            },
            "finite non-negative": {
                **self.GOOD,
                "utterances": [
                    {**self.GOOD["utterances"][0], "start_s": float("nan"), "end_s": 1.0}
                ],
            },
            "end_s is not a finite": {
                **self.GOOD,
                "utterances": [
                    {**self.GOOD["utterances"][0], "start_s": 0.0, "end_s": float("inf")}
                ],
            },
            "before start_s": {
                **self.GOOD,
                "utterances": [{**self.GOOD["utterances"][0], "start_s": 0.8, "end_s": 0.2}],
            },
        }
        for wanted, answer in cases.items():
            _, problems = ear_judge.validate(answer)
            self.assertTrue(any(wanted in item for item in problems), (wanted, problems))
        self.assertEqual(ear_judge.validate([])[1], ["the answer is not a JSON object"])

    def test_times_exceeding_clip_duration_are_flagged(self) -> None:
        late = {
            **self.GOOD,
            "utterances": [{**self.GOOD["utterances"][0], "start_s": 0.0, "end_s": 20.0}],
        }
        _, problems = ear_judge.validate(late, clip_seconds=2.0)
        self.assertTrue(any("exceeds clip duration" in p for p in problems), problems)

    def test_json_is_found_inside_a_fence_or_a_sentence(self) -> None:
        self.assertEqual(ear_judge.extract_json('```json\n{"a": 1}\n```'), {"a": 1})
        self.assertEqual(ear_judge.extract_json('Here: {"a": {"b": 2}} done'), {"a": {"b": 2}})
        with self.assertRaises(ValueError):
            ear_judge.extract_json("no object here")


class EnvironmentTests(unittest.TestCase):
    def test_only_the_listed_names_pass_and_no_credential_among_them(self) -> None:
        source = {
            "PATH": "/bin",
            "HOME": "/h",
            "OPENAI_API_KEY": "x",
            "GEMINI_TOKEN": "y",
            "LANG": "C",
        }
        allowed = ear_judge.allowed_environment(source)
        self.assertEqual(allowed, {"PATH": "/bin", "HOME": "/h", "LANG": "C"})
        for name in ear_judge.ENVIRONMENT_ALLOW:
            self.assertNotRegex(name, r"KEY|TOKEN|SECRET|PASSWORD|AUTH")


class AppServerBackendTests(JudgeBase):
    def _with_list_label(self, marker: bytes = b"test label only\0") -> Path:
        raw = self.clip.read_bytes()
        data = b"INFOINAM" + struct.pack("<I", len(marker)) + marker
        listed = raw + b"LIST" + struct.pack("<I", len(data)) + data
        target = self.scratch / "labeled.wav"
        target.write_bytes(listed[:4] + struct.pack("<I", len(listed) - 8) + listed[8:])
        return target

    def test_the_clip_is_handed_as_one_local_audio_item_under_an_anonymous_name(self) -> None:
        code, judgement, _ = run_judge(self.clip, "ok", "--run-id", "r1", "--step", "s1")
        self.assertEqual(code, 0)
        notes = json.loads(judgement["notes"])
        self.assertEqual(notes["audio_items"], 1)
        self.assertEqual(notes["clip_name"], "clip.wav")
        self.assertEqual(notes["clip_bytes"], self.clip.stat().st_size)
        self.assertTrue(notes["cwd_is_clip_dir"])
        self.assertEqual(notes["cwd_files"], ["clip.wav"])
        self.assertFalse(notes["prompt_mentions_expectation"])
        self.assertEqual(judgement["meta"]["backend"], "appserver")
        self.assertEqual(judgement["meta"]["tool_calls"], 0)
        self.assertEqual(judgement["meta"]["clip_sha256"], ear_audio.sha256_file(self.clip))
        self.assertEqual(judgement["meta"]["run_id"], "r1")
        self.assertEqual(judgement["meta"]["step"], "s1")

    def test_list_metadata_label_is_stripped_before_appserver_and_command(self) -> None:
        marker = b"test label only\0"
        labeled = self._with_list_label(marker)
        out = self.scratch / "sanitized.wav"
        ear_judge.reencode_anonymous_pcm_wav(labeled, out)
        self.assertNotIn(marker, out.read_bytes())
        self.assertEqual(out.stat().st_mode & 0o777, 0o600)
        # Command backend receives the sanitized anonymous clip too.
        script = self.scratch / "check_wrapper.py"
        answer = json.dumps(ShapeTests.GOOD)
        script.write_text(
            f"import pathlib, sys\n"
            f"p = pathlib.Path(sys.argv[1])\n"
            f"assert p.name == 'clip.wav'\n"
            f"assert {marker!r} not in p.read_bytes()\n"
            f"print({answer!r})\n"
        )
        command = shlex.join([sys.executable, "-B", str(script), "{clip}"])
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            code = ear_judge.main(
                ["--clip", str(labeled), "--backend", "command", "--command", command]
            )
        self.assertEqual(code, 0)

    def test_missing_appserver_executable_returns_exit_backend(self) -> None:
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = ear_judge.main(
                [
                    "--clip",
                    str(self.clip),
                    "--backend",
                    "appserver",
                    "--appserver-command",
                    str(self.scratch / "no-such-binary"),
                ]
            )
        self.assertEqual(code, ear_judge.EXIT_BACKEND)
        self.assertIn("cannot start appserver", err.getvalue())

    def test_no_credential_reaches_the_server(self) -> None:
        with mock.patch.dict(os.environ, {"OPENAI_API_KEY": "not-a-key", "SOME_TOKEN": "x"}):
            code, judgement, _ = run_judge(self.clip, "ok")
        self.assertEqual(code, 0)
        self.assertEqual(json.loads(judgement["notes"])["secret_names"], [])

    def test_a_request_from_the_server_is_refused(self) -> None:
        code, judgement, _ = run_judge(self.clip, "approval")
        self.assertEqual(code, 0)
        self.assertEqual(judgement["notes"], "approval refused")
        self.assertEqual(judgement["meta"]["requests_refused"], 1)

    def test_a_tool_call_discards_the_answer(self) -> None:
        code, judgement, err = run_judge(self.clip, "tool")
        self.assertEqual(code, ear_judge.EXIT_BACKEND)
        self.assertEqual(judgement, {})
        self.assertIn("tool", err)

    def test_an_answer_in_a_fence_is_accepted(self) -> None:
        code, judgement, _ = run_judge(self.clip, "fence")
        self.assertEqual(code, 0)
        self.assertEqual(judgement["utterances"][0]["verbatim_transcript"], "hello")

    def test_a_failed_turn_is_a_backend_failure(self) -> None:
        code, _, err = run_judge(self.clip, "failed")
        self.assertEqual(code, ear_judge.EXIT_BACKEND)
        self.assertIn("failed", err)

    def test_a_server_that_dies_is_a_backend_failure(self) -> None:
        code, _, err = run_judge(self.clip, "crash")
        self.assertEqual(code, ear_judge.EXIT_BACKEND)
        self.assertIn("closed", err)

    def test_a_server_that_never_answers_ends_at_the_deadline(self) -> None:
        code, _, err = run_judge(self.clip, "silent", timeout="2")
        self.assertEqual(code, ear_judge.EXIT_BACKEND)
        self.assertIn("deadline", err)

    def test_an_answer_that_is_not_json_is_a_shape_failure(self) -> None:
        code, _, _ = run_judge(self.clip, "bad-json")
        self.assertEqual(code, ear_judge.EXIT_SHAPE)

    def test_an_unknown_option_is_refused(self) -> None:
        code, _, err = run_judge(self.clip, "ok", "--config", "colour=red")
        self.assertEqual(code, ear_judge.EXIT_BACKEND)
        self.assertIn("colour", err)


class CommandBackendTests(JudgeBase):
    def test_a_wrapper_gets_the_clip_path_and_its_stdout_is_the_answer(self) -> None:
        answer = json.dumps(ShapeTests.GOOD)
        script = self.scratch / "wrapper.py"
        script.write_text(
            f"import sys\nassert sys.argv[1].endswith('clip.wav')\nprint({answer!r})\n"
        )
        command = shlex.join([sys.executable, "-B", str(script), "{clip}"])
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = ear_judge.main(
                ["--clip", str(self.clip), "--backend", "command", "--command", command]
            )
        self.assertEqual(code, 0)
        parsed = json.loads(out.getvalue())
        self.assertEqual(parsed["meta"]["backend"], "command")
        self.assertEqual(parsed["meta"]["clip_sha256"], ear_audio.sha256_file(self.clip))

    def test_a_missing_clip_is_a_usage_error(self) -> None:
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            code = ear_judge.main(
                ["--clip", str(self.scratch / "none.wav"), "--backend", "command", "--command", "x"]
            )
        self.assertEqual(code, ear_judge.EXIT_USAGE)


if __name__ == "__main__":
    unittest.main()
