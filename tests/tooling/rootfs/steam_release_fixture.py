# SPDX-License-Identifier: GPL-2.0-or-later
"""A synthetic Git repository, build output and release for the Deckarium image tools.

The repository holds the files the release tools read (the input list, the lock,
the disk policy, the kernel descriptor, a few producer files) and nothing else.
The candidate is what `build.sh --output-dir` leaves: one synthetic EROFS image
per compression variant and the inventories the variants share.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import contextlib
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[3]
PRODUCER = ROOT / "tools/rootfs/steam-x86_64"
sys.path.insert(0, str(ROOT / "tests/tooling/android"))
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(PRODUCER))
import image_release  # noqa: E402
import patch_series  # noqa: E402
import steam_inputs  # noqa: E402
from erofs_fixture import synthetic_erofs_image  # noqa: E402

RELATIVE = "tools/rootfs/steam-x86_64"
RELEASE_ID = "20261201-x1"
LEGACY_INSTALLER_VERSION = "1"
DIRECTORY = f"deckarium-debian13-x86_64-4k-{RELEASE_ID}"
INPUT_LIST = """# list
input	tools/rootfs/producer.sh	shared helpers
input	tools/rootfs/steam-x86_64/build.sh	the entry point
input	tools/rootfs/steam-x86_64/sources.json	the lock
input	tools/rootfs/steam-x86_64/metadata/disk-policy.json	the disk policy
input	tools/rootfs/steam-x86_64/overlay	the overlay
input	tools/rootfs/steam-x86_64/verify-image.py	the audit
input	tools/rootfs/steam-x86_64/image_release.py	publisher side
input	tools/rootfs/steam-x86_64/publish-release.py	publisher side
excluded	tools/rootfs/steam-x86_64/README.md	documentation
excluded	tools/rootfs/steam-x86_64/metadata/accepted-release.env	the acceptance record
excluded	tools/rootfs/steam-x86_64/metadata/input-paths.tsv	this list
"""
KERNEL_DESCRIPTOR = """UML_KERNEL_ARTIFACT_RELEASE_ID='order3-fix-x1'
UML_KERNEL_ARTIFACT_RELEASE='6.18.60-g0b9647f48afe'
UML_KERNEL_ARTIFACT_FINAL_TREE='aafba13c2f5cbe9e0a86d28a159d690ab6defead'
UML_KERNEL_ARTIFACT_ABI_VERSION=29
UML_KERNEL_ARTIFACT_ABI_FINGERPRINT='0x3d09b8eeee7ea3c2'
"""
DISK_POLICY = json.loads((PRODUCER / "metadata/disk-policy.json").read_text())
TEXT_FILES = {
    "tools/rootfs/producer.sh": "# helpers\n",
    f"{RELATIVE}/build.sh": "#!/bin/sh\n",
    f"{RELATIVE}/README.md": "docs\n",
    f"{RELATIVE}/overlay/etc/example": "one\n",
    f"{RELATIVE}/overlay/etc/second": "two\n",
    f"{RELATIVE}/image_release.py": "# verifier\n",
    f"{RELATIVE}/publish-release.py": "# publisher\n",
    f"{RELATIVE}/verify-image.py": "# audit\n",
}
VULKAN_FILES = ("sources.tsv", "patches/mesa/series.tsv", "patches/venus-protocol/series.tsv")


def load_tool(name: str, file: str, directory: Path = PRODUCER):
    specification = importlib.util.spec_from_file_location(name, directory / file)
    assert specification and specification.loader
    module = importlib.util.module_from_spec(specification)
    sys.modules[name] = module
    specification.loader.exec_module(module)
    return module


def git(repo: Path, *arguments: str) -> str:
    # Fixture commits are made as the caller, like the replays under test. A commit would otherwise start
    # Git's detached auto-maintenance, which repacks in the background and writes into the repository while
    # the test's directory is being removed.
    return subprocess.run(
        ["git", "-C", str(repo), "-c", "maintenance.auto=false", *arguments],
        check=True,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        env=patch_series.isolated_environment(),
    ).stdout.strip()


def write(repo: Path, relative: str, text: str) -> None:
    path = repo / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def commit(repo: Path, message: str) -> None:
    git(repo, "add", "-A")
    git(repo, "commit", "-q", "-m", message)


def erofs(
    label: str,
    tag: bytes,
    *,
    block_bits: int = 12,
    algorithms: int = 1 << 3,
    inodes: int = 1500,
    blocks: int | None = None,
    table: bool = True,
    first_block: int = 0,
) -> bytes:
    """A labelled synthetic EROFS image with `tag` after its head to tell images apart.

    The superblock accounts for the whole file (a header alone is not an image), and the
    file holds the 32-byte inode table `inodes` needs after block `first_block` (`table=False`
    leaves it out: an image that claims inodes it cannot hold). A 4 KiB zstd image also holds
    what fsck.erofs needs to extract it: the zstd configuration its superblock announces and
    a root directory (an inode with two inline entries, "." and ".." of itself).
    """
    image = bytearray(synthetic_erofs_image(block_bits=block_bits, algorithms=algorithms))
    image[1024 + 64 : 1024 + 64 + 16] = label.encode().ljust(16, b"\0")
    image += tag
    if table:
        image += bytes(max(0, (first_block << block_bits) + inodes * 32 - len(image)))
    image += bytes(-len(image) % (1 << block_bits))
    struct.pack_into("<Q", image, 1024 + 16, inodes)
    struct.pack_into("<I", image, 1024 + 36, len(image) >> block_bits if blocks is None else blocks)
    struct.pack_into("<I", image, 1024 + 40, first_block)
    if block_bits == 12 and algorithms == 1 << 3:
        # The configuration (a 16-bit length, then format 0 and a window log) follows the
        # 128-byte superblock; with the table in block 0 the root inode is the next free slot.
        image[1024 + 128 : 1024 + 134] = struct.pack("<HBBBB", 4, 0, 7, 0, 0)
        root = 37 if first_block == 0 else 0
        offset = (first_block << block_bits) + root * 32
        entries = (
            struct.pack("<QHBB", root, 24, 2, 0)
            + struct.pack("<QHBB", root, 25, 2, 0)
            + b"."
            + b".."
        )
        if offset + 32 + len(entries) <= len(image):
            struct.pack_into("<H", image, 1024 + 14, root)
            struct.pack_into("<HHHHI", image, offset, 2 << 1, 0, 0o040755, 2, len(entries))
            image[offset + 32 : offset + 32 + len(entries)] = entries
    return bytes(image)


def graphics_runtime(rows: dict[str, dict[str, str]], vulkan: Path) -> dict:
    """The installed runtime's record for the tracked pins: what a build from them leaves in the image."""
    sections = {}
    for section, component in steam_inputs.RUNTIME_SECTIONS:
        row = rows[component]
        record = {
            key: row[key]
            for key in ("repository", "release_ref", "release_object", "base_commit", "base_tree")
        }
        record["patched_tree"] = (
            steam_inputs.series_tree(row["series"], vulkan)
            if row["series"] != "-"
            else row["base_tree"]
        )
        record["release"] = row["release_ref"]
        sections[section] = record
    return {**sections, "source_receipt_sha256": "22" * 32}


