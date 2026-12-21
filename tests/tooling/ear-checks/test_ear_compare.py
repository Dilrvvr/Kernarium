#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The comparator passes bound, valid answers matching rules and fails everything else."""

from __future__ import annotations

import array
import contextlib
import io
import json
import math
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[3] / "tools" / "ear-checks"
sys.path.insert(0, str(TOOLS))
import ear_audio  # noqa: E402
import ear_compare  # noqa: E402

CONTROL = ear_compare.EXPECTATIONS["control-english-chinese"]
B1_ZH = ear_compare.EXPECTATIONS["b1-card-handover-zh-hans"]
B1_EN = ear_compare.EXPECTATIONS["b1-card-handover-en"]


def heard(
    *items: tuple[str, str],
    overlaps: int = 0,
    overlap_items: list[dict] | None = None,
    speech: bool = True,
    meta: dict | None = None,
) -> dict:
    answer: dict = {
        "has_speech": speech,
        "utterances": [{"language": lang, "verbatim_transcript": text} for lang, text in items],
        "overlaps": (
            overlap_items
            if overlap_items is not None
            else [{"start_s": float(i), "end_s": float(i) + 0.5} for i in range(overlaps)]
        ),
        "overlap_count": overlaps,
    }
    if meta is not None:
        answer["meta"] = meta
    return answer


def loud_tone(seconds: float = 1.0, rate: int = 16000) -> ear_audio.Audio:
    return ear_audio.Audio(
        rate,
        array.array(
            "d",
            (0.3 * math.sin(2 * math.pi * 300 * n / rate) for n in range(round(seconds * rate))),
        ),
    )


class NormalizeTests(unittest.TestCase):
    def test_case_punctuation_width_and_spacing_do_not_matter(self) -> None:
        self.assertEqual(ear_compare.normalize("Turn on TalkBack?"), "turnontalkback")
        self.assertEqual(ear_compare.normalize("要开启 TalkBack 吗？"), "要开启talkback吗")
        self.assertEqual(ear_compare.normalize("ＴａｌｋＢａｃｋ"), "talkback")

    def test_language_tags_match_on_the_primary_subtag_and_the_script(self) -> None:
        match = ear_compare.language_matches
        self.assertTrue(match("zh", "zh-Hans"))
        self.assertTrue(match("zh", "cmn-Hans"))
        self.assertTrue(match("zh-Hans", "zh_CN"))
        self.assertTrue(match("en", "en-US"))
        self.assertFalse(match("zh", "en"))
        self.assertFalse(match("zh-Hans", "zh-Hant"))
        self.assertFalse(match("en", ""))


class ControlCaseTests(unittest.TestCase):
    def failures(self, answer: dict) -> list[str]:
        return ear_compare.judge_answer(CONTROL, answer)

    def test_the_good_pair_passes(self) -> None:
        self.assertEqual(self.failures(heard(("en", "English"), ("zh-Hans", "英语"))), [])
        self.assertEqual(self.failures(heard(("en-US", "English."), ("zh-Hant", "英語"))), [])

    def test_the_reversed_pair_fails_on_order(self) -> None:
        failures = self.failures(heard(("zh-Hans", "英语"), ("en", "English")))
        self.assertTrue(any("missing" in item for item in failures), failures)

    def test_the_wrong_language_fails(self) -> None:
        failures = self.failures(heard(("en", "English"), ("en", "Chinese letter")))
        self.assertTrue(any("zh" in item for item in failures), failures)

    def test_the_right_words_in_the_wrong_language_tag_fail(self) -> None:
        self.assertTrue(self.failures(heard(("en", "English"), ("en", "英语"))))

    def test_the_overlap_fails_on_count_and_on_overlap(self) -> None:
        answer = heard(
            ("en", "English"),
            ("zh-Hans", "英语"),
            ("zh-Hans", "英语"),
            ("en", "English"),
            overlaps=3,
        )
        failures = self.failures(answer)
        self.assertTrue(any("utterances heard" in item for item in failures), failures)
        self.assertTrue(any("overlaps heard" in item for item in failures), failures)

    def test_one_overlap_alone_fails(self) -> None:
        failures = self.failures(heard(("en", "English"), ("zh-Hans", "英语"), overlaps=1))
        self.assertEqual(len(failures), 1)
        self.assertIn("overlap", failures[0])

    def test_contradictory_overlap_list_fails(self) -> None:
        answer = heard(
            ("en", "English"),
            ("zh-Hans", "英语"),
            overlaps=0,
            overlap_items=[{"start_s": 0.5, "end_s": 0.7}],
        )
        failures = self.failures(answer)
        self.assertTrue(any("disagrees" in item for item in failures), failures)

    def test_a_third_utterance_fails(self) -> None:
        answer = heard(("en", "English"), ("zh-Hans", "英语"), ("en", "hello"))
        self.assertTrue(self.failures(answer))

    def test_no_speech_fails(self) -> None:
        failures = self.failures(heard(speech=False))
        self.assertIn("the judge heard no speech", failures)

    def test_tool_assisted_or_incomplete_turn_is_rejected(self) -> None:
        with_tools = heard(
            ("en", "English"),
            ("zh-Hans", "英语"),
            meta={"backend": "appserver", "turn_status": "completed", "tool_calls": 1},
        )
        self.assertTrue(any("tool" in item for item in self.failures(with_tools)))
        incomplete = heard(
            ("en", "English"),
            ("zh-Hans", "英语"),
            meta={"backend": "appserver", "turn_status": "failed", "tool_calls": 0},
        )
        self.assertTrue(any("did not complete" in item for item in self.failures(incomplete)))


