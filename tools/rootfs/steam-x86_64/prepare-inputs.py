#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Prepare and verify the Deckarium image's inputs. The producer's network stage.

The lock (`sources.json`) pins the signed Debian indexes and their snapshots
and the guest graphics Git sources. The graphics
archive manifest pins the build-only Wayland protocols. `--verify` reads
nothing from the network and re-hashes every recorded payload.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
from contextlib import contextmanager
import fcntl
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import stat
import subprocess
import sys
import tempfile
import urllib.request

sys.path.insert(0, str(Path(__file__).resolve().parent))
import steam_inputs as lockfile  # noqa: E402

sys.path.insert(0, str(lockfile.VULKAN))
from build_archives import wayland_protocols_pin  # noqa: E402

HERE = lockfile.HERE
GRAPHICS_ARCHIVES = lockfile.VULKAN / "archives.tsv"
HOST_TOOLS = ("mmdebstrap", "mkfs.erofs", "unshare", "zstd", "tar", "git", "sudo")
# Components of tools/rootfs/vulkan/sources.tsv that enter the guest runtime.
GRAPHICS_COMPONENTS = ("venus-protocol", "mesa", "vulkan-headers", "vulkan-loader")
GRAPHICS_DIRECTORIES = {
    "mesa": "mesa",
    "venus-protocol": "venus-protocol",
    "vulkan-headers": "Vulkan-Headers",
    "vulkan-loader": "Vulkan-Loader",
}
ROOT_FILES = ("base.tar.zst", "base.packages.tsv", "builder.tar.zst", "builder.packages.tsv")


@contextmanager
def cache_lock(root: Path, *, exclusive: bool):
    """Serialize preparation and keep verification out of active publication."""
    lock_path = root / ".prepare.lock"
    flags = os.O_RDWR | os.O_CREAT if exclusive else os.O_RDONLY
    try:
        descriptor = os.open(lock_path, flags | os.O_NOFOLLOW | os.O_NONBLOCK, 0o644)
    except FileNotFoundError:
        if exclusive:
            raise
        # A legacy cache has no lock file. Verification must not create one.
        # Writers create the file before touching the cache and never remove it.
        yield None
        if os.path.lexists(lock_path):
            raise RuntimeError(f"input cache changed during verification; retry: {root}")
        return
    except OSError as error:
        raise RuntimeError(f"cannot open input cache lock: {lock_path}: {error.strerror}") from error
    try:
        if not stat.S_ISREG(os.fstat(descriptor).st_mode):
            raise RuntimeError(f"input cache lock must be a regular file: {lock_path}")
        operation = fcntl.LOCK_EX if exclusive else fcntl.LOCK_SH
        try:
            fcntl.flock(descriptor, operation | fcntl.LOCK_NB)
        except BlockingIOError:
            raise RuntimeError(f"input cache is busy; retry when it is idle: {root}") from None
        yield descriptor
    finally:
        os.close(descriptor)


def sha256(path: Path) -> str:
    return lockfile.sha256_file(path)


def download(url: str, path: Path, expected: str | None = None, *, size: int | None = None,
             fetch: bool = True) -> dict:
    if path.is_symlink():
        raise RuntimeError(f"refusing symlink input: {path}")
    if path.is_file():
        digest = sha256(path)
        if expected and digest != expected:
            raise RuntimeError(f"cached payload checksum differs: {path}")
    else:
        if not fetch:
            raise RuntimeError(f"prepared payload is missing: {path}")
        path.parent.mkdir(parents=True, exist_ok=True)
        print(f"Downloading {url}", flush=True)
        with tempfile.TemporaryDirectory(prefix=".download-", dir=path.parent) as scratch:
            temporary = Path(scratch) / path.name
            with urllib.request.urlopen(url, timeout=300) as response, temporary.open("wb") as output:
                shutil.copyfileobj(response, output)
            digest = sha256(temporary)
            # What arrived is checked before it takes the name the cache is read by.
            if expected and digest != expected:
                raise RuntimeError(f"downloaded checksum differs: {path.name}")
            if size is not None and temporary.stat().st_size != size:
                raise RuntimeError(f"payload size differs from the lock: {path.name}")
            temporary.rename(path)
    if size is not None and path.stat().st_size != size:
        raise RuntimeError(f"payload size differs from the lock: {path.name}")
    return {"url": url, "file": str(path), "sha256": digest}


