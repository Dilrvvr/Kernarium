#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Hold the expectation of an ear check and judge a judge's answer against it.

The judge (`ear_judge.py`) only describes what it heard. This script alone
knows what should have been heard: required utterances and their language, in
order or in any order, how many there may be, how many overlaps are allowed,
and phrases that must not occur. The verdict is plain rule matching on the
normalized text, never a model's opinion.

A step verdict binds the judgement to the exact clip (`clip_sha256`), the
`run_id` and `step`, rejects empty/short/silent captures (`ear_audio.gate`),
and rejects tool-assisted or incomplete judge turns. Pass `--transcript-only`
to score text alone without claiming a step passed.

    ear_compare.py --expect NAME --judgement FILE --clip FILE --run-id ID --step STEP
    ear_compare.py --expect NAME --judgement FILE --transcript-only
    ear_compare.py --list

Exit status: 0 pass, 1 fail or not_judged, 2 usage.
"""

from __future__ import annotations

import argparse
import json
import os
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
            "utterances": [
                {
                    "language": "zh",
                    "any_of": ["要开启talkback吗", "开启talkback"],
                    "reject_if": [
                        "不要开启talkback",
                        "请勿开启talkback",
                        "不能开启talkback",
                        "无法开启talkback",
                        "没有开启talkback",
                        "未开启talkback",
                    ],
                }
            ],
        },
        {
            "ordered": False,
            "utterances": [
                {
                    "language": "zh",
                    "any_of": ["屏幕阅读器已开启", "屏幕阅读器已打开"],
                    "reject_if": ["屏幕阅读器未开启", "屏幕阅读器已关闭", "没有屏幕阅读器"],
                },
                {
                    "language": "zh",
                    "any_of": ["talkback已开启", "talkback已打开"],
                    "reject_if": [
                        "talkback未开启",
                        "talkback已关闭",
                        "不要开启talkback",
                        "请勿开启talkback",
                    ],
                },
            ],
        },
    ],
}
B1_EN: dict[str, Any] = {
    "name": "b1-card-handover-en",
    "max_overlaps": 0,
    "stages": [
        {
            "ordered": True,
            "utterances": [
                {
                    "language": "en",
                    "any_of": ["turn on talkback"],
                    "reject_if": [
                        "do not turn on talkback",
                        "don't turn on talkback",
                        "never turn on talkback",
                        "cannot turn on talkback",
                        "can't turn on talkback",
                    ],
                }
            ],
        },
        {
            "ordered": False,
            "utterances": [
                {
                    "language": "en",
                    "any_of": ["screen reader is on", "screen reader on"],
                    "reject_if": [
                        "no screen reader",
                        "screen reader is not",
                        "screen reader isn't",
                        "screen reader is off",
                        "screen reader off",
                    ],
                },
                {
                    "language": "en",
                    "any_of": ["talkback is on", "talkback on"],
                    "reject_if": [
                        "never turn talkback",
                        "do not turn talkback",
                        "don't turn talkback",
                        "talkback is not",
                        "talkback isn't",
                        "talkback is off",
                        "talkback off",
                    ],
                },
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
    if any(normalize(phrase) in text for phrase in expected.get("reject_if", [])):
        return False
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


def judge_meta_problems(answer: dict[str, Any]) -> list[str]:
    """Problems with judge metadata that disqualify the answer."""
    meta = answer.get("meta")
    if not isinstance(meta, dict):
        return []
    problems: list[str] = []
    if meta.get("backend") == "appserver":
        if meta.get("turn_status") != "completed":
            problems.append(f"judge turn did not complete: {meta.get('turn_status')!r}")
        if "tool_calls" not in meta:
            problems.append("judge metadata missing tool_calls")
    tools = meta.get("tool_calls")
    if tools is not None and (not isinstance(tools, int) or isinstance(tools, bool) or tools != 0):
        problems.append(f"judge used tools ({tools!r}); answer discarded")
    return problems


def judge_answer(expectation: dict[str, Any], answer: dict[str, Any]) -> list[str]:
    """Every way the answer departs from the expectation."""
    failures: list[str] = []
    failures.extend(judge_meta_problems(answer))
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
    overlaps_raw = answer.get("overlaps")
    raw_count = answer.get("overlap_count", 0)
    if overlaps_raw is not None:
        if not isinstance(overlaps_raw, list):
            failures.append("overlaps is not a list")
            overlap_count = max(raw_count if isinstance(raw_count, int) else 0, 0)
        elif (
            isinstance(raw_count, int)
            and not isinstance(raw_count, bool)
            and len(overlaps_raw) != raw_count
        ):
            failures.append(
                f"overlap_count ({raw_count}) disagrees with overlaps ({len(overlaps_raw)})"
            )
            overlap_count = max(len(overlaps_raw), raw_count)
        else:
            overlap_count = max(len(overlaps_raw), raw_count if isinstance(raw_count, int) else 0)
    else:
        overlap_count = (
            raw_count if isinstance(raw_count, int) and not isinstance(raw_count, bool) else 0
        )
    limit = expectation.get("max_overlaps", 0)
    if overlap_count > limit:
        failures.append(f"{overlap_count} overlaps heard, at most {limit} allowed")
    return failures


def compare(
    expectation: dict[str, Any],
    answer: dict[str, Any] | None,
    clip: Path | None,
    *,
    transcript_only: bool = False,
    expected_run_id: str | None = None,
    expected_step: str | None = None,
) -> dict[str, Any]:
    """The verdict record: capture gate and evidence binding first, then the answer."""
    failures: list[str] = []
    not_judged: list[str] = []
    gate_record = None

    if transcript_only:
        if answer is None:
            return {
                "verdict": "not_judged",
                "mode": "transcript-only",
                "expectation": expectation.get("name", ""),
                "gate": None,
                "failures": ["no judgement supplied"],
            }
        failures.extend(judge_answer(expectation, answer))
        return {
            "verdict": "fail" if failures else "pass",
            "mode": "transcript-only",
            "expectation": expectation.get("name", ""),
            "gate": None,
            "failures": failures,
        }

    clip_sha: str | None = None
    if clip is None:
        not_judged.append("no clip supplied for step verdict")
    else:
        audio = ear_audio.read_wav(clip)
        clip_sha = ear_audio.sha256_file(clip)
        gate = ear_audio.gate(audio)
        gate_record = {
            "status": gate.status,
            "rms_dbfs": gate.rms_dbfs,
            "peak_dbfs": gate.peak_dbfs,
            "bursts": len(gate.bursts),
            "seconds": round(audio.seconds, 3),
            "sample_rate": audio.rate,
            "clip_sha256": clip_sha,
        }
        if gate.status != "OK":
            failures.append(f"capture gate: {gate.status}")

    if answer is None:
        if not failures:
            not_judged.append("no judgement supplied for an audible clip")
    else:
        meta = answer.get("meta")
        meta_issues = judge_meta_problems(answer)
        if meta_issues:
            not_judged.extend(meta_issues)
        if not isinstance(meta, dict):
            not_judged.append("judgement has no meta binding")
        else:
            if clip_sha is not None:
                if meta.get("clip_sha256") != clip_sha:
                    not_judged.append("judgement clip_sha256 does not match --clip")
            if expected_run_id is not None:
                if meta.get("run_id") != expected_run_id:
                    not_judged.append("judgement run_id does not match --run-id")
            if expected_step is not None:
                if meta.get("step") != expected_step:
                    not_judged.append("judgement step does not match --step")
        failures.extend(judge_answer(expectation, answer))
        if gate_record and gate_record["status"] == "OK" and not answer.get("has_speech"):
            failures.append("the judge heard no speech in a clip that has bursts of sound")

    if not_judged:
        return {
            "verdict": "not_judged",
            "mode": "step",
            "expectation": expectation.get("name", ""),
            "gate": gate_record,
            "failures": not_judged + failures,
        }
    return {
        "verdict": "fail" if failures else "pass",
        "mode": "step",
        "expectation": expectation.get("name", ""),
        "gate": gate_record,
        "failures": failures,
    }


def _private_write_json(path: Path, data: dict[str, Any]) -> None:
    fd = os.open(path, os.O_CREAT | os.O_TRUNC | os.O_WRONLY, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as handle:
        json.dump(data, handle, ensure_ascii=False, indent=2)
        handle.write("\n")
    os.chmod(path, 0o600)


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--expect", choices=sorted(EXPECTATIONS), help="a built-in expectation")
    parser.add_argument("--expect-file", type=Path, help="an expectation as a JSON file")
    parser.add_argument("--judgement", type=Path, help="the judge's JSON answer")
    parser.add_argument("--clip", type=Path, help="the clip, for the capture gate and hash check")
    parser.add_argument("--run-id", help="required run identifier for step verdict")
    parser.add_argument("--step", help="required step identifier for step verdict")
    parser.add_argument(
        "--transcript-only",
        action="store_true",
        help="score transcript rules only (never claims a step passed)",
    )
    parser.add_argument("--out", type=Path, help="write the verdict JSON here (mode 0600)")
    parser.add_argument("--list", action="store_true", help="print the built-in expectations")
    options = parser.parse_args(argv)
    if options.out:
        options.out.unlink(missing_ok=True)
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
    # In step mode, require --run-id and --step so replayed answers cannot pass.
    if not options.transcript_only:
        missing = []
        if options.clip is None:
            missing.append("no clip supplied for step verdict")
        if options.run_id is None:
            missing.append("no --run-id supplied for step verdict")
        if options.step is None:
            missing.append("no --step supplied for step verdict")
        if missing:
            record = {
                "verdict": "not_judged",
                "mode": "step",
                "expectation": expectation.get("name", ""),
                "gate": None,
                "failures": missing,
            }
            if options.out:
                _private_write_json(options.out, record)
            print(json.dumps(record, ensure_ascii=False, indent=2))
            return 1
    try:
        record = compare(
            expectation,
            answer,
            options.clip,
            transcript_only=options.transcript_only,
            expected_run_id=options.run_id,
            expected_step=options.step,
        )
    except (ValueError, OSError) as error:
        print(f"ear_compare: {error}", file=sys.stderr)
        return 2
    if options.out:
        _private_write_json(options.out, record)
    print(json.dumps(record, ensure_ascii=False, indent=2))
    return 0 if record["verdict"] == "pass" else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
