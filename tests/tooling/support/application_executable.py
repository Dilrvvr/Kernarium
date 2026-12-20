# SPDX-License-Identifier: GPL-2.0-or-later
"""A minimal application executable for the tooling tests of the archive checks.

`scripts/check-release-archive.py` requires the executable of the application
to be a Mach-O, so a fixture application that must pass has one. It is a thin
arm64 Mach-O of a header and load commands alone (by default one for libSystem
and one for LocalAuthentication, which the application's code loads for Face ID,
and none of Bluetooth), linked in the two-level namespace, with no code: the
checks read only its header and load commands.
"""

from __future__ import annotations

import struct

MH_MAGIC_64 = 0xFEEDFACF
MH_EXECUTE = 0x2
MH_TWOLEVEL = 0x80
CPU_TYPE_ARM64 = 0x0100000C
LC_LOAD_DYLIB = 0x0C
CORE_BLUETOOTH = "/System/Library/Frameworks/CoreBluetooth.framework/CoreBluetooth"
LIBSYSTEM = "/usr/lib/libSystem.B.dylib"
LOCAL_AUTHENTICATION = (
    "/System/Library/Frameworks/LocalAuthentication.framework/LocalAuthentication"
)
# What the application's Info.plist carries for Face ID: the text of the project (a test holds it equal).
FACE_ID_KEY = "NSFaceIDUsageDescription"
FACE_ID_TEXT = (
    "Andarium uses Face ID only when you turn on Face ID in Android, "
    "so that apps in the virtual machine can check it's you."
)


def library_command(name: str, command: int = LC_LOAD_DYLIB) -> bytes:
    """One load command that names a dependency by its install name."""
    raw = name.encode() + b"\0"
    raw += b"\0" * (-len(raw) % 8)
    return struct.pack("<IIIIII", command, 24 + len(raw), 24, 2, 0x10000, 0x10000) + raw


def executable(
    libraries: tuple[str, ...] = (LIBSYSTEM, LOCAL_AUTHENTICATION), subtype: int = 0
) -> bytes:
    """A thin arm64 executable that loads `libraries`, in the two-level namespace."""
    commands = b"".join(library_command(name) for name in libraries)
    header = struct.pack(
        "<IiiIIIII",
        MH_MAGIC_64,
        CPU_TYPE_ARM64,
        subtype,
        MH_EXECUTE,
        len(libraries),
        len(commands),
        MH_TWOLEVEL,
        0,
    )
    return header + commands
