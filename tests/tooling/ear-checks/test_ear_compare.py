#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The comparator enforces slice binding, manual refusal, timing sanity, and word rules."""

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
CONTROL_ALT = ear_compare.EXPECTATIONS["control-science-chinese"]
B1_ZH = ear_compare.EXPECTATIONS["b1-card-handover-zh-hans"]
B1_EN = ear_compare.EXPECTATIONS["b1-card-handover-en"]
SOURCE_SHA = "b" * 64


def heard(
    *items: tuple[str, str],
    overlaps: int = 0,
    overlap_items: list[dict] | None = None,
    speech: bool = True,
    meta: dict | None = None,
    times: list[tuple[float, float, str]] | None = None,
) -> dict:
    utterances = []
    for idx, (lang, text) in enumerate(items):
        entry: dict = {"language": lang, "verbatim_transcript": text}
        if times is not None:
            entry["start_s"], entry["end_s"], entry["speaker_id"] = times[idx]
        utterances.append(entry)
    answer: dict = {
        "has_speech": speech,
        "utterances": utterances,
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


def make_slice(
    clip_sha: str, *, run_id: str = "run-1", step: str = "s1", manual: bool = False
) -> dict:
    return {
        "kind": "ear-slice",
        "run_id": run_id,
        "step": step,
        "window": step,
        "window_start_ns": 1000,
        "window_end_ns": 5000,
        "source_audio_sha256": SOURCE_SHA,
        "clip_sha256": clip_sha,
        "manual": manual,
    }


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
    def failures(self, answer: dict, exp: dict = CONTROL) -> list[str]:
        return ear_compare.judge_answer(exp, answer)

    def test_the_good_pair_and_alt_script_pass(self) -> None:
        self.assertEqual(self.failures(heard(("en", "English"), ("zh-Hans", "英语"))), [])
        self.assertEqual(self.failures(heard(("en-US", "English."), ("zh-Hant", "英語"))), [])
        self.assertEqual(
            self.failures(heard(("en", "Science"), ("zh-Hans", "科学")), CONTROL_ALT), []
        )
        # Cross-rejection: different words fail the primary expectation!
        self.assertTrue(self.failures(heard(("en", "Science"), ("zh-Hans", "科学")), CONTROL))
        self.assertTrue(self.failures(heard(("en", "History"), ("zh-Hans", "物理")), CONTROL))
        self.assertTrue(self.failures(heard(("en", "Morning"), ("zh-Hans", "地理")), CONTROL))
        # Empty transcript never matches even an empty expectation phrase.
        self.assertFalse(
            ear_compare.utterance_matches(
                {"language": "en", "any_of": [""]},
                {"language": "en", "verbatim_transcript": "   "},
            )
        )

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

    def test_contradictory_overlap_list_fails(self) -> None:
        answer = heard(
            ("en", "English"),
            ("zh-Hans", "英语"),
            overlaps=0,
            overlap_items=[{"start_s": 0.5, "end_s": 0.7}],
        )
        failures = self.failures(answer)
        self.assertTrue(any("disagrees" in item for item in failures), failures)

    def test_r7_two_speakers_overlapping_with_empty_overlaps_is_not_judged(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            clip = Path(scratch) / "clip.wav"
            clip.write_bytes(ear_audio.wav_bytes(loud_tone()))
            sha = ear_audio.sha256_file(clip)
            slice_meta = make_slice(sha)
            conflict = heard(
                ("en", "English"),
                ("zh-Hans", "英语"),
                overlaps=0,
                overlap_items=[],
                times=[(0.2, 1.0, "S1"), (0.5, 1.2, "S2")],
                meta={
                    "backend": "appserver",
                    "turn_status": "completed",
                    "tool_calls": 0,
                    "clip_sha256": sha,
                    "source_audio_sha256": SOURCE_SHA,
                    "run_id": "run-1",
                    "step": "s1",
                    "window": "s1",
                },
            )
            verdict = judged(CONTROL, conflict, clip, slice_meta=slice_meta)
            self.assertEqual(verdict["verdict"], "not_judged")
            self.assertTrue(any("contradictory timing" in f for f in verdict["failures"]))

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


def judged(expectation, answer, clip, **given):
    """A verdict on step s1 of run run-1, the one `make_slice` records."""
    return ear_compare.compare(
        expectation, answer, clip, **{"run_id": "run-1", "step": "s1", **given}
    )


class CaptureGateAndBindingTests(unittest.TestCase):
    def clip(self, scratch: str, audio: ear_audio.Audio, name: str = "clip.wav") -> Path:
        path = Path(scratch) / name
        path.write_bytes(ear_audio.wav_bytes(audio))
        return path

    def test_silent_empty_and_too_short_clips_fail(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            for audio, status in (
                (ear_audio.silence(5, 16000), "CAPTURE_SILENT"),
                (ear_audio.silence(0, 16000), "CAPTURE_EMPTY"),
                (loud_tone(0.05), "CAPTURE_TOO_SHORT"),
            ):
                path = self.clip(scratch, audio, f"{status}.wav")
                sha = ear_audio.sha256_file(path)
                meta = {
                    "backend": "appserver",
                    "turn_status": "completed",
                    "tool_calls": 0,
                    "clip_sha256": sha,
                    "source_audio_sha256": SOURCE_SHA,
                    "run_id": "run-1",
                    "step": "s1",
                    "window": "s1",
                }
                verdict = judged(
                    CONTROL,
                    heard(("en", "English"), ("zh-Hans", "英语"), meta=meta),
                    path,
                    slice_meta=make_slice(sha),
                )
                self.assertEqual(verdict["verdict"], "fail")
                self.assertEqual(verdict["gate"]["status"], status)

    def test_step_mode_requires_slice_meta_and_refuses_manual_runs(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            clip = self.clip(scratch, loud_tone())
            other = self.clip(scratch, loud_tone(1.2), "other.wav")
            sha = ear_audio.sha256_file(clip)
            slice_meta = make_slice(sha)
            good_meta = {
                "backend": "appserver",
                "turn_status": "completed",
                "tool_calls": 0,
                "clip_sha256": sha,
                "source_audio_sha256": SOURCE_SHA,
                "run_id": "run-1",
                "step": "s1",
                "window": "s1",
            }
            good = heard(("en", "English"), ("zh-Hans", "英语"), meta=good_meta)
            # Valid slice record -> pass.
            self.assertEqual(judged(CONTROL, good, clip, slice_meta=slice_meta)["verdict"], "pass")
            # Missing slice record -> not_judged!
            self.assertEqual(
                judged(CONTROL, good, clip)["verdict"],
                "not_judged",
            )
            # Manual slice record -> not_judged!
            self.assertEqual(
                judged(CONTROL, good, clip, slice_meta=make_slice(sha, manual=True))["verdict"],
                "not_judged",
            )
            # ctl- prefix run_id -> not_judged!
            self.assertEqual(
                judged(
                    CONTROL,
                    heard(
                        ("en", "English"),
                        ("zh-Hans", "英语"),
                        meta={**good_meta, "run_id": "ctl-1"},
                    ),
                    clip,
                    slice_meta=make_slice(sha, run_id="ctl-1"),
                    run_id="ctl-1",
                )["verdict"],
                "not_judged",
            )
            # manual: true in judgement meta -> not_judged!
            self.assertEqual(
                judged(
                    CONTROL,
                    heard(
                        ("en", "English"), ("zh-Hans", "英语"), meta={**good_meta, "manual": True}
                    ),
                    clip,
                    slice_meta=slice_meta,
                )["verdict"],
                "not_judged",
            )
            # Mismatched clip bytes against slice record (even when judgement matches other!) -> not_judged.
            other_sha = ear_audio.sha256_file(other)
            self.assertEqual(
                judged(
                    CONTROL,
                    heard(
                        ("en", "English"),
                        ("zh-Hans", "英语"),
                        meta={**good_meta, "clip_sha256": other_sha},
                    ),
                    other,
                    slice_meta=slice_meta,
                )["verdict"],
                "not_judged",
            )
            self.assertEqual(
                judged(
                    CONTROL,
                    heard(
                        ("en", "English"),
                        ("zh-Hans", "英语"),
                        meta={**good_meta, "source_audio_sha256": "c" * 64},
                    ),
                    clip,
                    slice_meta=slice_meta,
                )["verdict"],
                "not_judged",
            )
            self.assertEqual(
                judged(CONTROL, good, clip, slice_meta=slice_meta, run_id="wrong")["verdict"],
                "not_judged",
            )
            self.assertEqual(
                judged(CONTROL, good, clip, slice_meta=slice_meta, step="wrong")["verdict"],
                "not_judged",
            )


class NamedRunAndStepTests(unittest.TestCase):
    """A verdict is on the run and step the caller names, never on the slice record's."""

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.scratch = Path(scratch.name)
        self.clip = self.scratch / "clip.wav"
        self.clip.write_bytes(ear_audio.wav_bytes(loud_tone()))
        self.sha = ear_audio.sha256_file(self.clip)
        self.answer = heard(
            ("en", "English"),
            ("zh-Hans", "英语"),
            meta={
                "backend": "appserver",
                "turn_status": "completed",
                "tool_calls": 0,
                "clip_sha256": self.sha,
                "source_audio_sha256": SOURCE_SHA,
                "run_id": "run-1",
                "step": "s1",
                "window": "s1",
            },
        )

    def test_there_is_no_verdict_without_both(self) -> None:
        for given in ({}, {"run_id": "run-1"}, {"step": "s1"}):
            with self.assertRaises(TypeError):
                ear_compare.compare(CONTROL, self.answer, self.clip, **given)
        for given in (("", "s1"), ("run-1", ""), (None, "s1"), ("run-1", None)):
            with self.assertRaises(ValueError):
                ear_compare.compare(CONTROL, self.answer, self.clip, run_id=given[0], step=given[1])

    def test_an_old_whole_set_fails_for_a_newer_run_or_another_step(self) -> None:
        passing = judged(CONTROL, self.answer, self.clip, slice_meta=make_slice(self.sha))
        self.assertEqual(
            (passing["verdict"], passing["run_id"], passing["step"]), ("pass", "run-1", "s1")
        )
        for asked in ({"run_id": "run-2"}, {"step": "launch..hand-over-pad"}):
            verdict = judged(
                CONTROL, self.answer, self.clip, slice_meta=make_slice(self.sha), **asked
            )
            self.assertEqual(verdict["verdict"], "not_judged", asked)
            self.assertTrue(any("asked for" in item for item in verdict["failures"]), verdict)

    def test_a_judgement_of_another_run_or_step_fails_beside_the_right_slice(self) -> None:
        for other in ({"run_id": "run-0"}, {"step": "s0"}):
            answer = {**self.answer, "meta": {**self.answer["meta"], **other}}
            verdict = judged(CONTROL, answer, self.clip, slice_meta=make_slice(self.sha))
            self.assertEqual(verdict["verdict"], "not_judged", other)

    def test_the_command_needs_both_and_prints_no_verdict_without_them(self) -> None:
        judgement = self.scratch / "judgement.json"
        judgement.write_text(json.dumps(self.answer), encoding="utf-8")
        base = ["--expect", "control-english-chinese", "--judgement", str(judgement)]
        base += ["--clip", str(self.clip), "--control"]
        for given in ([], ["--run-id", "run-1"], ["--step", "s1"], ["--run-id", "", "--step", ""]):
            out, errors = io.StringIO(), io.StringIO()
            with (
                contextlib.redirect_stdout(out),
                contextlib.redirect_stderr(errors),
                self.assertRaises(SystemExit) as caught,
            ):
                ear_compare.main([*base, *given])
            self.assertEqual((caught.exception.code, out.getvalue()), (2, ""), given)


class CardHandOverTests(unittest.TestCase):
    CARD = ("zh-Hans", "要开启 TalkBack 吗？")
    VOICEOVER = ("zh-Hans", "Android 的屏幕阅读器已开启。")
    TALKBACK = ("zh-Hans", "TalkBack 已开启")

    def test_the_card_then_both_notices_pass_in_either_notice_order(self) -> None:
        for notices in ((self.VOICEOVER, self.TALKBACK), (self.TALKBACK, self.VOICEOVER)):
            self.assertEqual(ear_compare.judge_answer(B1_ZH, heard(self.CARD, *notices)), [])

    def test_a_missing_notice_fails_in_chinese_and_english(self) -> None:
        self.assertTrue(ear_compare.judge_answer(B1_ZH, heard(self.CARD, self.VOICEOVER)))
        self.assertTrue(ear_compare.judge_answer(B1_ZH, heard(self.CARD, self.TALKBACK)))
        en_card = ("en", "Turn on TalkBack?")
        en_sr = ("en", "Screen reader is on.")
        en_tb = ("en", "TalkBack is on.")
        self.assertTrue(ear_compare.judge_answer(B1_EN, heard(en_card, en_sr)))
        self.assertTrue(ear_compare.judge_answer(B1_EN, heard(en_card, en_tb)))

    def test_negative_phrases_fail_and_talkback_is_on_passes(self) -> None:
        negatives = heard(
            ("en", "Do not turn on TalkBack"),
            ("en", "No screen reader is on"),
            ("en", "Never turn TalkBack on"),
        )
        self.assertEqual(len(ear_compare.judge_answer(B1_EN, negatives)), 3)
        zh_negatives = heard(
            ("zh-Hans", "不要开启 TalkBack"),
            ("zh-Hans", "屏幕阅读器已关闭"),
            ("zh-Hans", "TalkBack 已关闭"),
        )
        self.assertEqual(len(ear_compare.judge_answer(B1_ZH, zh_negatives)), 3)
        english_full = heard(
            ("en", "Turn on TalkBack?"),
            ("en", "Screen reader is on"),
            ("en", "TalkBack is on"),
        )
        self.assertEqual(ear_compare.judge_answer(B1_EN, english_full), [])

    def test_talking_over_each_other_fails(self) -> None:
        self.assertTrue(
            ear_compare.judge_answer(
                B1_ZH, heard(self.CARD, self.VOICEOVER, self.TALKBACK, overlaps=1)
            )
        )


class CommandLineTests(unittest.TestCase):
    def run_main(self, *args: str) -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = ear_compare.main(list(args))
        return code, out.getvalue()

    def test_step_mode_refuses_without_slice_meta_and_control_mode_refuses_b1(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            clip = Path(scratch) / "clip.wav"
            clip.write_bytes(ear_audio.wav_bytes(loud_tone()))
            sha = ear_audio.sha256_file(clip)
            good = Path(scratch) / "good.json"
            good.write_text(
                json.dumps(
                    heard(
                        ("en", "English"),
                        ("zh-Hans", "英语"),
                        meta={
                            "backend": "appserver",
                            "turn_status": "completed",
                            "tool_calls": 0,
                            "clip_sha256": sha,
                            "run_id": "ctrl-1",
                            "step": "rep1-good",
                        },
                    )
                )
            )
            # Step mode without --slice-meta -> not_judged!
            code, out = self.run_main(
                "--expect",
                "control-english-chinese",
                "--judgement",
                str(good),
                "--clip",
                str(clip),
                "--run-id",
                "ctrl-1",
                "--step",
                "rep1-good",
            )
            self.assertEqual((code, json.loads(out)["verdict"]), (1, "not_judged"))
            # Control mode works for control expectations.
            code, out = self.run_main(
                "--expect",
                "control-english-chinese",
                "--judgement",
                str(good),
                "--clip",
                str(clip),
                "--control",
                "--run-id",
                "ctrl-1",
                "--step",
                "rep1-good",
            )
            rec = json.loads(out)
            self.assertEqual((code, rec["verdict"], rec["mode"]), (0, "pass", "control"))
            # Control mode refuses B1 expectations!
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as caught:
                ear_compare.main(
                    [
                        "--expect",
                        "b1-card-handover-en",
                        "--judgement",
                        str(good),
                        "--clip",
                        str(clip),
                        "--control",
                        "--run-id",
                        "ctrl-1",
                        "--step",
                        "rep1-good",
                    ]
                )
            self.assertEqual(caught.exception.code, 2)

    def test_the_list_prints_every_expectation(self) -> None:
        code, out = self.run_main("--list")
        self.assertEqual(code, 0)
        self.assertEqual(set(json.loads(out)), set(ear_compare.EXPECTATIONS))


if __name__ == "__main__":
    unittest.main()
