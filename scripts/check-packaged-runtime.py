#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check that the runtime an application embeds was packaged from the commit being built.

Kernarium/scripts/package-ios-frameworks.sh is a separate step from the
application build, and the build embeds whatever .build/kernarium-xcframeworks
holds. A device build made days after the packaging then carries a runtime that
lacks every change to the runtime's inputs since, and nothing says so. The
packaging script records the content of the inputs and the identity of the
executable in each framework it publishes (scripts/packaged_runtime.py); this
reads that record back from the frameworks of the built application and
compares it with the work tree. A framework fails when:

  - it has no record (no run of the packaging script built it from a commit), or
    the record is not that of the framework;
  - its executable is not the one the record names;
  - the inputs of its family (scripts/packaged_runtime.py INPUTS) hold other
    content than the commit it was built from, or have uncommitted changes now;
  - it was configured with values of its own (--configure-arg) and the build is
    an archive; any other build says so in a warning;
  - it was packaged with --ignore-uncommitted, or its record is one this check
    cannot read, such as that of an older format.

A device build of an application runs it (the "Check packaged runtime" build
phase of Andarium and Deckarium; a Simulator or test build does not). The
finding names what is stale and the command that packages it again, and gives
an id. A build that is not an archive may go on with PACKAGED_RUNTIME_OVERRIDE
set to that id and a reason (a build setting on the command line): the log
then carries the finding as a warning. The id is made of the stale
frameworks' executables, what their records say they were built from, what the
work tree holds now and the findings, so the setting excuses nothing that
changes. An archive never takes it, and no build takes it for the last of the
findings above: packaging the runtime again is the answer, not a decision.

The check does not prove that nobody replaced a framework by hand with another
file that keeps its executable's UUID, nor that a dependency prefix is current
beyond what packaging verified; it holds a package to the inputs and the
executable that packaging recorded.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import packaged_runtime as record  # noqa: E402


def emit(level: str, text: str) -> None:
    print(f"{level}: {text}", file=sys.stderr)


def embedded_frameworks(app: Path) -> list[Path]:
    folder = app / "Frameworks"
    if not folder.is_dir():
        return []
    return sorted(
        path
        for path in folder.glob("*.framework")
        if record.is_packaged_framework(path.name.removesuffix(".framework"))
    )


class Finding:
    def __init__(
        self,
        name: str,
        uuid: str,
        reasons: list[str],
        stamp: dict | None,
        current: str,
        final: bool = False,
    ):
        self.name = name
        self.uuid = uuid
        self.reasons = reasons
        self.stamp = stamp or {}
        self.current = current
        # No override excuses it: the record does not say that the package was made
        # without --ignore-uncommitted.
        self.final = final

    def member(self) -> dict:
        """What the override id is made of."""
        return {
            "framework": self.name,
            "uuid": self.uuid,
            "record": [
                self.stamp.get(key) for key in ("commit", "inputs", "external", "configure")
            ],
            "current": self.current,
            "reasons": self.reasons,
        }


