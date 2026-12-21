#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Steam's Deck mode in the Deckarium image: the system settings its first-start pages choose, the
stand-ins for what it asks of a handheld, and the data disk's two-number layout rule."""

from __future__ import annotations

import contextlib
import errno
import importlib.machinery
import importlib.util
import io
import json
import os
import re
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock
from xml.etree import ElementTree

__import__("sys").dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[3]
PRODUCER = ROOT / "tools/rootfs/steam-x86_64"
OVERLAY = PRODUCER / "overlay"
LIBEXEC = OVERLAY / "usr/local/libexec"
sys.path.insert(0, str(LIBEXEC))
import kernarium_system as system  # noqa: E402


def load(name: str, path: Path):
    loader = importlib.machinery.SourceFileLoader(name, str(path))
    spec = importlib.util.spec_from_loader(name, loader)
    assert spec
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    loader.exec_module(module)
    return module


storage = load("deck_mode_storage", LIBEXEC / "kernarium-storage.py")
SET_TIMEZONE = OVERLAY / "usr/bin/steamos-polkit-helpers/steamos-set-timezone"
set_timezone = load("deck_mode_set_timezone", SET_TIMEZONE)
UPDATE = OVERLAY / "usr/bin/steamos-polkit-helpers/steamos-update"
SELECT_BRANCH = OVERLAY / "usr/bin/steamos-select-branch"


def zoneinfo(directory: Path) -> Path:
    """A small time zone database: zones, a link inside it, and the entries that are no zone."""
    base = directory / "zoneinfo"
    for name in (
        "UTC",
        "Europe/Berlin",
        "America/New_York",
        "America/Argentina/Buenos_Aires",
        "Etc/GMT+5",
    ):
        path = base / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b"TZif2" + bytes(40))
    (base / "US").mkdir()
    (base / "US/Eastern").symlink_to("../America/New_York")
    (base / "zone.tab").write_text("# not a zone\n")
    (base / "Bogus").write_text("not time zone data\n")
    (base / "Evil").symlink_to("/etc/hosts")
    return base


