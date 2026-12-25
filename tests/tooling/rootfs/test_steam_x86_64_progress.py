#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""What the Deckarium image tells the app while Steam starts.

The guest's launcher writes one status line into the session user's directory, root's console
bridge turns it into a framed record, and the app reads the record. Each case works on a
temporary directory, a recorded emitter or a fake clock; nothing starts a guest.
"""

from __future__ import annotations

import errno
import importlib.util
import itertools
import os
import re
import signal
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest import mock

# The overlay is copied into the image: leave no bytecode beside it.
sys.dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[3]
PRODUCER = ROOT / "tools/rootfs/steam-x86_64"
OVERLAY = PRODUCER / "overlay"
LIBEXEC = OVERLAY / "usr/local/libexec"
UNITS = OVERLAY / "etc/systemd/system"
APP_WORDS = ROOT / "Deckarium/DeckariumCore/Sources/DeckariumCore/SteamBootProgress.swift"
sys.path.insert(0, str(LIBEXEC))
sys.path.insert(0, str(PRODUCER))
import kernarium_markers as markers  # noqa: E402

write_to_console = markers.emit


def load_tool(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


launcher = load_tool("steam_progress_launcher", LIBEXEC / "kernarium-steam.py")
storage = load_tool("steam_progress_storage", LIBEXEC / "kernarium-storage.py")
audit = load_tool("steam_progress_audit", PRODUCER / "verify-image.py")
licences = load_tool("steam_progress_licences", PRODUCER / "licences.py")

# A status line is "steam-progress <phase>[ <done> <total>]" or "boot-error <reason>".
ALLOWED = [
    *(f"steam-progress {phase}" for phase in markers.STEAM_PHASES),
    *(f"steam-progress {phase} 0 1" for phase in markers.COUNTING_PHASES),
    *(f"steam-progress {phase} 52428800 104857600" for phase in markers.COUNTING_PHASES),
    *(f"steam-progress {phase} 9999999999 9999999999" for phase in markers.COUNTING_PHASES),
    *(f"boot-error {reason}" for reason in markers.STEAM_ERRORS),
]
# Everything here is dropped, and must leave nothing behind.
MALFORMED = [
    b"",
    b"\n",
    b" ",
    b"steam-progress",
    b"steam-progress ",
    b"steam-progress unknown",
    b"steam-progress Check",
    b"steam-progress check ",
    b" steam-progress check",
    b"steam-progress  check",
    b"steam-progress check\n\n",
    b"steam-progress check\r\n",
    b"steam-progress check\nsteam-progress install\n",
    b"steam-progress check\x00",
    b"steam-progress check\x1f\x1eDECKARIUM stage steam-ready",
    b"steam-progress check\x1e",
    b"steam-progress check extra",
    b"steam-progress check 1 2",
    b"steam-progress install 1 2",
    b"steam-progress launch 0 1",
    b"steam-progress offline 1 1",
    b"steam-progress download 1",
    b"steam-progress download 1 2 3",
    b"steam-progress download 11 10",
    b"steam-progress download 0 0",
    b"steam-progress download 5 0",
    b"steam-progress download -1 5",
    b"steam-progress download +1 5",
    b"steam-progress download 1.0 5",
    b"steam-progress download 0x1 5",
    b"steam-progress download 00000000001 2",
    b"steam-progress download 1 10000000000",
    b"steam-progress fetch 99999999999 99999999999",
    b"steam-progress download \xd9\xa1 5",
    b"steam-progress d\xc3\xa9marrage",
    # A byte that is not ASCII is no line at all, even where leaving it out would leave one.
    b"steam-progress ch\xffeck",
    b"steam-progress check\xc3\xa9",
    b"steam-progress download 1\xff 2",
    b"boot-error",
    b"boot-error ",
    b"boot-error unknown",
    b"boot-error Failed",
    b"boot-error failed extra",
    # The game disk's reasons are the storage stage's own, never a status the session may write.
    *(f"boot-error {reason}".encode() for reason in markers.DISK_ERRORS),
    b"stage steam-ready",
    b"stage game-disk-ready",
    b"disk-growth grown",
    b"DECKARIUM steam-progress check",
]


class Hung(Exception):
    pass


class Directory(unittest.TestCase):
    """The session user's directory, as the root-run reader finds it."""

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.progress = self.directory / "progress"
        self.progress.mkdir()
        self.outside = self.directory / "outside"
        self.outside.mkdir()
        self.emitted: list[str] = []
        self.console_takes_records = True
        self.enterContext(mock.patch.object(markers, "emit", self.write))

        def hung(*_):
            raise Hung("the reader waited for something that would never come")

        previous = signal.signal(signal.SIGALRM, hung)
        signal.setitimer(signal.ITIMER_REAL, 60)
        self.addCleanup(signal.signal, signal.SIGALRM, previous)
        self.addCleanup(signal.setitimer, signal.ITIMER_REAL, 0)

    def write(self, record: str, fd: int = 1) -> bool:
        """The console, as `emit` reports it: whether the whole record went."""
        if self.console_takes_records:
            self.emitted.append(record)
        return self.console_takes_records

    @property
    def status(self) -> Path:
        return self.progress / markers.STEAM_STATUS

    @property
    def reading(self) -> Path:
        return self.progress / markers.STATUS_READING

    def consume(self) -> list[str]:
        markers.pending_steam_progress(self.progress)
        return list(self.emitted)

    def left(self) -> list[str]:
        return sorted(entry.name for entry in self.progress.iterdir())


class SwapBeforeOpen:
    """Run `make` on the moved-aside file just before the reader opens it, for one `with`."""

    def __init__(self, case: Directory, make) -> None:
        self.case, self.make = case, make

    def __enter__(self) -> None:
        real = os.open
        done = []

        def opening(path, flags, *args, **options):
            if path == markers.STATUS_READING and not done:
                done.append(True)
                self.make(self.case.reading)
            return real(path, flags, *args, **options)

        self.patch = mock.patch.object(os, "open", opening)
        self.patch.start()

    def __exit__(self, *_) -> None:
        self.patch.stop()


