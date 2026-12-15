#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Print the acceptance of a published image release, or install an accepted one.

`--print-acceptance` checks a published release against the tracked tree and
prints the text of `metadata/accepted-release.env` that would select it; the
owner's acceptance is committing that text, and this installs nothing.
`--install` checks the release against the committed descriptor, which must name
it, and copies it below `.build/deckarium/releases`, where staging and the
archive check read it.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import os
from pathlib import Path
import shutil
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import image_release as release  # noqa: E402
from image_release import fail  # noqa: E402


def reject_nonlocal_syntax(raw: str) -> None:
    if "://" in raw or (":" in raw and not raw.startswith("/")) or "@" in raw:
        fail("release source must use local filesystem path syntax")


def print_acceptance(
    source: Path, repository: Path, *, kernel_descriptor: Path | None = None
) -> str:
    manifest = release.verify_release(source, repository, kernel_descriptor=kernel_descriptor)
    text = release.render_acceptance(manifest, manifest.sha256)
    with tempfile.TemporaryDirectory(prefix="print-acceptance.") as scratch:
        descriptor = Path(scratch) / "accepted-release.env"
        descriptor.write_text(text, encoding="utf-8")
        release.verify_release(source, repository, descriptor=descriptor)
    return text


def copy_declared(source: Path, staging: Path, manifest: dict) -> None:
    for relative in (release.MANIFEST, *(entry["path"] for entry in manifest["inventory"])):
        destination = staging / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source / relative, destination, follow_symlinks=False)
        shutil.copymode(source / relative, destination, follow_symlinks=False)


def install(source: Path, repository: Path, destination_root: Path, acceptance: Path) -> Path:
    manifest = release.verify_release(source, repository, descriptor=acceptance)
    if destination_root.is_symlink():
        fail("destination root must not be a symlink")
    destination_root.mkdir(parents=True, exist_ok=True)
    destination = destination_root / manifest["directory_name"]
    if destination.exists() or destination.is_symlink():
        fail("accepted release is already installed")
    parent = Path(tempfile.mkdtemp(prefix=f".{manifest['directory_name']}.", dir=destination_root))
    staging = parent / manifest["directory_name"]
    staging.mkdir()
    try:
        copy_declared(source, staging, manifest)
        release.verify_release(staging, repository, descriptor=acceptance)
        os.replace(staging, destination)
        parent.rmdir()
    except BaseException:
        shutil.rmtree(parent, ignore_errors=True)
        raise
    return destination


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--source", required=True, help="the published release directory")
    parser.add_argument(
        "--print-acceptance",
        action="store_true",
        help="print the descriptor text that selects the release; install nothing",
    )
    parser.add_argument(
        "--install", action="store_true", help="install the release the committed descriptor names"
    )
    parser.add_argument("--destination-root", type=Path)
    parser.add_argument("--acceptance", type=Path)
    parser.add_argument(
        "--kernel-descriptor",
        type=Path,
        help="descriptor of the x86-64 kernel candidate for --print-acceptance",
    )
    parser.add_argument("--repository", type=Path, default=release.REPOSITORY)
    arguments = parser.parse_args(argv)
    if arguments.print_acceptance == arguments.install:
        parser.error("name one of --print-acceptance and --install")
    reject_nonlocal_syntax(arguments.source)
    source = Path(arguments.source)
    if not source.is_absolute():
        fail("release source must be an absolute local path")
    repository = arguments.repository.resolve()
    if arguments.print_acceptance:
        if arguments.destination_root or arguments.acceptance:
            fail("--print-acceptance takes only --source")
        sys.stdout.write(
            print_acceptance(source, repository, kernel_descriptor=arguments.kernel_descriptor)
        )
        return 0
    if arguments.kernel_descriptor is not None:
        parser.error("--kernel-descriptor requires --print-acceptance")
    destination_root = arguments.destination_root or repository / ".build/deckarium/releases"
    acceptance = arguments.acceptance or repository / release.DESCRIPTOR
    if not destination_root.is_absolute():
        fail("destination root must be an absolute local path")
    installed = install(source, repository, destination_root, acceptance.resolve())
    print(f"installed Deckarium image release: {installed}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
