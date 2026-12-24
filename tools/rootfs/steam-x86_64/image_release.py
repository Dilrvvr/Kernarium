#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The Deckarium image release: its manifest, descriptor and verifier.

A release is a directory: `release-manifest.json` and the files it declares,
the system image, the disk policy, the inventories and the receipt of the audit
of the sealed image. The manifest records a candidate and the digest of every
payload. The accepted descriptor (`metadata/accepted-release.env`) names the one
release a build of the application may carry, by the digests of its manifest, its
image and the Git object IDs of the paths that
decide them: committing it is the acceptance. Publishing, accepting, staging and
the archive check all read a release through this module.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import ast
import datetime
import hashlib
import importlib.util
import json
import os
from pathlib import Path, PurePosixPath
import re
import stat
import subprocess
import sys
import tarfile

HERE = Path(__file__).resolve().parent
REPOSITORY = HERE.parents[2] if len(HERE.parents) > 2 else HERE
for _tools in (HERE, REPOSITORY / "kernel/common/artifacts", REPOSITORY / "android/lineage-24/tools"):
    if str(_tools) not in sys.path:
        sys.path.insert(0, str(_tools))
import android_image  # noqa: E402
import contract_checks  # noqa: E402
import graphics_inputs  # noqa: E402
import release_inputs  # noqa: E402

_licence_spec = importlib.util.spec_from_file_location("deckarium_licences", HERE / "licences.py")
assert _licence_spec and _licence_spec.loader
licences = importlib.util.module_from_spec(_licence_spec)
# The module defines dataclasses, which look their module up by name while they are made.
sys.modules[_licence_spec.name] = licences
_licence_spec.loader.exec_module(licences)

_CHECKS = contract_checks.ContractChecks("Deckarium image release")
error = _CHECKS.error
fail = _CHECKS.fail
require_exact_keys = _CHECKS.require_exact_keys
require_string = _CHECKS.require_string
require_integer = _CHECKS.require_integer
require_hex = _CHECKS.require_hex
safe_relative = _CHECKS.safe_relative
parse_assignments = contract_checks.parse_assignments

PRODUCER = "tools/rootfs/steam-x86_64"
METADATA = f"{PRODUCER}/metadata"
DESCRIPTOR = f"{METADATA}/accepted-release.env"
INPUT_LIST = f"{METADATA}/input-paths.tsv"
DISK_POLICY = f"{METADATA}/disk-policy.json"
LOCK = f"{PRODUCER}/sources.json"
KERNEL_DESCRIPTOR = "kernel/mainline-6.18/slices/x86_64/artifacts/accepted-4k.env"
# The sealer of the guest graphics runtimes writes the cross file of the i386 one.
SEALER = "tools/rootfs/vulkan/seal-in-vm.py"
# The image's graphics runtimes: the provenance's field and the architecture whose record it holds.
GRAPHICS_RECORDS = (("vulkan_runtime", "amd64"), ("vulkan_runtime_i386", "i386"))
# Schemas 3 to 5 describe the Debian 13 image, schema 6 the Arch Linux image. Schema 3 carries Valve's
# installer, schema 4 its licence row; from schema 5 the image carries neither.
LEGACY_SCHEMA_VERSION = 3
LICENCE_ARCHIVE_SCHEMA = 4
NO_INSTALLER_SCHEMA = 5
ARCH_SCHEMA = 6
SCHEMA_VERSION = ARCH_SCHEMA
SUPPORTED_SCHEMAS = (LEGACY_SCHEMA_VERSION, LICENCE_ARCHIVE_SCHEMA, NO_INSTALLER_SCHEMA, ARCH_SCHEMA)
PRODUCT_FAMILY = "deckarium-arch-x86_64-4k"
DIRECTORY_PREFIX = "deckarium-arch-x86_64-4k-"
LEGACY_PRODUCT_FAMILY = "deckarium-debian13-x86_64-4k"
LEGACY_DIRECTORY_PREFIX = "deckarium-debian13-x86_64-4k-"
FAMILY_NAMES = {PRODUCT_FAMILY: "Arch Linux", LEGACY_PRODUCT_FAMILY: "Debian 13"}
MANIFEST = "release-manifest.json"
RELEASE_ID_RE = re.compile(r"^[a-z0-9][a-z0-9._-]{0,63}$")
MAX_MANIFEST = 1 << 20
VARIANTS = {
    "zstd3-1m": (3, 1 << 20),
    "zstd15-64k": (15, 1 << 16),
    "zstd15-16k": (15, 1 << 14),
}
LABELS = {"guest/system.erofs": "uml-steam-x86"}
LEGACY_PAYLOADS = {
    "guest/system.erofs": ("system-image", "erofs"),
    "guest/disk-policy.json": ("disk-policy", "json"),
    "inventory/packages.tsv": ("package-inventory", "tsv"),
    "inventory/binaries.tsv": ("binary-inventory", "tsv"),
    "inventory/licences.tsv": ("licence-inventory", "tsv"),
    "inventory/provenance.json": ("provenance", "json"),
    "inventory/image-audit.json": ("image-audit", "json"),
}
PAYLOADS = {**LEGACY_PAYLOADS, licences.COPYRIGHTS: ("copyright-notices", "tar.gz")}
IMAGES = ("guest/system.erofs",)
# What an application carries of a release: the manifest, the image, the disk
# policy the host reads, and the licence inventory its acknowledgements list.
STAGED_FILES = (MANIFEST, *IMAGES, "guest/disk-policy.json", "inventory/licences.tsv")

