#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Derive the arm64 LTP root image from the pinned unified rootfs.

Runs as root on an arm64 Linux host. README.md beside this script owns the
contract.
"""

from __future__ import annotations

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
import time
from pathlib import Path

DIRECTORY = Path(__file__).resolve().parent
ROOTFS = DIRECTORY.parent
MANIFEST = ROOTFS / "manifest.json"
RELEASE = ROOTFS / "ltp-release.env"
# The source image's compressor; its level is not recorded in the image.
COMPRESSOR = "zstd"
COMPRESSION = "zstd,level=9"
GIB = 1 << 30
# The one tree the derivation replaces; everything else must survive unchanged.
REPLACED = "opt/ltp"
SCHEMA_VERSION = 2
# Seconds each external step may take, and how long a terminated one may linger.
FETCH_TIMEOUT = 900
EXTRACT_TIMEOUT = 3600
BUILD_TIMEOUT = 7200
PACK_TIMEOUT = 3600
QUICK_TIMEOUT = 120
TERMINATE_GRACE = 30
POLL_SECONDS = 2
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


def run(command: list[str], timeout: int, **keywords: object) -> subprocess.CompletedProcess:
    """Run ``command`` to completion within ``timeout`` seconds."""
    print("+ " + " ".join(command), flush=True)
    try:
        return subprocess.run(command, check=True, timeout=timeout, **keywords)
    except subprocess.TimeoutExpired as error:
        raise DerivationError(f"{command[0]} did not finish within {timeout} s") from error


def capture(command: list[str], timeout: int = QUICK_TIMEOUT, **keywords: object) -> str:
    try:
        return subprocess.run(
            command, check=True, capture_output=True, text=True, timeout=timeout, **keywords
        ).stdout
    except subprocess.TimeoutExpired as error:
        raise DerivationError(f"{command[0]} did not finish within {timeout} s") from error


def read_release(path: Path | None = None) -> dict[str, str]:
    """The LTP_TAG, LTP_COMMIT and LTP_REPOSITORY the producers share."""
    path = path or RELEASE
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


def check_source(source: Path, manifest: Path | None = None) -> str:
    """Refuse a source that is not the pinned unified image; return its digest."""
    expected = json.loads((manifest or MANIFEST).read_text(encoding="utf-8"))
    if source.stat().st_size != expected["size"]:
        raise DerivationError(f"{source} is not the pinned {expected['image']}: size")
    digest = sha256(source)
    if digest != expected["sha256"]:
        raise DerivationError(f"{source} is not the pinned {expected['image']}: digest")
    return digest


def superblock(image: Path) -> dict[str, str]:
    fields = {}
    for line in capture(["dump.erofs", "-s", str(image)]).splitlines():
        key, separator, value = line.partition(":")
        if separator:
            fields[key.strip()] = value.strip()
    return fields


def tool_version(tool: str) -> str:
    return capture([tool, "--version"]).splitlines()[0].strip()


def free_bytes(path: Path) -> int:
    return shutil.disk_usage(path).free


def stop(process: subprocess.Popen) -> None:
    """End ``process``: ask, then insist."""
    process.terminate()
    try:
        process.wait(timeout=TERMINATE_GRACE)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait()


def extract(image: Path, root: Path, reserve: int, timeout: int | None = None) -> None:
    """Extract ``image`` into ``root``; stop it before ``reserve`` bytes are left.

    The reserve is best effort: the free space is polled while the extraction
    runs and checked once more when it ends.
    """
    command = ["fsck.erofs", f"--extract={root}", "--xattrs", "--preserve", str(image)]
    print("+ " + " ".join(command), flush=True)
    deadline = time.monotonic() + (EXTRACT_TIMEOUT if timeout is None else timeout)
    space = root.parent
    process = subprocess.Popen(command)
    try:
        while True:
            try:
                code = process.wait(timeout=POLL_SECONDS)
                break
            except subprocess.TimeoutExpired:
                pass
            if free_bytes(space) < reserve:
                raise DerivationError(
                    f"the extraction would leave less than {reserve // GIB} GiB free"
                )
            if time.monotonic() > deadline:
                raise DerivationError("the extraction did not finish in time")
    except BaseException:
        if process.poll() is None:
            stop(process)
        raise
    if code != 0:
        raise subprocess.CalledProcessError(code, command)
    if free_bytes(space) < reserve:
        raise DerivationError(f"the extraction left less than {reserve // GIB} GiB free")


def list_xattrs(path: str) -> list[str]:
    lister = getattr(os, "listxattr", None)
    return [] if lister is None else lister(path, follow_symlinks=False)


def read_xattr(path: str, name: str) -> bytes:
    return os.getxattr(path, name, follow_symlinks=False)


def lstat(path: str) -> os.stat_result:
    return os.lstat(path)


def inventory(root: Path) -> dict[str, dict]:
    """What the tree holds: type, mode, owner, content hash, links, devices, xattrs.

    A directory records no time, because its entries change it. Every other
    entry records its modification time.
    """
    hashes: dict[tuple[int, int], str] = {}
    groups: dict[tuple[int, int], list[str]] = {}
    entries: dict[str, dict] = {}
    pending: list[tuple[str, str]] = [(".", str(root))]
    while pending:
        relative, path = pending.pop()
        info = lstat(path)
        mode = info.st_mode
        entry: dict = {
            "type": stat.S_IFMT(mode),
            "mode": stat.S_IMODE(mode),
            "uid": info.st_uid,
            "gid": info.st_gid,
        }
        names = sorted(list_xattrs(path))
        if names:
            entry["xattrs"] = {
                name: hashlib.sha256(read_xattr(path, name)).hexdigest() for name in names
            }
        if stat.S_ISDIR(mode):
            with os.scandir(path) as scan:
                children = sorted(child.name for child in scan)
            for child in children:
                name = child if relative == "." else f"{relative}/{child}"
                pending.append((name, f"{path}/{child}"))
        else:
            entry["mtime_ns"] = info.st_mtime_ns
            identity = (info.st_dev, info.st_ino)
            if info.st_nlink > 1:
                groups.setdefault(identity, []).append(relative)
            if stat.S_ISLNK(mode):
                entry["target"] = os.readlink(path)
            elif stat.S_ISREG(mode):
                entry["size"] = info.st_size
                if identity not in hashes:
                    hashes[identity] = sha256(Path(path))
                entry["sha256"] = hashes[identity]
            elif stat.S_ISCHR(mode) or stat.S_ISBLK(mode):
                entry["rdev"] = [os.major(info.st_rdev), os.minor(info.st_rdev)]
        entries[relative] = entry
    for members in groups.values():
        for member in members:
            entries[member]["link_group"] = min(members)
            entries[member]["link_count"] = len(members)
    return entries


def digest_of(entries: dict[str, dict]) -> str:
    digest = hashlib.sha256()
    for name in sorted(entries):
        digest.update(json.dumps([name, entries[name]], sort_keys=True).encode())
        digest.update(b"\n")
    return digest.hexdigest()


def inside(name: str, excluded: str | None) -> bool:
    return excluded is not None and (name == excluded or name.startswith(excluded + "/"))


def differences(
    before: dict[str, dict],
    after: dict[str, dict],
    excluded: str | None = REPLACED,
    times: bool = True,
) -> list[str]:
    """The entries that differ, leaving out ``excluded`` and, without ``times``, mtimes."""
    found = []
    for name in sorted(before.keys() | after.keys()):
        if inside(name, excluded):
            continue
        old, new = before.get(name), after.get(name)
        if old is not None and new is not None and not times:
            old = {key: value for key, value in old.items() if key != "mtime_ns"}
            new = {key: value for key, value in new.items() if key != "mtime_ns"}
        if old == new:
            continue
        if old is None:
            found.append(f"added {name}")
        elif new is None:
            found.append(f"removed {name}")
        else:
            changed = sorted(key for key in old.keys() | new.keys() if old.get(key) != new.get(key))
            found.append(f"changed {name} ({', '.join(changed)})")
    return found


def require_unchanged(changed: list[str], what: str) -> None:
    if changed:
        raise DerivationError(f"{len(changed)} entries {what}:\n" + "\n".join(changed[:20]))


def write_inventory(path: Path, entries: dict[str, dict]) -> str:
    lines = (f"{json.dumps([name, entries[name]], sort_keys=True)}\n" for name in sorted(entries))
    path.write_text("".join(lines), encoding="utf-8")
    return digest_of(entries)


def read_inventory(path: Path) -> dict[str, dict]:
    entries = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        name, entry = json.loads(line)
        entries[name] = entry
    return entries


def unmount_all(mounted: list[Path]) -> list[str]:
    """Unmount every entry, whatever happens; return the ones that stayed mounted."""
    failures = []
    while mounted:
        target = mounted.pop()
        try:
            done = subprocess.run(["umount", str(target)], check=False, timeout=QUICK_TIMEOUT)
        except subprocess.TimeoutExpired:
            failures.append(str(target))
            continue
        if done.returncode != 0:
            failures.append(str(target))
    return failures


def installed_version(root: Path) -> str:
    version = root / REPLACED / "Version"
    if (root / REPLACED).is_symlink() or not version.is_file():
        raise DerivationError("the tree has no /opt/ltp/Version")
    return version.read_text(encoding="utf-8").strip()


def fetch(pins: dict[str, str], destination: Path) -> str:
    """The derivation's only network step: clone the pinned LTP tag; return its commit."""
    clone = ["git", "clone", "--quiet", "--depth", "1", "--branch", pins["LTP_TAG"]]
    run([*clone, pins["LTP_REPOSITORY"], str(destination)], FETCH_TIMEOUT)
    commit = capture(["git", "-C", str(destination), "rev-parse", "HEAD"]).strip()
    if commit != pins["LTP_COMMIT"]:
        raise DerivationError(f"LTP tag {pins['LTP_TAG']} is not commit {pins['LTP_COMMIT']}")
    return commit


