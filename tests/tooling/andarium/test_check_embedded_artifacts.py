#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""scripts/check-embedded-artifacts.py refuses an artifact behind its commit.

Each case builds a synthetic Git repository that holds the files the check
reads (the input list, the descriptors, the kernel metadata and fragments), a
staged system and a built application with a runtime framework whose Mach-O
carries a kernel banner and configuration, then changes one thing and runs the
script on it. The staged and the packaged system disk are tied to the accepted
release as installed below .build/android/releases, not to a digest their own
layout names, and a repeated JSON key is refused. An unsigned proof image, which a developer build may embed, is
refused in the staged and the packaged system, and the Xcode build phase that
runs the check does so for an archive of the Release or AltStore configuration
only.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import atexit  # noqa: E402
import gzip
import hashlib
import importlib.util
import json
import os
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPOSITORY = Path(__file__).resolve().parents[3]
SCRIPT = REPOSITORY / "scripts/check-embedded-artifacts.py"
sys.path.insert(0, str(REPOSITORY / "android/lineage-24/tools"))
sys.path.insert(0, str(REPOSITORY / "tools/graphics-recording"))
sys.path.append(str(REPOSITORY / "tests/tooling/kernarium"))
import automation_shards  # noqa: E402
import magisk_image  # noqa: E402
import recording_contract  # noqa: E402
import release_inputs  # noqa: E402

sys.path.insert(0, str(REPOSITORY / "tools/aot"))
import release_artifact  # noqa: E402

sys.path.insert(0, str(REPOSITORY / "tests/tooling/support"))
from aot_blob import layout_blob  # noqa: E402
import application_executable  # noqa: E402

sys.path.insert(0, str(REPOSITORY / "Andarium/scripts"))
import acknowledgements as generator  # noqa: E402


RELEASE_ID = "20261201-los24-r99"
# The system partition digest the staged layout states, which the AOT blob of
# the release binds to as well as to the manifest's digest.
AOT_SYSTEM_SHA256 = "bb" * 32
KERNEL_ID = "20261201-6.18.99-ks99"
KERNEL_RELEASE = "6.18.99-gfeedface0000"
# The host/kernel ABI of the fixtures' trees, and the file that tracks it.
ABI_IDENTITY = "kernel/common/abi/identity.env"
ABI_VERSION = "1"
ABI_FINGERPRINT = "0x0000000000000001"
DISK = b"disk-bytes" * 100
TREE = "a" * 40
OTHER_TREE = "b" * 40
FRAMEWORK = "KRuntime_Android_6_18_4K"
LIST = release_inputs.LIST_RELATIVE
DESCRIPTOR = "android/lineage-24/metadata/accepted-release.env"
KERNEL_DESCRIPTOR = "kernel/mainline-6.18/artifacts/accepted-android-4k.env"
METADATA = "kernel/mainline-6.18/patches/metadata.env"
CONFIG = (
    "CONFIG_UML=y\nCONFIG_MODULES=n\nCONFIG_BINDER=y\n# CONFIG_NFS_FS is not set\nCONFIG_HZ=100\n"
)

INPUTS = (
    "input\tandroid/lineage-24/overlay\tthe product tree\n"
    "input\tandroid/lineage-24/tools/publish-release.py\twrites the manifest\n"
    "input\tandroid/lineage-24/third_party\tthe pins of the sources the image builds\n"
    "input\tdependencies/patches/talkback\tthe series applied to TalkBack\n"
    "excluded\tandroid/lineage-24/README.md\tdocumentation\n"
    "excluded\tandroid/lineage-24/metadata/accepted-release.env\tthe acceptance record\n"
    "excluded\tandroid/lineage-24/support/release/input-paths.tsv\tthis list\n"
)


ROOT_APK = b"official apk"
ROOT_PATCHED = b"patched init_boot"


def root_record(
    apk: bytes = ROOT_APK, patched: bytes = ROOT_PATCHED, version: str = "v31.1"
) -> dict:
    """The root record of a manifest, and the two files it names, as install-release.py leaves them."""
    import hashlib

    return {
        "magisk": {"name": "Magisk", "version_name": version, "version_code": 31100},
        "apk": {
            "path": f"root/Magisk-{version}.apk",
            "sha256": hashlib.sha256(apk).hexdigest(),
            "size": len(apk),
        },
        "boot_image": {
            "path": "root/init_boot-magisk.img",
            "sha256": hashlib.sha256(patched).hexdigest(),
            "size": len(patched),
            "stock_init_boot_sha256": "e" * 64,
            "stock_init_boot_sha1": "f" * 40,
        },
    }


def git(repo: Path, *arguments: str) -> str:
    return subprocess.run(
        ["git", "-C", str(repo), *arguments],
        check=True,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
    ).stdout.strip()


def write(repo: Path, relative: str, text: str) -> None:
    path = repo / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def commit(repo: Path, message: str) -> str:
    git(repo, "add", "-A")
    git(repo, "commit", "-q", "-m", message)
    return git(repo, "rev-parse", "HEAD")


LC_ID_DYLIB = 0x0D
LC_LOAD_DYLIB = 0x0C
LC_LOAD_WEAK_DYLIB = 0x80000018


def dylib_command(command: int, name: str) -> bytes:
    """One load command that names a dependency by install name."""
    raw = name.encode() + b"\0"
    raw += b"\0" * (-len(raw) % 8)
    return struct.pack("<IIIIII", command, 24 + len(raw), 24, 2, 0x10000, 0x10000) + raw


def macho(sections: dict, dylibs: tuple = ()) -> bytes:
    """A thin arm64 Mach-O whose __TEXT segment holds the given sections and
    that requires the given dependencies, as (load command, install name). It
    names itself, which `nm` needs of a dynamic library to read it."""
    names = list(sections)
    command_size = 72 + 80 * len(names)
    required = dylib_command(LC_ID_DYLIB, "@rpath/fixture") + b"".join(
        dylib_command(command, name) for command, name in dylibs
    )
    offset = 32 + command_size + len(required)
    entries = b""
    payload = b""
    for name in names:
        data = sections[name]
        entries += (
            name.encode().ljust(16, b"\0")
            + b"__TEXT".ljust(16, b"\0")
            + struct.pack("<QQIIIIIIII", 0, len(data), offset + len(payload), 0, 0, 0, 0, 0, 0, 0)
        )
        payload += data
    segment = (
        struct.pack("<II", 0x19, command_size)
        + b"__TEXT".ljust(16, b"\0")
        + struct.pack(
            "<QQQQIIII", 0, offset + len(payload), 0, offset + len(payload), 7, 5, len(names), 0
        )
    )
    header = struct.pack(
        "<IiiIIIII",
        0xFEEDFACF,
        0x0100000C,
        0,
        6,
        2 + len(dylibs),
        command_size + len(required),
        0x80,
        0,
    )
    return header + segment + entries + required + payload


NEUTRAL_BUILDER = "kernarium@kernarium"


def kernel_image(
    release: str = KERNEL_RELEASE,
    config: str = CONFIG,
    builder: str = NEUTRAL_BUILDER,
    proc_builder: str = NEUTRAL_BUILDER,
) -> bytes:
    """A kernel image with the banner and the /proc/version format, which both name the builder."""
    return (
        b"\x7fELF"
        + b"\0" * 64
        + f"Linux version {release} ({builder}) (clang) #1 SMP\n".encode()
        + b"\0" * 8
        + f"%s version %s ({proc_builder}) (clang) %s\n".encode()
        + b"\0" * 32
        + b"IKCFG_ST"
        # No time stamp: the x86_64 check compares two images byte for byte.
        + gzip.compress(config.encode(), mtime=0)
        + b"IKCFG_ED"
        + b"\0" * 16
    )


def runtime_info(executable: str, recorded: str | None = KERNEL_RELEASE) -> bytes:
    """A runtime framework's Info.plist, recording the release of its kernel (none for None)."""
    info = {"CFBundleExecutable": executable}
    if recorded is not None:
        info["KernariumKernelRelease"] = recorded
    return plistlib.dumps(info)


def abi_identity(version: str = ABI_VERSION, fingerprint: str = ABI_FINGERPRINT) -> str:
    """kernel/common/abi/identity.env as the tree tracks it."""
    return f"DARWIN_UML_ABI_VERSION={version}\nDARWIN_UML_ABI_FINGERPRINT='{fingerprint}'\n"


def abi_record(version: str = ABI_VERSION, fingerprint: str = ABI_FINGERPRINT) -> str:
    """The lines of an accepted kernel descriptor that record the ABI it was built for."""
    return (
        f"UML_KERNEL_ARTIFACT_ABI_VERSION={version}\n"
        f"UML_KERNEL_ARTIFACT_ABI_FINGERPRINT='{fingerprint}'\n"
    )


class Fixture:
    """A repository at a commit whose artifacts are current, with a staged system and an app."""

    def __init__(self, root: Path) -> None:
        self.root = root
        self.repo = root / "repo"
        self.repo.mkdir()
        git(self.repo, "init", "-q", ".")
        write(self.repo, ".gitignore", "/.build/\n")
        write(self.repo, LIST, "# list\n" + INPUTS)
        write(self.repo, "android/lineage-24/overlay/product.mk", "PRODUCT=1\n")
        write(self.repo, "android/lineage-24/tools/publish-release.py", "# publish\n")
        write(self.repo, "android/lineage-24/README.md", "docs\n")
        write(self.repo, "kernel/common/patches/0001-one.patch", "one\n")
        write(self.repo, "kernel/mainline-6.18/patches/series/0001-two.patch", "two\n")
        write(self.repo, METADATA, f"UML_KERNEL_FINAL_TREE='{TREE}'\n")
        write(
            self.repo,
            "kernel/common/config/darwin-uml.fragment",
            "CONFIG_UML=y\nCONFIG_MODULES=n\n",
        )
        write(
            self.repo,
            "kernel/mainline-6.18/config/android.fragment",
            "# android\nCONFIG_BINDER=y\n# CONFIG_NFS_FS is not set\n",
        )
        write(
            self.repo,
            "kernel/mainline-6.18/config/android-required-builtins.txt",
            "CONFIG_BINDER\n",
        )
        write(
            self.repo,
            "kernel/mainline-6.18/config/android-forbidden-options.txt",
            "CONFIG_NFS_FS\n",
        )
        write(
            self.repo,
            "android/lineage-24/third_party/accessibility/metadata.env",
            f"TALKBACK_UPSTREAM_COMMIT='{'1' * 40}'\n",
        )
        write(
            self.repo, "dependencies/patches/talkback/series.tsv", f"# series\ntree\t{'4' * 40}\n"
        )
        self.first = commit(self.repo, "base")
        self.trees = release_inputs.object_ids(
            self.repo, release_inputs.input_paths(self.repo / LIST)
        )
        self.set_descriptors()
        self.stage()
        self.app = self.package()

    def set_descriptors(
        self,
        trees=None,
        schema: int = 7,
        kernel_tree: str = TREE,
        release_id: str = RELEASE_ID,
        root: str | None = None,
        partitions: str | None = None,
    ) -> None:
        """The accepted descriptors, committed. `root` is the root record digest a schema 8
        descriptor binds (a digest, or "none"); without it a schema 8 descriptor binds nothing."""
        trees = self.trees if trees is None else trees
        self.schema = schema
        lines = [
            f"LINEAGE24_ACCEPTED_SCHEMA={schema}",
            f"LINEAGE24_ACCEPTED_RELEASE_ID='{release_id}'",
            f"LINEAGE24_ACCEPTED_DIRECTORY_NAME='lineage24-mainline6.18-4k-{release_id}'",
        ]
        if schema >= 7:
            lines.append(f"LINEAGE24_ACCEPTED_INPUT_TREES='{release_inputs.render_trees(trees)}'")
        if root is not None:
            lines.append(f"LINEAGE24_ACCEPTED_ROOT_RECORD_SHA256='{root}'")
        if partitions is not None:
            lines.append(f"LINEAGE24_ACCEPTED_PARTITION_DIGESTS='{partitions}'")
        write(self.repo, DESCRIPTOR, "\n".join(lines) + "\n")
        write(
            self.repo,
            KERNEL_DESCRIPTOR,
            f"UML_KERNEL_ARTIFACT_RELEASE_ID='{KERNEL_ID}'\n"
            f"UML_KERNEL_ARTIFACT_RELEASE='{KERNEL_RELEASE}'\n"
            f"UML_KERNEL_ARTIFACT_FINAL_TREE='{kernel_tree}'\n" + abi_record(),
        )
        write(self.repo, ABI_IDENTITY, abi_identity())
        git(self.repo, "add", "-A")
        if git(self.repo, "status", "--porcelain"):
            commit(self.repo, "accept the artifacts")
        self.install(release_id)

    def install(
        self, release_id: str = RELEASE_ID, disk: bytes = DISK, root: dict | None = None
    ) -> Path:
        """The accepted release as install-release.py leaves it below .build/android/releases."""
        installed = (
            self.repo / ".build/android/releases" / f"lineage24-mainline6.18-4k-{release_id}"
        )
        shutil.rmtree(installed, ignore_errors=True)
        write(installed, "release-manifest.json", json.dumps(self.manifest(release_id, root=root)))
        write(installed, "guest/partition-layout.json", json.dumps(self.layout(disk)))
        return installed

    @staticmethod
    def layout(disk: bytes) -> dict:
        import hashlib

        # A whole layout of the smallest geometry the launcher's reader takes: the packaged
        # system's identity is read through it, with every refusal it has. Only the disk's digest
        # and the system partition's matter to these tests; the size is the layout's own.
        file_type = "0fc63daf-8483-4772-8e79-3d69d8477de4"
        partitions = [
            {
                "name": name,
                "start_bytes": 20480 + 4096 * index,
                "size_bytes": 4096,
                "image_bytes": 4096,
                "sha256": digest,
                "type_guid": file_type,
                "unique_guid": f"00000000-0000-4000-8000-00000000000{index}",
            }
            for index, (name, digest) in enumerate(
                (("init_boot", "11" * 32), ("recovery", "22" * 32), ("system", AOT_SYSTEM_SHA256))
            )
        ]
        return {
            "schema_version": 2,
            "sector_size": 512,
            "system_disk": {
                "size_bytes": 53248,
                "sha256": hashlib.sha256(disk).hexdigest(),
                "alignment_bytes": 4096,
                "partition_entry_count": 128,
                "disk_guid": "00000000-0000-4000-8000-0000000000ff",
                "partitions": partitions,
            },
            "data_disk": {
                "layout_version": 1,
                "alignment_bytes": 1048576,
                "partition_entry_count": 128,
                "disk_guid": "00000000-0000-4000-8000-0000000000fe",
                "trailing_free_bytes": 1048576,
                "capacity_gib": {"minimum": 4, "default": 8, "maximum": 128},
                "partitions": [
                    {
                        "name": "misc",
                        "start_bytes": 1048576,
                        "size_bytes": 1048576,
                        "type_guid": file_type,
                        "unique_guid": "00000000-0000-4000-8000-0000000000a0",
                    },
                    {
                        "name": "metadata",
                        "start_bytes": 2097152,
                        "size_bytes": 16777216,
                        "type_guid": file_type,
                        "unique_guid": "00000000-0000-4000-8000-0000000000a1",
                    },
                    {
                        "name": "userdata",
                        "start_bytes": 67108864,
                        "size_bytes": None,
                        "type_guid": file_type,
                        "unique_guid": "00000000-0000-4000-8000-0000000000a2",
                    },
                ],
            },
        }

    def manifest(self, release_id: str = RELEASE_ID, trees=None, root: dict | None = None) -> dict:
        trees = self.trees if trees is None else trees
        manifest = {
            "acceptance": "accepted",
            "schema_version": self.schema,
            "release_id": release_id,
            "outer": {"revision": "c" * 40, "dirty": False, "input_trees": trees},
        }
        if root is not None:
            manifest["root"] = root
        return manifest

    def proof_manifest(self, release_id: str = "unsigned-proof-ff1") -> dict:
        """What Andarium/scripts/stage-system-image.py --unsigned-proof stages."""
        return {
            "acceptance": "unsigned-proof",
            "release_id": release_id,
            "android": {"build_number": 29, "signed": False},
            "outer": {"revision": "c" * 40, "dirty": False},
        }

    def stage(
        self,
        release_id: str = RELEASE_ID,
        trees=None,
        disk: bytes = DISK,
        root: dict | None = None,
        root_files: dict[str, bytes] | None = None,
    ) -> Path:
        """The staged system. `root` is the manifest's root record, whose two files are written
        (the default contents, or `root_files` by path) unless root_files is given as {}."""
        staged = self.repo / ".build/andarium-system"
        shutil.rmtree(staged, ignore_errors=True)
        (staged / "guest").mkdir(parents=True)
        (staged / "boot").mkdir()
        (staged / "guest/system.img").write_bytes(disk)
        write(staged, "guest/partition-layout.json", json.dumps(self.layout(disk)))
        write(staged, "boot/kernel-command-line.txt", "init=/init\n")
        write(staged, "release-manifest.json", json.dumps(self.manifest(release_id, trees, root)))
        if root is not None:
            files = (
                root_files
                if root_files is not None
                else {root["apk"]["path"]: ROOT_APK, root["boot_image"]["path"]: ROOT_PATCHED}
            )
            for relative, payload in files.items():
                path = staged / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(payload)
        return staged

    def package(
        self,
        release: str = KERNEL_RELEASE,
        config: str = CONFIG,
        recorded: str | None = KERNEL_RELEASE,
        **builders: str,
    ) -> Path:
        app = self.root / "Andarium.app"
        shutil.rmtree(app, ignore_errors=True)
        shutil.copytree(self.repo / ".build/andarium-system", app / "andarium-system")
        framework = app / "Frameworks" / f"{FRAMEWORK}.framework"
        framework.mkdir(parents=True)
        (framework / FRAMEWORK).write_bytes(
            macho({"__uml_elf": kernel_image(release, config, **builders)})
        )
        (framework / "Info.plist").write_bytes(runtime_info(FRAMEWORK, recorded))
        self.write_info(app)
        return app

    @staticmethod
    def write_info(app: Path, **info: object) -> None:
        """The application's Info.plist, as the build writes it: no profile link and no Bluetooth usage text, the
        Face ID usage text, and an executable that loads LocalAuthentication and nothing of Bluetooth. A test that
        names its own executable writes it, and the Info.plist then names it."""
        with (app / "Info.plist").open("wb") as handle:
            plistlib.dump(
                {
                    "CFBundleName": "Andarium",
                    "CFBundleExecutable": "Andarium",
                    application_executable.FACE_ID_KEY: application_executable.FACE_ID_TEXT,
                    **info,
                },
                handle,
            )
        executable = app / "Andarium"
        if not executable.exists():
            executable.write_bytes(application_executable.executable())

    def run(
        self,
        *arguments: str,
        decision: str | None = None,
        app: bool = True,
        python: str = sys.executable,
    ):
        environment = {
            key: value for key, value in os.environ.items() if key != "PENDING_INPUTS_DECISION"
        }
        if decision is not None:
            environment["PENDING_INPUTS_DECISION"] = decision
        command = [
            python,
            "-B",
            str(SCRIPT),
            "--repository",
            str(self.repo),
            "--android-release",
            "--kernel",
            "android",
        ]
        if app:
            command += ["--app", str(self.app)]
        return subprocess.run(
            command + list(arguments),
            env=environment,
            check=False,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=120,
        )


