#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Hold the expectation of an ear check and judge a judge's answer against it.

The judge (`ear_judge.py`) only describes what it heard. This script alone
knows what should have been heard: required utterances and their language, in
order or in any order, how many there may be, how many overlaps are allowed,
and phrases that must not occur. The verdict is plain rule matching on the
normalized text, never a model's opinion. A clip that is silent fails the
capture gate (`ear_audio.gate`) before any answer is read.

    ear_compare.py --expect control-english-chinese --judgement answer.json [--clip clip.wav]
    ear_compare.py --expect-file expectation.json --judgement answer.json
    ear_compare.py --list

Exit status: 0 pass, 1 fail, 2 usage.
"""

from __future__ import annotations

import argparse
import json
import sys
import unicodedata
from pathlib import Path
from typing import Any

import ear_audio

# Two voices answering one after the other: the control clips' good case.
CONTROL_PAIR: dict[str, Any] = {
    "name": "control-english-chinese",
    "exact_count": 2,
    "max_overlaps": 0,
    "stages": [
        {
            "ordered": True,
            "utterances": [
                {"language": "en", "any_of": ["english"]},
                {"language": "zh", "any_of": ["英语", "英語"]},
            ],
        }
    ],
}

# Check B1, the card hand-over: the card reads itself, then Android's reader
# is turned on and both readers announce it. The two announcements may come in
# either order, and they must not talk over each other.
B1_ZH: dict[str, Any] = {
    "name": "b1-card-handover-zh-hans",
    "max_overlaps": 0,
    "stages": [
        {
            "ordered": True,
            "utterances": [{"language": "zh", "any_of": ["要开启talkback吗", "开启talkback"]}],
        },
        {
            "ordered": False,
            "utterances": [
                {"language": "zh", "any_of": ["屏幕阅读器已开启", "屏幕阅读器已打开"]},
                {"language": "zh", "any_of": ["talkback已开启", "talkback已打开"]},
            ],
        },
    ],
}
B1_EN: dict[str, Any] = {
    "name": "b1-card-handover-en",
    "max_overlaps": 0,
    "stages": [
        {"ordered": True, "utterances": [{"language": "en", "any_of": ["turn on talkback"]}]},
        {
            "ordered": False,
            "utterances": [
                {"language": "en", "any_of": ["screen reader is on"]},
                {"language": "en", "any_of": ["talkback on"]},
            ],
        },
    ],
}

EXPECTATIONS = {item["name"]: item for item in (CONTROL_PAIR, B1_ZH, B1_EN)}


def normalize(text: str) -> str:
    """Case-folded letters and digits only, in compatibility form: no space, no punctuation."""
    folded = unicodedata.normalize("NFKC", text).casefold()
    return "".join(char for char in folded if unicodedata.category(char)[0] in "LN")


def language_matches(wanted: str | None, heard: str) -> bool:
    """The primary language subtag decides; a script the expectation names must agree too."""
    if not wanted:
        return True
    want = wanted.replace("_", "-").casefold().split("-")
    have = heard.replace("_", "-").casefold().split("-")
    if have[0] in ("cmn", "yue"):
        have[0] = "zh"
    if want[0] != have[0]:
        return False
    scripts = {"hans", "hant"}
    wanted_script = next((part for part in want[1:] if part in scripts), None)
    heard_script = next((part for part in have[1:] if part in scripts), None)
    return wanted_script is None or heard_script is None or wanted_script == heard_script


def utterance_matches(expected: dict[str, Any], heard: dict[str, Any]) -> bool:
    if not language_matches(expected.get("language"), str(heard.get("language", ""))):
        return False
    text = normalize(str(heard.get("verbatim_transcript", "")))
    return any(normalize(phrase) in text for phrase in expected.get("any_of", []))


def describe(expected: dict[str, Any]) -> str:
    language = expected.get("language") or "any language"
    return f"{language} saying one of {expected.get('any_of', [])}"


def match_stage(
    stage: dict[str, Any], heard: list[dict[str, Any]], start: int
) -> tuple[list[str], int]:
    """Failures of one stage, and the index after the last utterance it used."""
    failures: list[str] = []
    cursor = start
    used: set[int] = set()
    last = start
    for expected in stage["utterances"]:
        pool = range(cursor if stage.get("ordered", True) else start, len(heard))
        found = next(
            (
                index
                for index in pool
                if index not in used and utterance_matches(expected, heard[index])
            ),
            None,
        )
        if found is None:
            failures.append(f"missing: {describe(expected)}")
            continue
        used.add(found)
        last = max(last, found + 1)
        if stage.get("ordered", True):
            cursor = found + 1
    return failures, last


def judge_answer(expectation: dict[str, Any], answer: dict[str, Any]) -> list[str]:
    """Every way the answer departs from the expectation."""
    failures: list[str] = []
    heard = list(answer.get("utterances", []))
    if expectation.get("require_speech", True) and not answer.get("has_speech"):
        failures.append("the judge heard no speech")
    count = expectation.get("exact_count")
    if count is not None and len(heard) != count:
        failures.append(f"{len(heard)} utterances heard, {count} expected")
    if len(heard) < expectation.get("min_count", 0):
        failures.append(f"{len(heard)} utterances heard, at least {expectation['min_count']}")
    cursor = 0
    for stage in expectation.get("stages", []):
        stage_failures, cursor = match_stage(stage, heard, cursor)
        failures.extend(stage_failures)
    joined = normalize(" ".join(str(item.get("verbatim_transcript", "")) for item in heard))
    for phrase in expectation.get("forbidden", []):
        if normalize(phrase) in joined:
            failures.append(f"forbidden phrase heard: {phrase!r}")
    overlaps = answer.get("overlap_count", 0)
    limit = expectation.get("max_overlaps", 0)
    if overlaps > limit:
        failures.append(f"{overlaps} overlaps heard, at most {limit} allowed")
    return failures


def compare(
    expectation: dict[str, Any], answer: dict[str, Any] | None, clip: Path | None
) -> dict[str, Any]:
    """The verdict record: the gate first, then the answer."""
    failures: list[str] = []
    gate_record = None
    if clip is not None:
        gate = ear_audio.gate(ear_audio.read_wav(clip))
        gate_record = {
            "status": gate.status,
            "rms_dbfs": gate.rms_dbfs,
            "peak_dbfs": gate.peak_dbfs,
            "bursts": len(gate.bursts),
        }
        if gate.status != "OK":
            failures.append(f"capture gate: {gate.status}")
    if answer is None:
        if gate_record is None or gate_record["status"] == "OK":
            raise ValueError("an answer is needed unless the capture gate fails")
    else:
        failures.extend(judge_answer(expectation, answer))
        if gate_record and gate_record["status"] == "OK" and not answer.get("has_speech"):
            failures.append("the judge heard no speech in a clip that has bursts of sound")
    return {
        "verdict": "fail" if failures else "pass",
        "expectation": expectation.get("name", ""),
        "gate": gate_record,
        "failures": failures,
    }


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--expect", choices=sorted(EXPECTATIONS), help="a built-in expectation")
    parser.add_argument("--expect-file", type=Path, help="an expectation as a JSON file")
    parser.add_argument("--judgement", type=Path, help="the judge's JSON answer")
    parser.add_argument("--clip", type=Path, help="the clip, for the capture gate")
    parser.add_argument("--list", action="store_true", help="print the built-in expectations")
    options = parser.parse_args(argv)
    if options.list:
        print(json.dumps(EXPECTATIONS, ensure_ascii=False, indent=2))
        return 0
    if bool(options.expect) == bool(options.expect_file):
        parser.error("name exactly one of --expect and --expect-file")
    if options.judgement is None and options.clip is None:
        parser.error("give --judgement, --clip or both")
    expectation = (
        EXPECTATIONS[options.expect]
        if options.expect
        else json.loads(options.expect_file.read_text(encoding="utf-8"))
    )
    answer = (
        json.loads(options.judgement.read_text(encoding="utf-8")) if options.judgement else None
    )
    try:
        record = compare(expectation, answer, options.clip)
    except (ValueError, OSError) as error:
        print(f"ear_compare: {error}", file=sys.stderr)
        return 2
    print(json.dumps(record, ensure_ascii=False, indent=2))
    return 0 if record["verdict"] == "pass" else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
