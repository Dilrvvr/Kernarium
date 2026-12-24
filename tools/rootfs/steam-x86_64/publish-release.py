#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Publish a built Deckarium image as a release directory.

The input is the producer's output directory (`build.sh --output-dir`), which
holds one system image per compression variant, the receipt of the audit of each
sealed image and the inventories they share. The publisher checks that the build
consumed exactly the tracked inputs of this commit, hashes the chosen image once
as it stages it and holds that digest against the candidate's sums and the audit
receipt, composes `release-manifest.json` (a candidate, with the digest of every
payload and the packages whose licence is still pending review), and verifies
the result before it publishes the directory with one rename. Nothing here
accepts the release: that is the descriptor's change
(`accept-release.py --print-acceptance`), which refuses a release with a pending
licence.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import datetime
import hashlib
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import graphics_inputs  # noqa: E402
import rebuilt_packages  # noqa: E402
import image_release as release  # noqa: E402
from image_release import fail, release_inputs  # noqa: E402
import steam_inputs  # noqa: E402

COMMON_FILES = {
    "inventory/packages.tsv": "common/packages.tsv",
    "inventory/binaries.tsv": "common/binaries.tsv",
    "inventory/licences.tsv": "common/licences.tsv",
    release.licences.COPYRIGHTS: "common/copyrights.tar.gz",
    "inventory/provenance.json": "common/provenance.json",
}
# The two files the build host never runs: a change to either needs no new build,
# though it still moves the release's input trees.
PUBLISHER_SIDE = {f"{release.PRODUCER}/publish-release.py", f"{release.PRODUCER}/image_release.py"}


def read_json(path: Path, label: str) -> dict:
    if not path.is_file() or path.is_symlink():
        fail(f"{label} is missing or unsafe: {path}")
    return release.contract_checks.parse_json_object(path.read_bytes(), label, release.error)


def git_blob_sha256(repository: Path, relative: str) -> str:
    try:
        data = release_inputs.git(repository, "show", f"HEAD:{relative}")
    except release_inputs.InputError as failure:
        fail(str(failure))
    return hashlib.sha256(data).hexdigest()


def require_clean_inputs(repository: Path) -> list[str]:
    """The input paths, none of which differs from HEAD in the work tree."""
    try:
        paths = release_inputs.input_paths(repository / release.INPUT_LIST)
        status = release_inputs.git(
            repository, "status", "--porcelain=v1", "-z", "--untracked-files=all",
            "--", *paths, release.INPUT_LIST, release.DISK_POLICY, release.KERNEL_DESCRIPTOR,
        ).decode("utf-8", "replace")
    except release_inputs.InputError as failure:
        fail(str(failure))
    dirty = [entry[3:] for entry in status.split("\0") if len(entry) > 3]
    if dirty:
        fail("the release's inputs have uncommitted changes: " + ", ".join(sorted(dirty)[:10]))
    return paths


def tracked_inputs(repository: Path) -> dict[str, str]:
    """`git ls-tree`'s "MODE BLOB-ID" for every file below an `input` row of this commit, by path."""
    try:
        paths = release_inputs.input_paths(repository / release.INPUT_LIST)
        listing = release_inputs.git(repository, "ls-tree", "-r", "-z", "HEAD", "--", *paths).decode("utf-8")
    except release_inputs.InputError as failure:
        fail(str(failure))
    tracked = {}
    for entry in listing.split("\0"):
        if entry:
            meta, _, path = entry.partition("\t")
            mode, _, blob = meta.split(" ")
            tracked[path] = f"{mode} {blob}"
    return tracked


def check_build_inputs(provenance: dict, repository: Path) -> None:
    """The build consumed exactly the input files this commit has: none added, removed or changed."""
    consumed = provenance.get("build_inputs")
    if not isinstance(consumed, dict) or not consumed:
        fail("the provenance records no build inputs")
    # The two files the build host never runs do not make a build stale.
    consumed = {path: entry for path, entry in consumed.items() if path not in PUBLISHER_SIDE}
    tracked = {path: entry for path, entry in tracked_inputs(repository).items() if path not in PUBLISHER_SIDE}
    added = sorted(set(tracked) - set(consumed))
    removed = sorted(set(consumed) - set(tracked))
    changed = sorted(path for path in set(consumed) & set(tracked) if consumed[path] != tracked[path])
    if added or removed or changed:
        details = [f"{label} {', '.join(paths[:5])}" for label, paths in
                   (("added since the build:", added), ("removed since the build:", removed),
                    ("changed since the build:", changed)) if paths]
        fail("the image was built from other inputs than this commit has: build it again (" + "; ".join(details) + ")")