DISK_FIXTURE = REPOSITORY / "tests/support/android/android_release_fixture.py"
_REAL_RELEASE: list[Path] = []


def real_release() -> Path:
    """A real system disk with every partition, its layout and command line, made once."""
    if not _REAL_RELEASE:
        scratch = Path(tempfile.mkdtemp(prefix="record-template."))
        atexit.register(shutil.rmtree, scratch, ignore_errors=True)
        subprocess.run(
            [
                sys.executable,
                "-B",
                str(DISK_FIXTURE),
                "--android-root",
                str(REPOSITORY / "android/lineage-24"),
                "--output",
                str(scratch),
            ],
            check=True,
            capture_output=True,
            stdin=subprocess.DEVNULL,
        )
        _REAL_RELEASE.append(scratch / "release")
    return _REAL_RELEASE[0]


class PartitionRecordTests(unittest.TestCase):
    """A release whose accepted descriptor binds its partitions is checked partition
    by partition: the records, the layouts and the staged disk."""

    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.fixture = Fixture(self.root)
        repo = self.fixture.repo
        layout = json.loads((real_release() / "guest/partition-layout.json").read_text())
        self.record = {p["name"]: p["sha256"] for p in layout["system_disk"]["partitions"]}
        self.accept()
        self.installed = (
            repo / ".build/android/releases" / f"lineage24-mainline6.18-4k-{RELEASE_ID}"
        )
        self.staged = repo / ".build/andarium-system"
        for directory in (self.installed, self.staged):
            shutil.rmtree(directory, ignore_errors=True)
            shutil.copytree(real_release(), directory)
            self.write_manifest(directory)
        self.app = self.fixture.package()

    def accept(self, schema: int = 9, record: dict | None = None, line: bool = True) -> None:
        bound = " ".join(f"{n}={d}" for n, d in sorted((record or self.record).items()))
        self.fixture.set_descriptors(schema=schema, root="none", partitions=bound if line else None)

    def manifest(self, schema: int = 9, record: dict | None = None) -> dict:
        manifest = self.fixture.manifest()
        manifest["schema_version"] = schema
        if schema >= 9:
            manifest["partitions"] = dict(self.record if record is None else record)
        return manifest

    def write_manifest(self, directory: Path, **arguments) -> None:
        write(directory, "release-manifest.json", json.dumps(self.manifest(**arguments)))

    def edit_layout(self, directory: Path, edit) -> None:
        path = directory / "guest/partition-layout.json"
        layout = json.loads(path.read_text())
        edit(layout["system_disk"])
        path.write_text(json.dumps(layout))

    def repackage(self) -> None:
        self.app = self.fixture.package()

    def run_check(self):
        return self.fixture.run(app=True)

    def passes(self, result) -> None:
        self.assertEqual(result.returncode, 0, result.stderr)

    def fails(self, result, *needles: str) -> None:
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        for needle in needles:
            self.assertIn(needle, result.stderr)

    def test_a_recorded_release_passes(self) -> None:
        self.passes(self.run_check())

    def test_a_partition_changed_in_every_copy_of_the_disk_fails(self) -> None:
        # The disk's digest moved with its bytes in the installed release, the staged
        # one and the packaged one; only the recorded partition digests did not.
        for directory in (self.installed, self.staged):
            disk = directory / "guest/system.img"
            layout = json.loads((directory / "guest/partition-layout.json").read_text())
            start = next(
                p["start_bytes"]
                for p in layout["system_disk"]["partitions"]
                if p["name"] == "vendor"
            )
            data = bytearray(disk.read_bytes())
            data[start + 11] ^= 0x5A
            disk.write_bytes(bytes(data))
            digest = hashlib.sha256(bytes(data)).hexdigest()
            self.edit_layout(directory, lambda system, digest=digest: system.update(sha256=digest))
        self.repackage()
        self.fails(self.run_check(), "does not hash to its partition layout", "vendor")

    def test_a_staged_layout_that_names_other_digests_fails(self) -> None:
        self.edit_layout(
            self.staged,
            lambda system: system["partitions"][3].update(sha256="a" * 64),
        )
        self.repackage()
        self.fails(self.run_check(), "has a partition layout that differs from its record")

    def test_a_staged_layout_that_follows_a_changed_disk_fails(self) -> None:
        # The installed layout keeps the recorded digests over a disk that no longer
        # hashes to them; the staged layout states what the disk holds. Only the
        # comparison of the staged layout with the record can refuse.
        disk = self.installed / "guest/system.img"
        layout = json.loads((self.installed / "guest/partition-layout.json").read_text())
        vendor = next(p for p in layout["system_disk"]["partitions"] if p["name"] == "vendor")
        data = bytearray(disk.read_bytes())
        data[vendor["start_bytes"] + 11] ^= 0x5A
        digest = hashlib.sha256(bytes(data)).hexdigest()
        start = vendor["start_bytes"]
        changed = hashlib.sha256(bytes(data[start : start + vendor["size_bytes"]])).hexdigest()
        for directory in (self.installed, self.staged):
            (directory / "guest/system.img").write_bytes(bytes(data))
            self.edit_layout(directory, lambda system, digest=digest: system.update(sha256=digest))
        self.edit_layout(
            self.staged,
            lambda system: next(p for p in system["partitions"] if p["name"] == "vendor").update(
                sha256=changed
            ),
        )
        self.repackage()
        self.fails(self.run_check(), "has a partition layout that differs from its record")

    def test_a_record_the_descriptor_does_not_bind_fails(self) -> None:
        other = {**self.record, "product": "a" * 64}
        self.write_manifest(self.staged, record=other)
        self.repackage()
        self.fails(self.run_check(), "records partitions the accepted descriptor does not bind")
        self.write_manifest(self.staged)
        self.write_manifest(self.installed, record=other)
        self.repackage()
        self.fails(self.run_check(), "records partitions the accepted descriptor does not bind")

    def test_a_record_that_lacks_a_partition_fails(self) -> None:
        for name in self.record:
            with self.subTest(name):
                lacking = {key: value for key, value in self.record.items() if key != name}
                self.write_manifest(self.installed, record=lacking)
                self.fails(self.run_check(), f"missing: {name}")

    def test_an_installed_layout_that_differs_from_its_record_fails(self) -> None:
        self.edit_layout(
            self.installed,
            lambda system: system["partitions"].pop(),
        )
        self.fails(self.run_check(), "the partition layout lacks odm")

    def test_the_release_and_the_descriptor_are_of_one_schema(self) -> None:
        self.accept(schema=8, line=False)
        self.write_manifest(self.installed)
        self.fails(self.run_check(), "admits no partition digests")
        self.accept(schema=9)
        for directory in (self.installed, self.staged):
            self.write_manifest(directory, schema=8)
        self.repackage()
        self.fails(self.run_check(), "but the release is 8")

    def test_an_older_descriptor_accepts_only_its_own_schema(self) -> None:
        self.accept(schema=8, line=False)
        # Accepting reinstalls a stand-in release; the check below wants the real one.
        shutil.copytree(self.staged, self.installed, dirs_exist_ok=True)
        for version in (8, 7, 8.0, 9.0, "8", None):
            with self.subTest(version=version):
                for directory in (self.installed, self.staged):
                    manifest = {**self.manifest(schema=8), "schema_version": version}
                    write(directory, "release-manifest.json", json.dumps(manifest))
                self.repackage()
                if type(version) is int and version == 8:
                    self.passes(self.run_check())
                else:
                    self.fails(self.run_check(), "the accepted descriptor is schema 8")


