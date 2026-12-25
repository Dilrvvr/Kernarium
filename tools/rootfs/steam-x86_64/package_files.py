#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""What the packages of the image's root carry, by path, read from the pinned package files.

The packages are the closure of the image's package lists in the pinned lists, without the packages and the files
`metadata/omitted.tsv` leaves out and the paths pacman does not unpack into that root (`steam_inputs.NOT_UNPACKED`).
Each package file is held to the digest its list records as it is read, so the audit compares the tree with what
the packages hold and not with what the root's database says of them.
"""

from __future__ import annotations

import fnmatch
import hashlib
import importlib.util
import re
import subprocess
import sys
import tarfile
from collections.abc import Iterator
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import omitted  # noqa: E402
import steam_inputs as lockfile  # noqa: E402

# A path below the root leads to ("file", SHA-256) or ("link", target).
Files = dict[str, tuple[str, str]]
# What a package file says of itself, beside the files it installs.
METADATA = frozenset({".BUILDINFO", ".CHANGELOG", ".INSTALL", ".MTREE", ".PKGINFO"})


def _prepare():
    """prepare-inputs.py, which reads the pinned lists and resolves the roots' packages from them."""
    name = "deckarium_prepare_inputs"
    if name not in sys.modules:
        specification = importlib.util.spec_from_file_location(name, HERE / "prepare-inputs.py")
        assert specification and specification.loader
        module = importlib.util.module_from_spec(specification)
        sys.modules[name] = module
        specification.loader.exec_module(module)
    return sys.modules[name]


def members(archive: Path) -> Iterator[tuple[str, str, str]]:
    """(path, "file"|"link"|"hard", digest|target) of everything a package file installs but its directories."""
    with subprocess.Popen(["zstd", "-dqc", str(archive)], stdout=subprocess.PIPE) as process:
        with tarfile.open(fileobj=process.stdout, mode="r|") as stream:
            for member in stream:
                path = member.name.rstrip("/")
                if path in METADATA or member.isdir():
                    continue
                if member.issym():
                    yield path, "link", member.linkname
                elif member.islnk():
                    yield path, "hard", member.linkname
                elif member.isfile():
                    yield (
                        path,
                        "file",
                        hashlib.file_digest(stream.extractfile(member), "sha256").hexdigest(),
                    )
                else:
                    raise RuntimeError(
                        f"{archive.name} installs something that is no file or link: {path}"
                    )
    if process.returncode != 0:
        raise RuntimeError(f"zstd could not read {archive.name}")


def expected(inputs: Path, ours: dict[str, tuple[Path, str]] | None = None) -> Files:
    """The files and links the image's packages install, from the prepared inputs; `ours` are the packages the
    image built itself (rebuilt_packages.verified), by name, which stand in for Arch's."""
    prepare = _prepare()
    repository = prepare.fetch_lists(inputs, lockfile.read_lock(), fetch=False)
    _, names = prepare.resolve_closures(repository)
    entries = omitted.read()
    left_out = {entry.name for entry in entries if entry.kind == "file"}
    skipped = re.compile("|".join(fnmatch.translate(pattern) for pattern in lockfile.NOT_UNPACKED))
    files: Files = {}
    for name in sorted(names - set(omitted.package_names(entries))):
        package = repository.packages[name]
        if ours and name in ours:
            # Its digest is the receipt's, which `verified` checked.
            archive = ours[name][0]
        else:
            archive = inputs / "arch/packages" / package.filename
            if lockfile.sha256_file(archive) != package.sha256:
                raise RuntimeError(f"{package.filename} is not the file its pinned list names")
        # A hard link installs what an earlier member of the same package does.
        installed: Files = {}
        for path, kind, value in members(archive):
            installed[path] = installed[value] if kind == "hard" else (kind, value)
        files.update(
            {
                path: entry
                for path, entry in installed.items()
                if path not in left_out and not skipped.match(path)
            }
        )
    return files
