#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Install a receipt-verified guest Vulkan runtime into an image root.

The receipt is the one `stage-runtime.py` emitted for the same staged runtime
root.  Every installed file is checked against it before the image is touched,
the runtime's dynamic dependencies must resolve inside the image, and only the
Virtio ICD is left selectable so a software driver cannot mask a Venus failure.

An Arch root may carry a second, i386 runtime in usr/lib32 beside the amd64
one. It installs nothing outside that directory, records itself in a file of its
own, and needs the amd64 runtime's shared files, byte for byte, to be there.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
from typing import Any


ARTIFACT = "uml-vulkan-guest-runtime"
SCHEMA_VERSION = 1
METADATA = "/usr/share/uml-vulkan/guest-runtime.json"
# The record of the i386 runtime an Arch amd64 root carries beside the runtime above.
I386_METADATA = "/usr/share/uml-vulkan/guest-runtime-i386.json"
# The library layouts `seal-in-vm.py` defines; a receipt without one is Debian's.
LAYOUTS = ("debian", "arch")
DEFAULT_LAYOUT = "debian"


class RuntimeImportError(RuntimeError):
    pass


def fail(message: str) -> None:
    raise RuntimeImportError(message)


def digest(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def guest_path(root: Path, value: str) -> Path:
    relative = Path(value[1:]) if value.startswith("/") else Path(value)
    if not value.startswith("/") or any(
        part in {"", ".", ".."} for part in relative.parts
    ):
        fail(f"not a normalized guest path: {value!r}")
    return root / relative


def receipt_layout(receipt: dict[str, Any]) -> str:
    layout = receipt["architecture"].get("layout", DEFAULT_LAYOUT)
    if layout not in LAYOUTS:
        fail(f"receipt names an unknown library layout: {layout!r}")
    return layout


def read_receipt(path: Path, architecture: str | None,
                 layout: str | None = None) -> dict[str, Any]:
    receipt = json.loads(path.read_text(encoding="utf-8"))
    if (receipt.get("schema_version") != SCHEMA_VERSION
            or receipt.get("artifact") != ARTIFACT):
        fail(f"not a guest Vulkan runtime receipt: {path}")
    described = receipt["architecture"]["debian"]
    if architecture is not None and described != architecture:
        fail(f"receipt describes {described}, not {architecture}")
    described_layout = receipt_layout(receipt)
    if layout is not None and described_layout != layout:
        fail(f"receipt describes the {described_layout} layout, not {layout}")
    if receipt["mesa"]["portability_driver"]:
        fail("receipt describes a portability driver")
    if not isinstance(receipt.get("vulkan_headers"), dict):
        fail("receipt names no Vulkan headers")
    return receipt


def is_i386_beside_amd64(receipt: dict[str, Any]) -> bool:
    """Whether the receipt is the i386 runtime that an Arch amd64 root carries beside its own."""
    return receipt["architecture"]["debian"] == "i386" and receipt_layout(receipt) == "arch"


def require_arch_paths(receipt: dict[str, Any], records: list[dict[str, Any]]) -> None:
    """An Arch runtime keeps its libraries in /usr/lib, or in /usr/lib32 for i386, never in a multiarch directory.

    The i386 one installs nothing outside /usr/lib32 and the amd64 one nothing inside it, so their paths never
    collide."""
    architecture = receipt["architecture"]
    i386 = is_i386_beside_amd64(receipt)
    directory = "/usr/lib32" if i386 else "/usr/lib"
    if architecture.get("library_directory") != directory:
        fail(f"receipt's library directory is not {directory}: {architecture.get('library_directory')!r}")
    multiarch = f"/usr/lib/{architecture.get('triplet')}/"
    paths = [record["path"] for record in records] + list(receipt["symlinks"])
    if any(path.startswith(multiarch) for path in paths):
        fail(f"receipt installs into a multiarch directory: {multiarch}")
    for path in paths:
        if path.startswith("/usr/lib32/") != i386:
            fail(f"receipt installs {path} {'outside' if i386 else 'inside'} /usr/lib32")


def require_shared_files(receipt: dict[str, Any], root: Path) -> list[dict[str, Any]]:
    """The files of the amd64 runtime that the i386 one uses: present in the image, and what this build made."""
    shared = receipt.get("shared_files")
    selected = receipt["selected_icd_manifest"]
    if not shared or selected not in [record["path"] for record in shared]:
        fail("the i386 receipt names no shared Vulkan manifest")
    for record in shared:
        path = guest_path(root, record["path"])
        if (path.is_symlink() or not path.is_file()
                or path.stat().st_size != record["size"]
                or digest(path) != record["sha256"]):
            fail("the image lacks the amd64 runtime's file, or holds another one; install the amd64 runtime "
                 f"first: {record['path']}")
    return shared


def install(source: Path, receipt_path: Path, root: Path,
            architecture: str | None, layout: str | None = None) -> dict[str, Any]:
    receipt = read_receipt(receipt_path, architecture, layout)
    i386 = is_i386_beside_amd64(receipt)
    if i386 and "vulkan_loader" in receipt:
        fail("the i386 runtime of an Arch root carries no Vulkan loader")
    records = receipt["mesa"]["files"] + ([] if i386 else [receipt["vulkan_loader"]["runtime"]])
    if receipt_layout(receipt) == "arch":
        require_arch_paths(receipt, records)
    shared = require_shared_files(receipt, root) if i386 else []
    # Authenticate the complete payload before changing the image.
    for record in records:
        path = guest_path(source, record["path"])
        if (path.is_symlink() or not path.is_file()
                or path.stat().st_size != record["size"]
                or digest(path) != record["sha256"]):
            fail(f"Vulkan runtime does not match its receipt: {record['path']}")
    for record in records:
        destination = guest_path(root, record["path"])
        destination.parent.mkdir(parents=True, exist_ok=True)
        if destination.is_symlink():
            destination.unlink()
        shutil.copy2(guest_path(source, record["path"]), destination)
    for path_in_guest, target in sorted(receipt["symlinks"].items()):
        link = guest_path(root, path_in_guest)
        link.parent.mkdir(parents=True, exist_ok=True)
        link.unlink(missing_ok=True)
        link.symlink_to(target)
    # Force the intended device: a software ICD must not mask Venus failure. The
    # i386 runtime leaves usr/share as the amd64 one, installed first, left it.
    if not i386:
        selected = Path(receipt["selected_icd_manifest"]).name
        for path in sorted(guest_path(root, "/usr/share/vulkan/icd.d").glob("*.json")):
            if path.name != selected:
                path.unlink()
    subprocess.run(["chroot", str(root), "ldconfig"], check=True)
    for record in records:
        if ".so" not in record["path"]:
            continue
        result = subprocess.run(["chroot", str(root), "ldd", record["path"]],
                                text=True, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, check=True)
        if "not found" in result.stdout:
            fail(f"Vulkan runtime dependency missing: {result.stdout}")
    record_path = I386_METADATA if i386 else METADATA
    metadata = guest_path(root, record_path)
    metadata.parent.mkdir(parents=True, exist_ok=True)
    value = {
        "source_receipt_sha256": digest(receipt_path),
        "architecture": receipt["architecture"],
        "mesa": receipt["mesa"],
        "protocol": receipt["protocol"],
        "vulkan_headers": receipt["vulkan_headers"],
        **({"shared_files": shared} if i386 else {"vulkan_loader": receipt["vulkan_loader"]}),
        "installed_files": records,
        "symlinks": receipt["symlinks"],
    }
    metadata.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n",
                        encoding="utf-8")
    return {"installed_files": len(records),
            "symlinks": len(receipt["symlinks"]),
            "architecture": receipt["architecture"]["debian"],
            "metadata": record_path}


def parse_arguments(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", required=True, type=Path)
    parser.add_argument("--receipt", required=True, type=Path)
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--architecture")
    parser.add_argument("--layout", choices=LAYOUTS,
                        help="the library layout the receipt must describe (default: the receipt's)")
    return parser.parse_args(argv)


def main(argv: list[str]) -> int:
    options = parse_arguments(argv)
    try:
        print(json.dumps(install(options.source.resolve(strict=True),
                                 options.receipt.resolve(strict=True),
                                 options.root.resolve(strict=True),
                                 options.architecture, options.layout), indent=2))
    except (OSError, UnicodeError, KeyError, json.JSONDecodeError,
            subprocess.CalledProcessError, RuntimeImportError) as error:
        print(f"install-runtime.py: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