def derive_tree(source: Path, stage: Path, work: Path, reserve: int) -> None:
    """Build the verified tree under ``stage/root`` and record what binds it."""
    if platform.system() != "Linux" or platform.machine() not in ("aarch64", "arm64"):
        raise DerivationError("the derivation needs a native arm64 Linux host")
    pins = read_release()
    source_digest = check_source(source)
    if superblock(source).get("Filesystem compr_algs") != COMPRESSOR:
        raise DerivationError(f"{source} is not compressed with {COMPRESSOR}")
    if free_bytes(work) < reserve + 3 * source.stat().st_size:
        raise DerivationError(f"{work} has too little free space for the extraction")
    stage.mkdir()
    root = stage / "root"
    ltp = stage / "ltp"
    commit = fetch(pins, ltp)
    extract(source, root, reserve)

    old_version = installed_version(root)
    if not re.fullmatch(r"[0-9]{8}", old_version):
        raise DerivationError(f"the source's LTP version is not a release tag: {old_version}")
    if (root / "usr/src/ltp").exists():
        raise DerivationError("the source already has /usr/src/ltp")
    before = inventory(root)
    source_inventory = write_inventory(stage / "source.inventory", before)

    mounted: list[Path] = []
    try:
        for name, arguments in (("proc", ["-t", "proc", "proc"]), ("dev", ["--bind", "/dev"])):
            target = root / name
            if not target.is_dir() or target.is_symlink():
                raise DerivationError(f"the image has no {name} directory")
            run(["mount", *arguments, str(target)], QUICK_TIMEOUT)
            mounted.append(target)
        shutil.rmtree(root / REPLACED)
        shutil.copytree(ltp, root / "usr/src/ltp", symlinks=True)
        # The build runs without a network: the clone above is its only input.
        run(
            ["unshare", "--net", "chroot", str(root), "/bin/bash", "-euc", BUILD],
            BUILD_TIMEOUT,
            env=CHROOT_ENVIRONMENT,
        )
        installed = installed_version(root)
        if installed != pins["LTP_TAG"]:
            raise DerivationError(f"the installed LTP reports {installed}, not {pins['LTP_TAG']}")
        audit = capture(["chroot", str(root), "dpkg", "--audit"], env=CHROOT_ENVIRONMENT)
        if audit.strip():
            raise DerivationError("dpkg --audit reported incomplete packages:\n" + audit)
        shutil.rmtree(root / "usr/src/ltp")
    except BaseException:
        for target in unmount_all(mounted):
            print(f"derive.py: {target} stayed mounted", file=sys.stderr)
        raise
    failed = unmount_all(mounted)
    if failed:
        raise DerivationError("these stayed mounted: " + ", ".join(failed))
    after = inventory(root)
    require_unchanged(differences(before, after), f"outside /{REPLACED} changed during the build")
    shutil.rmtree(ltp)
    facts = {
        "schema_version": SCHEMA_VERSION,
        "source_sha256": source_digest,
        "ltp": {
            "tag": pins["LTP_TAG"],
            "commit": commit,
            "repository": pins["LTP_REPOSITORY"],
            "replaced_version": old_version,
        },
        "source_inventory_sha256": source_inventory,
        "tree_inventory_sha256": write_inventory(stage / "tree.inventory", after),
        "entries_outside_ltp": sum(not inside(name, REPLACED) for name in before),
    }
    (stage / "tree.json").write_text(json.dumps(facts, indent=2, sort_keys=True) + "\n")


