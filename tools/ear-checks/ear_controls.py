#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Make the control clips that prove a judge hears and a comparator fails what it should.

One clip is good and four are bad, all built from synthetic speech written to
files (the macOS `say -o` writes a file and plays nothing):

- `good`: "English", a short gap, then "英语" in a Chinese voice.
- `silence`: seconds of digital zeros.
- `reversed`: the same two utterances in the other order.
- `overlap`: the two words, each said three times, with the two voices at the same time.
- `wrong-language`: "English", then the English words "Chinese letter" where
  the Chinese word belongs.

The judge sees only `sample-<hex>.wav`; `manifest.json` beside them is the
only record of which is which and is for the person running the controls.

    ear_controls.py make --out DIR

The pass or fail of each control under `ear_compare.CONTROL_PAIR` is the
calibration of the whole pipeline: the good clip must pass and every bad one
must fail.
"""

from __future__ import annotations

import argparse
import json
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
    """The five controls by role."""
    english = synth("English", ENGLISH_VOICE, None)
    chinese = synth("英语", CHINESE_VOICE, None)
    wrong = synth("Chinese letter", ENGLISH_VOICE, None)
    both_english = synth(". ".join(["English"] * REPEATS) + ".", ENGLISH_VOICE, None)
    both_chinese = synth("。".join(["英语"] * REPEATS) + "。", CHINESE_VOICE, None)
    return {
        "good": padded([english, chinese]),
        "silence": ear_audio.silence(5.0, RATE),
        "reversed": padded([chinese, english]),
        "overlap": padded([ear_audio.mix([both_english, both_chinese])]),
        "wrong-language": padded([english, wrong]),
    }


def write_controls(out: Path, clips: dict[str, ear_audio.Audio]) -> dict[str, dict]:
    """Write the clips under names that say nothing, and the manifest that decodes them."""
    out.mkdir(parents=True, exist_ok=True)
    manifest: dict[str, dict] = {}
    for role, audio in clips.items():
        name = f"sample-{secrets.token_hex(4)}.wav"
        ear_audio.write_wav(out / name, audio)
        manifest[name] = {"role": role, "expected": "pass" if role == "good" else "fail"}
    (out / "manifest.json").write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    return manifest


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    commands = parser.add_subparsers(dest="command", required=True)
    make = commands.add_parser("make", help="write the five control clips and their manifest")
    make.add_argument("--out", required=True, type=Path)
    options = parser.parse_args(argv)
    if options.command == "make":
        manifest = write_controls(options.out, build_clips(say_synth))
        print(json.dumps(manifest, indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
