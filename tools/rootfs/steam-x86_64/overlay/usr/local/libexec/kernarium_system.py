#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The system settings Steam's first-start pages choose: the time zone and the language.

The image's root is read-only, so a choice lives on the data disk, in `/userdata/system`, and the system
reads it through two entries of `/run/kernarium`: `localtime`, a link to the zone's file, and `locale.conf`.
`/etc/localtime` and `/etc/locale.conf` are links to those. The storage stage makes both entries before
systemd starts, and `kernarium-system.service` makes them again when a choice changes. The session user
writes the two files, so everything read back is checked before it is believed.

The service reads the two files instead of waiting for a path unit: a path unit watches one inode and
loses a choice that is written again (the page names a zone at every move of its list), and a reader
that compares what it read before it applied cannot miss the last one. It sleeps until the kernel reports
a change in the directory (inotify, opened before the first read, so a change is never between the read and
the wait) and looks again every `SAFETY_SECONDS` in case a report was lost; where there is no inotify it
polls every second. Waiting costs nothing, which the first minute of Steam's start-up, in an emulated
guest, needs.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

from contextlib import suppress
import ctypes
import errno
import os
from pathlib import Path
import re
import select
import stat
import sys
import time

STATE = Path("/userdata/system")
RUN = Path("/run/kernarium")
ZONEINFO = Path("/usr/share/zoneinfo")
ZONE_FILE = "timezone"
LOCALE_FILE = "locale.conf"
LOCALTIME = "localtime"
DEFAULT_ZONE = "UTC"
DEFAULT_LOCALE = "en_US.UTF-8"
# A choice is a short line; more than this is not one.
STATE_LIMIT = 4096
# How long a new choice waits to take effect where the kernel cannot report changes.
POLL_SECONDS = 1.0
# How long the watcher waits for a report before it looks anyway.
SAFETY_SECONDS = 30.0
# <sys/inotify.h>: a file closed after a write, or put in place or taken away by name, in the watched directory.
IN_CLOSE_WRITE, IN_MOVED_FROM, IN_MOVED_TO, IN_CREATE, IN_DELETE = 0x8, 0x40, 0x80, 0x100, 0x200
IN_ONLYDIR = 0x01000000
# A zone is a name of one to three parts: `UTC`, `Europe/Berlin`, `America/Argentina/Buenos_Aires`.
ZONE_NAME = re.compile(r"[A-Za-z0-9_+-]+(?:/[A-Za-z0-9_+-]+){0,2}")
LANG_LINE = re.compile(r"LANG=([A-Za-z_]+\.UTF-8)")
# Steam's name of each language it offers, and the locale of this system for it. The image generates
# exactly these (build.sh reads the values from here), so a language a person picks always has its locale.
LANGUAGES = {
    "schinese": "zh_CN.UTF-8", "tchinese": "zh_TW.UTF-8", "japanese": "ja_JP.UTF-8",
    "koreana": "ko_KR.UTF-8", "thai": "th_TH.UTF-8", "indonesian": "id_ID.UTF-8",
    "malay": "ms_MY.UTF-8", "bulgarian": "bg_BG.UTF-8", "czech": "cs_CZ.UTF-8",
    "danish": "da_DK.UTF-8", "german": "de_DE.UTF-8", "english": "en_US.UTF-8",
    "spanish": "es_ES.UTF-8", "latam": "es_MX.UTF-8", "greek": "el_GR.UTF-8",
    "french": "fr_FR.UTF-8", "italian": "it_IT.UTF-8", "hungarian": "hu_HU.UTF-8",
    "dutch": "nl_NL.UTF-8", "norwegian": "nb_NO.UTF-8", "polish": "pl_PL.UTF-8",
    "portuguese": "pt_PT.UTF-8", "brazilian": "pt_BR.UTF-8", "romanian": "ro_RO.UTF-8",
    "russian": "ru_RU.UTF-8", "finnish": "fi_FI.UTF-8", "swedish": "sv_SE.UTF-8",
    "turkish": "tr_TR.UTF-8", "vietnamese": "vi_VN.UTF-8", "ukrainian": "uk_UA.UTF-8",
}
LOCALES = frozenset(LANGUAGES.values())
REGISTRY_LIMIT = 1 << 20


def zone_file(zone: str, zoneinfo: Path = ZONEINFO) -> Path | None:
    """The time zone data file of `zone`, or None when `zone` is not a zone this system has.

    A zone is a plain name whose file, with every link followed, lies inside `zoneinfo` and is time zone data.
    A file that cannot be read for a reason that may pass (an input/output error) is no answer: it raises
    OSError, so that a healthy zone is not taken for one that is not there.
    """
    if not ZONE_NAME.fullmatch(zone):
        return None
    path = zoneinfo / zone
    try:
        real = path.resolve(strict=True)
        real.relative_to(zoneinfo.resolve())
        with real.open("rb") as stream:
            return path if real.is_file() and stream.read(4) == b"TZif" else None
    except (ValueError, RuntimeError):
        return None
    except OSError as error:
        if error.errno in UNUSABLE:
            return None
        raise


