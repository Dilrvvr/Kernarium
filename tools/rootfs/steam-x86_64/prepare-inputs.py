#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Prepare and verify the Deckarium image's inputs. The producer's network stage.

The lock (`sources.json`) pins one Arch Linux Archive day by the SHA-256 of its
`core` and `extra` lists, the keyring package, the Debian host packages that run
pacman, and the guest graphics Git sources. The lists come first: `--list-packages`
fetches only them and writes the exact package list with its sizes, and nothing
else is downloaded until that list is what the lock and `packages/*.txt` name.
Every package is checked against the SHA-256, size and signature its list row
records. The graphics archive manifest pins the build-only Wayland protocols; they and
the graphics sources follow the package list. `--verify` reads nothing from the
network and re-hashes every recorded payload; `--offline` builds the roots from a
complete cache without it, and with `--list-packages` lists from the cached lists.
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
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import urllib.parse
import urllib.request
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, str(Path(__file__).resolve().parent))
import arch_repo  # noqa: E402
import steam_inputs as lockfile  # noqa: E402

sys.path.insert(0, str(lockfile.VULKAN))
from build_archives import wayland_protocols_pin  # noqa: E402

HERE = lockfile.HERE
GRAPHICS_ARCHIVES = lockfile.VULKAN / "archives.tsv"
HOST_TOOLS = ("dpkg-deb", "gpg", "gpgconf", "mkfs.erofs", "unshare", "zstd", "tar", "git", "sudo")
# Components of tools/rootfs/vulkan/sources.tsv that enter the guest runtime.
GRAPHICS_COMPONENTS = ("venus-protocol", "mesa", "vulkan-headers", "vulkan-loader")
GRAPHICS_DIRECTORIES = {
    "mesa": "mesa",
    "venus-protocol": "venus-protocol",
    "vulkan-headers": "Vulkan-Headers",
    "vulkan-loader": "Vulkan-Loader",
}
ROOT_FILES = ("base.tar.zst", "base.packages.tsv", "builder.tar.zst", "builder.packages.tsv")
USER_AGENT = "uml-steam-inputs"
FETCH_THREADS = 6
HOST_FILENAME = re.compile(r"pool/[a-z0-9][a-z0-9/._+~-]*\.deb")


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
            request = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
            with urllib.request.urlopen(request, timeout=300) as response, temporary.open("wb") as output:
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


def is_sha256(value: object) -> bool:
    return isinstance(value, str) and lockfile.SHA256.fullmatch(value) is not None


def is_size(value: object) -> bool:
    return isinstance(value, int) and not isinstance(value, bool) and value > 0


