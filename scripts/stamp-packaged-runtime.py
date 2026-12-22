#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Record in every device framework of a package what the run built it from.

Kernarium/scripts/package-ios-frameworks.sh runs this on the frameworks it
staged from the runtime trees it built, from a clone of the commit of the run
(scripts/package-from-commit.py), and scripts/check-packaged-runtime.py holds an
application to the records (scripts/packaged_runtime.py describes them). A
Simulator slice is taken from the trees as they stand, so it gets none.

It fails, and the script publishes nothing, when the repository is not a Git work
tree of its own, when a build changed one of the files of the commit, or when an
input the build read cannot be named.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import packaged_runtime as record  # noqa: E402

DEVICE_SLICE = "ios-arm64"
GPU_PREFIX = "UML_APPLE_GPU_DEPENDENCY_PREFIX"
AOT_FRAMEWORK = "UmlArm64Aot"
AOT_RELEASE = "android/lineage-24/metadata/accepted-release.env"
# What a runtime tree read that the commit does not hold, per family: the name it
# has in the record and the cache variable that says where. `kernel` must be set.
EXTERNAL = {
    record.LINUX: (
        ("kernel", "UML_MAINLINE_618_KERNEL_ARTIFACT_DIR"),
        ("boot-base", "UML_BOOT_BASE_ARCHIVE"),
        ("network-prefix", "UML_IOS_NETWORK_DEPENDENCY_PREFIX"),
    ),
    record.ANDROID: (
        ("kernel", "UML_ANDROID17_KERNEL_ARTIFACT_DIR"),
        ("network-prefix", "UML_IOS_NETWORK_DEPENDENCY_PREFIX"),
    ),
    record.X86_64: (
        ("kernel", "UML_MAINLINE_618_KERNEL_ARTIFACT_DIR"),
        ("boot-base", "UML_BOOT_BASE_ARCHIVE"),
        ("network-prefix", "UML_IOS_NETWORK_DEPENDENCY_PREFIX"),
        ("x86-prefix", "UML_IOS_X86_DEPENDENCY_PREFIX"),
    ),
}


def say(text: str) -> None:
    print(f"stamp-packaged-runtime: {text}", file=sys.stderr)


def staged_frameworks(stage: Path) -> list[Path]:
    return sorted(stage.glob(f"*.xcframework/{DEVICE_SLICE}/*.framework"))


