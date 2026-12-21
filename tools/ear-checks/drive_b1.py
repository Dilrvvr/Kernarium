#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Driver of ear check B1, the card hand-over, on the test iPad.

Check: with VoiceOver on, a fresh test guest shows the screen-reader card, which
VoiceOver reads by itself; the card's "Turn on" is then activated, and VoiceOver's
notice and TalkBack's own "TalkBack is on" must come one after the other, not over
one another.

The plan turns VoiceOver on in Settings (the recorder's video gate is closed there),
launches a new, erased test guest, lets the card read itself, focuses its button and
activates it with VoiceOver's own gesture, waits for both notices, ends the
recording, and then cleans up (ends Andarium, erases the guest, turns VoiceOver
off). The sound to judge is the clip from the launch to the end of the last wait,
with the expectation `b1-card-handover-<language>` of `ear_compare.py`.

    drive_b1.py --language zh-Hans --guest NAME --out DIR            (a dry run)
    drive_b1.py --language zh-Hans --guest NAME --out DIR --execute \\
        --recorder-socket PATH --recorder-dir DIR

A dry run validates every command against the kit's parser and runs the plan on a
virtual clock; it touches no device and no recorder. `--execute` uses the device the
kit's own environment names and a running recorder.
"""

from __future__ import annotations

import argparse
import json
import sys
from dataclasses import replace
from pathlib import Path

import ear_driver
from ear_driver import ANDARIUM, SETTINGS, SPRINGBOARD, Step, kit_step, pad_step, recorder_step

CHECK = "B1"
# Settings' own wording, per the phone's language.
LABELS = {
    "en": {"accessibility": "Accessibility", "voiceover": "VoiceOver"},
    "zh-Hans": {"accessibility": "无障碍", "voiceover": "旁白"},
}
EXPECTATIONS = {"en": "b1-card-handover-en", "zh-Hans": "b1-card-handover-zh-hans"}
CARD = "screen-reader-card"
CARD_TURN_ON = "screen-reader-card-turn-on"
ACTIVATE_KEY = ("key", "space", "--modifiers", "control,option")
CARD_WAIT_S = 90
CARD_READ_S = 15.0
FOCUS_S = 4.0
HAND_OVER_S = 14.0
CLIP_FIRST, CLIP_LAST = "launch", "hand-over-pad"


def settings_voiceover(
    prefix: str, labels: dict[str, str], voiceover_is_on: bool, shot: str
) -> list[Step]:
    """Open Settings > Accessibility > VoiceOver and flip its switch.

    With VoiceOver off a tap presses a row or the switch; with it on a tap only
    moves VoiceOver's cursor there, and VoiceOver's activation gesture presses.
    """
    steps = [
        kit_step(f"{prefix}-activate", "activate", bundle=SETTINGS, front=SETTINGS),
        kit_step(f"{prefix}-tree", "tree", bundle=SETTINGS),
        kit_step(f"{prefix}-shot", "screenshot", "-o", shot, bundle=SETTINGS),
    ]
    for name, label in (
        ("accessibility", labels["accessibility"]),
        ("voiceover-row", labels["voiceover"]),
        ("voiceover-switch", labels["voiceover"]),
    ):
        steps.append(kit_step(f"{prefix}-{name}", "tap", "--label", label, bundle=SETTINGS))
        if voiceover_is_on:
            steps.append(kit_step(f"{prefix}-{name}-press", *ACTIVATE_KEY, bundle=SETTINGS))
    steps.append(kit_step(f"{prefix}-read-back", "tree", bundle=SETTINGS))
    return steps


def plan(language: str, guest: str, out: Path) -> list[Step]:
    labels = LABELS[language]
    guest_env = f"ANDARIUM_GUEST_INSTANCE={guest}"
    steps: list[Step] = [kit_step("ping", "ping"), recorder_step("recorder-start", "start")]
    steps += settings_voiceover("voiceover-on", labels, False, str(out / "settings-on.png"))
    steps += [
        kit_step(
            "launch",
            "launch",
            "--env",
            guest_env,
            "--env",
            "ANDARIUM_ERASE=1",
            "--env",
            "ANDARIUM_START=1",
            bundle=ANDARIUM,
            front=ANDARIUM,
        ),
        kit_step(
            "wait-card",
            "wait",
            "--id",
            CARD,
            "--element-timeout",
            str(CARD_WAIT_S),
            bundle=ANDARIUM,
        ),
        pad_step("card-read-pad", CARD_READ_S, "the card reads itself"),
        kit_step("card-focus", "tap", "--id", CARD_TURN_ON, bundle=ANDARIUM),
        pad_step("card-focus-pad", FOCUS_S, "VoiceOver says the focused button"),
        kit_step("card-activate", *ACTIVATE_KEY, bundle=ANDARIUM),
        pad_step("hand-over-pad", HAND_OVER_S, "VoiceOver's notice and TalkBack's"),
        recorder_step("recorder-stop", "stop"),
    ]
    steps += [
        kit_step("end-andarium", "terminate", bundle=ANDARIUM, front=SPRINGBOARD, cleanup=True),
        kit_step(
            "erase-guest",
            "launch",
            "--env",
            guest_env,
            "--env",
            "ANDARIUM_ERASE=1",
            bundle=ANDARIUM,
            front=ANDARIUM,
            cleanup=True,
        ),
        kit_step(
            "end-andarium-again", "terminate", bundle=ANDARIUM, front=SPRINGBOARD, cleanup=True
        ),
    ]
    off = settings_voiceover("voiceover-off", labels, True, str(out / "settings-off.png"))
    steps += [replace(step, cleanup=True) for step in off]
    return steps


def parse_arguments(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--language", required=True, choices=sorted(LABELS))
    parser.add_argument("--guest", required=True, help="the test guest's name")
    parser.add_argument("--out", required=True, type=Path, help="where the logs and shots go")
    parser.add_argument(
        "--execute", action="store_true", help="drive the device (default: dry run)"
    )
    parser.add_argument("--recorder-socket", help="the recorder's control socket (--execute)")
    parser.add_argument("--recorder-dir", help="the folder the recorder writes into (--execute)")
    options = parser.parse_args(argv)
    if not ear_driver.GUEST_NAME.fullmatch(options.guest):
        parser.error("--guest is 1 to 64 letters, digits, - or _")
    if options.execute and not (options.recorder_socket and options.recorder_dir):
        parser.error("--execute needs --recorder-socket and --recorder-dir")
    return options


def main(argv: list[str]) -> int:
    options = parse_arguments(argv)
    steps = plan(options.language, options.guest, options.out)
    problems = ear_driver.validate_plan(steps)
    if problems:
        print("\n".join(problems), file=sys.stderr)
        return 2
    options.out.mkdir(parents=True, exist_ok=True)
    if options.execute:
        clock = ear_driver.RealClock()
        transport: ear_driver.Transport = ear_driver.KitTransport()
        recorder: ear_driver.Recorder = ear_driver.SocketRecorder(options.recorder_socket)
        recorder_dir = options.recorder_dir
    else:
        clock = ear_driver.VirtualClock()
        transport = ear_driver.DryTransport(clock)
        recorder = ear_driver.DryRecorder(clock)
        recorder_dir = str(options.out / "recorder")
    runner = ear_driver.StepRunner(
        steps, transport, recorder, clock, options.out / "events.jsonl", recorder_dir
    )
    result = runner.run()
    summary = {
        "check": CHECK,
        "mode": "execute" if options.execute else "dry-run",
        "steps": len(result.records),
        "ok": result.ok,
        "failed": result.failed,
        "clip": {
            "first": CLIP_FIRST,
            "through": CLIP_LAST,
            "expect": EXPECTATIONS[options.language],
        },
    }
    print(json.dumps(summary))
    return 0 if result.ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