def validate_lock(lock: dict) -> str:
    """Check the lock against the tracked files it pins; return the policy digest."""
    # The keys are a set: a lock a tool wrote with sorted keys is the same lock.
    if sorted(lock) != sorted(lockfile.LOCK_KEYS):
        raise RuntimeError("sources.json keys differ from the lock schema")
    if lock["schema"] != lockfile.LOCK_SCHEMA:
        raise RuntimeError("sources.json describes another product")
    lockfile.arch_day(lock["arch_snapshot"])
    lists = lock["arch_repositories"]
    if not isinstance(lists, dict) or sorted(lists) != sorted(lockfile.ARCH_REPOSITORIES):
        raise RuntimeError("arch_repositories must name exactly the pinned repositories")
    for repository, digest in lists.items():
        if not is_sha256(digest):
            raise RuntimeError(f"the {repository} list digest is not a SHA-256")
    keyring = lock["arch_keyring"]
    if not isinstance(keyring, dict) or sorted(keyring) != sorted(lockfile.KEYRING_KEYS):
        raise RuntimeError("arch_keyring keys differ from the lock schema")
    if keyring["package"] != lockfile.KEYRING_PACKAGE or not is_sha256(keyring["sha256"]) \
            or not is_size(keyring["size"]) or not isinstance(keyring["version"], str):
        raise RuntimeError("arch_keyring is not a pinned archlinux-keyring package")
    masters = keyring["master_keys"]
    if not isinstance(masters, list) or len(masters) != 5 or len(set(masters)) != 5 \
            or any(not isinstance(key, str) or lockfile.FINGERPRINT.fullmatch(key) is None for key in masters):
        raise RuntimeError("arch_keyring must pin exactly five distinct master key fingerprints")
    lockfile.timestamp_datetime(lock["debian_snapshot"])
    hosts = lock["host_packages"]
    if not isinstance(hosts, list) or not all(isinstance(entry, dict) for entry in hosts) \
            or [entry.get("name") for entry in hosts] != list(lockfile.HOST_PACKAGES):
        raise RuntimeError("host_packages must name exactly the pinned host packages, in order")
    for entry in hosts:
        if sorted(entry) != sorted(lockfile.HOST_PACKAGE_KEYS) or not is_sha256(entry["sha256"]) \
                or not is_size(entry["size"]) or not isinstance(entry["version"], str) \
                or not isinstance(entry["filename"], str) or HOST_FILENAME.fullmatch(entry["filename"]) is None:
            raise RuntimeError(f"host package {entry.get('name')} is not a pinned Debian package")
    if not is_sha256(lock["guest_graphics_sources_sha256"]):
        raise RuntimeError("guest_graphics_sources_sha256 is not a SHA-256")
    if lockfile.sha256_file(lockfile.GRAPHICS_SOURCES) != lock["guest_graphics_sources_sha256"]:
        raise RuntimeError("guest graphics sources differ from the lock: pin the current list")
    policy = hashlib.sha256()
    names = ["sources.json", "prepare-base.sh", "run-in-root.sh", "steam_inputs.py", "arch_repo.py",
             *sorted(f"packages/{path.name}" for path in lockfile.PACKAGES.glob("*.txt"))]
    for name in names:
        policy.update(name.encode())
        policy.update(bytes.fromhex(lockfile.sha256_file(HERE / name)))
    return policy.hexdigest()


def arch_directory(root: Path) -> Path:
    return root / "arch"


def arch_url(lock: dict, repository: str, filename: str) -> str:
    return f"{lockfile.arch_repository_url(lock, repository)}/{urllib.parse.quote(filename, safe='')}"


def fetch_lists(root: Path, lock: dict, *, fetch: bool = True) -> arch_repo.Repository:
    """The pinned lists, each checked against the lock before it is read."""
    lists = []
    for repository in lockfile.ARCH_REPOSITORIES:
        path = payload_path(root, f"arch/{repository}.db")
        download(arch_url(lock, repository, f"{repository}.db"), path, lock["arch_repositories"][repository],
                 fetch=fetch)
        lists.append(arch_repo.read_list(path, repository))
    return arch_repo.Repository.from_lists(lists)


def resolve_closures(repository: arch_repo.Repository) -> tuple[list[arch_repo.Selection], set[str]]:
    """The packages both roots need, and the names the shipped base root holds."""
    base = lockfile.package_list("base")
    base_names = {item.package.name for item in arch_repo.resolve(repository, base)}
    selection = arch_repo.resolve(repository, base + lockfile.package_list("builder"))
    lockfile.require_gamescope_series((item.package.name, item.package.version) for item in selection)
    return selection, base_names


def write_package_list(path: Path, repository: arch_repo.Repository, lock: dict) -> list[arch_repo.Selection]:
    """The exact package list, sizes included, before any package is fetched.

    Rows with the root `host` are downloaded for the build and never enter an image: the keyring that verifies
    the packages and the Debian packages that run pacman.
    """
    selection, base = resolve_closures(repository)
    keyring = keyring_row(repository, lock)
    rows = arch_repo.packages_tsv(selection, base)
    rows += "\t".join((keyring.name, keyring.version, keyring.arch, keyring.repository, str(keyring.csize),
                       str(keyring.isize), keyring.sha256, lockfile.sha256_bytes(keyring.signature), "keyring", "host",
                       " ".join(keyring.licences))) + "\n"
    for entry in lock["host_packages"]:
        rows += "\t".join((entry["name"], entry["version"], "amd64", f"debian-{lock['debian_snapshot']}",
                           str(entry["size"]), "-", entry["sha256"], "-", "host-tool", "host", "-")) + "\n"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(rows, encoding="utf-8")
    return selection