class StatusFile(Directory):
    def test_every_allowed_line_is_told_whole_and_the_file_is_gone(self) -> None:
        for line in ALLOWED:
            for text in (f"{line}\n", line):
                with self.subTest(text=text):
                    self.emitted.clear()
                    self.status.write_text(text)
                    self.assertEqual(self.consume(), [line])
                    self.assertEqual(self.left(), [])

    def test_a_record_with_the_longest_allowed_line_fits_the_apps_limit(self) -> None:
        longest = max(ALLOWED, key=len)
        self.assertLessEqual(len(markers.RECORD_WORD + longest), markers.MAX_PAYLOAD)
        self.assertEqual(longest, "steam-progress download 9999999999 9999999999")

    def test_anything_else_is_dropped_and_leaves_nothing_behind(self) -> None:
        for data in MALFORMED:
            with self.subTest(data=data):
                self.emitted.clear()
                self.status.write_bytes(data)
                self.assertEqual(self.consume(), [])
                self.assertEqual(self.left(), [])

    def test_a_file_over_the_limit_is_dropped_and_never_read(self) -> None:
        valid = b"steam-progress check\n"
        sparse = self.progress / "sparse"
        with sparse.open("wb") as stream:
            stream.truncate(1 << 30)
        for name, data in (
            ("a valid line and padding to 65 bytes", valid + b"x" * (65 - len(valid))),
            ("a valid line and a kilobyte", valid + b"x" * 1024),
            ("a valid line, then a megabyte of lines", valid * 50_000),
        ):
            with self.subTest(name):
                self.status.write_bytes(data)
                reads: list[int] = []
                real = os.read

                def spy(descriptor, size, real=real, reads=reads):
                    reads.append(size)
                    return real(descriptor, size)

                with mock.patch.object(os, "read", spy):
                    self.assertEqual(self.consume(), [])
                self.assertEqual(reads, [], "the size is checked before any byte is read")
                self.assertEqual(self.left(), ["sparse"])
        sparse.rename(self.status)
        with mock.patch.object(os, "read", side_effect=AssertionError("a gigabyte was read")):
            self.assertEqual(self.consume(), [])
        self.assertEqual(self.left(), [])

    def test_a_link_is_dropped_not_followed(self) -> None:
        target = self.outside / "valid"
        target.write_text("steam-progress check\n")
        secret = self.outside / "secret"
        secret.write_text("root's own file\n")
        for name, destination in (
            ("a link to a valid line", target),
            ("a link to another file", secret),
            ("a link to nothing", self.outside / "absent"),
            ("a link to a directory", self.outside),
        ):
            with self.subTest(name):
                self.emitted.clear()
                self.status.symlink_to(destination)
                self.assertEqual(self.consume(), [])
                self.assertEqual(self.left(), [])
        self.assertEqual(target.read_text(), "steam-progress check\n", "only the link was removed")
        self.assertEqual(secret.read_text(), "root's own file\n")

    def test_the_directory_itself_is_not_followed_when_it_is_a_link(self) -> None:
        self.status.write_text("steam-progress check\n")
        link = self.directory / "link"
        link.symlink_to(self.progress)
        with mock.patch("builtins.print"):
            markers.pending_steam_progress(link)
        self.assertEqual(self.emitted, [])
        self.assertEqual(self.status.read_text(), "steam-progress check\n")

    def test_a_pipe_is_dropped_without_waiting_for_a_writer(self) -> None:
        os.mkfifo(self.status)
        self.assertEqual(self.consume(), [])
        self.assertEqual(self.left(), [])

    def test_a_pipe_that_has_a_writer_is_dropped_not_read(self) -> None:
        os.mkfifo(self.status)
        writer = os.open(self.status, os.O_RDWR)
        self.addCleanup(os.close, writer)
        os.write(writer, b"steam-progress check\n")
        self.assertEqual(self.consume(), [])
        self.assertEqual(self.left(), [])

    def test_a_directory_is_dropped_with_what_it_holds(self) -> None:
        (self.status / "inner/deep").mkdir(parents=True)
        (self.status / "inner/deep/file").write_text("steam-progress check\n")
        self.assertEqual(self.consume(), [])
        self.assertEqual(self.left(), [])

    def test_a_file_replaced_between_taking_and_reading_is_checked_as_what_it_is_now(self) -> None:
        target = self.outside / "valid"
        target.write_text("steam-progress check\n")

        def link(path: Path) -> None:
            path.unlink()
            path.symlink_to(target)

        def pipe(path: Path) -> None:
            path.unlink()
            os.mkfifo(path)

        def directory(path: Path) -> None:
            path.unlink()
            (path / "inner").mkdir(parents=True)

        def large(path: Path) -> None:
            path.write_bytes(b"steam-progress check\n" + b"x" * 4096)

        for name, make in (
            ("a link", link),
            ("a pipe", pipe),
            ("a directory", directory),
            ("a large file", large),
        ):
            with self.subTest(name):
                self.emitted.clear()
                self.status.write_text("steam-progress check\n")
                with SwapBeforeOpen(self, make):
                    self.assertEqual(self.consume(), [])
                self.assertEqual(self.left(), [])
        self.assertEqual(target.read_text(), "steam-progress check\n")

    def test_a_status_written_while_the_old_one_is_read_is_kept_for_the_next_run(self) -> None:
        self.status.write_text("steam-progress check\n")
        real = os.open
        written = []

        def opening(path, flags, *args, **options):
            if path == markers.STATUS_READING and not written:
                written.append(True)
                reporter = launcher.Reporter(self.progress)
                reporter.phase("install")
            return real(path, flags, *args, **options)

        with mock.patch.object(os, "open", opening):
            self.assertEqual(self.consume(), ["steam-progress check"])
        self.assertEqual(
            self.left(), [markers.STEAM_STATUS], "the newer status waits for its own run"
        )
        self.assertEqual(self.consume(), ["steam-progress check", "steam-progress install"])
        self.assertEqual(self.left(), [])

    def test_what_an_earlier_run_left_does_not_stop_a_new_status(self) -> None:
        for name, make in (
            ("a file", lambda path: path.write_text("stale\n")),
            ("a link", lambda path: path.symlink_to(self.outside / "absent")),
            ("a directory with files", lambda path: (path / "a/b").mkdir(parents=True)),
        ):
            with self.subTest(name):
                self.emitted.clear()
                make(self.reading)
                self.status.write_text("steam-progress launch\n")
                self.assertEqual(self.consume(), ["steam-progress launch"])
                self.assertEqual(self.left(), [])

    def test_a_status_that_cannot_be_taken_is_removed_not_left_to_start_the_reader_again(
        self,
    ) -> None:
        self.status.write_text("steam-progress check\n")
        with (
            mock.patch.object(os, "rename", side_effect=PermissionError("no")),
            mock.patch("builtins.print"),
        ):
            self.assertEqual(self.consume(), [])
        self.assertEqual(self.left(), [])

    def test_the_reader_leaves_no_status_behind_whatever_it_found(self) -> None:
        # The path unit starts the reader again for as long as a status exists, and its start
        # limit is off: one file left behind would be a busy loop in the guest.
        kinds = [lambda data=data: self.status.write_bytes(data) for data in MALFORMED]
        kinds += [
            lambda: self.status.symlink_to(self.outside),
            lambda: os.mkfifo(self.status),
            lambda: (self.status / "x").mkdir(parents=True),
        ]
        for make in kinds:
            make()
            with mock.patch("builtins.print"):
                self.consume()
            self.assertEqual(self.left(), [])


