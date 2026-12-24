#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Audit the Deckarium image: the system tree holds no file of Valve's.

The tree is the extraction of the sealed image (`build.sh` audits both the tree it
seals and the sealed file). Beyond the contract checks the audit accounts for every
program and library: an ELF or executable file the packages, the tracked overlay or
the build's own outputs do not name is refused, whatever its name.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import hashlib
import base64
import json
import mmap
import os
from pathlib import Path
import re
import stat
import struct
import sys

HERE = Path(__file__).resolve().parent
OVERLAY = HERE / "overlay"
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(OVERLAY / "usr/local/libexec"))
import steam_inputs as lockfile  # noqa: E402
import licences  # noqa: E402
import omitted  # noqa: E402
import package_files  # noqa: E402
import kernarium_system  # noqa: E402

ELF_MACHINES = {3: "I386", 62: "AMD64", 183: "AArch64"}
ELF_CLASS32, ELF_CLASS64, ELF_LITTLE_ENDIAN = 1, 2, 1
# 32-bit code lives below /usr/lib32 alone: the libraries of the lib32- packages and the image's own i386 Mesa.
LIB32 = "usr/lib32"
# The loader a 32-bit program names, /lib being a link to usr/lib.
LOADER32 = "usr/lib/ld-linux.so.2"
REQUIRED32 = HERE / "metadata/required-lib32.txt"
# v4l-utils ships its infrared keymap programs as BPF objects. They run in the kernel's BPF machine and
# are not code of any CPU, so they are no binary of the inventory; nowhere else is the machine accepted.
ELF_BPF = 247
BPF_OBJECT_DIRECTORY = "usr/lib/udev/rc_keymaps/"
REQUIRED_ELF = (
    "usr/local/libexec/kernarium-gamepad",
    "usr/local/libexec/kernarium-battery",
    "usr/local/libexec/kernarium-text",
    "usr/bin/blockdev",
    "usr/bin/dumpe2fs",
    "usr/bin/resize2fs",
    "usr/bin/lsof",
    "usr/bin/gamescope",
    "usr/bin/gamescopereaper",
    "usr/bin/NetworkManager",
)
# Also catch the old image's installer if it was copied to an unrecognizable path.
FORMER_INSTALLER_SIZE = 11917320
FORMER_INSTALLER_SHA256 = "bfe832f9f5883d3114425a53b7a170f11784508641a0ae407f237848fa33c387"
FORMER_INSTALLER_DIRECTORY = "usr/share/uml-steam/installer"
# The desktop every image carries, and the programs its launchers, its session and its return path run:
# each program is an executable file of the image, each library a file.
DESKTOP_PROGRAMS = (
    "usr/bin/startplasma-wayland", "usr/bin/kwin_wayland", "usr/bin/plasmashell", "usr/bin/systemsettings",
    "usr/bin/dolphin", "usr/bin/konsole", "usr/bin/kate", "usr/bin/ark", "usr/bin/kdialog", "usr/bin/flatpak",
    "usr/bin/bwrap", "usr/bin/fusermount3", "usr/bin/dbus-send", "usr/bin/dbus-run-session",
    "usr/bin/ksmserver", "usr/bin/kwriteconfig6", "usr/bin/loginctl", "usr/bin/pgrep", "usr/bin/flock",
    "usr/bin/lslocks", "usr/bin/mountpoint", "usr/bin/curl",
)
DESKTOP_LIBRARIES = ("usr/lib/libfuse.so.2",)
DESKTOP_REQUIRED = (*DESKTOP_PROGRAMS, *DESKTOP_LIBRARIES)
# The Flathub remote that Flatpak's own package defines: the repository's address and the digest of the key its
# commits are signed with. A definition that differs is not Flathub's.
FLATHUB_REMOTE = "usr/share/flatpak/remotes.d/flathub.flatpakrepo"
FLATHUB_URL = "https://dl.flathub.org/repo/"
FLATHUB_KEY_SHA256 = "8bdc20abc4e19c0796460beb5bfe0e7aa4138716999e19c6f2dbdd78cc41aeaa"
DESKTOP_REJECTED = (
    "usr/bin/startxfce4", "usr/bin/gnome-session", "usr/bin/sddm", "usr/bin/gdm", "usr/bin/lightdm",
    "usr/bin/plasma-discover", "usr/bin/plasma-welcome",
)
# A unit of these names enabled anywhere starts a desktop, a display manager or an updater with the system.
DESKTOP_NEVER_ENABLED = re.compile(r"^(kernarium-desktop|kernarium-session-|sddm|gdm|lightdm|plasma-|kde|"
                                   r"packagekit|flatpak-|pcscd|bluetooth|upower|udisks|accounts-daemon)")
# A font for each script of the languages Steam offers, for the other scripts Noto covers and for emoji;
# the Chinese, Japanese and Korean one is a single family with the four regional forms of the same glyphs.
# Each entry names the characters the font must have a glyph for, read from its character map: a file of the
# right name that lacks the script (a stub, a different subset) fails.
LATIN = "AaÉéÇçÑñßŁłƠơẠạ" + "ΩωΣσ" + "ЖжЯя"
FONTS_REQUIRED = (
    ("Latin, Greek, Cyrillic and Vietnamese", "usr/share/fonts/noto/NotoSans-Regular.ttf", LATIN),
    ("bold Latin, Greek, Cyrillic and Vietnamese", "usr/share/fonts/noto/NotoSans-Bold.ttf", LATIN),
    ("Thai", "usr/share/fonts/noto/NotoSansThai-Regular.ttf", "กอ๙"),
    ("Arabic", "usr/share/fonts/noto/NotoSansArabic-Regular.ttf", "ابم"),
    ("Hebrew", "usr/share/fonts/noto/NotoSansHebrew-Regular.ttf", "אתש"),
    ("Devanagari", "usr/share/fonts/noto/NotoSansDevanagari-Regular.ttf", "अक"),
    ("emoji", "usr/share/fonts/noto/NotoColorEmoji.ttf", "😀👍"),
    ("Chinese, Japanese and Korean", "usr/share/fonts/adobe-source-han-sans/SourceHanSans.ttc",
     "中日語あアカ한가"),
)
REQUIRED_LIBRARIES = (
    "usr/lib/libX11.so.6",
    "usr/lib/libdrm.so.2",
    "usr/lib/libopenal.so.1",
    "usr/lib/libnm.so.0",
    # The image's own VA-API backend over the Virtio video decoder.
    "usr/lib/dri/uml_drv_video.so",
)
# Names only Valve's client carries. The client is downloaded onto the data disk.
VALVE_NAMES = frozenset({
    "steamwebhelper", "steamclient.so", "steamclient64.so", "libcef.so", "libsteam_api.so",
    "chromehtml.so", "steamerrorreporter", "steam.sh", "steam_msg.sh", "steamrt64", "steamrt32",
    "ubuntu12_32", "ubuntu12_64", "steam-runtime-steamrt-amd64",
})
USER_VAR = ("log", "cache", "tmp", "spool", "lib/systemd", "lib/private", "lib/dbus", "lib/polkit-1",
            "lib/NetworkManager", "lib/flatpak")
# The overlay's settings that turn a Vulkan layer off for the programs of Steam's own UI.
VULKAN_LOADER_SETTINGS = "etc/vulkan/loader_settings.d/vk_loader_settings.json"