def check_provenance(provenance: dict, repository: Path) -> None:
    """The build ran from this commit's lock and input files, and its graphics runtime from the pinned sources."""
    lock = json.loads((repository / release.LOCK).read_text(encoding="utf-8"))
    for key, value in lock.items():
        if provenance.get(key) != value:
            fail(f"the image was built from another lock: {key} differs from {release.LOCK}")
    check_build_inputs(provenance, repository)
    release.check_graphics_records(provenance, repository)
    try:
        graphics_inputs.check_provenance(provenance)
    except graphics_inputs.BindingError as failure:
        fail(str(failure))
    built = provenance.get("graphics_sources")
    if not isinstance(built, list):
        fail("the provenance records no graphics sources")
    for key, _ in release.GRAPHICS_RECORDS:
        pins = steam_inputs.graphics_identity_errors(provenance[key], built, vulkan=repository / "tools/rootfs/vulkan")
        if pins:
            fail("the guest graphics runtime was not built from the pinned sources: " + "; ".join(pins[:3]))
    table = repository / release.PRODUCER / "metadata/rebuilt-packages.tsv"
    if table.is_file():
        try:
            errors = rebuilt_packages.record_errors(provenance.get(rebuilt_packages.PROVENANCE_KEY),
                                                    rebuilt_packages.read_table(table),
                                                    rebuilt_packages.table_digest(table))
        except (OSError, ValueError, RuntimeError) as error:
            fail(f"cannot read the image's package table: {error}")
        if errors:
            fail("the image's own packages do not hold for this commit's table: " + "; ".join(errors[:3]))
    if any(key.startswith("steam_installer") for key in provenance):
        fail("current provenance records a bundled installer")


def check_candidate_sums(candidate: Path, staged: str) -> dict[str, str]:
    """The producer's own SHA256SUMS agrees with every file it lists, and lists them all.

    The file named `staged` is hashed once, as it is copied, and not here; the sums are returned.
    """
    sums = candidate / "SHA256SUMS"
    if not sums.is_file() or sums.is_symlink():
        fail("the candidate has no SHA256SUMS")
    listed: dict[str, str] = {}
    for line in sums.read_text(encoding="utf-8").splitlines():
        digest, _, name = line.partition("  ")
        if len(digest) != 64 or not name.startswith("./"):
            fail(f"the candidate's SHA256SUMS has a malformed line: {line!r}")
        listed[name[2:]] = digest
    actual = sorted(path.relative_to(candidate).as_posix() for path in candidate.rglob("*")
                    if path.is_file() and path.name != "SHA256SUMS")
    if sorted(listed) != actual:
        fail("the candidate's SHA256SUMS does not list exactly the candidate's files")
    for name, digest in sorted(listed.items()):
        if name != staged and release.sha256_file(candidate / name) != digest:
            fail(f"the candidate's {name} differs from its SHA256SUMS")
    if staged not in listed:
        fail(f"the candidate's SHA256SUMS does not list {staged}")
    return listed


def copy_regular(source: Path, destination: Path) -> None:
    if not source.is_file() or source.is_symlink():
        fail(f"a published payload is missing or unsafe: {source}")
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, destination, follow_symlinks=False)
    destination.chmod(0o644)


def copy_hashing(source: Path, destination: Path) -> tuple[str, int]:
    """Copy a regular file and return the digest and size of the bytes that were written."""
    if not source.is_file() or source.is_symlink():
        fail(f"a published payload is missing or unsafe: {source}")
    destination.parent.mkdir(parents=True, exist_ok=True)
    digest, size = hashlib.sha256(), 0
    with source.open("rb") as reader, destination.open("wb") as writer:
        while block := reader.read(1 << 20):
            digest.update(block)
            writer.write(block)
            size += len(block)
    destination.chmod(0o644)
    return digest.hexdigest(), size


