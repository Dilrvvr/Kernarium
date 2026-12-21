#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The record a packaged runtime carries of the commit it was packaged from.

Kernarium/scripts/package-ios-frameworks.sh publishes the runtime frameworks and
the graphics frameworks beside them to .build/kernarium-xcframeworks, and an
application build embeds whatever is there: nothing ties the frameworks to the
commit being built. The packaging script therefore writes PackagedFrom.json into
every framework slice it publishes (scripts/stamp-packaged-runtime.py), next to
the privacy manifest and not in the binary, so the binary's own identity and
build metadata stay what the toolchain made. scripts/check-packaged-runtime.py
reads the record back from the frameworks an application embeds and compares it
with the work tree.

The record names the commit and the state of the runtime inputs at packaging:

- ``commit``: HEAD, or null outside a Git work tree;
- ``dirty``: the inputs with uncommitted changes, so that a runtime packaged
  from code no commit holds is never taken for the commit's;
- ``behind``: the inputs that changed after the runtime binary was linked, so
  that packaging without building again is never taken for a current runtime
  (the build tree itself cannot say: its own steps always run);
- ``arguments``: how it was packaged, for the command that packages it again.
"""

from __future__ import annotations

import datetime
import json
import os
import re
import subprocess
from pathlib import Path
from typing import NamedTuple

STAMP_NAME = "PackagedFrom.json"
STAMP_FORMAT = 1
# A device build that is not an archive may embed a stale runtime when this is
# set to a reason; the check logs it.
OVERRIDE_ENV = "PACKAGED_RUNTIME_OVERRIDE"
PACKAGING_SCRIPT = "Kernarium/scripts/package-ios-frameworks.sh"
GIT_SECONDS = 120
LISTED = 20
COMMIT_RE = re.compile(r"^[0-9a-f]{40}$")

# The frameworks the packaging script publishes: the runtimes, the graphics
# libraries beside them and the ahead-of-time code the Android runtime links.
PACKAGED_PREFIX = "KRuntime_"
PACKAGED_NAMES = frozenset({"MesaEGL", "MesaGallium", "KosmicKrisp", "Lavapipe", "UmlArm64Aot"})


class Input(NamedTuple):
    path: str  # a Git pathspec: a file, a folder or a glob
    linked: bool  # compiled or linked into the runtime binary by its build tree
    why: str


# The paths whose change makes a packaged runtime stale. Documentation never
# does (`counts`). A path that holds no tracked file is a defect in this list,
# which tests/tooling/kernarium/test_packaged_runtime.py checks against the tree.
INPUTS = (
    Input("darwin", True, "every engine, device, memory and platform source the runtimes link"),
    Input("Kernarium/Runtime", True, "the runtime framework's own sources and Info.plist"),
    Input("CMakeLists.txt", True, "how every runtime tree is configured"),
    Input("CMakePresets.json", True, "the presets that name the runtime trees"),
    Input("cmake", True, "the CMake modules the runtime trees include"),
    Input(":(glob)kernel/common/abi/*.h", True, "the host/kernel bridge the runtime compiles"),
    Input("kernel/common/abi/identity.env", True, "the identity of that bridge"),
    Input(
        "kernel/mainline-6.18/artifacts",
        True,
        "the accepted arm64 and Android kernels a runtime embeds",
    ),
    Input(
        "kernel/mainline-6.18/slices/x86_64/artifacts",
        True,
        "the accepted x86-64 kernel the x86-64 runtime embeds",
    ),
    Input("dependencies/manifest.tsv", False, "the pins of the libraries the prefixes hold"),
    Input(
        ":(glob)dependencies/platforms/ios-*.tsv",
        False,
        "what the iOS prefixes hold, and their digests",
    ),
    Input(
        ":(glob)dependencies/cmake/*Dependencies.cmake",
        False,
        "how the runtime links the prefixes",
    ),
    Input("dependencies/cmake/UmlThirdPartyTargets.cmake", False, "the targets of those libraries"),
    Input("dependencies/softfloat", False, "the x87 library the x86-64 engine links"),
    Input("dependencies/patches/fex", False, "the series FEXCore is built from"),
    Input("dependencies/patches/glib-ios", False, "the series glib is built from"),
    Input("dependencies/patches/libslirp", False, "the series the network provider is built from"),
    Input("dependencies/patches/libepoxy", False, "the series the GL provider is built from"),
    Input("dependencies/patches/virglrenderer", False, "the series the GPU renderer is built from"),
    Input("dependencies/patches/mesa", False, "the series the graphics frameworks are built from"),
    Input("dependencies/kosmickrisp-spirv", False, "the SPIR-V the Vulkan driver is built with"),
    Input("dependencies/llvm", False, "the LLVM archives the graphics frameworks link"),
    Input("Kernarium/PrivacyManifests", False, "copied into each framework when packaging"),
    Input(PACKAGING_SCRIPT, False, "strips, signs and checks what it publishes"),
)

# Under an input path and still not part of any runtime: documentation, and the
# macOS application, which no iOS runtime links.
UNCOUNTED_SUFFIXES = (".md",)
UNCOUNTED_PREFIXES = ("darwin/app/",)


class RuntimeRecordError(Exception):
    pass


def counts(path: str) -> bool:
    """Whether a changed path below an input path changes what a runtime is made of."""
    return not path.endswith(UNCOUNTED_SUFFIXES) and not path.startswith(UNCOUNTED_PREFIXES)


def is_packaged_framework(name: str) -> bool:
    """Whether a framework (without its extension) is one the packaging script publishes."""
    return name.startswith(PACKAGED_PREFIX) or name in PACKAGED_NAMES


def short(commit: str) -> str:
    return commit[:12]


def run_git(repo: Path, *arguments: str) -> subprocess.CompletedProcess[bytes]:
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


def specs(linked_only: bool = False) -> list[str]:
    return [item.path for item in INPUTS if item.linked or not linked_only]


def is_work_tree(repo: Path) -> bool:
    return run_git(repo, "rev-parse", "--git-dir").returncode == 0


def head_commit(repo: Path) -> str | None:
    done = run_git(repo, "rev-parse", "--verify", "--quiet", "HEAD^{commit}")
    text = done.stdout.decode("ascii", "replace").strip()
    return text if done.returncode == 0 and COMMIT_RE.fullmatch(text) else None


def has_commit(repo: Path, commit: str) -> bool:
    return run_git(repo, "cat-file", "-e", f"{commit}^{{commit}}").returncode == 0


def uncommitted(repo: Path) -> list[str]:
    """The input files the work tree holds a change to that no commit records (new files too)."""
    listing = run_git(
        repo, "status", "--porcelain=v1", "-z", "--untracked-files=all", "--", *specs()
    )
    if listing.returncode != 0:
        raise RuntimeRecordError(
            f"git status failed in {repo}: {listing.stderr.decode('utf-8', 'replace').strip()}"
        )
    fields = listing.stdout.decode("utf-8", "surrogateescape").split("\0")
    found: set[str] = set()
    index = 0
    while index < len(fields):
        entry = fields[index]
        index += 1
        if len(entry) < 4:
            continue
        if counts(entry[3:]):
            found.add(entry[3:])
        if entry[0] in "RC":
            index += 1  # the rename's origin
    return sorted(found)


def changed_since(repo: Path, commit: str) -> list[str]:
    """The input files whose committed content differs between a commit and HEAD."""
    return git_paths(repo, "diff", "--name-only", "-z", commit, "HEAD", "--", *specs())


def newer_than(repo: Path, binary: Path) -> list[str]:
    """The inputs the runtime links that were written after its binary was."""
    built = binary.stat().st_mtime_ns
    names = git_paths(
        repo, "ls-files", "-z", "--cached", "--others", "--exclude-standard", "--", *specs(True)
    )
    newer = []
    for name in names:
        try:
            if (repo / name).stat().st_mtime_ns > built:
                newer.append(name)
        except OSError:
            continue  # a tracked file the work tree no longer has
    return newer


def listed(names: list[str]) -> str:
    text = ", ".join(names[:3])
    return text + (f" and {len(names) - 3} more" if len(names) > 3 else "")


def runtime_binary(framework: Path) -> Path:
    return framework / framework.name.removesuffix(".framework")


def make_record(repo: Path, linked: list[Path], arguments: str) -> dict:
    """What the packaging run at this work tree records."""
    record: dict = {
        "format": STAMP_FORMAT,
        "arguments": arguments,
        "packaged_at": datetime.datetime.now(datetime.UTC).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "commit": None,
        "dirty": [],
        "dirty_count": 0,
        "behind": [],
    }
    if not is_work_tree(repo):
        return record
    record["commit"] = head_commit(repo)
    dirty = uncommitted(repo)
    record["dirty"] = dirty[:LISTED]
    record["dirty_count"] = len(dirty)
    behind: set[str] = set()
    for framework in linked:
        binary = runtime_binary(framework)
        if binary.is_file():
            behind.update(newer_than(repo, binary))
    record["behind"] = sorted(behind)[:LISTED]
    return record


def write_stamps(frameworks: list[Path], record: dict) -> None:
    for framework in frameworks:
        text = json.dumps(
            {**record, "framework": framework.name.removesuffix(".framework")},
            indent=2,
            sort_keys=True,
        )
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


def stale_reasons(
    repo: Path, record: dict, now: list[str], changes: dict[str, list[str]]
) -> list[str]:
    """Why a framework's record is not the commit being built, empty if it is.

    `now` is the work tree's uncommitted input files and `changes` the memo of
    the committed ones since each commit asked about.
    """
    commit = record.get("commit")
    if not isinstance(commit, str) or not COMMIT_RE.fullmatch(commit):
        return ["it records no commit: it was packaged outside a Git work tree"]
    reasons = []
    if record.get("dirty_count"):
        reasons.append(
            f"it was packaged with {record['dirty_count']} uncommitted input files "
            f"({listed(list(record.get('dirty', [])))})"
        )
    if record.get("behind"):
        reasons.append(
            f"its runtime was linked before {listed(list(record['behind']))} last changed "
            "(packaged without building again)"
        )
    if not has_commit(repo, commit):
        reasons.append(f"the commit {short(commit)} it was packaged at is not in this repository")
    else:
        if commit not in changes:
            changes[commit] = changed_since(repo, commit)
        if changes[commit]:
            reasons.append(
                f"{len(changes[commit])} runtime input files changed since {short(commit)} "
                f"({listed(changes[commit])})"
            )
    if now:
        reasons.append(f"{len(now)} runtime input files have uncommitted changes ({listed(now)})")
    return reasons


def repackage_command(frameworks: list[str], arguments: str | None) -> str:
    """The command that packages again, as the record's own run gave it when it can."""
    if arguments:
        return f"{PACKAGING_SCRIPT} {arguments}"
    if any(name.startswith("KRuntime_X86_64_") for name in frameworks):
        return f"{PACKAGING_SCRIPT} --runtimes x86_64"
    if any(name.startswith("KRuntime_Android_") for name in frameworks):
        return f"{PACKAGING_SCRIPT} --runtimes android"
    return PACKAGING_SCRIPT


def override_is_set(value: str | None) -> bool:
    return value is not None and value.strip() not in ("", "0")


def override_from_environment() -> str | None:
    return os.environ.get(OVERRIDE_ENV)