LEGACY_TOP_LEVEL_KEYS = {
    "schema_version", "release_id", "directory_name", "product_family", "acceptance",
    "published_at_utc", "kernel", "image", "installer", "source", "outer", "producer", "inventory",
}
# Schemas 5 and 6.
TOP_LEVEL_KEYS = (LEGACY_TOP_LEVEL_KEYS - {"installer"}) | {"pending_licences"}
KERNEL_KEYS = {"slice", "family", "release_id", "release", "page_size", "abi_version",
               "abi_fingerprint", "final_tree"}
IMAGE_KEYS = {"compression", "data_layout", "system"}
COMPRESSION_KEYS = {"algorithm", "level", "cluster_bytes", "variant"}
FILE_KEYS = {"sha256", "size"}
INSTALLER_KEYS = {"manifest", "manifest_version", "package", "package_sha256", "member", "member_size",
                  "member_sha256"}
SOURCE_KEYS = {"arch_snapshot", "lock_sha256", "guest_graphics"}
LEGACY_SOURCE_KEYS = {"debian_snapshot", "debian_security_snapshot", "lock_sha256", "guest_graphics"}
GRAPHICS_KEYS = {"sources_sha256", "mesa_release", "mesa_patched_tree", "receipt_sha256"}
OUTER_KEYS = {"revision", "dirty", "input_trees"}
PRODUCER_KEYS = {"entry_point", "builder", "options"}
BUILDER_KEYS = {"os", "architecture", "mkfs_erofs", "pacman"}
LEGACY_BUILDER_KEYS = {"os", "architecture", "mkfs_erofs", "mmdebstrap"}
# A package name as the Arch repositories spell it: the pending licences name packages.
PACKAGE_NAME_RE = re.compile(r"[a-z0-9@_+][a-z0-9@._+-]*")
ARCH_SNAPSHOT_RE = re.compile(r"([0-9]{4})/([0-9]{2})/([0-9]{2})")
INVENTORY_KEYS = {"path", "role", "format", "size", "sha256"}
AUDIT_KEYS = {"schema", "image", "audit", "inventory", "extractor"}
AUDIT_IMAGE_KEYS = {"sha256", "size"}
AUDIT_SCRIPT_KEYS = {"script_sha256", "lock_sha256"}
AUDIT_INVENTORY_KEYS = {"sha256", "binaries"}
LEGACY_AUDIT_SCHEMA = 1
AUDIT_SCHEMA = 2
MINIMUM_INODES = 1000
# The image's own superblock must account for the whole file: a header alone is no image.
EROFS_BLOCKS_OFFSET = 1024 + 36
EROFS_INODES_OFFSET = 1024 + 16
EROFS_META_BLKADDR_OFFSET = 1024 + 40
# An inode is at least 32 bytes (the compact form) and the inode table lies inside the file.
EROFS_INODE_BYTES = 32

PREFIX = "DECKARIUM_IMAGE_ACCEPTED_"
ACCEPTANCE_FIELDS = (
    ("SCHEMA", True), ("RELEASE_ID", False), ("DIRECTORY_NAME", False), ("PRODUCT_FAMILY", False),
    ("MANIFEST_SHA256", False), ("SYSTEM_SHA256", False), ("DATA_LAYOUT", True),
    ("KERNEL_RELEASE_ID", False), ("KERNEL_FINAL_TREE", False), ("OUTER_REVISION", False),
    ("PAGE_SIZE", True), ("INPUT_TREES", False),
)
ACCEPTANCE_KEYS = {PREFIX + key for key, _ in ACCEPTANCE_FIELDS}


def sha256_file(path: Path) -> str:
    return contract_checks.sha256_path(path)


def read_manifest_bytes(path: Path) -> bytes:
    if not path.is_file() or path.is_symlink():
        fail(f"{path.name} is missing or unsafe")
    data = path.read_bytes()
    if len(data) > MAX_MANIFEST:
        fail(f"{path.name} is larger than {MAX_MANIFEST} bytes")
    return data


class Manifest(dict):
    """A validated release manifest and the SHA-256 of the exact bytes it was parsed from.

    The file is read once: the descriptor binds this digest, so it is the digest of the
    manifest that was checked, not of whatever the path holds when it is read again.
    """

    sha256: str


def load_manifest(release_root: Path) -> Manifest:
    data = read_manifest_bytes(release_root / MANIFEST)
    manifest = Manifest(validate_manifest(contract_checks.parse_json_object(data, "the release manifest", error)))
    manifest.sha256 = hashlib.sha256(data).hexdigest()
    return manifest


def file_record(value: object, label: str) -> None:
    record = require_exact_keys(value, FILE_KEYS, label)
    require_hex(record["sha256"], 64, f"{label} SHA-256")
    require_integer(record["size"], f"{label} size", minimum=1)


def product_family(schema: int) -> str:
    return PRODUCT_FAMILY if schema >= ARCH_SCHEMA else LEGACY_PRODUCT_FAMILY


def directory_prefix(schema: int) -> str:
    return DIRECTORY_PREFIX if schema >= ARCH_SCHEMA else LEGACY_DIRECTORY_PREFIX


def top_level_keys(schema: int) -> set[str]:
    keys = TOP_LEVEL_KEYS if schema >= NO_INSTALLER_SCHEMA else LEGACY_TOP_LEVEL_KEYS
    return keys | {"pending_licences"} if schema == LICENCE_ARCHIVE_SCHEMA else keys


def source_keys(schema: int) -> set[str]:
    return SOURCE_KEYS if schema >= ARCH_SCHEMA else LEGACY_SOURCE_KEYS


def builder_keys(schema: int) -> set[str]:
    return BUILDER_KEYS if schema >= ARCH_SCHEMA else LEGACY_BUILDER_KEYS