def keyring_row(repository: arch_repo.Repository, lock: dict) -> arch_repo.Package:
    """The list's row of the keyring package, which must be exactly the one the lock pins."""
    pinned = lock["arch_keyring"]
    package = repository.packages.get(pinned["package"])
    if package is None or (package.version, package.sha256, package.csize) != (
            pinned["version"], pinned["sha256"], pinned["size"]):
        raise RuntimeError("the pinned list's keyring package is not the one the lock pins")
    return package


def fetch_package(root: Path, lock: dict, package: arch_repo.Package, *, fetch: bool = True) -> list[dict]:
    """One package and its signature, checked against the list's row."""
    entries = []
    path = payload_path(root, f"arch/packages/{package.filename}")
    entries.append({**download(arch_url(lock, package.repository, package.filename), path, package.sha256,
                               size=package.csize, fetch=fetch), "file": f"arch/packages/{package.filename}"})
    signature = payload_path(root, f"arch/packages/{package.filename}.sig")
    entry = download(arch_url(lock, package.repository, package.filename + ".sig"), signature,
                     lockfile.sha256_bytes(package.signature), size=len(package.signature), fetch=fetch)
    # The list records the signature's bytes; a signature file that differs is not the one that was reviewed.
    if signature.read_bytes() != package.signature:
        raise RuntimeError(f"the signature file differs from the list's: {package.filename}")
    entries.append({**entry, "file": f"arch/packages/{package.filename}.sig"})
    return entries


def fetch_host_package(root: Path, lock: dict, entry: dict, *, fetch: bool = True) -> dict:
    name = f"host/{Path(entry['filename']).name}"
    return prepare_payload(root, lockfile.host_package_url(lock, entry), name, entry["sha256"], entry["size"],
                           fetch=fetch)


def fetch_arch(root: Path, lock: dict, repository: arch_repo.Repository, selection: list[arch_repo.Selection],
               *, fetch: bool = True) -> list[dict]:
    """Every file the Arch side of a build reads; returned as payload receipt entries.

    `selection` is the resolved list whose table (`packages.tsv`) the caller has written.
    """
    packages = [item.package for item in selection]
    keyring = keyring_row(repository, lock)
    if keyring.name not in {package.name for package in packages}:
        packages.append(keyring)
    entries = []
    for repository_name in lockfile.ARCH_REPOSITORIES:
        name = f"arch/{repository_name}.db"
        entries.append({"url": arch_url(lock, repository_name, f"{repository_name}.db"), "file": name,
                        "sha256": lock["arch_repositories"][repository_name]})
    with ThreadPoolExecutor(max_workers=FETCH_THREADS) as pool:
        for found in pool.map(lambda package: fetch_package(root, lock, package, fetch=fetch), packages):
            entries.extend(found)
    entries.append({"url": "", "file": "packages.tsv", "sha256": lockfile.sha256_file(root / "packages.tsv")})
    entries.extend(fetch_host_package(root, lock, entry, fetch=fetch) for entry in lock["host_packages"])
    return entries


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


def expected_files(root: Path, lock: dict, repository: arch_repo.Repository) -> set[str]:
    """The cache-relative files a complete input set holds, other than the graphics sources."""
    selection, _ = resolve_closures(repository)
    packages = [item.package for item in selection]
    keyring = keyring_row(repository, lock)
    if keyring.name not in {package.name for package in packages}:
        packages.append(keyring)
    names = {"packages.tsv", wayland_protocols_spec()[1], *ROOT_FILES}
    names |= {f"arch/{name}.db" for name in lockfile.ARCH_REPOSITORIES}
    for package in packages:
        names |= {f"arch/packages/{package.filename}", f"arch/packages/{package.filename}.sig"}
    names |= {f"host/{Path(entry['filename']).name}" for entry in lock["host_packages"]}
    return names


