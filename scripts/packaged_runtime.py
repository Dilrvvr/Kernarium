#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The record a packaged runtime carries of the inputs its bytes were built from.

Kernarium/scripts/package-ios-frameworks.sh publishes the runtime frameworks and
the graphics frameworks beside them to .build/kernarium-xcframeworks, and an
application build embeds whatever is there: nothing ties the frameworks to the
commit being built. The packaging script therefore writes PackagedFrom.json into
every framework slice it publishes (scripts/stamp-packaged-runtime.py), next to
the privacy manifest and not in the binary, so the binary's own identity and
build metadata stay what the toolchain made. scripts/check-packaged-runtime.py
reads the record back from the frameworks an application embeds and compares it
with the work tree.

A device package is built from the commit and from nothing else: the packaging
script resolves HEAD once, clones the commit into a folder of the run's own and
configures and builds the runtimes there, in folders that did not exist before
(scripts/package-from-commit.py). Each device slice then records, and no file
name:

- ``inputs``: a digest of the content of the runtime's inputs (`INPUTS`, the
  rows of the runtime's family) in the commit's files that were built, so that a
  change, a deletion, a move, or a change that was changed back is judged by
  what the inputs hold and not by file times or by which commit named them;
- ``binary``, ``platform``, ``framework``: the identity of the executable, which
  the application's embedded copy must still have;
- ``commit``: the commit that was built;
- ``external``: digests of the ignored inputs the build read (the accepted
  kernel and boot base, the dependency prefixes, the AOT artifact);
- ``configure``: the names of the CMake values the run was given of its own
  (``--configure-arg``), which an archive refuses;
- ``ignored_uncommitted``: whether the run was told to leave uncommitted changes
  out (``--ignore-uncommitted``), which every check refuses;
- ``arguments``: how it was packaged, for the command that packages it again.

The check names what changed from the commit and the work tree. The record
never does: the application bundle ships it.
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import stat
import struct
import subprocess
import time
from pathlib import Path
from typing import NamedTuple

STAMP_NAME = "PackagedFrom.json"
STAMP_FORMAT = 4
# A device build that is not an archive may embed a stale runtime when this
# carries the id the error names; the check logs it.
OVERRIDE_ENV = "PACKAGED_RUNTIME_OVERRIDE"
PACKAGING_SCRIPT = "Kernarium/scripts/package-ios-frameworks.sh"
GIT_SECONDS = 120
LISTED = 3
COMMIT_RE = re.compile(r"^[0-9a-f]{40}(?:[0-9a-f]{24})?$")

# The frameworks the packaging script publishes: the runtimes, the graphics
# libraries beside them and the ahead-of-time code the Android runtime links.
PACKAGED_PREFIX = "KRuntime_"
PACKAGED_NAMES = frozenset({"MesaEGL", "MesaGallium", "KosmicKrisp", "Lavapipe", "UmlArm64Aot"})

# What a framework is made of decides which inputs it has: each runtime embeds
# its own accepted kernel, and only the x86-64 runtime links FEX.
LINUX, ANDROID, X86_64, GPU = "linux", "android", "x86_64", "gpu"
FAMILIES = (LINUX, ANDROID, X86_64, GPU)


class Input(NamedTuple):
    path: str  # a Git pathspec: a file, a folder or a glob
    families: frozenset[str] | None  # the families it belongs to, None for all of them
    why: str


