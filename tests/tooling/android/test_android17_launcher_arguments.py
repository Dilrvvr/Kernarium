#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The macOS Android launcher's refusal of arguments that set what it sets itself.

UML joins the launcher's arguments with spaces and Android removes quotes, so an
argument that carries a word of `androidboot.serialno=`, the density, the
timeout multiplier or the ADB authorization sets it whether it stands alone, is
quoted or shares an argument with other words. The launcher refuses each of
them before it does anything else, and the identity options are checked in the
same place. The values here are synthetic.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import key_store_cases  # noqa: E402

EMULATOR = ""
# The colour test launcher, when the build has one: the only launcher with the
# wide-colour and display-colour options.
COLOUR_TEST_EMULATOR = ""


def launcher(*arguments: str, executable: str = "") -> subprocess.CompletedProcess:
    return subprocess.run(
        [executable or EMULATOR, "--help", *arguments],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=30,
        check=False,
    )


def launch(*arguments: str) -> subprocess.CompletedProcess:
    """A start, not a help request: every release here is a path that is not there, so a
    launcher that went on would stop at the release and never reach a guest."""
    return subprocess.run(
        [EMULATOR, *arguments],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=30,
        check=False,
    )


class LauncherArgumentTests(unittest.TestCase):
    def refused(self, argument: str, reason: str) -> None:
        result = launcher(argument)
        self.assertNotEqual(result.returncode, 0, f"accepted: {argument!r}")
        self.assertIn(reason, result.stdout)
        self.assertNotIn("TESTONLY123", result.stdout.replace(argument, ""))

    def test_a_serial_number_is_refused_wherever_the_argument_carries_it(self) -> None:
        reason = "serial number follows"
        for argument in (
            "androidboot.serialno=TESTONLY123",
            "quiet androidboot.serialno=TESTONLY123",
            "quiet\tandroidboot.serialno=TESTONLY123",
            "quiet\randroidboot.serialno=TESTONLY123",
            "quiet\vandroidboot.serialno=TESTONLY123",
            "quiet\fandroidboot.serialno=TESTONLY123",
            '"androidboot.serialno=TESTONLY123"',
            "'androidboot.serialno=TESTONLY123'",
            'androidboot.serialno="TESTONLY123"',
            'androidboot.ser"ialno=TESTONLY123',
        ):
            with self.subTest(argument):
                self.refused(argument, reason)

    def test_the_other_arguments_the_launcher_sets_are_refused_the_same_way(self) -> None:
        for argument, reason in (
            ("quiet androidboot.hw_timeout_multiplier=3", "timeout multiplier"),
            ('"androidboot.hw_timeout_multiplier=3"', "timeout multiplier"),
            ("quiet androidboot.lcd_density=240", "density"),
            ("a androidboot.kernarium.adb_auth=1", "ADB authorization"),
            ("androidboot.kernarium.safe_mode=1", "safe start"),
            ("androidboot.kernarium.edges=1/804x1748/-/-/0/0/0", "screen shape"),
            ('"androidboot.kernarium.edges=off"', "screen shape"),
            ("quiet androidboot.kernarium.edges=1/804x1748/-/-/0/0/0", "screen shape"),
            # A bare key is an empty property in Android's init, and the first word of a key wins.
            ("androidboot.kernarium.edges", "screen shape"),
            ('"androidboot.kernarium.edges"', "screen shape"),
            ("quiet androidboot.kernarium.edges", "screen shape"),
            ("androidboot.kernarium.safe_mode", "safe start"),
            ("androidboot.serialno", "serial number"),
            ("androidboot.kernarium.language=ja", "language follows"),
            ('"androidboot.kernarium.language=zh-Hans-CN"', "language follows"),
            ("quiet androidboot.kernarium.language=ja", "language follows"),
            ("androidboot.kernarium.language", "language follows"),
            ('"androidboot.kernarium.language"', "language follows"),
        ):
            with self.subTest(argument):
                self.refused(argument, reason)

    def test_the_colour_test_options_are_refused_by_the_product_launcher(self) -> None:
        # The options of the colour test launcher, the guest argument they make and the
        # forms in which that argument may be carried.
        for argument, reason in (
            ("--wide-colour-boot-arg", "colour test launcher"),
            ("--display-colour=p3", "colour test launcher"),
            ("--display-colour=p3-hdr:115:both", "colour test launcher"),
            ("--display-colour", "colour test launcher"),
            ("--offer-scanout-10bit", "colour test launcher"),
            ("androidboot.kernarium.wide_colour=1", "wide-colour mode"),
            ("androidboot.kernarium.wide_colour=0", "wide-colour mode"),
            ("quiet androidboot.kernarium.wide_colour=1", "wide-colour mode"),
            ('"androidboot.kernarium.wide_colour=1"', "wide-colour mode"),
            ("androidboot.kernarium.wide_colour", "wide-colour mode"),
            ("quiet androidboot.kernarium.wide_colour", "wide-colour mode"),
            # Quotes inside the key and every ASCII white space between words, at the start
            # of a word and not.
            ('androidboot."kernarium".wide_colour=1', "wide-colour mode"),
            ("x=androidboot.kernarium.'wide_colour'=1", "wide-colour mode"),
            ('x=androidboot."kernarium".wide_colour=1', "wide-colour mode"),
            *(
                (f"quiet{separator}androidboot.kernarium.wide_colour=1", "wide-colour mode")
                for separator in "\t\n\r\v\f"
            ),
            *(
                (f'quiet{separator}androidboot."kernarium".wide_colour', "wide-colour mode")
                for separator in "\t\n\r\v\f"
            ),
        ):
            with self.subTest(argument):
                self.refused(argument, reason)

    def test_the_colour_test_launcher_takes_its_options_and_keeps_the_property_its_own(
        self,
    ) -> None:
        if not COLOUR_TEST_EMULATOR:
            self.skipTest("this build has no colour test launcher")
        for argument in (
            "--wide-colour-boot-arg",
            "--display-colour=srgb",
            "--display-colour=p3",
            "--display-colour=p3-hdr:115:both",
            "--display-colour=low-headroom",
            "--offer-scanout-10bit",
        ):
            with self.subTest(argument):
                result = launcher(argument, executable=COLOUR_TEST_EMULATOR)
                self.assertEqual(result.returncode, 0, result.stdout)
        # A value is stated, and the property is the launcher's: no argument sets it.
        for argument, reason in (
            ("--display-colour", "requires a value"),
            ("--display-colour=bogus", "--display-colour must be"),
            ("androidboot.kernarium.wide_colour=1", "wide-colour mode"),
            ("quiet androidboot.kernarium.wide_colour=1", "wide-colour mode"),
            ("androidboot.kernarium.wide_colour", "wide-colour mode"),
            ('androidboot."kernarium".wide_colour=1', "wide-colour mode"),
            ('x=androidboot."kernarium".wide_colour=1', "wide-colour mode"),
            ("quiet\randroidboot.kernarium.wide_colour=1", "wide-colour mode"),
        ):
            with self.subTest(argument):
                result = launcher(argument, executable=COLOUR_TEST_EMULATOR)
                self.assertNotEqual(result.returncode, 0, f"accepted: {argument!r}")
                self.assertIn(reason, result.stdout)

    def test_ordinary_arguments_and_the_identity_options_are_not_refused(self) -> None:
        for argument in ("quiet", "--android-serialno=TESTONLY123", "--net-mac=02:aa:bb:cc:dd:ee"):
            with self.subTest(argument):
                self.assertEqual(launcher(argument).returncode, 0, launcher(argument).stdout)

    def test_the_root_option_is_a_bare_flag_given_once(self) -> None:
        self.assertEqual(
            launcher("--android-root").returncode, 0, launcher("--android-root").stdout
        )
        result = launcher("--android-root", "--android-root")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("only once", result.stdout)

    def test_the_safe_mode_option_is_a_bare_flag_given_once(self) -> None:
        self.assertEqual(
            launcher("--android-safe-mode").returncode, 0, launcher("--android-safe-mode").stdout
        )
        result = launcher("--android-safe-mode", "--android-safe-mode")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("only once", result.stdout)

    def test_the_display_edges_option_takes_one_value_in_the_boot_form(self) -> None:
        value = "1/804x1748/0,28,250,73/322,68/124/124/37"
        self.assertEqual(
            launcher(f"--android-display-edges={value}").returncode,
            0,
            launcher(f"--android-display-edges={value}").stdout,
        )
        result = launcher(f"--android-display-edges={value}", f"--android-display-edges={value}")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("only once", result.stdout)
        # Not the grammar, too long, or a size out of range: a launch that states it wants it, so it is refused.
        for bad, reason in (
            ("", "syntax"),
            ("off", "syntax"),
            ("1/804x1748/off", "syntax"),
            ("1/804x1748/-/-/0/0", "syntax"),
            (value + " ", "syntax"),
            ("1/0x1748/-/-/0/0/0", "range"),
            ("1/804x16385/-/-/0/0/0", "range"),
            ("1/" + "0" * 100, "size"),
        ):
            with self.subTest(bad):
                result = launcher(f"--android-display-edges={bad}")
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn(f"is not a screen shape ({reason})", result.stdout)

    def test_the_language_option_takes_one_tag_of_the_boot_form(self) -> None:
        for tag in ("ja", "en-US", "zh-Hans-CN", "es-419", "pa-Arab"):
            with self.subTest(tag):
                result = launcher(f"--android-language={tag}")
                self.assertEqual(result.returncode, 0, result.stdout)
        result = launcher("--android-language=ja", "--android-language=ja")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("only once", result.stdout)
        # Not a tag of the form, or too long: a launch that states it wants it, so it is refused.
        for bad in (
            "",
            "EN-US",
            "en_US",
            "en-us",
            "english",
            "e",
            "en-US,ja-JP",
            "en-US x",
            "$(id)",
            "a" * 13,
        ):
            with self.subTest(bad):
                result = launcher(f"--android-language={bad}")
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn("is not a language tag", result.stdout)

    def test_the_identity_options_are_checked(self) -> None:
        for arguments, reason in (
            (("--android-identity=relative/identity.json",), "absolute"),
            (("--android-identity=/tmp/a.json", "--android-serialno=TESTONLY123"), "excludes"),
            (("--android-identity=/tmp/a.json", "--net-mac=02:aa:bb:cc:dd:ee"), "excludes"),
            (("--android-serialno=abc",), "6 to 20"),
            (("--android-serialno=TESTONLY123", "--android-serialno=TESTONLY456"), "only once"),
            (("--net-mac=03:aa:bb:cc:dd:ee",), "unicast"),
            (("--net-mac=02:aa:bb:cc:dd:ee", "--net-mac=02:aa:bb:cc:dd:ef"), "once"),
        ):
            with self.subTest(arguments):
                result = launcher(*arguments)
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn(reason, result.stdout)

    def test_no_network_and_identity_are_refused_before_installation(self) -> None:
        with tempfile.TemporaryDirectory(prefix="android-launcher-") as temporary:
            root = Path(temporary)
            disk = root / "data.img"
            disk.write_bytes(b"existing disk")
            identity = root / "identity.json"
            for arguments in (
                ("--no-network", f"--android-identity={identity}"),
                (f"--android-identity={identity}", "--no-network"),
            ):
                with self.subTest(arguments):
                    result = launch(
                        f"--android-release={root}/no-release",
                        f"--android-data-disk={disk}",
                        *arguments,
                    )
                    self.assertEqual(result.returncode, 1, result.stdout)
                    self.assertIn("--no-network excludes --android-identity", result.stdout)
                    self.assertEqual(disk.read_bytes(), b"existing disk")
                    self.assertEqual(list(root.iterdir()), [disk])

    def test_no_network_takes_no_value(self) -> None:
        with tempfile.TemporaryDirectory(prefix="android-launcher-") as temporary:
            root = Path(temporary)
            for value in ("", "1", "true"):
                argument = f"--no-network={value}"
                with self.subTest(argument):
                    for result in (
                        launcher(argument),
                        launch(
                            f"--android-release={root}/no-release",
                            f"--android-data-disk={root}/data.img",
                            argument,
                        ),
                    ):
                        self.assertEqual(result.returncode, 1, result.stdout)
                        self.assertIn("--no-network takes no value", result.stdout)
                    self.assertEqual(list(root.iterdir()), [])

    def test_no_network_is_a_bare_flag_in_either_order(self) -> None:
        for arguments in (
            ("--no-network",),
            ("--no-network", "--no-network"),
            ("--android-serialno=TESTONLY123", "--no-network"),
            ("--no-network", "--android-serialno=TESTONLY123"),
        ):
            with self.subTest(arguments):
                result = launcher(*arguments)
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertIn("--no-network (disable the host network provider", result.stdout)

    def test_no_network_and_network_settings_are_refused_before_installation(self) -> None:
        with tempfile.TemporaryDirectory(prefix="android-launcher-") as temporary:
            root = Path(temporary)
            for option, value in (
                ("--net-forward", "tcp:127.0.0.1:55555-80"),
                ("--app-net-forward", "55555-80"),
                ("--net-mac", "02:00:00:00:00:01"),
            ):
                setting = f"{option}={value}"
                for arguments in (("--no-network", setting), (setting, "--no-network")):
                    with self.subTest(arguments):
                        result = launch(
                            f"--android-release={root}/no-release",
                            f"--android-data-disk={root}/data.img",
                            *arguments,
                        )
                        self.assertEqual(result.returncode, 1, result.stdout)
                        self.assertIn(f"{option} requires the user network", result.stdout)
                        self.assertEqual(list(root.iterdir()), [])