def findings(
    repo: Path, frameworks: list[Path], archive: bool
) -> tuple[list[Finding], list[str], list[str]]:
    """The stale frameworks, the commits of those that are current, and what the current ones
    were configured with of their own."""
    stale: list[Finding] = []
    current: list[str] = []
    own: set[str] = set()
    tree = record.Tree(repo)
    work_tree = record.is_work_tree(repo)
    for framework in frameworks:
        name = framework.name.removesuffix(".framework")
        identity = record.macho_identity(record.runtime_binary(framework))
        uuid = identity.uuid if identity else "-"
        family = record.family_of(name)
        now = tree.digest(family) if work_tree else "-"
        try:
            stamp = record.read_stamp(framework)
        except record.RuntimeRecordError as error:
            stale.append(Finding(name, uuid, [str(error)], None, now, final=True))
            continue
        if stamp is None:
            reasons = record.stale_reasons(tree, framework, None, archive)
        elif not work_tree:
            reasons = [
                "this is not the top level of a Git work tree, so there is no commit to compare"
            ]
        else:
            reasons = record.stale_reasons(tree, framework, stamp, archive)
        if reasons:
            final = stamp is not None and stamp.get("ignored_uncommitted") is not False
            stale.append(Finding(name, uuid, reasons, stamp, now, final))
        else:
            current.append(str(stamp["commit"]))
            own.update(stamp["configure"])
    return stale, current, sorted(own)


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
        help=f"the id and the reason of a build that goes on with a stale runtime "
        f"(default: ${record.OVERRIDE_ENV})",
    )
    options = parser.parse_args(argv)
    repo = options.repository.resolve()
    app = options.app
    override = (
        options.override if options.override is not None else record.override_from_environment()
    )
    archive = options.action == "install"
    requested = override is not None and bool(override.strip())

    frameworks = embedded_frameworks(app)
    if not frameworks:
        emit(
            "error",
            f"{app.name} embeds no packaged runtime framework, so there is nothing to compare "
            "with the commit being built "
            f"(looked for {record.PACKAGED_PREFIX}*, MesaEGL, MesaGallium, KosmicKrisp, Lavapipe "
            f"and UmlArm64Aot in {app / 'Frameworks'})",
        )
        return 1
    try:
        stale, current, own = findings(repo, frameworks, archive)
    except record.RuntimeRecordError as error:
        emit("error", f"the packaged runtime cannot be compared with the commit: {error}")
        return 1

    if not stale:
        commits = sorted({record.short(commit) for commit in current})
        print(
            f"check-packaged-runtime: {len(frameworks)} frameworks in {app.name} were packaged at "
            f"{', '.join(commits)}; the runtime inputs have not changed since"
        )
        if own:
            emit(
                "warning",
                f"the packaged runtime in {app.name} was configured with values of its own "
                f"({record.listed(own)}), which an archive refuses",
            )
        if requested:
            print(
                f"check-packaged-runtime: {record.OVERRIDE_ENV} is set but nothing is stale: "
                "it changes nothing"
            )
        return 0

    override_id = record.override_id([item.member() for item in stale])
    refused = archive or any(item.final for item in stale)
    reason = None if refused else record.override_reason(override, override_id)
    overridden = bool(reason)
    # One command for the application, whatever the findings: a second one would replace what
    # the first packaged.
    command = record.repackage_command(
        [framework.name.removesuffix(".framework") for framework in frameworks],
        next((item.stamp["arguments"] for item in stale if item.stamp.get("arguments")), None),
    )
    groups: dict[tuple[str, ...], list[Finding]] = {}
    for item in stale:
        groups.setdefault(tuple(item.reasons), []).append(item)
    for reasons, members in sorted(groups.items()):
        names = [item.name for item in members]
        text = (
            f"the packaged runtime in {app.name} is stale: {', '.join(names)}: "
            f"{'; '.join(reasons)}. Package the runtime again (the script builds it from the "
            f"commit): {command}"
        )
        if overridden:
            emit(
                "warning",
                f"{record.OVERRIDE_ENV} carries {override_id} ({reason}) and lets this build "
                f"embed it: {text}",
            )
        else:
            emit("error", text)
    if overridden:
        return 0
    if refused:
        if requested:
            what = (
                "an archive"
                if archive
                else "a package made with --ignore-uncommitted or with a record it cannot read"
            )
            emit("error", f"{record.OVERRIDE_ENV} does not apply to {what}")
    elif reason == "":
        emit("error", f"{record.OVERRIDE_ENV} carries {override_id} without a reason after it")
    elif requested:
        emit(
            "error",
            f"{record.OVERRIDE_ENV} is set but does not carry {override_id}, the id of this "
            "runtime",
        )
    else:
        emit(
            "error",
            f"a device build that must embed this runtime anyway sets "
            f"{record.OVERRIDE_ENV}='{override_id} <why>'; the build log then carries the finding",
        )
    return 1


if __name__ == "__main__":
    sys.exit(main())
