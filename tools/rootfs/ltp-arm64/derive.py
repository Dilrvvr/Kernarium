#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Derive the arm64 LTP root image from the pinned unified rootfs.

Runs as root on an arm64 Linux host with erofs-utils and git: it checks the
source against tools/rootfs/manifest.json, extracts it with ownership, modes
and extended attributes, replaces /opt/ltp with the release named in
ltp-release.env (built in a chroot of the extracted tree with the image's own
toolchain), checks that nothing else in the tree changed, and writes a new
EROFS image beside a receipt. README.md beside this script owns the contract.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import hashlib
import json
import os
import platform
import re
import shutil
import stat
import subprocess
import sys
import threading
from pathlib import Path

DIRECTORY = Path(__file__).resolve().parent
ROOTFS = DIRECTORY.parent
MANIFEST = ROOTFS / "manifest.json"
RELEASE = ROOTFS / "ltp-release.env"
# The source image's compressor; its level is not recorded in the image.
COMPRESSOR = "zstd"
COMPRESSION = "zstd,level=9"
GIB = 1 << 30
CHROOT_ENVIRONMENT = {
    "PATH": "/usr/sbin:/usr/bin:/sbin:/bin",
    "HOME": "/root",
    "LC_ALL": "C",
}
BUILD = """
cd /usr/src/ltp
make autotools
./configure --prefix=/opt/ltp
make -j"$(nproc)"
make install
"""


class DerivationError(RuntimeError):
    pass


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def run(command: list[str], **keywords: object) -> subprocess.CompletedProcess:
    print("+ " + " ".join(command), flush=True)
    return subprocess.run(command, check=True, **keywords)


def read_release(path: Path = RELEASE) -> dict[str, str]:
    """The LTP_TAG, LTP_COMMIT and LTP_REPOSITORY the producers share."""
    pins = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if line and not line.startswith("#"):
            name, separator, value = line.partition("=")
            if not separator:
                raise DerivationError(f"{path} has a line that is not NAME=value: {line}")
            pins[name] = value
    for name in ("LTP_TAG", "LTP_COMMIT", "LTP_REPOSITORY"):
        if not pins.get(name):
            raise DerivationError(f"{path} does not set {name}")
    if not re.fullmatch(r"[0-9a-f]{40}", pins["LTP_COMMIT"]):
        raise DerivationError(f"{path}: LTP_COMMIT is not a full commit ID")
    return pins


def check_source(source: Path, manifest: Path = MANIFEST) -> str:
    """Refuse a source that is not the pinned unified image; return its digest."""
    expected = json.loads(manifest.read_text(encoding="utf-8"))
    if source.stat().st_size != expected["size"]:
        raise DerivationError(f"{source} is not the pinned {expected['image']}: size")
    digest = sha256(source)
    if digest != expected["sha256"]:
        raise DerivationError(f"{source} is not the pinned {expected['image']}: digest")
    return digest


def superblock(image: Path) -> dict[str, str]:
    output = subprocess.run(
        ["dump.erofs", "-s", str(image)], check=True, capture_output=True, text=True
    ).stdout
    fields = {}
    for line in output.splitlines():
        key, separator, value = line.partition(":")
        if separator:
            fields[key.strip()] = value.strip()
    return fields


def tool_version(tool: str) -> str:
    output = subprocess.run([tool, "--version"], check=True, capture_output=True, text=True)
    return output.stdout.splitlines()[0].strip()


def extract(source: Path, root: Path, reserve: int) -> None:
    """Extract the image, and stop the extraction before ``reserve`` bytes are left."""
    command = ["fsck.erofs", f"--extract={root}", "--xattrs", "--preserve", str(source)]
    print("+ " + " ".join(command), flush=True)
    process = subprocess.Popen(command)
    exhausted = threading.Event()
    finished = threading.Event()

    def watch() -> None:
        while not finished.wait(2):
            if shutil.disk_usage(root.parent).free < reserve:
                exhausted.set()
                process.terminate()
                return

    watcher = threading.Thread(target=watch, daemon=True)
    watcher.start()
    code = process.wait()
    finished.set()
    watcher.join()
    if exhausted.is_set():
        raise DerivationError(f"the extraction would leave less than {reserve // GIB} GiB free")
    if code != 0:
        raise subprocess.CalledProcessError(code, command)