def cache_value(tree: Path, name: str) -> str | None:
    """A variable of a build tree's CMake cache, None where it is not set."""
    try:
        text = (tree / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
    except OSError as error:
        raise record.RuntimeRecordError(f"{tree} has no CMake cache: {error}") from error
    found = re.search(rf"^{name}(?::[A-Z]+)?=(.*)$", text, re.MULTILINE)
    return found.group(1) if found and found.group(1) else None


def aot_directory(repo: Path, tree: Path) -> Path:
    named = cache_value(tree, "UML_AOT_ARTIFACT")
    if named:
        return Path(named)
    text = (repo / AOT_RELEASE).read_text(encoding="utf-8")
    found = re.search(r"^LINEAGE24_ACCEPTED_DIRECTORY_NAME='([^']+)'$", text, re.MULTILINE)
    if not found:
        raise record.RuntimeRecordError(f"{AOT_RELEASE} names no release directory")
    return repo / ".build/android/aot" / found.group(1)


class Externals:
    """The digests of the ignored inputs of each family, each path read once."""

    def __init__(self, repo: Path, trees: dict[str, Path], with_aot: bool):
        self.repo = repo
        self.trees = trees
        self.with_aot = with_aot
        self.digests: dict[Path, str] = {}

    def digest(self, path: Path) -> str:
        if path not in self.digests:
            self.digests[path] = record.path_digest(path)
        return self.digests[path]

    def gpu(self) -> str:
        for tree in self.trees.values():
            prefix = cache_value(tree, GPU_PREFIX)
            if prefix:
                return self.digest(Path(prefix))
        raise record.RuntimeRecordError(f"no runtime tree of this package sets {GPU_PREFIX}")

    def of(self, family: str) -> dict[str, str]:
        found = {"gpu-prefix": self.gpu()}
        if family == record.GPU:
            return found
        tree = self.trees.get(family)
        if tree is None:
            raise record.RuntimeRecordError(f"the {family} runtime has no build tree")
        for key, variable in EXTERNAL[family]:
            value = cache_value(tree, variable)
            if value:
                found[key] = self.digest(Path(value))
            elif key == "kernel":
                raise record.RuntimeRecordError(f"the {family} runtime tree sets no {variable}")
        if family == record.ANDROID and self.with_aot:
            found["aot"] = self.digest(aot_directory(self.repo, tree))
        return found


def parse_tree(text: str) -> tuple[str, Path]:
    family, separator, folder = text.partition("=")
    if not separator or family not in record.FAMILIES:
        raise argparse.ArgumentTypeError(f"--tree takes FAMILY=BUILD_DIRECTORY: {text}")
    return family, Path(folder)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--repository", type=Path, required=True, help="the clone of the commit that was built"
    )
    parser.add_argument("--stage", type=Path, required=True, help="the folder of XCFrameworks")
    parser.add_argument(
        "--tree",
        type=parse_tree,
        action="append",
        default=[],
        help="FAMILY=BUILD_DIRECTORY, a runtime tree the frameworks came from",
    )
    parser.add_argument(
        "--configure",
        action="append",
        default=[],
        help="the name of a CMake value the run was given of its own",
    )
    parser.add_argument(
        "--arguments", default="", help="the packaging script's own arguments, kept for the hint"
    )
    parser.add_argument(
        "--ignore-uncommitted",
        action="store_true",
        help="the run was told to leave uncommitted changes out",
    )
    options = parser.parse_args(argv)
    repo = options.repository.resolve()

    try:
        commit = record.head_commit(repo) if record.is_work_tree(repo) else None
        if commit is None:
            say(
                f"{repo} is not the top level of a Git work tree with a commit, so the package "
                "cannot record what it was built from"
            )
            return 1
        frameworks = staged_frameworks(options.stage)
        if not frameworks:
            say(f"no device framework below {options.stage}")
            return 1
        names = {path: path.name.removesuffix(".framework") for path in frameworks}
        unknown = [path.name for path, name in names.items() if record.family_of(name) is None]
        if unknown:
            say(f"error: {', '.join(unknown)} is not a framework the record knows")
            return 1

        tree = record.Tree(repo)
        identities = {}
        for path, name in names.items():
            identity = record.macho_identity(record.runtime_binary(path))
            if identity is None:
                say(f"error: {name} has no arm64 executable in {path.parent.name}")
                return 1
            identities[path] = identity
        families = sorted({record.family_of(name) for name in names.values()})
        for family in families:
            changed = tree.uncommitted(family)
            if changed:
                say(
                    f"error: {len(changed)} files of the commit changed while the runtimes were "
                    f"built ({record.listed(changed)})"
                )
                return 1
        externals = Externals(
            repo, dict(options.tree), any(name == AOT_FRAMEWORK for name in names.values())
        )
        records = {
            path: record.make_record(
                path,
                identities[path],
                commit,
                tree.digest(record.family_of(name)),
                externals.of(record.family_of(name)),
                options.configure,
                options.arguments,
                options.ignore_uncommitted,
            )
            for path, name in names.items()
        }
        for path, stamp in records.items():
            record.write_stamp(path, stamp)
        print(f"stamp-packaged-runtime: {len(records)} frameworks record {record.short(commit)}")
        return 0
    except (record.RuntimeRecordError, OSError) as error:
        say(f"error: {error}")
        return 1


if __name__ == "__main__":
    sys.exit(main())
