#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The packages the image builds itself: the table, the flag settings, the recipe checks and the receipt.

`metadata/rebuilt-packages.tsv` names them; `package_stage.py` builds them from Arch's recipes and writes the
receipt that `build.sh`, the audit of the tree, the provenance record and the publisher read. A package that
was not built is taken from Arch's signed package of the same version and the receipt says why.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import posixpath
import re
import subprocess
import sys
import tarfile
import tempfile
from collections.abc import Iterator
from dataclasses import dataclass
from pathlib import Path

__import__("sys").dont_write_bytecode = True

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import omitted  # noqa: E402
import steam_inputs as lockfile  # noqa: E402

TABLE = HERE / "metadata/rebuilt-packages.tsv"
# The stage's inputs below the prepared inputs.
DIRECTORY = "own-packages"
STAGE = "tools/rootfs/steam-x86_64"
# Every file of the repository a run of the stage loads, relative to its root: the run copies them into its work
# root and takes them from there, and their bytes name it (producer_digest()).
PRODUCER = (
    *(
        f"{STAGE}/{name}"
        for name in (
            "arch_repo.py",
            "build-packages.sh",
            "metadata/omitted.tsv",
            "metadata/rebuilt-packages.tsv",
            "omitted.py",
            "package_files.py",
            "package_stage.py",
            *(f"packages/{name}.txt" for name in (*lockfile.IMAGE_LISTS, "builder")),
            "prepare-inputs.py",
            "rebuilt_packages.py",
            "sources.json",
            "steam_inputs.py",
        )
    ),
    "tools/rootfs/vulkan/build_archives.py",
)
HEADER = "base\tcommit\tpkgbuild\tsetting\tsums_only\toffline\treason"
RECEIPT = "receipt.json"
# The provenance record's field for the stage's receipt.
PROVENANCE_KEY = "own_packages"
RECEIPT_SCHEMA = 1
# What a setting does to Arch's CFLAGS and CXXFLAGS (flags()): every setting builds for x86-64-v3 with 128-bit
# vectors and without frame pointers; the hardening flags stay.
SETTINGS: dict[str, dict] = {
    "default": {"optimisation": "-O2", "added": ()},
    "o3": {"optimisation": "-O3", "added": ()},
    "vect": {"optimisation": "-O2", "added": ("-fvect-cost-model=dynamic", "-funswitch-loops")},
}
ARCH_MARCH = "-march=x86-64"
MARCH = "-march=x86-64-v3 -mprefer-vector-width=128"
ARCH_FRAME_POINTERS = ("-fno-omit-frame-pointer", "-mno-omit-leaf-frame-pointer")
# Why Arch's package is taken instead of ours.
FALLBACKS = {
    "version": "the recipe is not at the version the pinned lists hold",
    "recipe": "the .BUILDINFO of Arch's package names another PKGBUILD",
    "pkgrel": "Arch's release number cannot take another part",
    "sources": "the recipe's sources could not be fetched and verified",
    "build": "the build failed",
    "check": "the recipe's check failed twice",
    "contents": "the built package differs from Arch's in the files or libraries it has",
    "partner": "the package of the other width took Arch's",
}
# makepkg's line for one source file, and the heading of a checksum strong enough to stand alone.
SOURCE_RESULT = re.compile(r"^\s+(.+?) \.\.\. (.*)$")
STRONG_SECTION = re.compile(r"Validating source(_x86_64)? files with (sha256|sha512|b2)sums")
# glibc's own, in every root, and the compiler's runtime libraries (same_file()).
MATH_LIBRARIES = frozenset({"libm.so.6", "libmvec.so.1"})
COMPILER_LIBRARIES = frozenset({"libatomic.so.1", "libgcc_s.so.1"})
BASE_NAME = lockfile.PACKAGE_NAME
COMMIT = re.compile(r"^[0-9a-f]{40}$")
# What the stage changes in a recipe so that it builds and checks here: a meson option that leaves out what
# downloads, meson wraps that the fetch stage takes at the commits the recipe's sources name, files of the
# unpacked source that check() does not see, a name that is renamed in one file of it, or split packages left
# out with the source that only they need.
_PART = r"[A-Za-z0-9_][A-Za-z0-9_.-]*"
_FILE = rf"{_PART}(/{_PART})*"
_NAME = r"[A-Za-z_][A-Za-z0-9_]*"
OFFLINE = re.compile(
    r"^(-|meson:[a-z][a-z0-9_-]*=[A-Za-z0-9]+|wraps:[A-Za-z0-9_+.-]+(,[A-Za-z0-9_+.-]+)*"
    rf"|unseen:{_FILE}(,{_FILE})*|rename:{_FILE}:{_NAME}={_NAME}|without:{_PART}(,{_PART})*={_PART})$"
)
# A bytecode cache and the directory and name of its source (derived()).
BYTECODE = re.compile(r"^(.*/)__pycache__/([^/]+)\.cpython-\d+(\.opt-[12])?\.pyc$")


