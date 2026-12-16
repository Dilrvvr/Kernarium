# SPDX-License-Identifier: GPL-2.0-or-later
"""Synthetic Android resource tables shared by the Android tooling tests.

A table holds one package with a string type and an array type, each in the resource
configurations the caller names: enough for the language table tool's reads (the
default-configuration array `supported_locales`, and which configurations hold a string),
in every entry layout aapt2 writes: 32-bit, 16-bit and sparse offsets, and compact entries.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import io
import struct
import zipfile

RES_STRING_POOL = 0x0001
RES_TABLE = 0x0002
RES_TABLE_PACKAGE = 0x0200
RES_TABLE_TYPE = 0x0201
TYPE_STRING = 0x03
CONFIG_SIZE = 48
NO_ENTRY = 0xFFFFFFFF


def _pool(strings: list[str]) -> bytes:
    """A UTF-8 string pool."""
    encoded = []
    for text in strings:
        raw = text.encode("utf-8")
        if len(text) > 127 or len(raw) > 127:
            raise ValueError("the fixture's strings are short")
        encoded.append(bytes([len(text), len(raw)]) + raw + b"\0")
    offsets, body = [], b""
    for item in encoded:
        offsets.append(len(body))
        body += item
    body += b"\0" * (-len(body) % 4)
    header = 28 + 4 * len(strings)
    chunk = struct.pack(
        "<HHIIIIII", RES_STRING_POOL, 28, header + len(body), len(strings), 0, 0x100, header, 0
    )
    return chunk + struct.pack(f"<{len(offsets)}I", *offsets) + body


def _language(code: str, base: str) -> bytes:
    if not code:
        return b"\0\0"
    if len(code) == 2:
        return code.encode("ascii")
    first, second, third = (ord(character) - ord(base) for character in code)
    return bytes([0x80 | (third << 2) | (second >> 3), first | ((second & 7) << 5)])


def configuration(language: str = "", script: str = "", region: str = "") -> bytes:
    """A ResTable_config as aapt2 writes it: the language and region are packed, the script
    follows the screen fields (offset 36)."""
    config = bytearray(CONFIG_SIZE)
    struct.pack_into("<I", config, 0, CONFIG_SIZE)
    config[8:10] = _language(language, "a")
    config[10:12] = _language(region, "0")
    config[36:40] = script.encode("ascii").ljust(4, b"\0")
    return bytes(config)


class Entry:
    """A resource a type holds in one configuration: a string, or an array of strings."""

    def __init__(self, name: str, value: str | list[str], compact: bool = False):
        self.name = name
        self.value = value
        self.compact = compact


def _type_chunk(
    type_id: int,
    config: bytes,
    entries: list[Entry],
    keys: list[str],
    values: list[str],
    layout: str,
) -> bytes:
    count = len(keys)
    bodies: dict[int, bytes] = {}
    for entry in entries:
        key = keys.index(entry.name)
        if isinstance(entry.value, list):
            body = struct.pack("<HHIII", 16, 0x01, key, 0, len(entry.value))
            for text in entry.value:
                values.append(text)
                body += struct.pack("<IHBBI", 0, 8, 0, TYPE_STRING, len(values) - 1)
        else:
            values.append(entry.value)
            index = len(values) - 1
            if entry.compact:
                body = struct.pack("<HHI", key, 0x08 | (TYPE_STRING << 8), index)
            else:
                body = struct.pack("<HHIHBBI", 8, 0, key, 8, 0, TYPE_STRING, index)
        bodies[key] = body
    data, offsets = b"", [NO_ENTRY] * count
    for key in sorted(bodies):
        offsets[key] = len(data)
        data += bodies[key]
    flags = {"u32": 0, "u16": 0x02, "sparse": 0x01}[layout]
    if layout == "sparse":
        present = [key for key in range(count) if offsets[key] != NO_ENTRY]
        table = b"".join(struct.pack("<HH", key, offsets[key] // 4) for key in present)
        count = len(present)
    elif layout == "u16":
        table = struct.pack(
            f"<{count}H", *[0xFFFF if value == NO_ENTRY else value // 4 for value in offsets]
        )
    else:
        table = struct.pack(f"<{count}I", *offsets)
    header = 20 + len(config)
    start = header + len(table)
    size = start + len(data)
    return (
        struct.pack("<HHIBBHII", RES_TABLE_TYPE, header, size, type_id, flags, 0, count, start)
        + config
        + table
        + data
    )


def resource_table(
    strings: list[tuple[tuple[str, str, str], list[Entry]]] = (),
    arrays: list[tuple[tuple[str, str, str], list[Entry]]] = (),
    layout: str = "u32",
) -> bytes:
    """A resource table. `strings` and `arrays` list, for each configuration (language, script,
    region), the entries the type holds in it; a configuration may hold any names."""
    keys: list[str] = []
    for _config, entries in [*strings, *arrays]:
        for entry in entries:
            if entry.name not in keys:
                keys.append(entry.name)
    values: list[str] = []
    types = b""
    for type_id, group in ((1, strings), (2, arrays)):
        for config, entries in group:
            types += _type_chunk(type_id, configuration(*config), entries, keys, values, layout)
    value_pool = _pool(values)
    type_pool = _pool(["string", "array"])
    key_pool = _pool(keys)
    name = "fixture".encode("utf-16-le").ljust(256, b"\0")
    header = 288
    package_size = header + len(type_pool) + len(key_pool) + len(types)
    package = (
        struct.pack("<HHII", RES_TABLE_PACKAGE, header, package_size, 0x7F)
        + name
        + struct.pack("<IIIII", header, 2, header + len(type_pool), len(keys), 0)
        + type_pool
        + key_pool
        + types
    )
    total = 12 + len(value_pool) + len(package)
    return struct.pack("<HHII", RES_TABLE, 12, total, 1) + value_pool + package


def apk(table: bytes, members: dict[str, bytes] | None = None) -> bytes:
    """An application archive that holds the resource table and the members named."""
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, "w") as archive:
        for name, payload in (members or {}).items():
            archive.writestr(name, payload)
        archive.writestr("resources.arsc", table)
    return buffer.getvalue()
