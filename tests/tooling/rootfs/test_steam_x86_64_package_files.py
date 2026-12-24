#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The manifest of the pinned packages' files that the image audit compares the tree with.

The pinned lists are real list files and the package files real tar archives; a stub `zstd` decompresses them
(they are gzip here), so the tool reads them as it reads the pinned ones.
"""

from __future__ import annotations

import hashlib
import io
import os
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path
from unittest import mock

__import__("sys").dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tools/rootfs/steam-x86_64"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import omitted  # noqa: E402
import package_files  # noqa: E402
import steam_inputs as lockfile  # noqa: E402
from arch_list_fixture import desc, write_list  # noqa: E402

# (kind, path, content or link target); a kind is a tar member type.
BASE = (
    ("file", ".PKGINFO", "pkgname = base\n"),
    ("file", ".MTREE", "mtree\n"),
    ("dir", "usr/", ""),
    ("dir", "usr/lib/", ""),
    ("file", "usr/lib/libbase.so.1", "base library\n"),
    ("link", "usr/lib/libbase.so", "libbase.so.1"),
    ("hard", "usr/lib/libbase-same.so", "usr/lib/libbase.so.1"),
    ("file", "usr/include/base.h", "header\n"),
    ("file", "usr/share/man/man1/base.1", "manual\n"),
)
LIB32 = (
    ("file", "usr/lib32/libthirtytwo.so.1", "32-bit library\n"),
    ("file", "usr/lib32/libthirtytwo.a", "static\n"),
    ("file", "usr/lib32/libgo.so.25", "go\n"),
    ("file", "usr/lib32/libdropped.so", "a file the image leaves out\n"),
    ("file", "usr/bin/tool-32", "32-bit tool\n"),
)
PACKAGES = {
    "base": (BASE, ()),
    "lib32-thing": (LIB32, ("base",)),
    "lib32-left-out": ((("file", "usr/lib32/libleftout.so", "left out\n"),), ()),
    "builder-only": ((("file", "usr/bin/cc", "compiler\n"),), ()),
}
OMITTED = [
    omitted.Entry("file", "usr/lib32/libdropped.so", "lib32-thing", "1-1", "a test"),
    omitted.Entry("package", "lib32-left-out", "lib32-left-out", "1-1", "a test"),
]
# The stub reads the last argument, the archive.
ZSTD = '#!/bin/sh\nfor last; do :; done\nexec gzip -dc "$last"\n'


def archive(members) -> bytes:
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w:gz") as stream:
        for kind, path, value in members:
            entry = tarfile.TarInfo(path.rstrip("/"))
            if kind == "file":
                data = value.encode()
                entry.size = len(data)
                stream.addfile(entry, io.BytesIO(data))
                continue
            entry.type = {
                "dir": tarfile.DIRTYPE,
                "link": tarfile.SYMTYPE,
                "hard": tarfile.LNKTYPE,
                "fifo": tarfile.FIFOTYPE,
            }[kind]
            entry.linkname = value
            stream.addfile(entry)
    return buffer.getvalue()


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class PackageFiles(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.inputs = self.directory / "inputs"
        (self.inputs / "arch/packages").mkdir(parents=True)
        stubs = self.directory / "bin"
        stubs.mkdir()
        (stubs / "zstd").write_text(ZSTD)
        (stubs / "zstd").chmod(0o755)
        self.enterContext(
            mock.patch.dict(os.environ, {"PATH": f"{stubs}{os.pathsep}{os.environ['PATH']}"})
        )
        self.write_day(PACKAGES)
        self.enterContext(
            mock.patch.object(lockfile, "image_packages", lambda: ["lib32-thing", "lib32-left-out"])
        )
        self.enterContext(
            mock.patch.object(lockfile, "package_list", lambda name: ["builder-only"])
        )
        self.enterContext(mock.patch.object(omitted, "read", lambda: OMITTED))

    def write_day(self, packages) -> None:
        """The package files and the three lists, whose rows carry the files' own digests."""
        rows = []
        for name, (members, depends) in packages.items():
            data = archive(members)
            filename = f"{name}-1-1-x86_64.pkg.tar.zst"
            (self.inputs / "arch/packages" / filename).write_bytes(data)
            rows.append(desc(name, depends=depends, csize=len(data), sha256=sha(data)))
        digests = {}
        # A list names at least one package; nothing needs this one.
        unused = [desc("unused", sha256="00" * 32)]
        for repository, listed in (
            ("core", rows),
            ("extra", unused),
            ("multilib", [desc("lib32-unused")]),
        ):
            path = write_list(self.inputs / "arch" / f"{repository}.db", listed)
            digests[repository] = sha(path.read_bytes())
        self.enterContext(
            mock.patch.object(
                lockfile,
                "read_lock",
                lambda: {"arch_snapshot": "2026/10/15", "arch_repositories": digests},
            )
        )

    def test_the_manifest_is_what_the_images_packages_install_without_what_the_image_leaves_out(
        self,
    ) -> None:
        files = package_files.expected(self.inputs)
        self.assertEqual(
            files,
            {
                "usr/lib/libbase.so.1": ("file", sha(b"base library\n")),
                "usr/lib/libbase.so": ("link", "libbase.so.1"),
                "usr/lib/libbase-same.so": ("file", sha(b"base library\n")),
                "usr/lib32/libthirtytwo.so.1": ("file", sha(b"32-bit library\n")),
            },
        )

    def test_a_package_of_ours_replaces_archs_and_adds_no_package_to_the_image(self) -> None:
        ours = self.directory / "ours.pkg.tar.zst"
        ours.write_bytes(archive((("file", "usr/lib/libbase.so.1", "our base library\n"),)))
        tool = self.directory / "tool.pkg.tar.zst"
        tool.write_bytes(archive((("file", "usr/bin/cc", "our compiler\n"),)))
        files = package_files.expected(
            self.inputs,
            {"base": (ours, "1-1.1"), "builder-only": (tool, "1-1.1")},
        )
        self.assertEqual(files["usr/lib/libbase.so.1"], ("file", sha(b"our base library\n")))
        self.assertNotIn("usr/lib/libbase.so", files)
        # A build tool is no package of the image, whatever a stage built: the audit refuses its files.
        self.assertNotIn("usr/bin/cc", files)

    def test_a_package_file_that_differs_from_its_list_is_refused(self) -> None:
        path = self.inputs / "arch/packages/lib32-thing-1-1-x86_64.pkg.tar.zst"
        path.write_bytes(archive((*LIB32, ("file", "usr/lib32/libmore.so", "more\n"))))
        with self.assertRaisesRegex(
            RuntimeError, "lib32-thing-1-1-x86_64.pkg.tar.zst is not the file"
        ):
            package_files.expected(self.inputs)

    def test_a_package_that_installs_something_else_than_files_and_links_is_refused(self) -> None:
        self.write_day({**PACKAGES, "base": ((*BASE, ("fifo", "usr/lib/pipe", "")), ())})
        with self.assertRaisesRegex(RuntimeError, "no file or link: usr/lib/pipe"):
            package_files.expected(self.inputs)

    def test_a_decompression_that_fails_is_refused(self) -> None:
        stub = self.directory / "bin/zstd"
        stub.write_text(ZSTD.replace("exec gzip -dc", "gzip -dc") + "exit 1\n")
        with self.assertRaisesRegex(RuntimeError, "zstd could not read"):
            package_files.expected(self.inputs)


if __name__ == "__main__":
    unittest.main()
