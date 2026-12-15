#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Wait for the early splash to release DRM before starting Gamescope."""

from __future__ import annotations

import os
from pathlib import Path
import select
import signal


def main() -> None:
    Path("/run/kernarium-stop-splash").touch()
    try:
        pid = int(Path("/run/kernarium-splash.pid").read_text())
        # Open before checking the command line so a recycled PID cannot
        # redirect the signal to another process.
        splash = os.pidfd_open(pid)
    except (FileNotFoundError, ProcessLookupError):
        return

    try:
        try:
            command_line = Path(f"/proc/{pid}/cmdline").read_bytes()
        # Gone before the open, or between the open and the read.
        except (FileNotFoundError, ProcessLookupError):
            return
        if command_line and command_line.split(b"\0")[:2] != [
            b"/usr/local/libexec/kernarium-screen",
            b"--framebuffer",
        ]:
            return

        exited = select.poll()
        exited.register(splash, select.POLLIN)
        # An exiting process can lose its command line before closing DRM.
        # Wait for it, and reserve signalling for an identified splash.
        if exited.poll(10_000) or not command_line:
            return

        try:
            signal.pidfd_send_signal(splash, signal.SIGKILL)
        except ProcessLookupError:
            return
        # Exit readiness follows file cleanup, which releases DRM master.
        if not exited.poll(5_000):
            raise SystemExit("Kernarium splash did not release the display after SIGKILL")
    finally:
        os.close(splash)


if __name__ == "__main__":
    main()
