#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Boot the freestanding PAuth probe and require the selected arm to pass."""

from __future__ import annotations

import argparse
import pathlib
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "support"))

from guest import ConsoleProcess, emulator_arguments  # noqa: E402

MARKERS = {
    "before": "PAuth BEFORE traps=5",
    "after": "PAuth PASS fork=same exec=changed reset=verified",
}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--emulator", required=True, type=pathlib.Path)
    parser.add_argument("--rootfs", required=True, type=pathlib.Path)
    parser.add_argument("--engine", choices=("jit", "gadgets"), required=True)
    parser.add_argument("--expect", choices=MARKERS, required=True)
    parser.add_argument("--data-tbi", choices=("on", "off"), default="on")
    parser.add_argument("--probe", required=True, type=pathlib.Path)
    parser.add_argument("--compat", type=pathlib.Path)
    parser.add_argument("--timeout", type=int, default=240)
    args = parser.parse_args()
    if args.expect == "after" and args.compat is None:
        parser.error("--compat is required for the after arm")
    emulator = args.emulator.resolve()
    files = () if args.compat is None else (("/pauth-compat", args.compat.resolve()),)
    command = emulator_arguments(
        emulator,
        args.rootfs.resolve(),
        "1G",
        (
            "ncpus=2",
            "console=tty0",
            "console=ttyS0",
            f"PAUTH_PROBE_ARM={args.expect}",
            f"PAUTH_PROBE_TBI={args.data_tbi}",
        ),
        engine=args.engine,
        guest_files=files,
    )
    options = command.index(str(emulator)) + 1
    command[options:options] = [
        f"--guest-init={args.probe.resolve()}",
        "--audio-output=null",
        "--no-network",
        "--guest-top-byte-ignore" if args.data_tbi == "on" else "--guest-no-top-byte-ignore",
    ]
    with ConsoleProcess(command) as guest:
        exited = guest.wait_for_exit(args.timeout)
        output = guest.output()
        print(output, end="")
        if not exited:
            raise RuntimeError("PAuth probe timed out")
        if guest.return_code != 0:
            raise RuntimeError(f"PAuth probe exited with status {guest.return_code}")
        if MARKERS[args.expect] not in output.splitlines():
            raise RuntimeError(f"PAuth probe did not report {MARKERS[args.expect]!r}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
