#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The languages Andarium can start a new Android guest in, read from a release.

Android's framework lists every language it knows (`supported_locales`), and the Setup Wizard
offers the ones the platform has text for. Andarium passes a new guest the first of the
person's iOS languages that this table has, so a language the wizard shows in English must not
be in it: the guest would start in English with that language chosen. A language is in the
table when `supported_locales` lists it and both the framework and the Setup Wizard carry
resources for it, by language and script as Android's own language list
(`LocaleStore`, with `translatedOnly`) filters them. Regions stay as `supported_locales` lists
them. The result is the Swift source of `GuestLanguageTable.swift`.

    guest_language_table.py --framework-res FILE --setup-wizard FILE --write
    guest_language_table.py --framework-res FILE --setup-wizard FILE --check

`--check` is what the release verifier runs on the release being accepted.
"""

from __future__ import annotations

import argparse
import struct
import sys
import zipfile
from pathlib import Path
from typing import BinaryIO

TABLE_FILE = Path("Andarium/AndariumCore/Sources/AndariumCore/GuestLanguageTable.swift")
REPOSITORY = Path(__file__).resolve().parents[3]

# Resource qualifiers keep the codes Java dropped; the language list spells the current ones.
LEGACY_LANGUAGES = {"iw": "he", "in": "id", "ji": "yi", "jw": "jv", "mo": "ro", "tl": "fil"}
# The pseudo-locales test layouts; they say nothing about a real language.
PSEUDO_REGIONS = {"XA", "XB", "XC"}
# The script a resource qualifier without one means, for the languages the list gives only with a
# script. A region can change it. A language missing here fails the run instead of being guessed.
DEFAULT_SCRIPTS = {
    "az": "Latn",
    "bs": "Latn",
    "ff": "Latn",
    "kok": "Deva",
    "ks": "Arab",
    "ku": "Latn",
    "pa": "Guru",
    "sd": "Arab",
    "sr": "Cyrl",
    "uz": "Latn",
    "yue": "Hant",
    "zh": "Hans",
}
REGION_SCRIPTS = {
    ("pa", "PK"): "Arab",
    ("sd", "IN"): "Deva",
    ("sr", "ME"): "Latn",
    ("uz", "AF"): "Arab",
    ("yue", "CN"): "Hans",
    ("zh", "HK"): "Hant",
    ("zh", "MO"): "Hant",
    ("zh", "TW"): "Hant",
    ("zh", "CN"): "Hans",
    ("zh", "SG"): "Hans",
}
# Android's resources without a qualifier are English.
DEFAULT_LANGUAGE = "en"

SUPPORTED_LOCALES = "supported_locales"
# The Setup Wizard's first page. A language the wizard has other strings for but not this one
# still opens on it in English, so this string decides whether the wizard speaks the language.
WELCOME_MESSAGE = "setup_welcome_message"


class TableError(ValueError):
    pass


# --- resources.arsc -------------------------------------------------------------------------

RES_STRING_POOL = 0x0001
RES_TABLE = 0x0002
RES_TABLE_PACKAGE = 0x0200
RES_TABLE_TYPE = 0x0201
TYPE_STRING = 0x03


def _pool(table: bytes, offset: int) -> list[str]:
    count, _styles, flags, strings_start = struct.unpack_from("<IIII", table, offset + 8)
    header = struct.unpack_from("<H", table, offset + 2)[0]
    starts = struct.unpack_from(f"<{count}I", table, offset + header)
    strings = []
    for start in starts:
        position = offset + strings_start + start
        if flags & 0x100:
            for _ in range(2):
                length = table[position]
                position += 1
                if length & 0x80:
                    length = ((length & 0x7F) << 8) | table[position]
                    position += 1
            strings.append(table[position : position + length].decode("utf-8", "replace"))
        else:
            length = struct.unpack_from("<H", table, position)[0]
            position += 2
            if length & 0x8000:
                length = ((length & 0x7FFF) << 16) | struct.unpack_from("<H", table, position)[0]
                position += 2
            strings.append(table[position : position + 2 * length].decode("utf-16-le", "replace"))
    return strings


def _unpack(pair: bytes, base: int) -> str:
    """A language or region of a resource configuration: two characters, or three packed."""
    if pair[0] & 0x80:
        first = pair[1] & 0x1F
        second = ((pair[1] & 0xE0) >> 5) + ((pair[0] & 0x03) << 3)
        third = (pair[0] & 0x7C) >> 2
        return "".join(chr(base + value) for value in (first, second, third))
    return pair.rstrip(b"\0").decode("ascii", "replace")


def _types(table: bytes):
    """Every type chunk of a resource table: (package type names, key names, chunk offset)."""
    kind, header, _size, _packages = struct.unpack_from("<HHII", table, 0)
    if kind != RES_TABLE:
        raise TableError("resources.arsc is not a resource table")
    offset = header
    global_pool = None
    while offset < len(table):
        kind, header, size = struct.unpack_from("<HHI", table, offset)
        if kind == RES_STRING_POOL and global_pool is None:
            global_pool = _pool(table, offset)
        elif kind == RES_TABLE_PACKAGE:
            type_pool = struct.unpack_from("<I", table, offset + 268)[0]
            key_pool = struct.unpack_from("<I", table, offset + 276)[0]
            type_names = _pool(table, offset + type_pool)
            key_names = _pool(table, offset + key_pool)
            position = offset + header
            while position < offset + size:
                inner_kind, _inner_header, inner_size = struct.unpack_from("<HHI", table, position)
                if inner_kind == RES_TABLE_TYPE:
                    yield global_pool or [], type_names, key_names, position
                if inner_size == 0:
                    break
                position += inner_size
        if size == 0:
            break
        offset += size


def _config(table: bytes, chunk: int) -> tuple[str, str, str]:
    """The (language, script, region) of a type chunk's configuration; the language is empty
    for the default configuration."""
    size = struct.unpack_from("<I", table, chunk + 20)[0]
    config = table[chunk + 20 : chunk + 20 + size]
    language = _unpack(config[8:10], ord("a"))
    region = _unpack(config[10:12], ord("0"))
    script = config[36:40].rstrip(b"\0").decode("ascii", "replace") if size >= 40 else ""
    return language, script, region


def _is_default(table: bytes, chunk: int) -> bool:
    size = struct.unpack_from("<I", table, chunk + 20)[0]
    return not any(table[chunk + 24 : chunk + 20 + size])


def _entries(table: bytes, chunk: int, keys: list[str]):
    """The (name, offset of the entry) of every entry a type chunk holds."""
    _kind, header, _size, _type, flags, _reserved, count, entries = struct.unpack_from(
        "<HHIBBHII", table, chunk
    )
    if flags & 0x01:  # sparse
        offsets = [
            struct.unpack_from("<HH", table, chunk + header + 4 * index)[1] * 4
            for index in range(count)
        ]
    elif flags & 0x02:  # 16-bit offsets
        offsets = [
            0xFFFFFFFF if value == 0xFFFF else value * 4
            for value in struct.unpack_from(f"<{count}H", table, chunk + header)
        ]
    else:
        offsets = list(struct.unpack_from(f"<{count}I", table, chunk + header))
    for offset in offsets:
        if offset == 0xFFFFFFFF:
            continue
        entry = chunk + entries + offset
        size, entry_flags, key = struct.unpack_from("<HHI", table, entry)
        yield keys[size if entry_flags & 0x08 else key], entry, entry_flags


def configurations(table: bytes, resource: str | None = None) -> set[tuple[str, str, str]]:
    """The (language, script, region) of the resource configurations that set a language: every
    one, or only those that hold a string called `resource`."""
    found = set()
    for _strings, type_names, keys, chunk in _types(table):
        config = _config(table, chunk)
        if not config[0]:
            continue
        if resource is not None:
            type_id = table[chunk + 8]
            if type_names[type_id - 1] != "string" or not any(
                name == resource for name, _entry, _flags in _entries(table, chunk, keys)
            ):
                continue
        found.add(config)
    return found


def string_array(table: bytes, name: str) -> list[str]:
    """The default-configuration strings of the array resource `name`."""
    for strings, type_names, keys, chunk in _types(table):
        type_id = table[chunk + 8]
        if type_names[type_id - 1] != "array" or not _is_default(table, chunk):
            continue
        for entry_name, entry, entry_flags in _entries(table, chunk, keys):
            if entry_name != name or not entry_flags & 0x01:
                continue
            _parent, items = struct.unpack_from("<II", table, entry + 8)
            values = []
            for index in range(items):
                _name, _size, _zero, kind, data = struct.unpack_from(
                    "<IHBBI", table, entry + 16 + 12 * index
                )
                if kind != TYPE_STRING:
                    raise TableError(f"{name} holds an item that is not a string")
                values.append(strings[data])
            return values
    raise TableError(f"the framework resources have no array {name}")


def resource_table(apk: Path | BinaryIO) -> bytes:
    """The resource table of an application archive: a path, or the archive's open bytes."""
    try:
        with zipfile.ZipFile(apk) as archive:
            return archive.read("resources.arsc")
    except (KeyError, OSError, zipfile.BadZipFile) as error:
        name = apk if isinstance(apk, Path) else "the archive"
        raise TableError(f"{name} has no readable resource table: {error}") from error