# The files of a package that installing the roots and build.sh rewrite: the accounts and shells it makes, the
# locales it generates and the files the guest's boot reads. Every other file of a package is the package's own.
BUILD_EDITS = (
    "etc/fstab", "etc/group", "etc/gshadow", "etc/hosts", "etc/locale.gen", "etc/passwd", "etc/resolv.conf",
    "etc/shadow", "etc/shells", "etc/subgid", "etc/subuid",
)
# What the installation generates below /usr/lib32, which holds nothing else that no package or runtime carries.
LIB32_GENERATED = ("usr/lib32/gconv/gconv-modules.cache",)
# The setuid and setgid files Arch's packages ship, with their modes: any other is refused.
PRIVILEGED = {
    "usr/bin/chage": 0o4755, "usr/bin/chfn": 0o4755, "usr/bin/chsh": 0o4755, "usr/bin/gpasswd": 0o4755,
    "usr/bin/fusermount": 0o4755, "usr/bin/fusermount3": 0o4755,
    "usr/bin/ksu": 0o4755, "usr/bin/mount": 0o4755, "usr/bin/mount.cifs": 0o6755, "usr/bin/newgrp": 0o4755, "usr/bin/passwd": 0o4755,
    "usr/bin/pkexec": 0o4755, "usr/bin/su": 0o4755, "usr/bin/sudo": 0o4755, "usr/bin/umount": 0o4755,
    "usr/bin/unix_chkpwd": 0o6755, "usr/bin/wall": 0o2755, "usr/bin/write": 0o2755,
    "usr/lib/dbus-daemon-launch-helper": 0o4110, "usr/lib/utempter/utempter": 0o2755,
}
# Regular files belong to root, and to one of these groups where a package says so (the shadow
# database, the login records, the terminal writers, the system bus's helper). The login user owns only its own home.
FILE_GROUPS = ("shadow", "utmp", "tty", "dbus")
# The one group a file may be writable by besides its owner: the login records.
WRITABLE_GROUP = "utmp"
LOGIN_USER = "deck"
OLD_LOGIN_USER = "uml"
HOME_PATHS = (f"home/{LOGIN_USER}", f"usr/share/uml-steam/home-skel/{LOGIN_USER}")
HOME_UID = HOME_GID = 1000
# Directories may also belong to the system account of the package that owns them (below this id).
SYSTEM_IDS = 1000
# Programs and libraries are accounted for everywhere; any file at all, in these directories.
PROGRAM_DIRECTORIES = ("usr/bin", "usr/sbin", "usr/games", "usr/libexec", "usr/local", "opt", "srv",
                       "usr/share/uml-steam", "usr/share/uml-vulkan")
# What the build puts in the tree that no package, the overlay or the Vulkan runtime's record names.
BUILD_OUTPUTS = (
    *(path for path, _, _ in licences.LOCAL_COMPONENTS.values() if path is not None),
    # The battery service and the text service are compiled from this repository under the licence of
    # the producer's own image files, so their inventory row covers them.
    "usr/local/libexec/kernarium-battery",
    "usr/local/libexec/kernarium-text",
    "usr/share/uml-steam/data-layout",
    *(f"{HOME_PATHS[1]}/{file}" for file in (".bash_logout", ".bash_profile", ".bashrc")),
    licences.RUNTIME,
    licences.RUNTIME_I386,
)


def entry_ids(status: os.stat_result, relative: str) -> tuple[int, int]:
    """The owner and group of an image entry. A place the tests substitute: they cannot chown."""
    return status.st_uid, status.st_gid


def entry_mode(status: os.stat_result, relative: str) -> int:
    """The type and permission bits of an image entry. The other place the tests substitute: a folder
    that is `nosuid`, or a sandbox, drops the setuid and setgid bits a test sets."""
    return status.st_mode


def walk_elf(root: Path) -> dict[str, str]:
    observed = {}
    for directory, _, names in os.walk(root, followlinks=False):
        for name in names:
            path = Path(directory) / name
            if not stat.S_ISREG(path.lstat().st_mode):
                continue
            relative = path.relative_to(root).as_posix()
            if "\n" in relative or "\t" in relative:
                raise RuntimeError(f"binary path is not TSV-safe: {relative!r}")
            with path.open("rb") as stream:
                header = stream.read(20)
            if not header.startswith(b"\x7fELF"):
                continue
            if len(header) != 20:
                raise RuntimeError(f"invalid ELF payload: {relative}")
            machine = int.from_bytes(header[18:20], "little")
            if (machine == ELF_BPF and relative.startswith(BPF_OBJECT_DIRECTORY)
                    and header[4] == ELF_CLASS64 and header[5] == ELF_LITTLE_ENDIAN):
                continue
            if machine == 183:
                raise RuntimeError(f"unexpected foreign ELF payload: {relative}")
            if machine == 3 and header[4] == ELF_CLASS32 and header[5] == ELF_LITTLE_ENDIAN:
                if not relative.startswith(f"{LIB32}/"):
                    raise RuntimeError(f"a 32-bit ELF outside /{LIB32}: {relative}")
                observed[relative] = ELF_MACHINES[machine]
                continue
            # A 32-bit class with the x86-64 machine is the x32 ABI, which the guest has no libraries for.
            if machine != 62 or header[4] != ELF_CLASS64 or header[5] != ELF_LITTLE_ENDIAN:
                raise RuntimeError(f"invalid ELF payload: {relative}")
            if relative.startswith(f"{LIB32}/"):
                raise RuntimeError(f"a 64-bit ELF below /{LIB32}: {relative}")
            observed[relative] = ELF_MACHINES[machine]
    return observed


def valve_files(root: Path) -> list[str]:
    """Every path whose name only Valve's client carries."""
    found = []
    for directory, directories, names in os.walk(root, followlinks=False):
        for name in (*directories, *names):
            relative = (Path(directory) / name).relative_to(root).as_posix()
            if name in VALVE_NAMES or relative == FORMER_INSTALLER_DIRECTORY:
                found.append(relative)
    return sorted(found)


def installer_copies(root: Path) -> list[str]:
    """Every file that is byte for byte the former installer, whatever its name."""
    found = []
    for directory, _, names in os.walk(root, followlinks=False):
        for name in names:
            path = Path(directory) / name
            relative = path.relative_to(root).as_posix()
            status = path.lstat()
            if (stat.S_ISREG(status.st_mode)
                    and status.st_size == FORMER_INSTALLER_SIZE
                    and lockfile.sha256_file(path) == FORMER_INSTALLER_SHA256):
                found.append(relative)
    return sorted(found)


def check_overlay(root: Path) -> None:
    """The tracked overlay is in the image byte for byte, as regular files of the tracked mode owned by root."""
    for path in sorted(OVERLAY.rglob("*")):
        relative = path.relative_to(OVERLAY).as_posix()
        if path.is_dir() and not path.is_symlink():
            continue
        status = (root / relative).lstat() if os.path.lexists(root / relative) else None
        if path.is_symlink():
            if status is None or not stat.S_ISLNK(status.st_mode) or os.readlink(root / relative) != os.readlink(path):
                raise RuntimeError(f"the image's {relative} is not the overlay's link")
            continue
        if status is None or not stat.S_ISREG(status.st_mode):
            raise RuntimeError(f"the image lacks the overlay's regular file {relative}")
        if (root / relative).read_bytes() != path.read_bytes():
            raise RuntimeError(f"the image's {relative} is not the tracked overlay file")
        mode = 0o755 if path.stat().st_mode & 0o111 else 0o644
        if stat.S_IMODE(status.st_mode) != mode or entry_ids(status, relative) != (0, 0):
            raise RuntimeError(f"the image's {relative} does not have the overlay's mode and owner")