# The paths whose change makes a packaged runtime stale. Documentation never
# does (`counts`). A path that holds no tracked file is a defect in this list,
# which tests/tooling/kernarium/test_packaged_runtime.py checks against the tree.
INPUTS = (
    Input("darwin", None, "every engine, device, memory and platform source the runtimes link"),
    Input("Kernarium/Runtime", None, "the runtime framework's own sources and Info.plist"),
    Input(
        "tools/rootfs/boot-ramdisk/init",
        frozenset({LINUX, X86_64}),
        "the /init a Linux runtime embeds",
    ),
    Input(
        "tools/rootfs/boot-ramdisk/BootBase.cmake",
        frozenset({LINUX, X86_64}),
        "how a Linux runtime selects its boot base",
    ),
    Input(
        "tools/rootfs/boot-ramdisk/accepted-aarch64.env",
        frozenset({LINUX}),
        "the boot base the arm64 Linux runtime embeds",
    ),
    Input(
        "tools/rootfs/boot-ramdisk/accepted-x86_64.env",
        frozenset({X86_64}),
        "the boot base the x86-64 runtime embeds",
    ),
    Input("CMakeLists.txt", None, "how every runtime tree is configured"),
    Input("CMakePresets.json", None, "the presets that name the runtime trees"),
    Input("cmake", None, "the CMake modules the runtime trees include"),
    Input("kernel/CMakeLists.txt", None, "which accepted kernel a runtime tree takes"),
    Input("kernel/common/artifacts/KernelArtifact.cmake", None, "how that kernel is imported"),
    Input(":(glob)kernel/common/*/*.h", None, "the bridge and device headers the runtime compiles"),
    Input("tools/arm64-tests/sme_encoding_table.py", None, "reads the streaming tables' encodings"),
    Input("kernel/common/abi/identity.env", None, "the identity of that bridge"),
    Input(
        "kernel/mainline-6.18/artifacts/accepted-4k.env",
        frozenset({LINUX}),
        "the accepted arm64 kernel the Linux runtime embeds",
    ),
    Input(
        "kernel/mainline-6.18/artifacts/accepted-android-4k.env",
        frozenset({ANDROID}),
        "the accepted Android kernel the Android runtime embeds",
    ),
    Input(
        "kernel/common/config/darwin-uml.fragment",
        frozenset({ANDROID}),
        "the kernel stack size the AOT runtime is compiled with",
    ),
    Input(
        "android/lineage-24/metadata/accepted-aot.env",
        frozenset({ANDROID}),
        "which AOT artifact the Android runtime's translated code is",
    ),
    Input(
        "android/lineage-24/metadata/accepted-release.env",
        frozenset({ANDROID}),
        "the Android release that artifact was made from",
    ),
    Input(
        "kernel/mainline-6.18/slices/x86_64/artifacts",
        frozenset({X86_64}),
        "the accepted x86-64 kernel the x86-64 runtime embeds",
    ),
    Input("dependencies/manifest.tsv", None, "the pins of the libraries the prefixes hold"),
    Input(
        ":(glob)dependencies/platforms/ios-*.tsv",
        None,
        "what the iOS prefixes hold, and their digests",
    ),
    Input(
        ":(glob)dependencies/cmake/*Dependencies.cmake",
        None,
        "how the runtime links the prefixes",
    ),
    Input("dependencies/cmake/UmlThirdPartyTargets.cmake", None, "the targets of those libraries"),
    Input(
        "dependencies/softfloat",
        frozenset({X86_64}),
        "the x87 library the x86-64 engine links",
    ),
    Input(
        "dependencies/patches/fex",
        frozenset({X86_64}),
        "the series FEXCore is built from",
    ),
    Input("dependencies/patches/glib-ios", None, "the series glib is built from"),
    Input("dependencies/patches/libslirp", None, "the series the network provider is built from"),
    Input("dependencies/patches/libepoxy", None, "the series the GL provider is built from"),
    Input("dependencies/patches/virglrenderer", None, "the series the GPU renderer is built from"),
    Input("dependencies/patches/mesa", None, "the series the graphics frameworks are built from"),
    Input("dependencies/kosmickrisp-spirv", None, "the SPIR-V the Vulkan driver is built with"),
    Input("dependencies/llvm", None, "the LLVM archives the graphics frameworks link"),
    Input("Kernarium/PrivacyManifests", None, "copied into each framework when packaging"),
    Input(PACKAGING_SCRIPT, None, "builds, strips, signs and checks what it publishes"),
)

