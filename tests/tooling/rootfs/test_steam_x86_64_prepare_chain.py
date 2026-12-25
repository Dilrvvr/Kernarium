#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The preparation tool hands the real roots script a keyring whose signature a byte check cannot judge.

`prepare-inputs.py` checks every package against the digest and the signature bytes its list row records, and the
keyring package is one of them. A signature file that is the row's own bytes passes all of it whether or not
the signature is one. These cases run the tool on a synthetic day and then the real `prepare-base.sh` on the
stub tools of `test_steam_x86_64_prepare_base.py`: only a signature that verifies gets as far as pacman.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import unittest
from dataclasses import dataclass
from pathlib import Path
from unittest import mock

__import__("sys").dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tools/rootfs/steam-x86_64"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import arch_archive_fixture  # noqa: E402
import test_steam_x86_64_image as image_tests  # noqa: E402
import test_steam_x86_64_prepare_base as stubs  # noqa: E402

REAL_RUN = subprocess.run
REAL_TAR = shutil.which("tar") or "tar"


@dataclass(frozen=True)
class SignedKeyring(arch_archive_fixture.Fake):
    """The keyring package, a tar carrying the lock's master keys, with the signature bytes of the row and sidecar."""

    masters: tuple[str, ...] = ()
    signed_by: str = ""
    over: bytes | None = None

    @property
    def content(self) -> bytes:
        return stubs.keyring_package_of(list(self.masters))

    @property
    def signature(self) -> bytes:
        if not self.signed_by:
            return super().signature
        return stubs.signature_over(
            self.content if self.over is None else self.over, self.signed_by
        )


class RealRootsScript(image_tests.ArchiveCase):
    """The tool on a synthetic day, with the real roots script on stub tools. `signed_by` and `over` make the
    keyring's signature (the row's bytes, which the sidecar repeats); with neither it is bytes of no signature."""

    signed_by = ""
    over: bytes | None = None

    def setUp(self) -> None:
        self.masters = tuple(image_tests.REAL_LOCK["arch_keyring"]["master_keys"])
        keyring = SignedKeyring(
            "archlinux-keyring",
            "20261204-1",
            "core",
            masters=self.masters,
            signed_by=self.signed_by,
            over=self.over,
        )
        packages = tuple(
            keyring if item.name == keyring.name else item for item in arch_archive_fixture.PACKAGES
        )
        self.enterContext(mock.patch.object(arch_archive_fixture, "PACKAGES", packages))
        super().setUp()
        self.stub_bin = self.directory / "bin"
        self.stub_bin.mkdir()
        for name, text in stubs.STUBS.items():
            stubs.write_executable(self.stub_bin / name, text)
        self.stub_log = self.directory / "stub.log"
        self.stub_log.write_text("")

    def prepare_base(self, command, check=False, pass_fds=(), env=None):
        variables = {
            **env,
            "PATH": f"{self.stub_bin}{os.pathsep}{env['PATH']}",
            "REAL_TAR": REAL_TAR,
            "STUB_LOG": str(self.stub_log),
            "STUB_CONFIGS": str(self.directory / "configs"),
            "STUB_TRUSTED": " ".join(self.masters),
            "STUB_KEYS": f"{stubs.SIGNER}:fully",
            "STUB_COMMANDS": " ".join(stubs.COMMANDS),
            "STUB_FAIL": "",
            "STUB_OMIT": "",
            "STUB_OMIT_ROOT": "",
            "STUB_PACMAN_BROKEN": "",
            "STUB_KEY_FAIL": "",
        }
        return REAL_RUN(
            command,
            check=check,
            pass_fds=pass_fds,
            env=variables,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def stub_lines(self) -> list[str]:
        return self.stub_log.read_text().splitlines()

    def assert_refused_by_the_script(self) -> None:
        row = self.archive.packages["archlinux-keyring"]
        with self.assertRaises(subprocess.CalledProcessError) as refused:
            self.prepare()
        self.assertIn("the keyring package signature does not verify", refused.exception.stderr)
        # The tool took the package and the sidecar: the digest of the row, the signature bytes of the row.
        package = self.root / "arch/packages" / row.filename
        self.assertEqual(package.read_bytes(), row.content)
        self.assertEqual(
            (self.root / "arch/packages" / f"{row.filename}.sig").read_bytes(), row.signature
        )
        self.assertTrue(row.signature)
        self.assertTrue((self.root / "packages.tsv").is_file())
        # The script asked gpg, and pacman never ran; no root was made and nothing is receipted.
        lines = self.stub_lines()
        self.assertTrue(any(line.startswith("gpg --verify") for line in lines))
        self.assertFalse(any(line.startswith("pacman -U") for line in lines))
        self.assertFalse((self.root / "base.tar.zst").exists())
        self.assertFalse((self.root / "inputs.json").exists())


class VerifiedSignature(RealRootsScript):
    signed_by = stubs.SIGNER

    def test_a_signature_that_verifies_goes_through_to_the_roots(self) -> None:
        self.prepare()
        self.assertTrue((self.root / "inputs.json").is_file())
        lines = self.stub_lines()
        verified = [index for index, line in enumerate(lines) if line.startswith("gpg --verify")]
        self.assertEqual(len(verified), 1)
        transactions = [index for index, line in enumerate(lines) if line.startswith("pacman -U")]
        self.assertEqual(len(transactions), 4)
        self.assertLess(verified[0], transactions[0])
        # The script unpacked the lock's four Debian packages, as the tool named them.
        self.assertEqual(
            [line for line in lines if line.startswith("dpkg-deb -x ")],
            [f"dpkg-deb -x {Path(e['filename']).name}" for e in self.lock["host_packages"]],
        )


class SignatureThatIsNoSignature(RealRootsScript):
    def test_the_script_refuses_what_every_byte_check_of_the_tool_passed(self) -> None:
        self.assert_refused_by_the_script()


class SignatureOverOtherBytes(RealRootsScript):
    signed_by = stubs.SIGNER
    over = b"another package"

    def test_the_script_refuses_what_every_byte_check_of_the_tool_passed(self) -> None:
        self.assert_refused_by_the_script()


class SignatureOfAnUnknownKey(RealRootsScript):
    signed_by = "stranger"

    def test_the_script_refuses_what_every_byte_check_of_the_tool_passed(self) -> None:
        self.assert_refused_by_the_script()


if __name__ == "__main__":
    unittest.main()