class LockedFolderTests(unittest.TestCase):
    """A guest locked with Andarium's key store is Andarium's to start: the raw launcher refuses
    its folder, with one line, before it validates the release or prepares, reads or writes
    anything."""

    LOCKED = {
        "only the tries file": {"keystore-tries.json": b"{}"},
        "the index": {"keystore.json": b"{}", "data.img": b"x"},
        "any letter case": {"KeyStore-Journal.json": b"{}"},
        "a sealed file": {
            "keystore-0123456789abcdef-g1-0123456789abcdef0123456789abcdef-01234567.sealed": b"x",
        },
        "a record of schema 3": {"instance.json": b'{"schema": 3, "key_store": {}}'},
    }

    def folder(self, root: Path, files: dict) -> tuple[Path, dict]:
        folder = root / "guest"
        folder.mkdir()
        for name, content in files.items():
            (folder / name).write_bytes(content)
        return folder, {entry.name: entry.read_bytes() for entry in folder.iterdir()}

    def test_a_locked_folder_is_refused_before_anything_else_is_looked_at(self) -> None:
        for name, files in self.LOCKED.items():
            with (
                self.subTest(name),
                tempfile.TemporaryDirectory(prefix="android-launcher-") as temporary,
            ):
                root = Path(temporary)
                folder, before = self.folder(root, files)
                result = launch(
                    f"--android-release={root}/no-release", f"--android-data-disk={folder}/data.img"
                )
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn("Andarium's key store", result.stdout)
                self.assertNotIn("release", result.stdout)
                self.assertEqual(len(result.stdout.strip().splitlines()), 1, result.stdout)
                self.assertEqual({e.name: e.read_bytes() for e in folder.iterdir()}, before)

    def test_the_folder_a_link_leads_to_and_the_identity_files_folder_are_looked_at_too(
        self,
    ) -> None:
        for name, arguments in (
            (
                "a data disk that is a link into a locked folder",
                lambda root, locked, clean: [f"--android-data-disk={clean}/data.img"],
            ),
            (
                "an identity file in a locked folder",
                lambda root, locked, clean: [
                    f"--android-data-disk={clean}/data.img",
                    f"--android-identity={locked}/identity.json",
                ],
            ),
            (
                "an identity file that is a link into a locked folder",
                lambda root, locked, clean: [
                    f"--android-data-disk={clean}/data.img",
                    f"--android-identity={clean}/identity.json",
                ],
            ),
        ):
            with (
                self.subTest(name),
                tempfile.TemporaryDirectory(prefix="android-launcher-") as temporary,
            ):
                root = Path(temporary)
                locked, locked_before = self.folder(
                    root, {"data.img": b"x", "identity.json": b"x", "keystore-tries.json": b"{}"}
                )
                clean = root / "clean"
                clean.mkdir()
                if "data disk" in name:
                    (clean / "data.img").symlink_to(locked / "data.img")
                if "link" in name and "identity" in name:
                    (clean / "identity.json").symlink_to(locked / "identity.json")
                before = {e.name for e in clean.iterdir()}
                result = launch(
                    f"--android-release={root}/no-release", *arguments(root, locked, clean)
                )
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn("Andarium's key store", result.stdout)
                self.assertEqual(len(result.stdout.strip().splitlines()), 1, result.stdout)
                self.assertEqual({e.name: e.read_bytes() for e in locked.iterdir()}, locked_before)
                self.assertEqual({e.name for e in clean.iterdir()}, before)

    def test_an_identity_file_the_launch_does_not_name_is_not_looked_at(self) -> None:
        """Without --android-identity the launch neither reads nor writes an identity file, so
        where one would lie says nothing: a healthy folder whose identity.json is a link into a
        locked folder is no locked folder."""
        for name, arguments in (
            ("none stated", []),
            ("a serial number stated", ["--android-serialno=TESTONLY123"]),
        ):
            with (
                self.subTest(name),
                tempfile.TemporaryDirectory(prefix="android-launcher-") as temporary,
            ):
                root = Path(temporary)
                locked, _ = self.folder(root, {"identity.json": b"x", "keystore-tries.json": b"{}"})
                clean = root / "clean"
                clean.mkdir()
                (clean / "data.img").write_bytes(b"x")
                (clean / "instance.json").write_bytes(b'{"schema": 1}')
                (clean / "identity.json").symlink_to(locked / "identity.json")
                result = launch(
                    f"--android-release={root}/no-release",
                    f"--android-data-disk={clean}/data.img",
                    *arguments,
                )
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertNotIn("Andarium's key store", result.stdout)
                self.assertIn("release", result.stdout)

    def test_each_file_name_and_record_is_refused_or_not_as_the_cases_say(self) -> None:
        """The launcher refuses a key store file, and every record that is not one of the tools'
        own schemas 1 and 2: the cases the tools' reader and the launcher's own are tested
        against."""
        names, records = key_store_cases.read()
        cases = [
            (f"the name {case.name}", {"data.img": b"x", case.name: b"{}"}, None, case.locked)
            for case in names
        ]
        cases += [
            (f"the record {case.name}", {"data.img": b"x"}, case, not case.launcher_recognises)
            for case in records
        ]
        for name, files, record, refused in cases:
            with (
                self.subTest(name),
                tempfile.TemporaryDirectory(prefix="android-launcher-") as temporary,
            ):
                root = Path(temporary)
                folder, _ = self.folder(root, files)
                if record is not None:
                    key_store_cases.lay_out(folder, record)
                before = key_store_cases.snapshot(folder)
                result = launch(
                    f"--android-release={root}/no-release", f"--android-data-disk={folder}/data.img"
                )
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertEqual("Andarium's key store" in result.stdout, refused, result.stdout)
                self.assertEqual(
                    "real local directory" in result.stdout or "release" in result.stdout,
                    not refused,
                    result.stdout,
                )
                self.assertEqual(key_store_cases.snapshot(folder), before)

    def test_a_record_that_cannot_be_read_as_one_of_the_tools_is_refused(self) -> None:
        for name, make in (
            ("a directory", lambda path: path.mkdir()),
            (
                "a record past the bound",
                lambda path: path.write_bytes(b'{"schema": 1, "pad": "' + b"x" * 70000 + b'"}'),
            ),
        ):
            with (
                self.subTest(name),
                tempfile.TemporaryDirectory(prefix="android-launcher-") as temporary,
            ):
                root = Path(temporary)
                folder, _ = self.folder(root, {"data.img": b"x"})
                make(folder / "instance.json")
                result = launch(
                    f"--android-release={root}/no-release", f"--android-data-disk={folder}/data.img"
                )
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn("Andarium's key store", result.stdout)

    def test_a_folder_that_is_not_locked_is_not_refused_for_it(self) -> None:
        for name, files in (
            ("an empty folder", {}),
            ("a folder of the tools", {"data.img": b"x", "instance.json": b'{"schema": 2}'}),
            ("a folder that is not there", None),
        ):
            with (
                self.subTest(name),
                tempfile.TemporaryDirectory(prefix="android-launcher-") as temporary,
            ):
                root = Path(temporary)
                folder = root / "guest"
                if files is not None:
                    folder, before = self.folder(root, files)
                result = launch(
                    f"--android-release={root}/no-release", f"--android-data-disk={folder}/data.img"
                )
                self.assertNotEqual(result.returncode, 0)
                self.assertNotIn("key store", result.stdout)
                self.assertIn("release", result.stdout)
                self.assertEqual(folder.exists(), files is not None)


if __name__ == "__main__":
    EMULATOR = sys.argv.pop(1)
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        COLOUR_TEST_EMULATOR = sys.argv.pop(1)
    unittest.main()
