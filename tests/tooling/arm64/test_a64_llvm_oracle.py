#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check how the oracle reads the version of an llvm-mc.

A build that names a package vendor prints it in front of the version; a
build from the upstream sources without one prints the project's URL first
and the version on the next line.
"""

from __future__ import annotations

import subprocess
import unittest
from pathlib import Path

import a64_llvm_oracle as oracle

REST = "  Optimized build.\n\n  Registered Targets:\n    aarch64 - AArch64 (little endian)\n"


def version_of(banner: str) -> str:
    def runner(command: list[str], **_options: object) -> subprocess.CompletedProcess[str]:
        return subprocess.CompletedProcess(command, 0, banner, "")

    return oracle.llvm_version(Path("llvm-mc"), runner)


class LlvmVersionTest(unittest.TestCase):
    def test_vendor_build(self) -> None:
        for vendor in ("Homebrew", "Apple"):
            banner = f"{vendor} LLVM version 22.1.8\n{REST}"
            self.assertEqual(version_of(banner), "22.1.8", vendor)

    def test_upstream_build(self) -> None:
        banner = f"LLVM (http://llvm.org/):\n  LLVM version 22.1.8\n{REST}"
        self.assertEqual(version_of(banner), "22.1.8")

    def test_no_version(self) -> None:
        for banner in ("", REST):
            with self.assertRaises(ValueError):
                version_of(banner)


if __name__ == "__main__":
    unittest.main()