class Framing(unittest.TestCase):
    def test_a_record_is_one_write_between_its_delimiters(self) -> None:
        # Console lines from other writers may interleave between writes, never inside one.
        with mock.patch.object(
            markers.os, "write", side_effect=lambda fd, data: len(data)
        ) as write:
            self.assertIs(markers.emit("steam-progress download 1 2", fd=7), True)
        write.assert_called_once_with(7, b"\x1eDECKARIUM steam-progress download 1 2\x1f")

    def test_a_console_that_cannot_be_written_is_reported_not_raised(self) -> None:
        with (
            mock.patch.object(markers.os, "write", side_effect=OSError("no console")),
            mock.patch("builtins.print") as printed,
        ):
            markers.emit("steam-progress check", fd=7)
        self.assertIn("could not write progress marker", printed.call_args.args[0])
        with (
            mock.patch.object(markers.os, "write", side_effect=OSError("no console")),
            mock.patch("builtins.print"),
        ):
            self.assertIs(markers.emit("steam-progress check", fd=7), False)

    def test_a_record_is_told_only_when_all_of_it_was_written(self) -> None:
        record = "stage steam-ready"
        whole = len(f"\x1eDECKARIUM {record}\x1f")
        for written, told in ((whole, True), (whole - 1, False), (0, False)):
            with (
                self.subTest(written=written),
                mock.patch.object(markers.os, "write", return_value=written),
                mock.patch("builtins.print"),
            ):
                self.assertIs(markers.emit(record, fd=7), told)