class RebuiltError(RuntimeError):
    pass


@dataclass(frozen=True)
class Row:
    base: str
    commit: str
    pkgbuild: str
    setting: str
    sums_only: str
    offline: str
    reason: str

    @property
    def unseen(self) -> list[str]:
        return (
            self.offline.removeprefix("unseen:").split(",")
            if self.offline.startswith("unseen:")
            else []
        )

    @property
    def wraps(self) -> list[str]:
        return (
            self.offline.removeprefix("wraps:").split(",")
            if self.offline.startswith("wraps:")
            else []
        )

    @property
    def renamed(self) -> list[str]:
        """The file, the name and what it becomes."""
        if not self.offline.startswith("rename:"):
            return []
        file, names = self.offline.removeprefix("rename:").split(":")
        return [file, *names.split("=")]

    @property
    def without(self) -> list[str]:
        """The split packages, joined by commas, and the source file left out."""
        return (
            self.offline.removeprefix("without:").split("=")
            if self.offline.startswith("without:")
            else []
        )


def read_table(path: Path | None = None) -> list[Row]:
    """The rows, each complete and pinned, sorted by base and unique."""
    path = path or TABLE
    lines = [
        line for line in path.read_text(encoding="utf-8").splitlines() if not line.startswith("#")
    ]
    if not lines or lines[0] != HEADER:
        raise RebuiltError(f"wrong header in {path.name}")
    rows = []
    for number, line in enumerate(lines[1:], 1):
        fields = line.split("\t")
        where = f"{path.name} row {number}"
        if len(fields) != 7 or not all(fields):
            raise RebuiltError(f"{where}: a row has seven fields, none empty")
        row = Row(*fields)
        if BASE_NAME.fullmatch(row.base) is None:
            raise RebuiltError(f"{where}: unsafe package base")
        if COMMIT.fullmatch(row.commit) is None:
            raise RebuiltError(f"{where}: {row.base} has no pinned recipe commit")
        if lockfile.SHA256.fullmatch(row.pkgbuild) is None:
            raise RebuiltError(f"{where}: {row.base} has no pinned PKGBUILD digest")
        if row.setting not in SETTINGS:
            raise RebuiltError(f"{where}: unknown setting {row.setting}")
        if row.sums_only != "-" and any("/" in name for name in row.sums_only.split()):
            raise RebuiltError(f"{where}: {row.base} names a source by more than its file name")
        if OFFLINE.fullmatch(row.offline) is None:
            raise RebuiltError(f"{where}: {row.base} has an unknown offline value")
        excepted = row.setting != "default" or row.sums_only != "-" or row.offline != "-"
        if excepted != (row.reason != "-"):
            raise RebuiltError(f"{where}: a reason belongs to an exception and only to one")
        rows.append(row)
    if [row.base for row in rows] != sorted({row.base for row in rows}):
        raise RebuiltError(f"{path.name}: rows are not sorted and unique by base")
    return rows