def wayland_protocols_spec() -> tuple[str, str, str, None]:
    name, url, digest = wayland_protocols_pin(GRAPHICS_ARCHIVES)
    return (url, f"graphics-archives/{name}", digest, None)


def payload_path(root: Path, name: str) -> Path:
    relative = Path(name)
    if (relative.is_absolute() or not relative.parts or ".." in relative.parts
            or "\x00" in name or relative.as_posix() != name):
        raise RuntimeError(f"prepared payload needs a normalized relative path: {name!r}; run preparation")
    path = root / relative
    if path.resolve() != path:
        raise RuntimeError(f"prepared payload path follows a symlink: {name}")
    return path


def prepare_payload(root: Path, url: str, name: str, digest: str, size: int | None = None,
                    *, fetch: bool = True) -> dict:
    return {**download(url, payload_path(root, name), digest, size=size, fetch=fetch), "file": name}


def prune_superseded(root: Path) -> list[str]:
    """Remove what earlier locks left below `root` and this lock no longer names.

    An earlier lock cached Valve's whole client package set and its runtime.
    """
    removed = []
    directory = root / "steam-packages"
    if directory.is_dir() and not directory.is_symlink():
        for path in sorted(directory.iterdir()):
            if path.is_file() and not path.is_symlink():
                path.unlink()
                removed.append(f"steam-packages/{path.name}")
        if not any(directory.iterdir()):
            directory.rmdir()
    runtime = root / "steam-runtime.tar.xz"
    if runtime.is_file() and not runtime.is_symlink():
        runtime.unlink()
        removed.append(runtime.name)
    return removed


def graphics_rows() -> list[dict[str, str]]:
    header, *rows = [line.split("\t") for line in lockfile.GRAPHICS_SOURCES.read_text().splitlines()
                     if line and not line.startswith("#")]
    return [dict(zip(header, row, strict=True)) for row in rows if row[0] in GRAPHICS_COMPONENTS]


def validate_lock(lock: dict) -> str:
    """Check the lock against the tracked files it pins; return the policy digest."""
    # The keys are a set: a lock a tool wrote with sorted keys is the same lock.
    if sorted(lock) != sorted(lockfile.LOCK_KEYS):
        raise RuntimeError("sources.json keys differ from the lock schema")
    if lock["schema"] != lockfile.LOCK_SCHEMA or lock["debian_architecture"] != "amd64" \
            or lock["debian_suite"] != "trixie":
        raise RuntimeError("sources.json describes another product")
    for key in ("debian_snapshot", "debian_security_snapshot"):
        lockfile.timestamp_datetime(lock[key])
    indexes = lock["debian_inrelease_sha256"]
    if not isinstance(indexes, dict) or indexes.keys() != set(lockfile.DEBIAN_SUITES + lockfile.SECURITY_SUITES):
        raise RuntimeError("debian_inrelease_sha256 must name exactly the pinned Debian suites")
    for suite, digest in indexes.items():
        if not isinstance(digest, str) or lockfile.SHA256.fullmatch(digest) is None:
            raise RuntimeError(f"{suite} InRelease digest is not a SHA-256")
    if lockfile.SHA256.fullmatch(lock["guest_graphics_sources_sha256"]) is None:
        raise RuntimeError("guest_graphics_sources_sha256 is not a SHA-256")
    if lockfile.sha256_file(lockfile.GRAPHICS_SOURCES) != lock["guest_graphics_sources_sha256"]:
        raise RuntimeError("guest graphics sources differ from the lock: pin the current list")
    policy = hashlib.sha256()
    names = ["sources.json", "prepare-base.sh", "run-in-root.sh", "steam_inputs.py",
             *sorted(f"packages/{path.name}" for path in lockfile.PACKAGES.glob("*.txt"))]
    for name in names:
        policy.update(name.encode())
        policy.update(bytes.fromhex(lockfile.sha256_file(HERE / name)))
    return policy.hexdigest()


def inrelease_sums(lock: dict) -> str:
    # APT names each cached InRelease by its source URI with the path separators replaced.
    rows = []
    for uri, suite in lockfile.snapshot_suites(lock):
        name = f"{uri.removeprefix('https://')}/dists/{suite}/InRelease".replace("/", "_")
        rows.append(f"{lock['debian_inrelease_sha256'][suite]}  {name}\n")
    return "".join(rows)


