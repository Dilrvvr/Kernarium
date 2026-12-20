# SPDX-License-Identifier: GPL-2.0-or-later
"""The tracked module list and known-failure list of the Android CTS campaign."""

from __future__ import annotations

import dataclasses
import re
from collections.abc import Iterable, Sequence
from pathlib import Path

DIRECTORY = Path(__file__).resolve().parent
MODULES = DIRECTORY / "modules.tsv"
KNOWN_FAILURES = DIRECTORY / "known-failures.tsv"
ABIS = ("arm64-v8a", "armeabi-v7a")
# A release is qualified with the rows of the first two; "unverified" rows have
# never run to a verdict, are opt-in and gate nothing.
SETS = ("core", "extended", "unverified")
RELEASE_SETS = ("core", "extended")
PLAIN_FLAGS = ("own-guest", "camera", "camera-blocked", "no-server-config", "reboot")
# Where a module runs: on a guest on a Mac, or on a test device for the hardware named.
PLACES = ("mac", "device:camera")
NAME = re.compile(r"[A-Za-z0-9_.-]+\Z")
# A row's own guest memory, and why its module needs it.
MEMORY = re.compile(r"([1-9][0-9]*G) (\S.*)\Z")


class ListError(ValueError):
    """A tracked list is malformed."""


@dataclasses.dataclass(frozen=True)
class Module:
    """One row of the module list."""

    name: str
    abi: str
    variant: str
    set: str
    group: str
    minutes: int
    where: str
    flags: tuple[str, ...]
    filters: tuple[str, ...]
    # The guest memory of the row's jobs in place of the campaign's, "" for
    # none, and the reason for it.
    memory: str = ""
    memory_reason: str = ""

    @property
    def key(self) -> str:
        suffix = "" if self.variant == "-" else f"/{self.variant}"
        return f"{self.name}/{self.abi}{suffix}"

    @property
    def camera(self) -> str:
        if "camera" in self.flags:
            return "on"
        return "blocked" if "camera-blocked" in self.flags else "none"

    @property
    def own_guest(self) -> bool:
        return "own-guest" in self.flags

    @property
    def media(self) -> str | None:
        return next((f.partition("=")[2] for f in self.flags if f.startswith("media=")), None)


@dataclasses.dataclass(frozen=True)
class Suite:
    """The module list and the package of the suite it is for."""

    name: str
    build: str
    tradefed_sha256: str
    modules: tuple[Module, ...]


def rows(path: Path, columns: int, optional: int = 0) -> Iterable[tuple[int, list[str]]]:
    for number, line in enumerate(path.read_text().splitlines(), 1):
        if not line or line.startswith("#"):
            continue
        fields = line.split("\t")
        if not columns <= len(fields) <= columns + optional or any(not field for field in fields):
            raise ListError(f"{path.name}:{number}: expected {columns} tab-separated fields")
        yield number, fields


def header(text: str, key: str, path: Path) -> str:
    match = re.search(rf"^# {key}: (.+)$", text, re.MULTILINE)
    if match is None:
        raise ListError(f"{path.name}: no '# {key}:' header line")
    return match.group(1).strip()


def parse_flags(value: str, where: str) -> tuple[str, ...]:
    if value == "-":
        return ()
    flags = tuple(value.split(","))
    for flag in flags:
        media = flag.startswith("media=") and NAME.match(flag.partition("=")[2])
        if flag not in PLAIN_FLAGS and not media:
            raise ListError(f"{where}: unknown flag {flag!r}")
    if "camera" in flags and "camera-blocked" in flags:
        raise ListError(f"{where}: camera and camera-blocked exclude each other")
    return flags


def load_modules(path: Path = MODULES) -> Suite:
    modules: list[Module] = []
    seen: set[str] = set()
    for number, fields in rows(path, 9, 1):
        name, abi, variant, group_set, group, minutes, place, flags, filters, *override = fields
        where = f"{path.name}:{number}"
        if not NAME.match(name) or not NAME.match(variant):
            raise ListError(f"{where}: bad module or variant name")
        if abi not in ABIS:
            raise ListError(f"{where}: unknown ABI {abi!r}")
        if group_set not in SETS:
            raise ListError(f"{where}: unknown set {group_set!r}")
        if not minutes.isdigit() or int(minutes) < 1:
            raise ListError(f"{where}: minutes must be a positive integer")
        if place not in PLACES:
            raise ListError(f"{where}: unknown place {place!r}")
        memory = MEMORY.match(override[0]) if override else None
        if override and (memory is None or place != "mac"):
            raise ListError(f"{where}: memory is a Mac row's size in G, a space and the reason")
        module = Module(
            name,
            abi,
            variant,
            group_set,
            group,
            int(minutes),
            place,
            parse_flags(flags, where),
            () if filters == "-" else tuple(filters.split(";")),
            *(memory.groups() if memory else ()),
        )
        if any(not item for item in module.filters):
            raise ListError(f"{where}: empty filter")
        if module.key in seen:
            raise ListError(f"{where}: {module.key} is listed twice")
        seen.add(module.key)
        modules.append(module)
    if not modules:
        raise ListError(f"{path.name}: no modules")
    text = path.read_text()
    return Suite(
        header(text, "suite", path),
        header(text, "build", path),
        header(text, "tradefed-sha256", path),
        tuple(modules),
    )


def select(
    modules: Sequence[Module], group_set: str, names: Sequence[str] = ()
) -> tuple[Module, ...]:
    """The rows of one set ("release" for the sets a release is qualified with,
    "all" for every row), restricted to the module names given."""
    wanted = (
        RELEASE_SETS if group_set == "release" else SETS if group_set == "all" else (group_set,)
    )
    chosen = [m for m in modules if m.set in wanted]
    if names:
        unknown = sorted(set(names) - {m.name for m in chosen})
        if unknown:
            raise ListError(f"not in the {group_set} set: {', '.join(unknown)}")
        chosen = [m for m in chosen if m.name in names]
    return tuple(chosen)


# (ABI, module name as tradefed reports it, class#method) -> reason
KnownFailures = dict[tuple[str, str, str], str]


def load_known(path: Path = KNOWN_FAILURES) -> KnownFailures:
    known: KnownFailures = {}
    for number, (abi, module, test, reason) in rows(path, 4):
        where = f"{path.name}:{number}"
        if abi not in ABIS:
            raise ListError(f"{where}: unknown ABI {abi!r}")
        if "#" not in test:
            raise ListError(f"{where}: a test is named class#method")
        if (abi, module, test) in known:
            raise ListError(f"{where}: listed twice")
        known[(abi, module, test)] = reason
    return known