def snapshot(root: Path, ignored: tuple[str, ...]) -> dict[str, tuple]:
    """What the tree holds, except the ``ignored`` paths (relative to ``root``) and below.

    Directories record ownership and mode only: their times change with their
    entries. Every other entry records its type, size, times, owner and link.
    """
    entries: dict[str, tuple] = {}
    stack = [root]
    while stack:
        directory = stack.pop()
        with os.scandir(directory) as scan:
            children = sorted(scan, key=lambda entry: entry.name)
        for child in children:
            relative = str(Path(child.path).relative_to(root))
            if relative in ignored:
                continue
            info = child.stat(follow_symlinks=False)
            if stat.S_ISDIR(info.st_mode):
                entries[relative] = ("dir", info.st_mode, info.st_uid, info.st_gid)
                stack.append(Path(child.path))
                continue
            target = os.readlink(child.path) if stat.S_ISLNK(info.st_mode) else None
            entries[relative] = (
                stat.S_IFMT(info.st_mode),
                info.st_mode,
                info.st_size,
                info.st_mtime_ns,
                info.st_uid,
                info.st_gid,
                target,
            )
    return entries


def differences(before: dict[str, tuple], after: dict[str, tuple]) -> list[str]:
    names = sorted(before.keys() | after.keys())
    return [
        ("added " if name not in before else "removed " if name not in after else "changed ") + name
        for name in names
        if before.get(name) != after.get(name)
    ]


def derive_tree(source: Path, stage: Path, work: Path, reserve: int) -> dict:
    """Build the verified tree under ``stage/root``; return the facts the receipt needs."""
    if platform.system() != "Linux" or platform.machine() not in ("aarch64", "arm64"):
        raise DerivationError("the derivation needs a native arm64 Linux host")
    pins = read_release()
    source_digest = check_source(source)
    if superblock(source).get("Filesystem compr_algs") != COMPRESSOR:
        raise DerivationError(f"{source} is not compressed with {COMPRESSOR}")
    if shutil.disk_usage(work).free < reserve + 3 * source.stat().st_size:
        raise DerivationError(f"{work} has too little free space for the extraction")
    stage.mkdir()
    root = stage / "root"
    ltp = stage / "ltp"
    clone = ["git", "clone", "--quiet", "--depth", "1", "--branch", pins["LTP_TAG"]]
    run([*clone, pins["LTP_REPOSITORY"], str(ltp)])
    commit = subprocess.run(
        ["git", "-C", str(ltp), "rev-parse", "HEAD"], check=True, capture_output=True, text=True
    ).stdout.strip()
    if commit != pins["LTP_COMMIT"]:
        raise DerivationError(f"LTP tag {pins['LTP_TAG']} is not commit {pins['LTP_COMMIT']}")
    extract(source, root, reserve)

    version_file = root / "opt/ltp/Version"
    if (root / "opt/ltp").is_symlink() or not version_file.is_file():
        raise DerivationError("the source has no /opt/ltp/Version")
    old_version = version_file.read_text(encoding="utf-8").strip()
    if not re.fullmatch(r"[0-9]{8}", old_version):
        raise DerivationError(f"the source's LTP version is not a release tag: {old_version}")
    old_tree = root / "home/uml" / f"ltp-{old_version}"
    replaced = ["opt/ltp", f"home/uml/ltp-{old_version}", "usr/src/ltp"]
    if (root / "usr/src/ltp").exists():
        raise DerivationError("the source already has /usr/src/ltp")
    before = snapshot(root, tuple(replaced))

    mounted: list[Path] = []
    try:
        for name, arguments in (("proc", ["-t", "proc", "proc"]), ("dev", ["--bind", "/dev"])):
            target = root / name
            if not target.is_dir() or target.is_symlink():
                raise DerivationError(f"the image has no {name} directory")
            run(["mount", *arguments, str(target)])
            mounted.append(target)
        shutil.rmtree(root / "opt/ltp")
        if old_tree.is_dir() and not old_tree.is_symlink():
            shutil.rmtree(old_tree)
        shutil.copytree(ltp, root / "usr/src/ltp", symlinks=True)
        run(["chroot", str(root), "/bin/bash", "-euc", BUILD], env=CHROOT_ENVIRONMENT)
        installed = (root / "opt/ltp/Version").read_text(encoding="utf-8").strip()
        if installed != pins["LTP_TAG"]:
            raise DerivationError(f"the installed LTP reports {installed}, not {pins['LTP_TAG']}")
        audit = subprocess.run(
            ["chroot", str(root), "dpkg", "--audit"],
            check=True,
            capture_output=True,
            text=True,
            env=CHROOT_ENVIRONMENT,
        ).stdout
        if audit.strip():
            raise DerivationError("dpkg --audit reported incomplete packages:\n" + audit)
        shutil.rmtree(root / "usr/src/ltp")
    finally:
        while mounted:
            subprocess.run(["umount", str(mounted.pop())], check=False)
    changed = differences(before, snapshot(root, tuple(replaced)))
    if changed:
        raise DerivationError(
            f"{len(changed)} entries outside the replaced LTP paths changed:\n"
            + "\n".join(changed[:20])
        )
    shutil.rmtree(ltp)
    facts = {
        "source_sha256": source_digest,
        "ltp": {"tag": pins["LTP_TAG"], "commit": commit, "replaced_version": old_version},
        "entries_unchanged_outside_ltp": len(before),
    }
    (stage / "tree.json").write_text(json.dumps(facts, indent=2, sort_keys=True) + "\n")
    return facts