class CheckTests(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.fixture = Fixture(self.root)
        self.repo = self.fixture.repo

    def passes(self, result) -> None:
        self.assertEqual(result.returncode, 0, result.stderr)

    def fails(self, result, *needles: str) -> None:
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        for needle in needles:
            self.assertIn(needle, result.stderr)

    def test_current_artifacts_pass(self) -> None:
        result = self.fixture.run()
        self.passes(result)
        self.assertIn("input paths are the ones on this commit", result.stdout)
        self.passes(self.fixture.run(app=False))

    def test_runs_on_the_system_python(self) -> None:
        # Xcode's PATH reaches /usr/bin/python3 first, which is older than the tools.
        if not Path("/usr/bin/python3").exists():
            self.skipTest("no /usr/bin/python3")
        self.passes(self.fixture.run(python="/usr/bin/python3"))

    def test_a_changed_input_names_the_path_and_the_commits(self) -> None:
        write(self.repo, "android/lineage-24/overlay/product.mk", "PRODUCT=2\n")
        commit(self.repo, "overlay: change the product")
        write(self.repo, "android/lineage-24/overlay/more.mk", "MORE=1\n")
        commit(self.repo, "overlay: add more")
        result = self.fixture.run()
        self.fails(
            result,
            RELEASE_ID,
            "android/lineage-24/overlay changed",
            "overlay: change the product",
            "overlay: add more",
            "PENDING_INPUTS_DECISION=" + RELEASE_ID,
        )
        self.assertNotIn("publish-release.py changed", result.stderr)

    def test_a_source_the_image_builds_is_an_input_of_the_release(self) -> None:
        # TalkBack and eSpeak NG are built by the image build, so their pins and
        # series decide the release as any other input does.
        for path, text, name in (
            (
                "android/lineage-24/third_party/accessibility/metadata.env",
                f"TALKBACK_UPSTREAM_COMMIT='{'9' * 40}'\n",
                "android/lineage-24/third_party",
            ),
            (
                "dependencies/patches/talkback/series.tsv",
                f"# series\ntree\t{'6' * 40}\n",
                "dependencies/patches/talkback",
            ),
        ):
            with self.subTest(path):
                original = (self.repo / path).read_text()
                write(self.repo, path, text)
                commit(self.repo, f"change {path}")
                self.fails(self.fixture.run(), RELEASE_ID, f"{name} changed")
                write(self.repo, path, original)
                commit(self.repo, f"restore {path}")
                self.passes(self.fixture.run())

    def test_an_excluded_path_changes_nothing(self) -> None:
        write(self.repo, "android/lineage-24/README.md", "more docs\n")
        commit(self.repo, "docs")
        self.passes(self.fixture.run())

    def test_a_dirty_input_fails_and_no_decision_covers_it(self) -> None:
        write(self.repo, "android/lineage-24/overlay/product.mk", "PRODUCT=dirty\n")
        for decision in (None, RELEASE_ID):
            self.fails(
                self.fixture.run(decision=decision),
                "uncommitted",
                "android/lineage-24/overlay/product.mk",
            )
        git(self.repo, "checkout", "-q", "--", "android/lineage-24/overlay/product.mk")
        write(self.repo, "android/lineage-24/overlay/untracked.mk", "NEW=1\n")
        self.fails(self.fixture.run(decision=RELEASE_ID), "untracked.mk")
        (self.repo / "android/lineage-24/overlay/untracked.mk").unlink()
        write(self.repo, "kernel/common/config/darwin-uml.fragment", "CONFIG_UML=n\n")
        self.fails(self.fixture.run(decision=KERNEL_ID), "darwin-uml.fragment")

    def test_a_staged_release_that_is_not_the_accepted_one_fails(self) -> None:
        self.fixture.stage("20260101-los24-r1")
        result = self.fixture.run(app=False, decision=RELEASE_ID)
        self.fails(result, "20260101-los24-r1", "not the accepted " + RELEASE_ID)
        self.fixture.stage()
        self.fixture.stage(trees={**self.fixture.trees, "android/lineage-24/overlay": "d" * 40})
        self.fails(self.fixture.run(app=False), "input trees that differ")

    def test_a_staged_unsigned_proof_fails_by_name_and_no_decision_covers_it(self) -> None:
        # The proof's own release ID, and the accepted one with the accepted
        # input trees (a proof that took everything but its acceptance).
        for release_id in ("unsigned-proof-ff1", RELEASE_ID):
            with self.subTest(release_id):
                staged = self.fixture.stage()
                manifest = self.fixture.proof_manifest(release_id)
                if release_id == RELEASE_ID:
                    manifest["outer"]["input_trees"] = self.fixture.trees
                (staged / "release-manifest.json").write_text(json.dumps(manifest))
                for decision in (None, RELEASE_ID, f"{release_id},{KERNEL_ID}"):
                    for app in (False, True):
                        if app:
                            self.fixture.app = self.fixture.package()
                        result = self.fixture.run(app=app, decision=decision)
                        self.fails(
                            result,
                            "the staged system",
                            "an unsigned proof image",
                            "without --unsigned-proof",
                        )
        # Staging the accepted release again passes.
        self.fixture.stage()
        self.fixture.app = self.fixture.package()
        self.passes(self.fixture.run())

    def test_a_packaged_unsigned_proof_fails_though_the_staged_system_is_accepted(self) -> None:
        (self.fixture.app / "andarium-system/release-manifest.json").write_text(
            json.dumps(self.fixture.proof_manifest())
        )
        result = self.fixture.run(decision=RELEASE_ID)
        self.fails(result, "the packaged system", "an unsigned proof image")
        self.assertNotIn("the staged system", result.stderr)

    def with_root(self, installed: dict | None = None, **staged) -> None:
        """The accepted release carries root files (`installed`, the default record), and the
        staged and the packaged system are the staged ones given."""
        record = root_record() if installed is None else installed
        self.fixture.set_descriptors(schema=8, root=magisk_image.root_record_digest(record))
        self.fixture.install(root=record)
        self.fixture.stage(**{"root": record, **staged})
        self.fixture.app = self.fixture.package()

    def test_the_root_files_of_the_accepted_release_pass(self) -> None:
        self.with_root()
        self.passes(self.fixture.run())
        # A release without them, staged without them, passes as before: under a
        # descriptor that binds no root record, and under a schema 7 one.
        for descriptor in (dict(schema=8, root="none"), dict(schema=7)):
            with self.subTest(**descriptor):
                self.fixture.set_descriptors(**descriptor)
                self.fixture.stage()
                self.fixture.app = self.fixture.package()
                self.passes(self.fixture.run())

    def test_a_staged_system_without_the_root_files_of_the_accepted_release_fails(self) -> None:
        self.with_root(root=None)
        self.fails(
            self.fixture.run(app=False, decision=RELEASE_ID),
            "the staged system",
            "lacks the Magisk root files of the accepted release",
        )
        self.fails(
            self.fixture.run(decision=RELEASE_ID),
            "the packaged system",
            "lacks the Magisk root files of the accepted release",
        )

    def test_a_staged_system_with_root_files_the_accepted_release_lacks_fails(self) -> None:
        self.fixture.install()
        self.fixture.stage(root=root_record())
        self.fixture.app = self.fixture.package()
        self.fails(
            self.fixture.run(decision=RELEASE_ID),
            "carries Magisk root files the accepted release does not",
        )

    def test_a_root_record_that_differs_from_the_accepted_releases_fails(self) -> None:
        for label, record in (
            ("another APK", root_record(apk=b"another apk")),
            ("another patched image", root_record(patched=b"another patched image")),
            ("another version", root_record(version="v31.2")),
        ):
            with self.subTest(label):
                self.with_root(
                    root=record,
                    root_files={
                        record["apk"]["path"]: ROOT_APK,
                        record["boot_image"]["path"]: ROOT_PATCHED,
                    },
                )
                self.fails(
                    self.fixture.run(decision=RELEASE_ID),
                    "records root files that differ from the Magisk root files of the accepted release",
                )

    def test_a_root_file_that_is_not_the_recorded_one_fails_staged_and_packaged(self) -> None:
        record = root_record()
        self.with_root()
        (self.repo / ".build/andarium-system" / record["apk"]["path"]).write_bytes(b"changed")
        self.fails(
            self.fixture.run(app=False, decision=RELEASE_ID),
            "the staged system",
            "has a root file that is not the accepted release's: root/Magisk-v31.1.apk",
        )
        self.with_root()
        (self.fixture.app / "andarium-system" / record["boot_image"]["path"]).write_bytes(
            b"changed"
        )
        result = self.fixture.run(decision=RELEASE_ID)
        self.fails(
            result,
            "the packaged system",
            "root file that is not the accepted release's: root/init_boot-magisk.img",
        )
        self.assertNotIn("the staged system", result.stderr)
        self.with_root()
        (self.repo / ".build/andarium-system" / record["apk"]["path"]).unlink()
        self.fails(
            self.fixture.run(app=False, decision=RELEASE_ID),
            "root file that is not the accepted release's",
        )

    def test_root_files_must_be_real_files_and_the_only_ones_staged_and_packaged(self) -> None:
        # Not only a regular extra file: a directory, a pipe and a link are as much
        # more than the two files, and a root/ that is a link hides what it holds.
        def link_root(root):
            (root.parent / "root.real").mkdir()
            for child in list(root.iterdir()):
                child.rename(root.parent / "root.real" / child.name)
            root.rmdir()
            root.symlink_to("root.real")

        for label, change, message in (
            (
                "an empty directory",
                lambda root: (root / "empty").mkdir(),
                "holds root files the accepted release does not",
            ),
            (
                "a pipe",
                lambda root: os.mkfifo(root / "pipe"),
                "holds root files the accepted release does not",
            ),
            (
                "a link",
                lambda root: (root / "link").symlink_to("init_boot-magisk.img"),
                "holds root files the accepted release does not",
            ),
            ("root/ as a link", link_root, "root/ that is not a real directory"),
        ):
            for packaged in (False, True):
                with self.subTest(label, packaged=packaged):
                    self.with_root()
                    held = (
                        (self.fixture.app / "andarium-system" / "root")
                        if packaged
                        else (self.repo / ".build/andarium-system/root")
                    )
                    change(held)
                    result = (
                        self.fixture.run(decision=RELEASE_ID)
                        if packaged
                        else self.fixture.run(app=False, decision=RELEASE_ID)
                    )
                    self.fails(
                        result, "the packaged system" if packaged else "the staged system", message
                    )

    def test_an_installed_reference_whose_guest_is_a_link_is_not_read(self) -> None:
        # The installed accepted release is the reference of every digest the checks
        # compare. Its layout is not read through a linked guest/, whatever it holds.
        installed = self.fixture.install()
        (installed / "guest").rename(installed / "guest.real")
        (installed / "guest").symlink_to("guest.real")
        self.fails(
            self.fixture.run(app=False, decision=RELEASE_ID),
            "the installed accepted release has a guest/ that is not a real directory",
        )

    def test_a_system_directory_that_is_a_link_is_refused_staged_and_packaged(self) -> None:
        # A package is moved, and what a link points to stays behind: the system
        # directory and what the checks read below it must be real directories, and
        # that is checked before the first of them is read.
        def link(directory: Path) -> None:
            real = directory.with_name(directory.name + ".real")
            directory.rename(real)
            directory.symlink_to(real)

        staged = self.repo / ".build/andarium-system"
        packaged = lambda: self.fixture.app / "andarium-system"  # noqa: E731
        for label, find, message in (
            ("the packaged system", packaged, "is not a real directory"),
            ("the staged system", lambda: staged, "is not a real directory"),
            (
                "the packaged system",
                lambda: packaged() / "guest",
                "has a guest/ that is not a real directory",
            ),
            (
                "the staged system",
                lambda: staged / "boot",
                "has a boot/ that is not a real directory",
            ),
        ):
            with self.subTest(label=label, message=message):
                for leftover in (
                    staged,
                    staged.with_name("andarium-system.real"),
                    self.fixture.app,
                ):
                    if leftover.is_symlink():
                        leftover.unlink()
                    elif leftover.exists():
                        shutil.rmtree(leftover)
                self.with_root()
                link(find())
                result = (
                    self.fixture.run(decision=RELEASE_ID)
                    if label == "the packaged system"
                    else self.fixture.run(app=False, decision=RELEASE_ID)
                )
                self.fails(result, label, message)

    def test_the_installed_root_record_is_the_one_the_descriptor_binds(self) -> None:
        # A schema 8 descriptor names the digest of the reviewed root record, or none.
        # The installed release is the reference of the check, so it must be that one.
        record = root_record()
        self.with_root()
        other = root_record(apk=b"another apk")
        for bound, accepted in (
            (magisk_image.root_record_digest(record), True),
            ("none", False),
            (magisk_image.root_record_digest(other), False),
        ):
            with self.subTest(bound=bound[:8]):
                self.fixture.set_descriptors(schema=8, root=bound)
                self.fixture.install(root=record)
                result = self.fixture.run(app=False, decision=RELEASE_ID)
                if accepted:
                    self.passes(result)
                else:
                    self.fails(result, "root record is not the one the accepted descriptor binds")

    def test_a_descriptor_of_schema_6_or_7_admits_no_root_files(self) -> None:
        # The descriptor of a release without root files names none, so one release
        # with them and one without cannot both pass under it.
        record = root_record()
        for schema in (6, 7):
            with self.subTest(schema=schema):
                self.fixture.set_descriptors(schema=schema)
                self.fixture.install(root=record)
                self.fixture.stage(root=record)
                self.fixture.app = self.fixture.package()
                self.fails(
                    self.fixture.run(decision=RELEASE_ID),
                    f"descriptor is schema {schema}",
                    "admits no root files",
                )
        # A release without them still passes under a schema 7 descriptor.
        self.fixture.set_descriptors(schema=7)
        self.fixture.stage()
        self.fixture.app = self.fixture.package()
        self.passes(self.fixture.run())

    def test_a_schema_8_descriptor_must_bind_the_root_record_or_its_absence(self) -> None:
        record = root_record()
        for label, installed in (
            ("a release with root files", record),
            ("a release without", None),
        ):
            with self.subTest(label):
                self.fixture.set_descriptors(schema=8)
                self.fixture.install(root=installed)
                self.fixture.stage(root=installed)
                self.fixture.app = self.fixture.package()
                self.fails(self.fixture.run(decision=RELEASE_ID), "binds no root record")

    def test_a_root_file_no_record_declares_fails(self) -> None:
        self.with_root()
        (self.repo / ".build/andarium-system/root/extra.bin").write_bytes(b"x")
        self.fails(
            self.fixture.run(app=False, decision=RELEASE_ID),
            "holds root files the accepted release does not",
        )
        # A root/ directory in a system whose release has no root files.
        self.fixture.set_descriptors()
        self.fixture.stage()
        (self.repo / ".build/andarium-system/root").mkdir()
        (self.repo / ".build/andarium-system/root/init_boot-magisk.img").write_bytes(ROOT_PATCHED)
        self.fails(
            self.fixture.run(app=False, decision=RELEASE_ID),
            "holds a root/ its manifest records no root files for",
        )

    def test_a_proof_is_reported_as_a_proof_and_not_for_its_root_files(self) -> None:
        self.with_root()
        staged = self.repo / ".build/andarium-system"
        manifest = self.fixture.proof_manifest()
        manifest["root"] = root_record(apk=b"another apk")
        (staged / "release-manifest.json").write_text(json.dumps(manifest))
        result = self.fixture.run(app=False, decision=RELEASE_ID)
        self.fails(result, "an unsigned proof image")
        self.assertNotIn("root files", result.stderr)

    def test_a_manifest_that_is_not_marked_accepted_fails(self) -> None:
        for acceptance in ("candidate", None):
            with self.subTest(acceptance):
                manifest = self.fixture.manifest()
                if acceptance is None:
                    del manifest["acceptance"]
                else:
                    manifest["acceptance"] = acceptance
                (self.repo / ".build/andarium-system/release-manifest.json").write_text(
                    json.dumps(manifest)
                )
                self.fails(
                    self.fixture.run(app=False, decision=RELEASE_ID),
                    "not an accepted release",
                    f"acceptance {acceptance!r}",
                )

    def test_an_accepted_manifest_over_another_disk_fails_staged_and_packaged(self) -> None:
        # A mixed staging directory: the accepted release's manifest and input
        # trees, another system disk (a proof's) and a layout that names it.
        proof_disk = b"another system disk" * 100
        self.fixture.stage(disk=proof_disk)
        for app in (False, True):
            if app:
                self.fixture.app = self.fixture.package()
            result = self.fixture.run(app=app, decision=RELEASE_ID)
            self.fails(result, "the system disk of the staged system", "not the accepted release's")
        # The staged system is the accepted one and the packaged one is not.
        self.fixture.stage()
        self.fixture.app = self.fixture.package()
        (self.fixture.app / "andarium-system/guest/system.img").write_bytes(proof_disk)
        (self.fixture.app / "andarium-system/guest/partition-layout.json").write_text(
            json.dumps(self.fixture.layout(proof_disk))
        )
        self.fails(
            self.fixture.run(decision=RELEASE_ID),
            "guest/partition-layout.json is not the staged one",
        )
        # Both, with a layout that agrees with its disk, as a repackaging would leave them.
        self.fixture.stage(disk=proof_disk)
        self.fixture.app = self.fixture.package()
        self.fails(self.fixture.run(decision=RELEASE_ID), "the system disk of the staged system")
        self.fixture.stage()
        self.fixture.app = self.fixture.package()
        self.passes(self.fixture.run())

    def test_the_accepted_release_must_be_installed_to_tie_the_disk_to_it(self) -> None:
        shutil.rmtree(self.repo / ".build/android/releases")
        for app in (False, True):
            result = self.fixture.run(app=app, decision=RELEASE_ID)
            self.fails(result, "is not installed here", "install-release.py")
        # What is installed under the accepted directory name must be the accepted release.
        installed = self.fixture.install()
        write(
            installed,
            "release-manifest.json",
            json.dumps(self.fixture.manifest("20260101-los24-r1")),
        )
        self.fails(self.fixture.run(app=False), "is not the accepted " + RELEASE_ID)
        manifest = self.fixture.manifest()
        manifest["acceptance"] = "unsigned-proof"
        write(installed, "release-manifest.json", json.dumps(manifest))
        self.fails(self.fixture.run(app=False), "not marked accepted")
        self.fixture.install()
        self.passes(self.fixture.run())

    def test_an_installed_layout_without_a_usable_digest_is_an_error_not_a_skipped_check(
        self,
    ) -> None:
        installed = self.fixture.install()
        layout = installed / "guest/partition-layout.json"
        digest = json.loads(layout.read_text())["system_disk"]["sha256"]
        self.assertNotEqual(digest, digest.upper())
        unusable = "names no usable system disk digest"
        cases = {
            "null": ({"system_disk": {"sha256": None}}, unusable),
            "empty": ({"system_disk": {"sha256": ""}}, unusable),
            "short": ({"system_disk": {"sha256": digest[:63]}}, unusable),
            "long": ({"system_disk": {"sha256": digest + "0"}}, unusable),
            "uppercase": ({"system_disk": {"sha256": digest.upper()}}, unusable),
            "not hexadecimal": ({"system_disk": {"sha256": "g" * 64}}, unusable),
            "number": ({"system_disk": {"sha256": 12}}, unusable),
            "list": ({"system_disk": {"sha256": [digest]}}, unusable),
            "no digest": ({"system_disk": {}}, "is not installed here"),
            "no system disk": ({"schema_version": 2}, "is not installed here"),
            "system disk null": ({"system_disk": None}, "is not installed here"),
        }
        for label, (content, needle) in cases.items():
            layout.write_text(json.dumps(content))
            for app in (False, True):
                with self.subTest(label, app=app):
                    self.fails(self.fixture.run(app=app, decision=RELEASE_ID), needle)
        # A usable digest checks again, whatever the staged disk says.
        self.fixture.install()
        self.passes(self.fixture.run())

    def test_a_descriptor_without_a_directory_name_fails(self) -> None:
        text = (self.repo / DESCRIPTOR).read_text()
        write(
            self.repo,
            DESCRIPTOR,
            "".join(line for line in text.splitlines(True) if "DIRECTORY_NAME" not in line),
        )
        commit(self.repo, "drop the directory name")
        self.fails(self.fixture.run(app=False), "names no release directory")

    def test_a_repeated_json_key_in_a_manifest_or_a_layout_is_refused(self) -> None:
        staged = self.repo / ".build/andarium-system"
        manifest = (staged / "release-manifest.json").read_text()
        layout = (staged / "guest/partition-layout.json").read_text()
        installed = (
            self.repo / ".build/android/releases" / f"lineage24-mainline6.18-4k-{RELEASE_ID}"
        )
        cases = (
            (
                staged / "release-manifest.json",
                manifest,
                manifest[:-1] + ', "acceptance": "unsigned-proof"}',
                "repeats the key acceptance",
            ),
            (
                staged / "guest/partition-layout.json",
                layout,
                layout[:-1] + ', "schema_version": 1}',
                "repeats the key schema_version",
            ),
            (
                installed / "release-manifest.json",
                manifest,
                manifest[:-1] + ', "release_id": "x"}',
                "repeats the key release_id",
            ),
        )
        for path, original, doubled, message in cases:
            with self.subTest(path.name):
                path.write_text(doubled)
                result = self.fixture.run(app=False, decision=RELEASE_ID)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn(message, result.stderr)
                path.write_text(original)
        # The packaged copies too, which must also equal the staged ones.
        self.fixture.app = self.fixture.package()
        packaged = self.fixture.app / "andarium-system/guest/partition-layout.json"
        (staged / "guest/partition-layout.json").write_text(layout[:-1] + ', "schema_version": 2}')
        packaged.write_text(layout[:-1] + ', "schema_version": 2}')
        self.fails(self.fixture.run(decision=RELEASE_ID), "repeats the key schema_version")
        (staged / "guest/partition-layout.json").write_text(layout)
        packaged.write_text(layout)
        self.passes(self.fixture.run())

    def test_a_missing_staged_system_fails(self) -> None:
        shutil.rmtree(self.repo / ".build/andarium-system")
        self.fails(self.fixture.run(app=False), "no release-manifest.json")

    def test_a_packaged_release_that_is_not_the_staged_one_fails(self) -> None:
        (self.fixture.app / "andarium-system/release-manifest.json").write_text(
            json.dumps(self.fixture.manifest("20260101-los24-r1"))
        )
        self.fails(self.fixture.run(decision=RELEASE_ID), "packaged system", "20260101-los24-r1")

    def test_a_packaged_system_disk_that_differs_from_its_layout_fails(self) -> None:
        (self.fixture.app / "andarium-system/guest/system.img").write_bytes(b"other bytes")
        self.fails(self.fixture.run(decision=RELEASE_ID), "packaged system disk")

    def test_a_descriptor_without_trees_is_unverifiable_and_a_decision_names_its_id(self) -> None:
        self.fixture.set_descriptors(schema=6)
        self.fixture.stage()
        self.fixture.app = self.fixture.package()
        self.fails(self.fixture.run(), "records no input trees", "cannot be checked")
        wrong = self.fixture.run(decision="20260101-los24-r1")
        self.fails(
            wrong, "records no input trees", "names 20260101-los24-r1, which has no pending change"
        )
        right = self.fixture.run(decision=RELEASE_ID)
        self.passes(right)
        self.assertIn("warning:", right.stderr)
        self.assertIn("the archive will not carry it", right.stderr)

    def test_a_decision_covers_one_artifact_and_by_exact_id(self) -> None:
        write(self.repo, "android/lineage-24/tools/publish-release.py", "# changed\n")
        commit(self.repo, "publish: write another field")
        for decision in (RELEASE_ID + "x", "x" + RELEASE_ID, RELEASE_ID[:-1], "", KERNEL_ID):
            self.fails(self.fixture.run(decision=decision), "publish-release.py changed")
        for decision in (RELEASE_ID, f"{KERNEL_ID},{RELEASE_ID}", f"  {RELEASE_ID}\t{KERNEL_ID} "):
            result = self.fixture.run(decision=decision)
            self.passes(result)
            self.assertIn("publish: write another field", result.stderr)
        # The build setting spelling is the flag's.
        self.passes(self.fixture.run("--decision", RELEASE_ID))

    def test_a_decision_for_a_release_does_not_cover_the_next_one(self) -> None:
        write(self.repo, "android/lineage-24/overlay/product.mk", "PRODUCT=2\n")
        commit(self.repo, "overlay: change")
        self.fails(self.fixture.run(decision=RELEASE_ID[:-2] + "98"), "overlay changed")
        self.passes(self.fixture.run(decision=RELEASE_ID))
        # The next release, accepted from a build that missed the change, is a
        # different artifact: the decision about the earlier ID covers nothing.
        later = "20261202-los24-r100"
        self.fixture.set_descriptors(release_id=later)
        self.fixture.stage(later)
        self.fixture.app = self.fixture.package()
        result = self.fixture.run(decision=RELEASE_ID)
        self.fails(
            result, later, "overlay changed", f"names {RELEASE_ID}, which has no pending change"
        )
        self.passes(self.fixture.run(decision=later))

    def test_the_list_changing_is_reported(self) -> None:
        write(
            self.repo,
            LIST,
            "# list\n"
            + INPUTS.replace(
                "excluded\tandroid/lineage-24/README.md\tdocumentation",
                "input\tandroid/lineage-24/README.md\tnow an input",
            ),
        )
        commit(self.repo, "list: README becomes an input")
        self.fails(self.fixture.run(), "android/lineage-24/README.md is an input now")
        write(
            self.repo,
            LIST,
            "# list\n"
            + INPUTS.replace("input\tandroid/lineage-24/overlay\tthe product tree\n", ""),
        )
        commit(self.repo, "list: overlay is no longer an input")
        self.fails(self.fixture.run(), "android/lineage-24/overlay is no longer an input")

    def test_a_removed_input_is_reported(self) -> None:
        git(self.repo, "rm", "-q", "-r", "android/lineage-24/overlay")
        commit(self.repo, "overlay: remove")
        self.fails(self.fixture.run(), "android/lineage-24/overlay was removed")

    def test_a_recorded_tree_that_is_in_no_history_is_said_so(self) -> None:
        self.fixture.set_descriptors(
            trees={**self.fixture.trees, "android/lineage-24/overlay": "e" * 40}
        )
        self.fixture.stage(trees={**self.fixture.trees, "android/lineage-24/overlay": "e" * 40})
        self.fixture.app = self.fixture.package()
        self.fails(self.fixture.run(), "android/lineage-24/overlay changed", "is not in the last")

    def test_a_directory_that_is_not_a_work_tree_fails(self) -> None:
        plain = self.root / "plain"
        plain.mkdir()
        result = subprocess.run(
            [sys.executable, "-B", str(SCRIPT), "--repository", str(plain), "--android-release"],
            capture_output=True,
            text=True,
            check=False,
            stdin=subprocess.DEVNULL,
            timeout=60,
        )
        self.fails(result, "not a Git work tree")

    def test_a_kernel_behind_its_series_names_the_changed_paths(self) -> None:
        write(self.repo, "kernel/common/patches/0002-three.patch", "three\n")
        write(self.repo, METADATA, f"UML_KERNEL_FINAL_TREE='{OTHER_TREE}'\n")
        commit(self.repo, "kernel: add a shared topic")
        result = self.fixture.run()
        self.fails(
            result,
            KERNEL_ID,
            "behind its patch series",
            METADATA,
            "0002-three.patch",
            "kernel: add a shared topic",
        )
        self.assertEqual(self.fixture.run(decision=RELEASE_ID).returncode, 1)
        self.passes(self.fixture.run(decision=KERNEL_ID))
        self.assertIn("kernel: add a shared topic", self.fixture.run(decision=KERNEL_ID).stderr)

    def test_a_kernel_tree_missing_from_the_history_is_said_so(self) -> None:
        self.fixture.set_descriptors(kernel_tree="f" * 40)
        self.fails(self.fixture.run(app=False), "behind its patch series", "is not in the last")

    def test_a_packaged_kernel_that_is_not_the_accepted_one_fails_whatever_the_decision(
        self,
    ) -> None:
        self.fixture.app = self.fixture.package(release="6.18.98-gdeadbeef0000")
        self.fails(
            self.fixture.run(decision=f"{RELEASE_ID} {KERNEL_ID}"),
            "6.18.98-gdeadbeef0000",
            KERNEL_RELEASE,
            "package the frameworks",
        )

    def test_a_packaged_kernel_built_as_another_user_or_host_fails_whatever_the_decision(
        self,
    ) -> None:
        # The build user and host are personal values: the verdict says that
        # the pair is wrong and never repeats it.
        cases = {
            "banner user": {"builder": "qzxuser@kernarium"},
            "banner host": {"builder": "kernarium@qzxhost"},
            "banner pair": {"builder": "qzxuser@qzxhost"},
            "proc format": {"proc_builder": "qzxuser@qzxhost"},
        }
        for label, builders in cases.items():
            with self.subTest(label):
                self.fixture.app = self.fixture.package(**builders)
                result = self.fixture.run(decision=f"{RELEASE_ID} {KERNEL_ID}")
                self.fails(result, NEUTRAL_BUILDER, "build-kernel.sh")
                self.assertNotIn("qzx", result.stdout + result.stderr)

    def test_a_runtime_that_records_no_or_another_kernel_release_fails_whatever_the_decision(
        self,
    ) -> None:
        # The applications name the kernel from the record, so a right banner
        # does not stand in for it.
        for recorded, named in (
            ("6.18.98-gdeadbeef0000", "6.18.98-gdeadbeef0000"),
            ("6.18.99", "6.18.99"),
            ("", "none"),
            (None, "none"),
        ):
            with self.subTest(recorded=recorded):
                self.fixture.app = self.fixture.package(recorded=recorded)
                self.fails(
                    self.fixture.run(decision=f"{RELEASE_ID} {KERNEL_ID}"),
                    "does not record the kernel release",
                    f"recorded in its Info.plist: {named}; accepted: {KERNEL_RELEASE}",
                )

    def test_a_missing_runtime_framework_fails(self) -> None:
        shutil.rmtree(self.fixture.app / "Frameworks")
        self.fails(self.fixture.run(decision=KERNEL_ID), f"embeds no {FRAMEWORK}")

    def test_a_packaged_kernel_configuration_behind_its_fragments_is_pending(self) -> None:
        stale = CONFIG.replace("CONFIG_BINDER=y", "# CONFIG_BINDER is not set")
        self.fixture.app = self.fixture.package(config=stale)
        write(
            self.repo,
            "kernel/mainline-6.18/config/android.fragment",
            "CONFIG_BINDER=y\n# CONFIG_NFS_FS is not set\nCONFIG_HZ=250\n",
        )
        commit(self.repo, "config: tick at 250 Hz")
        result = self.fixture.run()
        self.fails(
            result,
            "configuration is behind its fragments",
            "CONFIG_BINDER",
            "CONFIG_HZ: ",
            "requests 250",
            "config: tick at 250 Hz",
        )
        self.passes(self.fixture.run(decision=KERNEL_ID))

    def test_a_required_or_forbidden_symbol_of_the_product_is_checked(self) -> None:
        write(
            self.repo,
            "kernel/mainline-6.18/config/android-required-builtins.txt",
            "CONFIG_BINDER\nCONFIG_NEWLY_REQUIRED\n",
        )
        write(
            self.repo,
            "kernel/mainline-6.18/config/android-forbidden-options.txt",
            "CONFIG_NFS_FS\nCONFIG_UML\n",
        )
        commit(self.repo, "policy: a new required builtin")
        self.fails(self.fixture.run(), "CONFIG_NEWLY_REQUIRED", "CONFIG_UML")

    def test_the_last_fragment_that_names_a_symbol_owns_it(self) -> None:
        write(
            self.repo,
            "kernel/mainline-6.18/config/android.fragment",
            "CONFIG_MODULES=y\nCONFIG_BINDER=y\n# CONFIG_NFS_FS is not set\n",
        )
        commit(self.repo, "config: product overrides the shared policy")
        self.fails(self.fixture.run(), "CONFIG_MODULES", "android.fragment requests y")

    def test_a_kernel_without_a_configuration_fails(self) -> None:
        image = b"\x7fELF" + f"Linux version {KERNEL_RELEASE} ({NEUTRAL_BUILDER}) #1\n".encode()
        (self.fixture.app / "Frameworks" / f"{FRAMEWORK}.framework" / FRAMEWORK).write_bytes(
            macho({"__uml_elf": image})
        )
        self.fails(self.fixture.run(decision=KERNEL_ID), "carries no configuration")

    def test_a_runtime_without_a_kernel_image_fails(self) -> None:
        (self.fixture.app / "Frameworks" / f"{FRAMEWORK}.framework" / FRAMEWORK).write_bytes(
            macho({"__other": b"x"})
        )
        self.fails(self.fixture.run(decision=KERNEL_ID), "carries no __uml_elf")

    def test_naming_no_artifact_is_refused(self) -> None:
        result = subprocess.run(
            [sys.executable, "-B", str(SCRIPT), "--repository", str(self.repo)],
            capture_output=True,
            text=True,
            check=False,
            stdin=subprocess.DEVNULL,
            timeout=60,
        )
        self.assertEqual(result.returncode, 2)


AOT_DESCRIPTOR = release_artifact.ACCEPTED_DESCRIPTOR
AOT_DIRECTORY = f"lineage24-mainline6.18-4k-{RELEASE_ID}"
AOT_FRAMEWORK = "UmlArm64Aot"
ACKNOWLEDGEMENTS = "Andarium/Andarium/Shared/Acknowledgements.json"
GENERATOR = "Andarium/scripts/acknowledgements.py"
NOTICE = "Copyright (c) 2020 The Authors\n\nPermission is granted to anyone to use this library.\n"


def licences_of(notice: str) -> dict:
    """The licences.json of an artifact whose one library states `notice`."""
    return {
        "release_id": RELEASE_ID,
        "libraries": [
            {
                "path": "/system/lib64/libz.so",
                "labels": [],
                "notices": [{"id": "n1", "text": notice}],
            }
        ],
    }


def aot_blob(
    manifest_sha256: str,
    release_id: str = RELEASE_ID,
    filler: int = 1,
    system_sha256: str = AOT_SYSTEM_SHA256,
) -> bytes:
    """A blob of the layout rewrite.py gives one (verify reads its libraries
    and tables), with the release it names; `filler` makes two differ."""
    blob = layout_blob(filler)
    blob[
        release_artifact.BLOB_RELEASE_ID_OFFSET : release_artifact.BLOB_RELEASE_ID_OFFSET
        + len(release_id)
    ] = release_id.encode()
    blob[
        release_artifact.BLOB_MANIFEST_SHA256_OFFSET : release_artifact.BLOB_MANIFEST_SHA256_OFFSET
        + 32
    ] = bytes.fromhex(manifest_sha256)
    blob[
        release_artifact.BLOB_SYSTEM_SHA256_OFFSET : release_artifact.BLOB_SYSTEM_SHA256_OFFSET + 32
    ] = bytes.fromhex(system_sha256)
    return bytes(blob)


class AotTests(unittest.TestCase):
    """--aot: the framework an archive packages is the accepted artifact, and only when the switch says so."""

    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.fixture = Fixture(self.root)
        self.repo = self.fixture.repo
        for index, relative in enumerate(release_artifact.GENERATOR_INPUTS):
            write(self.repo, relative, f"generator input {index}\n")
        write(self.repo, "tools/aot/rewrite.py", "BLOB_VERSION = 4\n")
        write(
            self.repo,
            "tools/aot/libraries.txt",
            "library /system/lib64/libz.so\nboot /system/framework/arm64/boot*.oat\n",
        )
        commit(self.repo, "the AOT tools")
        # What the runtime reads from the packaged system, as the blob of the release binds it.
        self.identity = release_artifact.release_identity(self.fixture.app / "andarium-system")
        self.bound = {key: self.identity[key] for key in release_artifact.RELEASE_KEYS}
        self.blob = aot_blob(self.identity["release_manifest_sha256"])

    def accept(
        self, archives: str = "no", release_id: str = RELEASE_ID, install: bool = True
    ) -> dict:
        """An artifact of the fixture's tools, installed beside the release, and the descriptor that accepts it."""
        directory = self.repo / ".build/android/aot" / AOT_DIRECTORY
        shutil.rmtree(directory, ignore_errors=True)
        directory.mkdir(parents=True)
        (directory / "blob.bin").write_bytes(self.blob)
        write(
            directory,
            "manifest.json",
            json.dumps({"release_id": RELEASE_ID, "blob_bytes": len(self.blob)}),
        )
        write(directory, "licences.json", json.dumps(licences_of(NOTICE)))
        libraries, boot = release_artifact.library_list(self.repo)
        description = release_artifact.write_description(
            directory, self.bound, libraries, boot, self.repo
        )
        text = release_artifact.render_accepted(
            description, release_artifact.sha256_file(directory / "artifact.json"), archives
        )
        write(self.repo, AOT_DESCRIPTOR, text.replace(f"'{RELEASE_ID}'", f"'{release_id}'"))
        commit(self.repo, "accept the AOT artifact")
        if not install:
            shutil.rmtree(directory)
        return description

    def package_aot(self, blob: bytes | None = None) -> None:
        framework = self.fixture.app / "Frameworks" / f"{AOT_FRAMEWORK}.framework"
        framework.mkdir(parents=True, exist_ok=True)
        (framework / AOT_FRAMEWORK).write_bytes(
            macho({"__text": self.blob if blob is None else blob})
        )

    def link_runtime(
        self, command: int = LC_LOAD_DYLIB, name: str = "@rpath/UmlArm64Aot.framework/UmlArm64Aot"
    ) -> None:
        """The packaged Android runtime with a load command that names the AOT framework."""
        runtime = self.fixture.app / "Frameworks" / f"{FRAMEWORK}.framework" / FRAMEWORK
        runtime.write_bytes(macho({"__uml_elf": kernel_image()}, ((command, name),)))

    def run_check(self, *arguments: str, decision: str | None = None):
        return self.fixture.run("--aot", *arguments, decision=decision)

    def passes(self, result) -> None:
        self.assertEqual(result.returncode, 0, result.stderr)

    def fails(self, result, *needles: str) -> None:
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        for needle in needles:
            self.assertIn(needle, result.stderr)

    def test_no_accepted_artifact_and_no_framework_passes(self) -> None:
        result = self.run_check()
        self.passes(result)
        self.assertIn(
            "no AOT artifact is accepted, and the application carries none", result.stdout
        )

    def test_a_framework_without_an_accepted_artifact_fails(self) -> None:
        self.package_aot()
        self.fails(self.run_check(), "no AOT artifact is accepted")

    def test_a_framework_in_an_archive_while_the_switch_is_no_fails(self) -> None:
        self.accept("no")
        self.package_aot()
        self.fails(self.run_check(), "which no archive may yet", "ARCHIVES to no")
        # The same descriptor passes a build that packages no application.
        self.passes(self.fixture.run("--aot", app=False))

    def test_no_framework_while_the_switch_is_no_passes(self) -> None:
        self.accept("no")
        self.passes(self.run_check())

    def test_a_runtime_that_links_the_framework_fails_an_application_without_it(self) -> None:
        # With no accepted artifact, with the switch at no and with it at yes:
        # dyld refuses the launch whatever the descriptor says.
        self.link_runtime()
        self.fails(
            self.run_check(),
            f"the packaged runtime {FRAMEWORK} links UmlArm64Aot.framework",
            "dyld refuses to launch",
        )
        self.accept("no")
        self.fails(
            self.run_check(), f"the packaged runtime {FRAMEWORK} links UmlArm64Aot.framework"
        )
        self.accept("yes")
        self.fails(
            self.run_check(),
            f"the packaged runtime {FRAMEWORK} links UmlArm64Aot.framework",
            "carries no AOT framework",
        )
        # The framework present is the passing direction.
        self.package_aot()
        self.passes(self.run_check())

    def test_a_runtime_that_is_cut_short_ends_in_the_checks_own_error(self) -> None:
        def thin(commands: bytes, count: int) -> bytes:
            header = struct.pack(
                "<IiiIIIII", 0xFEEDFACF, 0x0100000C, 0, 6, count, len(commands), 0, 0
            )
            return header + commands

        runtime = self.fixture.app / "Frameworks" / f"{FRAMEWORK}.framework" / FRAMEWORK
        for name, content in (
            ("a fat header with no entries", struct.pack(">II", 0xCAFEBABE, 3)),
            ("a header that counts commands there are none of", thin(b"", 2)),
            ("a command shorter than its header", thin(struct.pack("<II", LC_LOAD_DYLIB, 4), 1)),
            ("a dylib command with no name", thin(struct.pack("<II", LC_LOAD_DYLIB, 8), 1)),
            (
                "a command that runs past the end",
                thin(struct.pack("<II", LC_LOAD_DYLIB, 4096) + b"\0" * 8, 1),
            ),
            (
                "a dylib name outside its command",
                thin(struct.pack("<IIIIII", LC_LOAD_DYLIB, 24, 4096, 2, 0x10000, 0x10000), 1),
            ),
        ):
            with self.subTest(name):
                runtime.write_bytes(content)
                result = self.run_check()
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertNotIn("Traceback", result.stderr)
                self.assertIn(
                    f"the packaged framework {FRAMEWORK} cannot be read as a Mach-O file",
                    result.stderr,
                )
        # A file that is not a Mach-O at all names nothing: nothing to refuse.
        runtime.write_bytes(macho({"__uml_elf": kernel_image()}))
        other = self.fixture.app / "Frameworks/Other.framework"
        other.mkdir(parents=True)
        (other / "Other").write_bytes(b"text, not code\n")
        self.passes(self.run_check())

    def test_a_runtime_that_links_another_framework_or_weakly_needs_nothing(self) -> None:
        self.accept("no")
        self.link_runtime(name="@rpath/Other.framework/Other")
        self.passes(self.run_check())
        self.link_runtime(LC_LOAD_WEAK_DYLIB)
        self.passes(self.run_check())
        # A build that packages no application has no runtime to read.
        self.link_runtime()
        self.passes(self.fixture.run("--aot", app=False))

    def test_an_archive_without_the_framework_fails_when_the_switch_is_yes(self) -> None:
        self.accept("yes")
        self.fails(self.run_check(), "carries no AOT framework")

    def test_another_blob_fails_and_no_decision_covers_it(self) -> None:
        self.accept("yes")
        self.package_aot(aot_blob(self.identity["release_manifest_sha256"], filler=2))
        self.fails(
            self.run_check(decision=f"aot-{RELEASE_ID}"), "is not the blob of the AOT artifact"
        )

    def test_a_blob_made_from_another_system_than_the_packaged_one_fails(self) -> None:
        # The descriptor names this blob, but the packaged system is not the
        # release it was made from: the runtime would run without it.
        # (The release ID is the descriptor's: another one fails before this.)
        for field, other in (
            ("manifest", {"manifest_sha256": "cc" * 32}),
            ("system partition", {"system_sha256": "dd" * 32}),
        ):
            with self.subTest(field=field):
                arguments = {"manifest_sha256": self.identity["release_manifest_sha256"], **other}
                self.blob = aot_blob(**arguments)
                # The artifact binds the same release as its blob: only the packaged system differs.
                self.bound = {
                    "release_id": RELEASE_ID,
                    "release_manifest_sha256": arguments["manifest_sha256"],
                    "system_partition_sha256": arguments.get("system_sha256", AOT_SYSTEM_SHA256),
                }
                self.accept("yes")
                self.package_aot()
                self.fails(
                    self.run_check(), "was not made from the packaged system", "run without it"
                )
        # The same blob with the packaged system's own values passes, and says so.
        self.blob = aot_blob(self.identity["release_manifest_sha256"])
        self.bound = {key: self.identity[key] for key in release_artifact.RELEASE_KEYS}
        self.accept("yes")
        self.package_aot()
        result = self.run_check()
        self.passes(result)
        self.assertIn("the packaged AOT blob is made from the packaged system", result.stdout)

    def test_a_staged_proof_is_compared_by_both_manifests_it_is_named_by(self) -> None:
        # A proof is refused in an archive in any case; the blob comparison is the
        # launcher's, so a proof is named as the launcher names it: by the manifest
        # staging completed and by the one it was staged from, whose digest the staged
        # manifest records under staging's rule (the disk it verified is the producer's
        # and the layout's). Here only the ID differs from the blob (the proof has its
        # own), so a blob that names either digest has only the ID named; a third does
        # not match, and neither does the as-built digest of a manifest staged without
        # that rule (the earlier stager recorded it with no check of the staged disk).
        disk = hashlib.sha256(DISK).hexdigest()
        manifest = self.fixture.proof_manifest()
        manifest["producer"] = {"system_disk_sha256": disk}
        manifest["proof_staging"] = {
            "derived": [],
            "from": [],
            "staged_disk_sha256": disk,
            "original_manifest_sha256": "ab" * 32,
        }
        text = json.dumps(manifest)
        own = hashlib.sha256(text.encode("utf-8")).hexdigest()
        legacy = json.loads(text)
        del legacy["proof_staging"]["staged_disk_sha256"]
        broken = json.loads(text)
        broken["proof_staging"]["staged_disk_sha256"] = "dd" * 32
        broken["producer"]["system_disk_sha256"] = "dd" * 32
        for index, (label, digest, named, content) in enumerate(
            (
                ("as built", "ab" * 32, ["release_id"], text),
                ("staged file", own, ["release_id"], text),
                ("another manifest", "cc" * 32, ["release_id", "release_manifest_sha256"], text),
                (
                    "as built by the earlier stager",
                    "ab" * 32,
                    ["release_id", "release_manifest_sha256"],
                    json.dumps(legacy),
                ),
            )
        ):
            with self.subTest(label):
                self.blob = aot_blob(digest, filler=index + 1)
                self.bound = {
                    "release_id": RELEASE_ID,
                    "release_manifest_sha256": digest,
                    "system_partition_sha256": AOT_SYSTEM_SHA256,
                }
                self.accept("yes")
                self.package_aot()
                write(self.fixture.app / "andarium-system", "release-manifest.json", content)
                result = self.run_check()
                self.fails(
                    result,
                    "was not made from the packaged system",
                    f"{', '.join(named)} differ",
                    "an unsigned proof image",
                )
        # A staged disk that is not the layout's contradicts it: the proof has no identity at all
        # (neither digest names it), so the packaged blob cannot be compared with it.
        self.blob = aot_blob("ab" * 32, filler=9)
        self.bound = {
            "release_id": RELEASE_ID,
            "release_manifest_sha256": "ab" * 32,
            "system_partition_sha256": AOT_SYSTEM_SHA256,
        }
        self.accept("yes")
        self.package_aot()
        write(self.fixture.app / "andarium-system", "release-manifest.json", json.dumps(broken))
        self.fails(self.run_check(), "cannot be compared with the packaged system", "contradicts")
        # The same manifest that does not state it is named by its own bytes alone.
        del manifest["proof_staging"]
        self.blob = aot_blob("ab" * 32)
        self.bound = {
            "release_id": RELEASE_ID,
            "release_manifest_sha256": "ab" * 32,
            "system_partition_sha256": AOT_SYSTEM_SHA256,
        }
        self.accept("yes")
        self.package_aot()
        write(self.fixture.app / "andarium-system", "release-manifest.json", json.dumps(manifest))
        self.fails(self.run_check(), "release_id, release_manifest_sha256 differ")

    def test_a_packaged_system_that_is_a_link_is_not_read_for_the_blob(self) -> None:
        # The Android check reports the link, and the blob's release is not then read
        # through it: the packaged system is what the blob would be compared with.
        self.accept("yes")
        self.package_aot()
        system = self.fixture.app / "andarium-system"
        system.rename(system.with_name("andarium-system.real"))
        system.symlink_to("andarium-system.real")
        result = self.run_check()
        self.fails(result, "the packaged AOT blob cannot be compared with the packaged system")
        self.assertNotIn("is made from the packaged system", result.stdout)

    def test_a_packaged_system_that_states_no_release_cannot_be_compared(self) -> None:
        self.accept("yes")
        self.package_aot()
        (self.fixture.app / "andarium-system/guest/partition-layout.json").write_text(
            "{}", encoding="utf-8"
        )
        self.fails(self.run_check(), "cannot be compared with the packaged system")

    def test_a_framework_without_a_text_section_fails(self) -> None:
        self.accept("yes")
        self.package_aot()
        framework = self.fixture.app / "Frameworks" / f"{AOT_FRAMEWORK}.framework" / AOT_FRAMEWORK
        framework.write_bytes(macho({"__data": b"x" * 64}))
        self.fails(self.run_check(), "has no __text section")

    def test_a_descriptor_for_another_release_fails(self) -> None:
        self.accept("yes", release_id="20261201-los24-r98")
        self.package_aot()
        self.fails(self.run_check(), "is not for the accepted Android release")

    def test_a_changed_generator_input_is_pending_until_the_user_decides(self) -> None:
        self.accept("yes")
        self.package_aot()
        write(self.repo, "tools/aot/asm.py", "changed\n")
        commit(self.repo, "aot: change the assembler")
        result = self.run_check()
        self.fails(
            result,
            "is behind this commit",
            "tools/aot/asm.py",
            "aot: change the assembler",
            f"PENDING_INPUTS_DECISION=aot-{RELEASE_ID}",
        )
        decided = self.run_check(decision=f"aot-{RELEASE_ID}")
        self.passes(decided)
        self.assertIn("the archive will not carry it", decided.stderr)

    def test_a_pinned_legacy_artifact_is_pending_on_the_rewriter(self) -> None:
        write(self.repo, "tools/aot/rewrite.py", "BLOB_VERSION = 3\n")
        blob = bytearray(self.blob)
        struct.pack_into(
            "<8sI",
            blob,
            0,
            release_artifact.LEGACY_BLOB_MAGIC,
            release_artifact.LEGACY_BLOB_VERSION,
        )
        self.blob = bytes(blob)
        self.accept("yes")
        self.package_aot()
        current = self.run_check()
        self.passes(current)
        self.assertIn("is the blob of the AOT artifact of", current.stdout)
        self.assertIn("generator inputs are the ones on this commit", current.stdout)
        write(self.repo, "tools/aot/rewrite.py", "BLOB_VERSION = 4\n")
        commit(self.repo, "aot: the v4 rewriter")
        self.fails(
            self.run_check(),
            "is behind this commit",
            "tools/aot/rewrite.py",
            f"PENDING_INPUTS_DECISION=aot-{RELEASE_ID}",
        )

    def test_a_decision_for_another_artifact_covers_nothing(self) -> None:
        self.accept("yes")
        self.package_aot()
        write(self.repo, "tools/aot/asm.py", "changed\n")
        commit(self.repo, "aot: change the assembler")
        self.fails(self.run_check(decision=RELEASE_ID), "is behind this commit")

    def test_an_artifact_that_is_not_installed_is_pending_when_it_is_packaged(self) -> None:
        self.accept("yes", install=False)
        self.package_aot()
        self.fails(self.run_check(), "is not installed", ".build/android/aot/")

    def test_the_archive_refuses_an_invalid_installed_blob(self) -> None:
        with self.subTest("the installed digest differs"):
            self.accept("yes")
            directory = self.repo / ".build/android/aot" / AOT_DIRECTORY
            (directory / "blob.bin").write_bytes(
                aot_blob(self.identity["release_manifest_sha256"], filler=3)
            )
            self.package_aot()
            self.fails(
                self.run_check(),
                "the installed AOT artifact is not the accepted one",
                "differs from the artifact's digest",
            )

        with self.subTest("both digests match but the blob version is incompatible"):
            blob = bytearray(self.blob)
            struct.pack_into("<8sI", blob, 0, release_artifact.BLOB_MAGIC, 3)
            self.blob = bytes(blob)
            self.accept("yes")
            self.package_aot()
            self.fails(
                self.run_check(),
                "the installed AOT artifact is not the accepted one",
                "the packaged AOT blob cannot be compared",
                "layout mark UMLAOT20 requires at least version 4, found 3",
            )

    def test_a_dirty_generator_input_fails(self) -> None:
        self.accept("yes")
        self.package_aot()
        write(self.repo, "tools/aot/asm.py", "uncommitted\n")
        self.fails(self.run_check(), "uncommitted changes", "tools/aot/asm.py")

    def test_naming_only_aot_is_enough(self) -> None:
        result = subprocess.run(
            [sys.executable, "-B", str(SCRIPT), "--repository", str(self.repo), "--aot"],
            check=False,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.passes(result)

    # --acknowledgements: the list the application shows was generated from
    # the notices of the accepted AOT artifact.

    def run_acknowledgements(self, *arguments: str, decision: str | None = None, app: bool = True):
        return self.fixture.run(
            "--aot", "--acknowledgements", *arguments, decision=decision, app=app
        )

    def installed_digest(self) -> str:
        return release_artifact.sha256_file(
            self.repo / ".build/android/aot" / AOT_DIRECTORY / "licences.json"
        )

    def listing(self, digest: str | None = None) -> dict:
        """The list the generator writes for the installed artifact (its
        digest replaced by `digest`): the translated libraries' entry among
        the other projects, which this fixture leaves out."""
        directory = self.repo / ".build/android/aot" / AOT_DIRECTORY
        licences = json.loads((directory / "licences.json").read_text(encoding="utf-8"))
        return {
            "schema": 1,
            "generated_from": {"aot_licences_sha256": digest or self.installed_digest()},
            "groups": [],
            "licenses": {},
            "projects": [generator.translated_project(generator.notices_of(licences))],
        }

    def acknowledge(
        self,
        digest: str | None = None,
        *,
        tree: bool = True,
        bundle: bool = True,
        document: dict | None = None,
    ) -> str:
        """The list generated from the notices of the installed artifact, or of
        one whose licences.json has `digest`, in the work tree (committed) and
        in the application."""
        digest = digest or self.installed_digest()
        text = json.dumps(document if document is not None else self.listing(digest))
        if tree:
            write(self.repo, ACKNOWLEDGEMENTS, text)
            commit(self.repo, "regenerate the acknowledgements")
        if bundle:
            (self.fixture.app / "Acknowledgements.json").write_text(text, encoding="utf-8")
        return digest

    def test_a_list_generated_from_the_accepted_notices_passes(self) -> None:
        self.accept("yes")
        self.package_aot()
        self.assertTrue(self.listing()["projects"][0]["texts"])
        self.acknowledge()
        result = self.run_acknowledgements()
        self.passes(result)
        self.assertIn("the Acknowledgements list the notices of the AOT artifact of", result.stdout)

    def test_a_list_generated_from_other_notices_fails_naming_the_generator_and_no_decision_covers_it(
        self,
    ) -> None:
        self.accept("yes")
        self.package_aot()
        stale = self.acknowledge("ab" * 32)
        for decision in (None, f"aot-{RELEASE_ID}", RELEASE_ID):
            with self.subTest(decision=decision):
                result = self.run_acknowledgements(decision=decision)
                self.fails(
                    result,
                    "the Acknowledgements list the notices of another AOT artifact",
                    f"generated from licences.json {stale[:10]}",
                    f"the accepted artifact's is {self.installed_digest()[:10]}",
                    f"regenerate the list with {GENERATOR}",
                    "then commit it",
                )

    def test_a_new_accepted_artifact_with_other_notices_makes_the_list_stale(self) -> None:
        self.accept("yes")
        self.package_aot()
        self.acknowledge()
        self.passes(self.run_acknowledgements())
        # The next release's artifact states another notice; the list of the last one does not.
        directory = self.repo / ".build/android/aot" / AOT_DIRECTORY
        write(directory, "licences.json", json.dumps(licences_of("a notice that was not there\n")))
        libraries, boot = release_artifact.library_list(self.repo)
        description = release_artifact.write_description(
            directory, self.bound, libraries, boot, self.repo
        )
        write(
            self.repo,
            AOT_DESCRIPTOR,
            release_artifact.render_accepted(
                description, release_artifact.sha256_file(directory / "artifact.json"), "yes"
            ),
        )
        commit(self.repo, "accept the next AOT artifact")
        self.fails(
            self.run_acknowledgements(),
            "the Acknowledgements list the notices of another AOT artifact",
        )
        self.acknowledge()
        self.passes(self.run_acknowledgements())

    def test_the_applications_own_copy_is_the_one_compared(self) -> None:
        self.accept("yes")
        self.package_aot()
        self.acknowledge(tree=True, bundle=False)
        self.acknowledge("ab" * 32, tree=False)
        self.fails(self.run_acknowledgements(), "another AOT artifact")
        # With no application, the work tree's copy is read.
        self.passes(self.run_acknowledgements(app=False))
        self.acknowledge("cd" * 32, tree=True, bundle=False)
        self.fails(self.run_acknowledgements(app=False), "another AOT artifact")

    def test_a_list_that_records_no_digest_fails(self) -> None:
        self.accept("yes")
        self.package_aot()
        for document in (
            {"schema": 1},
            {"schema": 1, "generated_from": []},
            {"schema": 1, "generated_from": {"aot_licences_sha256": 7}},
        ):
            with self.subTest(document=document):
                self.acknowledge(document=document)
                self.fails(
                    self.run_acknowledgements(),
                    "record no digest of the AOT notices",
                    "generated_from.aot_licences_sha256",
                    f"regenerate the list with {GENERATOR}",
                )

    def test_an_application_without_a_list_fails(self) -> None:
        self.accept("yes")
        self.package_aot()
        self.acknowledge(bundle=False)
        self.fails(
            self.run_acknowledgements(), "cannot be compared", "Acknowledgements.json is unreadable"
        )

    def test_without_the_option_the_list_is_not_read(self) -> None:
        self.accept("yes")
        self.package_aot()
        self.passes(self.run_check())

    def test_the_option_needs_an_artifact_named(self) -> None:
        result = self.fixture.run("--acknowledgements")
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("name --aot or --deckarium-image too", result.stderr)

    def test_an_application_that_may_not_carry_the_component_is_not_compared(self) -> None:
        # The notices page is shown only where the framework is: with the
        # switch at no and no framework, a list of other notices is no fault.
        self.accept("no")
        self.acknowledge("ab" * 32)
        self.passes(self.run_acknowledgements())

    def test_a_list_with_the_digest_kept_and_the_text_changed_fails(self) -> None:
        # The digest says which artifact the list came from; the entry the
        # application shows is compared with what the generator renders.
        self.accept("yes")
        self.package_aot()

        def edited(change) -> dict:
            document = self.listing()
            change(document["projects"][0], document)
            return document

        cases = {
            "a notice text": (
                lambda project, _: project["texts"][0].update(
                    text=project["texts"][0]["text"] + "\nAn added condition.\n"
                ),
                "texts",
            ),
            "a notice title": (
                lambda project, _: project["texts"][0].update(title="Another"),
                "texts",
            ),
            "a notice dropped": (lambda project, _: project.update(texts=[]), "texts"),
            "the framework it needs": (
                lambda project, _: project.update(requires_framework="Other"),
                "requires_framework",
            ),
            "the framework it needs removed": (
                lambda project, _: project.pop("requires_framework"),
                "requires_framework",
            ),
            "its parent": (lambda project, _: project.update(parent="linux"), "parent"),
            "its group": (lambda project, _: project.update(group="libraries"), "group"),
        }
        for name, (change, field) in cases.items():
            with self.subTest(change=name):
                self.acknowledge(document=edited(change))
                self.fails(
                    self.run_acknowledgements(),
                    "entry is not the one the notices of the AOT artifact of",
                    f"in: {field}",
                    f"regenerate the list with {GENERATOR}",
                )
        # No decision covers it.
        self.acknowledge(document=edited(cases["a notice text"][0]))
        self.fails(
            self.run_acknowledgements(decision=f"aot-{RELEASE_ID}"),
            "entry is not the one the notices of the AOT artifact of",
        )
        # The list as generated passes again.
        self.acknowledge()
        self.passes(self.run_acknowledgements())

    def test_a_list_without_or_with_two_translated_entries_fails(self) -> None:
        self.accept("yes")
        self.package_aot()
        entry = self.listing()["projects"][0]
        cases = {
            "no": ([], "have no aot-libraries entry"),
            "two": ([entry, dict(entry)], "have more than one aot-libraries entry"),
            "projects that is no list": ("aot-libraries", "have no aot-libraries entry"),
        }
        for name, (projects, title) in cases.items():
            with self.subTest(projects=name):
                document = self.listing()
                document["projects"] = projects
                self.acknowledge(document=document)
                self.fails(self.run_acknowledgements(), title)

    def test_notices_that_cannot_be_listed_fail(self) -> None:
        self.accept("yes")
        directory = self.repo / ".build/android/aot" / AOT_DIRECTORY
        for licences in (
            {"release_id": RELEASE_ID, "libraries": []},
            {"release_id": RELEASE_ID, "libraries": [{"path": "/p"}]},
        ):
            with self.subTest(licences=licences):
                write(directory, "licences.json", json.dumps(licences))
                libraries, boot = release_artifact.library_list(self.repo)
                description = release_artifact.write_description(
                    directory, self.bound, libraries, boot, self.repo
                )
                write(
                    self.repo,
                    AOT_DESCRIPTOR,
                    release_artifact.render_accepted(
                        description,
                        release_artifact.sha256_file(directory / "artifact.json"),
                        "yes",
                    ),
                )
                commit(self.repo, "accept an artifact without notices")
                self.package_aot()
                self.acknowledge(
                    self.installed_digest(),
                    document={
                        "schema": 1,
                        "generated_from": {"aot_licences_sha256": self.installed_digest()},
                        "projects": [],
                    },
                )
                self.fails(self.run_acknowledgements(), "cannot be listed in the Acknowledgements")

    def test_an_artifact_that_is_not_installed_cannot_be_compared_and_fails_whatever_is_decided(
        self,
    ) -> None:
        self.accept("yes", install=False)
        self.package_aot()
        self.acknowledge(
            "ab" * 32,
            document={
                "schema": 1,
                "generated_from": {"aot_licences_sha256": "ab" * 32},
                "projects": [],
            },
        )
        for decision in (None, f"aot-{RELEASE_ID}"):
            with self.subTest(decision=decision):
                result = self.run_acknowledgements(decision=decision)
                self.fails(
                    result,
                    "the Acknowledgements cannot be compared with the notices of the AOT artifact of",
                    "is not installed",
                    "install-release.py --aot-artifact",
                )
                if decision is not None:
                    # The decision covers the tools that cannot be compared, not the list.
                    self.assertIn("the archive will not carry it", result.stderr)

    def test_an_artifact_that_is_not_installed_fails_with_the_list_missing_too(self) -> None:
        self.accept("yes", install=False)
        self.package_aot()
        self.fails(
            self.run_acknowledgements(decision=f"aot-{RELEASE_ID}"),
            "the Acknowledgements cannot be compared with the notices of the AOT artifact of",
        )

    def test_an_artifact_that_is_not_installed_is_only_pending_without_the_list_check(self) -> None:
        # The option asks for the list; without it the tools finding alone stays
        # one a decision covers, as before.
        self.accept("yes", install=False)
        self.package_aot()
        self.fails(self.run_check(), "is not installed")
        self.passes(self.run_check(decision=f"aot-{RELEASE_ID}"))

    def test_an_uncommitted_list_fails(self) -> None:
        self.accept("yes")
        self.package_aot()
        self.acknowledge()
        write(self.repo, ACKNOWLEDGEMENTS, "{}\n")
        self.fails(self.run_acknowledgements(), "uncommitted changes", ACKNOWLEDGEMENTS)


class RecordingTests(unittest.TestCase):
    """The recording of the release's graphics programs is the one the tracked
    descriptor accepts, in the staged and the packaged system."""

    RECORDING = b"recording\n"
    MISSING = "does not hold the accepted recording"
    UNACCEPTED = "holds a recording of graphics programs that is not accepted"

    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.fixture = Fixture(self.root)
        self.repo = self.fixture.repo
        self.staged = self.repo / ".build/andarium-system" / recording_contract.STAGED_NAME

    def accept(self, release_id: str = RELEASE_ID, data: bytes = RECORDING) -> None:
        write(
            self.repo,
            recording_contract.DESCRIPTOR,
            recording_contract.descriptor_text(release_id, recording_contract.sha256_of(data)),
        )
        commit(self.repo, f"accept the recording of {release_id}")

    def passes(self, result) -> None:
        self.assertEqual(result.returncode, 0, result.stderr)

    def fails(self, result, *needles: str) -> None:
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        for needle in needles:
            self.assertIn(needle, result.stderr)

    def test_the_accepted_recording_is_in_the_staged_and_the_packaged_system(self) -> None:
        self.accept()
        self.fails(self.fixture.run(app=False), "the staged system", self.MISSING)
        self.staged.write_bytes(self.RECORDING)
        self.passes(self.fixture.run(app=False))
        self.fails(self.fixture.run(), "the packaged system", self.MISSING)
        self.fixture.app = self.fixture.package()
        self.passes(self.fixture.run())

    def test_another_file_in_its_place_fails_and_no_decision_covers_it(self) -> None:
        self.accept()
        self.staged.write_bytes(b"another\n")
        self.fails(self.fixture.run(app=False, decision=RELEASE_ID), self.MISSING)
        self.staged.unlink()
        target = self.root / "recording"
        target.write_bytes(self.RECORDING)
        self.staged.symlink_to(target)
        self.fails(self.fixture.run(app=False), self.MISSING)

    def test_a_release_without_an_accepted_recording_carries_none(self) -> None:
        result = self.fixture.run(app=False)
        self.passes(result)
        self.assertIn("no recording of its graphics programs", result.stdout)
        self.accept(release_id="20260101-los24-r1")
        result = self.fixture.run(app=False)
        self.passes(result)
        self.assertIn("the accepted one is of 20260101-los24-r1", result.stdout)
        self.staged.write_bytes(self.RECORDING)
        self.fails(self.fixture.run(app=False), self.UNACCEPTED)

    def test_the_descriptor_is_read_whole_and_committed(self) -> None:
        write(self.repo, recording_contract.DESCRIPTOR, "LINEAGE24_ACCEPTED_PREWARM_SCHEMA=1\n")
        self.fails(self.fixture.run(app=False), "uncommitted", recording_contract.DESCRIPTOR)
        commit(self.repo, "half a descriptor")
        self.fails(self.fixture.run(app=False), "the recording's descriptor is unreadable")


class ConfigParityTests(unittest.TestCase):
    """The symbol check agrees with the kernel build's own (config-fragments.sh)."""

    CASES = (
        (
            "all symbols match",
            ['CONFIG_A=y\n# CONFIG_B is not set\nCONFIG_N=4096\nCONFIG_S="x"\n'],
            'CONFIG_A=y\n# CONFIG_B is not set\nCONFIG_N=4096\nCONFIG_S="x"\n',
        ),
        ("a requested symbol is absent", ["CONFIG_A=y\n"], "CONFIG_Z=y\n"),
        ("a disabled symbol is absent", ["# CONFIG_B is not set\n"], "CONFIG_Z=y\n"),
        ("a disabled symbol is enabled", ["# CONFIG_B is not set\n"], "CONFIG_B=y\n"),
        (
            "the last fragment owns a symbol",
            ["CONFIG_A=y\n", "# CONFIG_A is not set\n"],
            "# CONFIG_A is not set\n",
        ),
        (
            "the last fragment loses to the build",
            ["# CONFIG_A is not set\n", "CONFIG_A=y\n"],
            "# CONFIG_A is not set\n",
        ),
        ("a value differs", ["CONFIG_N=4096\n"], "CONFIG_N=1024\n"),
        ("a string differs", ['CONFIG_S="x"\n'], 'CONFIG_S="y"\n'),
        ("comments and blanks are ignored", ["# a comment\n\nCONFIG_A=y\n"], "CONFIG_A=y\n"),
    )

    def test_verdicts_agree(self) -> None:
        spec = importlib.util.spec_from_file_location("check_embedded_artifacts", SCRIPT)
        checker = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(checker)
        helper = REPOSITORY / "kernel/common/tooling/config-fragments.sh"
        for label, fragments, config in self.CASES:
            with self.subTest(label), tempfile.TemporaryDirectory() as scratch:
                root = Path(scratch)
                names = []
                for index, text in enumerate(fragments):
                    write(root, f"f{index}.fragment", text)
                    names.append(f"f{index}.fragment")
                write(root, "config", config)
                shell = subprocess.run(
                    [
                        "sh",
                        "-c",
                        f'. {helper}; uml_kernel_config_verify "$@"',
                        "sh",
                        str(root / "config"),
                        *[str(root / name) for name in names],
                    ],
                    capture_output=True,
                    text=True,
                    check=False,
                    stdin=subprocess.DEVNULL,
                )
                problems = checker.config_mismatches(root, {"fragments": names}, config)
                self.assertEqual(shell.returncode == 0, not problems, (shell.stderr, problems))


PROJECT = REPOSITORY / "Andarium/Andarium.xcodeproj/project.xcproj"
DECKARIUM_PROJECT = REPOSITORY / "Deckarium/Deckarium.xcodeproj/project.xcproj"


def build_phase(name: str, project_file: Path = PROJECT) -> dict:
    """The named script phase of an application's project (the format is JSON with trailing commas)."""
    project = json.loads(re.sub(r",(\s*[}\]])", r"\1", project_file.read_text(encoding="utf-8")))
    found = []

    def walk(value) -> None:
        if isinstance(value, dict):
            if value.get("kind") == "script" and value.get("name") == name:
                found.append(value)
            for item in value.values():
                walk(item)
        elif isinstance(value, list):
            for item in value:
                walk(item)

    walk(project)
    if len(found) != 1:
        raise AssertionError(f"expected one build phase named {name}, found {len(found)}")
    return found[0]


class BuildPhaseTests(unittest.TestCase):
    """An archive of Release or AltStore runs the check; no other build does."""

    # Each configuration and action (an archive is the install action).
    BUILDS = (
        ("Debug", "build"),
        ("Debug", "install"),
        ("Release", "build"),
        ("Release", "install"),
        ("AltStore", "build"),
        ("AltStore", "install"),
    )
    CHECKED = (("Release", "install"), ("AltStore", "install"))

    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        script = build_phase("Check embedded artifacts")["script"]
        self.script = script if isinstance(script, str) else "\n".join(script)

    def run_phase(self, configuration: str, action: str, fixture: Fixture):
        # The phase's own text, with the checker named by path and the
        # repository the fixture's, as an archive's work tree is.
        command = self.script.replace(
            '"$SRCROOT/../scripts/check-embedded-artifacts.py"',
            f'"{SCRIPT}" --repository "{fixture.repo}"',
        )
        self.assertIn(str(SCRIPT), command)
        environment = {
            "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
            "CONFIGURATION": configuration,
            "ACTION": action,
            "SRCROOT": str(REPOSITORY / "Andarium"),
            "TARGET_BUILD_DIR": str(fixture.app.parent),
            "WRAPPER_NAME": fixture.app.name,
        }
        return subprocess.run(
            ["/bin/sh", "-c", command],
            env=environment,
            check=False,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def test_the_phase_checks_the_app_for_the_accepted_release_and_kernel(self) -> None:
        self.assertIn("--app", self.script)
        self.assertIn("--android-release", self.script)
        self.assertIn("--kernel android", self.script)
        self.assertIn("--aot", self.script)
        # And that its Acknowledgements are those of the accepted AOT artifact.
        self.assertIn("--aot --acknowledgements", self.script)
        # And that the application carries no AOT diagnostics build.
        self.assertIn("check-no-aot-diagnostics.py", self.script)

    def test_a_staged_unsigned_proof_stops_a_release_archive_only(self) -> None:
        fixture = Fixture(self.root)
        staged = fixture.stage()
        (staged / "release-manifest.json").write_text(json.dumps(fixture.proof_manifest()))
        fixture.app = fixture.package()
        self.assert_only_a_release_archive_refuses(fixture)

    def test_a_proof_the_staging_script_stages_stops_the_same_build(self) -> None:
        # The staging script's own output, not a manifest written to look like it.
        import test_stage_system_image as staging

        fixture = Fixture(self.root)
        shutil.rmtree(fixture.repo / ".build/andarium-system")
        proof = staging.make_proof(self.root / "proofs")
        checkout = staging.make_checkout(self.root / "checkout")
        result = staging.run_script(
            checkout.script,
            "--release",
            str(proof),
            "--unsigned-proof",
            "--output",
            str(fixture.repo / ".build/andarium-system"),
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        fixture.app = fixture.package()
        self.assert_only_a_release_archive_refuses(fixture)

    def assert_only_a_release_archive_refuses(self, fixture: Fixture) -> None:
        for build in self.BUILDS:
            with self.subTest(build):
                result = self.run_phase(*build, fixture)
                if build in self.CHECKED:
                    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn("an unsigned proof image", result.stderr)
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stderr, "")

    def test_an_aot_framework_stops_a_release_archive_only(self) -> None:
        # No AOT artifact is accepted, so no archive may carry the component;
        # a build that is not an archive is not checked.
        fixture = Fixture(self.root)
        framework = fixture.app / "Frameworks" / f"{AOT_FRAMEWORK}.framework"
        framework.mkdir(parents=True)
        (framework / AOT_FRAMEWORK).write_bytes(macho({"__text": b"x" * 64}))
        for build in self.BUILDS:
            with self.subTest(build):
                result = self.run_phase(*build, fixture)
                if build in self.CHECKED:
                    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn("no AOT artifact is accepted", result.stderr)
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)

    def test_the_phase_also_runs_the_release_archive_check(self) -> None:
        self.assertIn('"$SRCROOT/scripts/check-release-archive.py"', self.script)
        # It says which configuration it checks, so that an AltStore archive is held to having no background mode.
        self.assertIn('check-release-archive.py" --configuration "$CONFIGURATION"', self.script)
        # And that the archive carries neither FEXCore nor the x86-64 engine.
        self.assertIn("check-no-fexcore.py", self.script)
        self.assertIn("check-no-x86-engine.py", self.script)
        # Joined to the checks before it: a refusal of any one stops the archive.
        lines = [line for line in self.script.splitlines() if "check-" in line]
        self.assertEqual(len(lines), 5, lines)
        for line in lines[:-1]:
            self.assertTrue(line.rstrip().endswith("&&"), line)

    def test_a_background_mode_in_info_plist_stops_an_altstore_archive_only(self) -> None:
        # Release and Debug declare the audio mode; the AltStore build declares no mode at all.
        fixture = Fixture(self.root)
        fixture.write_info(fixture.app, UIBackgroundModes=["audio"])
        for build in self.BUILDS:
            with self.subTest(build):
                result = self.run_phase(*build, fixture)
                if build == ("AltStore", "install"):
                    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn("declares UIBackgroundModes", result.stderr)
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stderr, "")

    def test_the_example_follow_handle_stops_a_release_archive_only(self) -> None:
        # Debug builds, the Preview and an ordinary Release build keep a fixture
        # handle usable; the archive refuses it.
        fixture = Fixture(self.root)
        fixture.write_info(fixture.app, AndariumFollowXHandle="Example_Handle")
        for build in self.BUILDS:
            with self.subTest(build):
                result = self.run_phase(*build, fixture)
                if build in self.CHECKED:
                    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn("example handle", result.stderr)
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stderr, "")

    def test_a_build_host_path_stops_a_release_archive_only(self) -> None:
        # The same phase holds the executable to the paths of the machine that built it.
        fixture = Fixture(self.root)
        fixture.write_info(fixture.app, CFBundleExecutable="Andarium")
        (fixture.app / "Andarium").write_bytes(macho({"__text": b"/Users/NAME/work/file.c\0"}))
        for build in self.BUILDS:
            with self.subTest(build):
                result = self.run_phase(*build, fixture)
                if build in self.CHECKED:
                    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn("names a path under a home directory", result.stderr)
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)

    def test_an_explicit_release_install_is_checked_like_an_archive(self) -> None:
        # Xcode gives an archive and an explicit `xcodebuild install` of Release or AltStore the
        # same action, and both produce what is handed out: the phase checks both,
        # so an explicit install refuses the example handle too (no archive
        # variable is set here, as for an explicit install).
        fixture = Fixture(self.root)
        fixture.write_info(fixture.app, AndariumFollowXHandle="example_handle")
        for configuration in ("Release", "AltStore"):
            with self.subTest(configuration):
                result = self.run_phase(configuration, "install", fixture)
                self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn("example handle", result.stderr)

    def test_an_archive_with_no_follow_handle_or_the_developers_own_passes(self) -> None:
        fixture = Fixture(self.root)
        for info in ({}, {"AndariumFollowXHandle": ""}, {"AndariumFollowXHandle": "a_developer"}):
            fixture.write_info(fixture.app, **info)
            for build in self.CHECKED:
                with self.subTest(info=info, build=build):
                    result = self.run_phase(*build, fixture)
                    self.assertEqual(result.returncode, 0, result.stderr)

    def test_the_accepted_release_passes_the_phase_in_every_build(self) -> None:
        fixture = Fixture(self.root)
        for build in self.BUILDS:
            with self.subTest(build):
                result = self.run_phase(*build, fixture)
                self.assertEqual(result.returncode, 0, result.stderr)


