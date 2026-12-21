#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The sound helpers measure what the capture gate and the eight controls rely on.

Everything here is synthetic: tones stand in for voices, so no speech tool runs
and nothing is played.
"""

from __future__ import annotations

import array
import json
import math
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[3] / "tools" / "ear-checks"
sys.path.insert(0, str(TOOLS))
import ear_audio  # noqa: E402
import ear_controls  # noqa: E402

RATE = 16000


def tone(frequency: float, seconds: float, amplitude: float = 0.3) -> ear_audio.Audio:
    count = round(seconds * RATE)
    return ear_audio.Audio(
        RATE,
        array.array(
            "d", (amplitude * math.sin(2 * math.pi * frequency * n / RATE) for n in range(count))
        ),
    )


def fake_synth(text: str, voice: str, words_per_minute: int | None) -> ear_audio.Audio:
    """A tone as long as the text, lower for the English voice than for the Chinese one."""
    del words_per_minute
    frequency = 300.0 if voice == ear_controls.ENGLISH_VOICE else 500.0
    durations = {"English": 0.72, "History": 0.60, "Morning": 0.55, "英语": 0.60, "物理": 0.45}
    return tone(frequency, durations.get(text, 0.08 * len(text) + 0.3))


class WavTests(unittest.TestCase):
    def test_write_then_read_round_trips_with_private_mode_0600(self) -> None:
        source = tone(440.0, 0.5)
        with tempfile.TemporaryDirectory() as scratch:
            path = Path(scratch) / "a.wav"
            ear_audio.write_wav(path, source)
            mode = path.stat().st_mode & 0o777
            back = ear_audio.read_wav(path)
        self.assertEqual(mode, 0o600)
        self.assertEqual(back.rate, RATE)
        self.assertEqual(len(back.samples), len(source.samples))
        worst = max(abs(a - b) for a, b in zip(source.samples, back.samples, strict=True))
        self.assertLess(worst, 1 / 16384)

    def test_stereo_is_averaged_to_mono(self) -> None:
        import struct
        import wave

        with tempfile.TemporaryDirectory() as scratch:
            path = Path(scratch) / "stereo.wav"
            with wave.open(str(path), "wb") as handle:
                handle.setnchannels(2)
                handle.setsampwidth(2)
                handle.setframerate(RATE)
                handle.writeframes(struct.pack("<hh", 16384, 0) * 100)
            mono = ear_audio.read_wav(path)
        self.assertAlmostEqual(mono.samples[0], 0.25, places=3)

    def test_a_file_that_is_not_a_wav_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            path = Path(scratch) / "x.wav"
            path.write_bytes(b"not a wav")
            with self.assertRaises(ear_audio.AudioError):
                ear_audio.read_wav(path)


class MeasureTests(unittest.TestCase):
    def test_levels(self) -> None:
        full = tone(440.0, 0.2, 1.0)
        self.assertAlmostEqual(ear_audio.peak_dbfs(full.samples), 0.0, delta=0.05)
        self.assertAlmostEqual(ear_audio.rms_dbfs(full.samples), -3.0, delta=0.1)
        self.assertLess(ear_audio.rms_dbfs(ear_audio.silence(1, RATE).samples), -100)

    def test_gate_distinguishes_empty_too_short_silent_and_ok(self) -> None:
        self.assertEqual(ear_audio.gate(ear_audio.silence(0, RATE)).status, "CAPTURE_EMPTY")
        self.assertEqual(ear_audio.gate(tone(300.0, 0.05)).status, "CAPTURE_TOO_SHORT")
        self.assertEqual(ear_audio.gate(ear_audio.silence(5, RATE)).status, "CAPTURE_SILENT")
        noise_floor = ear_audio.scale(tone(300.0, 2.0), 1e-4)
        self.assertEqual(ear_audio.gate(noise_floor).status, "CAPTURE_SILENT")
        self.assertEqual(ear_audio.gate(tone(300.0, 1.0)).status, "OK")

    def test_a_blip_in_a_long_quiet_capture_is_not_a_capture(self) -> None:
        blip = tone(300.0, 0.3, 0.01)
        clip = ear_audio.concat([blip, ear_audio.silence(60.0, RATE)])
        self.assertEqual(len(ear_audio.speech_bursts(clip)), 1)
        self.assertLess(ear_audio.rms_dbfs(clip.samples), ear_audio.SILENT_DBFS)
        self.assertEqual(ear_audio.gate(clip).status, "CAPTURE_SILENT")

    def test_bursts_are_found_with_their_times(self) -> None:
        clip = ear_audio.concat(
            [
                ear_audio.silence(0.3, RATE),
                tone(300, 0.5),
                ear_audio.silence(0.6, RATE),
                tone(500, 0.4),
            ]
        )
        bursts = ear_audio.speech_bursts(clip)
        self.assertEqual(len(bursts), 2)
        self.assertAlmostEqual(bursts[0].start_s, 0.3, delta=0.04)
        self.assertAlmostEqual(bursts[0].end_s, 0.8, delta=0.2)
        self.assertAlmostEqual(bursts[1].start_s, 1.4, delta=0.04)

    def test_a_short_click_is_not_a_burst(self) -> None:
        clip = ear_audio.concat(
            [ear_audio.silence(0.5, RATE), tone(300, 0.03), ear_audio.silence(0.5, RATE)]
        )
        self.assertEqual(ear_audio.speech_bursts(clip), ())

    def test_slice_is_clamped_and_must_run_forward(self) -> None:
        clip = tone(300, 1.0)
        self.assertEqual(len(ear_audio.slice_audio(clip, 0.5, 5.0).samples), RATE // 2)
        with self.assertRaises(ear_audio.AudioError):
            ear_audio.slice_audio(clip, 0.5, 0.2)

    def test_joining_clips_of_two_rates_is_refused(self) -> None:
        other = ear_audio.Audio(8000, array.array("d", [0.0] * 8000))
        with self.assertRaises(ear_audio.AudioError):
            ear_audio.concat([tone(300, 0.1), other])
        with self.assertRaises(ear_audio.AudioError):
            ear_audio.mix([tone(300, 0.1), other])


class ControlTests(unittest.TestCase):
    def setUp(self) -> None:
        self.clips = ear_controls.build_clips(fake_synth)

    def test_the_eight_roles_exist(self) -> None:
        self.assertEqual(
            sorted(self.clips),
            [
                "good",
                "good-alt",
                "overlap",
                "reversed",
                "silence",
                "wrong-language",
                "wrong-words-1",
                "wrong-words-2",
            ],
        )

    def test_word_only_controls_have_exact_same_sample_count_as_good(self) -> None:
        good_len = len(self.clips["good"].samples)
        self.assertEqual(len(self.clips["wrong-words-1"].samples), good_len)
        self.assertEqual(len(self.clips["wrong-words-2"].samples), good_len)
        self.assertEqual(len(ear_audio.speech_bursts(self.clips["wrong-words-1"])), 2)
        self.assertEqual(len(ear_audio.speech_bursts(self.clips["wrong-words-2"])), 2)

    def test_the_good_clips_have_two_separate_utterances(self) -> None:
        self.assertEqual(len(ear_audio.speech_bursts(self.clips["good"])), 2)
        self.assertEqual(len(ear_audio.speech_bursts(self.clips["good-alt"])), 2)
        self.assertEqual(len(ear_audio.speech_bursts(self.clips["reversed"])), 2)

    def test_the_silent_clip_is_caught_by_the_gate(self) -> None:
        self.assertEqual(ear_audio.gate(self.clips["silence"]).status, "CAPTURE_SILENT")

    def test_the_overlap_clip_is_one_stretch_of_sound_as_long_as_its_longer_voice(self) -> None:
        self.assertEqual(len(ear_audio.speech_bursts(self.clips["overlap"])), 1)
        longest = max(
            fake_synth(
                ". ".join(["English"] * ear_controls.REPEATS) + ".",
                ear_controls.ENGLISH_VOICE,
                None,
            ).seconds,
            fake_synth(
                "。".join(["英语"] * ear_controls.REPEATS) + "。", ear_controls.CHINESE_VOICE, None
            ).seconds,
        )
        self.assertAlmostEqual(
            self.clips["overlap"].seconds, longest + 2 * ear_controls.EDGE_SECONDS, places=2
        )

    def test_written_names_say_nothing_and_the_manifest_decodes_them(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            out = Path(scratch)
            manifest = ear_controls.write_controls(out, self.clips)
            written = sorted(p.name for p in out.glob("*.wav"))
            self.assertEqual(written, sorted(manifest))
            self.assertEqual(json.loads((out / "manifest.json").read_text()), manifest)
            self.assertEqual((out / "manifest.json").stat().st_mode & 0o777, 0o600)
        roles = {entry["role"]: (entry["expected"], entry["expect"]) for entry in manifest.values()}
        self.assertEqual(roles["good"], ("pass", ear_controls.PRIMARY_EXPECT))
        self.assertEqual(roles["good-alt"], ("pass", ear_controls.ALT_EXPECT))
        for bad_role in (
            "silence",
            "reversed",
            "overlap",
            "wrong-language",
            "wrong-words-1",
            "wrong-words-2",
        ):
            self.assertEqual(roles[bad_role], ("fail", ear_controls.PRIMARY_EXPECT))
        for name in manifest:
            for role in self.clips:
                self.assertNotIn(role.split("-")[0], name)


if __name__ == "__main__":
    unittest.main()