class Retries(Directory):
    """What the console could not take stays where it is, and the next run tells it, once."""

    def setUp(self) -> None:
        super().setUp()
        self.enterContext(mock.patch.object(markers, "emit", write_to_console))
        self.enterContext(mock.patch("builtins.print"))
        self.enterContext(mock.patch.object(markers.os, "write", self.console_write))
        self.failure: OSError | str | None = None
        self.sent: list[str] = []

    def console_write(self, fd: int, data: bytes) -> int:
        if self.failure == "partly":
            return len(data) - 1
        if self.failure is not None:
            raise self.failure
        self.sent.append(data.decode("ascii").removeprefix("\x1eDECKARIUM ").removesuffix("\x1f"))
        return len(data)

    def run_reader(self, failure: OSError | str | None = None) -> bool:
        self.failure = failure
        return markers.pending_steam_progress(self.progress)

    def test_a_ready_that_could_not_be_written_is_kept_and_told_at_the_next_run(self) -> None:
        for failure in (OSError(errno.EIO, "write error"), OSError(errno.ENOSPC, "full"), "partly"):
            with self.subTest(failure=failure):
                self.sent.clear()
                (self.progress / "steam-ready").touch()
                self.assertFalse(self.run_reader(failure))
                self.assertEqual(self.left(), ["steam-ready"], "kept for the next run")
                self.assertEqual(self.sent, [])
                self.assertTrue(self.run_reader())
                self.assertEqual(self.sent, ["stage steam-ready"])
                self.assertEqual(self.left(), [])
                self.assertTrue(self.run_reader())
                self.assertEqual(self.sent, ["stage steam-ready"], "told once")

    def test_a_start_that_could_not_be_written_holds_the_later_records_back(self) -> None:
        (self.progress / "steam-starting").touch()
        self.status.write_text("steam-progress check\n")
        (self.progress / "steam-ready").touch()
        self.assertFalse(self.run_reader(OSError(errno.EIO, "write error")))
        self.assertEqual(self.sent, [])
        self.assertTrue(self.run_reader())
        self.assertEqual(self.sent, ["stage steam-starting", "stage steam-ready"])
        self.assertEqual(self.left(), [])

    def test_nothing_is_told_after_a_start_that_failed_to_go_even_if_the_console_recovers(
        self,
    ) -> None:
        (self.progress / "steam-starting").touch()
        self.status.write_text("steam-progress check\n")
        (self.progress / "steam-ready").touch()
        written = []

        def first_fails(fd, data):
            written.append(data)
            if len(written) == 1:
                raise OSError(errno.EIO, "write error")
            return len(data)

        with mock.patch.object(markers.os, "write", first_fails):
            self.assertFalse(markers.pending_steam_progress(self.progress))
        self.assertEqual(len(written), 1, "the later records wait for the start")
        self.assertEqual(self.left(), ["steam-ready", "steam-starting", "steam-status"][:3])
        self.assertTrue(self.run_reader())
        self.assertEqual(self.sent, ["stage steam-starting", "stage steam-ready"])

    def test_a_ready_that_fails_after_the_start_went_leaves_only_the_ready(self) -> None:
        (self.progress / "steam-starting").touch()
        (self.progress / "steam-ready").touch()
        self.failure = None
        written = []

        def second_fails(fd, data):
            written.append(data)
            if len(written) == 2:
                raise OSError(errno.EIO, "write error")
            return len(data)

        with mock.patch.object(markers.os, "write", second_fails):
            self.assertFalse(markers.pending_steam_progress(self.progress))
        self.assertEqual(self.left(), ["steam-ready"])
        self.assertTrue(self.run_reader())
        self.assertEqual(self.sent, ["stage steam-ready"], "the start is not told twice")

    def test_a_status_that_could_not_be_written_waits_aside_for_the_next_run(self) -> None:
        self.status.write_text("steam-progress install\n")
        self.assertFalse(self.run_reader(OSError(errno.EIO, "write error")))
        self.assertEqual(self.left(), [markers.STATUS_READING], "kept, and not as a new status")
        self.assertTrue(self.run_reader())
        self.assertEqual(self.sent, ["steam-progress install"])
        self.assertEqual(self.left(), [])

    def test_a_status_that_waits_aside_is_replaced_by_a_newer_one(self) -> None:
        self.status.write_text("steam-progress install\n")
        self.assertFalse(self.run_reader(OSError(errno.EIO, "write error")))
        self.status.write_text("steam-progress launch\n")
        self.assertTrue(self.run_reader())
        self.assertEqual(self.sent, ["steam-progress launch"])
        self.assertEqual(self.left(), [])

    def test_a_status_that_waits_aside_is_dropped_when_ready_comes(self) -> None:
        self.status.write_text("steam-progress install\n")
        self.assertFalse(self.run_reader(OSError(errno.EIO, "write error")))
        (self.progress / "steam-ready").touch()
        self.assertTrue(self.run_reader())
        self.assertEqual(self.sent, ["stage steam-ready"])
        self.assertEqual(self.left(), [])

    def test_what_waits_aside_is_checked_again_before_it_is_told(self) -> None:
        for name, make in (
            ("a pipe", lambda path: os.mkfifo(path)),
            ("a directory", lambda path: path.mkdir()),
            ("a link", lambda path: path.symlink_to(self.outside / "target")),
            ("text", lambda path: path.write_text("stage steam-ready\n")),
        ):
            with self.subTest(name):
                make(self.reading)
                self.assertTrue(self.run_reader())
                self.assertEqual(self.sent, [])
                self.assertEqual(self.left(), [])

    def test_a_status_told_before_a_failed_ready_is_not_told_again(self) -> None:
        # Ready and a status do not arrive together here: the status is told, then ready fails.
        self.status.write_text("steam-progress launch\n")
        self.assertTrue(self.run_reader())
        (self.progress / "steam-ready").touch()
        self.assertFalse(self.run_reader(OSError(errno.EIO, "write error")))
        self.assertTrue(self.run_reader())
        self.assertEqual(self.sent, ["steam-progress launch", "stage steam-ready"])

    def test_a_run_that_leaves_something_pauses_before_it_ends_and_one_that_does_not_does_not(
        self,
    ) -> None:
        (self.progress / "steam-ready").touch()
        with (
            mock.patch.object(markers, "STEAM_PROGRESS", self.progress),
            mock.patch.object(markers.time, "sleep") as slept,
        ):
            self.failure = OSError(errno.EIO, "write error")
            markers.main()
            slept.assert_called_once_with(markers.RETRY_PAUSE_SECONDS)
            self.assertGreater(markers.RETRY_PAUSE_SECONDS, 0)
            slept.reset_mock()
            self.failure = None
            markers.main()
            slept.assert_not_called()
        self.assertEqual(self.sent, ["stage steam-ready"])