class CaptureGateAndBindingTests(unittest.TestCase):
    def clip(self, scratch: str, audio: ear_audio.Audio, name: str = "clip.wav") -> Path:
        path = Path(scratch) / name
        ear_audio.write_wav(path, audio)
        return path

    def test_silent_empty_and_too_short_clips_fail(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            for audio, status in (
                (ear_audio.silence(5, 16000), "CAPTURE_SILENT"),
                (ear_audio.silence(0, 16000), "CAPTURE_EMPTY"),
                (loud_tone(0.05), "CAPTURE_TOO_SHORT"),
            ):
                path = self.clip(scratch, audio, f"{status}.wav")
                verdict = ear_compare.compare(
                    CONTROL,
                    heard(("en", "English"), ("zh-Hans", "英语")),
                    path,
                )
                self.assertEqual(
                    verdict["verdict"],
                    "not_judged" if verdict["verdict"] == "not_judged" else "fail",
                )
                self.assertEqual(verdict["gate"]["status"], status)
                self.assertNotEqual(verdict["verdict"], "pass")

    def test_bound_answer_passes_and_mismatched_clip_run_or_step_is_not_judged(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            clip = self.clip(scratch, loud_tone())
            other = self.clip(scratch, loud_tone(1.2), "other.wav")
            sha = ear_audio.sha256_file(clip)
            good_meta = {
                "backend": "appserver",
                "turn_status": "completed",
                "tool_calls": 0,
                "clip_sha256": sha,
                "run_id": "run-1",
                "step": "s1",
            }
            good = heard(("en", "English"), ("zh-Hans", "英语"), meta=good_meta)
            ok = ear_compare.compare(
                CONTROL, good, clip, expected_run_id="run-1", expected_step="s1"
            )
            self.assertEqual(ok["verdict"], "pass")
            # Different clip -> not_judged.
            wrong_clip = ear_compare.compare(
                CONTROL, good, other, expected_run_id="run-1", expected_step="s1"
            )
            self.assertEqual(wrong_clip["verdict"], "not_judged")
            # Wrong run_id -> not_judged.
            wrong_run = ear_compare.compare(
                CONTROL, good, clip, expected_run_id="run-2", expected_step="s1"
            )
            self.assertEqual(wrong_run["verdict"], "not_judged")
            # Wrong step -> not_judged.
            wrong_step = ear_compare.compare(
                CONTROL, good, clip, expected_run_id="run-1", expected_step="s2"
            )
            self.assertEqual(wrong_step["verdict"], "not_judged")
            # Missing meta -> not_judged.
            no_meta = ear_compare.compare(
                CONTROL,
                heard(("en", "English"), ("zh-Hans", "英语")),
                clip,
                expected_run_id="run-1",
                expected_step="s1",
            )
            self.assertEqual(no_meta["verdict"], "not_judged")
            # Missing answer on audible clip -> not_judged.
            no_answer = ear_compare.compare(
                CONTROL, None, clip, expected_run_id="run-1", expected_step="s1"
            )
            self.assertEqual(no_answer["verdict"], "not_judged")
            # Tool-assisted answer -> not_judged.
            tool_answer = heard(
                ("en", "English"),
                ("zh-Hans", "英语"),
                meta={**good_meta, "tool_calls": 1},
            )
            self.assertEqual(
                ear_compare.compare(
                    CONTROL, tool_answer, clip, expected_run_id="run-1", expected_step="s1"
                )["verdict"],
                "not_judged",
            )


class CardHandOverTests(unittest.TestCase):
    CARD = ("zh-Hans", "要开启 TalkBack 吗？")
    VOICEOVER = ("zh-Hans", "Android 的屏幕阅读器已开启。")
    TALKBACK = ("zh-Hans", "TalkBack 已开启")

    def test_the_card_then_both_notices_pass_in_either_notice_order(self) -> None:
        for notices in ((self.VOICEOVER, self.TALKBACK), (self.TALKBACK, self.VOICEOVER)):
            self.assertEqual(ear_compare.judge_answer(B1_ZH, heard(self.CARD, *notices)), [])

    def test_an_extra_utterance_between_them_is_allowed(self) -> None:
        answer = heard(self.CARD, ("zh-Hans", "开启，按钮"), self.VOICEOVER, self.TALKBACK)
        self.assertEqual(ear_compare.judge_answer(B1_ZH, answer), [])

    def test_the_notices_before_the_card_fail(self) -> None:
        answer = heard(self.VOICEOVER, self.TALKBACK, self.CARD)
        self.assertTrue(ear_compare.judge_answer(B1_ZH, answer))

    def test_a_missing_notice_fails_in_chinese_and_english(self) -> None:
        # Chinese omissions.
        self.assertTrue(ear_compare.judge_answer(B1_ZH, heard(self.CARD, self.VOICEOVER)))
        self.assertTrue(ear_compare.judge_answer(B1_ZH, heard(self.CARD, self.TALKBACK)))
        # R12: BOTH English omissions explicitly asserted.
        en_card = ("en", "Turn on TalkBack?")
        en_sr = ("en", "Screen reader is on.")
        en_tb = ("en", "TalkBack is on.")
        self.assertTrue(ear_compare.judge_answer(B1_EN, heard(en_card, en_sr)))
        self.assertTrue(ear_compare.judge_answer(B1_EN, heard(en_card, en_tb)))

    def test_negative_phrases_fail_and_talkback_is_on_passes(self) -> None:
        # R7: negative/contradictory sentences must fail.
        negatives = heard(
            ("en", "Do not turn on TalkBack"),
            ("en", "No screen reader is on"),
            ("en", "Never turn TalkBack on"),
        )
        failures = ear_compare.judge_answer(B1_EN, negatives)
        self.assertEqual(len(failures), 3, failures)
        zh_negatives = heard(
            ("zh-Hans", "不要开启 TalkBack"),
            ("zh-Hans", "屏幕阅读器已关闭"),
            ("zh-Hans", "TalkBack 已关闭"),
        )
        self.assertEqual(len(ear_compare.judge_answer(B1_ZH, zh_negatives)), 3)
        # R7: documented complete affirmative phrase passes.
        english_full = heard(
            ("en", "Turn on TalkBack?"),
            ("en", "Screen reader is on"),
            ("en", "TalkBack is on"),
        )
        self.assertEqual(ear_compare.judge_answer(B1_EN, english_full), [])

    def test_talking_over_each_other_fails(self) -> None:
        answer = heard(self.CARD, self.VOICEOVER, self.TALKBACK, overlaps=1)
        self.assertTrue(ear_compare.judge_answer(B1_ZH, answer))

    def test_the_english_card_passes_and_the_chinese_one_does_not(self) -> None:
        english = heard(
            ("en", "Turn on TalkBack?"),
            ("en", "Android's screen reader is on."),
            ("en", "TalkBack on"),
        )
        self.assertEqual(ear_compare.judge_answer(B1_EN, english), [])
        self.assertTrue(ear_compare.judge_answer(B1_ZH, english))


class CommandLineTests(unittest.TestCase):
    def run_main(self, *args: str) -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = ear_compare.main(list(args))
        return code, out.getvalue()

    def test_transcript_only_is_separate_from_step_mode(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            good = Path(scratch) / "good.json"
            bad = Path(scratch) / "bad.json"
            good.write_text(json.dumps(heard(("en", "English"), ("zh-Hans", "英语"))))
            bad.write_text(json.dumps(heard(("zh-Hans", "英语"), ("en", "English"))))
            # Without --clip/--run-id/--step, step mode refuses to pass!
            code, out = self.run_main(
                "--expect", "control-english-chinese", "--judgement", str(good)
            )
            self.assertEqual((code, json.loads(out)["verdict"]), (1, "not_judged"))
            # With --transcript-only, it explicitly labels mode.
            code, out = self.run_main(
                "--expect",
                "control-english-chinese",
                "--judgement",
                str(good),
                "--transcript-only",
            )
            rec = json.loads(out)
            self.assertEqual((code, rec["verdict"], rec["mode"]), (0, "pass", "transcript-only"))
            code, out = self.run_main(
                "--expect",
                "control-english-chinese",
                "--judgement",
                str(bad),
                "--transcript-only",
            )
            self.assertEqual((code, json.loads(out)["verdict"]), (1, "fail"))

    def test_out_file_is_invalidated_on_failure_and_written_0600(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            out_file = Path(scratch) / "verdict.json"
            out_file.write_text('{"verdict": "pass"}')
            good = Path(scratch) / "good.json"
            good.write_text(json.dumps(heard(("en", "English"), ("zh-Hans", "英语"))))
            code, _ = self.run_main(
                "--expect",
                "control-english-chinese",
                "--judgement",
                str(good),
                "--out",
                str(out_file),
            )
            self.assertEqual(code, 1)
            self.assertEqual(json.loads(out_file.read_text())["verdict"], "not_judged")
            self.assertEqual(out_file.stat().st_mode & 0o777, 0o600)

    def test_the_list_prints_every_expectation(self) -> None:
        code, out = self.run_main("--list")
        self.assertEqual(code, 0)
        self.assertEqual(set(json.loads(out)), set(ear_compare.EXPECTATIONS))


if __name__ == "__main__":
    unittest.main()