def parse_settings(text: str) -> dict[tuple[str, str], str]:
    """The last value of each `Key=Value` of each `[Section]` of a systemd or NetworkManager file.

    A comment is a line that starts with `#` or `;`, so a commented setting is no setting.
    """
    values: dict[tuple[str, str], str] = {}
    section = None
    for line in text.splitlines():
        line = line.strip()
        if not line or line[0] in "#;":
            continue
        if line.startswith("[") and line.endswith("]"):
            section = line[1:-1]
        elif section is not None and "=" in line:
            key, _, value = line.partition("=")
            values[(section, key.strip())] = value.strip()
    return values


def read_settings(root: Path, relative: str) -> dict[tuple[str, str], str]:
    path = root / relative
    if path.is_symlink() or not path.is_file():
        raise RuntimeError(f"the image's /{relative} is not a regular file")
    return parse_settings(path.read_text(encoding="utf-8", errors="replace"))


def effective_settings(root: Path, mains: tuple[str, ...], dropins: tuple[str, ...]) -> dict[tuple[str, str], str]:
    """What the service reads: the first main file there is, then the drop-ins by name, a later one over an earlier.

    A drop-in of a directory named later masks one of the same name in an earlier directory, and a link to
    /dev/null removes it. An empty value is the value, and is none of the ones the checks ask for.
    """
    values: dict[tuple[str, str], str] = {}
    for main in mains:
        if os.path.lexists(root / main):
            values.update(read_settings(root, main))
            break
    chosen: dict[str, str] = {}
    for directory in dropins:
        folder = root / directory
        if folder.is_dir() and not folder.is_symlink():
            for entry in sorted(folder.glob("*.conf")):
                if entry.is_symlink() and os.readlink(entry) == "/dev/null":
                    chosen.pop(entry.name, None)
                else:
                    chosen[entry.name] = f"{directory}/{entry.name}"
    for name in sorted(chosen):
        values.update(read_settings(root, chosen[name]))
    return values


def unit_files(root: Path, unit: str) -> list[Path]:
    return [root / directory / unit for directory in ("etc/systemd/system", "usr/lib/systemd/system")]


def enabled_through(root: Path, unit: str) -> list[str]:
    """The `*.wants` links of `unit` that lead to its unit file in the image; a link that does not is an error."""
    found = []
    for link in sorted((root / "etc/systemd/system").glob(f"*.wants/{unit}")):
        target = os.readlink(link) if link.is_symlink() else None
        if target is None:
            raise RuntimeError(f"the image's enabling of {unit} through {link.parent.name} is not a link")
        resolved = Path(os.path.normpath(root / target.lstrip("/") if target.startswith("/") else link.parent / target))
        try:
            resolved.relative_to(root)
        except ValueError:
            raise RuntimeError(f"the image's link {link.name} in {link.parent.name} leaves the image") from None
        if resolved.name != unit or resolved not in [Path(os.path.normpath(path)) for path in unit_files(root, unit)]:
            raise RuntimeError(f"the image's link {link.name} in {link.parent.name} does not lead to a unit file")
        if resolved.is_symlink() or not resolved.is_file():
            raise RuntimeError(f"the image's link {link.name} in {link.parent.name} leads to no unit file")
        found.append(link.parent.name)
    return found


def check_system_settings(root: Path) -> None:
    """What Steam's first-start pages and the system settings under them rely on is there."""
    for name, target in (("etc/localtime", "/run/kernarium/localtime"), ("etc/locale.conf", "/run/kernarium/locale.conf")):
        link = root / name
        if not link.is_symlink() or os.readlink(link) != target:
            raise RuntimeError(f"the image's /{name} must be the link to {target}")
    # The client takes an image with this file for a factory image and never counts its first-start pages done.
    if os.path.lexists(root / "etc/steamos-oobe-image"):
        raise RuntimeError("the image must not carry /etc/steamos-oobe-image")
    wanted = sorted(f"{locale} UTF-8" for locale in kernarium_system.LOCALES)
    generated = sorted((root / "etc/locale.gen").read_text().split("\n")[:-1])
    if generated != wanted:
        raise RuntimeError("the image does not generate exactly the locales of the languages Steam offers")
    check_locales(root)
    check_zones(root)
    # One network service: the client's Network page reads NetworkManager.
    if list((root / "etc/systemd/system").glob("*.wants/systemd-networkd.service")):
        raise RuntimeError("the image must run NetworkManager, not systemd-networkd")
    connection = root / "etc/NetworkManager/system-connections/wired.nmconnection"
    if not connection.is_file() or connection.is_symlink() or stat.S_IMODE(connection.lstat().st_mode) != 0o600:
        raise RuntimeError("the image lacks its wired connection profile, a regular file of mode 0600")
    profile = read_settings(root, "etc/NetworkManager/system-connections/wired.nmconnection")
    for key, value in ((("connection", "id"), "Wired"), (("connection", "type"), "ethernet"),
                       (("connection", "autoconnect"), "true"), (("ipv4", "method"), "auto")):
        if profile.get(key) != value:
            raise RuntimeError(f"the image's wired profile does not set {key[0]} {key[1]} to {value}")
    if not profile.get(("connection", "uuid")):
        raise RuntimeError("the image's wired profile has no uuid")
    network = effective_settings(
        root, ("etc/NetworkManager/NetworkManager.conf",),
        ("usr/lib/NetworkManager/conf.d", "etc/NetworkManager/conf.d"),
    )
    for key, value in ((("main", "dns"), "systemd-resolved"), (("main", "no-auto-default"), "*")):
        if network.get(key) != value:
            raise RuntimeError(f"NetworkManager's effective {key[0]} {key[1]} is not {value}")
    sleeping = effective_settings(
        root, ("etc/systemd/sleep.conf", "usr/lib/systemd/sleep.conf"),
        ("usr/lib/systemd/sleep.conf.d", "etc/systemd/sleep.conf.d"),
    )
    for key in ("AllowSuspend", "AllowHibernation", "AllowSuspendThenHibernate", "AllowHybridSleep"):
        if sleeping.get(("Sleep", key)) != "no":
            raise RuntimeError("the image must not suspend")
    # The power key keeps logind's own answer; the keys that would sleep, and the lid, do nothing.
    logind = effective_settings(
        root, ("etc/systemd/logind.conf", "usr/lib/systemd/logind.conf"),
        ("usr/lib/systemd/logind.conf.d", "etc/systemd/logind.conf.d"),
    )
    for key in ("HandleSuspendKey", "HandleHibernateKey", "HandleLidSwitch"):
        if logind.get(("Login", key)) != "ignore":
            raise RuntimeError(f"logind's effective {key} is not ignore")
    if logind.get(("Login", "HandlePowerKey"), "poweroff") != "poweroff":
        raise RuntimeError("logind's power key must power off")


def check_desktop(root: Path) -> None:
    """The Plasma desktop is there, and no unit starts it or a display manager with the system.

    Its settings are overlay files, which the overlay check holds to the tracked bytes.
    """
    for relative in DESKTOP_REJECTED:
        if os.path.lexists(root / relative):
            raise RuntimeError(f"the image must not carry {relative}")
    for relative in DESKTOP_REQUIRED:
        # A library name is a link to its versioned file; the link must end at a file of the image.
        resolved = (root / relative).resolve()
        if not resolved.is_relative_to(root.resolve()) or not resolved.is_file():
            raise RuntimeError(f"the desktop is incomplete: /{relative} is missing")
        if relative in DESKTOP_PROGRAMS and not resolved.stat().st_mode & 0o111:
            raise RuntimeError(f"the desktop is incomplete: /{relative} is not executable")
    check_flathub_remote(root)
    for directory in ("etc/systemd/system", "usr/lib/systemd/system", "usr/lib/systemd/user", "etc/systemd/user"):
        for link in (root / directory).glob("*.wants/*"):
            if DESKTOP_NEVER_ENABLED.match(link.name):
                raise RuntimeError(f"the image enables a unit that starts the desktop or its services: {link.relative_to(root)}")