# Under an input path and still not part of any runtime: documentation, and the
# macOS application, which no iOS runtime links.
UNCOUNTED_SUFFIXES = (".md",)
UNCOUNTED_PREFIXES = ("darwin/app/",)

# Mach-O platform numbers of the slices the packaging script publishes.
PLATFORMS = {2: "ios", 7: "ios-simulator"}


class RuntimeRecordError(Exception):
    pass


class Identity(NamedTuple):
    uuid: str
    platform: str


def counts(path: str) -> bool:
    """Whether a changed path below an input path changes what a runtime is made of."""
    return not path.endswith(UNCOUNTED_SUFFIXES) and not path.startswith(UNCOUNTED_PREFIXES)


def family_of(framework: str) -> str | None:
    """The family of a framework (without its extension), None for one that is not packaged."""
    if framework.startswith(PACKAGED_PREFIX + "X86_64_"):
        return X86_64
    if framework.startswith(PACKAGED_PREFIX + "Android_") or framework == "UmlArm64Aot":
        return ANDROID
    if framework.startswith(PACKAGED_PREFIX):
        return LINUX
    return GPU if framework in PACKAGED_NAMES else None


def is_packaged_framework(name: str) -> bool:
    """Whether a framework (without its extension) is one the packaging script publishes."""
    return family_of(name) is not None


def short(commit: str) -> str:
    return commit[:12]


def run_git(repo: Path, *arguments: str) -> subprocess.CompletedProcess:
    try:
        return subprocess.run(
            ["git", "-C", str(repo), *arguments],
            check=False,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            timeout=GIT_SECONDS,
        )
    except (OSError, subprocess.SubprocessError) as error:
        raise RuntimeRecordError(f"git cannot run in {repo}: {error}") from error


def git_paths(repo: Path, *arguments: str) -> list[str]:
    """The NUL separated paths a Git command prints, those that count."""
    done = run_git(repo, *arguments)
    if done.returncode != 0:
        raise RuntimeRecordError(
            f"git {arguments[0]} failed in {repo}: {done.stderr.decode('utf-8', 'replace').strip()}"
        )
    names = done.stdout.decode("utf-8", "surrogateescape").split("\0")
    return sorted({name for name in names if name and counts(name)})


def specs(family: str) -> list[str]:
    return [item.path for item in INPUTS if item.families is None or family in item.families]


def is_work_tree(repo: Path) -> bool:
    """Whether `repo` is itself the top level of a Git work tree, not a folder inside another's.

    A source export unpacked below another checkout would otherwise take that
    checkout's commit for its own.
    """
    done = run_git(repo, "rev-parse", "--show-toplevel")
    if done.returncode != 0:
        return False
    top = Path(done.stdout.decode("utf-8", "surrogateescape").strip())
    try:
        return top.resolve() == repo.resolve()
    except OSError:
        return False


def head_commit(repo: Path) -> str | None:
    done = run_git(repo, "rev-parse", "--verify", "--quiet", "HEAD^{commit}")
    text = done.stdout.decode("ascii", "replace").strip()
    return text if done.returncode == 0 and COMMIT_RE.fullmatch(text) else None


def has_commit(repo: Path, commit: str) -> bool:
    return run_git(repo, "cat-file", "-e", f"{commit}^{{commit}}").returncode == 0


def uncommitted(repo: Path, family: str) -> list[str]:
    """The input files of a family whose work tree state no commit holds (new files too).

    A move is a removal and an addition: the origin of a rename that goes to an
    excluded place is still a changed input.
    """
    listing = run_git(
        repo,
        "status",
        "--porcelain=v1",
        "-z",
        "--untracked-files=all",
        "--no-renames",
        "--",
        *specs(family),
    )
    if listing.returncode != 0:
        raise RuntimeRecordError(
            f"git status failed in {repo}: {listing.stderr.decode('utf-8', 'replace').strip()}"
        )
    fields = listing.stdout.decode("utf-8", "surrogateescape").split("\0")
    return sorted({entry[3:] for entry in fields if len(entry) >= 4 and counts(entry[3:])})