def flags(arch: str, setting: str) -> str:
    """Arch's CFLAGS or CXXFLAGS with the setting applied; refuses flags that do not carry what it replaces."""
    words = arch.split()
    if words.count(ARCH_MARCH) != 1 or words.count("-O2") != 1:
        raise RebuiltError("Arch's flags do not name -march=x86-64 and -O2 once each")
    if any(word not in words for word in ARCH_FRAME_POINTERS):
        raise RebuiltError("Arch's flags do not keep the frame pointers this replaces")
    changed = []
    for word in words:
        if word == ARCH_MARCH:
            changed += MARCH.split()
        elif word == "-O2":
            changed.append(SETTINGS[setting]["optimisation"])
        elif word == ARCH_FRAME_POINTERS[0]:
            changed.append("-fomit-frame-pointer")
        elif word != ARCH_FRAME_POINTERS[1]:
            changed.append(word)
    return " ".join(changed + list(SETTINGS[setting]["added"]))


def rebuilt_version(version: str) -> str:
    """The version our package carries: Arch's with a second part of the release number, so that Arch's next
    release of the package replaces ours."""
    head, separator, release = version.rpartition("-")
    if not separator or not release.isdigit():
        raise RebuiltError(f"{version}: the release number cannot take another part")
    return f"{head}-{release}.1"


@dataclass(frozen=True)
class Recipe:
    base: str
    version: str
    names: tuple[str, ...]
    needs: tuple[str, ...]


def read_srcinfo(text: str) -> Recipe:
    """What `.SRCINFO` says of a recipe: its version, its packages and every dependency any of them names."""
    top: dict[str, str] = {}
    names: list[str] = []
    needs: set[str] = set()
    for line in text.splitlines():
        key, separator, value = line.strip().partition(" = ")
        if not separator:
            continue
        kind = key.removesuffix("_x86_64")
        if kind in ("depends", "makedepends", "checkdepends"):
            needs.add(value)
        elif key == "pkgname":
            names.append(value)
        elif key in ("pkgbase", "pkgver", "pkgrel", "epoch"):
            top[key] = value
    if not {"pkgbase", "pkgver", "pkgrel"} <= top.keys() or not names:
        raise RebuiltError(".SRCINFO names no base, version or package")
    version = f"{top['pkgver']}-{top['pkgrel']}"
    if "epoch" in top:
        version = f"{top['epoch']}:{version}"
    return Recipe(top["pkgbase"], version, tuple(names), tuple(sorted(needs)))


def verification(log: str) -> tuple[set[str], dict[str, list[str]]]:
    """Of a `makepkg --verifysource` log: the files whose strong checksum passed, and every failure of each
    file's signature."""
    section, passed, failed = "", set(), {}
    for line in log.splitlines():
        if line.startswith("==> "):
            section = line
            continue
        found = SOURCE_RESULT.fullmatch(line)
        if found is None:
            continue
        name, result = found[1], found[2]
        if STRONG_SECTION.search(section) and result == "Passed":
            passed.add(name)
        elif "signatures" in section and result.startswith("FAILED"):
            failed.setdefault(name, []).append(result)
    return passed, failed


def bad_signatures(log: str) -> list[str]:
    """The signatures that are there and do not hold: every failure but a key that is missing."""
    return [
        f"{name}: {result}"
        for name, results in verification(log)[1].items()
        for result in results
        if not result.startswith("FAILED (unknown public key ")
    ]


def held_by_sums(log: str, declared: str) -> list[str]:
    """The sources a failed `makepkg --verifysource` may still take, on their checksum alone: every signature
    that failed did so for a key the recipe does not carry, and each such file is one the table names
    (`declared`) and whose strong checksum passed. Anything else leaves the failure standing: an empty list."""
    passed, failed = verification(log)
    named = set() if declared == "-" else set(declared.split())
    if bad_signatures(log) or not set(failed) <= named & passed:
        return []
    return sorted(failed)