def verify_inputs(root: Path, lock: dict, policy: str) -> None:
    recorded = json.loads((root / "inputs.json").read_text())
    if any(recorded.get(key) != value for key, value in lock.items()):
        raise RuntimeError("prepared input identities differ from the current lock")
    if recorded.get("policy_sha256") != policy:
        raise RuntimeError("prepared input policy differs; run preparation with the current lock")
    payloads = recorded["payloads"]
    paths = {entry["file"]: payload_path(root, entry["file"]) for entry in payloads}
    # The lists decide which packages are required: they are read only once they match the lock.
    repository = fetch_lists(root, lock, fetch=False)
    if paths.keys() != expected_files(root, lock, repository) or len(paths) != len(payloads):
        raise RuntimeError("prepared payload receipt does not name the required files exactly once; run preparation")
    rows = {package.filename: package for package in repository.packages.values()}
    pinned = {f"arch/{name}.db": digest for name, digest in lock["arch_repositories"].items()}
    pinned |= {f"host/{Path(entry['filename']).name}": entry["sha256"] for entry in lock["host_packages"]}
    pinned[wayland_protocols_spec()[1]] = wayland_protocols_spec()[2]
    for entry in payloads:
        name, digest = entry["file"], entry["sha256"]
        if not is_sha256(digest):
            raise RuntimeError(f"prepared payload receipt lacks a SHA-256: {name}")
        expected = pinned.get(name)
        if name.startswith("arch/packages/"):
            filename = name.removeprefix("arch/packages/")
            package = rows.get(filename.removesuffix(".sig"))
            if package is None:
                raise RuntimeError(f"prepared payload is no package of the pinned lists: {name}")
            expected = lockfile.sha256_bytes(package.signature) if filename.endswith(".sig") else package.sha256
        if expected is not None and digest != expected:
            raise RuntimeError(f"prepared payload receipt differs from its pin: {name}")
        download(entry["url"], paths[name], expected or digest, fetch=False)
    # Each signature file is the bytes its list row records.
    for package in rows.values():
        signature = root / "arch/packages" / f"{package.filename}.sig"
        if signature.is_file() and signature.read_bytes() != package.signature:
            raise RuntimeError(f"the signature file differs from the list's: {package.filename}")
    for row in graphics_rows():
        fetch_graphics_source(row, root / "graphics-sources" / GRAPHICS_DIRECTORIES[row["component"]],
                              fetch=False)


def host_arguments(lock: dict) -> list[str]:
    """What the root builder is told of the Debian packages: `SHA256:NAME` of each package the lock pins.

    The builder unpacks exactly these files, never what else `host/` holds.
    """
    return [f"{entry['sha256']}:{Path(entry['filename']).name}" for entry in lock["host_packages"]]


def prune_host(root: Path, lock: dict) -> list[str]:
    """Remove from `host/` what the lock does not name: another version of a package, or a leftover.

    A cache outlives the Debian pin it was filled for. A directory that is no download's scratch is not
    removed: it is not something an earlier preparation left.
    """
    directory = root / "host"
    if directory.is_symlink():
        raise RuntimeError(f"refusing symlink input: {directory}")
    if not directory.is_dir():
        return []
    named = {Path(entry["filename"]).name for entry in lock["host_packages"]}
    removed = []
    for path in sorted(directory.iterdir()):
        if path.name in named:
            continue
        if path.is_dir() and not path.is_symlink():
            if not path.name.startswith(".download-"):
                raise RuntimeError(f"host/ holds a directory the lock does not name: {path.name}; remove it")
            shutil.rmtree(path)
        else:
            path.unlink()
        removed.append(f"host/{path.name}")
    return removed


