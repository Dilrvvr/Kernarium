#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The files the ear checks create, and the clock of their time limits.

`RunFolder` is the only place in these tools that creates a file. It makes a
folder that did not exist, and in it files that did not exist (`O_CREAT` with
`O_EXCL`, through the folder's own descriptor, bare names). Nothing is removed,
truncated, replaced or re-moded: a path a caller names, other than a new
folder, is only read.

`limit_ns` is the clock of every time limit. It goes on while the Mac sleeps
(`CLOCK_MONOTONIC_RAW`, clock_gettime(3)). `time.monotonic_ns` stops during
sleep; it only lines the driver's step times up with the recorder's sound.
"""

from __future__ import annotations

import io
import json
import os
import time
import weakref
from pathlib import Path
from typing import Any


def limit_ns() -> int:
    """Nanoseconds on the clock of time limits: sleep counts."""
    return time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW)


class RunFolder:
    """A private folder (0700) this run has just made, and the files it makes there (0600)."""

    def __init__(self, path: str | os.PathLike[str]) -> None:
        self.path = Path(path)
        os.mkdir(self.path, 0o700)  # fails if anything has that name
        self._fd = os.open(self.path, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        weakref.finalize(self, os.close, self._fd)
        os.fchmod(self._fd, 0o700)

    def create(self, name: str) -> io.BufferedWriter:
        """A new file in this folder, open for writing."""
        if name in ("", ".", "..") or os.path.basename(name) != name:
            raise ValueError(f"not a bare file name: {name!r}")
        flags = os.O_CREAT | os.O_EXCL | os.O_WRONLY | os.O_NOFOLLOW
        fd = os.open(name, flags, 0o600, dir_fd=self._fd)
        os.fchmod(fd, 0o600)
        return os.fdopen(fd, "wb")

    def create_text(self, name: str) -> io.TextIOWrapper:
        return io.TextIOWrapper(self.create(name), encoding="utf-8")

    def write(self, name: str, data: bytes | str) -> Path:
        with self.create(name) as handle:
            handle.write(data.encode("utf-8") if isinstance(data, str) else data)
        return self.path / name

    def write_json(self, name: str, value: Any) -> Path:
        return self.write(name, json.dumps(value, ensure_ascii=False, indent=2) + "\n")