class Fixture:
    """A repository at a commit, a candidate built from it, and helpers that publish it."""

    def __init__(self, root: Path) -> None:
        self.root = root
        self.repo = root / "repo"
        self.repo.mkdir()
        git(self.repo, "init", "-q", ".")
        write(self.repo, ".gitignore", "/.build/\n")
        write(self.repo, f"{RELATIVE}/metadata/input-paths.tsv", INPUT_LIST)
        write(
            self.repo,
            f"{RELATIVE}/metadata/accepted-release.env",
            image_release.render_no_release(),
        )
        write(
            self.repo,
            f"{RELATIVE}/metadata/disk-policy.json",
            json.dumps(DISK_POLICY, indent=2) + "\n",
        )
        write(self.repo, image_release.KERNEL_DESCRIPTOR, KERNEL_DESCRIPTOR)
        shutil.copyfile(PRODUCER / "sources.json", self.repo / image_release.LOCK)
        for relative in VULKAN_FILES:
            (self.repo / "tools/rootfs/vulkan" / relative).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(
                ROOT / "tools/rootfs/vulkan" / relative,
                self.repo / "tools/rootfs/vulkan" / relative,
            )
        for relative, text in TEXT_FILES.items():
            write(self.repo, relative, text)
        for relative in image_release.licences.LOCAL_NOTICE_SOURCES.values():
            write(self.repo, relative, f"Fixture notice for {relative}\n")
        commit(self.repo, "inputs")
        self.provenance_tool = load_tool("deckarium_provenance", "provenance.py")
        self.publisher = load_tool("deckarium_publish_release", "publish-release.py")
        self.accepter = load_tool("deckarium_accept_release", "accept-release.py")
        self.stager = load_tool("deckarium_stage_system_image", "stage-system-image.py")
        self.candidate = self.make_candidate()
        self.release_root = root / "releases"

    # ---------------------------------------------------------------- candidate --

    def provenance(self) -> dict:
        lock = json.loads((self.repo / image_release.LOCK).read_text())
        vulkan = self.repo / "tools/rootfs/vulkan"
        rows = steam_inputs.graphics_rows(vulkan / "sources.tsv")
        runtime = graphics_runtime(rows, vulkan)
        for section, _, name, _, _, identifier in image_release.licences.GRAPHICS:
            runtime[section]["licence"] = image_release.licences.notice_record(
                f"Fixture notice for {name}\n".encode(), identifier
            )
        return {
            **lock,
            "policy_sha256": "11" * 32,
            # What the build records of its own tree, by the code a build runs.
            "build_inputs": self.provenance_tool.consumed_inputs(
                self.repo, self.repo / image_release.INPUT_LIST
            ),
            "graphics_sources": [
                {
                    "component": name,
                    "release_object": rows[name]["release_object"],
                    "commit": rows[name]["base_commit"],
                    "tree": rows[name]["base_tree"],
                }
                for name in steam_inputs.GRAPHICS_COMPONENTS
            ],
            "vulkan_runtime": runtime,
            "vulkan_runtime_receipt_sha256": "22" * 32,
        }

    def audit_receipt(self, image: bytes, binaries: bytes, **changes: object) -> str:
        """The receipt the build leaves for a sealed image whose extraction the audit read."""
        receipt = {
            "schema": image_release.AUDIT_SCHEMA,
            "image": {"sha256": hashlib.sha256(image).hexdigest(), "size": len(image)},
            "audit": {
                "script_sha256": hashlib.sha256(
                    (self.repo / RELATIVE / "verify-image.py").read_bytes()
                ).hexdigest(),
                "lock_sha256": hashlib.sha256(
                    (self.repo / image_release.LOCK).read_bytes()
                ).hexdigest(),
            },
            "inventory": {"sha256": hashlib.sha256(binaries).hexdigest(), "binaries": 1},
            "direct_licences": image_release.licences.direct_records(self.direct_rows()),
            "extractor": "fsck.erofs 1.8.10",
        }
        receipt.update(changes)
        return json.dumps(receipt, indent=2, sort_keys=True) + "\n"

    def direct_rows(self) -> list[tuple[str, str, str, str, bytes]]:
        notices = image_release.licences
        return notices.graphics_rows(self.provenance()["vulkan_runtime"]) + notices.local_rows(
            self.repo, tracked=True
        )

    def make_candidate(self, **overrides: object) -> Path:
        """The producer's output directory for all three variants."""
        candidate = self.root / "candidate"
        shutil.rmtree(candidate, ignore_errors=True)
        binaries = b"path\tformat\tarchitecture\nusr/bin/bash\tELF\tAMD64\n"
        for variant in image_release.VARIANTS:
            directory = candidate / "variants" / variant
            directory.mkdir(parents=True)
            image = erofs("uml-steam-x86", b"system-" + variant.encode())
            (directory / "system.erofs").write_bytes(image)
            (directory / "audit.json").write_text(self.audit_receipt(image, binaries))
        common = candidate / "common"
        common.mkdir()
        provenance = {**self.provenance(), **overrides}
        (common / "provenance.json").write_text(json.dumps(provenance, indent=2) + "\n")
        (common / "builder.json").write_text(
            json.dumps(
                {
                    "os": "Debian GNU/Linux 13 (trixie)",
                    "architecture": "x86_64",
                    "mkfs_erofs": "mkfs.erofs 1.8.10",
                    "mmdebstrap": "mmdebstrap 1.5.7",
                }
            )
            + "\n"
        )
        notices = image_release.licences
        (common / "packages.tsv").write_text(notices.PACKAGE_HEADER + "\nbash\t5.2\tamd64\n")
        (common / "binaries.tsv").write_bytes(binaries)
        data = b"Fixture notice\n"
        checksum = notices.digest(data)
        components = self.direct_rows()
        rows = [
            ("bash", "5.2", "amd64", "", checksum),
            *(
                (name, version, arch, terms, notices.digest(notice))
                for name, version, arch, terms, notice in components
            ),
        ]
        notices.write_inventory(
            common / "licences.tsv",
            common / "copyrights.tar.gz",
            rows,
            {checksum: data, **{notices.digest(row[4]): row[4] for row in components}},
        )
        (candidate / notices.CANDIDATE_MANIFEST).write_text(
            json.dumps({"pending_licences": []}) + "\n"
        )
        self.sum(candidate)
        return candidate

    def replace_image(
        self, data: bytes, variant: str = "zstd15-64k", *, receipt: bool = True
    ) -> None:
        """Seal other bytes as the variant's image, with the audit receipt and sums a build would leave for them."""
        directory = self.candidate / "variants" / variant
        (directory / "system.erofs").write_bytes(data)
        if receipt:
            (directory / "audit.json").write_text(
                self.audit_receipt(data, (self.candidate / "common/binaries.tsv").read_bytes())
            )
        self.sum(self.candidate)

    @staticmethod
    def sum(candidate: Path) -> None:
        """Rewrite the candidate's SHA256SUMS as the producer does."""
        lines = [
            f"{hashlib.sha256(path.read_bytes()).hexdigest()}  ./{path.relative_to(candidate).as_posix()}"
            for path in sorted(candidate.rglob("*"))
            if path.is_file() and path.name != "SHA256SUMS"
        ]
        (candidate / "SHA256SUMS").write_text("\n".join(lines) + "\n")

    # ------------------------------------------------------------------ release --

    def publish(self, variant: str = "zstd15-64k", release_id: str = RELEASE_ID) -> Path:
        return self.publisher.publish(
            self.candidate, variant, release_id, self.release_root, self.repo
        )

    def accept(self, release: Path) -> None:
        """Commit the descriptor that selects `release`, as the owner's acceptance does."""
        manifest = image_release.load_manifest(release)
        write(
            self.repo,
            image_release.DESCRIPTOR,
            image_release.render_acceptance(
                manifest, image_release.sha256_file(release / image_release.MANIFEST)
            ),
        )
        commit(self.repo, "accept")

    def legacy_descriptor(self, release: Path, packages: str, licences: str) -> str:
        """Construct a historical release and its matching descriptor without using the publisher."""
        manifest = image_release.load_manifest(release)
        archive = image_release.licences.COPYRIGHTS
        (release / archive).unlink()
        write(release, "inventory/packages.tsv", packages)
        write(release, "inventory/licences.tsv", licences)
        audit = release / "inventory/image-audit.json"
        receipt = json.loads(audit.read_text())
        receipt["schema"] = image_release.LEGACY_AUDIT_SCHEMA
        receipt.pop("direct_licences")
        audit.write_text(json.dumps(receipt))
        installer = {
            "manifest": "steam_client_steamrt64",
            "manifest_version": LEGACY_INSTALLER_VERSION,
            "package": "fixture.zip",
            "package_sha256": "11" * 32,
            "member": "steamrt64/steam",
            "member_size": 7,
            "member_sha256": "22" * 32,
        }
        provenance_path = release / "inventory/provenance.json"
        provenance = json.loads(provenance_path.read_text())
        provenance_path.write_text(
            json.dumps(
                {
                    **provenance,
                    "steam_installer_manifest_version": installer["manifest_version"],
                    "steam_installer": {"member_sha256": installer["member_sha256"]},
                }
            )
        )
        legacy = {
            **manifest,
            "schema_version": image_release.LEGACY_SCHEMA_VERSION,
            "installer": installer,
        }
        legacy.pop("pending_licences")
        legacy["inventory"] = []
        for entry in manifest["inventory"]:
            path = release / entry["path"]
            if entry["path"] != archive:
                legacy["inventory"].append(
                    {
                        **entry,
                        "size": path.stat().st_size,
                        "sha256": image_release.sha256_file(path),
                    }
                )
        path = release / image_release.MANIFEST
        path.write_text(json.dumps(legacy, indent=2, sort_keys=True) + "\n")
        values = image_release.acceptance_values(legacy, image_release.sha256_file(path))
        lines = []
        for suffix, numeric in (*image_release.ACCEPTANCE_FIELDS, ("INSTALLER_SHA256", False)):
            key = image_release.PREFIX + suffix
            value = values[key]
            lines.append(f"{key}={value if numeric else repr(value)}\n")
        return "".join(lines)

    def install(self, release: Path) -> Path:
        return self.accepter.install(
            release,
            self.repo,
            self.repo / ".build/deckarium/releases",
            self.repo / image_release.DESCRIPTOR,
        )

    def stage(self, output: Path | None = None) -> Path:
        output = output or self.repo / ".build/deckarium-system"
        with contextlib.redirect_stdout(io.StringIO()):
            self.stager.main(["--repository", str(self.repo), "--output", str(output)])
        return output

    def package(self, name: str = "Deckarium.app") -> Path:
        app = self.root / name
        shutil.rmtree(app, ignore_errors=True)
        shutil.copytree(self.repo / ".build/deckarium-system", app / "deckarium-system")
        return app

    def accepted(self) -> tuple[Path, Path, Path]:
        """Publish, accept, install, stage and package; the three directories."""
        release = self.publish()
        self.accept(release)
        installed = self.install(release)
        self.stage()
        return installed, self.repo / ".build/deckarium-system", self.package()