# A file that cannot be opened for one of these reasons says nothing, now and until it changes. Any other
# failure to read may pass, and is not taken for an absent choice.
UNUSABLE = frozenset({
    errno.ENOENT, errno.ENOTDIR, errno.ELOOP, errno.EACCES, errno.EPERM, errno.EISDIR, errno.ENXIO,
    errno.ENAMETOOLONG,
})


def read_file(directory: Path, name: str) -> str | None:
    """The text of the small regular file `name` of `directory`. No link is followed.

    None when there is nothing usable to read: the file is absent, not a regular file, too large or not
    text. An OSError when the read itself failed, which a later one may not.
    """
    try:
        descriptor = os.open(directory / name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC)
    except OSError as error:
        if error.errno in UNUSABLE:
            return None
        raise
    try:
        info = os.fstat(descriptor)
        if not stat.S_ISREG(info.st_mode) or info.st_size > STATE_LIMIT:
            return None
        with os.fdopen(descriptor, "rb", closefd=False) as stream:
            return stream.read(STATE_LIMIT + 1).decode("utf-8")
    except UnicodeError:
        return None
    finally:
        os.close(descriptor)


def read_state(directory: Path, name: str) -> str | None:
    """`read_file`, with a read that failed taken for nothing to read."""
    try:
        return read_file(directory, name)
    except OSError:
        return None


