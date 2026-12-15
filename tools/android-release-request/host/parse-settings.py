# SPDX-License-Identifier: GPL-2.0-or-later
"""Read the private settings once, emit plain assignments for export."""

import os
import re
import stat
import sys

NAMES = (
    "REMOTE_ALIAS",
    "REMOTE_WORK",
    "REMOTE_TREE",
    "REMOTE_PRODUCER",
    "REMOTE_SYNC",
    "REMOTE_CONVERTER",
    "REMOTE_SDK",
    "COORDINATOR_KEY_PARENT",
    "SIGNING_CERTIFICATE_INVENTORY",
    "LOCAL_JOB_LOCK",
    "GLOBAL_BUILD_LEDGER",
)

try:
    with os.fdopen(
        os.open(sys.argv[1], os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK), "r", encoding="ascii"
    ) as stream:
        mode = os.fstat(stream.fileno())
        if (
            not stat.S_ISREG(mode.st_mode)
            or stat.S_IMODE(mode.st_mode) != 0o600
            or mode.st_uid != os.getuid()
        ):
            raise ValueError("expected an owner-only regular file")
        text = stream.read(16385)
except (OSError, UnicodeError, ValueError) as error:
    raise SystemExit(f"invalid private settings file ({type(error).__name__})") from None
if len(text) > 16384:
    raise SystemExit("private settings are too long")
values = {}
for number, line in enumerate(text.splitlines(), 1):
    match = re.fullmatch(r"([A-Z_]+)='([A-Za-z0-9_./-]+)'", line)
    if not match or match[1] not in NAMES or match[1] in values:
        raise SystemExit(f"invalid, extra or repeated settings entry at line {number}")
    name, value = match.groups()
    if name == "REMOTE_ALIAS":
        valid = re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*", value)
    else:
        valid = (
            re.fullmatch(r"(/[A-Za-z0-9._-]+)+", value)
            and ".." not in value
            and "." not in value.split("/")
        )
    if not valid:
        raise SystemExit(f"invalid literal binding for {name}")
    values[name] = value
if values.keys() != set(NAMES):
    raise SystemExit("expected exactly eleven settings")
for name in NAMES:
    print(f"{name}={values[name]}")