class Order(Directory):
    def test_start_status_and_ready_are_told_in_that_order_and_each_once(self) -> None:
        (self.progress / "steam-starting").touch()
        self.status.write_text("steam-progress check\n")
        self.assertEqual(self.consume(), ["stage steam-starting", "steam-progress check"])
        self.assertEqual(self.left(), [])
        (self.progress / "steam-ready").touch()
        self.assertEqual(
            self.consume(), ["stage steam-starting", "steam-progress check", "stage steam-ready"]
        )
        self.assertEqual(self.left(), [])
        self.assertEqual(self.consume(), self.emitted, "nothing is told twice")

    def test_a_status_that_waits_together_with_ready_is_dropped(self) -> None:
        (self.progress / "steam-starting").touch()
        self.status.write_text("steam-progress download 1 2\n")
        (self.progress / "steam-ready").touch()
        self.assertEqual(self.consume(), ["stage steam-starting", "stage steam-ready"])
        self.assertEqual(
            self.left(), [], "the dropped status is not left to start the reader again"
        )

    def test_a_boot_error_that_waits_together_with_ready_is_dropped_too(self) -> None:
        self.status.write_text("boot-error failed\n")
        (self.progress / "steam-ready").touch()
        self.assertEqual(self.consume(), ["stage steam-ready"])

    def test_the_markers_are_taken_and_a_link_in_their_place_is_removed_not_followed(self) -> None:
        (self.outside / "keep").write_text("keep\n")
        (self.progress / "steam-ready").symlink_to(self.outside / "keep")
        self.assertEqual(self.consume(), ["stage steam-ready"])
        self.assertEqual(self.left(), [])
        self.assertEqual((self.outside / "keep").read_text(), "keep\n")

    def test_quick_changes_never_lose_ready_and_nothing_follows_it(self) -> None:
        # The path unit starts the reader again and again while the session rewrites its status.
        (self.progress / "steam-starting").touch()
        phases = itertools.cycle(("check", "install", "launch", "offline"))

        def session() -> None:
            reporter = launcher.Reporter(self.progress)
            for _ in range(400):
                reporter.phase(next(phases))
            reporter.close()
            for late in ("check", "install"):
                reporter.phase(late)
            (self.progress / "steam-ready").touch()

        thread = threading.Thread(target=session)
        thread.start()
        # Whatever happens below, the session ends before the next test patches the Reporter.
        self.addCleanup(thread.join, 30)
        # Read for as long as the session writes, however late it is scheduled.
        deadline = time.monotonic() + 45
        while thread.is_alive():
            self.assertLess(time.monotonic(), deadline, "the session did not finish")
            markers.pending_steam_progress(self.progress)
        markers.pending_steam_progress(self.progress)
        self.assertEqual(self.emitted[0], "stage steam-starting")
        self.assertEqual(self.emitted.count("stage steam-ready"), 1)
        self.assertEqual(self.emitted[-1], "stage steam-ready", "no record follows readiness")
        shape = re.compile(
            r"stage steam-(?:starting|ready)|steam-progress (?:check|install|launch|offline)"
        )
        self.assertTrue(all(shape.fullmatch(record) for record in self.emitted), self.emitted)
        self.assertEqual(self.left(), [])


class Units(unittest.TestCase):
    @staticmethod
    def sections(path: Path) -> dict[str, list[str]]:
        found: dict[str, list[str]] = {}
        current = None
        for line in path.read_text().splitlines():
            if line.startswith("["):
                current = found.setdefault(line.strip("[]"), [])
            elif current is not None and line and not line.startswith("#"):
                current.append(line)
        return found

    def test_neither_unit_can_be_rate_limited_into_losing_readiness(self) -> None:
        service = self.sections(UNITS / "kernarium-steam-progress.service")
        self.assertIn("StartLimitIntervalSec=0", service["Unit"])
        self.assertNotIn("StartLimitIntervalSec=0", service["Service"], "it belongs in [Unit]")
        watcher = self.sections(UNITS / "kernarium-steam-progress.path")
        self.assertIn("TriggerLimitIntervalSec=0", watcher["Path"])

    def test_a_gaming_session_that_exits_by_failure_is_started_again_after_stopping_its_supervisor(
        self,
    ) -> None:
        # Directives in file order as (section, key, value): spacing around "=" does not matter.
        directives: list[tuple[str, str, str]] = []
        section = ""
        for line in (UNITS / "steam-gaming.service").read_text().splitlines():
            line = line.strip()
            if line.startswith("[") and line.endswith("]"):
                section = line[1:-1]
            elif line and not line.startswith(("#", ";")) and "=" in line:
                key, value = (part.strip() for part in line.split("=", 1))
                directives.append((section, key, value))
        for expected in (
            ("Service", "Restart", "on-failure"),
            ("Service", "RestartSec", "2"),
            ("Unit", "StartLimitBurst", "3"),
            ("Unit", "StartLimitIntervalSec", "300"),
        ):
            self.assertIn(expected, directives)
        # The failed session's supervisor holds the lock the new one needs.
        stop = [
            index
            for index, (_section, key, value) in enumerate(directives)
            if key == "ExecStartPre" and "kernarium-steam.py --stop" in value
        ]
        self.assertEqual(len(stop), 1)
        start = [
            index for index, (_section, key, _value) in enumerate(directives) if key == "ExecStart"
        ]
        self.assertEqual(len(start), 1)
        self.assertLess(stop[0], start[0])

    def test_the_watcher_starts_the_reader_for_each_file_it_takes_or_keeps(self) -> None:
        watcher = self.sections(UNITS / "kernarium-steam-progress.path")
        wanted = {
            f"PathExists={markers.STEAM_PROGRESS / name}"
            for name in (
                "steam-starting",
                markers.STEAM_STATUS,
                "steam-ready",
                markers.STATUS_READING,
            )
        }
        self.assertEqual(
            {line for line in watcher["Path"] if line.startswith("PathExists=")}, wanted
        )

    def test_the_session_writes_where_the_watcher_looks(self) -> None:
        session = (UNITS / "steam-gaming.service").read_text()
        self.assertIn(f"RuntimeDirectory={markers.STEAM_PROGRESS.name}", session)
        self.assertEqual(launcher.STEAM_PROGRESS, markers.STEAM_PROGRESS)