def members(archive: Path) -> Iterator[tuple[tarfile.TarInfo, tarfile.TarFile]]:
    """Each member of a .pkg.tar.zst with the stream it is read from, in the archive's order."""
    with subprocess.Popen(["zstd", "-dqc", str(archive)], stdout=subprocess.PIPE) as process:
        with tarfile.open(fileobj=process.stdout, mode="r|") as stream:
            for member in stream:
                yield member, stream
        while process.stdout.read(1 << 20):
            pass
    if process.returncode != 0:
        raise RebuiltError(f"zstd could not read {archive.name}")


def member_text(archive: Path, wanted: str) -> str:
    text = None
    for member, stream in members(archive):
        if member.name == wanted and member.isfile():
            text = stream.extractfile(member).read().decode("utf-8")
    if text is None:
        raise RebuiltError(f"{archive.name} has no {wanted}")
    return text


def buildinfo_digest(archive: Path) -> str:
    """The SHA-256 of the PKGBUILD a package was built from, as its `.BUILDINFO` records it."""
    for line in member_text(archive, ".BUILDINFO").splitlines():
        key, _, value = line.partition(" = ")
        if key == "pkgbuild_sha256sum":
            return value
    raise RebuiltError(f"{archive.name} records no PKGBUILD digest")


def buildinfo_installed(archive: Path) -> set[str]:
    """The names of the packages Arch's build of this package had installed, as its `.BUILDINFO` records them."""
    lines = (line.partition(" = ") for line in member_text(archive, ".BUILDINFO").splitlines())
    return {value.rsplit("-", 3)[0] for key, _, value in lines if key == "installed"}


def package_identity(archive: Path) -> tuple[str, str]:
    """(name, version) as `.PKGINFO` records them."""
    fields = dict(
        line.split(" = ", 1)
        for line in member_text(archive, ".PKGINFO").splitlines()
        if " = " in line
    )
    if "pkgname" not in fields or "pkgver" not in fields:
        raise RebuiltError(f"{archive.name} names no package or version")
    return fields["pkgname"], fields["pkgver"]


def shape(archive: Path) -> dict[str, str]:
    """What a package installs: each path with its kind (with `+x` when it runs, set-id bits included), a link's
    target and an ELF file's needed libraries. Debug files and the build IDs' links are left out, as Arch ships them in a package of their own."""
    found: dict[str, str] = {}
    with tempfile.TemporaryDirectory() as directory:
        scratch = Path(directory) / "elf"
        for member, stream in members(archive):
            path = member.name.rstrip("/")
            if path.startswith(".") and "/" not in path:
                continue
            if path.startswith("usr/lib/debug") or member.isdir():
                continue
            if member.issym():
                found[path] = f"link {member.linkname}"
            elif member.islnk():
                found[path] = f"hard {member.linkname}"
            else:
                data = stream.extractfile(member)
                head = data.read(5)
                kind = "file"
                if head[:4] == b"\x7fELF":
                    scratch.write_bytes(head + data.read())
                    elf_class = head[4]
                    needs = sorted(omitted.dynamic(scratch, elf_class)[0])
                    kind = f"elf{elf_class} {' '.join(needs)}"
                if member.mode & 0o6111:
                    first, space, rest = kind.partition(" ")
                    kind = f"{first}+x{space}{rest}"
                found[path] = kind
    return found


def released_as(found: dict[str, str], ours: str, theirs: str) -> dict[str, str]:
    """`found`, a shape of our package, with what our release number names under Arch's name, in paths, link
    targets and needed libraries: NetworkManager names the directory of its plugins after the package's version
    and release, and systemd its private libraries. Only our own packages of the base load those."""
    ours, theirs = (version.split(":")[-1] for version in (ours, theirs))
    release = re.compile(rf"(?<![0-9A-Za-z._]){re.escape(ours)}(?=$|[/ ]|\.so(?![A-Za-z]))")
    return {release.sub(theirs, path): release.sub(theirs, kind) for path, kind in found.items()}


