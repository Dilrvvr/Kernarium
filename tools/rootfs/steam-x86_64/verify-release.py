#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify a Deckarium image release directory.

Without `--acceptance` the release is checked against the tracked tree: its
input trees, lock, data layout and kernel identity are the ones this commit has.
With one, it is checked against that accepted descriptor instead, which is how
an installed release is read later, after the tree has moved on.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import image_release as release  # noqa: E402


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--release", required=True, type=Path, help="the release directory")
    descriptors = parser.add_mutually_exclusive_group()
    descriptors.add_argument(
        "--acceptance",
        type=Path,
        help="an accepted-release.env to check against instead of the tracked tree",
    )
    descriptors.add_argument(
        "--kernel-descriptor", type=Path, help="descriptor of the x86-64 kernel candidate"
    )
    parser.add_argument("--repository", type=Path, default=release.REPOSITORY)
    arguments = parser.parse_args(argv)
    manifest = release.verify_release(
        arguments.release.resolve(),
        arguments.repository.resolve(),
        descriptor=arguments.acceptance,
        kernel_descriptor=arguments.kernel_descriptor,
    )
    print(
        f"verified Deckarium image release {manifest['release_id']} "
        f"({manifest['image']['compression']['variant']})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
