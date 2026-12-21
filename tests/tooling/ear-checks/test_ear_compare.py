#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The comparator passes the right words in the right order and fails everything else.

The judge never sees the expectation; this file is where it is applied. The
five control cases are the calibration of the whole pipeline: the good one
passes and each bad one fails for its own reason.
"""

from __future__ import annotations

import contextlib
import io
import json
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


def heard(*items: tuple[str, str], overlaps: int = 0, speech: bool = True) -> dict:
    return {
        "has_speech": speech,
        "utterances": [{"language": lang, "verbatim_transcript": text} for lang, text in items],
        "overlap_count": overlaps,
    }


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

    def test_a_third_utterance_fails(self) -> None:
        answer = heard(("en", "English"), ("zh-Hans", "英语"), ("en", "hello"))
        self.assertTrue(self.failures(answer))

    def test_no_speech_fails(self) -> None:
        failures = self.failures(heard(speech=False))
        self.assertIn("the judge heard no speech", failures)


class CaptureGateTests(unittest.TestCase):
    def clip(self, scratch: str, audio: ear_audio.Audio) -> Path:
        path = Path(scratch) / "clip.wav"
        ear_audio.write_wav(path, audio)
        return path

    def test_a_silent_capture_fails_even_for_an_answer_that_looks_right(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            path = self.clip(scratch, ear_audio.silence(5, 16000))
            verdict = ear_compare.compare(
                CONTROL, heard(("en", "English"), ("zh-Hans", "英语")), path
            )
        self.assertEqual(verdict["verdict"], "fail")
        self.assertEqual(verdict["gate"]["status"], "CAPTURE_SILENT")

    def test_a_silent_capture_needs_no_answer(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            path = self.clip(scratch, ear_audio.silence(5, 16000))
            verdict = ear_compare.compare(CONTROL, None, path)
        self.assertEqual(verdict["verdict"], "fail")

    def test_an_audible_capture_needs_an_answer(self) -> None:
        import array
        import math

        loud = ear_audio.Audio(
            16000,
            array.array("d", (0.3 * math.sin(2 * math.pi * 300 * n / 16000) for n in range(16000))),
        )
        with tempfile.TemporaryDirectory() as scratch:
            path = self.clip(scratch, loud)
            with self.assertRaises(ValueError):
                ear_compare.compare(CONTROL, None, path)
            said_nothing = ear_compare.compare(CONTROL, heard(speech=False), path)
            right = ear_compare.compare(
                CONTROL, heard(("en", "English"), ("zh-Hans", "英语")), path
            )
        self.assertEqual(said_nothing["verdict"], "fail")
        self.assertTrue(
            any("no speech in a clip" in item for item in said_nothing["failures"]),
            said_nothing["failures"],
        )
        self.assertEqual(right["verdict"], "pass")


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

    def test_a_missing_notice_fails(self) -> None:
        self.assertTrue(ear_compare.judge_answer(B1_ZH, heard(self.CARD, self.VOICEOVER)))
        self.assertTrue(ear_compare.judge_answer(B1_ZH, heard(self.CARD, self.TALKBACK)))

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

    def test_exit_status_follows_the_verdict(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            good = Path(scratch) / "good.json"
            bad = Path(scratch) / "bad.json"
            good.write_text(json.dumps(heard(("en", "English"), ("zh-Hans", "英语"))))
            bad.write_text(json.dumps(heard(("zh-Hans", "英语"), ("en", "English"))))
            code, out = self.run_main(
                "--expect", "control-english-chinese", "--judgement", str(good)
            )
            self.assertEqual((code, json.loads(out)["verdict"]), (0, "pass"))
            code, out = self.run_main(
                "--expect", "control-english-chinese", "--judgement", str(bad)
            )
            self.assertEqual((code, json.loads(out)["verdict"]), (1, "fail"))

    def test_the_list_prints_every_expectation(self) -> None:
        code, out = self.run_main("--list")
        self.assertEqual(code, 0)
        self.assertEqual(set(json.loads(out)), set(ear_compare.EXPECTATIONS))


if __name__ == "__main__":
    unittest.main()