def check_stage(source: Path, stage: Path) -> dict:
    """Refuse a kept tree that is not the one this source and these pins would build."""
    try:
        facts = json.loads((stage / "tree.json").read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise DerivationError(f"{stage} holds no verified tree") from error
    if facts.get("schema_version") != SCHEMA_VERSION:
        raise DerivationError(f"{stage} was not made by this derivation")
    pins = read_release()
    if facts["source_sha256"] != check_source(source):
        raise DerivationError("the kept tree was derived from another source image")
    wanted = {
        "tag": pins["LTP_TAG"],
        "commit": pins["LTP_COMMIT"],
        "repository": pins["LTP_REPOSITORY"],
    }
    if {name: facts["ltp"].get(name) for name in wanted} != wanted:
        raise DerivationError("the kept tree was built for other LTP pins; derive it again")
    for name, recorded in (
        ("source.inventory", facts["source_inventory_sha256"]),
        ("tree.inventory", facts["tree_inventory_sha256"]),
    ):
        if digest_of(read_inventory(stage / name)) != recorded:
            raise DerivationError(f"{stage / name} does not match tree.json")
    root = stage / "root"
    current = inventory(root)
    if digest_of(current) != facts["tree_inventory_sha256"]:
        changed = differences(read_inventory(stage / "tree.inventory"), current, excluded=None)
        raise DerivationError(
            f"the kept tree changed since it was verified ({len(changed)} entries):\n"
            + "\n".join(changed[:20])
        )
    if installed_version(root) != pins["LTP_TAG"]:
        raise DerivationError("the kept tree does not hold the pinned LTP release")
    return facts


def pack(stage: Path, facts: dict, temporary: Path, reserve: int) -> dict:
    """Write the image to ``temporary``, prove it holds the verified tree; return the receipt."""
    run(["mkfs.erofs", f"-z{COMPRESSION}", str(temporary), str(stage / "root")], PACK_TIMEOUT)
    run(["fsck.erofs", str(temporary)], PACK_TIMEOUT)
    packed = stage / "packed"
    extract(temporary, packed, reserve)
    final = inventory(packed)
    shutil.rmtree(packed)
    # Source to final: everything but /opt/ltp, content and metadata. An EROFS
    # image need not keep modification times, so the final image is compared
    # without them; the tree itself was held to them against the source.
    require_unchanged(
        differences(read_inventory(stage / "source.inventory"), final, times=False),
        f"outside /{REPLACED} differ between the source image and the new image",
    )
    require_unchanged(
        differences(read_inventory(stage / "tree.inventory"), final, excluded=None, times=False),
        "differ between the verified tree and the new image",
    )
    fields = superblock(temporary)
    return {
        "schema_version": SCHEMA_VERSION,
        "source": {"file": "rootfs.erofs", "sha256": facts["source_sha256"]},
        "ltp": facts["ltp"],
        "verified": {
            "entries_outside_ltp": facts["entries_outside_ltp"],
            "source_inventory_sha256": facts["source_inventory_sha256"],
            "tree_inventory_sha256": facts["tree_inventory_sha256"],
        },
        "output": {
            "size": temporary.stat().st_size,
            "sha256": sha256(temporary),
            "inodes": int(fields["Filesystem inode count"]),
            "uuid": fields["Filesystem UUID"],
            "compression": COMPRESSION,
        },
        "tools": {
            "mkfs.erofs": tool_version("mkfs.erofs"),
            "host": f"{platform.system()} {platform.release()} {platform.machine()}",
        },
    }


def publish(output: Path, receipt: dict, temporary: Path) -> None:
    """Publish the receipt, then the image, each without replacing anything.

    Consumers look for the image, so a receipt alone is the harmless remains of
    an interrupted publication, and a retry removes it.
    """
    receipt_path = output.with_name(output.name + ".json")
    if receipt_path.is_symlink() or receipt_path.exists():
        if output.exists() or output.is_symlink():
            raise DerivationError(f"refusing to replace {receipt_path}")
        receipt_path.unlink()
    receipt["output"]["file"] = output.name
    staged = output.with_name(f".{output.name}.json.{os.getpid()}")
    try:
        staged.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        os.link(staged, receipt_path)
        try:
            os.link(temporary, output)
        except BaseException:
            receipt_path.unlink(missing_ok=True)
            raise
    finally:
        staged.unlink(missing_ok=True)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--source", required=True, type=Path, help="the pinned unified rootfs.erofs"
    )
    parser.add_argument("--output", required=True, type=Path, help="the new image; never replaced")
    parser.add_argument(
        "--work", required=True, type=Path, help="where the tree is extracted and built"
    )
    parser.add_argument(
        "--reserve-gib",
        type=int,
        default=20,
        help="free space the host tries to keep while extracting (default: 20)",
    )
    phase = parser.add_mutually_exclusive_group()
    phase.add_argument(
        "--tree-only", action="store_true", help="stop after the verified tree, and keep it"
    )
    phase.add_argument(
        "--from-tree", action="store_true", help="write the image from the kept tree under --work"
    )
    options = parser.parse_args(argv)
    if os.geteuid() != 0:
        print("derive.py: extraction, the chroot and mkfs.erofs need root", file=sys.stderr)
        return 1
    if not re.fullmatch(r"[A-Za-z0-9._-]+\.erofs", options.output.name):
        print("derive.py: the output must be a plain *.erofs name", file=sys.stderr)
        return 1
    output = options.output.resolve()
    work = options.work.resolve()
    stage = work / "ltp-arm64-stage"
    source = options.source.resolve()
    reserve = options.reserve_gib * GIB
    temporary = output.with_name(f".{output.name}.{os.getpid()}")
    try:
        if output == stage or stage in output.parents:
            raise DerivationError(f"the output {output} lies inside the stage {stage}")
        if not output.parent.is_dir():
            raise DerivationError(f"{output.parent} is not a directory")
        if output.exists() or output.is_symlink():
            raise DerivationError(f"refusing to replace {output}")
        if not options.from_tree:
            if stage.exists():
                raise DerivationError(f"refusing to reuse {stage}")
            derive_tree(source, stage, work, reserve)
            if options.tree_only:
                print(f"verified tree kept at {stage / 'root'}")
                return 0
        facts = check_stage(source, stage)
        receipt = pack(stage, facts, temporary, reserve)
        publish(output, receipt, temporary)
        shutil.rmtree(stage)
    except (DerivationError, subprocess.CalledProcessError, OSError) as error:
        print(f"derive.py: {error}", file=sys.stderr)
        return 1
    finally:
        temporary.unlink(missing_ok=True)
    print(json.dumps(receipt["output"], indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