def pending_licences(value: object, *, schema: int = SCHEMA_VERSION) -> list[str]:
    """The licences a manifest lists as pending review, checked for their shape.

    Schema 6 lists the packages whose licence is not yet reviewed, sorted and without repeats; schemas 4
    and 5 keep their fixed lists: the installer row, or nothing.
    """
    if schema >= ARCH_SCHEMA:
        valid = (isinstance(value, list)
                 and all(isinstance(name, str) and PACKAGE_NAME_RE.fullmatch(name) for name in value)
                 and value == sorted(set(value)))
    else:
        valid = value == [] or (schema == LICENCE_ARCHIVE_SCHEMA and value == [licences.INSTALLER_ROW])
    if not valid:
        fail("invalid pending_licences in manifest")
    return value


def require_no_pending_licences(manifest: dict, *, candidate: bool = False) -> None:
    """An accepted release, and what an application carries of one, has no pending licence.

    A candidate of the current schema may still list packages whose licence awaits review: the candidate's own
    checks pass `candidate=True`. Earlier schemas never admit a candidate with a pending licence.
    """
    schema = manifest.get("schema_version")
    pending = pending_licences(manifest.get("pending_licences", []),
                               schema=schema if isinstance(schema, int) else SCHEMA_VERSION)
    if pending and not (candidate and schema == ARCH_SCHEMA):
        fail(f"pending licence: {', '.join(pending)}")


def validate_manifest(value: object) -> dict:
    schema = value.get("schema_version") if isinstance(value, dict) else None
    if type(schema) is not int or schema not in SUPPORTED_SCHEMAS:
        fail("release manifest schema version is unsupported")
    manifest = require_exact_keys(value, top_level_keys(schema), "release manifest")
    if schema >= LICENCE_ARCHIVE_SCHEMA:
        pending_licences(manifest["pending_licences"], schema=schema)
    release_id = require_string(manifest["release_id"], "release ID")
    if RELEASE_ID_RE.fullmatch(release_id) is None:
        fail("release ID has an unsafe format")
    if manifest["directory_name"] != directory_prefix(schema) + release_id:
        fail("release directory name does not match the release ID")
    if manifest["product_family"] != product_family(schema):
        fail(f"release product family is not the Deckarium {FAMILY_NAMES[product_family(schema)]} "
             "x86-64 4 KiB image")
    if manifest["acceptance"] != "candidate":
        fail("the manifest records a candidate; only the committed descriptor accepts a release")
    require_string(manifest["published_at_utc"], "publication timestamp")

    kernel = require_exact_keys(manifest["kernel"], KERNEL_KEYS, "kernel")
    if kernel["slice"] != "x86_64" or kernel["family"] != "mainline-6.18":
        fail("kernel is not the mainline-6.18 x86_64 slice")
    for key in ("release_id", "release"):
        require_string(kernel[key], f"kernel.{key}")
    require_hex(kernel["final_tree"], 40, "kernel final tree")
    if require_integer(kernel["page_size"], "kernel page size") != 4096:
        fail("kernel page size is not 4096")
    require_integer(kernel["abi_version"], "kernel ABI version", minimum=1)
    if re.fullmatch(r"0x[0-9a-f]{16}", require_string(kernel["abi_fingerprint"], "ABI fingerprint")) is None:
        fail("kernel ABI fingerprint has an unsafe format")

    image = require_exact_keys(manifest["image"], IMAGE_KEYS, "image")
    compression = require_exact_keys(image["compression"], COMPRESSION_KEYS, "image.compression")
    variant = compression["variant"]
    if variant not in VARIANTS or compression["algorithm"] != "zstd":
        fail("image compression is not one of the produced variants")
    if (compression["level"], compression["cluster_bytes"]) != VARIANTS[variant]:
        fail("image compression parameters differ from the variant's")
    require_integer(image["data_layout"], "data layout", minimum=1)
    file_record(image["system"], "image.system")

    if schema < NO_INSTALLER_SCHEMA:
        installer = require_exact_keys(manifest["installer"], INSTALLER_KEYS, "installer")
        for key in ("manifest", "manifest_version", "package"):
            require_string(installer[key], f"installer.{key}")
        if installer["member"] != "steamrt64/steam":
            fail("installer is not Valve's native client binary")
        require_integer(installer["member_size"], "installer size", minimum=1)
        for key in ("package_sha256", "member_sha256"):
            require_hex(installer[key], 64, f"installer.{key}")

    source = require_exact_keys(manifest["source"], source_keys(schema), "source")
    if schema == ARCH_SCHEMA:
        require_arch_snapshot(source["arch_snapshot"])
    else:
        for key in ("debian_snapshot", "debian_security_snapshot"):
            if re.fullmatch(r"[0-9]{8}T[0-9]{6}Z", require_string(source[key], f"source.{key}")) is None:
                fail(f"source.{key} is not a snapshot timestamp")
    require_hex(source["lock_sha256"], 64, "source lock SHA-256")
    graphics = require_exact_keys(source["guest_graphics"], GRAPHICS_KEYS, "source.guest_graphics")
    require_hex(graphics["sources_sha256"], 64, "graphics sources SHA-256")
    require_hex(graphics["receipt_sha256"], 64, "graphics receipt SHA-256")
    require_hex(graphics["mesa_patched_tree"], 40, "Mesa patched tree")
    require_string(graphics["mesa_release"], "Mesa release")

    outer = require_exact_keys(manifest["outer"], OUTER_KEYS, "outer")
    require_hex(outer["revision"], 40, "outer revision")
    if outer["dirty"] is not False:
        fail("accepted release records a dirty outer project")
    validate_input_trees(outer["input_trees"])

    producer = require_exact_keys(manifest["producer"], PRODUCER_KEYS, "producer")
    if producer["entry_point"] != f"{PRODUCER}/build.sh":
        fail("release records an unexpected producer entry point")
    builder = require_exact_keys(producer["builder"], builder_keys(schema), "producer.builder")
    for key in builder_keys(schema):
        text = require_string(builder[key], f"producer.builder.{key}")
        if re.search(r"(^|[ (])/[^ )]+", text):
            fail(f"producer.builder.{key} stores an absolute filesystem path")
    if builder["architecture"] != "x86_64":
        fail("release was not produced on an x86_64 builder")
    options = producer["options"]
    if not isinstance(options, list) or not all(isinstance(option, str) and option for option in options):
        fail("producer options must be a list of strings")

    inventory = manifest["inventory"]
    if not isinstance(inventory, list):
        fail("release inventory must be an array")
    seen: list[str] = []
    payloads = PAYLOADS if schema >= LICENCE_ARCHIVE_SCHEMA else LEGACY_PAYLOADS
    for index, raw in enumerate(inventory):
        entry = require_exact_keys(raw, INVENTORY_KEYS, f"inventory entry {index}")
        path = safe_relative(entry["path"], f"inventory entry {index} path")
        if path not in payloads:
            fail(f"undeclared release payload: {path}")
        if (entry["role"], entry["format"]) != payloads[path]:
            fail(f"inventory role or format differs for {path}")
        require_integer(entry["size"], f"inventory size for {path}", minimum=1)
        require_hex(entry["sha256"], 64, f"inventory SHA-256 for {path}")
        seen.append(path)
    if seen != sorted(payloads):
        fail("release inventory differs from its fixed contract")
    return manifest