def brought_in(path: str, found: dict[str, str]) -> set[str]:
    """The libraries that the loader brings in for the ELF file at `path` through those of its libraries that
    the same directory of the package `found` holds."""
    directory = posixpath.dirname(path)
    brought: set[str] = set()
    queue = found[path].split()[1:]
    while queue:
        target = f"{directory}/{queue.pop()}"
        entry = found.get(target, "")
        if entry.startswith("link "):
            entry = found.get(posixpath.join(directory, entry[5:]).lstrip("/"), "")
        if entry.startswith("elf"):
            new = set(entry.split()[1:]) - brought
            brought |= new
            queue.extend(new)
    return brought


def derived(path: str, ours: dict[str, str], theirs: dict[str, str]) -> bool:
    """Whether `path` is a bytecode cache of a source that both packages have: Python would write it at its
    first import. CPython's parallel install compiles python-config.py only if it got there in time."""
    match = BYTECODE.fullmatch(path)
    return bool(match) and all(f"{match[1]}{match[2]}.py" in found for found in (ours, theirs))


def same_file(ours: str, theirs: str, brought: set[str]) -> bool:
    """Whether two entries of shape() say the same, but for the libraries that the build options alone add or
    drop: x86-64-v3 inlines what the baseline calls libm for, and needs no libatomic for 16-byte operations.
    A library in `brought` is loaded anyway, so it may go unnamed: today's libtool lets --as-needed drop what
    the one that built Arch's package did not."""
    mine, their = ours.split(), theirs.split()
    if ours == theirs or not mine[0].startswith("elf") or mine[0] != their[0]:
        return ours == theirs
    added, dropped = set(mine[1:]) - set(their[1:]), set(their[1:]) - set(mine[1:])
    return added <= MATH_LIBRARIES and dropped <= MATH_LIBRARIES | COMPILER_LIBRARIES | brought


def compare_shapes(ours: dict[str, str], theirs: dict[str, str]) -> list[str]:
    """The paths on which two shapes differ, said from our package's side."""
    problems = [f"{path}: only in Arch's" for path in sorted(theirs.keys() - ours.keys())]
    problems += [
        f"{path}: only in ours"
        for path in sorted(ours.keys() - theirs.keys())
        if not derived(path, ours, theirs)
    ]
    problems += [
        f"{path}: {ours[path]} where Arch's has {theirs[path]}"
        for path in sorted(ours.keys() & theirs.keys())
        if not same_file(
            ours[path],
            theirs[path],
            brought_in(path, ours) if ours[path].startswith("elf") else set(),
        )
    ]
    return problems


def table_digest(path: Path | None = None) -> str:
    return lockfile.sha256_file(path or TABLE)


def installed_by_base(names: set[str], packages: dict) -> dict[str, dict]:
    """The image's packages (`names` of `packages`, a repository's index) by package base."""
    found: dict[str, dict] = {}
    for name in sorted(names):
        package = packages[name]
        found.setdefault(package.base, {})[name] = package
    return found


def require_in_image(rows: list[Row], by_base: dict[str, dict]) -> None:
    absent = [row.base for row in rows if row.base not in by_base]
    if absent:
        raise RebuiltError(f"the image installs no package of {', '.join(absent)}")


def producer_digest() -> str:
    """The files a run loads: with other bytes in one of them, nothing it built stands."""
    digests = "".join(lockfile.sha256_file(lockfile.REPOSITORY / name) for name in PRODUCER)
    return lockfile.sha256_bytes(digests.encode())