# --- the table ------------------------------------------------------------------------------


def listed_regions(tags: list[str]) -> dict[str, list[str]]:
    """The language list as {key: regions}: the key is the language, with its script when the
    list gives one, and the regions are in the order of the list. Entries with a numbering
    system, the pseudo-locales and entries without a region are left out."""
    rows: dict[str, list[str]] = {}
    for tag in tags:
        parts = tag.split("-")
        if "u" in parts[1:]:
            continue
        language = LEGACY_LANGUAGES.get(parts[0], parts[0])
        script = parts[1] if len(parts) > 1 and len(parts[1]) == 4 else None
        region = parts[-1] if len(parts) > (2 if script else 1) else None
        if region is None or region in PSEUDO_REGIONS:
            continue
        key = f"{language}-{script}" if script else language
        regions = rows.setdefault(key, [])
        if region not in regions:
            regions.append(region)
    return rows


def translated_keys(table: bytes, keys: set[str], resource: str | None = None) -> set[str]:
    """The keys of the language list the resource table has a configuration for: any, or one
    that holds the string `resource`."""
    scripted: dict[str, set[str]] = {}
    for key in keys:
        if "-" in key:
            language, script = key.split("-")
            scripted.setdefault(language, set()).add(script)
    found = {DEFAULT_LANGUAGE} & keys
    for language, script, region in configurations(table, resource):
        language = LEGACY_LANGUAGES.get(language, language)
        if region in PSEUDO_REGIONS:
            continue
        if script:
            if f"{language}-{script}" in keys:
                found.add(f"{language}-{script}")
                continue
            raise TableError(
                f"a resource configuration has the script {language}-{script}, which the language "
                "list does not give: decide what it means in guest_language_table.py"
            )
        if language in keys:
            found.add(language)
        elif language in scripted:
            choice = REGION_SCRIPTS.get((language, region)) or DEFAULT_SCRIPTS.get(language)
            if choice is None or f"{language}-{choice}" not in keys:
                raise TableError(
                    f"a resource configuration for {language}-{region or '*'} has no script the "
                    "language list gives: add it to DEFAULT_SCRIPTS in guest_language_table.py"
                )
            found.add(f"{language}-{choice}")
    return found