def require_arch_snapshot(value: object) -> None:
    """An Arch Linux Archive day, `YYYY/MM/DD`, that exists."""
    text = require_string(value, "source.arch_snapshot")
    found = ARCH_SNAPSHOT_RE.fullmatch(text)
    try:
        if found is None:
            raise ValueError(text)
        datetime.date(*map(int, found.groups()))
    except ValueError:
        fail("source.arch_snapshot is not a snapshot date")


def validate_input_trees(trees: object) -> None:
    if not isinstance(trees, dict) or not trees:
        fail("outer.input_trees must be a nonempty object")
    for path, object_id in trees.items():
        if (not isinstance(path, str) or not release_inputs.normalized(path)
                or not isinstance(object_id, str) or release_inputs.OBJECT_ID_RE.fullmatch(object_id) is None):
            fail(f"outer.input_trees has a malformed entry: {path!r}")


# ------------------------------------------------------------ tracked tree --


def tracked_identity(repository: Path, *, kernel_descriptor: Path | None = None) -> dict[str, dict]:
    """The manifest fields the tracked tree determines (the publisher adds the rest)."""
    try:
        trees = release_inputs.object_ids(
            repository, release_inputs.input_paths(repository / INPUT_LIST))
    except release_inputs.InputError as failure:
        fail(f"cannot record the release input trees: {failure}")
    policy = json.loads((repository / DISK_POLICY).read_text(encoding="utf-8"))
    kernel = parse_assignments(kernel_descriptor or repository / KERNEL_DESCRIPTOR, error)

    def kernel_field(name: str) -> str:
        key = f"UML_KERNEL_ARTIFACT_{name}"
        if key not in kernel:
            fail(f"the kernel descriptor is missing {key}")
        return kernel[key]

    if kernel_descriptor is not None:
        if (kernel_field("FAMILY"), kernel_field("SLICE"), kernel_field("PAGE_SIZE")) != (
                "mainline-6.18", "x86_64", "4096"):
            fail("the kernel candidate descriptor must describe the mainline x86_64 4 KiB slice")
    return {
        "image": {"data_layout": policy["data_layout"]},
        "source": {"lock_sha256": sha256_file(repository / LOCK)},
        "kernel": {
            "release_id": kernel_field("RELEASE_ID"),
            "release": kernel_field("RELEASE"),
            "final_tree": kernel_field("FINAL_TREE"),
            "abi_version": int(kernel_field("ABI_VERSION")),
            "abi_fingerprint": kernel_field("ABI_FINGERPRINT"),
        },
        "outer": {"input_trees": trees},
    }


def verify_tracked_identity(manifest: dict, repository: Path, release_root: Path | None = None, *,
                            kernel_descriptor: Path | None = None) -> None:
    # The tracked tree builds the current schema only; an earlier release is read against its descriptor.
    require_current_schema(manifest)
    for section, expected in tracked_identity(repository, kernel_descriptor=kernel_descriptor).items():
        for key, value in expected.items():
            if manifest[section][key] != value:
                fail(f"release {section} identity differs from tracked {key}")
    # The snapshot is the lock's.
    lock = json.loads((repository / LOCK).read_text(encoding="utf-8"))
    if manifest["source"]["arch_snapshot"] != lock["arch_snapshot"]:
        fail("release source differs from the lock: arch_snapshot")
    if manifest["source"]["guest_graphics"]["sources_sha256"] != lock["guest_graphics_sources_sha256"]:
        fail("release graphics sources differ from the lock")
    if release_root is not None and (
            (release_root / "guest/disk-policy.json").read_bytes() != (repository / DISK_POLICY).read_bytes()):
        fail("the released disk policy is not the tracked disk policy")


# -------------------------------------------------------------- acceptance --


