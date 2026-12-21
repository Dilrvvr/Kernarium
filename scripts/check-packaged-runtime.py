#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check that the runtime an application embeds was packaged from the commit being built.

Kernarium/scripts/package-ios-frameworks.sh is a separate step from the
application build, and the build embeds whatever .build/kernarium-xcframeworks
holds. A device build made days after the packaging then carries a runtime that
lacks every change to the runtime's inputs since, and nothing says so. The
packaging script records the commit and the state of the inputs in each
framework it publishes (scripts/packaged_runtime.py); this reads that record
back from the frameworks of the built application and compares it with the work
tree. A framework fails when:

  - it has no record (it was packaged before the record existed);
  - its record names no commit, or a commit this checkout does not have;
  - an input (scripts/packaged_runtime.py INPUTS) changed between that commit
    and HEAD, or has uncommitted changes now;
  - it was packaged with uncommitted changes in the inputs, or from a runtime
    linked before an input last changed.

A device build of an application runs it (the "Check packaged runtime" build
phase of Andarium and Deckarium; a Simulator or test build does not). The
finding names what is stale and the command that packages it again. A build
that is not an archive may go on with PACKAGED_RUNTIME_OVERRIDE set to the
reason (a build setting or an environment value): the log then carries the
finding as a warning with that reason. An archive never takes it: packaging the
runtime again is the answer, not a decision.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import packaged_runtime as record  # noqa: E402


def emit(level: str, text: str, *details: str) -> None:
    print(f"{level}: {text}", file=sys.stderr)
    for line in details:
        print(f"    {line}", file=sys.stderr)


def embedded_frameworks(app: Path) -> list[Path]:
    folder = app / "Frameworks"
    if not folder.is_dir():
        return []
    return sorted(
        path
        for path in folder.glob("*.framework")
        if record.is_packaged_framework(path.name.removesuffix(".framework"))
    )


def findings(repo: Path, frameworks: list[Path]) -> tuple[dict, list[str]]:
    """Frameworks grouped by why they are stale (reasons -> [(name, arguments)]), and the
    commits of those that are current."""
    stale: dict[tuple[str, ...], list[tuple[str, str | None]]] = {}
    current: list[str] = []
    work_tree = record.is_work_tree(repo)
    changes: dict[str, list[str]] = {}
    now = record.uncommitted(repo) if work_tree else []
    for framework in frameworks:
        name = framework.name.removesuffix(".framework")
        try:
            stamp = record.read_stamp(framework)
        except record.RuntimeRecordError as error:
            stale.setdefault((str(error),), []).append((name, None))
            continue
        if stamp is None:
            reasons = [f"it has no {record.STAMP_NAME}: it was packaged before the record existed"]
        elif not work_tree:
            reasons = ["this is not a Git work tree, so there is no commit to compare"]
        else:
            reasons = record.stale_reasons(repo, stamp, now, changes)
        if reasons:
            arguments = stamp.get("arguments") if stamp else None
            stale.setdefault(tuple(reasons), []).append((name, arguments or None))
        else:
            current.append(str(stamp["commit"]))
    return stale, current


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--repository",
        type=Path,
        default=HERE,
        help="the Git work tree being built (default: this one)",
    )
    parser.add_argument(
        "--app",
        type=Path,
        required=True,
        help="the built application, whose frameworks are checked",
    )
    parser.add_argument(
        "--action",
        choices=("build", "install"),
        default="build",
        help="the Xcode action: install is an archive, which no override applies to",
    )
    parser.add_argument(
        "--override",
        default=None,
        help=f"why this build may embed a stale runtime (default: ${record.OVERRIDE_ENV})",
    )
    options = parser.parse_args(argv)
    repo = options.repository.resolve()
    app = options.app
    override = (
        options.override if options.override is not None else record.override_from_environment()
    )
    archive = options.action == "install"
    overridden = record.override_is_set(override) and not archive

    frameworks = embedded_frameworks(app)
    if not frameworks:
        emit(
            "error",
            f"{app.name} embeds no packaged runtime framework, so there is nothing to compare "
            "with the commit being built",
            f"looked for {record.PACKAGED_PREFIX}*, MesaEGL, MesaGallium, KosmicKrisp, Lavapipe "
            f"and UmlArm64Aot in {app / 'Frameworks'}",
        )
        return 1
    try:
        stale, current = findings(repo, frameworks)
    except record.RuntimeRecordError as error:
        emit("error", f"the packaged runtime cannot be compared with the commit: {error}")
        return 1

    if not stale:
        commits = sorted({record.short(commit) for commit in current})
        print(
            f"check-packaged-runtime: {len(frameworks)} frameworks in {app.name} were packaged at "
            f"{', '.join(commits)}; the runtime inputs have not changed since"
        )
        if record.override_is_set(override):
            print(
                f"check-packaged-runtime: {record.OVERRIDE_ENV} is set but nothing is stale: "
                "it changes nothing"
            )
        return 0

    for reasons, members in sorted(stale.items()):
        names = [name for name, _ in members]
        command = record.repackage_command(names, next((a for _, a in members if a), None))
        text = (
            f"the packaged runtime in {app.name} is stale: {', '.join(names)}: "
            f"{'; '.join(reasons)}. Build the runtime again and package it again: {command}"
        )
        if overridden:
            emit("warning", f"{record.OVERRIDE_ENV}={override!r} lets this build embed it: {text}")
        else:
            emit("error", text)
    if overridden:
        return 0
    if archive and record.override_is_set(override):
        emit("error", f"{record.OVERRIDE_ENV} does not apply to an archive")
    elif not archive:
        emit(
            "error",
            f"a device build that must embed this runtime anyway sets {record.OVERRIDE_ENV}=<why>; "
            "the build log then carries the finding",
        )
    return 1


if __name__ == "__main__":
    sys.exit(main())