KERNARIUM_PROJECT = REPOSITORY / "Kernarium/Kernarium.xcodeproj/project.pbxproj"
ARM64_FRAMEWORK = "KRuntime_6_18_4K"
ARM64_DESCRIPTOR = "kernel/mainline-6.18/artifacts/accepted-4k.env"
ARM64_ID = "20261201-6.18.99-ks98"
ARM64_RELEASE = "6.18.99-g0a0a0a0a0a0a"
ARM64_CONFIG = CONFIG + "CONFIG_ARM64_FIXTURE=y\n"


def kernarium_phase() -> str:
    """The script of the Kernarium target's "Check embedded artifacts" phase (a project in the
    old property list format, which plutil reads)."""
    converted = subprocess.run(
        ["plutil", "-convert", "json", "-o", "-", str(KERNARIUM_PROJECT)],
        check=True,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=60,
    )
    objects = json.loads(converted.stdout)["objects"]
    target = next(
        o
        for o in objects.values()
        if o.get("isa") == "PBXNativeTarget" and o.get("name") == "Kernarium"
    )
    found = [
        objects[phase]["shellScript"]
        for phase in target["buildPhases"]
        if objects[phase].get("name") == "Check embedded artifacts"
    ]
    if len(found) != 1:
        raise AssertionError(f"expected one build phase named Check embedded artifacts: {found}")
    return found[0]


