# SPDX-License-Identifier: GPL-2.0-or-later
"""Best-effort stack evidence from a launcher owned by an integration row."""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

SAMPLE = "/usr/bin/sample"
SAMPLE_TIMEOUT = 8
OUTPUT_TIMEOUT = 1
EXCERPT_BYTES = 64 * 1024


def copy_sample(report: Path, destination: Path) -> None:
    """Keep available sample evidence without changing the row's result."""
    try:
        shutil.copyfile(report, destination)
    except OSError:
        pass


def emit_sample(message: str) -> None:
    try:
        try:
            descriptor = sys.stderr.fileno()
        except (AttributeError, OSError, ValueError):
            descriptor = None
        if isinstance(descriptor, int):
            # A log collector can stop reading while its descriptor is open.
            subprocess.run(
                ["/bin/cat"],
                input=(message + "\n").encode(errors="replace"),
                stdout=descriptor,
                stderr=subprocess.DEVNULL,
                timeout=OUTPUT_TIMEOUT,
                check=False,
            )
        else:
            print(message, file=sys.stderr, flush=True)
    except (OSError, ValueError, subprocess.TimeoutExpired):
        pass


def sample_launcher(process: subprocess.Popen | None, report: Path) -> None:
    """Sample the live child and copy a bounded excerpt to the row's output."""
    if process is None or process.poll() is not None:
        return
    try:
        result = subprocess.run(
            [SAMPLE, str(process.pid), "1", "-file", str(report)],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=SAMPLE_TIMEOUT,
            check=False,
        )
        if result.returncode == 0:
            with report.open("rb") as stream:
                excerpt = stream.read(EXCERPT_BYTES)
            message = f"{report.name}: launcher sample\n{excerpt.decode(errors='ignore')}"
            message += f"\nFull launcher sample: {report}"
        else:
            message = f"{report.name}: sample exited with status {result.returncode}"
    except (OSError, subprocess.TimeoutExpired) as error:
        message = f"{report.name}: sample unavailable ({type(error).__name__})"
    emit_sample(message)