def acceptance_values(manifest: dict, manifest_sha256: str) -> dict[str, str]:
    """The descriptor's values: `manifest_sha256` is the digest of the manifest file, which binds every field."""
    require_no_pending_licences(manifest)
    fields = {
        "SCHEMA": str(manifest["schema_version"]),
        "RELEASE_ID": manifest["release_id"],
        "DIRECTORY_NAME": manifest["directory_name"],
        "PRODUCT_FAMILY": manifest["product_family"],
        "MANIFEST_SHA256": manifest_sha256,
        "SYSTEM_SHA256": manifest["image"]["system"]["sha256"],
        "DATA_LAYOUT": str(manifest["image"]["data_layout"]),
        "KERNEL_RELEASE_ID": manifest["kernel"]["release_id"],
        "KERNEL_FINAL_TREE": manifest["kernel"]["final_tree"],
        "OUTER_REVISION": manifest["outer"]["revision"],
        "PAGE_SIZE": str(manifest["kernel"]["page_size"]),
        "INPUT_TREES": release_inputs.render_trees(manifest["outer"]["input_trees"]),
    }
    if manifest["schema_version"] < NO_INSTALLER_SCHEMA:
        fields["INSTALLER_SHA256"] = manifest["installer"]["member_sha256"]
    return {PREFIX + key: value for key, value in fields.items()}


def render_acceptance(manifest: dict, manifest_sha256: str) -> str:
    """The accepted-release.env text that selects a release."""
    require_current_schema(manifest)
    values = acceptance_values(manifest, manifest_sha256)
    lines = ["# SPDX-License-Identifier: GPL-2.0-or-later",
             "# Reviewed static Deckarium Arch Linux x86-64 4 KiB image release identity."]
    for key, numeric in ACCEPTANCE_FIELDS:
        value = values[PREFIX + key]
        lines.append(f"{PREFIX}{key}={value}" if numeric else f"{PREFIX}{key}='{value}'")
    return "\n".join(lines) + "\n"


def render_no_release() -> str:
    """The descriptor of a tree that has accepted no image release."""
    return ("# SPDX-License-Identifier: GPL-2.0-or-later\n"
            "# No Deckarium image release is accepted yet. `accept-release.py --print-acceptance`\n"
            "# prints the text that replaces this file once the owner accepts a release.\n"
            f"{PREFIX}SCHEMA={SCHEMA_VERSION}\n"
            f"{PREFIX}RELEASE_ID=''\n")


def read_acceptance(path: Path) -> dict[str, str] | None:
    """The descriptor's values, or None when it records that nothing is accepted."""
    values = parse_assignments(path, error)
    schema = values.get(PREFIX + "SCHEMA")
    if schema not in {str(version) for version in SUPPORTED_SCHEMAS}:
        fail("accepted descriptor has an unsupported schema")
    if values.get(PREFIX + "RELEASE_ID") == "":
        if set(values) != {PREFIX + "SCHEMA", PREFIX + "RELEASE_ID"}:
            fail("accepted descriptor names no release but carries other fields")
        return None
    keys = ACCEPTANCE_KEYS | ({PREFIX + "INSTALLER_SHA256"} if int(schema) < NO_INSTALLER_SCHEMA else set())
    if set(values) != keys:
        fail("accepted descriptor keys differ from the fixed contract")
    return values


def verify_acceptance(manifest: dict, descriptor: dict[str, str], manifest_sha256: str) -> None:
    for key, value in acceptance_values(manifest, manifest_sha256).items():
        if descriptor.get(key) != value:
            fail(f"release differs from accepted descriptor field {key}")


# ---------------------------------------------------------------- the files --


def verify_inventory(release_root: Path, manifest: dict) -> dict[str, str]:
    """Check the files against the manifest's sizes and digests; return each payload's digest."""
    expected_files = {entry["path"] for entry in manifest["inventory"]} | {MANIFEST}
    expected_dirs = {"."} | {str(parent) for relative in expected_files
                             for parent in PurePosixPath(relative).parents if str(parent) != "."}
    actual_files: set[str] = set()
    actual_dirs: set[str] = {"."}
    for root, directories, files in os.walk(release_root, topdown=True, followlinks=False):
        base = Path(root).relative_to(release_root)
        for name in directories:
            if not stat.S_ISDIR((Path(root) / name).lstat().st_mode):
                fail(f"unsafe release directory: {(base / name).as_posix()}")
            actual_dirs.add((base / name).as_posix())
        for name in files:
            if not stat.S_ISREG((Path(root) / name).lstat().st_mode):
                fail(f"unsafe release payload: {(base / name).as_posix()}")
            actual_files.add((base / name).as_posix())
    if actual_files != expected_files:
        fail("release file set differs from its manifest "
             f"(missing={sorted(expected_files - actual_files)}, extra={sorted(actual_files - expected_files)})")
    if actual_dirs != expected_dirs:
        fail("release directory set differs from its manifest")
    digests = {}
    for entry in manifest["inventory"]:
        path = release_root / entry["path"]
        if path.stat().st_size != entry["size"]:
            fail(f"release payload size differs for {entry['path']}")
        digests[entry["path"]] = sha256_file(path)
        if digests[entry["path"]] != entry["sha256"]:
            fail(f"release payload digest differs for {entry['path']}")
    return digests