class KernariumBuildPhaseTests(unittest.TestCase):
    """Kernarium's archive holds both runtimes it embeds to their accepted kernel bundles, as
    Andarium's holds its Android one."""

    BUILDS = BuildPhaseTests.BUILDS
    CHECKED = (("Release", "install"),)

    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.script = kernarium_phase()
        self.fixture = Fixture(self.root)
        repo = self.fixture.repo
        write(repo, "kernel/mainline-6.18/config/mainline.fragment", "CONFIG_ARM64_FIXTURE=y\n")
        write(
            repo,
            ARM64_DESCRIPTOR,
            f"UML_KERNEL_ARTIFACT_RELEASE_ID='{ARM64_ID}'\n"
            f"UML_KERNEL_ARTIFACT_RELEASE='{ARM64_RELEASE}'\n"
            f"UML_KERNEL_ARTIFACT_FINAL_TREE='{TREE}'\n" + abi_record(),
        )
        commit(repo, "accept the arm64 kernel")
        self.app = self.fixture.app
        self.embed(ARM64_FRAMEWORK)

    def embed(self, name: str, release: str = ARM64_RELEASE, config: str = ARM64_CONFIG) -> None:
        directory = self.app / "Frameworks" / f"{name}.framework"
        shutil.rmtree(directory, ignore_errors=True)
        directory.mkdir(parents=True)
        (directory / name).write_bytes(macho({"__uml_elf": kernel_image(release, config)}))
        (directory / "Info.plist").write_bytes(runtime_info(name, release))

    def run_phase(self, configuration: str, action: str):
        # The phase's own text, with the checker named by path and the repository the
        # fixture's, as an archive's work tree is.
        command = self.script.replace(
            '"$SRCROOT/../scripts/check-embedded-artifacts.py"',
            f'"{SCRIPT}" --repository "{self.fixture.repo}"',
        )
        self.assertIn(str(SCRIPT), command)
        return subprocess.run(
            ["/bin/sh", "-c", command],
            env={
                "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
                "CONFIGURATION": configuration,
                "ACTION": action,
                "SRCROOT": str(REPOSITORY / "Kernarium"),
                "TARGET_BUILD_DIR": str(self.app.parent),
                "WRAPPER_NAME": self.app.name,
            },
            check=False,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def assert_only_a_release_archive_refuses(self, message: str) -> None:
        for build in self.BUILDS:
            with self.subTest(build):
                result = self.run_phase(*build)
                if build in self.CHECKED:
                    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn(message, result.stderr)
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stderr, "")

    def test_the_phase_names_the_application_and_both_kernels_it_embeds(self) -> None:
        self.assertIn('--app "$TARGET_BUILD_DIR/$WRAPPER_NAME"', self.script)
        self.assertIn("--kernel arm64", self.script)
        self.assertIn("--kernel android", self.script)
        # Kernarium embeds no Android system image and no AOT framework, and no x86_64 runtime.
        for name in ("--android-release", "--aot", "--kernel x86_64"):
            self.assertNotIn(name, self.script)

    def test_the_accepted_kernels_pass_the_phase_in_every_build(self) -> None:
        for build in self.BUILDS:
            with self.subTest(build):
                result = self.run_phase(*build)
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_linux_runtime_that_is_not_the_accepted_kernel_stops_a_release_archive_only(
        self,
    ) -> None:
        self.embed(ARM64_FRAMEWORK, release="6.18.98-gdeadbeef0000")
        self.assert_only_a_release_archive_refuses(
            f"the kernel in {ARM64_FRAMEWORK} is not the one"
        )

    def test_an_android_runtime_that_is_not_the_accepted_kernel_stops_a_release_archive_only(
        self,
    ) -> None:
        self.embed(FRAMEWORK, release="6.18.98-gdeadbeef0000", config=CONFIG)
        self.assert_only_a_release_archive_refuses(f"the kernel in {FRAMEWORK} is not the one")

    def test_a_missing_runtime_stops_a_release_archive_only(self) -> None:
        shutil.rmtree(self.app / "Frameworks" / f"{ARM64_FRAMEWORK}.framework")
        self.assert_only_a_release_archive_refuses(f"the application embeds no {ARM64_FRAMEWORK}")

    def test_a_kernel_behind_its_series_stops_a_release_archive_only(self) -> None:
        # A patch the accepted bundle lacks: the archive would carry a kernel older than the commit.
        repo = self.fixture.repo
        write(repo, "kernel/common/patches/0002-new.patch", "new\n")
        write(repo, METADATA, f"UML_KERNEL_FINAL_TREE='{OTHER_TREE}'\n")
        commit(repo, "change the series")
        self.assert_only_a_release_archive_refuses("is behind its patch series")


