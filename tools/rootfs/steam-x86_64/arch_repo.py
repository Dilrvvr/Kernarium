#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Read an Arch Linux repository list and resolve a closed package set from it.

The lists (`core.db`, `extra.db`, `multilib.db`) are pinned by SHA-256 in `sources.json`. Every
package row carries the package's own SHA-256, size and signature, so a pinned
list pins every package it names. The resolver mirrors pacman's rules for
`depends` (an exact name wins over a provider; a versioned dependency is met
only by a versioned provision) and refuses what pacman would have to guess: a
dependency that several packages provide and none of the chosen ones does.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import base64
import binascii
from dataclasses import dataclass, field
import hashlib
import re
import tarfile
from pathlib import Path

NAME = re.compile(r"[a-z0-9@_+][a-z0-9@._+-]*")
VERSION = re.compile(r"(?:[0-9]+:)?[A-Za-z0-9._+~]+(?:-[A-Za-z0-9._+~]+)?")
SHA256 = re.compile(r"[0-9a-f]{64}")
DEPENDENCY = re.compile(r"([A-Za-z0-9@._+-]+?)(?:(<=|>=|=|<|>)([^\s<>=]+))?")
PACKAGE_SUFFIX = ".pkg.tar.zst"
# An older day's list still names packages built with xz. The list holds them; the image takes none.
LISTED_SUFFIXES = (PACKAGE_SUFFIX, ".pkg.tar.xz")
# A list that is larger than this, or a row larger than the second figure, is not an Arch list.
MAX_LIST_BYTES = 256 * 1024 * 1024
MAX_ROW_BYTES = 1024 * 1024
SINGLE_FIELDS = {
    "FILENAME": "filename", "NAME": "name", "BASE": "base", "VERSION": "version", "CSIZE": "csize",
    "ISIZE": "isize", "SHA256SUM": "sha256", "PGPSIG": "pgpsig", "ARCH": "arch", "URL": "url",
    "DESC": "description", "PACKAGER": "packager", "BUILDDATE": "builddate",
}
LIST_FIELDS = {
    "LICENSE": "licences", "DEPENDS": "depends", "PROVIDES": "provides", "CONFLICTS": "conflicts",
    "REPLACES": "replaces",
}


class RepositoryError(RuntimeError):
    pass


@dataclass(frozen=True)
class Package:
    repository: str
    name: str
    version: str
    filename: str
    csize: int
    isize: int
    sha256: str
    pgpsig: str
    arch: str
    base: str = ""
    url: str = ""
    description: str = ""
    licences: tuple[str, ...] = ()
    depends: tuple[str, ...] = ()
    provides: tuple[str, ...] = ()
    conflicts: tuple[str, ...] = ()
    replaces: tuple[str, ...] = ()

    @property
    def signature(self) -> bytes:
        return base64.b64decode(self.pgpsig, validate=True)


def _digits(text: str) -> str:
    end = 0
    while end < len(text) and text[end].isdigit():
        end += 1
    return text[:end]


def _split_evr(text: str) -> tuple[str, str, str | None]:
    """Epoch, version and release as libalpm reads them (`1:2.3-4`)."""
    epoch, rest = "0", text
    leading = _digits(text)
    if leading and text[len(leading):len(leading) + 1] == ":":
        epoch, rest = leading, text[len(leading) + 1:]
    version, release = rest, None
    if "-" in rest:
        version, _, release = rest.rpartition("-")
    return epoch, version, release


