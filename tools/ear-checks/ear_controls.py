#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Make the control clips that prove a judge hears and a comparator fails what it should.

All clips are built from synthetic speech written to files (macOS `say -o`
writes a file and plays nothing):

- `good`: "English" (Samantha), a short gap, then "英语" (Tingting).
- `silence`: seconds of digital zeros.
- `reversed`: the same two utterances in the other order.
- `overlap`: the two words, each said three times, with the two voices at once.
- `wrong-language`: "English", then the English words "Chinese letter" where
  the Chinese word belongs.
- `wrong-words-1`: same voices, order, speaker count, and EXACT sample duration
  as `good`, differing only in the words spoken ("History" / "物理").
- `wrong-words-2`: same voices, order, speaker count, and EXACT sample duration
  as `good`, differing only in the words spoken ("Morning" / "地理").
- `good-alt`: a good clip with a different script ("Science" / "科学"), checked
  against `control-science-chinese`.

The judge sees only `sample-<hex>.wav`; `manifest.json` beside them is the
only record of which is which and is for the person running the controls.

    ear_controls.py make --out DIR
"""

from __future__ import annotations

import argparse
import array
import json
import os
import secrets
import subprocess
import sys
import tempfile
from collections.abc import Callable
from pathlib import Path

import ear_audio

RATE = 16000
ENGLISH_VOICE = "Samantha"
CHINESE_VOICE = "Tingting"
GAP_SECONDS = 0.3
EDGE_SECONDS = 0.3
REPEATS = 3
PRIMARY_EXPECT = "control-english-chinese"
ALT_EXPECT = "control-science-chinese"
Synth = Callable[[str, str, int | None], ear_audio.Audio]


def say_synth(text: str, voice: str, words_per_minute: int | None) -> ear_audio.Audio:
    """Speech written to a file by the macOS speech tools; nothing is played."""
    with tempfile.TemporaryDirectory(prefix="ear-controls-") as scratch:
        aiff = Path(scratch) / "speech.aiff"
        wav = Path(scratch) / "speech.wav"
        rate = ["-r", str(words_per_minute)] if words_per_minute else []
        subprocess.run(
            ["say", "-v", voice, *rate, "-o", str(aiff), "--", text], check=True, timeout=60
        )
        subprocess.run(
            ["afconvert", "-f", "WAVE", "-d", f"LEI16@{RATE}", "-c", "1", str(aiff), str(wav)],
            check=True,
            timeout=60,
        )
        return ear_audio.read_wav(wav)


def fit_slot(audio: ear_audio.Audio, target_samples: int) -> ear_audio.Audio:
    """Pad with trailing silence or trim trailing silence to match `target_samples` exactly."""
    count = len(audio.samples)
    if count == target_samples:
        return audio
    if count < target_samples:
        pad = array.array("d", [0.0]) * (target_samples - count)
        return ear_audio.Audio(audio.rate, audio.samples + pad)
    return ear_audio.Audio(audio.rate, audio.samples[:target_samples])


def padded(parts: list[ear_audio.Audio]) -> ear_audio.Audio:
    """Parts joined with a gap between them and a quiet edge on both sides."""
    edge = ear_audio.silence(EDGE_SECONDS, RATE)
    gap = ear_audio.silence(GAP_SECONDS, RATE)
    joined: list[ear_audio.Audio] = [edge]
    for index, part in enumerate(parts):
        if index:
            joined.append(gap)
        joined.append(part)
    joined.append(edge)
    return ear_audio.concat(joined)


def build_clips(synth: Synth) -> dict[str, ear_audio.Audio]:
    """The eight controls by role."""
    english = synth("English", ENGLISH_VOICE, None)
    chinese = synth("英语", CHINESE_VOICE, None)
    wrong = synth("Chinese letter", ENGLISH_VOICE, None)
    both_english = synth(". ".join(["English"] * REPEATS) + ".", ENGLISH_VOICE, None)
    both_chinese = synth("。".join(["英语"] * REPEATS) + "。", CHINESE_VOICE, None)

    # Word-only bad controls: exact same slot lengths, voices, order, and total duration as `good`.
    w1_en = fit_slot(synth("History", ENGLISH_VOICE, None), len(english.samples))
    w1_zh = fit_slot(synth("物理", CHINESE_VOICE, None), len(chinese.samples))
    w2_en = fit_slot(synth("Morning", ENGLISH_VOICE, None), len(english.samples))
    w2_zh = fit_slot(synth("地理", CHINESE_VOICE, None), len(chinese.samples))

    # Good clip with a different script.
    alt_en = synth("Science", ENGLISH_VOICE, None)
    alt_zh = synth("科学", CHINESE_VOICE, None)

    return {
        "good": padded([english, chinese]),
        "silence": ear_audio.silence(5.0, RATE),
        "reversed": padded([chinese, english]),
        "overlap": padded([ear_audio.mix([both_english, both_chinese])]),
        "wrong-language": padded([english, wrong]),
        "wrong-words-1": padded([w1_en, w1_zh]),
        "wrong-words-2": padded([w2_en, w2_zh]),
        "good-alt": padded([alt_en, alt_zh]),
    }


def _manifest_entry(role: str) -> dict[str, object]:
    if role == "good":
        return {"role": role, "expected": "pass", "expect": PRIMARY_EXPECT}
    if role == "good-alt":
        return {"role": role, "expected": "pass", "expect": ALT_EXPECT}
    return {"role": role, "expected": "fail", "expect": PRIMARY_EXPECT}


def write_controls(out: Path, clips: dict[str, ear_audio.Audio]) -> dict[str, dict]:
    """Write the clips under names that say nothing, and the manifest that decodes them."""
    out.mkdir(parents=True, exist_ok=True, mode=0o700)
    os.chmod(out, 0o700)
    manifest: dict[str, dict] = {}
    for role, audio in clips.items():
        name = f"sample-{secrets.token_hex(4)}.wav"
        ear_audio.write_wav(out / name, audio)
        manifest[name] = _manifest_entry(role)
    manifest_path = out / "manifest.json"
    manifest_path.unlink(missing_ok=True)
    fd = os.open(manifest_path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
    os.fchmod(fd, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as handle:
        json.dump(manifest, handle, indent=2, sort_keys=True)
        handle.write("\n")
    return manifest


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    commands = parser.add_subparsers(dest="command", required=True)
    make = commands.add_parser("make", help="write the eight control clips and their manifest")
    make.add_argument("--out", required=True, type=Path)
    options = parser.parse_args(argv)
    if options.command == "make":
        manifest = write_controls(options.out, build_clips(say_synth))
        print(json.dumps(manifest, indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