X86_FRAMEWORK = "KRuntime_X86_64_6_18_4K"
X86_DESCRIPTOR = "kernel/mainline-6.18/slices/x86_64/artifacts/accepted-4k.env"
X86_METADATA = "kernel/mainline-6.18/slices/x86_64/patches/metadata.env"
X86_CONFIG = "CONFIG_UML=y\nCONFIG_MODULES=n\nCONFIG_HZ=100\nCONFIG_BINFMT_MISC=y\n"


sys.path.insert(0, str(REPOSITORY / "tests/tooling/kernel"))
from test_kernel_artifact_contract import kernel_elf, manifest as kernel_manifest  # noqa: E402

sys.path.insert(0, str(REPOSITORY / "kernel/common/artifacts"))
import kernel_artifact  # noqa: E402


class X86KernelFixture:
    """A repository whose accepted x86_64 kernel bundle is current, and an application
    that embeds the runtime framework that packages it."""

    def __init__(self, root: Path) -> None:
        self.root = root
        self.repo = root / "repo"
        self.repo.mkdir()
        git(self.repo, "init", "-q", ".")
        write(self.repo, ".gitignore", "/.build/\n")
        write(self.repo, "kernel/common/patches/0001-one.patch", "one\n")
        write(self.repo, "kernel/mainline-6.18/patches/series/0001-two.patch", "two\n")
        write(
            self.repo,
            "kernel/mainline-6.18/slices/x86_64/patches/series/0001-three.patch",
            "three\n",
        )
        write(self.repo, X86_METADATA, f"UML_KERNEL_FINAL_TREE='{TREE}'\n")
        write(
            self.repo,
            "kernel/common/config/darwin-uml.fragment",
            "CONFIG_UML=y\nCONFIG_MODULES=n\n",
        )
        write(self.repo, "kernel/mainline-6.18/config/mainline.fragment", "CONFIG_HZ=100\n")
        write(
            self.repo,
            "kernel/mainline-6.18/slices/x86_64/config/userspace.fragment",
            "CONFIG_BINFMT_MISC=y\n",
        )
        self.install_kernel()
        commit(self.repo, "accept the x86_64 kernel")
        self.app = root / "Deckarium.app"

    @staticmethod
    def image(release: str = KERNEL_RELEASE) -> bytes:
        return bytes(kernel_elf(["darwin_uml_fixture"], with_btf=True)) + kernel_image(
            release, X86_CONFIG
        )

    def install_kernel(self) -> None:
        manifest = kernel_manifest(kernel_artifact, "mainline-6.18", "x86_64", 4096)
        manifest.update(
            release_id=KERNEL_ID,
            release=KERNEL_RELEASE,
            directory_name=f"mainline-6.18-x86_64-4k-{KERNEL_ID}",
        )
        manifest["source"]["final_tree"] = TREE
        common = "kernel/common/abi"
        write(
            self.repo,
            f"{common}/identity.env",
            "DARWIN_UML_ABI_VERSION=1\nDARWIN_UML_ABI_FINGERPRINT='0x0000000000000001'\n",
        )
        write(self.repo, f"{common}/darwin_uml_fixture.h", "int darwin_uml_fixture(void);\n")
        write(self.repo, f"{common}/import-policy.tsv", "symbol\tavailability\trationale\n")
        self.bundle = self.repo / ".build/kernel/artifacts" / manifest["directory_name"]
        (self.bundle / "kernel").mkdir(parents=True)
        config = (
            X86_CONFIG
            + "\n"
            + "\n".join(
                f"CONFIG_{key}={value}"
                for key, value in {
                    "64BIT": "y",
                    "ARM64": "y",
                    "PAGE_SHIFT": "12",
                    "PAGE_SIZE_4KB": "y",
                    "UML_X86_64_USERSPACE_ONLY": "y",
                    "BPF": "y",
                    "BPF_SYSCALL": "y",
                    "CGROUP_BPF": "y",
                    "DEBUG_INFO_BTF": "y",
                }.items()
            )
        )
        payload = {
            "kernel/vmlinux": self.image(),
            "kernel/config": config.encode(),
            "kernel/kernel.release": KERNEL_RELEASE.encode(),
        }
        for entry in manifest["inventory"]:
            data = payload.get(entry["path"], b"fixture\n")
            (self.bundle / entry["path"]).write_bytes(data)
            entry["size"] = len(data)
        (self.bundle / "kernel-artifact.json").write_text(json.dumps(manifest))
        identity = {
            "SCHEMA": manifest["schema_version"],
            "RELEASE_ID": KERNEL_ID,
            "DIRECTORY_NAME": manifest["directory_name"],
            "FAMILY": manifest["family"],
            "SLICE": "x86_64",
            "RELEASE": KERNEL_RELEASE,
            "PAGE_SIZE": 4096,
            "FINAL_TREE": TREE,
            "ABI_VERSION": 1,
            "ABI_FINGERPRINT": manifest["abi"]["fingerprint"],
        }
        write(
            self.repo,
            X86_DESCRIPTOR,
            "".join(f"UML_KERNEL_ARTIFACT_{key}='{value}'\n" for key, value in identity.items()),
        )

    def package(self, framework: str | None = X86_FRAMEWORK, release: str = KERNEL_RELEASE) -> Path:
        """The application, with the framework named FRAMEWORK holding a kernel of RELEASE, or none."""
        shutil.rmtree(self.app, ignore_errors=True)
        self.app.mkdir()
        if framework is not None:
            directory = self.app / "Frameworks" / f"{framework}.framework"
            directory.mkdir(parents=True)
            (directory / framework).write_bytes(macho({"__uml_elf": self.image(release)}))
            (directory / "Info.plist").write_bytes(runtime_info(framework))
        return self.app

    def run(self, *arguments: str):
        environment = {
            key: value for key, value in os.environ.items() if key != "PENDING_INPUTS_DECISION"
        }
        return subprocess.run(
            [
                sys.executable,
                "-B",
                str(SCRIPT),
                "--repository",
                str(self.repo),
                "--kernel",
                "x86_64",
                *arguments,
            ],
            env=environment,
            check=False,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=120,
        )


