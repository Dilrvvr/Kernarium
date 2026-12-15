# SPDX-License-Identifier: GPL-2.0-or-later
"""Write a Deckarium progress frame to the serial console.

The image tells the app how its start goes with framed records on the console. Three
files in the Steam session's directory become records here, run as root by a path unit:
`steam-starting` and `steam-ready` (each says "now") and `steam-status`, one line that
the session replaces whole each time (kernarium-steam.py). The session's user owns that
directory, so what is read from it is checked before it is believed.
"""

import os
from pathlib import Path
import re
import shutil
import stat
import sys

STEAM_PROGRESS = Path("/run/kernarium-steam-progress")
# Unlike the notifications above, which the path unit consumes when it reports them, this
# file is state: it exists while the client that has shown Big Picture is running
# (kernarium-steam.py), and steam-shutdown reads it.
CLIENT_SHOWN = "client-shown"
STEAM_STARTING = "steam-starting"
STEAM_READY = "steam-ready"
STEAM_STATUS = "steam-status"
# Where the status file waits while it is read, so that a status written meanwhile is a new
# file that starts the path unit again.
STATUS_READING = ".steam-status.reading"

# The words of the two records the app reads besides the stages. The app lists the same
# words (DeckariumCore's SteamBootProgress.swift); a tooling test keeps the two equal.
STEAM_PHASES = ("fetch", "check", "download", "install", "launch", "offline")
# The phases whose record may state how much is done.
COUNTING_PHASES = ("fetch", "download")
DISK_ERRORS = ("old-disk", "newer-disk", "disk-repair", "disk-unreadable")
STEAM_ERRORS = ("server", "damaged", "tls", "update-needed", "disk-full", "timeout", "failed")
BOOT_ERRORS = DISK_ERRORS + STEAM_ERRORS
# A record's payload, its leading word included, is at most this long (the app drops more).
MAX_PAYLOAD = 64
RECORD_WORD = "DECKARIUM "
# Two counts, each one to ten digits, are the most a status line carries.
MAX_COUNT_DIGITS = 10
STATUS_LINE = re.compile(
    rf"steam-progress (?:{'|'.join(set(STEAM_PHASES) - set(COUNTING_PHASES))})"
    rf"|steam-progress (?:{'|'.join(COUNTING_PHASES)})(?: ([0-9]{{1,{MAX_COUNT_DIGITS}}}) ([0-9]{{1,{MAX_COUNT_DIGITS}}}))?"
    rf"|boot-error (?:{'|'.join(STEAM_ERRORS)})",
    re.ASCII,
)


def emit(record: str, fd: int = 1) -> None:
    # One tty write keeps the delimiters and payload together. Ordinary
    # console lines, including an unterminated prompt, need no coordination.
    try:
        os.write(fd, b"\x1e" + RECORD_WORD.encode("ascii") + record.encode("ascii") + b"\x1f")
    except OSError as error:
        print(f"Kernarium: could not write progress marker: {error}", file=sys.stderr, flush=True)


def status_record(data: bytes) -> str | None:
    """The record a status file's bytes name, or None for anything that is not exactly one of them.

    A line is accepted only if it is one of the allowed phases and reasons, with counts only where
    the phase counts, and fits the app's payload limit. The bytes are read once, so what is
    checked is what is emitted.
    """
    if len(data) > MAX_PAYLOAD:
        return None
    try:
        line = data.decode("ascii")
    except UnicodeDecodeError:
        return None
    line = line.removesuffix("\n")
    found = STATUS_LINE.fullmatch(line)
    if found is None or len(RECORD_WORD) + len(line) > MAX_PAYLOAD:
        return None
    if found[1] is not None:
        done, total = int(found[1]), int(found[2])
        if total == 0 or done > total:
            return None
    return line


def discard(directory: int, name: str) -> None:
    """Remove the entry `name` of the open directory, whatever it is, following no link."""
    try:
        os.unlink(name, dir_fd=directory)
    except FileNotFoundError:
        return
    except OSError:
        pass
    else:
        return
    try:
        shutil.rmtree(name, dir_fd=directory)
    except OSError as error:
        print(f"Kernarium: could not remove {name} from the progress directory: {error}",
              file=sys.stderr, flush=True)


def take_status(directory: int) -> str | None:
    """Take `steam-status` out of the session's directory and return its record, or None.

    The file is moved aside first, so that one the session writes meanwhile is a new file for
    the path unit's next run. It is then opened without following a link or waiting for a writer
    and must be a small regular file, so a link, a pipe, a directory or a large file is dropped,
    never read. Whatever it was, it is gone afterwards: a file left behind would start this
    service again at once, with the unit's rate limits off.
    """
    discard(directory, STATUS_READING)
    try:
        os.rename(STEAM_STATUS, STATUS_READING, src_dir_fd=directory, dst_dir_fd=directory)
    except FileNotFoundError:
        return None
    except OSError as error:
        print(f"Kernarium: could not take {STEAM_STATUS}: {error}", file=sys.stderr, flush=True)
        discard(directory, STEAM_STATUS)
        return None
    try:
        descriptor = os.open(STATUS_READING, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC,
                             dir_fd=directory)
    except OSError:
        discard(directory, STATUS_READING)
        return None
    try:
        info = os.fstat(descriptor)
        if not stat.S_ISREG(info.st_mode) or info.st_size > MAX_PAYLOAD:
            return None
        return status_record(os.read(descriptor, MAX_PAYLOAD + 1))
    except OSError:
        return None
    finally:
        os.close(descriptor)
        discard(directory, STATUS_READING)


def take_marker(directory: int, name: str) -> bool:
    """Remove the marker `name` and say whether it was there and is gone."""
    if not _exists(directory, name):
        return False
    discard(directory, name)
    return not _exists(directory, name)


def pending_steam_progress(directory: Path = STEAM_PROGRESS) -> None:
    """Report what the session left: its start, then its latest status, then its readiness.

    Nothing is reported after readiness: a status that is waiting with it is dropped. If
    readiness arrives after this sample, it is left for the path unit's next activation
    (readiness already pending implies start was queued).
    """
    try:
        descriptor = os.open(directory, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
    except OSError as error:
        print(f"Kernarium: could not open {directory}: {error}", file=sys.stderr, flush=True)
        return
    try:
        ready = _exists(descriptor, STEAM_READY)
        if take_marker(descriptor, STEAM_STARTING):
            emit(f"stage {STEAM_STARTING}")
        status = take_status(descriptor)
        if status is not None and not ready:
            emit(status)
        if ready and take_marker(descriptor, STEAM_READY):
            emit(f"stage {STEAM_READY}")
    finally:
        os.close(descriptor)


def _exists(directory: int, name: str) -> bool:
    try:
        os.lstat(name, dir_fd=directory)
    except FileNotFoundError:
        return False
    return True


if __name__ == "__main__":
    pending_steam_progress()
