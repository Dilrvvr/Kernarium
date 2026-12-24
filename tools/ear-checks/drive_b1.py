#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Driver of ear check B1, the card hand-over, on the test iPad (sound-only).

Precondition: VoiceOver is already turned ON as a separate, named step of the
device round. This driver never opens iOS Settings, never takes a device
screenshot, never reads a whole accessibility tree outside our two apps, and
never changes VoiceOver or any other setting.

What proves VoiceOver is on in B1: `wait-card` waits narrowly for the element
`screen-reader-card` inside Andarium. In the app, `evaluateScreenReaderCard()`
(`Andarium/Andarium/Shared/AppModel+ScreenReader.swift`) guards presentation on
`offersScreenReader && voiceOverRunning()` and clears `reader.card` otherwise;
in the live app `voiceOverRunning` is `{ UIAccessibility.isVoiceOverRunning }`
(`Andarium/Andarium/Shared/Model.swift`). This is a post-launch in-app proof
(requiring Android booted and TalkBack installed and off), because
`AutomationHost.swift` exposes no pre-launch VoiceOver boolean query.

The sound to judge is the clip from `launch` to the end of `hand-over-pad`,
with the expectation `b1-card-handover-<language>` of `ear_compare.py`.

    drive_b1.py --language zh-Hans --guest NAME --out DIR            (a dry run)
    drive_b1.py --language zh-Hans --guest NAME --out DIR --execute \\
        --recorder-socket PATH --recorder-dir DIR --capture-device ID

`--language` also sets the language of Andarium and of the new guest (launch
arguments, this launch only); the words VoiceOver itself adds stay in the
iPad's language.

A dry run validates every command against the kit's parser and runs the plan on a
virtual clock; it touches no device and no recorder. `--out DIR` must not exist
yet (created exclusively mode 0700). `--execute` uses the device the kit's own
environment names and a running recorder, and needs `--capture-device`: the
wired iPad's AVFoundation capture identifier, which is not its UDID. The capture
identifier is never printed or logged.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import ear_driver
import ear_files
from ear_driver import ANDARIUM, SPRINGBOARD, Step, kit_step, pad_step, recorder_step

CHECK = "B1"
EXPECTATIONS = {"en": "b1-card-handover-en", "zh-Hans": "b1-card-handover-zh-hans"}
CARD = "screen-reader-card"
CARD_TURN_ON = "screen-reader-card-turn-on"
ACTIVATE_KEY = ("key", "space", "--modifiers", "control,option")
CARD_WAIT_S = 150
# Measured on an iPad mini 6 a kit command and its foreground probes take about 10 s,
# so a run with a slow first boot passes the general 180 s.
RECORD_MAX_S = 300.0
CARD_READ_S = 15.0
FOCUS_S = 4.0
HAND_OVER_S = 14.0
CLIP_FIRST, CLIP_LAST = "launch", "hand-over-pad"


def plan(language: str, guest: str, out: Path) -> list[Step]:
    """B1 plan: no Settings, no screenshots, no tree dump, cleanup only what launched."""
    del out
    guest_env = f"ANDARIUM_GUEST_INSTANCE={guest}"
    return [
        kit_step("ping", "ping"),
        recorder_step("recorder-start", "start"),
        kit_step(
            "launch",
            "launch",
            "--env",
            guest_env,
            "--env",
            "ANDARIUM_ERASE=1",
            "--env",
            "ANDARIUM_START=normal",
            "--arg=-AppleLanguages",
            f"--arg=({language})",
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
        kit_step(
            "end-andarium",
            "terminate",
            bundle=ANDARIUM,
            front=SPRINGBOARD,
            cleanup=True,
            requires="launch",
        ),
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
            requires="launch",
        ),
        kit_step(
            "end-andarium-again",
            "terminate",
            bundle=ANDARIUM,
            front=SPRINGBOARD,
            cleanup=True,
            requires="launch",
        ),
    ]


def parse_arguments(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--language", required=True, choices=sorted(EXPECTATIONS))
    parser.add_argument("--guest", required=True, help="the test guest's name")
    parser.add_argument(
        "--out", required=True, type=Path, help="new private folder (must not exist)"
    )
    parser.add_argument(
        "--execute", action="store_true", help="drive the device (default: dry run)"
    )
    parser.add_argument("--recorder-socket", help="the recorder's control socket (--execute)")
    parser.add_argument("--recorder-dir", help="new folder the recorder creates (--execute)")
    parser.add_argument(
        "--capture-device",
        help="the wired iPad's AVFoundation capture identifier, not its UDID (--execute)",
    )
    options = parser.parse_args(argv)
    if not ear_driver.GUEST_NAME.fullmatch(options.guest):
        parser.error("--guest is 1 to 64 letters, digits, - or _")
    needed = (options.recorder_socket, options.recorder_dir, options.capture_device)
    if options.execute and not all(needed):
        parser.error("--execute needs --recorder-socket, --recorder-dir and --capture-device")
    return options


def main(argv: list[str]) -> int:
    options = parse_arguments(argv)
    steps = plan(options.language, options.guest, options.out)
    problems = ear_driver.validate_plan(steps)
    if problems:
        print("\n".join(problems), file=sys.stderr)
        return 2
    try:
        folder = ear_files.RunFolder(options.out)
    except OSError as error:
        print(
            f"drive_b1: cannot create fresh output directory {options.out}: {error}",
            file=sys.stderr,
        )
        return 2
    if options.execute:
        capture_device = options.capture_device
        clock: ear_driver.Clock = ear_driver.RealClock()
        transport: ear_driver.Transport = ear_driver.KitTransport()
        recorder: ear_driver.Recorder = ear_driver.SocketRecorder(options.recorder_socket)
        recorder_dir = options.recorder_dir
        use_keepalive = True
    else:
        capture_device = options.capture_device or ear_driver.DRY_CAPTURE_DEVICE
        clock = ear_driver.VirtualClock()
        transport = ear_driver.DryTransport(clock)
        recorder = ear_driver.DryRecorder(clock)
        recorder_dir = str(folder.path / "recorder")  # the recorder's own new folder
        use_keepalive = False
    runner = ear_driver.StepRunner(
        steps,
        transport,
        recorder,
        clock,
        folder,
        recorder_dir,
        capture_device=capture_device,
        max_duration_s=RECORD_MAX_S,
        use_keepalive=use_keepalive,
    )
    result = runner.run()
    summary = {
        "check": CHECK,
        "mode": "execute" if options.execute else "dry-run",
        "run_id": result.run_id,
        "device_digest": ear_driver.device_digest(capture_device),
        "steps": len(result.records),
        "ok": result.ok,
        "failed": result.failed,
        "clip": {
            "first": CLIP_FIRST,
            "through": CLIP_LAST,
            "step": ear_driver.window_label(CLIP_FIRST, CLIP_LAST),
            "expect": EXPECTATIONS[options.language],
        },
    }
    print(json.dumps(summary))
    return 0 if result.ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