class X86KernelTests(unittest.TestCase):
    """The x86_64 kernel is bound to the application that embeds its runtime, as the Android one is."""

    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.fixture = X86KernelFixture(self.root)

    def test_an_application_with_the_accepted_kernel_in_its_runtime_passes(self) -> None:
        app = self.fixture.package()
        result = self.fixture.run("--app", str(app))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(
            "the packaged kernel holds every configuration symbol requested", result.stdout
        )

    def test_a_kernel_with_matching_identity_but_changed_bytes_fails(self) -> None:
        app = self.fixture.package()
        executable = app / "Frameworks" / f"{X86_FRAMEWORK}.framework" / X86_FRAMEWORK
        executable.write_bytes(macho({"__uml_elf": self.fixture.image() + b"changed"}))
        result = self.fixture.run("--app", str(app))
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("differs from the verified accepted kernel image", result.stderr)

    def test_a_matching_kernel_requires_a_verified_bundle(self) -> None:
        app = self.fixture.package()
        (self.fixture.bundle / "kernel/kernel.release").write_text("invalid-release")
        result = self.fixture.run("--app", str(app))
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("cannot verify the installed accepted kernel bundle", result.stderr)

    def test_an_application_without_the_runtime_framework_fails(self) -> None:
        app = self.fixture.package(framework=None)
        result = self.fixture.run("--app", str(app))
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn(f"the application embeds no {X86_FRAMEWORK}", result.stderr)

    def test_the_boot_ramdisks_bound_inventory_ends_its_pending_report(self) -> None:
        ramdisk = "tools/rootfs/boot-ramdisk"
        app = self.fixture.package(framework=None)
        arguments = ("--app", str(app), "--deckarium-image", "--acknowledgements")
        release = (*arguments, "--configuration", "Release")
        self.assertIn("boot ramdisk has no licence inventory", self.fixture.run(*release).stderr)
        shutil.copytree(REPOSITORY / ramdisk, self.fixture.repo / ramdisk)
        catalogue = "scripts/deckarium-image-licence-names.tsv"
        write(self.fixture.repo, catalogue, (REPOSITORY / catalogue).read_text(encoding="utf-8"))
        commit(self.fixture.repo, "bind the boot ramdisk's notices")
        result = self.fixture.run(*release)
        self.assertNotIn("boot ramdisk", result.stdout + result.stderr)
        (self.fixture.repo / ramdisk / "licences-x86_64/musl.txt").write_text("edited\n")
        result = self.fixture.run(*arguments, "--configuration", "Debug")
        self.assertIn("the boot ramdisk's licence inventory is unreadable", result.stderr)
        self.assertIn("uncommitted changes", result.stderr)

    def test_an_application_whose_runtime_carries_another_kernel_fails(self) -> None:
        app = self.fixture.package(release="6.18.98-g0badc0de0000")
        result = self.fixture.run("--app", str(app))
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("is not the one", result.stderr)

    def test_a_runtime_that_records_another_kernel_release_fails(self) -> None:
        app = self.fixture.package()
        directory = app / "Frameworks" / f"{X86_FRAMEWORK}.framework"
        (directory / "Info.plist").write_bytes(runtime_info(X86_FRAMEWORK, "6.18.98-g0badc0de0000"))
        result = self.fixture.run("--app", str(app))
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("does not record the kernel release", result.stderr)

    def test_the_kernel_is_read_from_the_file_the_runtime_declares_as_its_executable(self) -> None:
        for declared_release, namesake_release, passes in (
            (KERNEL_RELEASE, "6.18.98-g0badc0de0000", True),
            ("6.18.98-g0badc0de0000", KERNEL_RELEASE, False),
        ):
            app = self.fixture.package(release=namesake_release)
            directory = app / "Frameworks" / f"{X86_FRAMEWORK}.framework"
            (directory / "Declared").write_bytes(
                macho({"__uml_elf": self.fixture.image(declared_release)})
            )
            (directory / "Info.plist").write_bytes(runtime_info("Declared"))
            result = self.fixture.run("--app", str(app))
            with self.subTest(declared=declared_release):
                if passes:
                    self.assertEqual(result.returncode, 0, result.stderr)
                else:
                    self.assertNotEqual(result.returncode, 0, result.stdout)
                    self.assertIn("is not the one", result.stderr)

    def test_a_runtime_whose_info_plist_declares_no_executable_fails(self) -> None:
        app = self.fixture.package()
        (app / "Frameworks" / f"{X86_FRAMEWORK}.framework" / "Info.plist").write_bytes(
            plistlib.dumps({})
        )
        result = self.fixture.run("--app", str(app))
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn(f"the application embeds no {X86_FRAMEWORK}", result.stderr)

    @unittest.skipUnless(DECKARIUM_PROJECT.is_file(), "Deckarium is not checked out here")
    def test_the_deckarium_archive_phase_requires_the_packaged_kernel_and_image(self) -> None:
        script = build_phase("Check embedded artifacts", DECKARIUM_PROJECT)["script"]
        script = script if isinstance(script, str) else "\n".join(script)
        self.assertIn(
            '--deckarium-image --acknowledgements --configuration "$CONFIGURATION" &&', script
        )
        command = script.replace(
            '"$SRCROOT/../scripts/check-embedded-artifacts.py"',
            f'"{SCRIPT}" --repository "{self.fixture.repo}"',
        )
        app = self.fixture.package(framework=None)
        for configuration, action in (
            ("Debug", "build"),
            ("Release", "build"),
            ("Debug", "install"),
            ("Release", "install"),
        ):
            result = subprocess.run(
                ["/bin/sh", "-c", command],
                check=False,
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                timeout=120,
                env={
                    "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
                    "CONFIGURATION": configuration,
                    "ACTION": action,
                    "SRCROOT": str(REPOSITORY / "Deckarium"),
                    "TARGET_BUILD_DIR": str(app.parent),
                    "WRAPPER_NAME": app.name,
                },
            )
            with self.subTest((configuration, action)):
                if action == "install":
                    self.assertNotEqual(result.returncode, 0, result.stdout)
                    self.assertIn(f"the application embeds no {X86_FRAMEWORK}", result.stderr)
                    self.assertIn(
                        "the Deckarium image descriptor or its input list is unreadable",
                        result.stderr,
                    )
                    if configuration == "Release":
                        self.assertIn(
                            "the accepted x86-64 boot ramdisk has no licence inventory",
                            result.stderr,
                        )
                    else:
                        self.assertIn(
                            "pending for Release: the accepted x86-64 boot ramdisk", result.stdout
                        )
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)


