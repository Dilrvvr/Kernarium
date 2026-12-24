#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""What the image leaves out of the packages its lists install.

`metadata/omitted.tsv` names the packages the build removes from the root before anything reads it, the files
of other packages that only work with them, and the libraries nothing left may link. The package lists name
no dependency, so a package that only a dependency pulls in leaves by this list. Three readers share it:
`build.sh` applies it (`--apply`), the audit of the tree and of the sealed image checks it (`check_tree`,
`--check`), and the licence inventory refuses a package inventory that names an omitted package.
"""

from __future__ import annotations

import argparse
import mmap
import os
import re
import shutil
import stat
import struct
from dataclasses import dataclass
from pathlib import Path

import steam_inputs

OMITTED = Path(__file__).resolve().parent / "metadata/omitted.tsv"
HEADER = "kind\tname\tpackage\tversion\treason"
KINDS = ("package", "file", "library")
LIBRARY = re.compile(r"[A-Za-z0-9_+-][A-Za-z0-9_+.-]*\.so(?:\.[0-9]+)*")
VERSION = re.compile(r"\S+")
DATABASE = "var/lib/pacman/local"
PT_LOAD, PT_DYNAMIC, DT_NULL, DT_NEEDED, DT_STRTAB, DT_RPATH, DT_RUNPATH = 1, 2, 0, 1, 5, 15, 29


@dataclass(frozen=True)
class Entry:
    """One row: a package, a file of a package, or a library, with the version of the package it belongs to."""

    kind: str
    name: str
    package: str
    version: str
    reason: str


def read(path: Path | None = None) -> list[Entry]:
    """The rows of the list, each checked on its own and against the others.

    A package row names itself; a file row names a path of a package that stays; a library row names a
    soname of a package that leaves, at the version of that package's own row. Rows are sorted by kind, then
    name, and a kind and a name appear once.
    """
    path = path or OMITTED
    lines = [
        line for line in path.read_text(encoding="utf-8").splitlines() if not line.startswith("#")
    ]
    if not lines or lines[0] != HEADER:
        raise ValueError(f"wrong header in {path.name}")
    entries = []
    for number, line in enumerate(lines[1:], 1):
        fields = line.split("\t")
        where = f"{path.name} row {number}"
        if len(fields) != 5 or not all(fields):
            raise ValueError(f"{where}: malformed row")
        entry = Entry(*fields)
        if entry.kind not in KINDS:
            raise ValueError(f"{where}: unknown kind {entry.kind}")
        if steam_inputs.PACKAGE_NAME.fullmatch(entry.package) is None or not VERSION.fullmatch(
            entry.version
        ):
            raise ValueError(f"{where}: invalid package or version")
        if entry.kind == "package" and entry.name != entry.package:
            raise ValueError(f"{where}: a package row names its own package")
        if entry.kind == "file":
            parts = entry.name.split("/")
            if (
                entry.name.startswith("/")
                or entry.name.endswith("/")
                or {"", ".", ".."} & set(parts)
            ):
                raise ValueError(f"{where}: a file is a plain relative path")
        if entry.kind == "library" and LIBRARY.fullmatch(entry.name) is None:
            raise ValueError(f"{where}: a library is a soname")
        entries.append(entry)
    keys = [(KINDS.index(entry.kind), entry.name) for entry in entries]
    if keys != sorted(set(keys)):
        raise ValueError(f"{path.name}: rows are not sorted and unique by kind and name")
    leaving = {entry.package: entry.version for entry in entries if entry.kind == "package"}
    for entry in entries:
        if entry.kind == "library" and leaving.get(entry.package) != entry.version:
            raise ValueError(
                f"{path.name}: {entry.name} belongs to {entry.package}, which is not omitted at "
                f"{entry.version}"
            )
        if entry.kind == "file" and entry.package in leaving:
            raise ValueError(
                f"{path.name}: {entry.name} belongs to {entry.package}, which is omitted whole"
            )
    return entries


def package_names(entries: list[Entry]) -> list[str]:
    return [entry.name for entry in entries if entry.kind == "package"]


def check_pins(installed: list, entries: list[Entry], ours: dict[str, str] | None = None) -> None:
    """Every row holds for the root's package database as it is before the removal: the package is installed
    at the pinned version, a file is one of its files, a library is a file of the package that provides it.
    A package updated past its pin is read again by a person. A package the image built itself (`ours`, name ->
    version) is pinned at the same version with `.1`."""
    by_name = {package.name: package for package in installed}
    problems = []
    for entry in entries:
        package = by_name.get(entry.package)
        pin = entry.version
        if ours and entry.package in ours:
            import rebuilt_packages  # noqa: PLC0415 - it imports this module

            pin = rebuilt_packages.rebuilt_version(entry.version)
        if package is None or package.version != pin:
            have = "not installed" if package is None else package.version
            problems.append(f"{entry.package} {entry.version}: {have}")
        elif entry.kind == "file" and entry.name not in package.files:
            problems.append(f"{entry.name} is not a file of {entry.package}")
        elif entry.kind == "library" and entry.name not in {
            listed.rsplit("/", 1)[-1] for listed in package.files if not listed.endswith("/")
        }:
            problems.append(f"{entry.name} is not a library of {entry.package}")
    if problems:
        raise ValueError("the omitted list does not hold for the root: " + "; ".join(problems))


def remove_package(root: Path, package, kept_directories: set[str]) -> None:
    """Remove a package as pacman does without its hooks: its files and links, then each directory it listed
    that is empty and that no other package lists, then its database entry."""
    for listed in sorted(package.files, reverse=True):
        relative = listed.rstrip("/")
        parent = (root / relative).parent.resolve()
        if not parent.is_relative_to(root.resolve()):
            raise ValueError(f"{package.name}: {listed} leaves the image")
        path = parent / Path(relative).name
        if listed.endswith("/"):
            if relative not in kept_directories and path.is_dir() and not path.is_symlink():
                try:
                    path.rmdir()
                except OSError:
                    pass
        elif path.is_symlink() or path.is_file():
            path.unlink()
    shutil.rmtree(root / DATABASE / f"{package.name}-{package.version}")


def apply(root: Path, installed: list, entries: list[Entry], ours: dict[str, str] | None = None) -> None:
    """Remove the omitted packages and files from the root, whose database is `installed`."""
    check_pins(installed, entries, ours)
    leaving = set(package_names(entries))
    kept = {
        listed.rstrip("/")
        for package in installed
        if package.name not in leaving
        for listed in package.files
        if listed.endswith("/")
    }
    by_name = {package.name: package for package in installed}
    for name in package_names(entries):
        remove_package(root, by_name[name], kept)
    for entry in entries:
        if entry.kind == "file":
            path = root / entry.name
            if not (path.is_file() or path.is_symlink()):
                raise ValueError(f"{entry.name}: the file is not in the root")
            path.unlink()


def dynamic(path: Path, elf_class: int) -> tuple[list[str], list[str]]:
    """What the dynamic section of a little-endian ELF file of class `elf_class` (1 for i386, 2 for x86-64) names
    (`readelf -d`): the NEEDED sonames, and the directories of its RPATH and RUNPATH. Both are empty for a file
    that is not one or has no dynamic section."""
    if path.stat().st_size < 64:
        return [], []
    with path.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
        try:
            if data[:4] != b"\x7fELF" or data[4] != elf_class or data[5] != 1:
                return [], []
            if elf_class == 2:
                (phoff,) = struct.unpack_from("<Q", data, 32)
                phentsize, phnum = struct.unpack_from("<HH", data, 54)
                header, order, entry = "<IIQQQQQQ", (0, 2, 3, 5), "<qQ"
            else:
                (phoff,) = struct.unpack_from("<I", data, 28)
                phentsize, phnum = struct.unpack_from("<HH", data, 42)
                header, order, entry = "<IIIIIIII", (0, 1, 2, 4), "<iI"
            loads, section = [], None
            for index in range(phnum):
                fields = struct.unpack_from(header, data, phoff + index * phentsize)
                kind, offset, vaddr, filesz = (fields[position] for position in order)
                if kind == PT_LOAD:
                    loads.append((vaddr, filesz, offset))
                elif kind == PT_DYNAMIC:
                    section = (offset, filesz)
            if section is None:
                return [], []
            wanted, searched, strtab = [], [], None
            for position in range(section[0], section[0] + section[1], struct.calcsize(entry)):
                tag, value = struct.unpack_from(entry, data, position)
                if tag == DT_NULL:
                    break
                if tag == DT_NEEDED:
                    wanted.append(value)
                elif tag in (DT_RPATH, DT_RUNPATH):
                    searched.append(value)
                elif tag == DT_STRTAB:
                    strtab = value
            if not wanted and not searched:
                return [], []
            base = next(
                offset + strtab - vaddr
                for vaddr, filesz, offset in loads
                if strtab is not None and vaddr <= strtab < vaddr + filesz
            )

            def text(value: int) -> str:
                end = data.find(b"\0", base + value)
                if end < 0:
                    raise ValueError("unterminated name")
                return data[base + value : end].decode("ascii")

            return (
                [text(value) for value in wanted],
                [part for value in searched for part in text(value).split(":") if part],
            )
        except (struct.error, ValueError, StopIteration) as error:
            raise ValueError(f"{path.name}: unreadable dynamic section") from error


def needed(path: Path) -> list[str]:
    """The sonames an x86-64 ELF file names as needed."""
    return dynamic(path, 2)[0]


def check_tree(root: Path, installed: list, entries: list[Entry], observed: list[str]) -> None:
    """The tree holds none of the omitted: no such package in its database, none of the files, and no ELF file
    of `observed` (paths below the root) that names an omitted library as needed."""
    problems = [
        f"{name} is installed"
        for name in package_names(entries)
        if any(package.name == name for package in installed)
    ]
    problems += [
        f"{entry.name} is in the image"
        for entry in entries
        if entry.kind == "file" and os.path.lexists(root / entry.name)
    ]
    libraries = {entry.name: entry.package for entry in entries if entry.kind == "library"}
    if libraries:
        for relative in observed:
            for soname in needed(root / relative):
                if soname in libraries:
                    problems.append(
                        f"{relative} needs {soname}, which {libraries[soname]} provided"
                    )
    if problems:
        raise ValueError("the image holds what it leaves out: " + "; ".join(problems[:8]))


def main() -> None:
    import licences

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", required=True, type=Path)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument(
        "--apply", action="store_true", help="remove the omitted packages and files"
    )
    action.add_argument(
        "--check", action="store_true", help="check that the root holds none of them"
    )
    parser.add_argument("--packages", type=Path, help="with --apply, the package stage's output")
    parser.add_argument("--inputs", type=Path, help="with --packages, the prepared inputs")
    options = parser.parse_args()
    try:
        entries = read()
        installed = licences.installed_database(options.root)
        if options.apply:
            ours = {}
            if options.packages:
                import rebuilt_packages  # noqa: PLC0415 - it imports this module

                _, replaced = rebuilt_packages.verified(options.inputs, options.packages)
                ours = {name: version for name, (_, version) in replaced.items()}
            apply(options.root, installed, entries, ours)
            print(
                f"Left out {len(package_names(entries))} packages and "
                f"{sum(entry.kind == 'file' for entry in entries)} files"
            )
        else:
            observed = [
                path.relative_to(options.root).as_posix()
                for path in options.root.rglob("*")
                if stat.S_ISREG(path.lstat().st_mode)
            ]
            check_tree(options.root, installed, entries, observed)
    except (OSError, ValueError, RuntimeError) as error:
        parser.exit(1, f"omitted.py: {error}\n")


if __name__ == "__main__":
    main()
