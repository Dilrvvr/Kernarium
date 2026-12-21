#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Record the commit a runtime is packaged from in every framework the package holds.

Kernarium/scripts/package-ios-frameworks.sh runs this over its stage folder
before it publishes it, so each framework slice carries PackagedFrom.json and
scripts/check-packaged-runtime.py can hold an application to it
(scripts/packaged_runtime.py describes the record). It only writes the record:
a runtime packaged from uncommitted changes, from a tree that is not Git's, or
without a build since the last change to its inputs is published with a
warning, and an application build refuses it.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import packaged_runtime as record  # noqa: E402

REFUSAL = (
    "a device build of an application refuses this runtime (scripts/check-packaged-runtime.py)"
)


def warn(text: str) -> None:
    print(f"stamp-packaged-runtime: warning: {text}; {REFUSAL}", file=sys.stderr)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--repository", type=Path, required=True, help="the checkout being packaged"
    )
    parser.add_argument("--stage", type=Path, required=True, help="the folder of XCFrameworks")
    parser.add_argument(
        "--linked",
        default="",
        help="the runtime frameworks of the build trees, one per line: their binaries are what "
        "the inputs are compared with",
    )
    parser.add_argument(
        "--arguments", default="", help="the packaging script's own arguments, kept for the hint"
    )
    options = parser.parse_args(argv)

    frameworks = sorted(options.stage.glob("*.xcframework/*/*.framework"))
    if not frameworks:
        print(f"stamp-packaged-runtime: no framework below {options.stage}", file=sys.stderr)
        return 1
    linked = [Path(line) for line in options.linked.splitlines() if line]
    try:
        stamp = record.make_record(options.repository.resolve(), linked, options.arguments)
    except record.RuntimeRecordError as error:
        print(f"stamp-packaged-runtime: {error}", file=sys.stderr)
        return 1
    record.write_stamps(frameworks, stamp)

    if stamp["commit"] is None:
        warn("the checkout is not a Git work tree, so the runtime records no commit")
    if stamp["dirty_count"]:
        warn(
            f"{stamp['dirty_count']} runtime input files have uncommitted changes "
            f"({record.listed(stamp['dirty'])})"
        )
    if stamp["behind"]:
        warn(
            f"the runtime was linked before {record.listed(stamp['behind'])} last changed; "
            "build it again (cmake --build the runtime tree) and package again"
        )
    print(
        f"stamp-packaged-runtime: {len(frameworks)} frameworks record "
        f"{record.short(stamp['commit']) if stamp['commit'] else 'no commit'}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
