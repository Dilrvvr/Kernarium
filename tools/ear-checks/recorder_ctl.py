#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Send one command to the recorder's control socket and print its answer.

    recorder_ctl.py --socket PATH status
    recorder_ctl.py --socket PATH authorize
    recorder_ctl.py --socket PATH start --dir DIR [--device ID] [--ttl SECONDS]
    recorder_ctl.py --socket PATH front BUNDLE|none [--ttl SECONDS]
    recorder_ctl.py --socket PATH mark LABEL
    recorder_ctl.py --socket PATH stop
    recorder_ctl.py --socket PATH quit

`authorize` is the one command that makes macOS ask for the Camera and
Microphone permission; run it only when someone is at the Mac to answer.
Exit status: 0 the recorder said ok, 1 it refused, 2 the socket cannot be used.
"""

from __future__ import annotations

import argparse
import json
import sys

import ear_driver


def build_message(options: argparse.Namespace) -> dict:
    """The command object for the parsed arguments."""
    message: dict = {"cmd": options.command}
    if options.command == "start":
        message.update(dir=options.dir, allow=sorted(ear_driver.ALLOWED_FRONT), ttl_s=options.ttl)
        if options.device:
            message["device"] = options.device
    elif options.command == "front":
        message.update(
            bundle=None if options.bundle == "none" else options.bundle, ttl_s=options.ttl
        )
    elif options.command == "mark":
        message["label"] = options.label
    return message


def parse_arguments(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--socket", required=True, help="the recorder's control socket")
    commands = parser.add_subparsers(dest="command", required=True)
    for name in ("status", "authorize", "stop", "quit"):
        commands.add_parser(name)
    start = commands.add_parser("start")
    start.add_argument("--dir", required=True, help="the folder the recorder writes into")
    start.add_argument("--device", help="the wired device's capture identifier")
    start.add_argument("--ttl", type=float, default=ear_driver.RECORDER_TTL_S)
    front = commands.add_parser("front")
    front.add_argument("bundle", help="the application in front, or none")
    front.add_argument("--ttl", type=float, default=ear_driver.RECORDER_TTL_S)
    commands.add_parser("mark").add_argument("label")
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
