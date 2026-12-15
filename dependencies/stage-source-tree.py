#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Write the committed contents of a Git tree into an empty directory.

A checkout applies the live repository's attributes and configuration to what
it writes: a working-tree encoding, an end-of-line conversion, an ident
expansion or a smudge filter changes bytes the tree does not hold, and a
different checkout of the same tree then builds a different library. This
reads each object as it is stored and writes those bytes, with the mode (644
or 755) and the link target the tree records, so the result is a function of
the tree alone. A submodule entry becomes an empty directory, as a checkout
leaves it.

The tree ID is the caller's verified ID, and nothing the repository says about
an object is trusted by name. Replacement refs are off for every read, and
every object that is read, the tree, each subtree and each blob, is hashed
and must match the ID that named it: a replacement ref, a graft, an alternate
object store or a damaged object cannot change what is staged.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import hashlib
import os
import re
import subprocess
import sys
from pathlib import Path


# Nothing of the caller's or the host's Git configuration reaches the reader,
# which reads no attribute, and no replacement ref applies to it.
ENVIRONMENT = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
ENVIRONMENT.update(
    GIT_CONFIG_GLOBAL=os.devnull,
    GIT_CONFIG_SYSTEM=os.devnull,
    GIT_CONFIG_NOSYSTEM="1",
    GIT_NO_REPLACE_OBJECTS="1",
    GIT_TERMINAL_PROMPT="0",
)
OBJECT_ID = re.compile(r"^(?:[0-9a-f]{40}|[0-9a-f]{64})$")
ALGORITHMS = {40: hashlib.sha1, 64: hashlib.sha256}
FILE_MODES = {b"100644": 0o644, b"100755": 0o755}


class Objects:
    """The objects of one repository, each verified against its ID."""

    def __init__(self, repository: Path) -> None:
        self.reader = subprocess.Popen(
            [
                "git",
                "--no-replace-objects",
                "-C",
                str(repository),
                "cat-file",
                "--batch",
            ],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            env=ENVIRONMENT,
        )
        assert self.reader.stdin is not None
        assert self.reader.stdout is not None

    def close(self) -> None:
        self.reader.stdin.close()
        self.reader.stdout.close()
        self.reader.wait()

    def read(self, name: str, kind: bytes) -> bytes:
        """The content of the KIND object NAME, which must hash to NAME."""
        self.reader.stdin.write(name.encode("ascii") + b"\n")
        self.reader.stdin.flush()
        header = self.reader.stdout.readline().split()
        if len(header) != 3 or header[0] != name.encode("ascii"):
            raise SystemExit(f"cannot read the {kind.decode()} {name}")
        if header[1] != kind:
            raise SystemExit(
                f"{name} is a {header[1].decode(errors='replace')}, not a {kind.decode()}"
            )
        size = int(header[2])
        data = self.reader.stdout.read(size)
        if len(data) != size or self.reader.stdout.read(1) != b"\n":
            raise SystemExit(f"the {kind.decode()} {name} was cut short")
        digest = ALGORITHMS[len(name)](
            kind + b" " + str(size).encode("ascii") + b"\0" + data
        ).hexdigest()
        if digest != name:
            raise SystemExit(
                f"the {kind.decode()} {name} does not match its object ID "
                f"(its content hashes to {digest})"
            )
        return data


def tree_entries(data: bytes, width: int) -> list[tuple[bytes, bytes, str]]:
    """(mode, name, object ID) of each entry of a tree object's content."""
    found = []
    offset = 0
    while offset < len(data):
        space = data.index(b" ", offset)
        end = data.index(b"\0", space)
        identifier = data[end + 1 : end + 1 + width]
        if len(identifier) != width:
            raise SystemExit("a tree object ends inside an entry")
        found.append((data[offset:space], data[space + 1 : end], identifier.hex()))
        offset = end + 1 + width
    return found


def checked(name: bytes) -> str:
    """The entry NAME as a single path component that stays in its directory."""
    component = os.fsdecode(name)
    if not component or "/" in component or component in (".", "..") or component.lower() == ".git":
        raise SystemExit(f"the tree names an unsafe path: {component!r}")
    return component


def stage_tree(objects: Objects, name: str, directory: Path, trail: str) -> int:
    count = 0
    width = len(name) // 2
    for mode, entry, identifier in tree_entries(objects.read(name, b"tree"), width):
        component = checked(entry)
        path = f"{trail}{component}"
        target = directory / component
        if os.path.lexists(target):
            raise SystemExit(f"the tree names {path} twice")
        if mode == b"40000":
            target.mkdir()
            count += stage_tree(objects, identifier, target, f"{path}/")
        elif mode == b"160000":
            target.mkdir()
        elif mode == b"120000":
            os.symlink(os.fsdecode(objects.read(identifier, b"blob")), target)
            count += 1
        elif mode in FILE_MODES:
            target.write_bytes(objects.read(identifier, b"blob"))
            target.chmod(FILE_MODES[mode])
            count += 1
        else:
            raise SystemExit(f"{path}: an unexpected mode {mode.decode()}")
    return count


def stage(repository: Path, tree: str, destination: Path) -> int:
    if not OBJECT_ID.match(tree):
        raise SystemExit(f"{tree!r} is not a full tree object ID")
    if not destination.is_dir() or any(destination.iterdir()):
        raise SystemExit(f"{destination} is not an empty directory")
    objects = Objects(repository)
    try:
        return stage_tree(objects, tree, destination, "")
    finally:
        objects.close()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("repository", type=Path)
    parser.add_argument("tree")
    parser.add_argument("destination", type=Path)
    arguments = parser.parse_args()
    count = stage(arguments.repository, arguments.tree, arguments.destination)
    print(f"staged {count} files of {arguments.tree}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