def changed_since(repo: Path, commit: str, family: str) -> list[str]:
    """The input files of a family that differ between a commit and HEAD, a move counted twice."""
    return git_paths(
        repo, "diff", "--no-renames", "--name-only", "-z", commit, "HEAD", "--", *specs(family)
    )


class Hashes:
    """The content of the inputs of each family, read once."""

    def __init__(self, repo: Path):
        self.repo = repo
        self.files: dict[str, str] = {}
        self.families: dict[str, dict[str, str]] = {}

    def of(self, name: str) -> str | None:
        """The digest of a file's content and kind, None where the work tree has no such file."""
        if name in self.files:
            return self.files[name]
        path = self.repo / name
        try:
            mode = os.lstat(path).st_mode
            if stat.S_ISLNK(mode):
                kind, data = "l", os.readlink(path).encode("utf-8", "surrogateescape")
            elif stat.S_ISREG(mode):
                kind, data = "x" if mode & 0o111 else "f", path.read_bytes()
            else:
                return None  # a folder, or the commit a nested repository is at
        except OSError:
            return None  # tracked, and removed from the work tree
        self.files[name] = kind + hashlib.sha256(data).hexdigest()
        return self.files[name]

    def family(self, family: str) -> dict[str, str]:
        """Path -> content digest of every input file of a family the work tree holds."""
        if family not in self.families:
            names = git_paths(
                self.repo,
                "ls-files",
                "-z",
                "--cached",
                "--others",
                "--exclude-standard",
                "--",
                *specs(family),
            )
            found = {}
            for name in names:
                digest = self.of(name)
                if digest is not None:
                    found[name] = digest
            self.families[family] = found
        return self.families[family]


def inputs_digest(files: dict[str, str]) -> str:
    """One digest of a family's input files: their names, kinds and content."""
    text = "".join(f"{name}\0{digest}\n" for name, digest in sorted(files.items()))
    return hashlib.sha256(text.encode("utf-8", "surrogateescape")).hexdigest()


def differing(before: dict[str, str], now: dict[str, str]) -> list[str]:
    """The paths one set of input files holds that the other does not, or holds as other content."""
    return sorted(name for name in before.keys() | now.keys() if before.get(name) != now.get(name))


def listed(names: list[str]) -> str:
    text = ", ".join(names[:LISTED])
    return text + (f" and {len(names) - LISTED} more" if len(names) > LISTED else "")


def macho_identity(path: Path) -> Identity | None:
    """The UUID and platform of an arm64 Mach-O executable, None for any other file."""
    try:
        with path.open("rb") as handle:
            head = handle.read(8)
            offset = 0
            if head[:4] == b"\xca\xfe\xba\xbe":  # fat: the arm64 member
                handle.seek(0)
                header = handle.read(8)
                (count,) = struct.unpack(">I", header[4:8])
                members = [struct.unpack(">5I", handle.read(20)) for _ in range(min(count, 8))]
                chosen = next((m for m in members if m[0] == 0x0100000C), None)
                if chosen is None:
                    return None
                offset = chosen[2]
            handle.seek(offset)
            header = handle.read(32)
            if len(header) < 32 or header[:4] != b"\xcf\xfa\xed\xfe":
                return None
            commands, size = struct.unpack("<II", header[16:24])
            data = handle.read(size)
    except OSError:
        return None
    uuid = None
    platform = None
    position = 0
    for _ in range(commands):
        if position + 8 > len(data):
            return None
        command, length = struct.unpack("<II", data[position : position + 8])
        if length < 8 or position + length > len(data):
            return None
        if command == 0x1B and length >= 24:  # LC_UUID
            uuid = data[position + 8 : position + 24].hex().upper()
        elif command == 0x32 and length >= 12:  # LC_BUILD_VERSION
            (number,) = struct.unpack("<I", data[position + 8 : position + 12])
            platform = PLATFORMS.get(number, f"platform-{number}")
        position += length
    if uuid is None or platform is None:
        return None
    return Identity(uuid, platform)