def write_image(stage: Path, output: Path) -> dict:
    """Write ``output`` from the verified tree in ``stage``; return the receipt."""
    facts = json.loads((stage / "tree.json").read_text(encoding="utf-8"))
    temporary = output.with_name(f".{output.name}.{os.getpid()}")
    try:
        run(["mkfs.erofs", f"-z{COMPRESSION}", str(temporary), str(stage / "root")])
        run(["fsck.erofs", str(temporary)])
        os.link(temporary, output)
    finally:
        temporary.unlink(missing_ok=True)
    fields = superblock(output)
    receipt = {
        "schema_version": 1,
        "source": {"file": "rootfs.erofs", "sha256": facts["source_sha256"]},
        "ltp": facts["ltp"],
        "entries_unchanged_outside_ltp": facts["entries_unchanged_outside_ltp"],
        "output": {
            "file": output.name,
            "size": output.stat().st_size,
            "sha256": sha256(output),
            "inodes": int(fields["Filesystem inode count"]),
            "uuid": fields["Filesystem UUID"],
            "compression": COMPRESSION,
        },
        "tools": {
            "mkfs.erofs": tool_version("mkfs.erofs"),
            "host": f"{platform.system()} {platform.release()} {platform.machine()}",
        },
    }
    receipt_path = output.with_name(output.name + ".json")
    receipt_path.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return receipt


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, help="the pinned unified rootfs.erofs")
    parser.add_argument("--output", required=True, type=Path, help="the new image; never replaced")
    parser.add_argument(
        "--work", required=True, type=Path, help="where the tree is extracted and built"
    )
    parser.add_argument(
        "--reserve-gib",
        type=int,
        default=20,
        help="free space the host keeps while extracting (default: 20)",
    )
    phase = parser.add_mutually_exclusive_group()
    phase.add_argument(
        "--tree-only", action="store_true", help="stop after the verified tree, and keep it"
    )
    phase.add_argument(
        "--from-tree", action="store_true", help="write the image from the kept tree under --work"
    )
    options = parser.parse_args()
    if os.geteuid() != 0:
        print("derive.py: extraction, the chroot and mkfs.erofs need root", file=sys.stderr)
        return 1
    if not re.fullmatch(r"[A-Za-z0-9._-]+\.erofs", options.output.name):
        print("derive.py: the output must be a plain *.erofs name", file=sys.stderr)
        return 1
    if not options.from_tree and options.source is None:
        print("derive.py: --source is required", file=sys.stderr)
        return 1
    output = options.output.resolve()
    work = options.work.resolve()
    stage = work / "ltp-arm64-stage"
    try:
        for path in (output, output.with_name(output.name + ".json")):
            if path.exists() or path.is_symlink():
                raise DerivationError(f"refusing to replace {path}")
        if options.from_tree:
            if not (stage / "tree.json").is_file():
                raise DerivationError(f"{stage} holds no verified tree")
        else:
            if stage.exists():
                raise DerivationError(f"refusing to reuse {stage}")
            derive_tree(options.source.resolve(), stage, work, options.reserve_gib * GIB)
        if options.tree_only:
            print(f"verified tree kept at {stage / 'root'}")
            return 0
        receipt = write_image(stage, output)
        shutil.rmtree(stage)
    except (DerivationError, subprocess.CalledProcessError, OSError) as error:
        print(f"derive.py: {error}", file=sys.stderr)
        return 1
    print(json.dumps(receipt["output"], indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
