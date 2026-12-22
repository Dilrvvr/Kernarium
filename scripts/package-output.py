#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Say where a package may be published, and remove only what the packaging script wrote.

Kernarium/scripts/package-ios-frameworks.sh replaces its output folder as a whole, so a
folder a caller names by mistake would go with everything in it.

``check --keep DIR... DESTINATION`` prints the real path to publish to. It fails when the
destination is not a folder, is or lies above one of the folders to keep or the home
folder, or holds anything but XCFrameworks the script writes or wrote. A destination that
is a symbolic link is judged by what it names; publishing replaces the link.

``discard --made DEVICE:INODE FOLDER`` removes a stage. The folder the run made goes as it
is. Any other folder at that name is the one a publication replaced: it goes only if it
holds nothing else, and is otherwise kept and named.
"""

from __future__ import annotations

import argparse
import os
import pwd
import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import packaged_runtime as record  # noqa: E402

# The archives beside the frameworks, each slice a libuml_*.a with its headers.
ARCHIVES = frozenset({"HostBattery", "HostVideoEncoder"})
# Published until the storage and compression products were retired.
RETIRED = frozenset({"GPTFDisk", "LibZstd"})
SLICES = frozenset({"ios-arm64", "ios-arm64-simulator"})
# Finder leaves it in a folder that was looked at.
FINDER = ".DS_Store"


class Refused(Exception):
    pass


def real_destination(text: str) -> str:
    """The destination with every link, `.` and `..` resolved, but for a link it itself is."""
    path = text.rstrip("/") or "/"
    head, tail = os.path.split(path)
    if tail in ("", ".", ".."):
        return os.path.realpath(path)
    return os.path.join(os.path.realpath(head or "."), tail)


def holds(destination: str, kept: str) -> bool:
    """Whether `destination` is the folder `kept` or one above it, however either is spelled."""
    folder = Path(os.path.realpath(kept))
    for candidate in (folder, *folder.parents):
        try:
            if os.path.samefile(candidate, destination):
                return True
        except OSError:
            continue
    return False


def entries(folder: str) -> list[os.DirEntry]:
    with os.scandir(folder) as found:
        return sorted(
            (
                entry
                for entry in found
                if not (entry.name == FINDER and entry.is_file(follow_symlinks=False))
            ),
            key=lambda entry: entry.name,
        )


def of_slice(part: os.DirEntry, name: str) -> bool:
    """Whether the entry of a slice is one of the XCFramework `name`."""
    if name in ARCHIVES:
        if part.name == "Headers":
            return part.is_dir(follow_symlinks=False)
        return (
            part.name.startswith("libuml_")
            and part.name.endswith(".a")
            and part.is_file(follow_symlinks=False)
        )
    if not part.is_dir(follow_symlinks=False):
        return False
    if part.name == "dSYMs":
        return all(symbols.name == f"{name}.framework.dSYM" for symbols in entries(part.path))
    return part.name == f"{name}.framework"


def foreign(folder: str) -> str | None:
    """The first entry of a package folder that the packaging script did not write."""
    for entry in entries(folder):
        name, suffix = os.path.splitext(entry.name)
        if (
            suffix != ".xcframework"
            or not (record.is_packaged_framework(name) or name in ARCHIVES | RETIRED)
            or not entry.is_dir(follow_symlinks=False)
            or not os.path.isfile(os.path.join(entry.path, "Info.plist"))
        ):
            return entry.name
        for part in entries(entry.path):
            if part.name == "Info.plist":
                continue
            if part.name not in SLICES or not part.is_dir(follow_symlinks=False):
                return f"{entry.name}/{part.name}"
            for inner in entries(part.path):
                if not of_slice(inner, name):
                    return f"{entry.name}/{part.name}/{inner.name}"
    return None


def check(text: str, kept: list[str]) -> str:
    destination = real_destination(text)
    if not os.path.exists(destination):
        return destination
    if not os.path.isdir(destination):
        raise Refused(f"{destination} is not a folder")
    home = [os.environ.get("HOME"), pwd.getpwuid(os.getuid()).pw_dir]
    for folder in [*kept, *filter(None, home)]:
        if holds(destination, folder):
            raise Refused(
                f"{destination} is or holds {os.path.realpath(folder)}, which publishing "
                "would replace"
            )
    found = foreign(destination)
    if found is not None:
        raise Refused(
            f"{destination} holds {found}, which this script did not write; publishing would "
            "replace the folder. Name a new or empty folder, or one that holds a package"
        )
    return destination


def discard(folder: str, made: str) -> None:
    if os.path.islink(folder):
        os.unlink(folder)
        return
    if not os.path.lexists(folder):
        return
    status = os.stat(folder)
    if f"{status.st_dev}:{status.st_ino}" != made:
        found = foreign(folder) if os.path.isdir(folder) else os.path.basename(folder)
        if found is not None:
            print(
                f"package-output: kept what publishing replaced, at {folder}: it holds {found}, "
                "which the packaging script did not write",
                file=sys.stderr,
            )
            return
    shutil.rmtree(folder)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    actions = parser.add_subparsers(dest="action", required=True)
    checking = actions.add_parser("check")
    checking.add_argument("--keep", action="append", default=[])
    checking.add_argument("destination")
    discarding = actions.add_parser("discard")
    discarding.add_argument("--made", required=True)
    discarding.add_argument("folder")
    options = parser.parse_args(argv)
    try:
        if options.action == "check":
            print(check(options.destination, options.keep))
        else:
            discard(options.folder, options.made)
    except (Refused, OSError) as error:
        print(f"package-output: error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