def check_audit_receipt(candidate: Path, variant: str, image_sha256: str, image_size: int,
                        repository: Path) -> Path:
    """The candidate's audit of the sealed image names this image, this commit's audit script and lock."""
    path = candidate / "variants" / variant / "audit.json"
    receipt = read_json(path, "the sealed image's audit receipt")
    release.parse_audit(receipt)
    if receipt["image"] != {"sha256": image_sha256, "size": image_size}:
        fail("the audit receipt names another image than the one being published: "
             "the sealed file was not the one audited")
    if receipt["audit"]["script_sha256"] != git_blob_sha256(repository, f"{release.PRODUCER}/verify-image.py"):
        fail("the image was audited by another audit script than this commit's: build it again")
    if receipt["audit"]["lock_sha256"] != git_blob_sha256(repository, release.LOCK):
        fail("the image was audited against another lock than this commit's: build it again")
    if receipt["inventory"]["sha256"] != release.sha256_file(candidate / "common/binaries.tsv"):
        fail("the audit receipt names another binary inventory than the candidate's")
    return path


def payload_record(path: Path, role: str, file_format: str, relative: str, digest: str | None = None) -> dict:
    return {"path": relative, "role": role, "format": file_format, "size": path.stat().st_size,
            "sha256": digest or release.sha256_file(path)}


def compose(system: dict, variant: str, release_id: str, repository: Path, outer_revision: str,
            provenance: dict, builder: dict, tracked: dict, published_at: str,
            pending: list[str]) -> dict:
    level, cluster = release.VARIANTS[variant]
    lock = json.loads((repository / release.LOCK).read_text(encoding="utf-8"))
    graphics = provenance["vulkan_runtime"]["mesa"]
    options = [
        "pinned Arch Linux Archive snapshot",
        "guest graphics runtime built from the pinned sources",
        "client downloaded onto the data disk at first start",
        f"zstd level {level}, {cluster}-byte clusters",
    ]
    return {
        "schema_version": release.SCHEMA_VERSION,
        "pending_licences": pending,
        "release_id": release_id,
        "directory_name": release.DIRECTORY_PREFIX + release_id,
        "product_family": release.PRODUCT_FAMILY,
        "acceptance": "candidate",
        "published_at_utc": published_at,
        "kernel": {
            "slice": "x86_64", "family": "mainline-6.18", "page_size": 4096, **tracked["kernel"],
        },
        "image": {
            "compression": {"algorithm": "zstd", "level": level, "cluster_bytes": cluster,
                            "variant": variant},
            "data_layout": tracked["image"]["data_layout"],
            "system": system,
        },
        "source": {
            "arch_snapshot": lock["arch_snapshot"],
            "lock_sha256": tracked["source"]["lock_sha256"],
            "guest_graphics": {
                "sources_sha256": lock["guest_graphics_sources_sha256"],
                "mesa_release": graphics["release"],
                "mesa_patched_tree": graphics["patched_tree"],
                "receipt_sha256": provenance["vulkan_runtime_receipt_sha256"],
            },
        },
        "outer": {"revision": outer_revision, "dirty": False, **tracked["outer"]},
        "producer": {
            "entry_point": f"{release.PRODUCER}/build.sh",
            "builder": builder,
            "options": options,
        },
        "inventory": [],
    }