class Reporter(unittest.TestCase):
    """The launcher's side: one whole line, replaced atomically, told at a bearable pace."""

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.clock = 100.0
        self.enterContext(mock.patch.object(launcher.time, "monotonic", lambda: self.clock))
        self.reporter = launcher.Reporter(self.directory)
        self.told: list[str] = []
        send = launcher.Reporter.send

        def watching(reporter, line):
            before = reporter.line
            send(reporter, line)
            if reporter.line != before:
                self.told.append(line)

        self.enterContext(mock.patch.object(launcher.Reporter, "send", watching))

    @property
    def status(self) -> Path:
        return self.directory / markers.STEAM_STATUS

    def test_a_line_is_staged_whole_and_replaces_the_status_by_a_rename(self) -> None:
        staged = []
        replace = Path.replace

        def spy(path, target):
            staged.append((path.name, path.read_text(), Path(target).name))
            return replace(path, target)

        with mock.patch.object(Path, "replace", spy):
            self.reporter.phase("install")
        self.assertEqual(staged, [("steam-status.new", "steam-progress install\n", "steam-status")])
        self.assertEqual(sorted(p.name for p in self.directory.iterdir()), ["steam-status"])

    def test_a_phase_already_told_is_not_told_again(self) -> None:
        for _ in range(5):
            self.reporter.phase("install")
        self.assertEqual(self.told, ["steam-progress install"])

    def test_a_phase_told_again_does_not_start_its_clock_again(self) -> None:
        # Each attempt to fetch the client says so; the fetch's two quiet seconds run from the first.
        self.reporter.phase("fetch")
        self.clock += 3.0
        self.reporter.phase("fetch")
        self.reporter.counted("fetch", 1, 10)
        self.assertEqual(self.told[-1], "steam-progress fetch 1 10")

    def test_a_status_that_has_not_changed_is_not_written_again(self) -> None:
        # Every write starts the console bridge and puts a record on the console.
        writes: list[str] = []
        replace = Path.replace

        def spy(path, target):
            writes.append(Path(target).name)
            return replace(path, target)

        with mock.patch.object(Path, "replace", spy):
            self.reporter.phase("fetch")
            for done in (1, 2, 3):
                self.clock += 0.1
                self.reporter.counted("fetch", done, 10)
        self.assertEqual(writes, [markers.STEAM_STATUS])

    def test_the_fetch_is_told_without_a_count_until_it_has_lasted_two_seconds(self) -> None:
        self.reporter.phase("fetch")
        self.clock += 0.9
        self.reporter.counted("fetch", 9, 10)
        self.assertEqual(self.told, ["steam-progress fetch"], "a quick fetch never flashes a bar")
        self.clock += 1.2
        self.reporter.counted("fetch", 3, 10)
        self.assertEqual(self.told[-1], "steam-progress fetch 3 10")

    def test_a_count_is_told_at_most_every_two_seconds_and_only_as_the_percent_grows(self) -> None:
        self.reporter.counted("download", 100, 1000)
        self.assertEqual(self.told, ["steam-progress download 100 1000"], "a phase is told at once")
        for done, wait, expected in (
            (150, 0.5, None),
            (190, 1.25, None),
            (192, 0.25, "steam-progress download 192 1000"),
            (199, 2.5, None),  # two seconds have passed, but the percent has not grown
            (200, 0.0, "steam-progress download 200 1000"),
            (210, 1.5, None),
            (230, 0.5, "steam-progress download 230 1000"),
        ):
            self.clock += wait
            before = len(self.told)
            self.reporter.counted("download", done, 1000)
            self.assertEqual(self.told[before:], [expected] if expected else [], (done, wait))

    def test_another_pass_of_a_phase_starts_its_percent_again(self) -> None:
        # A file that is whole, then the next one: the next one's first count is its own.
        self.reporter.counted("download", 100, 100)
        self.clock += 5.0
        self.reporter.counted("download", 100, 2000)
        self.assertEqual(self.told[-1], "steam-progress download 100 2000")
        # The same file over again, from fewer bytes than the last report had.
        self.clock += 5.0
        self.reporter.counted("download", 1900, 2000)
        self.clock += 5.0
        self.reporter.counted("download", 40, 2000)
        self.assertEqual(self.told[-1], "steam-progress download 40 2000")
        self.clock += 5.0
        self.reporter.counted("download", 41, 2000)
        self.assertEqual(
            self.told[-1], "steam-progress download 40 2000", "the percent has not grown"
        )

    def test_a_new_pass_is_told_at_once_but_not_faster_than_a_count_may_be_replaced(self) -> None:
        self.reporter.counted("download", 900, 1000)
        self.clock += 0.5
        self.reporter.counted("download", 100, 2000)
        self.assertEqual(
            self.told, ["steam-progress download 900 1000"], "two seconds not yet passed"
        )
        self.clock += 1.5
        self.reporter.counted("download", 120, 2000)
        self.assertEqual(self.told[-1], "steam-progress download 120 2000")
        # Counts of the new pass are throttled as any other.
        self.clock += 0.5
        self.reporter.counted("download", 400, 2000)
        self.assertEqual(self.told[-1], "steam-progress download 120 2000")

    def test_a_new_try_at_the_fetch_is_told_without_the_count_of_the_last_one(self) -> None:
        self.reporter.phase("fetch")
        self.clock += 3.0
        self.reporter.counted("fetch", 900, 1000)
        self.assertEqual(self.told[-1], "steam-progress fetch 900 1000")
        self.reporter.again("fetch")
        self.assertEqual(self.told[-1], "steam-progress fetch", "the old count is withdrawn")
        self.clock += 1.0
        self.reporter.counted("fetch", 20, 1000)
        self.assertEqual(
            self.told[-1], "steam-progress fetch", "a new try is quiet for its first two seconds"
        )
        self.clock += 1.5
        self.reporter.counted("fetch", 100, 1000)
        self.assertEqual(
            self.told[-1], "steam-progress fetch 100 1000", "and counts from its own start"
        )
        self.reporter.again("fetch")
        self.reporter.again("fetch")
        self.assertEqual(self.told[-2:], ["steam-progress fetch 100 1000", "steam-progress fetch"])

    def test_the_first_count_of_a_new_try_is_told_even_when_it_is_no_further_than_the_last_one(
        self,
    ) -> None:
        self.reporter.phase("fetch")
        self.clock += 3.0
        self.reporter.counted("fetch", 900, 1000)
        self.reporter.again("fetch")
        self.clock += 15.0
        self.reporter.counted("fetch", 905, 1000)
        self.assertEqual(
            self.told[-1], "steam-progress fetch 905 1000", "not held back by the old 90%"
        )

    def test_a_new_try_at_a_phase_not_told_is_that_phase_told(self) -> None:
        self.reporter.again("fetch")
        self.reporter.counted("download", 5, 10)
        self.reporter.again("download")
        self.assertEqual(
            self.told,
            ["steam-progress fetch", "steam-progress download 5 10", "steam-progress download"],
        )
        with self.assertRaises(ValueError):
            self.reporter.again("steam")

    def test_the_whole_is_told_when_it_is_reached(self) -> None:
        self.reporter.counted("download", 999, 1000)
        self.clock += 2.0
        self.reporter.counted("download", 1000, 1000)
        self.assertEqual(self.told[-1], "steam-progress download 1000 1000")
        self.clock += 2.0
        self.reporter.counted("download", 1000, 1000)
        self.assertEqual(len(self.told), 2)
        # A second download that is whole at once is as complete as the first, and is still told.
        self.clock += 2.0
        self.reporter.counted("download", 7, 7)
        self.assertEqual(self.told[-1], "steam-progress download 7 7")

    def test_a_count_that_cannot_be_a_count_is_told_as_the_phase_alone(self) -> None:
        for done, total in ((0, 0), (5, 0), (6, 5), (-1, 5), (1, 10**10), (10**10, 10**10)):
            with self.subTest(done=done, total=total):
                reporter = launcher.Reporter(self.directory)
                reporter.counted("download", done, total)
                self.assertEqual(reporter.line, "steam-progress download")
        reporter = launcher.Reporter(self.directory)
        reporter.counted("download", 9_999_999_999, 9_999_999_999)
        self.assertEqual(reporter.line, "steam-progress download 9999999999 9999999999")

    def test_only_the_two_download_phases_carry_counts(self) -> None:
        for phase in markers.STEAM_PHASES:
            with self.subTest(phase=phase):
                reporter = launcher.Reporter(self.directory)
                reporter.counted(phase, 5, 10)
                expected = (
                    f"steam-progress {phase} 5 10"
                    if phase == "download"
                    else f"steam-progress {phase}"
                )
                if phase == "fetch":
                    self.clock += 3
                    reporter.counted(phase, 5, 10)
                    expected = "steam-progress fetch 5 10"
                self.assertEqual(reporter.line, expected)

    def test_a_phase_the_app_does_not_know_is_a_mistake_not_a_line(self) -> None:
        with self.assertRaises(ValueError):
            self.reporter.phase("downloading")
        self.assertFalse(self.status.exists())

    def test_the_first_error_is_the_last_word(self) -> None:
        self.reporter.phase("fetch")
        self.reporter.error("server")
        self.reporter.error("tls")
        self.reporter.phase("offline")
        self.reporter.counted("download", 1, 2)
        self.assertEqual(self.told, ["steam-progress fetch", "boot-error server"])
        self.assertEqual(self.status.read_text(), "boot-error server\n")

    def test_a_reason_the_app_does_not_know_is_told_as_failed(self) -> None:
        self.reporter.error("timed-out")
        self.assertEqual(self.told, ["boot-error failed"])

    def test_nothing_is_told_once_steam_is_ready(self) -> None:
        self.reporter.phase("launch")
        self.reporter.close()
        self.reporter.phase("check")
        self.reporter.counted("download", 1, 2)
        self.reporter.error("failed")
        self.assertEqual(self.told, ["steam-progress launch"])
        self.assertEqual(self.status.read_text(), "steam-progress launch\n")

    def test_offline_is_not_ended_by_a_look_and_the_first_byte_ends_it(self) -> None:
        self.reporter.phase("fetch")
        self.reporter.phase("offline")
        self.reporter.checking()
        self.reporter.phase("offline")
        self.assertEqual(self.told, ["steam-progress fetch", "steam-progress offline"])
        self.reporter.counted("fetch", 1, 100)
        self.assertEqual(
            self.told[-1], "steam-progress fetch", "the fetch is on again, without a count yet"
        )

    def test_looking_is_told_only_before_any_later_phase(self) -> None:
        self.reporter.checking()
        self.reporter.phase("launch")
        self.reporter.checking()
        self.assertEqual(self.told, ["steam-progress check", "steam-progress launch"])

    def test_everything_the_launcher_can_write_is_something_the_reader_accepts(self) -> None:
        lines = []
        for phase in markers.STEAM_PHASES:
            reporter = launcher.Reporter(self.directory)
            reporter.phase(phase)
            lines.append(reporter.line)
        for phase in markers.COUNTING_PHASES:
            for done, total in ((0, 1), (5, 10), (10**10 - 1, 10**10 - 1)):
                reporter = launcher.Reporter(self.directory)
                reporter.counted(phase, done, total)
                self.clock += 3
                reporter.counted(phase, done, total)
                lines.append(reporter.line)
        for reason in markers.STEAM_ERRORS:
            reporter = launcher.Reporter(self.directory)
            reporter.error(reason)
            lines.append(reporter.line)
        self.assertGreater(len(lines), 15)
        for line in lines:
            with self.subTest(line=line):
                self.assertEqual(markers.status_record(f"{line}\n".encode()), line)

    def test_every_reason_the_launcher_tells_is_one_the_app_knows_and_none_is_unused(self) -> None:
        source = (LIBEXEC / "kernarium-steam.py").read_text()
        literal = set(re.findall(r'reporter\.error\("([a-z-]+)"\)', source))
        told = literal | set(launcher.FETCH_REASONS.values())
        self.assertEqual(told, set(markers.STEAM_ERRORS))