class SystemSettings(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.zones = zoneinfo(self.directory)
        self.state = self.directory / "state"
        self.state.mkdir()
        self.run_directory = self.directory / "run"

    def apply(self) -> tuple[str, str]:
        return system.apply(self.state, self.run_directory, self.zones)

    def test_a_zone_is_a_plain_name_of_a_time_zone_file_inside_the_database(self) -> None:
        for zone in (
            "UTC",
            "Europe/Berlin",
            "America/Argentina/Buenos_Aires",
            "Etc/GMT+5",
            "US/Eastern",
        ):
            with self.subTest(zone=zone):
                self.assertEqual(system.zone_file(zone, self.zones), self.zones / zone)
        for zone in (
            "",
            "Mars/Olympus",
            "../etc/hosts",
            "/etc/hosts",
            "Europe/../UTC",
            "Europe",
            "zone.tab",
            "Evil",
            "Bogus",
            "a/b/c/d",
            "UTC\n",
            "UTC ",
            "Europe/Berlin\x00",
            "utc;rm",
            "-",
            "Europe//Berlin",
        ):
            with self.subTest(zone=zone):
                self.assertIsNone(system.zone_file(zone, self.zones))

    def test_a_zone_that_links_out_of_the_database_is_no_zone(self) -> None:
        outside = self.directory / "outside"
        outside.write_bytes(b"TZif2" + bytes(40))
        (self.zones / "Leak").symlink_to(outside)
        self.assertIsNone(system.zone_file("Leak", self.zones))

    def test_the_kept_zone_comes_back_only_if_it_is_still_a_zone(self) -> None:
        self.assertTrue(system.store_zone("Europe/Berlin", self.state, self.zones))
        self.assertEqual((self.state / "timezone").read_text(), "Europe/Berlin\n")
        self.assertEqual(system.stored_zone(self.state, self.zones), "Europe/Berlin")
        (self.state / "timezone").write_text("Europe/Nowhere\n")
        self.assertIsNone(system.stored_zone(self.state, self.zones))
        self.assertFalse(system.store_zone("../../etc/hosts", self.state, self.zones))
        self.assertEqual(
            (self.state / "timezone").read_text(), "Europe/Nowhere\n", "a refusal writes nothing"
        )

    def test_a_choice_is_written_whole_and_only_when_it_changes(self) -> None:
        self.assertTrue(system.write_state(self.state, "timezone", "UTC\n"))
        before = (self.state / "timezone").stat().st_ino
        self.assertFalse(system.write_state(self.state, "timezone", "UTC\n"))
        self.assertEqual((self.state / "timezone").stat().st_ino, before)
        self.assertTrue(system.write_state(self.state, "timezone", "Europe/Berlin\n"))
        self.assertEqual(
            sorted(entry.name for entry in self.state.iterdir()),
            ["timezone"],
            "no staging entry left",
        )

    def test_what_the_session_user_wrote_is_read_through_no_link_and_within_bounds(self) -> None:
        elsewhere = self.directory / "elsewhere"
        elsewhere.write_text("UTC\n")
        (self.state / "timezone").symlink_to(elsewhere)
        self.assertIsNone(system.read_state(self.state, "timezone"))
        (self.state / "timezone").unlink()
        (self.state / "timezone").write_text("x" * (system.STATE_LIMIT + 1))
        self.assertIsNone(system.read_state(self.state, "timezone"))
        (self.state / "timezone").unlink()
        (self.state / "timezone").mkdir()
        self.assertIsNone(system.read_state(self.state, "timezone"))
        (self.state / "timezone").rmdir()
        (self.state / "timezone").write_bytes(b"\xff\xfe")
        self.assertIsNone(system.read_state(self.state, "timezone"))
        self.assertIsNone(system.read_state(self.state, "absent"))

    def test_the_system_points_at_the_kept_choices_and_at_the_defaults_without_them(self) -> None:
        self.assertEqual(self.apply(), (system.DEFAULT_ZONE, system.DEFAULT_LOCALE))
        self.assertEqual(os.readlink(self.run_directory / "localtime"), str(self.zones / "UTC"))
        self.assertEqual((self.run_directory / "locale.conf").read_text(), "LANG=en_US.UTF-8\n")
        system.store_zone("Europe/Berlin", self.state, self.zones)
        system.store_locale("de_DE.UTF-8", self.state)
        self.assertEqual(self.apply(), ("Europe/Berlin", "de_DE.UTF-8"))
        self.assertEqual(
            os.readlink(self.run_directory / "localtime"), str(self.zones / "Europe/Berlin")
        )
        self.assertEqual((self.run_directory / "locale.conf").read_text(), "LANG=de_DE.UTF-8\n")
        self.assertEqual(
            sorted(entry.name for entry in self.run_directory.iterdir()),
            ["locale.conf", "localtime"],
            "no staging entry left",
        )

    def test_a_choice_the_session_user_made_up_never_reaches_the_system(self) -> None:
        for text in (
            "LANG=xx_XX.UTF-8\n",
            "LANG=de_DE.UTF-8\nLC_ALL=C\n",
            "LANG=de_DE.UTF-8;id\n",
            "de_DE\n",
            "",
            "LANG=de_DE.ISO-8859-1\n",
            "LANG=../x\n",
        ):
            with self.subTest(text=text):
                (self.state / "locale.conf").write_text(text)
                (self.state / "timezone").write_text("../../etc/hosts\n")
                self.assertEqual(self.apply(), (system.DEFAULT_ZONE, system.DEFAULT_LOCALE))

    def test_a_changed_choice_leaves_the_marker_and_one_that_did_not_change_leaves_none(
        self,
    ) -> None:
        self.assertFalse((self.state / system.PENDING).exists())
        system.store_zone("Europe/Berlin", self.state, self.zones)
        self.assertEqual((self.state / system.PENDING).read_bytes(), b"")
        system.take_pending(self.state)
        system.store_zone("Europe/Berlin", self.state, self.zones)
        system.store_locale("en_US.UTF-8", self.state)
        self.assertTrue((self.state / system.PENDING).exists(), "the locale file was new")
        system.take_pending(self.state)
        system.store_locale("en_US.UTF-8", self.state)
        self.assertFalse(
            (self.state / system.PENDING).exists(), "the same choice again changes nothing"
        )
        self.assertFalse(system.store_zone("../../etc/hosts", self.state, self.zones))
        self.assertFalse((self.state / system.PENDING).exists(), "a refusal leaves no marker")

    def test_the_marker_is_there_only_after_the_choice_is_in_place(self) -> None:
        seen: list[bool] = []
        real = system.mark_pending

        def marking(state):
            seen.append((state / "timezone").read_text() == "Europe/Berlin\n")
            real(state)

        with mock.patch.object(system, "mark_pending", marking):
            system.store_zone("Europe/Berlin", self.state, self.zones)
        self.assertEqual(seen, [True])

    def test_a_marker_the_session_user_made_up_is_taken_away_whatever_it_is(self) -> None:
        system.take_pending(self.state)
        for make in (
            lambda path: path.write_text("x"),
            lambda path: path.symlink_to("/etc/hosts"),
            lambda path: path.mkdir(),
        ):
            with self.subTest(make=make):
                make(self.state / system.PENDING)
                system.take_pending(self.state)
                self.assertFalse((self.state / system.PENDING).is_symlink())
                self.assertFalse((self.state / system.PENDING).exists())

    def test_the_service_takes_the_marker_and_applies_what_the_files_say_once(self) -> None:
        system.store_zone("Europe/Berlin", self.state, self.zones)
        system.store_locale("de_DE.UTF-8", self.state)
        self.assertEqual(
            system.apply_pending(self.state, self.run_directory, self.zones),
            ("Europe/Berlin", "de_DE.UTF-8"),
        )
        self.assertFalse((self.state / system.PENDING).exists())
        self.assertEqual(
            os.readlink(self.run_directory / "localtime"), str(self.zones / "Europe/Berlin")
        )
        self.assertEqual((self.run_directory / "locale.conf").read_text(), "LANG=de_DE.UTF-8\n")

    def test_a_burst_of_choices_ends_at_the_last_one_however_fast_they_come(self) -> None:
        for zone in (
            "Europe/Berlin",
            "America/New_York",
            "Etc/GMT+5",
            "UTC",
            "Europe/Berlin",
            "US/Eastern",
        ):
            system.store_zone(zone, self.state, self.zones)
        system.apply_pending(self.state, self.run_directory, self.zones)
        self.assertEqual(
            os.readlink(self.run_directory / "localtime"), str(self.zones / "US/Eastern")
        )

    def test_a_choice_written_while_the_previous_one_is_applied_is_not_lost(self) -> None:
        """The marker goes before the read, so the choice made during the apply leaves another one."""
        real = system.apply
        calls = []

        def apply(*arguments):
            calls.append(1)
            result = real(*arguments)
            if len(calls) == 1:
                system.store_zone("America/New_York", self.state, self.zones)
            return result

        system.store_zone("Europe/Berlin", self.state, self.zones)
        with mock.patch.object(system, "apply", apply):
            # What the path unit does: it starts the service again for as long as the marker is there.
            while (self.state / system.PENDING).exists():
                system.apply_pending(self.state, self.run_directory, self.zones)
        self.assertEqual(len(calls), 2)
        self.assertEqual(
            os.readlink(self.run_directory / "localtime"), str(self.zones / "America/New_York")
        )

    def fail_reads_after(self, reads: int, failures: int = 1):
        """`read_file` fails with EIO `failures` times once `reads` have succeeded."""
        real = system.read_file
        seen: list[str] = []

        def read(directory, name):
            seen.append(name)
            if reads < len(seen) <= reads + failures:
                raise OSError(errno.EIO, "Input/output error")
            return real(directory, name)

        return mock.patch.object(system, "read_file", read)

    def fail_zone_data(self, failures: int = 1):
        """Opening a zone's data file fails with EIO `failures` times, as one read of a failing disk can."""
        real = Path.open
        left = [failures]
        root = self.zones.resolve()

        def opening(path, *arguments, **keywords):
            if left[0] and path.is_relative_to(root) and path.is_file():
                left[0] -= 1
                raise OSError(errno.EIO, "Input/output error")
            return real(path, *arguments, **keywords)

        return mock.patch.object(Path, "open", opening)

    def test_a_zone_that_could_not_be_read_is_not_taken_for_one_that_is_not_there(self) -> None:
        with self.fail_zone_data(), self.assertRaises(OSError):
            system.zone_file("Europe/Berlin", self.zones)
        self.assertIsNone(system.zone_file("Europe/Nowhere", self.zones))
        (self.zones / "Europe/Locked").write_bytes(b"TZif2")
        (self.zones / "Europe/Locked").chmod(0)
        try:
            if os.geteuid() != 0:
                self.assertIsNone(
                    system.zone_file("Europe/Locked", self.zones), "EACCES says nothing"
                )
        finally:
            (self.zones / "Europe/Locked").chmod(0o644)

    def test_a_zone_read_that_fails_once_does_not_install_the_default_for_good(self) -> None:
        system.store_zone("Europe/Berlin", self.state, self.zones)
        with self.fail_zone_data(), self.assertRaises(OSError):
            system.apply_pending(self.state, self.run_directory, self.zones)
        self.assertFalse((self.run_directory / "localtime").exists(), "no default installed")
        # The service ends in failure and systemd starts it again: the choice is still there.
        self.assertEqual(
            system.apply_pending(self.state, self.run_directory, self.zones),
            ("Europe/Berlin", "en_US.UTF-8"),
        )

    def test_a_zone_read_that_fails_does_not_change_what_was_applied_before(self) -> None:
        system.store_zone("Europe/Berlin", self.state, self.zones)
        self.apply()
        system.store_zone("America/New_York", self.state, self.zones)
        with self.fail_zone_data(), self.assertRaises(OSError):
            self.apply()
        self.assertEqual(
            os.readlink(self.run_directory / "localtime"), str(self.zones / "Europe/Berlin")
        )

    def test_the_client_and_the_zone_page_survive_a_zone_read_that_fails(self) -> None:
        system.store_zone("Europe/Berlin", self.state, self.zones)
        with self.fail_zone_data():
            self.assertIsNone(system.stored_zone(self.state, self.zones))
        with self.fail_zone_data(), mock.patch("builtins.print"):
            self.assertEqual(
                set_timezone.main(["Europe/Berlin"], self.state, self.zones),
                1,
                "the page is told it was not kept",
            )

    def test_a_read_that_failed_is_not_a_choice_and_nothing_is_applied_for_it(self) -> None:
        system.store_zone("Europe/Berlin", self.state, self.zones)
        with self.fail_reads_after(0, failures=1), self.assertRaises(OSError):
            system.apply_pending(self.state, self.run_directory, self.zones)
        self.assertFalse(self.run_directory.exists(), "the default was never installed")
        self.assertEqual(
            system.apply_pending(self.state, self.run_directory, self.zones),
            ("Europe/Berlin", "en_US.UTF-8"),
        )

    def test_a_choice_that_cannot_be_used_is_still_taken_for_the_default_and_a_read_error_is_not(
        self,
    ) -> None:
        (self.state / "timezone").symlink_to("/etc/hosts")
        self.assertEqual(system.choices(self.state), (None, None), "a link, and an absent file")
        with self.fail_reads_after(0), self.assertRaises(OSError):
            system.choices(self.state)
        self.assertIsNone(system.read_state(self.state, "timezone"))

    def test_a_choice_is_kept_in_its_directory_before_it_is_taken_for_written(self) -> None:
        events: list[str] = []
        replace, fsync = os.replace, os.fsync

        def replaced(source, target):
            events.append("replace")
            replace(source, target)

        def synced(descriptor):
            events.append("directory" if stat.S_ISDIR(os.fstat(descriptor).st_mode) else "file")
            fsync(descriptor)

        with (
            mock.patch.object(system.os, "replace", replaced),
            mock.patch.object(system.os, "fsync", synced),
        ):
            self.assertTrue(system.store_zone("Europe/Berlin", self.state, self.zones))
        self.assertEqual(events, ["file", "replace", "directory"])

    def test_the_service_says_what_it_applied_and_fails_for_what_it_could_not(self) -> None:
        with (
            mock.patch.object(
                system, "apply_pending", return_value=("Europe/Berlin", "de_DE.UTF-8")
            ),
            mock.patch("builtins.print") as printed,
        ):
            self.assertEqual(system.main(["--changed"]), 0)
        printed.assert_called_once_with(
            "Kernarium: time zone Europe/Berlin, locale de_DE.UTF-8", flush=True
        )
        with (
            mock.patch.object(
                system, "apply_pending", side_effect=OSError("no space left on device")
            ),
            mock.patch("builtins.print") as printed,
        ):
            self.assertEqual(system.main(["--changed"]), 1, "systemd starts it again")
        self.assertIn("were not set: no space left on device", printed.call_args.args[0])

    def test_a_zone_file_that_is_removed_takes_the_system_back_to_the_defaults(self) -> None:
        system.store_zone("Europe/Berlin", self.state, self.zones)
        self.assertEqual(
            system.apply_pending(self.state, self.run_directory, self.zones)[0], "Europe/Berlin"
        )
        (self.state / "timezone").unlink()
        system.mark_pending(self.state)
        self.assertEqual(system.apply_pending(self.state, self.run_directory, self.zones)[0], "UTC")

    def test_the_program_the_service_runs_takes_one_flag_and_no_other(self) -> None:
        with mock.patch("builtins.print"):
            self.assertEqual(system.main(["--other"]), 2)
            self.assertEqual(system.main(["--watch"]), 2, "nothing waits any more")

    def test_the_languages_steam_offers_have_one_utf8_locale_each(self) -> None:
        self.assertEqual(len(system.LANGUAGES), 30)
        self.assertEqual(len(system.LOCALES), 30, "no two languages share a locale")
        for language, locale in system.LANGUAGES.items():
            with self.subTest(language=language):
                self.assertRegex(locale, r"[a-z]{2,3}_[A-Z]{2}\.UTF-8")
        self.assertEqual(system.locale_for("german"), "de_DE.UTF-8")
        self.assertEqual(system.locale_for("latam"), "es_MX.UTF-8")
        self.assertEqual(system.locale_for("klingon"), system.DEFAULT_LOCALE)
        self.assertEqual(system.locale_for(None), system.DEFAULT_LOCALE)
        self.assertIn(system.DEFAULT_LOCALE, system.LOCALES)
        self.assertFalse(system.store_locale("xx_XX.UTF-8", self.state))
        self.assertFalse((self.state / "locale.conf").exists())

    def test_the_language_is_read_from_the_clients_registry_and_nowhere_else(self) -> None:
        registry = self.directory / "registry.vdf"
        registry.write_text(
            '"Registry"\n{\n\t"HKCU"\n\t{\n\t\t"Software"\n\t\t{\n\t\t\t"Valve"\n\t\t\t{\n\t\t\t\t"Steam"\n\t\t\t\t{\n'
            '\t\t\t\t\t"ForceOOBE"\t\t"1"\n\t\t\t\t\t"language"\t\t"german"\n'
            '\t\t\t\t\t"Apps"\n\t\t\t\t\t{\n\t\t\t\t\t\t"730"\n\t\t\t\t\t\t{\n\t\t\t\t\t\t\t"language"\t\t"french"\n'
            "\t\t\t\t\t\t}\n\t\t\t\t\t}\n\t\t\t\t}\n\t\t\t}\n\t\t}\n\t}\n}\n"
        )
        self.assertEqual(system.registry_language(registry), "german")
        registry.write_text(
            registry.read_text().replace('"HKCU"', '"hkcu"').replace('"Steam"', '"STEAM"')
        )
        self.assertEqual(
            system.registry_language(registry),
            "german",
            "the client's names are not case sensitive",
        )
        only_app = '"Registry"\n{\n"HKCU"\n{\n"Software"\n{\n"Valve"\n{\n"Steam"\n{\n"Apps"\n{\n"language" "french"\n}\n}\n}\n}\n}\n}\n'
        for name, text in (
            ("only an app's", only_app),
            ("a block without a name", '{ "language" "german" }'),
            ("too many closing braces", '"Registry" { } } "language" "german"'),
            ("empty", ""),
            ("not the format", "language=german"),
        ):
            with self.subTest(name):
                registry.write_text(text)
                self.assertIsNone(system.registry_language(registry))
        self.assertIsNone(system.registry_language(self.directory / "absent.vdf"))

    REGISTRY = '"Registry" { "HKCU" { "Software" { "Valve" { "Steam" { "language" "%s" } } } } }'

    def test_the_clients_language_is_kept_and_named_by_its_locale(self) -> None:
        registry = self.directory / "registry.vdf"
        self.assertIsNone(system.client_locale(self.directory / "absent.vdf", self.state))
        self.assertEqual(list(self.state.iterdir()), [])
        registry.write_text(self.REGISTRY % "japanese")
        self.assertEqual(system.client_locale(registry, self.state), "ja_JP.UTF-8")
        self.assertEqual((self.state / "locale.conf").read_text(), "LANG=ja_JP.UTF-8\n")
        registry.write_text(self.REGISTRY % "klingon")
        self.assertEqual(system.client_locale(registry, self.state), system.DEFAULT_LOCALE)
        self.assertEqual(
            (self.state / "locale.conf").read_text(), f"LANG={system.DEFAULT_LOCALE}\n"
        )

    def test_a_language_that_cannot_be_kept_is_still_named_and_said_on_stderr(self) -> None:
        registry = self.directory / "registry.vdf"
        registry.write_text(self.REGISTRY % "german")
        error = io.StringIO()
        with (
            mock.patch.object(system, "store_locale", side_effect=OSError(28, "no space")),
            contextlib.redirect_stderr(error),
        ):
            self.assertEqual(system.client_locale(registry, self.state), "de_DE.UTF-8")
        self.assertIn("not kept", error.getvalue())

    def test_the_command_line_prints_the_locale_line_alone(self) -> None:
        registry = self.directory / "registry.vdf"
        registry.write_text(self.REGISTRY % "french")
        for argv, expected in (
            (["--client-locale", str(registry)], "LANG=fr_FR.UTF-8\n"),
            (["--client-locale", str(self.directory / "absent.vdf")], ""),
        ):
            with self.subTest(argv=argv):
                output = io.StringIO()
                with (
                    mock.patch.object(system, "store_locale"),
                    contextlib.redirect_stdout(output),
                ):
                    self.assertEqual(system.main(argv), 0)
                self.assertEqual(output.getvalue(), expected)
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(system.main(["--client-locale"]), 2)


class StandIns(unittest.TestCase):
    """What Steam asks of a handheld's update and time zone tools, answered by this image's own."""

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.zones = zoneinfo(self.directory)
        self.state = self.directory / "state"
        self.state.mkdir()

    def run_tool(self, path: Path, *arguments: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [str(path), *arguments],
            capture_output=True,
            text=True,
            timeout=30,
            stdin=subprocess.DEVNULL,
        )

    def test_there_is_never_a_system_update(self) -> None:
        for arguments in (
            ("check",),
            ("--enable-duplicate-detection", "check"),
            ("--enable-duplicate-detection",),
            (),
            ("check-reboot",),
            ("--enable-duplicate-detection", "--other", "check"),
        ):
            with self.subTest(arguments=arguments):
                answer = self.run_tool(UPDATE, *arguments)
                self.assertEqual(answer.returncode, 7)
                self.assertEqual((answer.stdout, answer.stderr), ("", ""))
        self.assertEqual(self.run_tool(UPDATE, "--supports-duplicate-detection").returncode, 0)

    def test_the_one_branch_is_stable(self) -> None:
        for argument in ("-c", "-l"):
            answer = self.run_tool(SELECT_BRANCH, argument)
            self.assertEqual((answer.returncode, answer.stdout), (0, "stable\n"))
        for arguments in ((), ("stable",), ("-x",)):
            answer = self.run_tool(SELECT_BRANCH, *arguments)
            self.assertEqual((answer.returncode, answer.stdout), (0, ""))

    def test_the_stand_ins_are_programs_for_everybody_to_run(self) -> None:
        for path in (UPDATE, SELECT_BRANCH, SET_TIMEZONE):
            self.assertEqual(stat.S_IMODE(path.stat().st_mode) & 0o755, 0o755, path.name)
            self.assertIn("SPDX-License-Identifier: GPL-2.0-or-later", path.read_text())

    def test_a_time_zone_the_page_names_is_kept_and_another_name_is_refused(self) -> None:
        with mock.patch("sys.stderr"):
            self.assertEqual(set_timezone.main(["Europe/Berlin"], self.state, self.zones), 0)
            self.assertEqual((self.state / "timezone").read_text(), "Europe/Berlin\n")
            for arguments in (
                [],
                ["Europe/Berlin", "UTC"],
                ["../../etc/hosts"],
                ["Mars/Olympus"],
                [""],
                ["zone.tab"],
            ):
                with self.subTest(arguments=arguments):
                    self.assertEqual(set_timezone.main(arguments, self.state, self.zones), 1)
            self.assertEqual(
                (self.state / "timezone").read_text(),
                "Europe/Berlin\n",
                "a refusal changes nothing",
            )
            self.assertEqual(set_timezone.main(["America/New_York"], self.state, self.zones), 0)
        self.assertEqual(system.stored_zone(self.state, self.zones), "America/New_York")

    def test_a_time_zone_that_cannot_be_kept_is_an_error_of_the_tool(self) -> None:
        with (
            mock.patch.object(
                system, "store_zone", side_effect=OSError(28, "No space left on device")
            ),
            mock.patch("sys.stderr"),
        ):
            self.assertEqual(set_timezone.main(["UTC"], self.state, self.zones), 1)

    def test_the_tool_runs_as_a_program_and_refuses_what_is_no_zone_of_the_system(self) -> None:
        # Its defaults are the system's own paths, which a test cannot write, so only a refusal is run here.
        environment = {**os.environ, "PYTHONPATH": str(LIBEXEC)}
        for arguments in (("Mars/Olympus",), ("../../etc/hosts",), (), ("UTC", "UTC")):
            with self.subTest(arguments=arguments):
                answer = subprocess.run(
                    [sys.executable, "-B", str(SET_TIMEZONE), *arguments],
                    capture_output=True,
                    text=True,
                    timeout=30,
                    stdin=subprocess.DEVNULL,
                    env=environment,
                )
                self.assertEqual(answer.returncode, 1)
                self.assertIn("not a time zone", answer.stderr)
        self.assertEqual(
            (system.STATE, system.ZONEINFO), (Path("/userdata/system"), Path("/usr/share/zoneinfo"))
        )


class LayoutRule(unittest.TestCase):
    """The data disk's content is versioned by two numbers; an image opens every disk it can read."""

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.data = self.directory / "userdata"
        self.data.mkdir()
        self.enterContext(mock.patch.object(storage.os, "chown", lambda *a, **k: None))
        self.enterContext(mock.patch.object(storage.os, "sync", lambda: None))
        self.writes: list[str] = []
        original = storage.write_record

        def record(directory: Path, name: str, text: str) -> None:
            self.writes.append(name)
            original(directory, name, text)

        self.enterContext(mock.patch.object(storage, "write_record", record))

    def disk(self, *, bare: str | None = None, record: object = None, home: bool = False) -> None:
        if bare is not None:
            (self.data / ".layout").write_text(bare)
        if record is not None:
            text = record if isinstance(record, str) else json.dumps(record)
            (self.data / ".layout.json").write_text(text)
        if home:
            (self.data / "home/deck").mkdir(parents=True)

    def numbers(self) -> dict:
        return json.loads((self.data / ".layout.json").read_text())

    def test_the_policys_numbers_are_the_storage_stages(self) -> None:
        policy = json.loads((PRODUCER / "metadata/disk-policy.json").read_text())
        self.assertEqual(storage.DATA_LAYOUT, policy["data_layout"])
        self.assertEqual(storage.SUPPORTED_MIN_LAYOUT, policy["supported_min_layout"])
        self.assertEqual(storage.CURRENT_BREAKING_LAYOUT, policy["current_breaking_layout"])
        self.assertEqual(storage.CURRENT_REVISION, policy["current_revision"])
        self.assertLessEqual(storage.SUPPORTED_MIN_LAYOUT, storage.CURRENT_BREAKING_LAYOUT)
        self.assertEqual(
            (storage.DATA_LAYOUT, storage.LEGACY_LAYOUT),
            (3, 4),
            "the partition's number stays; the bare number is the first the scheme before this one refuses",
        )

    def test_a_new_disk_is_formatted_with_both_records(self) -> None:
        self.assertEqual(
            json.loads(
                storage.layout_text(storage.CURRENT_BREAKING_LAYOUT, storage.CURRENT_REVISION)
            ),
            {"min_reader_layout": 1, "schema_revision": 0},
        )
        (self.data / "lost+found").mkdir()
        found = storage.settle_layout(self.data, unfinished=True)
        self.assertEqual(
            self.writes, [".layout.json", ".layout"], "the record an image reads first goes first"
        )
        self.assertEqual((self.data / ".layout").read_text(), "4\n")
        self.assertEqual(self.numbers(), {"min_reader_layout": 1, "schema_revision": 0})
        self.assertTrue(found.complete)

    def test_a_format_that_stopped_between_the_two_records_is_finished(self) -> None:
        for name, text in ((".layout", "4\n"), (".layout.json", storage.layout_text(1, 0))):
            with self.subTest(name=name):
                for entry in self.data.iterdir():
                    entry.unlink() if entry.is_file() else entry.rmdir()
                (self.data / "lost+found").mkdir()
                (self.data / name).write_text(text)
                found = storage.disk_layout(self.data)
                self.assertFalse(found.complete)
                self.assertTrue(storage.started_by_us(found))
                self.assertTrue(storage.settle_layout(self.data, unfinished=True).complete)
                self.assertEqual((self.data / ".layout").read_text(), "4\n")
                self.assertEqual(self.numbers(), {"min_reader_layout": 1, "schema_revision": 0})

    def test_a_clean_empty_disk_with_a_later_record_gets_only_the_missing_marker(self) -> None:
        (self.data / "lost+found").mkdir()
        record = {"min_reader_layout": 1, "schema_revision": 7, "written_by": "a later image"}
        self.disk(record=record)
        found = storage.settle_layout(self.data, unfinished=True)
        self.assertEqual(self.writes, [".layout"], "the record stays what its writer made it")
        self.assertEqual(self.numbers(), record)
        self.assertEqual((self.data / ".layout").read_text(), "4\n")
        self.assertTrue(found.complete)
        self.assertEqual(found.revision, 7)

    def test_the_bare_number_four_without_its_record_is_a_disk_that_needs_repair(self) -> None:
        self.disk(bare="4\n")
        (self.data / "home/deck").mkdir(parents=True)
        with self.assertRaisesRegex(RuntimeError, "needs filesystem repair"):
            storage.settle_layout(self.data)
        with self.assertRaisesRegex(RuntimeError, "needs filesystem repair"):
            storage.settle_layout(self.data, unfinished=True)
        self.assertEqual(self.writes, [])

    def test_a_disk_of_an_earlier_layout_three_is_opened_and_becomes_this_ones(self) -> None:
        self.disk(bare="3\n", home=True)
        found = storage.settle_layout(self.data)
        self.assertEqual((found.bare, found.needs), (3, None))
        self.assertEqual(self.writes, [".layout.json", ".layout"])
        self.assertEqual(
            (self.data / ".layout").read_text(),
            "4\n",
            "an image that reads bare numbers now refuses it",
        )
        self.assertEqual(self.numbers(), {"min_reader_layout": 1, "schema_revision": 0})
        self.assertTrue((self.data / "home/deck").is_dir(), "nothing of the person's is touched")
        self.writes.clear()
        self.assertTrue(storage.settle_layout(self.data).complete)
        self.assertEqual(self.writes, [], "a disk of this scheme is not written to again")

    def test_a_layout_three_disk_that_stopped_after_its_record_is_finished(self) -> None:
        self.disk(bare="3\n", record={"min_reader_layout": 1, "schema_revision": 0}, home=True)
        storage.settle_layout(self.data)
        self.assertEqual((self.data / ".layout").read_text(), "4\n")

    def test_the_layouts_before_three_and_the_old_account_are_still_refused(self) -> None:
        for bare in ("1\n", "2\n"):
            with self.subTest(bare=bare):
                self.disk(bare=bare)
                with self.assertRaises(storage.OldDisk):
                    storage.settle_layout(self.data)
        self.disk(bare="3\n")
        (self.data / "home/uml").mkdir(parents=True)
        with self.assertRaises(storage.OldDisk):
            storage.settle_layout(self.data)
        self.assertEqual(self.writes, [])

    def test_a_disk_that_needs_a_newer_image_is_refused_untouched_and_an_older_one_only_when_unsupported(
        self,
    ) -> None:
        self.disk(
            bare="4\n",
            record={"min_reader_layout": storage.CURRENT_BREAKING_LAYOUT + 1, "schema_revision": 0},
        )
        with self.assertRaisesRegex(storage.NewerDisk, "newer version"):
            storage.settle_layout(self.data)
        self.disk(bare="4\n", record={"min_reader_layout": 1, "schema_revision": 0})
        with (
            mock.patch.object(storage, "SUPPORTED_MIN_LAYOUT", 2),
            mock.patch.object(storage, "CURRENT_BREAKING_LAYOUT", 2),
            self.assertRaises(storage.OldDisk),
        ):
            storage.settle_layout(self.data)
        with mock.patch.object(storage, "CURRENT_BREAKING_LAYOUT", 2):
            self.assertTrue(
                storage.settle_layout(self.data).complete, "a disk the image still reads is opened"
            )
        self.assertEqual(self.writes, [])

    def test_a_bare_number_of_a_scheme_this_image_does_not_know_is_a_newer_disk(self) -> None:
        for bare in ("5\n", "99\n"):
            with self.subTest(bare=bare):
                self.disk(bare=bare, record={"min_reader_layout": 1, "schema_revision": 0})
                with self.assertRaises(storage.NewerDisk):
                    storage.settle_layout(self.data)
                self.assertEqual((self.data / ".layout").read_text(), bare)

    def test_an_older_image_opens_a_disk_with_later_additions_and_leaves_it_as_it_is(self) -> None:
        text = (
            json.dumps({"min_reader_layout": 1, "schema_revision": 7, "added_later": {"x": [1, 2]}})
            + "\n"
        )
        self.disk(bare="4\n", record=text)
        (self.data / "future-directory").mkdir()
        found = storage.settle_layout(self.data)
        self.assertEqual((found.needs, found.revision), (1, 7))
        self.assertEqual(
            (self.data / ".layout.json").read_text(), text, "the record is untouched, byte for byte"
        )
        self.assertEqual(self.writes, [])
        self.assertTrue((self.data / "future-directory").is_dir())

    def test_a_record_of_a_newer_reader_is_refused_beside_any_marker_and_on_a_disk_still_empty(
        self,
    ) -> None:
        newer = {"min_reader_layout": storage.CURRENT_BREAKING_LAYOUT + 1, "schema_revision": 0}
        # An interrupted writer of a later scheme leaves its record beside the old bare 3 ...
        self.disk(bare="3\n", record=newer, home=True)
        with self.assertRaises(storage.NewerDisk):
            storage.settle_layout(self.data)
        self.assertEqual(self.numbers(), newer)
        self.assertEqual((self.data / ".layout").read_text(), "3\n")
        # ... or before any marker was written, on a filesystem its formatter had not yet filled.
        (self.data / ".layout").unlink()
        (self.data / "home/deck").rmdir()
        (self.data / "home").rmdir()
        (self.data / "lost+found").mkdir()
        with self.assertRaises(storage.NewerDisk):
            storage.settle_layout(self.data, unfinished=True)
        self.assertEqual(self.numbers(), newer)
        self.assertFalse((self.data / ".layout").exists())
        self.assertEqual(self.writes, [])

    def test_a_record_below_what_this_image_supports_is_refused_beside_a_bare_3_too(self) -> None:
        self.disk(bare="3\n", record={"min_reader_layout": 1, "schema_revision": 0}, home=True)
        with (
            mock.patch.object(storage, "SUPPORTED_MIN_LAYOUT", 2),
            mock.patch.object(storage, "CURRENT_BREAKING_LAYOUT", 2),
            self.assertRaises(storage.OldDisk),
        ):
            storage.settle_layout(self.data)
        self.assertEqual(self.writes, [])

    def test_a_compatible_record_of_a_later_revision_beside_a_bare_3_is_kept_and_only_the_marker_follows(
        self,
    ) -> None:
        text = (
            json.dumps({"min_reader_layout": 1, "schema_revision": 7, "added_later": {"x": [1, 2]}})
            + "\n"
        )
        self.disk(bare="3\n", record=text, home=True)
        found = storage.settle_layout(self.data)
        self.assertEqual((found.needs, found.revision), (1, 7))
        self.assertEqual((self.data / ".layout.json").read_text(), text, "byte for byte")
        self.assertEqual((self.data / ".layout").read_text(), "4\n")
        self.assertEqual(self.writes, [".layout"])

    def test_the_steps_of_the_additions_a_disk_lacks_are_done_in_order_and_recorded_one_by_one(
        self,
    ) -> None:
        self.disk(bare="4\n", record={"min_reader_layout": 1, "schema_revision": 0})
        done: list[int] = []
        steps = {1: lambda data: done.append(1), 2: lambda data: done.append(2)}
        with (
            mock.patch.object(storage, "CURRENT_REVISION", 2),
            mock.patch.object(storage, "REVISION_STEPS", steps),
        ):
            storage.settle_layout(self.data)
        self.assertEqual(done, [1, 2])
        self.assertEqual(self.numbers(), {"min_reader_layout": 1, "schema_revision": 2})
        # A step that fails leaves the revision of the last step that did not.
        self.disk(bare="4\n", record={"min_reader_layout": 1, "schema_revision": 0})

        def broken(data: Path) -> None:
            raise OSError(28, "No space left on device")

        with (
            mock.patch.object(storage, "CURRENT_REVISION", 2),
            mock.patch.object(storage, "REVISION_STEPS", {1: lambda data: None, 2: broken}),
            self.assertRaises(OSError),
        ):
            storage.settle_layout(self.data)
        self.assertEqual(self.numbers(), {"min_reader_layout": 1, "schema_revision": 1})

    def test_a_record_that_is_not_two_numbers_is_unreadable_and_nothing_is_written(self) -> None:
        for name, record in (
            ("not json", "{"),
            ("a list", "[1, 0]"),
            ("a number", "1"),
            ("empty", ""),
            ("a flag", {"min_reader_layout": True, "schema_revision": 0}),
            ("text", {"min_reader_layout": "1", "schema_revision": 0}),
            ("a fraction", {"min_reader_layout": 1.5, "schema_revision": 0}),
            ("zero", {"min_reader_layout": 0, "schema_revision": 0}),
            ("a negative revision", {"min_reader_layout": 1, "schema_revision": -1}),
            ("a missing revision", {"min_reader_layout": 1}),
            ("a missing layout", {"schema_revision": 0}),
        ):
            with self.subTest(name):
                self.disk(bare="4\n", record=record)
                with self.assertRaisesRegex(RuntimeError, "unreadable"):
                    storage.settle_layout(self.data)
                self.assertEqual(self.writes, [])
        (self.data / ".layout.json").unlink()
        (self.data / ".layout.json").mkdir()
        with self.assertRaisesRegex(RuntimeError, "not a regular file|unreadable"):
            storage.settle_layout(self.data)

    def test_the_settings_directory_is_the_session_users_and_the_system_follows_its_choices(
        self,
    ) -> None:
        zones = zoneinfo(self.directory)
        run = self.directory / "run"
        owned: list[tuple] = []
        self.enterContext(
            mock.patch.object(
                storage.os, "chown", lambda path, *ids: owned.append((Path(path), ids))
            )
        )
        real_apply = system.apply
        self.enterContext(
            mock.patch.object(
                system,
                "apply",
                lambda state, run_directory: real_apply(state, run_directory, zones),
            )
        )
        with mock.patch("builtins.print"):
            storage.prepare_system(self.data, run)
        self.assertEqual(owned, [(self.data / "system", storage.USER)])
        self.assertEqual(os.readlink(run / "localtime"), str(zones / "UTC"))
        system.store_zone("Europe/Berlin", self.data / "system", zones)
        self.assertTrue((self.data / "system" / system.PENDING).exists())
        with mock.patch("builtins.print"):
            storage.prepare_system(self.data, run)
        self.assertEqual(os.readlink(run / "localtime"), str(zones / "Europe/Berlin"))
        self.assertFalse(
            (self.data / "system" / system.PENDING).exists(), "applied at the start already"
        )

    def test_a_disk_whose_settings_entry_is_no_directory_is_not_ours(self) -> None:
        (self.data / "system").write_text("a file")
        with mock.patch("builtins.print"), self.assertRaisesRegex(RuntimeError, "not a directory"):
            storage.prepare_system(self.data, self.directory / "run")

    def test_a_full_disk_leaves_the_defaults_and_the_boot_goes_on(self) -> None:
        zones = zoneinfo(self.directory)
        run = self.directory / "run"
        real_apply = system.apply
        self.enterContext(
            mock.patch.object(
                system,
                "apply",
                lambda state, run_directory: real_apply(state, run_directory, zones),
            )
        )
        with (
            mock.patch.object(
                storage, "persistent_directory", side_effect=OSError(28, "No space left on device")
            ),
            mock.patch("builtins.print") as printed,
        ):
            storage.prepare_system(self.data, run)
        self.assertEqual(os.readlink(run / "localtime"), str(zones / "UTC"))
        self.assertIn("was not made", printed.call_args_list[0].args[0])

    def test_the_names_a_later_image_adds_are_reserved_in_the_storage_stage(self) -> None:
        text = (LIBEXEC / "kernarium-storage.py").read_text()
        for name in ("nix", "linuxbrew", "containers", "var/lib/flatpak"):
            self.assertIn(f"`{name}`", text)
        self.assertIn("lib/NetworkManager", storage.USER_VAR)


class ProducerFiles(unittest.TestCase):
    """What the producer's tracked files say about the system the image's build makes."""

    def lines(self, relative: str) -> list[str]:
        return [
            line.strip()
            for line in (PRODUCER / relative).read_text().splitlines()
            if line.strip() and not line.lstrip().startswith("#")
        ]

    def test_the_image_runs_networkmanager_and_not_the_network_service_it_replaced(self) -> None:
        units = self.lines("enabled-units.txt")
        self.assertIn("NetworkManager.service", units)
        self.assertNotIn("systemd-networkd.service", units)
        self.assertIn("kernarium-system.path", units)
        self.assertNotIn(
            "kernarium-system.service", units, "it runs when a choice changes, not all the time"
        )
        self.assertIn("networkmanager", self.lines("packages/base.txt"))

    def test_the_user_database_daemon_is_masked_and_so_stays_off_the_start(self) -> None:
        build = (PRODUCER / "build.sh").read_text()
        self.assertIn(
            '\nsudo -n systemctl --root="$root" mask systemd-userdbd.socket systemd-userdbd.service\n',
            build,
        )
        units = self.lines("enabled-units.txt")
        self.assertFalse([unit for unit in units if unit.startswith("systemd-userdbd")])

    def test_the_image_is_no_factory_image_for_the_client(self) -> None:
        # What the build writes is tried against the audit (ImageContract); this is what it must not make.
        self.assertNotIn("steamos-oobe-image", (PRODUCER / "build.sh").read_text())
        self.assertFalse(list(OVERLAY.rglob("steamos-oobe-image")), "the image is no factory image")

    def test_a_choice_on_the_data_disk_is_switched_by_a_service_a_marker_starts(self) -> None:
        units = OVERLAY / "etc/systemd/system"
        service = (units / "kernarium-system.service").read_text()
        self.assertIn("StartLimitIntervalSec=0\n", service)
        self.assertIn("Type=oneshot\n", service, "it ends, and the path unit looks again")
        self.assertIn(
            "ExecStart=/usr/bin/python3 -B /usr/local/libexec/kernarium_system.py --changed\n",
            service,
        )
        self.assertIn(
            "Restart=on-failure\n", service, "a choice that could not be applied is tried again"
        )
        self.assertNotIn("[Install]", service, "only the path unit starts it")
        watcher = (units / "kernarium-system.path").read_text()
        marker = f"PathExists={system.STATE / system.PENDING}\n"
        self.assertIn(marker, watcher, "a level, checked again when the service ends")
        self.assertNotIn("PathChanged", watcher, "a rewritten choice file is a new inode")
        self.assertIn("TriggerLimitIntervalSec=0\n", watcher)
        self.assertIn("WantedBy=paths.target\n", watcher)

    def test_the_gaming_sessions_bus_is_the_distributions_without_the_accessibility_bus(
        self,
    ) -> None:
        config = ElementTree.parse(OVERLAY / "etc/dbus-1/gaming-session.conf").getroot()
        self.assertEqual(config.tag, "busconfig")
        # The rules that come later win, so the distribution's own come first.
        self.assertEqual(
            [(child.tag, child.text) for child in config if child.tag == "include"],
            [("include", "/usr/share/dbus-1/session.conf")],
        )
        self.assertEqual([child.tag for child in config][0], "include")
        policy = [child for child in config if child.tag == "policy"]
        self.assertEqual([item.attrib for item in policy], [{"context": "default"}])
        self.assertEqual(
            [(rule.tag, rule.attrib) for rule in policy[0]],
            [
                ("deny", {"send_destination": "org.a11y.Bus"}),
                ("deny", {"own": "org.a11y.Bus"}),
            ],
        )
        session = (OVERLAY / "usr/local/bin/steam-gaming-session").read_text()
        self.assertIn(
            "exec dbus-run-session --config-file=/etc/dbus-1/gaming-session.conf -- /usr/bin/gamescope",
            session,
        )
        self.assertNotIn("org.a11y.Bus", session)

    def test_the_sound_session_manager_manages_the_sound_hardware_only(self) -> None:
        text = (OVERLAY / "etc/wireplumber/wireplumber.conf.d/50-kernarium.conf").read_text()
        body = "\n".join(line for line in text.splitlines() if not line.lstrip().startswith("#"))
        self.assertEqual(
            re.sub(r"\s+", " ", body).strip(),
            "wireplumber.profiles = { main = { hardware.bluetooth = disabled hardware.video-capture = disabled } }",
        )
        omitted = (PRODUCER / "metadata/omitted.tsv").read_text()
        self.assertIn("the image has no Bluetooth", omitted)

    def test_the_overlay_modules_are_published_under_the_licence_of_the_project(self) -> None:
        for path in (
            LIBEXEC / "kernarium_system.py",
            OVERLAY / "etc/systemd/system/kernarium-system.service",
            OVERLAY / "etc/systemd/system/kernarium-system.path",
        ):
            self.assertIn(
                "SPDX-License-Identifier: GPL-2.0-or-later",
                "".join(path.read_text().splitlines()[:3]),
            )


if __name__ == "__main__":
    unittest.main()
