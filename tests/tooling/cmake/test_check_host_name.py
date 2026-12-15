#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check that scripts/check-host-name.py reads the host code of a packaged runtime.

The Kernarium framework packaging asks it for the name of the setting that only
the Simulator's runtimes read. Each case builds a small framework binary and
changes one thing: where the name is (host code, or only the guest's own
section that carries a kernel), whether the file can be read at all, and what
kind of file it is. A name inside the guest's section is no evidence either
way, and a file the check cannot read is a failure in both modes, never an
absence.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

NAME = "KERNARIUM_AUDIO_OUTPUT"
CLEAN = "int fixture(int value) { return value + 1; }\n"
HOST = f'const char *fixture(void) {{ return "{NAME}"; }}\n'
TARGETS = {
    "device": ["xcrun", "--sdk", "iphoneos", "clang", "-target", "arm64-apple-ios27.0"],
    "simulator": [
        "xcrun",
        "--sdk",
        "iphonesimulator",
        "clang",
        "-target",
        "arm64-apple-ios27.0-simulator",
    ],
}
CHECKER = Path()


def run(*command: str | Path, timeout: int = 120) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(part) for part in command],
        check=False,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=timeout,
    )


class Fixtures(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.directory = Path(tempfile.mkdtemp(prefix="check-host-name-"))
        cls.addClassCleanup(shutil.rmtree, cls.directory, True)

    @classmethod
    def build(
        cls, name: str, source: str, target: str = "device", guest: bytes | None = None
    ) -> Path:
        """A library whose code is `source`, with `guest` as the guest's own section if it is given."""
        output = cls.directory / f"{name}.dylib"
        (cls.directory / f"{name}.c").write_text(source, encoding="utf-8")
        extra = []
        if guest is not None:
            (cls.directory / f"{name}.guest").write_bytes(guest)
            extra = ["-Wl,-sectcreate,__TEXT,__uml_elf," + str(cls.directory / f"{name}.guest")]
        done = run(
            *TARGETS[target], "-dynamiclib", cls.directory / f"{name}.c", "-o", output, *extra
        )
        assert done.returncode == 0, done.stderr
        assert (guest is None) or guest in output.read_bytes(), (
            "the guest section is not in the file"
        )
        return output

    def check(self, mode: str, path: Path) -> subprocess.CompletedProcess[str]:
        return run(sys.executable, "-B", CHECKER, mode, NAME, path)

    def holds(self, mode: str, path: Path) -> None:
        done = self.check(mode, path)
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)

    def fails(self, mode: str, path: Path, expect: str) -> None:
        done = self.check(mode, path)
        self.assertNotEqual(done.returncode, 0, f"{mode} {path.name} should fail")
        self.assertIn(expect, done.stderr)


class HostCode(Fixtures):
    def test_the_name_in_the_host_code_is_present_and_not_absent(self) -> None:
        for target in TARGETS:
            carrier = self.build(f"host-{target}", HOST, target)
            with self.subTest(target):
                self.holds("--present", carrier)
                self.fails("--absent", carrier, "carries KERNARIUM_AUDIO_OUTPUT in its host code")

    def test_code_without_the_name_is_absent_and_not_present(self) -> None:
        for target in TARGETS:
            clean = self.build(f"clean-{target}", CLEAN, target)
            with self.subTest(target):
                self.holds("--absent", clean)
                self.fails(
                    "--present", clean, "does not carry KERNARIUM_AUDIO_OUTPUT in its host code"
                )

    def test_the_name_only_in_the_guests_section_is_neither_present_nor_a_trace(self) -> None:
        # The kernel image rides in a section of its own and may name anything.
        guest = self.build("guest-only", CLEAN, guest=b"\0UML_ROOTFS\0" + NAME.encode() + b"\0")
        self.holds("--absent", guest)
        self.fails("--present", guest, "does not carry KERNARIUM_AUDIO_OUTPUT in its host code")

    def test_the_name_in_both_the_guest_and_the_host_is_the_hosts(self) -> None:
        both = self.build("both", HOST, guest=b"\0" + NAME.encode() + b"\0")
        self.holds("--present", both)
        self.fails("--absent", both, "carries KERNARIUM_AUDIO_OUTPUT in its host code")