def _segment_compare(first: str, second: str) -> int:
    """libalpm's rpmvercmp: compare two version strings segment by segment."""
    if first == second:
        return 0
    one, two = 0, 0
    ptr1, ptr2 = 0, 0
    while one < len(first) and two < len(second):
        while one < len(first) and not first[one].isalnum():
            one += 1
        while two < len(second) and not second[two].isalnum():
            two += 1
        if not (one < len(first) and two < len(second)):
            break
        if (one - ptr1) != (two - ptr2):
            return -1 if (one - ptr1) < (two - ptr2) else 1
        ptr1, ptr2 = one, two
        if first[ptr1].isdigit():
            while ptr1 < len(first) and first[ptr1].isdigit():
                ptr1 += 1
            while ptr2 < len(second) and second[ptr2].isdigit():
                ptr2 += 1
            numeric = True
        else:
            while ptr1 < len(first) and first[ptr1].isalpha():
                ptr1 += 1
            while ptr2 < len(second) and second[ptr2].isalpha():
                ptr2 += 1
            numeric = False
        part1, part2 = first[one:ptr1], second[two:ptr2]
        if not part1:
            return -1
        if not part2:
            return 1 if numeric else -1
        if numeric:
            part1, part2 = part1.lstrip("0"), part2.lstrip("0")
            if len(part1) != len(part2):
                return 1 if len(part1) > len(part2) else -1
        if part1 != part2:
            return -1 if part1 < part2 else 1
        one, two = ptr1, ptr2
    if one >= len(first) and two >= len(second):
        return 0
    if (one >= len(first) and not (two < len(second) and second[two].isalpha())) or (
            one < len(first) and first[one].isalpha()):
        return -1
    return 1


def vercmp(first: str, second: str) -> int:
    """pacman's `vercmp`: -1, 0 or 1. A missing release on either side is not compared."""
    if first == second:
        return 0
    epoch1, version1, release1 = _split_evr(first)
    epoch2, version2, release2 = _split_evr(second)
    result = _segment_compare(epoch1, epoch2)
    if result == 0:
        result = _segment_compare(version1, version2)
        if result == 0 and release1 is not None and release2 is not None:
            result = _segment_compare(release1, release2)
    return result


@dataclass(frozen=True)
class Dependency:
    name: str
    operator: str | None = None
    version: str | None = None

    def __str__(self) -> str:
        return self.name if self.operator is None else f"{self.name}{self.operator}{self.version}"


def parse_dependency(text: str) -> Dependency:
    match = DEPENDENCY.fullmatch(text)
    if match is None:
        raise RepositoryError(f"not a dependency: {text!r}")
    return Dependency(match[1], match[2], match[3])


def _version_met(have: str, dependency: Dependency) -> bool:
    if dependency.operator is None:
        return True
    order = vercmp(have, dependency.version)
    return {"=": order == 0, ">=": order >= 0, "<=": order <= 0, ">": order > 0, "<": order < 0}[
        dependency.operator]


def satisfies(package: Package, dependency: Dependency, *, literal_only: bool = False) -> bool:
    """Whether `package` meets `dependency` by its own name and version, or by a provision."""
    if package.name == dependency.name and _version_met(package.version, dependency):
        return True
    if literal_only:
        return False
    for provision in package.provides:
        name, _, version = provision.partition("=")
        if name != dependency.name:
            continue
        if dependency.operator is None or (version and _version_met(version, dependency)):
            return True
    return False


def _row_fields(text: str, where: str) -> dict[str, list[str]]:
    fields: dict[str, list[str]] = {}
    current: list[str] | None = None
    for line in text.split("\n"):
        if line.startswith("%") and line.endswith("%") and len(line) > 2:
            key = line[1:-1]
            if key in fields:
                raise RepositoryError(f"{where}: repeats %{key}%")
            current = fields[key] = []
        elif line:
            if current is None:
                raise RepositoryError(f"{where}: text before the first field")
            current.append(line)
    return fields