def check_flathub_remote(root: Path) -> None:
    """The remote Flatpak installs from is Flathub's: the file is Flatpak's own, and names Flathub's address and key."""
    path = root / FLATHUB_REMOTE
    if path.is_symlink() or not path.is_file():
        raise RuntimeError(f"the image has no definition of the Flathub remote: /{FLATHUB_REMOTE}")
    if FLATHUB_REMOTE not in packaged_paths(root):
        raise RuntimeError(f"the Flathub remote is not a file of a package: /{FLATHUB_REMOTE}")
    settings = parse_settings(path.read_text())
    if settings.get(("Flatpak Repo", "Url")) != FLATHUB_URL:
        raise RuntimeError(f"the Flathub remote does not name {FLATHUB_URL}")
    try:
        key = base64.b64decode(settings.get(("Flatpak Repo", "GPGKey"), ""), validate=True)
    except ValueError:
        key = b""
    if hashlib.sha256(key).hexdigest() != FLATHUB_KEY_SHA256:
        raise RuntimeError("the Flathub remote does not carry the key Flathub signs with")


# --- the character map of a font file: which characters it has a glyph for
def read_sfnt(data, offset: int, form: str) -> int:
    try:
        return struct.unpack_from(form, data, offset)[0]
    except struct.error as error:
        raise ValueError("the font file is cut short") from error