class BootScreenGone(unittest.TestCase):
    def test_no_file_of_the_boot_screen_is_left(self) -> None:
        for relative in (
            "splash",
            "overlay/etc/systemd/system/kernarium-splash-stop.service",
            "overlay/usr/local/libexec/kernarium-stop-splash.py",
        ):
            self.assertFalse((PRODUCER / relative).exists(), relative)

    def test_nothing_in_the_overlay_or_the_build_names_it(self) -> None:
        # The roots' policy digest covers packages/ and prepare-base.sh, which still name the
        # builder's graphics libraries; a changed byte there means preparing the roots again.
        frozen = {PRODUCER / "prepare-base.sh", PRODUCER / "packages/builder.txt"}
        words = (
            "splash",
            "kernarium-screen",
            "kernarium-install.status",
            "kernarium-progress.status",
        )
        for path in sorted(PRODUCER.rglob("*")):
            # The accepted release's record names the paths its image was built from.
            if (
                not path.is_file()
                or path in frozen
                or path.suffix in (".erofs", ".zst", ".bin", ".json")
                or path.name in ("README.md", "accepted-release.env")
                or "__pycache__" in path.parts
            ):
                continue
            try:
                text = path.read_text()
            except UnicodeDecodeError:
                continue
            for word in words:
                if path == PRODUCER / "licences.py" and word == "kernarium-screen":
                    continue  # an earlier image's program, still accepted in a release that carries it
                self.assertNotIn(word, text, f"{path.relative_to(ROOT)} names {word}")

    def test_the_session_is_ordered_after_no_boot_screen(self) -> None:
        unit = (UNITS / "steam-gaming.service").read_text()
        for line in unit.splitlines():
            if line.startswith(("After=", "Wants=", "Requires=", "Before=")):
                self.assertNotIn("splash", line)

    def test_the_audit_neither_wants_the_program_nor_its_library(self) -> None:
        self.assertNotIn("usr/local/libexec/kernarium-screen", audit.REQUIRED_ELF)
        self.assertNotIn("usr/lib/x86_64-linux-gnu/libcairo.so.2", audit.REQUIRED_LIBRARIES)
        self.assertNotIn("kernarium-screen", licences.LOCAL_COMPONENTS)
        self.assertNotIn("kernarium-screen", licences.DIRECT_COMPONENTS)
        self.assertEqual(licences.LEGACY_COMPONENTS, {"kernarium-screen"})

    def test_the_input_list_has_no_row_for_it(self) -> None:
        rows = (PRODUCER / "metadata/input-paths.tsv").read_text().splitlines()
        self.assertFalse([row for row in rows if "splash" in row])


