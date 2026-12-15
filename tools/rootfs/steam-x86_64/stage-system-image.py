#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Stage the accepted Deckarium image release as the system folder the application carries.

The application bundles the staged directory as it stands: the release manifest,
`guest/system.erofs`, `guest/disk-policy.json` and the licence inventory. Staging copies an installed release that the committed
descriptor accepts, after checking it against that descriptor; it builds and
signs nothing. A developer can stage a published release that is not accepted
yet (`--release DIR`): the archive check refuses it until the descriptor names
it.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import image_release as release  # noqa: E402
from image_release import fail  # noqa: E402


def copy(source: Path, destination: Path) -> None:
    destination.parent.mkdir(parents=True, exist_ok=True)
    # A clone costs nothing on APFS; elsewhere the bytes are copied.
    cloned = subprocess.run(
        ["cp", "-c", str(source), str(destination)], capture_output=True, check=False
    )
    if cloned.returncode != 0:
        shutil.copyfile(source, destination, follow_symlinks=False)


def stage(source: Path, output: Path, repository: Path) -> None:
    """Copy the release's staged files into `output` and check the copy before it replaces any."""
    output.parent.mkdir(parents=True, exist_ok=True)
    scratch = Path(tempfile.mkdtemp(prefix=f".{output.name}.", dir=output.parent))
    try:
        for relative in release.STAGED_FILES:
            copy(source / relative, scratch / relative)
        release.verify_staged(scratch, source)
        previous = None
        if output.exists() or output.is_symlink():
            previous = Path(tempfile.mkdtemp(prefix=f".{output.name}.old.", dir=output.parent))
            os.rmdir(previous)
            os.rename(output, previous)
        try:
            os.rename(scratch, output)
        except OSError:
            if previous is not None:
                os.rename(previous, output)
            raise
        if previous is not None:
            shutil.rmtree(previous, ignore_errors=True)
    finally:
        shutil.rmtree(scratch, ignore_errors=True)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--release",
        type=Path,
        help="a published release directory (default: the accepted, installed release)",
    )
    parser.add_argument("--output", type=Path)
    parser.add_argument("--repository", type=Path, default=release.REPOSITORY)
    parser.add_argument("--acceptance", type=Path, help=argparse.SUPPRESS)
    parser.add_argument("--releases", type=Path, help=argparse.SUPPRESS)
    arguments = parser.parse_args(argv)
    repository = arguments.repository.resolve()
    output = arguments.output or repository / ".build/deckarium-system"
    acceptance = arguments.acceptance or repository / release.DESCRIPTOR
    note = ""
    if arguments.release is None:
        values = release.read_acceptance(acceptance)
        if values is None:
            fail(
                "no Deckarium image release is accepted: the descriptor names none; "
                "stage a published one with --release"
            )
        releases = arguments.releases or repository / ".build/deckarium/releases"
        source = releases / values[release.PREFIX + "DIRECTORY_NAME"]
        if not source.is_dir():
            fail(
                f"the accepted release is not installed: {source}; install it with accept-release.py --install"
            )
        manifest = release.verify_release(source.resolve(), repository, descriptor=acceptance)
    else:
        source = arguments.release.resolve()
        manifest = release.verify_release(source, repository)
        values = release.read_acceptance(acceptance)
        if values is None or values != release.acceptance_values(manifest, manifest.sha256):
            note = " (not accepted: the archive check refuses it)"
    stage(source, output, repository)
    print(f"staged {manifest['product_family']} {manifest['release_id']}{note}: {output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