class UnreadableFiles(Fixtures):
    """A file the check cannot read as host code is a failure in both modes."""

    def test_a_file_that_cannot_be_opened_fails_both_ways(self) -> None:
        unreadable = self.directory / "unreadable.dylib"
        shutil.copyfile(self.build("readable", CLEAN), unreadable)
        unreadable.chmod(0)
        self.addCleanup(unreadable.chmod, stat.S_IRUSR | stat.S_IWUSR)
        if os.access(unreadable, os.R_OK):
            self.skipTest("the account reads files whatever their mode")
        for mode in ("--absent", "--present"):
            with self.subTest(mode):
                self.fails(mode, unreadable, "cannot be read as host code")

    def test_a_missing_file_fails_both_ways(self) -> None:
        for mode in ("--absent", "--present"):
            with self.subTest(mode):
                self.fails(mode, self.directory / "missing.dylib", "cannot be read as host code")

    def test_a_file_that_is_no_mach_o_fails_both_ways_even_if_it_holds_the_name(self) -> None:
        text = self.directory / "text.bin"
        text.write_bytes(b"plain text that names " + NAME.encode() + b"\n")
        for mode in ("--absent", "--present"):
            with self.subTest(mode):
                self.fails(mode, text, "is no Mach-O file")

    def test_a_container_the_archive_check_does_not_read_fails_both_ways(self) -> None:
        archive = self.directory / "archive.a"
        archive.write_bytes(b"!<arch>\n" + NAME.encode() + bytes(64))
        for mode in ("--absent", "--present"):
            with self.subTest(mode):
                self.fails(mode, archive, "a static library archive")

    def test_a_truncated_mach_o_fails_both_ways(self) -> None:
        whole = self.build("whole", HOST).read_bytes()
        cut = self.directory / "cut.dylib"
        cut.write_bytes(whole[:24])
        for mode in ("--absent", "--present"):
            with self.subTest(mode):
                self.fails(mode, cut, "cannot be read as host code")

    def test_every_path_is_judged_and_the_first_failure_does_not_hide_the_rest(self) -> None:
        clean, carrier = self.build("many-clean", CLEAN), self.build("many-host", HOST)
        done = run(
            sys.executable,
            "-B",
            CHECKER,
            "--absent",
            NAME,
            clean,
            carrier,
            self.directory / "many-missing",
        )
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("many-host.dylib: carries", done.stderr)
        self.assertIn("many-missing: cannot be read", done.stderr)
        self.assertNotIn("many-clean", done.stderr)


class Universal(Fixtures):
    """The slices of a universal file are read with the archive check's own notion of host code."""

    def test_the_name_in_the_second_slice_is_found_and_only_in_its_guest_section_is_not(
        self,
    ) -> None:
        clean = self.build("slice-clean", CLEAN)
        host = self.build("slice-host", HOST)
        guest = self.build("slice-guest", CLEAN, guest=b"\0" + NAME.encode() + b"\0")
        for wide in (False, True):
            marked = self.directory / f"universal-host-{wide}.dylib"
            quiet = self.directory / f"universal-guest-{wide}.dylib"
            for output, second in ((marked, host), (quiet, guest)):
                # A slice of another architecture, so that lipo accepts the pair.
                other = self.directory / f"{output.stem}-e.dylib"
                done = run(
                    *TARGETS["device"][:-1],
                    "arm64e-apple-ios27.0",
                    "-dynamiclib",
                    second.with_suffix(".c"),
                    "-o",
                    other,
                    *(
                        ["-Wl,-sectcreate,__TEXT,__uml_elf," + str(second.with_suffix(".guest"))]
                        if second.with_suffix(".guest").exists()
                        else []
                    ),
                )
                self.assertEqual(done.returncode, 0, done.stderr)
                done = run(
                    "xcrun",
                    "lipo",
                    "-create",
                    *(["-fat64"] if wide else []),
                    clean,
                    other,
                    "-output",
                    output,
                )
                self.assertEqual(done.returncode, 0, done.stderr)
            with self.subTest(wide=wide):
                self.holds("--present", marked)
                self.fails("--absent", marked, "carries KERNARIUM_AUDIO_OUTPUT in its host code")
                self.holds("--absent", quiet)
                self.fails(
                    "--present", quiet, "does not carry KERNARIUM_AUDIO_OUTPUT in its host code"
                )


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--checker", type=Path, required=True)
    options, remaining = parser.parse_known_args()
    CHECKER = options.checker.resolve()
    unittest.main(argv=[sys.argv[0], *remaining], verbosity=2)