def has_string(table: bytes, name: str) -> bool:
    """Whether the default configuration holds the string `name`."""
    for _strings, type_names, keys, chunk in _types(table):
        if type_names[table[chunk + 8] - 1] == "string" and _is_default(table, chunk):
            if any(entry == name for entry, _offset, _flags in _entries(table, chunk, keys)):
                return True
    return False


def rows(framework: bytes, wizard: bytes) -> list[tuple[str, list[str]]]:
    try:
        listed = listed_regions(string_array(framework, SUPPORTED_LOCALES))
        keys = set(listed)
        if not has_string(wizard, WELCOME_MESSAGE):
            raise TableError(
                f"the Setup Wizard has no string {WELCOME_MESSAGE}: name its Welcome page's text"
            )
        both = translated_keys(framework, keys) & translated_keys(wizard, keys, WELCOME_MESSAGE)
    except (struct.error, IndexError) as error:
        raise TableError(f"a resource table is malformed: {error}") from error
    return [(key, listed[key]) for key in sorted(both)]


def swift_source(table_rows: list[tuple[str, list[str]]]) -> str:
    lines = "".join(f"        {key}:{' '.join(regions)}\n" for key, regions in table_rows)
    return (
        "// SPDX-License-Identifier: GPL-2.0-or-later\n"
        "\n"
        "// Generated by android/lineage-24/tools/guest_language_table.py from an Android release.\n"
        "// Do not edit: run the tool with --write.\n"
        "\n"
        "extension GuestLanguage {\n"
        "    /// The languages in which the release's Setup Wizard is translated, as\n"
        "    /// `language[-script]:regions`, one per line: the regions its language list\n"
        "    /// has for each.\n"
        '    static let androidLanguages = """\n'
        f"{lines}"
        '        """\n'
        "}\n"
    )


def build(framework_res: Path, setup_wizard: Path) -> str:
    return swift_source(rows(resource_table(framework_res), resource_table(setup_wizard)))


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--framework-res", type=Path, required=True, help="the release's framework-res.apk"
    )
    parser.add_argument(
        "--setup-wizard", type=Path, required=True, help="the release's Setup Wizard apk"
    )
    parser.add_argument(
        "--table", type=Path, default=REPOSITORY / TABLE_FILE, help="the tracked table"
    )
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--write", action="store_true", help="write the table")
    mode.add_argument(
        "--check", action="store_true", help="fail unless the tracked table is the release's"
    )
    arguments = parser.parse_args()
    try:
        text = build(arguments.framework_res, arguments.setup_wizard)
    except TableError as error:
        print(f"guest_language_table: {error}", file=sys.stderr)
        return 1
    if arguments.write:
        arguments.table.write_text(text, encoding="utf-8")
    elif arguments.check:
        if arguments.table.read_text(encoding="utf-8") != text:
            print(
                f"guest_language_table: {arguments.table} is not this release's table: run "
                "android/lineage-24/tools/guest_language_table.py --write",
                file=sys.stderr,
            )
            return 1
    else:
        sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
