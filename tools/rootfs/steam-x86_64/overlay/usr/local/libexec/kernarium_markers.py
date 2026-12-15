# SPDX-License-Identifier: GPL-2.0-or-later
"""Write a Deckarium progress frame to the serial console."""

import os
from pathlib import Path
import sys

STEAM_PROGRESS = Path("/run/kernarium-steam-progress")
# Unlike the notifications above, which the path unit consumes when it reports them, this
# file is state: it exists while the client that has shown Big Picture is running
# (kernarium-steam.py), and steam-shutdown reads it.
CLIENT_SHOWN = "client-shown"


def emit(record: str, fd: int = 1) -> None:
    # One tty write keeps the delimiters and payload together. Ordinary
    # console lines, including an unterminated prompt, need no coordination.
    try:
        os.write(fd, b"\x1eDECKARIUM " + record.encode("ascii") + b"\x1f")
    except OSError as error:
        print(f"Kernarium: could not write progress marker: {error}", file=sys.stderr, flush=True)


def pending_steam_progress(directory: Path = STEAM_PROGRESS) -> None:
    # If readiness arrives after this sample, leave it for the path unit's
    # next activation. Readiness already pending implies start was queued.
    ready = os.path.lexists(directory / "steam-ready")
    stages = ("steam-starting", "steam-ready") if ready else ("steam-starting",)
    for stage in stages:
        try:
            (directory / stage).unlink()
        except FileNotFoundError:
            continue
        emit(f"stage {stage}")


if __name__ == "__main__":
    pending_steam_progress()