def runtime_binary(framework: Path) -> Path:
    return framework / framework.name.removesuffix(".framework")


def path_digest(path: Path) -> str:
    """A digest of a file, or of a folder's files and links by their relative names."""
    total = hashlib.sha256()

    def add(name: str, entry: Path) -> None:
        if entry.is_symlink():
            kind, data = "l", os.readlink(entry).encode("utf-8", "surrogateescape")
        else:
            digest = hashlib.sha256()
            with entry.open("rb") as handle:
                for block in iter(lambda: handle.read(1 << 20), b""):
                    digest.update(block)
            kind, data = "f", digest.hexdigest().encode("ascii")
        total.update(name.encode("utf-8", "surrogateescape") + b"\0" + kind.encode() + data + b"\n")

    if path.is_file():
        add("", path)
    elif path.is_dir():
        for folder, folders, files in os.walk(path):
            folders.sort()
            base = Path(folder)
            for name in sorted(files + [n for n in folders if (base / n).is_symlink()]):
                add((base / name).relative_to(path).as_posix(), base / name)
    else:
        raise RuntimeRecordError(f"{path} is not an input the record can name")
    return total.hexdigest()


def make_record(
    framework: Path,
    identity: Identity,
    commit: str,
    digest: str,
    external: dict[str, str],
    configure: list[str],
    arguments: str,
    ignored_uncommitted: bool,
) -> dict:
    """What the packaging run records in one framework slice."""
    name = framework.name.removesuffix(".framework")
    family = family_of(name)
    if family is None:
        raise RuntimeRecordError(f"{name} is not a framework the packaging script publishes")
    return {
        "format": STAMP_FORMAT,
        "framework": name,
        "family": family,
        "platform": identity.platform,
        "binary": identity.uuid,
        "commit": commit,
        "inputs": digest,
        "external": external,
        "configure": configure,
        "ignored_uncommitted": ignored_uncommitted,
        "arguments": arguments,
        "packaged_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    }


def write_stamp(framework: Path, record: dict) -> None:
    text = json.dumps(record, indent=2, sort_keys=True)
    (framework / STAMP_NAME).write_text(text + "\n", encoding="utf-8")


def read_stamp(framework: Path) -> dict | None:
    """The record of a framework, None where it has none."""
    path = framework / STAMP_NAME
    if not path.is_file():
        return None
    try:
        record = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise RuntimeRecordError(f"{path} is unreadable: {error}") from error
    if not isinstance(record, dict) or record.get("format") != STAMP_FORMAT:
        raise RuntimeRecordError(f"{path} is not a format {STAMP_FORMAT} record")
    return record


class Tree:
    """The work tree an application is built from, and what it holds of the inputs."""

    def __init__(self, repo: Path):
        self.repo = repo
        self.hashes = Hashes(repo)
        self.dirty: dict[str, list[str]] = {}
        self.moved: dict[tuple[str, str], list[str]] = {}

    def digest(self, family: str) -> str:
        return inputs_digest(self.hashes.family(family))

    def uncommitted(self, family: str) -> list[str]:
        if family not in self.dirty:
            self.dirty[family] = uncommitted(self.repo, family)
        return self.dirty[family]

    def changed_since(self, commit: str, family: str) -> list[str]:
        if (commit, family) not in self.moved:
            self.moved[commit, family] = changed_since(self.repo, commit, family)
        return self.moved[commit, family]


def stale_reasons(
    tree: Tree, framework: Path, record: dict | None, archive: bool = False
) -> list[str]:
    """Why a framework in an application is not what the commit being built needs, empty if it is.

    A record vouches for the inputs and for the executable's identity; the names
    of what changed come from Git here and are never in the record. An archive
    also refuses a runtime that was configured with values of its own.
    """
    name = framework.name.removesuffix(".framework")
    if record is None:
        return [f"it has no {STAMP_NAME}: this script did not build it from a commit"]
    family = family_of(name)
    commit = record.get("commit")
    inputs = record.get("inputs")
    configure = record.get("configure")
    if (
        record.get("framework") != name
        or record.get("family") != family
        or not isinstance(commit, str)
        or not COMMIT_RE.fullmatch(commit)
        or not isinstance(inputs, str)
        or not isinstance(record.get("external"), dict)
        or not isinstance(record.get("ignored_uncommitted"), bool)
        or not isinstance(configure, list)
        or not all(isinstance(value, str) for value in configure)
    ):
        return [f"its {STAMP_NAME} is not the record of {name}"]
    reasons = []
    identity = macho_identity(runtime_binary(framework))
    if identity is None:
        reasons.append("it has no arm64 executable to compare with its record")
    elif identity.uuid != record.get("binary") or identity.platform != record.get("platform"):
        reasons.append(
            "its executable is not the one that was packaged "
            f"(identity {identity.uuid[:8]} {identity.platform}, record "
            f"{str(record.get('binary'))[:8]} {record.get('platform')})"
        )
    if tree.digest(family) != inputs:
        names = sorted(
            set(tree.uncommitted(family))
            | set(tree.changed_since(commit, family) if has_commit(tree.repo, commit) else [])
        )
        if names:
            reasons.append(
                f"{len(names)} runtime input files differ from those it was built from "
                f"({listed(names)})"
            )
        elif has_commit(tree.repo, commit):
            reasons.append(
                "the runtime inputs differ from those it was built from "
                "(the work tree no longer holds the files the change was in)"
            )
        else:
            reasons.append(
                "the runtime inputs differ from those it was built from "
                f"(the commit {short(commit)} it was built from is not in this repository)"
            )
    elif tree.uncommitted(family):
        now = tree.uncommitted(family)
        reasons.append(f"{len(now)} runtime input files have uncommitted changes ({listed(now)})")
    if configure and archive:
        reasons.append(f"it was configured with values of its own ({listed(configure)})")
    if record["ignored_uncommitted"]:
        reasons.append(
            "it was packaged with --ignore-uncommitted, so it may lack changes of the work "
            "it was made from"
        )
    return reasons


def repackage_command(frameworks: list[str], arguments: str | None) -> str:
    """The command that packages again, as the record's own run gave it when it can."""
    if arguments:
        return f"{PACKAGING_SCRIPT} {arguments}"
    if any(family_of(name) == X86_64 for name in frameworks):
        return f"{PACKAGING_SCRIPT} --runtimes x86_64"
    if any(family_of(name) == ANDROID for name in frameworks):
        return f"{PACKAGING_SCRIPT} --runtimes android"
    return PACKAGING_SCRIPT


def override_id(members: list[dict]) -> str:
    """The id of what a build would go on with: each stale framework with the identity of its
    executable, what its record says it was built from, the inputs the work tree holds now and
    the findings.

    The override must carry it, so that it excuses these findings about these bytes and these
    sources, and not the next ones.
    """
    text = json.dumps(sorted(members, key=lambda member: member["framework"]), sort_keys=True)
    return hashlib.sha256(text.encode("utf-8", "surrogateescape")).hexdigest()[:12]


def override_reason(value: str | None, expected: str) -> str | None:
    """The reason that goes with the id in the override, None where it does not carry the id.

    An empty reason is "".
    """
    if value is None:
        return None
    words = value.split()
    if expected.lower() not in (word.lower() for word in words):
        return None
    return " ".join(word for word in words if word.lower() != expected.lower())


def override_from_environment() -> str | None:
    return os.environ.get(OVERRIDE_ENV)