class KernelAbiTests(unittest.TestCase):
    """An accepted kernel bundle was built for one host/kernel ABI. The tree's is the tracked
    identity, and a bundle accepted for another fails every archive, whatever is decided."""

    # The identity of the tree and the values that differ from it, written out here.
    VERSION, FINGERPRINT = "31", "0x1234abcd5678ef90"
    DESCRIPTORS = {
        "arm64": (ARM64_DESCRIPTOR, METADATA, ARM64_ID),
        "android": (KERNEL_DESCRIPTOR, METADATA, KERNEL_ID),
        "x86_64": (X86_DESCRIPTOR, X86_METADATA, "20261201-6.18.99-ks97"),
    }
    ARGUMENTS = ("--kernel", "arm64", "--kernel", "android", "--kernel", "x86_64")

    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.repo = self.root / "repo"
        self.repo.mkdir()
        git(self.repo, "init", "-q", ".")
        write(self.repo, ".gitignore", "/.build/\n")
        write(self.repo, ABI_IDENTITY, abi_identity(self.VERSION, self.FINGERPRINT))
        for name in self.DESCRIPTORS:
            self.accept(name)
        commit(self.repo, "accept the kernels")

    def accept(self, name: str, abi: str | None = None) -> None:
        """The accepted descriptor of a kernel, which records the tree's ABI unless ABI says
        what it records (the lines of the record)."""
        descriptor, metadata, release_id = self.DESCRIPTORS[name]
        write(self.repo, metadata, f"UML_KERNEL_FINAL_TREE='{TREE}'\n")
        write(
            self.repo,
            descriptor,
            f"UML_KERNEL_ARTIFACT_RELEASE_ID='{release_id}'\n"
            f"UML_KERNEL_ARTIFACT_RELEASE='{KERNEL_RELEASE}'\n"
            f"UML_KERNEL_ARTIFACT_FINAL_TREE='{TREE}'\n"
            + (abi_record(self.VERSION, self.FINGERPRINT) if abi is None else abi),
        )

    def run_check(self, *arguments: str, decision: str | None = None):
        environment = {
            key: value for key, value in os.environ.items() if key != "PENDING_INPUTS_DECISION"
        }
        if decision is not None:
            environment["PENDING_INPUTS_DECISION"] = decision
        return subprocess.run(
            [sys.executable, "-B", str(SCRIPT), "--repository", str(self.repo), *arguments],
            env=environment,
            check=False,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def test_bundles_accepted_for_the_tracked_abi_pass(self) -> None:
        result = self.run_check(*self.ARGUMENTS)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr, "")
        for name, (_, _, release_id) in self.DESCRIPTORS.items():
            self.assertIn(f"the {name} kernel bundle {release_id}", result.stdout)

    def test_a_bundle_accepted_for_another_abi_fails_whatever_the_decision(self) -> None:
        differing = {
            "version": (abi_record("30", self.FINGERPRINT), "ABI version: 30 accepted, 31 in"),
            "fingerprint": (
                abi_record(self.VERSION, "0x0000000000000030"),
                f"ABI fingerprint: 0x0000000000000030 accepted, {self.FINGERPRINT} in",
            ),
            "both": (abi_record("30", "0x0000000000000030"), "ABI version: 30 accepted"),
        }
        all_ids = " ".join(ids for _, _, ids in self.DESCRIPTORS.values())
        for name, (_, _, release_id) in self.DESCRIPTORS.items():
            for what, (record, expected) in differing.items():
                with self.subTest(kernel=name, differs=what):
                    self.accept(name, record)
                    commit(self.repo, f"accept {name} for another ABI")
                    results = [
                        self.run_check(*self.ARGUMENTS, decision=decision)
                        for decision in (None, release_id, all_ids, f"{release_id},{all_ids}")
                    ]
                    self.accept(name)
                    commit(self.repo, f"accept {name} again")
                    for result in results:
                        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                        self.assertIn(
                            f"the {name} kernel bundle {release_id} was built for another "
                            "host/kernel ABI than this tree's",
                            result.stderr,
                        )
                        self.assertIn(expected, result.stderr)
                        self.assertIn(ABI_IDENTITY, result.stderr)
                        self.assertEqual(result.stderr.count("another host/kernel ABI"), 1)
                    # And the decision names a release with no pending change.
                    self.assertIn("covers nothing", results[1].stderr)

    def test_the_rule_holds_for_each_kernel_asked_for_alone(self) -> None:
        for name, (_, _, release_id) in self.DESCRIPTORS.items():
            with self.subTest(name):
                self.accept(name, abi_record("30", self.FINGERPRINT))
                commit(self.repo, f"accept {name} for another ABI")
                result = self.run_check("--kernel", name)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn(release_id, result.stderr)
                for other in self.DESCRIPTORS:
                    if other != name:
                        self.assertEqual(self.run_check("--kernel", other).returncode, 0)
                self.accept(name)
                commit(self.repo, f"accept {name} again")

    def test_a_decision_covers_what_is_pending_and_not_the_abi(self) -> None:
        # The line is behind its series, which the user may decide to ship; the same descriptor
        # was accepted for another ABI, which nobody may.
        self.accept("arm64", abi_record("30", self.FINGERPRINT))
        commit(self.repo, "accept the arm64 kernel for another ABI")
        write(self.repo, "kernel/common/patches/0002-three.patch", "three\n")
        write(self.repo, METADATA, f"UML_KERNEL_FINAL_TREE='{OTHER_TREE}'\n")
        commit(self.repo, "kernel: add a shared topic")
        result = self.run_check("--kernel", "arm64", decision=ARM64_ID)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("was built for another host/kernel ABI", result.stderr)
        self.assertIn("behind its patch series; the archive will not carry it", result.stderr)
        # With the ABI right, the same decision lets the archive go on.
        self.accept("arm64")
        commit(self.repo, "accept the arm64 kernel again")
        write(self.repo, METADATA, f"UML_KERNEL_FINAL_TREE='{OTHER_TREE}'\n")
        commit(self.repo, "kernel: the tree moved")
        self.assertEqual(self.run_check("--kernel", "arm64", decision=ARM64_ID).returncode, 0)

    def test_a_descriptor_that_records_no_abi_or_a_tree_that_tracks_none_fails(self) -> None:
        for name in self.DESCRIPTORS:
            for record in ("", abi_record(self.VERSION, self.FINGERPRINT).splitlines(True)[0]):
                with self.subTest(kernel=name, record=record):
                    self.accept(name, record)
                    commit(self.repo, f"accept {name} without its ABI")
                    result = self.run_check("--kernel", name)
                    self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                    self.assertIn("the tracked ABI identity is unreadable", result.stderr)
                    self.accept(name)
                    commit(self.repo, f"accept {name} again")
        git(self.repo, "rm", "-q", ABI_IDENTITY)
        commit(self.repo, "remove the identity")
        result = self.run_check(*self.ARGUMENTS)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("the tracked ABI identity is unreadable", result.stderr)
        self.assertIn(ABI_IDENTITY, result.stderr)

    def test_an_uncommitted_identity_is_not_the_one_an_archive_is_checked_against(self) -> None:
        write(self.repo, ABI_IDENTITY, abi_identity("32", self.FINGERPRINT))
        result = self.run_check("--kernel", "arm64")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("have uncommitted changes", result.stderr)
        self.assertIn(ABI_IDENTITY, result.stderr)


if __name__ == "__main__":
    automation_shards.main(verbosity=2)