def run_git(*arguments: str, cwd: Path | None = None) -> str:
    result = subprocess.run(
        ["git", "-c", "protocol.version=2", *arguments], cwd=cwd, text=True, check=False,
        capture_output=True, stdin=subprocess.DEVNULL,
        env={**os.environ, "GIT_TERMINAL_PROMPT": "0", "GIT_CONFIG_NOSYSTEM": "1",
             "GIT_CONFIG_GLOBAL": os.devnull, "GIT_NO_LAZY_FETCH": "1"})
    if result.returncode != 0:
        raise RuntimeError(f"git {arguments[0]} failed: {result.stderr.strip()}")
    return result.stdout.strip()


def graphics_repository_identity(row: dict[str, str], repository: Path) -> dict:
    """The pinned tag's objects of `repository`; raise unless they are the lock's."""
    reference = row["release_ref"]
    found = {
        "release_object": run_git("rev-parse", f"refs/tags/{reference}", cwd=repository),
        "commit": run_git("rev-parse", f"refs/tags/{reference}^{{commit}}", cwd=repository),
    }
    found["tree"] = run_git("rev-parse", f"{found['commit']}^{{tree}}", cwd=repository)
    if (found["release_object"], found["commit"], found["tree"]) != (
            row["release_object"], row["base_commit"], row["base_tree"]):
        raise RuntimeError(f"{row['component']} is not the pinned source: {found}")
    return found


def fetch_graphics_source(row: dict[str, str], destination: Path, *, fetch: bool = True) -> dict:
    """A shallow repository holding the pinned release tag's commit, verified by its objects.

    A new clone is verified before it takes its place, and verification
    (`fetch=False`) reads only what is already there.
    """
    if not destination.exists():
        if not fetch:
            raise RuntimeError(f"prepared graphics source is missing: {destination.name}")
        partial = destination.with_name(destination.name + ".partial")
        shutil.rmtree(partial, ignore_errors=True)
        partial.parent.mkdir(parents=True, exist_ok=True)
        run_git("init", "--quiet", "--bare", str(partial))
        reference = row["release_ref"]
        print(f"Fetching {row['repository']} {reference}", flush=True)
        try:
            run_git("fetch", "--quiet", "--depth=1", row["repository"],
                    f"refs/tags/{reference}:refs/tags/{reference}", cwd=partial)
            graphics_repository_identity(row, partial)
        except RuntimeError:
            shutil.rmtree(partial, ignore_errors=True)
            raise
        partial.rename(destination)
    return {"component": row["component"], "directory": str(destination),
            **graphics_repository_identity(row, destination)}


def read_root_sums(root: Path) -> dict[str, str]:
    """The digests prepare-base.sh recorded when it made the roots: name -> SHA-256."""
    path = root / ".roots-sums"
    if not path.is_file() or path.is_symlink():
        raise RuntimeError("the prepared roots have no recorded digests; remove them and prepare again")
    sums = {}
    for line in path.read_text().splitlines():
        digest, _, name = line.partition("  ")
        if lockfile.SHA256.fullmatch(digest) is None or not name:
            raise RuntimeError(f"malformed line in {path.name}")
        if name in sums:
            raise RuntimeError(f"{path.name} lists {name} twice")
        sums[name] = digest
    # Exactly the four archives and their package lists: a row that names something else vouches for nothing.
    if sorted(sums) != sorted(ROOT_FILES):
        raise RuntimeError(f"{path.name} does not list exactly {', '.join(ROOT_FILES)}")
    return sums


def verify_inputs(root: Path, lock: dict, policy: str) -> None:
    recorded = json.loads((root / "inputs.json").read_text())
    if any(recorded.get(key) != value for key, value in lock.items()):
        raise RuntimeError("prepared input identities differ from the current lock")
    if recorded.get("policy_sha256") != policy:
        raise RuntimeError("prepared input policy differs; run preparation with the current lock")
    payloads = recorded["payloads"]
    paths = {entry["file"]: payload_path(root, entry["file"]) for entry in payloads}
    _, archive, archive_digest, _ = wayland_protocols_spec()
    if paths.keys() != set(ROOT_FILES) | {archive} or len(paths) != len(payloads):
        raise RuntimeError("prepared payload receipt does not name the required files exactly once; run preparation")
    for entry in payloads:
        name, digest = entry["file"], entry["sha256"]
        if not isinstance(digest, str) or lockfile.SHA256.fullmatch(digest) is None:
            raise RuntimeError(f"prepared payload receipt lacks a SHA-256: {name}")
        expected = archive_digest if name == archive else digest
        if digest != expected:
            raise RuntimeError(f"prepared payload receipt differs from its pin: {name}")
        download(entry["url"], paths[name], expected, fetch=False)
    for row in graphics_rows():
        fetch_graphics_source(row, root / "graphics-sources" / GRAPHICS_DIRECTORIES[row["component"]],
                              fetch=False)


