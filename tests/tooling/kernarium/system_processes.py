# SPDX-License-Identifier: GPL-2.0-or-later
"""The system's processes, read in this process with `sysctl`, from the
kernel records `ps` reads.

A fixture's cleanup has to see every live process. A `ps` it must start and
then give a bound does not come back within it on a loaded host.
"""

from __future__ import annotations

import ctypes
import errno
import os
import struct
import sys
from typing import NamedTuple

_libc = ctypes.CDLL(None, use_errno=True)

# <sys/sysctl.h> and <sys/proc.h>.
_CTL_KERN = 1
_KERN_PROC = 14
_KERN_PROC_ALL = 0
_KERN_PROC_PID = 1
_KERN_PROCARGS2 = 49
_SZOMB = 5

# struct kinfo_proc of a 64-bit host: its size and the offsets of the fields
# read here (p_starttime, p_stat, p_pid, p_comm, e_ppid and e_pgid).
_RECORD = 648
_STARTTIME, _STAT, _PID, _COMM, _PPID_PGID = 0, 36, 40, 243, 560


class Process(NamedTuple):
    parent: int
    group: int
    command: str
    started: float  # on the wall clock


def _read(name: tuple[int, ...], buffer: ctypes.Array | None, size: ctypes.c_size_t) -> bool:
    mib = (ctypes.c_int * len(name))(*name)
    return _libc.sysctl(mib, len(name), buffer, ctypes.byref(size), None, ctypes.c_size_t(0)) == 0


def _records(*which: int) -> bytes:
    name = (_CTL_KERN, _KERN_PROC, *which)
    size = ctypes.c_size_t()
    while _read(name, None, size):
        # The list can grow before it is read.
        buffer = ctypes.create_string_buffer(size.value + 64 * _RECORD)
        size.value = len(buffer)
        if _read(name, buffer, size):
            return buffer.raw[: size.value]
        if ctypes.get_errno() != errno.ENOMEM:
            break
    raise OSError(ctypes.get_errno(), "the process list")


def _arguments(pid: int, buffer: ctypes.Array) -> str | None:
    """The argument vector joined by spaces, as `ps` shows it; None for a
    process that does not give it (another user's, or one that is ending)."""
    size = ctypes.c_size_t(len(buffer))
    if not _read((_CTL_KERN, _KERN_PROCARGS2, pid), buffer, size):
        return None
    data = ctypes.string_at(buffer, size.value)
    count = int.from_bytes(data[:4], sys.byteorder)
    # The executable's path and its padding come before the first argument.
    _, _, rest = data[4:].partition(b"\0")
    return os.fsdecode(b" ".join(rest.lstrip(b"\0").split(b"\0")[:count]))


def live(only: int | None = None) -> dict[int, Process]:
    """The processes that run or are ending, zombies left out: all of them, or
    `only`. One that gives no arguments shows its name in brackets."""
    data = _records(_KERN_PROC_ALL) if only is None else _records(_KERN_PROC_PID, only)
    buffer = ctypes.create_string_buffer(os.sysconf("SC_ARG_MAX"))
    processes = {}
    for at in range(0, len(data), _RECORD):
        record = data[at : at + _RECORD]
        if record[_STAT] == _SZOMB:
            continue
        seconds, microseconds = struct.unpack_from("=qi", record, _STARTTIME)
        (pid,) = struct.unpack_from("=i", record, _PID)
        parent, group = struct.unpack_from("=ii", record, _PPID_PGID)
        name = record[_COMM : _COMM + 17].partition(b"\0")[0]
        command = _arguments(pid, buffer) or f"({os.fsdecode(name)})"
        processes[pid] = Process(parent, group, command, seconds + microseconds / 1e6)
    return processes