def copy_producer(source: Path, into: Path) -> Path:
    """A copy of the stage's files as the repository at `source` holds them now, in a directory of `into` named by
    them."""
    contents = {name: (source / name).read_bytes() for name in PRODUCER}
    digests = "".join(lockfile.sha256_bytes(data) for data in contents.values())
    target = into / lockfile.sha256_bytes(digests.encode())
    for name, data in contents.items():
        path = target / name
        path.parent.mkdir(parents=True, exist_ok=True)
        # Another run may be reading the same copy: a file takes its name whole.
        partial = path.with_name(f"{path.name}.{os.getpid()}")
        partial.write_bytes(data)
        os.replace(partial, path)
    return target


def changed_files(source: Path) -> list[str]:
    """The stage's files that the repository at `source` no longer holds as this code's own does."""
    return [
        name
        for name in PRODUCER
        if not (source / name).is_file()
        or (source / name).read_bytes() != (lockfile.REPOSITORY / name).read_bytes()
    ]


def inputs_record(inputs: Path) -> dict:
    """What the fetch stage recorded of the inputs it prepared."""
    path = inputs / DIRECTORY / "inputs.json"
    if not path.is_file():
        raise RebuiltError("the package inputs are not prepared: run prepare-inputs.py --packages")
    return json.loads(path.read_text(encoding="utf-8"))


def binding(row: Row, installed: dict, record: dict, flags: tuple[str, str], jobs: int) -> dict:
    """What a row's result and its place in the receipt are bound to. `key` is over everything the result is
    made from; the rest the receipt shows. The stage keeps a result and `verified` imports it only while all
    of this is the same."""
    sources = record["sources"].get(row.base, {})
    sums_only = record["sums_only"].get(row.base, [])
    made_from = [
        list(vars(row).values()),
        {name: package.version for name, package in installed.items()},
        record["root_sha256"],
        record["visible"][row.base],
        list(flags),
        jobs,
        sources,
        sums_only,
        record["cache"].get(row.base),
        record["wraps"].get(row.base),
        record["failed_sources"].get(row.base),
        producer_digest(),
    ]
    key = hashlib.sha256(json.dumps(made_from, sort_keys=True).encode()).hexdigest()
    return {"key": key, "jobs": jobs, "sources": sources, "sums_only": sums_only}


def partner(base: str) -> str:
    """The package base of the same library for the other width."""
    return base.removeprefix("lib32-") if base.startswith("lib32-") else f"lib32-{base}"


def same_widths(entries: list[dict]) -> list[dict]:
    """The entries with both widths of a library on one side: ours, or Arch's when either took Arch's."""
    fell = {e["base"]: e["fallback"] for e in entries if e["outcome"] == "arch"}
    return [
        {
            **e,
            "outcome": "arch",
            "fallback": "partner",
            "files": {},
            "detail": f"{partner(e['base'])}: {fell[partner(e['base'])]}",
        }
        if e["outcome"] == "built" and partner(e["base"]) in fell
        else e
        for e in entries
    ]