def check_image(release_root: Path, manifest: dict, relative: str, label: str, digest: str | None = None) -> None:
    record = manifest["image"]["system"]
    path = release_root / relative
    if path.stat().st_size != record["size"] or (digest or sha256_file(path)) != record["sha256"]:
        fail(f"{label} does not match the digest in the manifest")
    with path.open("rb") as stream:
        prefix = stream.read(1152)
    superblock = android_image.erofs_superblock(prefix, label, error)
    if superblock.block_size_bits != 12:
        fail(f"{label} is not on 4 KiB blocks")
    # The superblock accounts for every block of the file and for more than a root directory.
    blocks = int.from_bytes(prefix[EROFS_BLOCKS_OFFSET:EROFS_BLOCKS_OFFSET + 4], "little")
    inodes = int.from_bytes(prefix[EROFS_INODES_OFFSET:EROFS_INODES_OFFSET + 8], "little")
    if blocks << superblock.block_size_bits != record["size"]:
        fail(f"{label}'s superblock does not account for the whole file")
    if inodes < MINIMUM_INODES:
        fail(f"{label} holds {inodes} inodes: a system image holds far more")
    first_block = int.from_bytes(prefix[EROFS_META_BLKADDR_OFFSET:EROFS_META_BLKADDR_OFFSET + 4], "little")
    if (first_block << superblock.block_size_bits) + inodes * EROFS_INODE_BYTES > record["size"]:
        fail(f"{label} claims {inodes} inodes that its {record['size']} bytes cannot hold")
    if not superblock.compression_algorithms & (1 << android_image.EROFS_ALGORITHM_ZSTD):
        fail(f"{label} is not compressed with zstd")
    found = prefix[1024 + 64:1024 + 80].split(b"\0", 1)[0].decode("ascii", "replace")
    if found != LABELS[relative]:
        fail(f"{label} carries the volume label {found!r}, not {LABELS[relative]!r}")


def read_audit(release_root: Path) -> dict:
    """The receipt of the audit of the sealed image, as the release carries it."""
    return parse_audit(contract_checks.parse_json_object(
        read_manifest_bytes(release_root / "inventory/image-audit.json"), "the image audit receipt", error))


def parse_audit(receipt: dict) -> dict:
    """The receipt of an audit of a sealed image, checked for its shape."""
    schema = receipt.get("schema")
    if type(schema) is not int or schema not in (LEGACY_AUDIT_SCHEMA, AUDIT_SCHEMA):
        fail("the image audit receipt has an unsupported schema")
    require_exact_keys(receipt, AUDIT_KEYS | ({"direct_licences"} if schema == AUDIT_SCHEMA else set()),
                       "image audit receipt")
    file_record(require_exact_keys(receipt["image"], AUDIT_IMAGE_KEYS, "audit.image"), "audit.image")
    script = require_exact_keys(receipt["audit"], AUDIT_SCRIPT_KEYS, "audit.audit")
    for key in AUDIT_SCRIPT_KEYS:
        require_hex(script[key], 64, f"audit.audit.{key}")
    inventory = require_exact_keys(receipt["inventory"], AUDIT_INVENTORY_KEYS, "audit.inventory")
    require_hex(inventory["sha256"], 64, "audit.inventory.sha256")
    require_integer(inventory["binaries"], "audit binaries", minimum=1)
    require_string(receipt["extractor"], "audit extractor")
    if schema == AUDIT_SCHEMA:
        carried = receipt["direct_licences"]
        legacy = licences.LEGACY_COMPONENTS & carried.keys() if isinstance(carried, dict) else frozenset()
        components = require_exact_keys(carried, licences.DIRECT_COMPONENTS | legacy, "audit direct licences")
        for name, component in components.items():
            require_exact_keys(component, {"version", "licences", "notice_sha256"}, f"audit licence for {name}")
            require_string(component["version"], f"audit licence version for {name}")
            require_string(component["licences"], f"audit licence identifier for {name}")
            require_hex(component["notice_sha256"], 64, f"audit notice digest for {name}")
    return receipt


def verify_audit(release_root: Path, manifest: dict, digests: dict[str, str],
                 repository: Path | None) -> dict:
    """The audit that vouches for the image saw exactly these bytes and produced this inventory.

    Against the tracked tree (`repository`), it also ran this commit's audit script on this commit's lock.
    """
    receipt = read_audit(release_root)
    system = manifest["image"]["system"]
    if receipt["image"] != {"sha256": system["sha256"], "size": system["size"]}:
        fail("the image audit receipt names another image than the manifest's")
    if receipt["inventory"]["sha256"] != digests["inventory/binaries.tsv"]:
        fail("the image audit receipt names another binary inventory than the release's")
    if repository is not None:
        if receipt["audit"]["script_sha256"] != sha256_file(repository / PRODUCER / "verify-image.py"):
            fail("the image was audited by another audit script than this commit's")
        if receipt["audit"]["lock_sha256"] != sha256_file(repository / LOCK):
            fail("the image was audited against another lock than this commit's")
    return receipt


def i386_cross_file(repository: Path) -> str:
    """The text of the sealer's cross file, read from the tree without running it."""
    try:
        for node in ast.parse((repository / SEALER).read_text(encoding="utf-8")).body:
            if isinstance(node, ast.Assign) and any(
                    isinstance(target, ast.Name) and target.id == "I386_CROSS_FILE" for target in node.targets):
                return ast.literal_eval(node.value)
    except (OSError, SyntaxError, ValueError) as exc:
        fail(f"cannot read the i386 cross file from {SEALER}: {exc}")
    fail(f"{SEALER} writes no i386 cross file")


def check_graphics_records(provenance: dict, repository: Path) -> None:
    """Each graphics runtime of the provenance is the one of its architecture, staged from the receipt the build
    supplied for it, and the i386 one was built with the tree's cross file."""
    for key, architecture in GRAPHICS_RECORDS:
        which = "i386 " if architecture == "i386" else ""
        runtime = provenance.get(key)
        if not isinstance(runtime, dict) or not isinstance(runtime.get("mesa"), dict):
            fail(f"the provenance records no {which}guest graphics runtime")
        recorded = runtime.get("architecture")
        if not isinstance(recorded, dict) or recorded.get("debian") != architecture:
            fail(f"the provenance's {key} is not the {architecture} runtime")
        receipt = provenance.get(f"{key}_receipt_sha256")
        if not isinstance(receipt, str):
            fail(f"the provenance records no {which}guest graphics receipt")
        if runtime.get("source_receipt_sha256") != receipt:
            fail(f"the installed {which}graphics runtime was not staged from the receipt the build supplied")
        if runtime["mesa"].get("cross_file") != (i386_cross_file(repository) if architecture == "i386" else None):
            fail(f"the {architecture} graphics runtime was not built with the tree's cross file")