def prepare_inputs(root: Path, lock: dict, policy: str, descriptor: int) -> None:
    recorded = dict(lock)
    recorded["policy_sha256"] = policy
    recorded["payloads"] = [prepare_payload(root, *wayland_protocols_spec())]
    for name in prune_superseded(root):
        print(f"Removed superseded Steam input {name}", flush=True)
    recorded["graphics_sources"] = [
        fetch_graphics_source(row, root / "graphics-sources" / GRAPHICS_DIRECTORIES[row["component"]])
        for row in graphics_rows()]
    (root / "debian-sources.list").write_text("\n".join(lockfile.snapshot_source_lines(lock)) + "\n")
    for name in ("base", "builder", "backports"):
        (root / f"{name}.list").write_text("\n".join(lockfile.package_list(name)) + "\n")
    # A rejected preparation must leave the previous roots' index record intact.
    with tempfile.TemporaryDirectory(prefix=".inrelease-", dir=root) as scratch:
        pending_sums = Path(scratch) / "debian-inrelease.sha256"
        pending_sums.write_text(inrelease_sums(lock))
        # The root builder keeps the lock if this process exits before it does.
        subprocess.run(["bash", str(HERE / "prepare-base.sh"), str(root), policy, pending_sums.parent.name],
                       check=True, pass_fds=(descriptor,))
        # Only roots whose digests prepare-base.sh recorded when it made them are receipted.
        sums = read_root_sums(root)
        for name in ROOT_FILES:
            recorded["payloads"].append(prepare_payload(root, "prepared:debian-trixie-amd64", name, sums[name],
                                                         fetch=False))
        (root / "inputs.json").write_text(json.dumps(recorded, indent=2) + "\n")
        pending_sums.replace(root / pending_sums.name)


def main(argv: list[str] | None = None) -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--verify", action="store_true")
    parser.add_argument("--no-fetch", action="store_true")
    parser.add_argument("--validate-lock-only", action="store_true")
    parser.add_argument("--list-graphics-directories", action="store_true",
                        help="print the directory of each graphics source the build reads, one per line")
    parser.add_argument("--wayland-protocols-archive", action="store_true",
                        help="print the cache-relative path of the pinned Wayland protocols archive")
    args = parser.parse_args(argv)
    if args.list_graphics_directories:
        print("\n".join(GRAPHICS_DIRECTORIES[row["component"]] for row in graphics_rows()))
        return
    if args.wayland_protocols_archive:
        print(wayland_protocols_spec()[1])
        return
    lock = lockfile.read_lock()
    policy = validate_lock(lock)
    if args.validate_lock_only:
        print("Steam x86-64 source lock is valid")
        return
    root = args.root.resolve()
    if args.verify or args.no_fetch:
        with cache_lock(root, exclusive=False):
            verify_inputs(root, lock, policy)
        print(f"Verified Steam x86-64 build inputs: {root}")
        return
    if platform.system() != "Linux" or platform.machine() != "x86_64":
        raise RuntimeError("Steam x86-64 preparation requires native x86-64 Linux")
    missing = [tool for tool in HOST_TOOLS if shutil.which(tool) is None]
    if missing:
        raise RuntimeError(f"the build host lacks: {', '.join(missing)}")
    root.mkdir(parents=True, exist_ok=True)
    with cache_lock(root, exclusive=True) as descriptor:
        prepare_inputs(root, lock, policy, descriptor)
    print(f"Prepared Steam x86-64 build inputs: {root}")


if __name__ == "__main__":
    try:
        main()
    except RuntimeError as error:
        print(f"prepare-inputs.py: {error}", file=sys.stderr)
        raise SystemExit(1)