def receipt_errors(
    receipt: dict, rows: list[Row], by_base: dict[str, dict], digest: str
) -> list[str]:
    """What a stage's receipt says that the table and the image's packages do not: an empty list is a receipt
    that names each row once, ours at the pinned version with `.1`, for every image package of the base."""
    if receipt.get("schema") != RECEIPT_SCHEMA:
        return ["unknown receipt schema"]
    errors = []
    if receipt.get("table_sha256") != digest:
        errors.append("the receipt is of another table")
    entries = receipt.get("packages") or []
    bases = [entry.get("base") for entry in entries]
    if bases != [row.base for row in rows]:
        errors.append("the receipt does not name each row of the table once, in order")
        return errors
    outcomes = {
        entry.get("base"): (entry.get("outcome"), entry.get("fallback")) for entry in entries
    }
    for row, entry in zip(rows, entries, strict=True):
        where, outcome, files = row.base, entry.get("outcome"), entry.get("files") or {}
        other = outcomes.get(partner(row.base))
        if other and outcome == "built" and other[0] != "built":
            errors.append(f"{where}: ours while {partner(row.base)} is Arch's")
        if entry.get("fallback") == "partner" and (not other or other[1] in (None, "partner")):
            errors.append(f"{where}: no fallback of the other width to follow")
        if (entry.get("commit"), entry.get("pkgbuild"), entry.get("setting")) != (
            row.commit,
            row.pkgbuild,
            row.setting,
        ):
            errors.append(f"{where}: not the recipe or setting of the table")
        if entry.get("offline", "-") != row.offline or (
            row.offline != "-" and entry.get("reason") != row.reason
        ):
            errors.append(f"{where}: not the change to the recipe that the table names")
        if not set(entry.get("sums_only") or []) <= set(row.sums_only.split()):
            errors.append(f"{where}: a source held by its checksum that the table does not name")
        if outcome == "arch":
            if entry.get("fallback") not in FALLBACKS:
                errors.append(f"{where}: Arch's package without a reason")
            if files:
                errors.append(f"{where}: Arch's package with files of ours")
        elif outcome == "built":
            installed = by_base.get(row.base, {})
            missing = sorted(set(installed) - set(files))
            if missing:
                errors.append(f"{where}: {', '.join(missing)} was not built")
            for name, record in files.items():
                if name in installed and record.get("version") != rebuilt_version(
                    installed[name].version
                ):
                    errors.append(
                        f"{where}: {name} {record.get('version')} is not the pinned version with .1"
                    )
        else:
            errors.append(f"{where}: unknown outcome")
    return errors


def image_packages(inputs: Path) -> tuple[set[str], object]:
    """The names the image installs, without the omitted ones, and the pinned repository that describes them."""
    import package_files  # noqa: PLC0415 - it reads prepare-inputs.py, which reads this module

    prepare = package_files._prepare()
    repository = prepare.fetch_lists(inputs, lockfile.read_lock(), fetch=False)
    _, names = prepare.resolve_closures(repository)
    return names - set(omitted.package_names(omitted.read())), repository


def binding_errors(
    receipt: dict, rows: list[Row], by_base: dict[str, dict], record: dict
) -> list[str]:
    """What of a receipt that names each row was not made from these inputs by this code."""
    errors = []
    if receipt.get("producer") != producer_digest():
        errors.append("the receipt is of another version of the stage: build the packages again")
    if (receipt.get("root_sha256"), receipt.get("build_tools")) != (
        record["root_sha256"],
        record["tools"],
    ):
        errors.append("the receipt is of another build root")
    for row, entry in zip(rows, receipt.get("packages") or [], strict=True):
        flags = (receipt.get("flags") or {}).get(row.setting) or {}
        bound = binding(
            row,
            by_base[row.base],
            record,
            (flags.get("CFLAGS"), flags.get("CXXFLAGS")),
            entry.get("jobs"),
        )
        if any(entry.get(name) != value for name, value in bound.items()):
            errors.append(f"{row.base}: not built from the prepared inputs: build it again")
    return errors


def verified(inputs: Path, directory: Path) -> tuple[dict, dict[str, tuple[Path, str]]]:
    """A stage's receipt that holds for the table, the pinned day and the prepared inputs, and the image's
    packages it replaces."""
    rows = read_table()
    names, repository = image_packages(inputs)
    by_base = installed_by_base(names, repository.packages)
    require_in_image(rows, by_base)
    receipt = read_receipt(directory)
    errors = receipt_errors(receipt, rows, by_base, table_digest())
    if receipt.get("arch_snapshot") != lockfile.read_lock()["arch_snapshot"]:
        errors.append("the receipt is of another Arch day")
    if not errors:
        errors = binding_errors(receipt, rows, by_base, inputs_record(inputs))
    if errors:
        raise RebuiltError("; ".join(errors[:6]))
    return receipt, replacements(directory, receipt, names)