def check_i386_inventory(release_root: Path, provenance: dict) -> None:
    """The binary inventory has every library of the i386 runtime as an i386 one."""
    try:
        rows = licences.read_tsv(release_root / "inventory/binaries.tsv", "path\tformat\tarchitecture", 3)
        libraries = [record["path"].lstrip("/") for record in provenance["vulkan_runtime_i386"]["installed_files"]
                     if ".so" in PurePosixPath(record["path"]).name]
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as exc:
        fail(f"cannot compare the i386 runtime with the binary inventory: {exc}")
    architectures = {path: architecture for path, _, architecture in rows}
    if not libraries or any(architectures.get(path) != "I386" for path in libraries):
        fail("the binary inventory does not list the i386 runtime's libraries as i386")


def check_own_packages(release_root: Path, provenance: dict) -> None:
    """Every package the image built itself is in the package inventory at the version the build recorded."""
    record = provenance.get("own_packages")
    if record is None:
        return
    try:
        rows = licences.read_tsv(release_root / "inventory/packages.tsv", licences.PACKAGE_HEADER, 3)
        built = {(name, file["version"]) for entry in record["packages"] for name, file in entry["files"].items()}
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as exc:
        fail(f"cannot compare the image's own packages with the package inventory: {exc}")
    missing = sorted(built - {(name, version) for name, version, _ in rows})
    if missing:
        fail(f"the package inventory lacks {missing[0][0]} {missing[0][1]}, which the image built itself")


def verify_licence_inventory(release_root: Path, manifest: dict, receipt: dict, provenance: dict,
                             repository: Path | None) -> None:
    if receipt["schema"] != AUDIT_SCHEMA:
        fail("the sealed image audit does not record direct licences")
    components = receipt["direct_licences"]
    try:
        if repository is not None:
            runtime = provenance.get("vulkan_runtime")
            if not isinstance(runtime, dict):
                raise ValueError("the provenance records no guest graphics runtime")
            vulkan = repository / "tools/rootfs/vulkan"
            inputs = licences.steam_inputs
            pins = inputs.graphics_rows(vulkan / "sources.tsv")
            if errors := inputs.graphics_identity_errors(runtime, rows=pins, vulkan=vulkan):
                raise ValueError(errors[0])
            graphics = manifest["source"]["guest_graphics"]
            if (graphics["mesa_release"] != pins["mesa"]["release_ref"]
                    or graphics["receipt_sha256"] != runtime.get("source_receipt_sha256")):
                raise ValueError("the graphics provenance differs from the manifest")
            expected = licences.direct_records(licences.graphics_rows(runtime, pins)
                                               + licences.local_rows(repository, tracked=True))
            for name, record in expected.items():
                if components[name] != record:
                    raise ValueError(f"{name}: audited licence differs from the producer record")
            second = provenance.get("vulkan_runtime_i386")
            if not isinstance(second, dict):
                raise ValueError("the provenance records no i386 guest graphics runtime")
            if errors := inputs.graphics_identity_errors(second, rows=pins, vulkan=vulkan):
                raise ValueError(errors[0])
            licences.require_shared_notices(licences.graphics_rows(runtime, pins),
                                            licences.graphics_rows(second, pins))
        licences.verify_inventory(release_root / "inventory/packages.tsv",
                                  release_root / "inventory/licences.tsv",
                                  release_root / licences.COPYRIGHTS,
                                  components, legacy_installer_version=
                                  manifest.get("installer", {}).get("manifest_version"))
        if manifest["schema_version"] >= ARCH_SCHEMA:
            # The manifest lists exactly the packages whose rows carry no licence terms: it hides none and
            # names none that has them.
            rows = licences.read_tsv(release_root / "inventory/licences.tsv", licences.LICENCE_HEADER, 5)
            if manifest["pending_licences"] != licences.pending_names(rows):
                raise ValueError("pending_licences differ from the packages whose licence rows carry no terms")
    except (ValueError, OSError, tarfile.TarError) as exc:
        fail(f"invalid release licence inventory: {exc}")


def verify_disk_policy(root: Path, manifest: dict) -> None:
    policy = contract_checks.parse_json_object(
        read_manifest_bytes(root / "guest/disk-policy.json"), "the disk policy", error)
    layout = require_integer(policy.get("data_layout"), "disk policy data layout", minimum=1)
    if layout != manifest["image"]["data_layout"]:
        fail("the disk policy's data layout differs from the manifest's")