def publish(candidate: Path, variant: str, release_id: str, release_root: Path,
            repository: Path, *, kernel_descriptor: Path | None = None) -> Path:
    if variant not in release.VARIANTS:
        fail(f"unknown compression variant {variant!r}; the variants are {sorted(release.VARIANTS)}")
    if release.RELEASE_ID_RE.fullmatch(release_id) is None:
        fail("release ID must be lowercase letters, digits, dots, dashes and underscores")
    for label, path in (("candidate", candidate), ("release root", release_root)):
        if not path.is_absolute() or any(part in (".", "..") for part in path.parts):
            fail(f"{label} must be a normalized absolute path")
    if not candidate.is_dir() or candidate.is_symlink():
        fail("candidate must be a real directory")
    require_clean_inputs(repository)
    outer_revision = release_inputs.git(repository, "rev-parse", "HEAD").decode().strip()
    tracked = release.tracked_identity(repository, kernel_descriptor=kernel_descriptor)

    image_name = f"variants/{variant}/system.erofs"
    sums = check_candidate_sums(candidate, image_name)
    candidate_manifest = release.require_exact_keys(
        read_json(candidate / release.licences.CANDIDATE_MANIFEST, "the candidate manifest"),
        {"pending_licences"}, "candidate manifest")
    # The candidate lists the packages whose licence awaits review; the release carries them as pending and
    # verification checks the list against the licence inventory's rows.
    pending = release.pending_licences(candidate_manifest["pending_licences"], schema=release.SCHEMA_VERSION)
    provenance = read_json(candidate / "common/provenance.json", "the candidate's provenance")
    builder = read_json(candidate / "common/builder.json", "the candidate's builder record")
    check_provenance(provenance, repository)

    directory_name = release.DIRECTORY_PREFIX + release_id
    destination = release_root / directory_name
    if destination.exists() or destination.is_symlink():
        fail(f"release already exists: {destination}")
    release_root.mkdir(parents=True, exist_ok=True)
    published_at = datetime.datetime.now(datetime.timezone.utc).replace(
        microsecond=0).isoformat().replace("+00:00", "Z")
    temporary_parent = Path(tempfile.mkdtemp(prefix=f".{directory_name}.", dir=release_root))
    staging = temporary_parent / directory_name
    staging.mkdir()
    try:
        # The image is hashed once, as it is copied; that digest is the candidate's sum, the audit's
        # image and the manifest's, or nothing is published.
        image_sha256, image_size = copy_hashing(candidate / image_name, staging / "guest/system.erofs")
        if sums[image_name] != image_sha256:
            fail("the candidate's system image differs from its SHA256SUMS")
        receipt = check_audit_receipt(candidate, variant, image_sha256, image_size, repository)
        copy_regular(repository / release.DISK_POLICY, staging / "guest/disk-policy.json")
        for published, source in COMMON_FILES.items():
            copy_regular(candidate / source, staging / published)
        copy_regular(receipt, staging / "inventory/image-audit.json")
        manifest = compose({"sha256": image_sha256, "size": image_size}, variant, release_id, repository,
                           outer_revision, provenance, builder, tracked, published_at, pending)
        for relative, (role, file_format) in sorted(release.PAYLOADS.items()):
            manifest["inventory"].append(payload_record(
                staging / relative, role, file_format, relative,
                image_sha256 if relative == "guest/system.erofs" else None))
        (staging / release.MANIFEST).write_text(
            json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        release.verify_release(staging, repository, kernel_descriptor=kernel_descriptor)
        os.replace(staging, destination)
        temporary_parent.rmdir()
    except BaseException:
        shutil.rmtree(temporary_parent, ignore_errors=True)
        raise
    return destination


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--candidate", required=True, type=Path,
                        help="the producer's output directory")
    parser.add_argument("--variant", required=True, choices=sorted(release.VARIANTS))
    parser.add_argument("--release-id", required=True)
    parser.add_argument("--release-root", type=Path,
                        help="where the release directory is created "
                             "(default: <repository>/.build/deckarium/candidates)")
    parser.add_argument("--repository", type=Path, default=release.REPOSITORY,
                        help="the Git work tree the image was built from (default: this one)")
    parser.add_argument("--kernel-descriptor", type=Path, help="descriptor of the x86-64 kernel candidate")
    arguments = parser.parse_args(argv)
    repository = arguments.repository.resolve()
    release_root = arguments.release_root or repository / ".build/deckarium/candidates"
    destination = publish(arguments.candidate.resolve(), arguments.variant, arguments.release_id,
                          release_root, repository, kernel_descriptor=arguments.kernel_descriptor)
    print(f"published Deckarium image release: {destination}")
    pending = release.load_manifest(destination)["pending_licences"]
    if pending:
        print(f"{len(pending)} package licence{'s' if len(pending) != 1 else ''} pending review "
              "(the manifest names them): accepting this release needs none")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
