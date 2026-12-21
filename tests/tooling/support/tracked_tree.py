# SPDX-License-Identifier: GPL-2.0-or-later
"""The files of a checkout that a tooling test judges: the tree Git lists.

A working checkout holds files that Git ignores: the dependency sources under
external/, the nested Deckarium clone, SwiftPM and Xcode build folders,
caches and a developer's own *.local.xcconfig. A test that walks the
directory meets them, and passes in a clean worktree of the same commit while
it fails in that checkout. The repository is the files Git lists (tracked, and
new ones that are not ignored, so a file a change adds is judged before it is
committed). A tree without Git, an export, holds no ignored file; the walk
that stands in for the listing there judges the same set.
"""

from __future__ import annotations

import fnmatch
import os
import subprocess
from collections.abc import Container
from pathlib import Path, PurePosixPath

LIST_SECONDS = 60


def listed(root: Path) -> list[str] | None:
    """Every path Git lists in the checkout at `root` (POSIX, relative to it), or
    None where `root` is no checkout of its own or Git cannot list it."""
    if not (root / ".git").exists():
        return None
    try:
        done = subprocess.run(
            [
                "git",
                "-C",
                str(root),
                "ls-files",
                "-z",
                "--cached",
                "--others",
                "--exclude-standard",
            ],
            check=True,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            timeout=LIST_SECONDS,
        )
    except (OSError, subprocess.SubprocessError):
        return None
    names = done.stdout.decode("utf-8", "surrogateescape").split("\0")
    return sorted({name for name in names if name})


def _is_file(path: Path) -> bool:
    """What a walk lists among the files: present, and no directory (a link to one
    is not followed, a broken link is a file)."""
    return os.path.lexists(path) and not path.is_dir()


def files(
    root: Path,
    *under: str,
    pruned_names: Container[str] = (),
    pruned_top: Container[str] = (),
) -> list[Path]:
    """The files below the `under` directories of the checkout (all of it when none
    is named), relative to `root` and sorted: those Git lists, each still present
    (a tracked file that was deleted is not, nor a nested checkout), or, without Git, those a walk finds.
    `pruned_names` leaves out a directory or file of that name at any depth and
    `pruned_top` one of that name at the top, on either route."""

    def kept(parts: tuple[str, ...]) -> bool:
        return not (parts[0] in pruned_top or any(part in pruned_names for part in parts))

    names = listed(root)
    if names is not None:
        prefixes = [PurePosixPath(prefix).parts for prefix in under]
        return [
            Path(name)
            for name in names
            if kept(PurePosixPath(name).parts)
            and (not prefixes or any(PurePosixPath(name).parts[: len(p)] == p for p in prefixes))
            and _is_file(root / name)
        ]
    found: set[Path] = set()
    for start in under or (".",):
        for directory, subdirectories, filenames in os.walk(root / start):
            relative = Path(directory).relative_to(root)
            subdirectories[:] = sorted(
                name for name in subdirectories if name != ".git" and kept((*relative.parts, name))
            )
            found.update(
                relative / name
                for name in filenames
                if name != ".git" and kept((*relative.parts, name))
            )
    return sorted(found)


def glob(root: Path, pattern: str) -> list[Path]:
    """The listed files that a one-level pattern such as `dir/sub/*.xcstrings`
    names (the directories before the last separator are literal), relative to
    `root`: `Path.glob` over the files Git lists."""
    directory, _, name = pattern.rpartition("/")
    return [
        path
        for path in files(root, directory)
        if path.parent.as_posix() == (directory or ".") and fnmatch.fnmatchcase(path.name, name)
    ]