def write_state(directory: Path, name: str, text: str) -> bool:
    """Replace the file `name` of `directory` with `text` whole, and say whether it was not that already."""
    if read_state(directory, name) == text:
        return False
    staged = directory / ("." + name + ".new")
    with suppress(FileNotFoundError):
        staged.unlink()
    descriptor = os.open(staged, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC, 0o644)
    try:
        with os.fdopen(descriptor, "w") as stream:
            stream.write(text)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(staged, directory / name)
    except BaseException:
        with suppress(OSError):
            staged.unlink()
        raise
    # The name is kept across a power cut only once the directory that holds it is.
    folder = os.open(directory, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        os.fsync(folder)
    finally:
        os.close(folder)
    return True


def zone_of(text: str | None, zoneinfo: Path = ZONEINFO) -> str | None:
    """The zone a choice file says, when it names one of this system's."""
    zone = text.strip() if text is not None else ""
    return zone if zone_file(zone, zoneinfo) is not None else None


def locale_of(text: str | None) -> str | None:
    """The locale a choice file says, when it is one of this system's."""
    match = LANG_LINE.fullmatch(text.strip()) if text is not None else None
    return match[1] if match and match[1] in LOCALES else None


def stored_zone(state: Path = STATE, zoneinfo: Path = ZONEINFO) -> str | None:
    """The zone kept for the next start; None when there is none or it cannot be read now."""
    try:
        return zone_of(read_state(state, ZONE_FILE), zoneinfo)
    except OSError:
        return None


def stored_locale(state: Path = STATE) -> str | None:
    return locale_of(read_state(state, LOCALE_FILE))


def locale_for(language: str | None) -> str:
    """The locale of a language by Steam's name; a language this system does not know gets the default."""
    return LANGUAGES.get(language or "", DEFAULT_LOCALE)


def store_zone(zone: str, state: Path = STATE, zoneinfo: Path = ZONEINFO) -> bool:
    """Keep `zone` for the next start; False, and nothing written, when it is not a zone."""
    if zone_file(zone, zoneinfo) is None:
        return False
    write_state(state, ZONE_FILE, zone + "\n")
    return True


def store_locale(locale: str, state: Path = STATE) -> bool:
    """Keep `locale` for the next start; False when this system has no such locale."""
    if locale not in LOCALES:
        return False
    write_state(state, LOCALE_FILE, f"LANG={locale}\n")
    return True


def point_link(path: Path, target: str) -> None:
    staged = path.with_name("." + path.name + ".new")
    with suppress(FileNotFoundError):
        staged.unlink()
    os.symlink(target, staged)
    os.replace(staged, path)


def choices(state: Path = STATE) -> tuple[str | None, ...]:
    """What the two choice files say now: their text, None for one that is absent or unusable.

    A read that fails for another reason raises, so that a failure that may pass is not taken for a choice.
    """
    return tuple(read_file(state, name) for name in (ZONE_FILE, LOCALE_FILE))


def apply(
    state: Path = STATE,
    run: Path = RUN,
    zoneinfo: Path = ZONEINFO,
    snapshot: tuple[str | None, ...] | None = None,
) -> tuple[str, str]:
    """Point the system at the choices (the defaults for none), and say which: (zone, locale).

    `snapshot` is what `choices` read; the choices are read once, and what is checked is what is applied.
    """
    zone_text, locale_text = choices(state) if snapshot is None else snapshot
    zone = zone_of(zone_text, zoneinfo) or DEFAULT_ZONE
    locale = locale_of(locale_text) or DEFAULT_LOCALE
    run.mkdir(parents=True, exist_ok=True)
    point_link(run / LOCALTIME, str(zoneinfo / zone))
    write_state(run, LOCALE_FILE, f"LANG={locale}\n")
    return zone, locale


class StateEvents:
    """The kernel's report that something in a directory changed (inotify), for a watcher that would rather sleep."""

    def __init__(self, descriptor: int) -> None:
        self.descriptor = descriptor

    @classmethod
    def open(cls, directory: Path) -> StateEvents | None:
        """Watch `directory` for files put in place, written or removed; None where that cannot be had."""
        try:
            libc = ctypes.CDLL(None, use_errno=True)
            descriptor = libc.inotify_init1(os.O_NONBLOCK | os.O_CLOEXEC)
            if descriptor < 0:
                return None
            mask = IN_CLOSE_WRITE | IN_MOVED_FROM | IN_MOVED_TO | IN_CREATE | IN_DELETE | IN_ONLYDIR
            if libc.inotify_add_watch(descriptor, os.fsencode(directory), mask) < 0:
                os.close(descriptor)
                return None
        except (AttributeError, OSError):
            return None
        return cls(descriptor)

    def wait(self, seconds: float) -> bool:
        """Sleep until a change is reported or `seconds` pass; whether one was. Reports are taken as read."""
        ready, _, _ = select.select([self.descriptor], [], [], seconds)
        if not ready:
            return False
        with suppress(BlockingIOError):
            while os.read(self.descriptor, 65536):
                pass
        return True

    def close(self) -> None:
        os.close(self.descriptor)


def watch(
    state: Path = STATE,
    run: Path = RUN,
    zoneinfo: Path = ZONEINFO,
    interval: float = POLL_SECONDS,
    sleep=time.sleep,
    rounds: int | None = None,
    events: StateEvents | None = None,
) -> None:
    """Apply the choices at the start and whenever either file changes; `rounds` looks, forever when None.

    What the files said is what is applied, so a choice written while it is applied differs from it at the
    next look. What was applied is remembered only once it was: a failed read or apply is tried again at the
    next look, and said once for as long as it fails the same way. A look follows each change `events`
    reports (and each `SAFETY_SECONDS` without one); with no `events` it follows each `interval`.
    """
    seen = None
    failure = None
    polled = 0
    while rounds is None or polled < rounds:
        try:
            current = choices(state)
            if current != seen:
                zone, locale = apply(state, run, zoneinfo, current)
                seen = current
                print(f"Kernarium: time zone {zone}, locale {locale}", flush=True)
            failure = None
        except OSError as error:
            if str(error) != failure:
                print(f"Kernarium: the time zone and language were not set: {error}", flush=True)
            failure = str(error)
        polled += 1
        if events is None:
            sleep(interval)
        else:
            events.wait(SAFETY_SECONDS)


def registry_language(registry: Path) -> str | None:
    """The language the client keeps in its registry file (`Registry/HKCU/Software/Valve/Steam/language`).

    The file is the client's own text format of quoted words and braces, whose names are not case
    sensitive. Only that one path is read; a file that is missing, large or malformed says nothing.
    """
    try:
        with registry.open("rb") as stream:
            text = stream.read(REGISTRY_LIMIT).decode("utf-8", errors="replace")
    except OSError:
        return None
    path: list[str] = []
    pending: str | None = None
    wanted = ["registry", "hkcu", "software", "valve", "steam"]
    for token in re.finditer(r'"((?:[^"\\]|\\.)*)"|([{}])', text):
        word, brace = token.groups()
        if brace == "{":
            if pending is None:
                return None
            path.append(pending.lower())
            pending = None
        elif brace == "}":
            if not path:
                return None
            path.pop()
        elif pending is None:
            pending = word
        else:
            if path == wanted and pending.lower() == "language":
                return word
            pending = None
    return None


def client_locale(registry: Path, state: Path = STATE) -> str | None:
    """The locale of the language in the client's registry file, kept for the next boot.

    None when the file says no language. A language that cannot be kept is still the locale of this start.
    """
    language = registry_language(registry)
    if language is None:
        return None
    locale = locale_for(language)
    try:
        store_locale(locale, state)
    except OSError as error:
        print(f"Kernarium: the language was not kept for the next boot: {error}", file=sys.stderr, flush=True)
    return locale


def main(argv: list[str]) -> int:
    if argv == ["--watch"]:
        # Opened before the first look, so that a choice written in between is reported.
        watch(events=StateEvents.open(STATE))
        return 0
    if len(argv) == 2 and argv[0] == "--client-locale":
        locale = client_locale(Path(argv[1]))
        if locale is not None:
            print(f"LANG={locale}")
        return 0
    if argv:
        print("usage: kernarium_system.py [--watch | --client-locale REGISTRY]", file=sys.stderr)
        return 2
    zone, locale = apply()
    print(f"Kernarium: time zone {zone}, locale {locale}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
