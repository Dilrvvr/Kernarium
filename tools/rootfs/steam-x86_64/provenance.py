#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Record every build-side input as the build consumed it, and the identity of what the image carries."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import hashlib
import json
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import graphics_inputs  # noqa: E402
import rebuilt_packages  # noqa: E402


def digest(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def blob_entry(path: Path) -> str:
    """`git ls-tree`'s "MODE BLOB-ID" for a file or link of the build tree."""
    if path.is_symlink():
        mode, data = "120000", os.readlink(path).encode()
    else:
        mode, data = ("100755" if path.stat().st_mode & 0o111 else "100644"), path.read_bytes()
    return f"{mode} {hashlib.sha1(b'blob %d' % len(data) + b'\0' + data, usedforsecurity=False).hexdigest()}"


def consumed_inputs(repository: Path, listed: Path) -> dict[str, str]:
    """Every file below an `input` row of the tracked input list, as it is in this build tree.

    The publisher compares this set, its members and their identities, with the
    commit's own, so a file added, removed or changed after the build is a stale candidate.
    """
    paths = [line.split("\t")[1] for line in listed.read_text().splitlines()
             if line and not line.startswith("#") and line.split("\t")[0] == "input"]
    found: dict[str, str] = {}
    for relative in sorted(paths):
        base = repository / relative
        if base.is_symlink() or base.is_file():
            found[relative] = blob_entry(base)
        elif base.is_dir():
            for directory, directories, names in os.walk(base):
                directories[:] = sorted(name for name in directories if name != "__pycache__")
                for name in (*sorted(names), *(name for name in directories if (Path(directory) / name).is_symlink())):
                    path = Path(directory) / name
                    found[path.relative_to(repository).as_posix()] = blob_entry(path)
        else:
            raise SystemExit(f"provenance.py: an input path is missing from the build tree: {relative}")
    return found


def settled_inputs(repository: Path, listed: Path, sampled: dict[str, str]) -> dict[str, str]:
    """The inputs as they are now, which must be the ones sampled before the build copied any of them.

    The build copies sources into its roots (the overlay, the relay, the VA-API backend)
    long before it writes this record. An input that is not the sampled one now was changed during
    the build, so the record would describe sources the image was not built from.
    """
    current = consumed_inputs(repository, listed)
    changed = sorted(path for path in current.keys() | sampled.keys() if current.get(path) != sampled.get(path))
    if changed:
        raise SystemExit("provenance.py: an input changed while the image was built: "
                         + ", ".join(changed[:5]) + (f" and {len(changed) - 5} more" if len(changed) > 5 else ""))
    return sampled


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sample-inputs", type=Path, metavar="FILE",
                        help="write the build inputs as they are now to FILE and stop: the build runs this before it copies any")
    parser.add_argument("--inputs", type=Path)
    parser.add_argument("--root", type=Path, help="the system image's tree")
    parser.add_argument("--inputs-sample", type=Path, metavar="FILE", help="the file --sample-inputs wrote")
    parser.add_argument("--graphics-receipt", type=Path)
    parser.add_argument("--i386-graphics-receipt", type=Path, help="the receipt of the i386 runtime beside it")
    parser.add_argument("--packages", type=Path, help="the package stage's output, when the image has one")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    repository = here.parents[2]
    if args.sample_inputs is not None:
        args.sample_inputs.write_text(json.dumps(consumed_inputs(repository, here / "metadata/input-paths.tsv"), indent=2) + "\n")
        return
    if args.inputs is None or args.root is None or args.inputs_sample is None or args.output is None:
        parser.error("--inputs, --root, --inputs-sample and --output are required")
    recorded = json.loads((args.inputs / "inputs.json").read_text())
    # The directories of the host that fetched the inputs say nothing about the
    # image: a payload keeps its file name and a graphics source its component.
    for payload in recorded.get("payloads", []):
        payload["file"] = Path(payload["file"]).name
    for source in recorded.get("graphics_sources", []):
        source.pop("directory", None)
    recorded["build_inputs"] = settled_inputs(repository, here / "metadata/input-paths.tsv",
                                              json.loads(args.inputs_sample.read_text()))
    # The maintained Vulkan guest publishes the installed runtimes' identity
    # here, and the image carries no other record of which ones it ships.
    for key, relative, supplied in (
        ("vulkan_runtime", "usr/share/uml-vulkan/guest-runtime.json", args.graphics_receipt),
        ("vulkan_runtime_i386", "usr/share/uml-vulkan/guest-runtime-i386.json", args.i386_graphics_receipt),
    ):
        graphics = args.root / relative
        if graphics.is_file():
            recorded[key] = json.loads(graphics.read_text())
        if supplied is None:
            continue
        receipt = supplied.read_bytes()
        recorded[f"{key}_receipt_sha256"] = hashlib.sha256(receipt).hexdigest()
        # The record names the prepared inputs the image was built from; the runtime it carries must have been built
        # in the same roots, or the record would name a toolchain the runtime's binaries never saw.
        try:
            bound = graphics_inputs.receipt_identity(json.loads(receipt))
            graphics_inputs.require_same(bound, graphics_inputs.prepared_identity(args.inputs), "the graphics runtime")
        except (graphics_inputs.BindingError, OSError, ValueError) as error:
            raise SystemExit(f"provenance.py: {error}") from error
        recorded[graphics_inputs.PROVENANCE_KEY] = bound
    if args.packages is not None:
        # The packages the image built itself: the recipes, settings, source sums and outcome of each.
        try:
            stage, _ = rebuilt_packages.verified(args.inputs, args.packages)
        except (OSError, ValueError, RuntimeError) as error:
            raise SystemExit(f"provenance.py: {error}") from error
        recorded[rebuilt_packages.PROVENANCE_KEY] = stage
        recorded[f"{rebuilt_packages.PROVENANCE_KEY}_receipt_sha256"] = digest(
            args.packages / rebuilt_packages.RECEIPT)
    # What the image carries of Valve's, read from the tree rather than the lock.
    args.output.write_text(json.dumps(recorded, indent=2) + "\n")


if __name__ == "__main__":
    main()
