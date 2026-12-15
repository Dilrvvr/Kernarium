# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the Python feature required by the descriptor-relative FIFO fixtures."""

import os


def check():
    if os.mkfifo not in os.supports_dir_fd:
        raise SystemExit(
            "fixture preflight: Python needs os.mkfifo(dir_fd=...); use PATH=/opt/homebrew/bin:$PATH on Mac"
        )
    print("PASS fixture Python supports os.mkfifo(dir_fd=...)", flush=True)


if __name__ == "__main__":
    check()
