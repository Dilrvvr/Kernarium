#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Send one command by hand to the sound-only recorder's control socket.

Runs started through this manual helper are ALWAYS marked `"manual": true` so
that `ear_clock.py` and `ear_compare.py` refuse them as automated evidence.

    recorder_ctl.py --socket PATH status
    recorder_ctl.py --socket PATH authorize
    recorder_ctl.py --socket PATH start --dir DIR --device ID [--run-id ID] \\
        [--max-duration SECONDS] [--lease SECONDS]
    recorder_ctl.py --socket PATH heartbeat --run-id ID
    recorder_ctl.py --socket PATH mark LABEL [--run-id ID]
    recorder_ctl.py --socket PATH stop [--run-id ID]
    recorder_ctl.py --socket PATH quit

`authorize` is the one command that makes macOS ask for the Camera and
Microphone permission; run it only when someone is at the Mac to answer.
Exit status: 0 the recorder said ok, 1 it refused, 2 the socket cannot be used.
"""

from __future__ import annotations

import argparse
import json
import sys
import uuid

import ear_driver


def build_message(options: argparse.Namespace) -> dict:
    """The command object for the parsed arguments."""
    message: dict = {"cmd": options.command}
    if options.command == "start":
        run_id = options.run_id or f"ctl-{uuid.uuid4().hex[:16]}"
        message.update(
            dir=options.dir,
            device=options.device,
            run_id=run_id,
            max_duration_s=options.max_duration,
            lease_s=options.lease,
            manual=True,  # Manual helper runs are never accepted as evidence.
        )
    elif options.command == "heartbeat":
        message["run_id"] = options.run_id
    elif options.command == "mark":
        message["label"] = options.label
        if options.run_id:
            message["run_id"] = options.run_id
    elif options.command == "stop":
        if options.run_id:
            message["run_id"] = options.run_id
    return message


def parse_arguments(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--socket", required=True, help="the recorder's control socket")
    commands = parser.add_subparsers(dest="command", required=True)
    for name in ("status", "authorize", "quit"):
        commands.add_parser(name)
    start = commands.add_parser("start")
    start.add_argument("--dir", required=True, help="new private folder the recorder creates")
    start.add_argument("--device", required=True, help="the wired device's capture identifier")
    start.add_argument("--run-id", help="run identifier (generated with ctl- prefix if omitted)")
    start.add_argument("--max-duration", type=float, default=ear_driver.RECORDER_MAX_DURATION_S)
    start.add_argument("--lease", type=float, default=ear_driver.RECORDER_LEASE_S)
    heartbeat = commands.add_parser("heartbeat")
    heartbeat.add_argument("--run-id", required=True)
    mark = commands.add_parser("mark")
    mark.add_argument("label")
    mark.add_argument("--run-id")
    stop = commands.add_parser("stop")
    stop.add_argument("--run-id")
    return parser.parse_args(argv)


def main(argv: list[str]) -> int:
    options = parse_arguments(argv)
    try:
        reply = ear_driver.SocketRecorder(options.socket).command(build_message(options))
    except (OSError, ValueError) as error:
        print(f"recorder_ctl: {error}", file=sys.stderr)
        return 2
    print(json.dumps(reply, ensure_ascii=False))
    return 0 if reply.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