def _package(repository: str, text: str, where: str) -> Package:
    fields = _row_fields(text, where)
    single: dict[str, str] = {}
    for key, attribute in SINGLE_FIELDS.items():
        if key in fields:
            if len(fields[key]) != 1:
                raise RepositoryError(f"{where}: %{key}% is not one line")
            single[attribute] = fields[key][0]
    for attribute in ("name", "version", "filename", "csize", "isize", "sha256", "pgpsig", "arch"):
        if attribute not in single:
            raise RepositoryError(f"{where}: lacks a required field ({attribute})")
    if NAME.fullmatch(single["name"]) is None or VERSION.fullmatch(single["version"]) is None:
        raise RepositoryError(f"{where}: unsafe name or version")
    if single["arch"] not in ("x86_64", "any"):
        raise RepositoryError(f"{where}: architecture {single['arch']} is not x86_64 or any")
    stem = f"{single['name']}-{single['version']}-{single['arch']}"
    if single["filename"] not in [stem + suffix for suffix in LISTED_SUFFIXES]:
        raise RepositoryError(
            f"{where}: file name {single['filename']!r} is not {stem + PACKAGE_SUFFIX!r}")
    if SHA256.fullmatch(single["sha256"]) is None:
        raise RepositoryError(f"{where}: no SHA-256")
    try:
        base64.b64decode(single["pgpsig"], validate=True)
        csize, isize = int(single["csize"]), int(single["isize"])
    except (binascii.Error, ValueError):
        raise RepositoryError(f"{where}: malformed signature or size") from None
    if csize <= 0 or isize < 0 or not single["pgpsig"]:
        raise RepositoryError(f"{where}: impossible size or empty signature")
    lists = {attribute: tuple(fields.get(key, ())) for key, attribute in LIST_FIELDS.items()}
    for entry in lists["depends"] + lists["conflicts"] + lists["replaces"]:
        parse_dependency(entry)
    for entry in lists["provides"]:
        if re.fullmatch(r"[A-Za-z0-9@._+-]+(?:=[^\s=<>]+)?", entry) is None:
            raise RepositoryError(f"{where}: unsafe provision {entry!r}")
    return Package(repository=repository, name=single["name"], version=single["version"],
                   filename=single["filename"], csize=csize, isize=isize, sha256=single["sha256"],
                   pgpsig=single["pgpsig"], arch=single["arch"], base=single.get("base", single["name"]),
                   url=single.get("url", ""), description=single.get("description", ""), **lists)


def read_list(path: Path, repository: str) -> list[Package]:
    """The packages of one repository list. Only `NAME-VERSION/desc` rows are read, from a plain tar."""
    if path.is_symlink() or not path.is_file():
        raise RepositoryError(f"the {repository} list is not a regular file: {path}")
    packages = []
    seen: set[str] = set()
    total = 0
    try:
        with tarfile.open(path, "r:*") as archive:
            for member in archive:
                parts = member.name.split("/")
                if member.isdir():
                    if len(parts) != 1 or not parts[0] or parts[0] in (".", ".."):
                        raise RepositoryError(f"{repository}: unexpected directory {member.name!r}")
                    continue
                if not member.isfile() or len(parts) != 2 or parts[1] != "desc" or not parts[0] \
                        or parts[0] in (".", ".."):
                    raise RepositoryError(f"{repository}: unexpected member {member.name!r}")
                if member.size > MAX_ROW_BYTES:
                    raise RepositoryError(f"{repository}: oversized row {member.name!r}")
                total += member.size
                if total > MAX_LIST_BYTES:
                    raise RepositoryError(f"{repository}: list is too large")
                stream = archive.extractfile(member)
                text = stream.read().decode("utf-8")
                package = _package(repository, text, f"{repository}/{member.name}")
                if f"{package.name}-{package.version}" != parts[0]:
                    raise RepositoryError(f"{repository}: row {member.name!r} describes another package")
                if package.name in seen:
                    raise RepositoryError(f"{repository}: repeats {package.name}")
                seen.add(package.name)
                packages.append(package)
    except (tarfile.TarError, UnicodeDecodeError, EOFError, OSError) as error:
        raise RepositoryError(f"{repository}: not a readable Arch list: {error}") from None
    if not packages:
        raise RepositoryError(f"{repository}: the list names no package")
    return sorted(packages, key=lambda package: package.name)


@dataclass
class Repository:
    """The pinned lists in their repository order; the first list that names a package wins."""

    packages: dict[str, Package] = field(default_factory=dict)
    providers: dict[str, list[Package]] = field(default_factory=dict)

    @classmethod
    def from_lists(cls, lists: list[list[Package]]) -> "Repository":
        repository = cls()
        for packages in lists:
            for package in packages:
                repository.packages.setdefault(package.name, package)
        for package in repository.packages.values():
            for provision in package.provides:
                repository.providers.setdefault(provision.partition("=")[0], []).append(package)
        for providing in repository.providers.values():
            providing.sort(key=lambda package: package.name)
        return repository


@dataclass(frozen=True)
class Selection:
    package: Package
    reason: str  # "explicit" or "dependency"
    required_by: tuple[str, ...] = ()