def verify_semantics(release_root: Path, manifest: dict, digests: dict[str, str] | None = None,
                     repository: Path | None = None) -> None:
    digests = digests or {entry["path"]: sha256_file(release_root / entry["path"]) for entry in manifest["inventory"]}
    check_image(release_root, manifest, "guest/system.erofs", "the system image", digests["guest/system.erofs"])
    receipt = verify_audit(release_root, manifest, digests, repository)
    verify_disk_policy(release_root, manifest)
    provenance = json.loads((release_root / "inventory/provenance.json").read_text(encoding="utf-8"))
    if manifest["schema_version"] < NO_INSTALLER_SCHEMA:
        carried = provenance.get("steam_installer", {})
        if carried.get("member_sha256") != manifest["installer"]["member_sha256"]:
            fail("the provenance records another installer than the manifest")
        if provenance.get("steam_installer_manifest_version") != manifest["installer"]["manifest_version"]:
            fail("the provenance names another installer manifest version than the manifest")
    elif any(key.startswith("steam_installer") for key in provenance):
        fail("current provenance records a bundled installer")
    if manifest["schema_version"] >= ARCH_SCHEMA:
        # The image's graphics runtime was built in the prepared roots the image itself was made from.
        try:
            graphics_inputs.check_provenance(provenance)
        except graphics_inputs.BindingError as exc:
            fail(f"invalid release graphics provenance: {exc}")
    check_own_packages(release_root, provenance)
    if repository is not None:
        # A candidate or a release of this tree; an accepted release is what its descriptor names.
        check_graphics_records(provenance, repository)
        check_i386_inventory(release_root, provenance)
    if manifest["schema_version"] >= LICENCE_ARCHIVE_SCHEMA:
        verify_licence_inventory(release_root, manifest, receipt, provenance, repository)


def require_current_schema(manifest: dict) -> None:
    if manifest["schema_version"] != SCHEMA_VERSION:
        fail(f"new releases require schema {SCHEMA_VERSION} licence inventories")


def require_committed_descriptor(descriptor: Path, repository: Path) -> None:
    try:
        committed = subprocess.check_output(
            ["git", "--no-replace-objects", "-C", str(repository), "show", f"HEAD:{DESCRIPTOR}"],
            stderr=subprocess.DEVNULL, timeout=10)
        if descriptor.is_file() and not descriptor.is_symlink() and descriptor.read_bytes() == committed:
            return
    except (OSError, subprocess.SubprocessError):
        pass
    fail("legacy releases require the committed acceptance descriptor")


def verify_release(release_root: Path, repository: Path, *, descriptor: Path | None = None,
                   kernel_descriptor: Path | None = None,
                   semantic: bool = True) -> Manifest:
    """Check a release against the tracked tree, or against an accepted descriptor.

    The manifest returned carries the digest of the bytes that were checked."""
    if descriptor is not None and kernel_descriptor is not None:
        fail("a release acceptance already records the kernel identity")
    if not release_root.is_absolute():
        fail("release source must be an absolute local path")
    if not release_root.is_dir() or release_root.is_symlink():
        fail("release source must be a regular local directory")
    manifest = load_manifest(release_root)
    # A candidate may list packages whose licence is pending review; a release checked against a descriptor,
    # the accepted one, may not.
    require_no_pending_licences(manifest, candidate=descriptor is None)
    if descriptor is None:
        require_current_schema(manifest)
    elif manifest["schema_version"] < SCHEMA_VERSION:
        require_committed_descriptor(descriptor, repository)
    if release_root.name != manifest["directory_name"]:
        fail("release directory basename differs from its manifest")
    digests = verify_inventory(release_root, manifest)
    if descriptor is None:
        verify_tracked_identity(manifest, repository, release_root, kernel_descriptor=kernel_descriptor)
    else:
        values = read_acceptance(descriptor)
        if values is None:
            fail("no release is accepted: the descriptor names none")
        verify_acceptance(manifest, values, manifest.sha256)
    if semantic:
        verify_semantics(release_root, manifest, digests, repository if descriptor is None else None)
    return manifest


def verify_staged(staged: Path, release_root: Path | None = None) -> dict:
    """Check what an application carries of a release: the files, the manifest and the images.

    With the release the files were copied from, every staged file is also that
    release's own, byte for byte.
    """
    for directory in (staged, staged / "guest", staged / "inventory"):
        if directory.is_symlink() or not directory.is_dir():
            fail(f"the staged system has no real directory {directory.relative_to(staged) or '.'}")
    found = sorted(path.relative_to(staged).as_posix() for path in staged.rglob("*"))
    wanted = sorted({*STAGED_FILES, "guest", "inventory"})
    if found != wanted:
        fail(f"the staged system's files differ from {sorted(STAGED_FILES)}: {found}")
    for relative in STAGED_FILES:
        if not (staged / relative).is_file() or (staged / relative).is_symlink():
            fail(f"the staged {relative} is not a regular file")
    manifest = load_manifest(staged)
    require_no_pending_licences(manifest)
    entries = {entry["path"]: entry for entry in manifest["inventory"]}
    digests = {}
    for relative in STAGED_FILES[1:]:
        if (staged / relative).stat().st_size != entries[relative]["size"]:
            fail(f"the staged {relative} differs in size from the manifest's")
        digests[relative] = sha256_file(staged / relative)
        if digests[relative] != entries[relative]["sha256"]:
            fail(f"the staged {relative} differs in digest from the manifest's")
    verify_disk_policy(staged, manifest)
    if manifest["schema_version"] >= ARCH_SCHEMA:
        # What the application lists as installed has a reviewed licence for every package, whatever the
        # manifest says is pending.
        try:
            rows = licences.read_tsv(staged / "inventory/licences.tsv", licences.LICENCE_HEADER, 5)
        except (ValueError, OSError) as exc:
            fail(f"invalid staged licence inventory: {exc}")
        if unreviewed := licences.pending_names(rows):
            fail(f"pending licence: {', '.join(unreviewed)}")
    check_image(staged, manifest, "guest/system.erofs", "the system image", digests["guest/system.erofs"])
    if release_root is not None:
        for relative in STAGED_FILES:
            if (staged / relative).read_bytes() != (release_root / relative).read_bytes():
                fail(f"the staged {relative} is not the release's")
    return manifest