def install(root: Path, inputs: Path, directory: Path, work: Path) -> int:
    """Upgrade the image's packages in `root` to ours, with the pinned pacman (prepare-base.sh)."""
    import package_files  # noqa: PLC0415

    prepare = package_files._prepare()
    lock = lockfile.read_lock()
    policy = prepare.validate_lock(lock)
    _, ours = verified(inputs, directory)
    work.mkdir(parents=True, exist_ok=True)
    listed = work / "rebuilt.pkgs"
    listed.write_text("".join(f"{path.resolve()}\n" for _, (path, _) in sorted(ours.items())))
    if ours:
        environment = {
            **os.environ,
            "ARCH_REPLACE_ROOT": str(root),
            "ARCH_REPLACE_LIST": str(listed),
            "ARCH_REPLACE_WORK": str(work / "pacman"),
            "ARCH_VERIFY_TIME": "0",
            "ARCH_MASTER_KEYS": "-",
            "ARCH_NOT_UNPACKED": " ".join(lockfile.NOT_UNPACKED),
        }
        subprocess.run(
            [
                "bash",
                str(HERE / "prepare-base.sh"),
                str(inputs),
                policy,
                *prepare.host_arguments(lock),
            ],
            check=True,
            env=environment,
        )
    return len(ours)


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Check a package stage's output and install it into a root."
    )
    parser.add_argument("--inputs", required=True, type=Path)
    parser.add_argument("--packages", required=True, type=Path, help="the stage's output directory")
    parser.add_argument("--install", type=Path, metavar="ROOT")
    parser.add_argument("--work", type=Path)
    args = parser.parse_args()
    try:
        if args.install is None:
            _, ours = verified(args.inputs.resolve(), args.packages.resolve())
            print(f"The package stage's output holds: {len(ours)} of the image's packages are ours")
        else:
            if args.work is None:
                parser.error("--install needs --work")
            count = install(
                args.install.resolve(),
                args.inputs.resolve(),
                args.packages.resolve(),
                args.work.resolve(),
            )
            print(f"Installed {count} of our packages")
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        print(f"rebuilt_packages.py: {error}", file=sys.stderr)
        return 1
    return 0


def record_errors(record: object, rows: list[Row], digest: str) -> list[str]:
    """What the provenance's record of the stage gets wrong, without the pinned lists: the publisher holds it to
    the commit's table, and every package built is one with `.1`."""
    if not isinstance(record, dict):
        return ["the provenance records no packages of the image's own"]
    errors = receipt_errors(record, rows, {}, digest)
    for entry in record.get("packages") or []:
        files = entry.get("files") or {}
        if entry.get("outcome") == "built" and not files:
            errors.append(f"{entry.get('base')}: built with no package")
        errors += [
            f"{name}: {file.get('version')} is not a release with .1"
            for name, file in files.items()
            if not str(file.get("version", "")).endswith(".1")
        ]
    return errors


def read_receipt(directory: Path) -> dict:
    path = directory / RECEIPT
    if not path.is_file() or path.is_symlink():
        raise RebuiltError(f"{directory} holds no {RECEIPT}: the package stage did not finish")
    return json.loads(path.read_text(encoding="utf-8"))


def replacements(directory: Path, receipt: dict, names: set[str]) -> dict[str, tuple[Path, str]]:
    """Of the image's `names`, the packages that are ours: name -> (package file, version). Each file is held to
    the digest the receipt records and to the name and version it records of itself."""
    found = {}
    for entry in receipt["packages"]:
        for name, record in (entry.get("files") or {}).items():
            if name not in names:
                continue
            path = directory / "packages" / Path(record["file"]).name
            if not path.is_file() or lockfile.sha256_file(path) != record["sha256"]:
                raise RebuiltError(f"{path.name} is not the file the receipt records")
            if package_identity(path) != (name, record["version"]):
                raise RebuiltError(f"{path.name} is not {name} {record['version']}")
            found[name] = (path, record["version"])
    return found


if __name__ == "__main__":
    raise SystemExit(main())