def resolve(repository: Repository, explicit: list[str]) -> list[Selection]:
    """The closed set of packages `explicit` needs, sorted by name.

    A dependency is met by a chosen package first, then by the package of that
    name, then by the one package that provides it. Several providers and no
    chosen one is an error: name the provider in the package list.
    """
    chosen: dict[str, Package] = {}
    reasons: dict[str, str] = {}
    required: dict[str, set[str]] = {}
    for name in explicit:
        package = repository.packages.get(name)
        if package is None:
            raise RepositoryError(f"the repositories have no package {name}")
        chosen[name] = package
        reasons[name] = "explicit"
    queue = [chosen[name] for name in explicit]
    deferred: list[tuple[Package, Dependency]] = []
    while queue or deferred:
        if not queue:
            retry, deferred = deferred, []
            progressed = False
            for owner, dependency in retry:
                if any(satisfies(package, dependency) for package in chosen.values()):
                    progressed = True
                else:
                    deferred.append((owner, dependency))
            if not progressed:
                owner, dependency = deferred[0]
                names = sorted(package.name for package in repository.providers.get(dependency.name, ())
                               if satisfies(package, dependency))
                raise RepositoryError(
                    f"{owner.name} needs {dependency}, which {', '.join(names)} each provide; "
                    f"name one in a package list")
            continue
        owner = queue.pop()
        for text in owner.depends:
            dependency = parse_dependency(text)
            if any(satisfies(package, dependency) for package in chosen.values()):
                continue
            named = repository.packages.get(dependency.name)
            if named is not None and satisfies(named, dependency, literal_only=True):
                candidates = [named]
            else:
                candidates = [package for package in repository.providers.get(dependency.name, ())
                              if satisfies(package, dependency)]
            if not candidates:
                raise RepositoryError(f"{owner.name} needs {dependency}, which no repository package meets")
            if len(candidates) > 1:
                deferred.append((owner, dependency))
                continue
            chosen[candidates[0].name] = candidates[0]
            reasons[candidates[0].name] = "dependency"
            queue.append(candidates[0])
        for text in owner.depends:
            for package in chosen.values():
                if package is not owner and satisfies(package, parse_dependency(text)):
                    required.setdefault(package.name, set()).add(owner.name)
    for package in chosen.values():
        for text in package.conflicts:
            conflict = parse_dependency(text)
            for other in chosen.values():
                if other is not package and satisfies(other, conflict):
                    raise RepositoryError(f"{package.name} conflicts with {other.name}")
    for package in chosen.values():
        if not package.filename.endswith(PACKAGE_SUFFIX):
            raise RepositoryError(f"{package.name} is not a {PACKAGE_SUFFIX} file: {package.filename}")
    return [Selection(chosen[name], reasons[name], tuple(sorted(required.get(name, ()))))
            for name in sorted(chosen)]


def closure(selection: list[Selection], names: list[str]) -> set[str]:
    """The names of `names` and of every selected package they need, however many steps away."""
    by_name = {item.package.name: item.package for item in selection}
    missing = sorted(set(names) - by_name.keys())
    if missing:
        raise RepositoryError(f"the selection has no package {', '.join(missing)}")
    found = set(names)
    pending = list(names)
    while pending:
        owner = by_name[pending.pop()]
        for text in owner.depends:
            dependency = parse_dependency(text)
            for package in by_name.values():
                if package.name not in found and satisfies(package, dependency):
                    found.add(package.name)
                    pending.append(package.name)
    return found


PACKAGES_HEADER = ("name\tversion\tarch\trepository\tcsize\tisize\tsha256\tsignature_sha256\treason\troot\t"
                   "licences")


def packages_tsv(selection: list[Selection], base: set[str] | frozenset[str] = frozenset()) -> str:
    """The exact package list: one row per package, with the sizes a download and an install take.

    `root` is `base` for a package the shipped base root holds and `builder` for one only the builder root adds.
    """
    rows = [PACKAGES_HEADER]
    for item in selection:
        package = item.package
        rows.append("\t".join((
            package.name, package.version, package.arch, package.repository, str(package.csize),
            str(package.isize), package.sha256, hashlib.sha256(package.signature).hexdigest(), item.reason,
            "base" if package.name in base else "builder",
            " ".join(package.licences).replace("\t", " "))))
    return "\n".join(rows) + "\n"