def cmap_glyph(data, subtable: int, codepoint: int) -> int:
    """The glyph a cmap subtable gives a character, 0 when it has none or is a format that is not read."""
    form = read_sfnt(data, subtable, ">H")
    if form == 0:
        return data[subtable + 6 + codepoint] if codepoint < 256 else 0
    if form == 4:
        if codepoint > 0xFFFF:
            return 0
        width = read_sfnt(data, subtable + 6, ">H")
        ends, starts = subtable + 14, subtable + 16 + width
        deltas, offsets = starts + width, starts + 2 * width
        for segment in range(width // 2):
            if codepoint > read_sfnt(data, ends + 2 * segment, ">H"):
                continue
            start = read_sfnt(data, starts + 2 * segment, ">H")
            if codepoint < start:
                return 0
            delta = read_sfnt(data, deltas + 2 * segment, ">h")
            shift = read_sfnt(data, offsets + 2 * segment, ">H")
            if shift == 0:
                return (codepoint + delta) & 0xFFFF
            glyph = read_sfnt(data, offsets + 2 * segment + shift + 2 * (codepoint - start), ">H")
            return (glyph + delta) & 0xFFFF if glyph else 0
        return 0
    if form == 6:
        first, count = read_sfnt(data, subtable + 6, ">H"), read_sfnt(data, subtable + 8, ">H")
        return read_sfnt(data, subtable + 10 + 2 * (codepoint - first), ">H") if first <= codepoint < first + count else 0
    if form in (12, 13):
        low, high = 0, read_sfnt(data, subtable + 12, ">I")
        while low < high:
            middle = (low + high) // 2
            start, end, glyph = struct.unpack_from(">III", data, subtable + 16 + 12 * middle)
            if codepoint < start:
                high = middle
            elif codepoint > end:
                low = middle + 1
            else:
                return glyph + (codepoint - start if form == 12 else 0)
        return 0
    return 0


def cmap_subtables(data, face: int) -> list[int]:
    """The offsets of the Unicode subtables of the cmap of the font that starts at `face`."""
    table = None
    for index in range(read_sfnt(data, face + 4, ">H")):
        record = face + 12 + 16 * index
        if data[record:record + 4] == b"cmap":
            table = read_sfnt(data, record + 8, ">I")
    if table is None:
        raise ValueError("the font has no character map")
    found = []
    for index in range(read_sfnt(data, table + 2, ">H")):
        platform, encoding, offset = struct.unpack_from(">HHI", data, table + 4 + 8 * index)
        if platform == 0 or (platform == 3 and encoding in (1, 10)):
            found.append(table + offset)
    return found


def font_lacks(path: Path, text: str) -> list[str]:
    """The characters of `text` that no font of the file has a glyph for; ValueError for a file that is not a font."""
    with path.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
        if data[:4] == b"ttcf":
            faces = [read_sfnt(data, 12 + 4 * index, ">I") for index in range(min(read_sfnt(data, 8, ">I"), 64))]
        elif data[:4] in (b"\x00\x01\x00\x00", b"OTTO", b"true"):
            faces = [0]
        else:
            raise ValueError("the file is not a font")
        subtables = []
        problem = None
        for face in faces:
            try:
                subtables.extend(cmap_subtables(data, face))
            except (ValueError, struct.error) as error:
                problem = error
        if not subtables:
            raise ValueError(str(problem or "the font has no Unicode character map"))
        lacking = []
        for character in text:
            if character.isspace():
                continue
            try:
                has = any(cmap_glyph(data, subtable, ord(character)) for subtable in subtables)
            except (ValueError, IndexError, struct.error):
                has = False
            if not has:
                lacking.append(character)
        return lacking


def check_fonts(root: Path) -> None:
    """Every script of the languages Steam offers, and emoji, has a font file that has its characters."""
    resolved_root = root.resolve()
    for script, relative, text in FONTS_REQUIRED:
        resolved = (root / relative).resolve()
        if not resolved.is_relative_to(resolved_root) or not resolved.is_file() or resolved.stat().st_size == 0:
            raise RuntimeError(f"the image has no font for {script}: /{relative}")
        try:
            lacking = font_lacks(resolved, text)
        except (OSError, ValueError) as error:
            raise RuntimeError(f"the image has no font for {script}: /{relative} is not readable ({error})") from error
        if lacking:
            names = " ".join(f"U+{ord(character):04X}" for character in lacking)
            raise RuntimeError(f"the image has no font for {script}: /{relative} has no glyph for {names}")


def check_locales(root: Path) -> None:
    """Every locale of the languages Steam offers is compiled in the image, not only named in locale.gen."""
    archive = root / "usr/lib/locale/locale-archive"
    names = None
    if archive.is_file() and not archive.is_symlink():
        names = archive.read_bytes()
    for locale in sorted(kernarium_system.LOCALES):
        compiled = locale.replace("UTF-8", "utf8")
        folder = root / "usr/lib/locale" / compiled
        if not ((names is not None and compiled.encode() + b"\0" in names)
                or (folder.is_dir() and not folder.is_symlink() and (folder / "LC_CTYPE").is_file())):
            raise RuntimeError(f"the image has no compiled locale {locale}")


def check_zones(root: Path) -> None:
    """The time zone database has every zone the client's page can name, as data the system accepts."""
    zoneinfo = root / "usr/share/zoneinfo"
    index = zoneinfo / "tzdata.zi"
    if index.is_symlink() or not index.is_file():
        raise RuntimeError("the image lacks the time zone index")
    zones = [fields[1] for fields in (line.split() for line in index.read_text().splitlines())
             if len(fields) > 1 and fields[0] == "Z"]
    if not zones:
        raise RuntimeError("the image's time zone index names no zone")
    for zone in (*zones, kernarium_system.DEFAULT_ZONE):
        if kernarium_system.zone_file(zone, zoneinfo) is None:
            raise RuntimeError(f"the image has no time zone data for {zone}")


def check_layer_settings(root: Path) -> None:
    """Each layer that the image's Vulkan Loader settings turn off is named by its manifest in the image,
    and no entry of the settings leaves it on.

    The loader matches a layer by its name: one that a package has renamed is loaded again, and nothing
    says so. It also passes over a manifest without a file format version, a layer whose type is not
    GLOBAL or INSTANCE and one of the other word size, so such a manifest names nothing.
    """
    settings = json.loads((root / VULKAN_LOADER_SETTINGS).read_text())
    # An entry may set only the logging and list no layer.
    listed = [layer for entry in settings["settings_array"] for layer in entry.get("layers", ())]
    turned_off = [layer for layer in listed if layer.get("control") == "off"]
    if not turned_off:
        raise RuntimeError("the image's Vulkan Loader settings turn no layer off")
    names_off = [layer.get("name") for layer in turned_off]
    for layer in listed:
        if layer.get("control") in ("on", "auto") and layer.get("name") in names_off:
            raise RuntimeError(f"the image's Vulkan Loader settings also leave on a layer they turn off: "
                               f"{layer['name']}")
    for layer in turned_off:
        path = layer.get("path")
        if not isinstance(path, str) or not path.startswith("/"):
            raise RuntimeError("the image's Vulkan Loader settings give no absolute manifest path for a layer "
                               f"they turn off: {layer.get('name')}")
        relative = path.lstrip("/")
        missing = f"the image has no manifest of a layer its settings turn off: /{relative}"
        try:
            # Links are followed as the guest follows them, inside the image.
            manifest = licences.confined(root, relative, relative)
        except ValueError as error:
            raise RuntimeError(missing) from error
        if not manifest.is_file():
            raise RuntimeError(missing)
        try:
            content = json.loads(manifest.read_text())
            # Anything but text is a TypeError here.
            if not re.fullmatch(r"1\.[0-9]+\.[0-9]+", content["file_format_version"]):
                raise ValueError("not a file format version 1")
            # The loader reads "layer" only when there is no "layers" at all.
            entries = content["layers"] if "layers" in content else [content["layer"]]
            names = [item["name"] for item in entries
                     if item.get("type") in ("GLOBAL", "INSTANCE") and item.get("library_arch", "64") == "64"]
        except (ValueError, KeyError, TypeError, AttributeError) as error:
            raise RuntimeError(f"the image's /{relative} is not a layer manifest") from error
        if layer["name"] not in names:
            raise RuntimeError(f"the image's /{relative} does not name the layer {layer['name']}, "
                               "which the Vulkan Loader settings turn off")


def check_contract(root: Path) -> None:
    """What the image's init, session and shutdown rely on is there."""
    check_overlay(root)
    check_layer_settings(root)
    check_system_settings(root)
    repository = HERE.parents[2]
    for relative, label in ((licences.RELAY_NOTICE, "controller relay's Apache-2.0"),
                            (licences.IMAGE_NOTICE, "producer's GPL")):
        notice = root / relative
        source = licences.LOCAL_NOTICE_SOURCES[relative]
        if notice.is_symlink() or not notice.is_file() or notice.read_bytes() != (repository / source).read_bytes():
            raise RuntimeError(f"the image lacks the {label} notice")
    check_login(root)
    check_relay(root)
    check_battery(root)
    check_text(root)
    progress = "kernarium-steam-progress.path"
    unit_dir = "/etc/systemd/system"
    wants = f"{unit_dir}/paths.target.wants"
    link = root / wants.lstrip("/") / progress
    if (link.parent.is_symlink() or not link.is_symlink()
            or os.readlink(link) not in (f"{unit_dir}/{progress}", f"../{progress}")
            or "paths.target.wants" not in enabled_through(root, progress)):
        raise RuntimeError(f"the image must enable {progress} through paths.target with its tracked unit")
    for line in (HERE / "enabled-units.txt").read_text().splitlines():
        if line.strip() and not line.startswith("#"):
            if not enabled_through(root, line.strip()):
                raise RuntimeError(f"the image does not enable {line.strip()}")
    layout = (root / "usr/share/uml-steam/data-layout").read_text().strip()
    policy = json.loads((HERE / "metadata/disk-policy.json").read_text())
    if layout != str(policy["data_layout"]):
        raise RuntimeError("the image's data layout is not the disk policy's")
    storage = (root / "usr/local/libexec/kernarium-storage.py").read_text()
    if f"DATA_LAYOUT = {layout}\n" not in storage:
        raise RuntimeError("the storage stage does not manage the image's data layout")
    for constant, key in (("SUPPORTED_MIN_LAYOUT", "supported_min_layout"),
                          ("CURRENT_BREAKING_LAYOUT", "current_breaking_layout"),
                          ("CURRENT_REVISION", "current_revision")):
        if f"\n{constant} = {policy[key]}\n" not in storage:
            raise RuntimeError(f"the storage stage's {constant} is not the disk policy's {key}")
    if policy.get("grows_filesystem") is not True:
        raise RuntimeError("the disk policy does not advertise ext4 growth")
    if os.path.lexists(root / "usr/share/uml-steam/seed") or os.path.lexists(root / "usr/share/uml-steam/home-mode"):
        raise RuntimeError("the image still carries the seed's mount point or home mode")
    for name in USER_VAR:
        if not (root / "var" / name).is_dir():
            raise RuntimeError(f"the data disk's /var/{name} has no mount point in the image")
    if not (root / HOME_PATHS[1] / ".steam/steam").is_symlink():
        raise RuntimeError("the home skeleton lacks Steam's links")
    # useradd copies /etc/skel into the new home, and exits 0 when it copies none of it.
    skeleton = root / "etc/skel"
    if skeleton.is_symlink() or not skeleton.is_dir():
        raise RuntimeError("the image has no /etc/skel")
    for name in sorted(path.name for path in skeleton.iterdir()):
        original, copy = skeleton / name, root / HOME_PATHS[1] / name
        if (original.is_symlink() or copy.is_symlink() or not copy.is_file()
                or copy.read_bytes() != original.read_bytes()):
            raise RuntimeError(f"the home skeleton's {name} is not /etc/skel's")
    if (root / "var/lib/pacman").is_symlink() or not (root / "var/lib/pacman/local").is_dir():
        raise RuntimeError("the package database must stay in the image's own /var")
    if os.path.lexists(root / "var/lib/dpkg"):
        raise RuntimeError("the image carries a Debian package database")
    release = (root / "etc/os-release").read_text(encoding="utf-8", errors="replace").splitlines()
    if "ID=arch" not in release:
        raise RuntimeError("the image is not Arch Linux")


def check_login(root: Path) -> None:
    users = [line.split(":") for line in (root / "etc/passwd").read_text().splitlines()]
    accounts = [fields for fields in users if len(fields) == 7 and fields[2] == str(HOME_UID)]
    if (len(accounts) != 1 or accounts[0][0] != LOGIN_USER or accounts[0][3] != str(HOME_GID)
            or accounts[0][5] != f"/{HOME_PATHS[0]}" or any(fields[0] == OLD_LOGIN_USER for fields in users)):
        raise RuntimeError("the image has an unexpected login user or home")
    for relative in HOME_PATHS:
        home = root / relative
        if home.is_symlink() or not home.is_dir() or os.path.lexists(home.with_name(OLD_LOGIN_USER)):
            raise RuntimeError("the image has an unexpected login home")


def check_battery(root: Path) -> None:
    units = root / "etc/systemd/system"
    if any(units.glob("*.wants/upower.service")) or any(units.glob("*.requires/upower.service")):
        raise RuntimeError("the battery service must be started by its socket or the bus")
    if "sockets.target.wants" not in enabled_through(root, "kernarium-battery.socket"):
        raise RuntimeError("the battery service must be listening from sockets.target")
    users = [line.split(":") for line in (root / "etc/passwd").read_text().splitlines()]
    groups = [line.split(":") for line in (root / "etc/group").read_text().splitlines()]
    service = [fields for fields in users if len(fields) == 7 and fields[0] == "kernarium-battery"]
    own = [fields[2] for fields in groups if len(fields) == 4 and fields[0] == "kernarium-battery"]
    if (len(service) != 1 or not service[0][2].isdecimal() or not 0 < int(service[0][2]) < SYSTEM_IDS
            or own != [service[0][3]] or sum(len(fields) >= 3 and fields[2] == service[0][2]
                                              for fields in users) != 1):
        raise RuntimeError("the battery service needs a dedicated unprivileged user and group")
    binary = root / "usr/local/libexec/kernarium-battery"
    if not binary.is_file() or not binary.stat().st_mode & stat.S_IXOTH or any(
            not directory.stat().st_mode & stat.S_IXOTH
            for directory in (binary.parent, binary.parent.parent, root / "usr")):
        raise RuntimeError("the battery service must be executable by its service user")


def check_text(root: Path) -> None:
    units = root / "etc/systemd/system"
    if any(units.glob("*.wants/kernarium-text.service")) or any(units.glob("*.requires/kernarium-text.service")):
        raise RuntimeError("the text service must be started by its socket")
    if "sockets.target.wants" not in enabled_through(root, "kernarium-text.socket"):
        raise RuntimeError("the text service must be listening from sockets.target")
    binary = root / "usr/local/libexec/kernarium-text"
    if not binary.is_file() or not binary.stat().st_mode & stat.S_IXOTH or any(
            not directory.stat().st_mode & stat.S_IXOTH
            for directory in (binary.parent, binary.parent.parent, root / "usr")):
        raise RuntimeError("the text service must be executable by its service user")
    # KWin gives the fake input to the program a .desktop file names, so this one must name the binary.
    entry = root / "usr/share/applications/kernarium-text.desktop"
    lines = entry.read_text().splitlines() if entry.is_file() else []
    if ("Exec=/usr/local/libexec/kernarium-text" not in lines
            or "X-KDE-Wayland-Interfaces=org_kde_kwin_fake_input" not in lines):
        raise RuntimeError("KWin must offer its fake input to the text service")


def check_relay(root: Path) -> None:
    units = root / "etc/systemd/system"
    if any(units.glob("*.wants/kernarium-gamepad.service")) or any(units.glob("*.requires/kernarium-gamepad.service")):
        raise RuntimeError("the controller relay must be activated by udev")
    groups = [line.split(":") for line in (root / "etc/group").read_text().splitlines()]
    users = [line.split(":") for line in (root / "etc/passwd").read_text().splitlines()]
    gids = [fields[2] for fields in groups if len(fields) == 4 and fields[0] == "uhid"]
    relay = [fields for fields in users if len(fields) == 7 and fields[0] == "kernarium-gamepad"]
    if (len(gids) != 1 or not gids[0].isdecimal() or not 0 < int(gids[0]) < SYSTEM_IDS):
        raise RuntimeError("the controller relay needs a dedicated uhid group")
    if (len(relay) != 1 or not relay[0][2].isdecimal() or not 0 < int(relay[0][2]) < SYSTEM_IDS
            or relay[0][3] != gids[0] or sum(len(fields) >= 3 and fields[2] == relay[0][2]
                                             for fields in users) != 1):
        raise RuntimeError("the controller relay needs a dedicated unprivileged user in uhid")
    binary = root / "usr/local/libexec/kernarium-gamepad"
    if not binary.is_file() or not binary.stat().st_mode & stat.S_IXOTH or any(
            not directory.stat().st_mode & stat.S_IXOTH
            for directory in (binary.parent, binary.parent.parent, root / "usr")):
        raise RuntimeError("the controller relay must be executable by its service user")


def resolver(root: Path):
    """A function that resolves the parent directories of a path below `root` through the image's own links."""
    links: dict[tuple[str, ...], tuple[bool, list[str]] | None] = {}

    def link(directory: tuple[str, ...]) -> tuple[bool, list[str]] | None:
        """(absolute, components) of the link at `directory` in the image, or None for a real directory."""
        if directory not in links:
            path = root.joinpath(*directory)
            target = os.readlink(path) if path.is_symlink() else None
            links[directory] = None if target is None else (
                target.startswith("/"), [part for part in target.split("/") if part and part != "."])
        return links[directory]

    def resolve(listed: str) -> str | None:
        pending = [part for part in listed.split("/") if part and part != "."]
        if not pending:
            return None
        leaf = pending.pop()
        done: list[str] = []
        hops = 0
        while pending:
            part = pending.pop(0)
            if part == "..":
                if done:
                    done.pop()
                continue
            target = link((*done, part))
            if target is None:
                done.append(part)
                continue
            hops += 1
            if hops > 40:
                return None
            absolute, components = target
            if absolute:
                done = []
            pending = [*components, *pending]
        return "/".join([*done, leaf])

    return resolve


def packaged_paths(root: Path) -> set[str]:
    """Every path the installed packages list, with each parent directory resolved through the image's own links."""
    resolve = resolver(root)
    paths: set[str] = set()
    try:
        packages = licences.installed_database(root)
    except ValueError as error:
        raise RuntimeError(str(error)) from error
    for package in packages:
        for line in package.files:
            resolved = resolve(line)
            if resolved:
                paths.add(resolved)
    return paths


def required_lib32(path: Path | None = None) -> list[str]:
    """The names below /usr/lib32 that the image must carry (metadata/required-lib32.txt); a `*` stands for a
    version."""
    lines = (line.strip() for line in (path or REQUIRED32).read_text(encoding="utf-8").splitlines())
    return [line for line in lines if line and not line.startswith("#")]


def leads_to(root: Path, relative: str) -> str:
    """The path below `root` that `relative` leads to, its links followed inside the image; "" when the
    system would resolve it to nothing."""
    try:
        return licences.confined(root, relative, relative).relative_to(root).as_posix()
    except licences.LeadsNowhere:
        return ""


def check_lib32(root: Path, observed: dict[str, str], recorded: dict) -> None:
    """What the 32-bit files of `observed` need beyond their headers: each is a lib32- package's or the i386
    runtime's (`recorded`), and finds below /usr/lib32 every library it names; the image has the libraries it
    must have; and the loader a 32-bit program names leads to one below /usr/lib32."""
    i386 = sorted(relative for relative, machine in observed.items() if machine == ELF_MACHINES[3])
    owned = {entry for package in licences.installed_database(root) if package.name.startswith("lib32-")
             for entry in package.files}
    owned |= {record["path"].lstrip("/") for record in recorded["installed_files"]}
    if strays := [relative for relative in i386 if relative not in owned]:
        raise RuntimeError(f"32-bit files that neither a lib32- package nor the i386 runtime names: {strays[:5]}")
    for relative in i386:
        try:
            wanted, search = omitted.dynamic(root / relative, ELF_CLASS32)
        except ValueError as error:
            raise RuntimeError(f"{relative}: {error}") from error
        origin = "/" + relative.rsplit("/", 1)[0]
        directories = [entry.replace("${ORIGIN}", origin).replace("$ORIGIN", origin).replace("$LIB", "lib32")
                       for entry in search]
        directories = [entry for entry in directories if entry.startswith("/")] + [f"/{LIB32}"]
        for name in wanted:
            candidates = [name] if "/" in name else [f"{directory}/{name}" for directory in directories]
            if not any(observed.get(leads_to(root, candidate)) == ELF_MACHINES[3] for candidate in candidates):
                raise RuntimeError(f"{relative} needs {name}, which /{LIB32} lacks")
    for pattern in required_lib32():
        matches = [path.relative_to(root).as_posix() for path in (root / LIB32).glob(pattern)]
        if not any(observed.get(leads_to(root, match)) == ELF_MACHINES[3] for match in matches):
            raise RuntimeError(f"a required 32-bit library is absent or foreign: /{LIB32}/{pattern}")
    loader = leads_to(root, f"{LIB32}/ld-linux.so.2")
    if (not (root / LOADER32).is_symlink() or leads_to(root, LOADER32) != loader
            or observed.get(loader) != ELF_MACHINES[3]):
        raise RuntimeError(f"/{LOADER32} must be a link to the 32-bit loader /{LIB32}/ld-linux.so.2")


def check_runtime(root: Path, relative: str, architecture: str) -> dict:
    """The record of the installed runtime of `architecture`, whose files and links are as it says and which is
    built from the pinned sources."""
    graphics = root / relative
    if not graphics.is_file():
        raise RuntimeError(f"the guest graphics runtime is not installed: /{relative}")
    recorded = json.loads(graphics.read_text())
    for record in recorded["installed_files"]:
        path = root / record["path"].lstrip("/")
        with path.open("rb") as stream:
            digest = hashlib.file_digest(stream, "sha256").hexdigest()
        if path.is_symlink() or digest != record["sha256"]:
            raise RuntimeError(f"installed Vulkan runtime differs: {path}")
    for link, target in recorded["symlinks"].items():
        if os.readlink(root / link.lstrip("/")) != target:
            raise RuntimeError(f"installed Vulkan link differs: {link}")
    if recorded["architecture"]["debian"] != architecture:
        raise RuntimeError("installed Vulkan runtime is for another architecture")
    pins = lockfile.graphics_identity_errors(recorded)
    if pins:
        raise RuntimeError(f"the installed Vulkan runtime is not built from the pinned sources: {pins[:3]}")
    return recorded


def check_linker(root: Path) -> None:
    """The system's linker knows the 32-bit libraries: its configuration names /usr/lib32 and its cache lists them.
    A program that asks ldconfig where the host's libraries are, as Steam's runtime does, finds none without both."""
    configuration = (root / "etc/ld.so.conf", *sorted((root / "etc/ld.so.conf.d").glob("*.conf")))
    if not any(f"/{LIB32}" in path.read_text(encoding="utf-8").split()
               for path in configuration if path.is_file() and not path.is_symlink()):
        raise RuntimeError(f"the linker's configuration does not name /{LIB32}")
    cache = root / "etc/ld.so.cache"
    listed = cache.read_bytes() if cache.is_file() and not cache.is_symlink() else b""
    # The cache holds each path as a NUL-terminated string; the loader itself and versioned names are not asked for.
    if missing := [name for name in required_lib32()
                   if "*" not in name and not name.startswith("ld-") and f"/{LIB32}/{name}\0".encode() not in listed]:
        raise RuntimeError(f"the linker's cache does not list libraries below /{LIB32}: {missing}")


def check_package_files(root: Path, files: package_files.Files, records: list[dict]) -> None:
    """The tree holds the files of the pinned packages as they are (`files`): each of them, and no other that a
    package's database entry names or that lies below /usr/lib32. What the overlay, the Vulkan runtimes (`records`)
    and the installation (`BUILD_EDITS`) put in a package's place is theirs."""
    resolve = resolver(root)
    pinned = {resolve(path): entry for path, entry in files.items()}
    runtimes = {path.lstrip("/") for recorded in records
                for path in (*(record["path"] for record in recorded["installed_files"]), *recorded["symlinks"])}
    replaced = runtimes | set(BUILD_EDITS)
    replaced |= {path.relative_to(OVERLAY).as_posix() for path in OVERLAY.rglob("*") if not path.is_dir()}
    for relative, (kind, value) in sorted(pinned.items()):
        path = root / relative
        if not os.path.lexists(path):
            raise RuntimeError(f"a file of the pinned packages is missing: /{relative}")
        if relative in replaced:
            continue
        if kind == "link":
            same = path.is_symlink() and os.readlink(path) == value
        else:
            same = stat.S_ISREG(path.lstat().st_mode) and lockfile.sha256_file(path) == value
        if not same:
            raise RuntimeError(f"a file differs from its pinned package: /{relative}")
    accounted = set(pinned) | replaced

    def stray(relative: str) -> bool:
        path = root / relative
        return relative not in accounted and os.path.lexists(path) and not stat.S_ISDIR(path.lstat().st_mode)

    listed = {resolve(line) for package in licences.installed_database(root) for line in package.files}
    if strays := sorted(path for path in listed - {None} if stray(path)):
        raise RuntimeError(f"the package database names files the pinned packages do not carry: {strays[:5]}")
    below = [Path(directory, name).relative_to(root).as_posix()
             for directory, directories, names in os.walk(root / LIB32, followlinks=False)
             for name in (*names, *directories)]
    if strays := sorted(path for path in below if path not in LIB32_GENERATED and stray(path)):
        raise RuntimeError(f"files below /{LIB32} that neither the pinned packages nor the i386 runtime carry: "
                           f"{strays[:5]}")


def unaccounted_programs(root: Path, records: list[dict]) -> list[str]:
    """Regular files that are programs or libraries (ELF or executable, anywhere), or that sit in a program
    directory, and that no package, the tracked overlay, a Vulkan runtime's record or the build's own
    outputs names. Data the system generates (caches, catalogs, byte code) outside the program directories
    is not accounted for."""
    accounted = packaged_paths(root) | set(BUILD_OUTPUTS)
    accounted |= {path.relative_to(OVERLAY).as_posix() for path in OVERLAY.rglob("*") if not path.is_dir()}
    accounted |= {record["path"].lstrip("/") for recorded in records for record in recorded["installed_files"]}
    found = []
    for directory, _, names in os.walk(root, followlinks=False):
        for name in names:
            path = Path(directory) / name
            status = path.lstat()
            relative = path.relative_to(root).as_posix()
            if not stat.S_ISREG(status.st_mode) or relative in accounted:
                continue
            with path.open("rb") as stream:
                elf = stream.read(4) == b"\x7fELF"
            if elf or status.st_mode & 0o111 or any(
                    relative == prefix or relative.startswith(prefix + "/") for prefix in PROGRAM_DIRECTORIES):
                found.append(relative)
    return sorted(found)


def check_ownership(root: Path) -> None:
    """Privilege and ownership: setuid and setgid files are the listed ones, nothing is writable beyond its
    owner, and an entry belongs to root, the system account of the package that owns it, or the login user's home.

    The home is exempt from the ownership rule only: its type, privilege and write bits are checked
    like any other entry's, and the checks come first."""
    groups = {}
    for line in (root / "etc/group").read_text().splitlines():
        fields = line.split(":")
        if len(fields) >= 3 and fields[2].isdigit():
            groups[int(fields[2])] = fields[0]
    for directory, directories, names in os.walk(root, followlinks=False):
        for name in (*directories, *names):
            path = Path(directory) / name
            status = path.lstat()
            relative = path.relative_to(root).as_posix()
            uid, gid = entry_ids(status, relative)
            mode = entry_mode(status, relative)
            kind = stat.S_IFMT(mode)
            if kind == stat.S_IFREG:
                if mode & (stat.S_ISUID | stat.S_ISGID) and PRIVILEGED.get(relative) != stat.S_IMODE(mode):
                    raise RuntimeError(f"unexpected setuid or setgid file: {relative}")
                # Group-writable only for the group utmp, whoever owns the file; no file is writable by others.
                if mode & 0o002 or (mode & 0o020 and groups.get(gid) != WRITABLE_GROUP):
                    raise RuntimeError(f"file writable beyond its owner: {relative}")
            elif kind not in (stat.S_IFDIR, stat.S_IFLNK) and not relative.startswith("dev/"):
                raise RuntimeError(f"a special file outside /dev: {relative}")
            home = any(relative == prefix or relative.startswith(prefix + "/") for prefix in HOME_PATHS)
            if home and (uid, gid) == (HOME_UID, HOME_GID):
                continue
            if kind == stat.S_IFREG:
                if uid != 0 or (gid != 0 and groups.get(gid) not in FILE_GROUPS):
                    raise RuntimeError(f"unexpected owner of {relative}: {uid}:{gid}")
            elif kind == stat.S_IFDIR:
                if uid >= SYSTEM_IDS or gid >= SYSTEM_IDS:
                    raise RuntimeError(f"unexpected owner of directory {relative}: {uid}:{gid}")
            elif kind == stat.S_IFLNK:
                if (uid, gid) != (0, 0):
                    raise RuntimeError(f"unexpected owner of link {relative}: {uid}:{gid}")


def check_omitted(root: Path, elf_files: list[str]) -> None:
    """The tree holds nothing the image leaves out (metadata/omitted.tsv): none of its packages or files, and no
    ELF file that still needs a library of an omitted package."""
    try:
        omitted.check_tree(root, licences.installed_database(root), omitted.read(), elf_files)
    except ValueError as error:
        raise RuntimeError(str(error)) from error


def inventory(root: Path, files: package_files.Files) -> list[tuple[str, str, str]]:
    """Audit the system tree against the files of the pinned packages (`files`); return the rows of the binary
    inventory."""
    observed = walk_elf(root)
    entries = [(relative, "ELF", machine) for relative, machine in observed.items()]
    check_omitted(root, sorted(observed))
    leaked = valve_files(root)
    if leaked:
        raise RuntimeError(f"the system image holds files of Valve's: {leaked[:5]}")
    copies = installer_copies(root)
    if copies:
        raise RuntimeError(f"the former installer is in the image: {copies[:5]}")
    for relative in REQUIRED_ELF:
        if observed.get(relative) != "AMD64" or not (root / relative).stat().st_mode & 0o111:
            raise RuntimeError(f"required native Linux executable is absent or foreign: {relative}")
    for relative in REQUIRED_LIBRARIES:
        resolved = (root / relative).resolve()
        if not resolved.is_relative_to(root.resolve()) or observed.get(
                resolved.relative_to(root.resolve()).as_posix()) != "AMD64":
            raise RuntimeError(f"required native Linux library is absent or foreign: {relative}")
    check_contract(root)
    if (root / "opt").exists() and any((root / "opt").iterdir()):
        raise RuntimeError("the image bundles no compatibility tool")
    check_desktop(root)
    check_fonts(root)
    if not list((root / "usr/share/vulkan/icd.d").glob("*.json")):
        raise RuntimeError("Mesa Vulkan ICDs are absent")
    recorded = check_runtime(root, licences.RUNTIME, "amd64")
    if sorted(path.name for path in (root / "usr/share/vulkan/icd.d").glob("*.json")) != ["virtio_icd.json"]:
        raise RuntimeError("Venus image contains an alternate Vulkan ICD")
    second = check_runtime(root, licences.RUNTIME_I386, "i386")
    try:
        licences.require_shared_notices(licences.graphics_rows(recorded), licences.graphics_rows(second))
    except ValueError as error:
        raise RuntimeError(str(error)) from error
    check_lib32(root, observed, second)
    check_linker(root)
    check_package_files(root, files, [recorded, second])
    strays = unaccounted_programs(root, [recorded, second])
    if strays:
        raise RuntimeError(f"programs or libraries that no package, overlay file or build output accounts for: {strays[:5]}")
    check_ownership(root)
    return sorted(entries)


def write_receipt(path: Path, image: Path, expected_sha256: str, output: Path, binaries: int, extractor: str,
                  components: dict[str, dict[str, str]]) -> None:
    """Record that the audit read the tree extracted from exactly these image bytes.

    `expected_sha256` is the image's digest from before it was extracted; the image
    must still have it, so the file audited is the file the receipt names.
    """
    digest = lockfile.sha256_file(image)
    if digest != expected_sha256:
        raise RuntimeError("the sealed image changed while it was audited")
    receipt = {
        "schema": 2,
        "image": {"sha256": digest, "size": image.stat().st_size},
        "audit": {"script_sha256": lockfile.sha256_file(Path(__file__).resolve()),
                  "lock_sha256": lockfile.sha256_file(lockfile.LOCK)},
        "inventory": {"sha256": lockfile.sha256_file(output), "binaries": binaries},
        "direct_licences": components,
        "extractor": extractor,
    }
    path.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", required=True, type=Path, help="the system image's tree")
    parser.add_argument("--inputs", required=True, type=Path,
                        help="the prepared inputs, whose package files the tree's files are compared with")
    parser.add_argument("--packages", type=Path,
                        help="the package stage's output: the files of the packages it built stand in for Arch's")
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--sealed-image", type=Path,
                        help="the sealed image the tree was extracted from; with --sealed-image-sha256, "
                             "--extractor and --receipt, record that the audit read exactly that image")
    parser.add_argument("--sealed-image-sha256", help="the image's digest from before it was extracted")
    parser.add_argument("--extractor", help="what extracted the tree, for the receipt")
    parser.add_argument("--receipt", type=Path)
    args = parser.parse_args()
    receipt_options = (args.sealed_image, args.sealed_image_sha256, args.extractor, args.receipt)
    if any(receipt_options) and not all(receipt_options):
        parser.error("--sealed-image, --sealed-image-sha256, --extractor and --receipt go together")
    root = args.root.resolve(strict=True)
    ours = None
    if args.packages:
        import rebuilt_packages  # noqa: PLC0415 - only a build with a package stage asks for it

        _, ours = rebuilt_packages.verified(args.inputs, args.packages)
    entries = inventory(root, package_files.expected(args.inputs, ours))
    args.output.write_text("path\tformat\tarchitecture\n" + "".join("\t".join(row) + "\n" for row in entries))
    if args.receipt:
        write_receipt(args.receipt, args.sealed_image, args.sealed_image_sha256, args.output, len(entries),
                      args.extractor, licences.direct_records(licences.direct_rows(root)))
    print(f"Verified {len(entries)} Steam x86-64 binaries")


if __name__ == "__main__":
    main()
