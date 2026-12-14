# SPDX-License-Identifier: GPL-2.0-or-later
"""The system's processes, read in this process with `sysctl`, from the
kernel records `ps` reads.

A fixture's cleanup has to see every live process. A `ps` it must start and
then give a bound does not come back within it on a loaded host.

The cleanup signals by the pids, parents and groups read here, at the offsets
of one record layout. So before the first result this process's own record is
compared with what the process knows of itself, and `LayoutError` is raised
when they differ.
"""

from __future__ import annotations

import ctypes
import errno
import functools
import os
import struct
import sys
import time
from typing import NamedTuple

_libc = ctypes.CDLL(None, use_errno=True)

# <sys/sysctl.h> and <sys/proc.h>.
_CTL_KERN = 1
_KERN_PROC = 14
_KERN_PROC_ALL = 0
_KERN_PROC_PID = 1
_KERN_PROCARGS2 = 49
_SRUN = 2
_SZOMB = 5
# <sys/param.h>: what the kernel keeps of an executable's name.
_MAXCOMLEN = 16

# struct kinfo_proc of a 64-bit host: its size and the offsets of the fields
# read here (p_starttime, p_stat, p_pid, p_comm, e_ppid and e_pgid).
_RECORD = 648
_STARTTIME, _STAT, _PID, _COMM, _PPID, _PGID = 0, 36, 40, 243, 560, 564

# The greatest age believed of this process, and how far the wall clock may
# have been set back since it started, in seconds.
_OLDEST, _SET_BACK = 7 * 24 * 3600, 2


class LayoutError(RuntimeError):
    """The kernel's record is not laid out as the offsets here say. No caller
    catches it: nothing is signalled on what such a record holds."""


class Process(NamedTuple):
    parent: int
    group: int
    command: str
    started: float  # on the wall clock


def _check(held: bool, what: str) -> None:
    if not held:
        raise LayoutError(f"process record layout check failed: {what}")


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
            data = buffer.raw[: size.value]
            _check(
                len(data) % _RECORD == 0,
                f"{len(data)} bytes are not a whole number of {_RECORD}-byte records",
            )
            return data
        if ctypes.get_errno() != errno.ENOMEM:
            break
    raise OSError(ctypes.get_errno(), "the process list")


@functools.cache  # a failed check raises and is made again
def _check_layout() -> None:
    """This process's own record, at the offsets, against what the process
    knows of itself."""
    me = os.getpid()
    parents = {os.getppid()}
    # More than a record of any size, so that the kernel says how long one is.
    buffer = ctypes.create_string_buffer(4096)
    size = ctypes.c_size_t(len(buffer))
    if not _read((_CTL_KERN, _KERN_PROC, _KERN_PROC_PID, me), buffer, size):
        raise OSError(ctypes.get_errno(), "this process's record")
    record = buffer.raw[: size.value]
    parents.add(os.getppid())  # the parent can end meanwhile
    _check(len(record) == _RECORD, f"one record is {len(record)} bytes, not {_RECORD}")
    (pid,) = struct.unpack_from("=i", record, _PID)
    _check(pid == me, f"its pid is {pid}, not {me}")
    (parent,) = struct.unpack_from("=i", record, _PPID)
    _check(parent in parents, f"its parent is {parent}, not {os.getppid()}")
    (group,) = struct.unpack_from("=i", record, _PGID)
    _check(group == os.getpgrp(), f"its group is {group}, not {os.getpgrp()}")
    _check(record[_STAT] == _SRUN, f"its status is {record[_STAT]}, not running")
    seconds, microseconds = struct.unpack_from("=qi", record, _STARTTIME)
    age = time.time() - seconds - microseconds / 1e6
    _check(
        0 <= microseconds < 1_000_000 and -_SET_BACK <= age <= _OLDEST,
        f"its start time is {seconds} s and {microseconds} us",
    )
    path = ctypes.create_string_buffer(4096)  # PROC_PIDPATHINFO_MAXSIZE
    length = _libc.proc_pidpath(me, path, len(path))
    _check(length > 0, "no path of this process's executable to compare its name with")
    expected = os.path.basename(path.raw[:length])[:_MAXCOMLEN]
    name = record[_COMM : _COMM + _MAXCOMLEN + 1].partition(b"\0")[0]
    _check(name == expected, f"its name is {name!r}, not {expected!r}")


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
    _check_layout()
    data = _records(_KERN_PROC_ALL) if only is None else _records(_KERN_PROC_PID, only)
    buffer = ctypes.create_string_buffer(os.sysconf("SC_ARG_MAX"))
    processes = {}
    for at in range(0, len(data), _RECORD):
        record = data[at : at + _RECORD]
        if record[_STAT] == _SZOMB:
            continue
        seconds, microseconds = struct.unpack_from("=qi", record, _STARTTIME)
        (pid,) = struct.unpack_from("=i", record, _PID)
        (parent,) = struct.unpack_from("=i", record, _PPID)
        (group,) = struct.unpack_from("=i", record, _PGID)
        name = record[_COMM : _COMM + _MAXCOMLEN + 1].partition(b"\0")[0]
        command = _arguments(pid, buffer) or f"({os.fsdecode(name)})"
        processes[pid] = Process(parent, group, command, seconds + microseconds / 1e6)
    return processes
