# SPDX-License-Identifier: GPL-2.0-or-later
"""Create a new, read-only request differing only in date and outer seal."""

import datetime
import hashlib
import os
import re
import shutil
import stat
import sys
from pathlib import Path


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def readonly(path, kind):
    mode = path.lstat().st_mode
    if not kind(mode) or mode & 0o222:
        raise ValueError("expected a read-only regular kit member")


def members(root, supplied):
    manifest = root / "SHA256SUMS"
    readonly(root, stat.S_ISDIR)
    readonly(manifest, stat.S_ISREG)
    raw = manifest.read_bytes()
    if hashlib.sha256(raw).hexdigest() != supplied:
        raise ValueError("request manifest does not match the supplied seal")
    expected = {}
    for row in raw.decode("ascii").splitlines():
        match = re.fullmatch(r"([0-9a-f]{64})  \./([A-Za-z0-9_/.-]+)", row)
        if not match:
            raise ValueError("invalid manifest row")
        sha, name = match.groups()
        if name in expected or any(part in ("", ".", "..") for part in name.split("/")):
            raise ValueError("invalid or repeated manifest member")
        expected[name] = sha
    actual = set()
    for here, dirs, files in os.walk(root, followlinks=False):
        for name in dirs:
            readonly(Path(here) / name, stat.S_ISDIR)
        for name in files:
            path = Path(here) / name
            readonly(path, stat.S_ISREG)
            if path != manifest:
                actual.add(path.relative_to(root).as_posix())
    if expected.keys() != actual or any(
        digest(root / name) != sha for name, sha in expected.items()
    ):
        raise ValueError("sealed source membership or digest differs")
    return expected


def reseal(source, seal, destination, day):
    expected = members(source, seal)
    if not re.fullmatch(r"[0-9]{8}", day):
        raise ValueError("expected a calendar day in YYYYMMDD form")
    datetime.datetime.strptime(day, "%Y%m%d")
    raw = (source / "REQUEST.env").read_bytes()
    date_fields = re.findall(rb"^RELEASE_ID=([0-9]{8})-los24-r43$", raw, re.M)
    if len(date_fields) != 1 or day.encode() <= date_fields[0]:
        raise ValueError("expected one release ID and a later calendar day")
    new = raw.replace(b"RELEASE_ID=" + date_fields[0], b"RELEASE_ID=" + day.encode(), 1)
    if destination.resolve().is_relative_to(source.resolve()):
        raise ValueError("destination cannot be inside the sealed kit")
    # copytree refuses an existing destination and retains the source file modes.
    shutil.copytree(source, destination, symlinks=True)
    request = destination / "REQUEST.env"
    manifest = destination / "SHA256SUMS"
    request.chmod(0o600)
    request.write_bytes(new)
    request.chmod(0o400)
    expected["REQUEST.env"] = digest(request)
    manifest.chmod(0o600)
    manifest.write_text("".join(f"{value}  ./{name}\n" for name, value in expected.items()))
    manifest.chmod(0o400)
    new_seal = digest(manifest)
    members(destination, new_seal)
    print(f"PASS date-only reseal {day}; SEAL={new_seal}")


if __name__ == "__main__":
    source, seal, destination, day = sys.argv[1:]
    reseal(Path(source), seal, Path(destination), day)
