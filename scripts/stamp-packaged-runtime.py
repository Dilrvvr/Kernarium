#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Record the inputs a runtime was built from in every framework a package holds.

Kernarium/scripts/package-ios-frameworks.sh calls this in three steps, so that
each framework slice carries PackagedFrom.json and
scripts/check-packaged-runtime.py can hold an application to it
(scripts/packaged_runtime.py describes the record):

  begin   before the runtime trees are built: keep the content of the runtime
          inputs, in a file of the packaging run's own;
  stamp   with the frameworks staged: require the inputs to hold the same
          content, and every staged executable to be the one its build tree
          holds now, then write the records;
  verify  before the package is published: the same requirements again.

It fails, and the script publishes nothing, when the checkout is not a Git
work tree of its own, when an input changed meanwhile, or when a staged
executable is not the live build's (another build ran, or the output was
removed): the record would describe other bytes than the package holds. A
runtime packaged from uncommitted changes is published with a warning, and an
application build refuses it unless it is told to go on.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import packaged_runtime as record  # noqa: E402

REFUSAL = (
    "a device build of an application refuses this runtime (scripts/check-packaged-runtime.py)"
)
SNAPSHOT_FORMAT = 1


def say(text: str) -> None:
    print(f"stamp-packaged-runtime: {text}", file=sys.stderr)


def staged_frameworks(stage: Path) -> list[Path]:
    return sorted(stage.glob("*.xcframework/*/*.framework"))


def read_snapshot(path: Path) -> dict[str, dict[str, str]]:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
        families = data["families"]
        if data["format"] != SNAPSHOT_FORMAT or not isinstance(families, dict):
            raise ValueError("another format")
    except (OSError, ValueError, KeyError) as error:
        raise record.RuntimeRecordError(f"{path} is not the record of begin: {error}") from error
    return families


def live_identities(text: str) -> dict[tuple[str, str], record.Identity]:
    """(framework, platform) -> the identity of each live build output named."""
    found = {}
    for line in text.splitlines():
        if not line:
            continue
        framework = Path(line)
        identity = record.macho_identity(record.runtime_binary(framework))
        if identity is not None:
            found[framework.name.removesuffix(".framework"), identity.platform] = identity
    return found


def check_inputs(tree: record.Tree, frameworks: list[Path], before: dict) -> list[str]:
    """What changed in the inputs of the frameworks' families since `begin`."""
    problems = []
    for family in sorted(
        {record.family_of(path.name.removesuffix(".framework")) for path in frameworks}
    ):
        if family not in before:
            problems.append(f"begin recorded no inputs of the {family} frameworks")
            continue
        moved = record.differing(before[family], tree.hashes.family(family))
        if moved:
            problems.append(
                f"{len(moved)} runtime input files changed while packaging "
                f"({record.listed(moved)}); package again"
            )
    return problems


def check_executables(
    frameworks: list[Path], live: dict[tuple[str, str], record.Identity]
) -> tuple[list[str], dict[Path, record.Identity]]:
    """Each staged executable against the live build output of the same framework and platform."""
    problems = []
    staged = {}
    for path in frameworks:
        name = path.name.removesuffix(".framework")
        identity = record.macho_identity(record.runtime_binary(path))
        if identity is None:
            problems.append(f"{name} has no arm64 executable in {path.parent.name}")
            continue
        staged[path] = identity
        source = live.get((name, identity.platform))
        if source is None:
            problems.append(
                f"{name} ({identity.platform}) has no build output to hold the staged executable to"
            )
        elif source.uuid != identity.uuid:
            problems.append(
                f"the staged {name} ({identity.platform}) is not the executable its build holds "
                f"now: it was built again while packaging"
            )
    return problems, staged


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("step", choices=("begin", "stamp", "verify"))
    parser.add_argument(
        "--repository", type=Path, required=True, help="the checkout being packaged"
    )
    parser.add_argument(
        "--snapshot", type=Path, required=True, help="the packaging run's record of begin"
    )
    parser.add_argument("--stage", type=Path, help="the folder of XCFrameworks")
    parser.add_argument(
        "--sources",
        default="",
        help="the live framework folders the stage was made from, one per line",
    )
    parser.add_argument(
        "--arguments", default="", help="the packaging script's own arguments, kept for the hint"
    )
    options = parser.parse_args(argv)
    repo = options.repository.resolve()

    try:
        if not record.is_work_tree(repo) or record.head_commit(repo) is None:
            say(
                f"{repo} is not the top level of a Git work tree with a commit, so the package "
                "cannot record the inputs it is built from"
            )
            return 1
        tree = record.Tree(repo)
        if options.step == "begin":
            families = {family: tree.hashes.family(family) for family in record.FAMILIES}
            options.snapshot.write_text(
                json.dumps({"format": SNAPSHOT_FORMAT, "families": families}), encoding="utf-8"
            )
            return 0

        if options.stage is None:
            say(f"{options.step} needs --stage")
            return 2
        frameworks = staged_frameworks(options.stage)
        if not frameworks:
            say(f"no framework below {options.stage}")
            return 1
        unknown = [
            path.name
            for path in frameworks
            if record.family_of(path.name.removesuffix(".framework")) is None
        ]
        if unknown:
            say(f"error: {', '.join(unknown)} is not a framework the record knows")
            return 1
        before = read_snapshot(options.snapshot)
        problems = check_inputs(tree, frameworks, before)
        executables, staged = check_executables(frameworks, live_identities(options.sources))
        problems += executables
        for problem in problems:
            say(f"error: {problem}")
        if problems:
            return 1

        if options.step == "verify":
            for path in frameworks:
                stamp = record.read_stamp(path)
                name = path.name.removesuffix(".framework")
                family = record.family_of(name)
                if (
                    stamp is None
                    or stamp.get("binary") != staged[path].uuid
                    or stamp.get("inputs") != tree.digest(family)
                ):
                    say(f"error: the record of {name} is not that of the package being published")
                    return 1
            return 0

        commit = record.head_commit(repo)
        for family in sorted(
            {record.family_of(p.name.removesuffix(".framework")) for p in frameworks}
        ):
            dirty = tree.uncommitted(family)
            if dirty:
                say(
                    f"warning: {len(dirty)} runtime input files have uncommitted changes "
                    f"({record.listed(dirty)}); {REFUSAL}"
                )
        for path in frameworks:
            family = record.family_of(path.name.removesuffix(".framework"))
            stamp = record.make_record(
                path,
                staged[path],
                commit,
                len(tree.uncommitted(family)),
                tree.digest(family),
                options.arguments,
            )
            record.write_stamp(path, stamp)
        print(f"stamp-packaged-runtime: {len(frameworks)} frameworks record {record.short(commit)}")
        return 0
    except record.RuntimeRecordError as error:
        say(f"error: {error}")
        return 1


if __name__ == "__main__":
    sys.exit(main())