def prepare_inputs(root: Path, lock: dict, policy: str, descriptor: int, *, fetch: bool = True) -> None:
    recorded = dict(lock)
    recorded["policy_sha256"] = policy
    # The lists, what they resolve to and the package table come before anything else is requested.
    repository = fetch_lists(root, lock, fetch=fetch)
    selection = write_package_list(root / "packages.tsv", repository, lock)
    recorded["payloads"] = [prepare_payload(root, *wayland_protocols_spec()[:3], fetch=fetch)]
    for name in prune_superseded(root):
        print(f"Removed superseded Steam input {name}", flush=True)
    recorded["graphics_sources"] = [
        fetch_graphics_source(row, root / "graphics-sources" / GRAPHICS_DIRECTORIES[row["component"]],
                              fetch=fetch)
        for row in graphics_rows()]
    for name in prune_host(root, lock):
        print(f"Removed Debian package the lock does not pin: {name}", flush=True)
    recorded["payloads"].extend(fetch_arch(root, lock, repository, selection, fetch=fetch))
    # The package files each root installs, as the pinned lists resolve them.
    _, base = resolve_closures(repository)
    (root / "base.pkgs").write_text("".join(
        f"{item.package.filename}\n" for item in selection if item.package.name in base))
    (root / "builder.pkgs").write_text("".join(f"{item.package.filename}\n" for item in selection))
    # Installed in a transaction of their own, so that the scriptlets of everything after them find systemd.
    first = arch_repo.closure(selection, lockfile.package_list("first"))
    if not first <= base:
        raise RuntimeError("packages/first.txt needs packages the base root does not hold")
    (root / "first.pkgs").write_text("".join(
        f"{item.package.filename}\n" for item in selection if item.package.name in first))
    environment = {**os.environ, "ARCH_VERIFY_TIME": str(lockfile.arch_verify_time(lock)),
                   "ARCH_MASTER_KEYS": " ".join(lock["arch_keyring"]["master_keys"])}
    # The root builder keeps the lock if this process exits before it does.
    subprocess.run(["bash", str(HERE / "prepare-base.sh"), str(root), policy, *host_arguments(lock)], check=True,
                   pass_fds=(descriptor,), env=environment)
    # Only roots whose digests prepare-base.sh recorded when it made them are receipted.
    sums = read_root_sums(root)
    for name in ROOT_FILES:
        recorded["payloads"].append(prepare_payload(root, f"prepared:arch-{lock['arch_snapshot']}", name, sums[name],
                                                     fetch=False))
    (root / "inputs.json").write_text(json.dumps(recorded, indent=2) + "\n")


def main(argv: list[str] | None = None) -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path)
    parser.add_argument("--verify", action="store_true")
    parser.add_argument("--no-fetch", action="store_true")
    parser.add_argument("--offline", action="store_true",
                        help="build the roots from a complete cache and fetch nothing")
    parser.add_argument("--validate-lock-only", action="store_true")
    parser.add_argument("--list-packages", type=Path, metavar="TSV",
                        help="fetch only the two pinned lists (none with --offline), write the exact package "
                             "list to TSV and stop")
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
    if args.root is None:
        parser.error("--root is required")
    root = args.root.resolve()
    if args.list_packages:
        # Only the lists: nothing else is fetched, so a wrong lock costs two small files.
        root.mkdir(parents=True, exist_ok=True)
        with cache_lock(root, exclusive=True):
            selection = write_package_list(args.list_packages.resolve(),
                                           fetch_lists(root, lock, fetch=not args.offline), lock)
        total = [sum(item.package.csize for item in selection), sum(item.package.isize for item in selection)]
        print(f"{len(selection)} packages, {total[0] / 2**20:.1f} MiB to download, "
              f"{total[1] / 2**20:.1f} MiB installed: {args.list_packages}")
        return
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
        prepare_inputs(root, lock, policy, descriptor, fetch=not args.offline)
    print(f"Prepared Steam x86-64 build inputs: {root}")


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, arch_repo.RepositoryError) as error:
        print(f"prepare-inputs.py: {error}", file=sys.stderr)
        raise SystemExit(1)