class StorageReasons(unittest.TestCase):
    def test_each_refusal_of_the_stage_carries_a_reason_the_app_knows(self) -> None:
        reasons = {
            storage.Refusal("x").reason,
            storage.OldDisk("x").reason,
            storage.NewerDisk("x").reason,
            storage.DiskUnreadable("x").reason,
        }
        self.assertEqual(reasons, set(markers.DISK_ERRORS))

    def test_a_failure_that_names_no_reason_needs_repair(self) -> None:
        for error in (RuntimeError("x"), OSError("x"), ValueError("x")):
            self.assertEqual(storage.refusal_reason(error), "disk-repair")

    def test_a_reason_the_app_does_not_know_is_told_as_repair(self) -> None:
        error = storage.Refusal("x")
        error.reason = "no-such-reason"
        self.assertEqual(storage.refusal_reason(error), "disk-repair")


class AppWords(unittest.TestCase):
    """The lists the app reads and the lists the guest writes are one list."""

    @classmethod
    def setUpClass(cls) -> None:
        if not APP_WORDS.is_file():
            raise unittest.SkipTest("the app's source is not checked out beside this tree")
        cls.source = APP_WORDS.read_text()

    def body(self, header: str) -> str:
        found = re.search(
            rf"{re.escape(header)}[^{{]*{{(.*?)\n    }}|{re.escape(header)}[^{{]*{{(.*?)\n}}",
            self.source,
            re.S,
        )
        self.assertIsNotNone(found, header)
        return found[1] or found[2]

    @staticmethod
    def cases(body: str) -> list[str]:
        words = []
        for declaration in re.findall(r"^\s*case ([^\n]+)$", body, re.M):
            for piece in declaration.split(","):
                name, _, raw = piece.partition("=")
                words.append(raw.strip().strip('"') if raw else name.strip())
        return words

    def test_the_phases_are_the_same(self) -> None:
        phases = self.cases(self.body("public enum Phase"))
        self.assertEqual(sorted(phases), sorted(markers.STEAM_PHASES))
        self.assertEqual(len(phases), len(set(phases)))

    def test_the_phases_that_count_are_the_same(self) -> None:
        found = re.search(r"var countsBytes: Bool \{ (.*?) \}", self.source)
        self.assertIsNotNone(found)
        counting = set(re.findall(r"self == \.(\w+)", found[1]))
        self.assertEqual(counting, set(markers.COUNTING_PHASES))

    def test_the_reasons_are_the_same_and_the_first_four_are_the_disks(self) -> None:
        reasons = self.cases(self.body("public enum BootError"))
        self.assertEqual(len(reasons), len(set(reasons)))
        self.assertEqual(sorted(reasons), sorted(markers.BOOT_ERRORS))
        self.assertEqual(reasons[: len(markers.DISK_ERRORS)], list(markers.DISK_ERRORS))

    def test_a_count_is_as_long_as_the_app_reads_it(self) -> None:
        self.assertIn(f"(1...{markers.MAX_COUNT_DIGITS}).contains", self.source)

    def test_every_reason_of_the_apps_is_one_the_guest_can_tell(self) -> None:
        guest = {
            storage.OldDisk.reason,
            storage.NewerDisk.reason,
            storage.DiskUnreadable.reason,
            storage.Refusal.reason,
        }
        guest |= set(launcher.FETCH_REASONS.values())
        guest |= set(
            re.findall(
                r'reporter\.error\("([a-z-]+)"\)', (LIBEXEC / "kernarium-steam.py").read_text()
            )
        )
        self.assertEqual(sorted(guest), sorted(self.cases(self.body("public enum BootError"))))


if __name__ == "__main__":
    unittest.main()
