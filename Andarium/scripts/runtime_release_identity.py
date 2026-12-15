# SPDX-License-Identifier: GPL-2.0-or-later
"""The identity of a release as a launch states it to the emulator.

An ahead-of-time blob names the release it was made from by its ID, the SHA-256
of the release's manifest and the SHA-256 of its system partition, and runs
only with that release (docs/architecture.md, "Ahead-of-time code"). The
launcher reads the same three values from the files of the release it boots
(darwin/device/block/android_release_identity.cpp); this is that reading, for
the tools that compare a staged system with an artifact before a launch does.

The manifest's digest is that of its own bytes. An unsigned proof that
Andarium/scripts/stage-system-image.py staged is also named by the digest of
the manifest it was staged from, which the manifest records
(`proof_staging.original_manifest_sha256`) when the proof commits to its disk:
staging completes the manifest, so the staged file is not the one an artifact
of the proof as built was made from. The proof then has two acceptable digests
(the artifact of the staged directory binds the first, the artifact of the
proof as built the second). The statement counts only from a manifest that
says it is an unsigned proof, under a proof's ID, and only when staging
recorded it under its rule: staging verified the disk it staged (the copy it
published) and recorded that disk's digest as `proof_staging.staged_disk_sha256`
beside the as-built one. A statement counts when that digest, the proof's own
`producer.system_disk_sha256` and the layout's system disk digest are one, the
chain staging checked; a directory staged without it (by an earlier revision's
stager, which recorded the as-built digest with no disk check) has none, and
its alternate digest is ignored: it is restaged, or booted with the artifact
made from it. A staged proof that records a whole-disk digest (the producer's
or staging's) that the layout's contradicts, because guest/ was refreshed with
another disk after staging, has no identity at all: no artifact matches it.

The manifest is read by the same algorithm as the launcher's: a scanner that
walks the document without decoding it, so a document, key or string that the
launcher does not read the same way (an escape in a wanted key or value, a
repeated wanted key whatever its values or its spelling, nesting deeper than
64) gives the same answer here. The layout is read by a port of the launcher's
own reader (darwin/device/block/android_layout.cpp), schema and all: a layout
the launcher refuses (an escaped partition name or digest, an extra key, a
link) is refused here. tests/support/android/release_identity_cases.txt is the
table of manifests and layouts both readers are tested against.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import hashlib
import os
import re
import stat
from pathlib import Path

# The keys of the identity, as tools/aot/release_artifact.py names them.
RELEASE_KEYS = ("release_id", "release_manifest_sha256", "system_partition_sha256")
# The key of a staged proof's other manifest digest, None for every other release.
AS_BUILT_KEY = "as_built_manifest_sha256"
RELEASE_ID_RE = re.compile(r"[a-z0-9][a-z0-9._-]{0,63}")
SHA256_RE = re.compile(r"[0-9a-f]{64}")
UNSIGNED_PROOF = "unsigned-proof"
PROOF_ID_PREFIX = "unsigned-proof-"
# What staging records beside the as-built digest, and the producer's own record
# of the system disk's digest: the chain a statement counts by.
AS_BUILT_MEMBER = "original_manifest_sha256"
STAGED_DISK_MEMBER = "staged_disk_sha256"
PRODUCER_DISK_MEMBER = "system_disk_sha256"
# The most the launcher reads of a manifest, and the deepest it follows.
MAX_MANIFEST = 4 * 1024 * 1024
MAX_DEPTH = 64
_SPACE = " \n\r\t"
# The launcher's layout reader's limits (android_layout.cpp, android_gpt.hpp).
MAX_LAYOUT = 1024 * 1024
MAX_LAYOUT_DEPTH = 8
LAYOUT_SCHEMA = 2
SECTOR = 512
GPT_ENTRY = 128
MAX_ENTRY_COUNT = 4096
GIBIBYTE = 1 << 30
UINT64_MAX = (1 << 64) - 1
_GUID_RE = re.compile(r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}")
_NAME_RE = re.compile(r"[a-z][a-z0-9_]*")


class IdentityError(Exception):
    pass


class _Scanner:
    """The launcher's scanner (Scanner in android_release_identity.cpp), line
    for line: the members of the top-level object are read one by one and the
    ones that are not wanted skipped by their brackets and quotes alone. The
    text is the document's bytes, one character each."""

    def __init__(self, text: str) -> None:
        self.text = text
        self.position = 0

    def member(self, key: str) -> str | None:
        """The top-level string member `key`, raw; None when there is none, it
        is not a string with no escape, it repeats (whatever either value is) or
        the document is malformed."""
        self._skip_space()
        if not self._take("{"):
            return None
        found = None
        seen = False
        unusable = False
        self._skip_space()
        if self._take("}"):
            return self._finish(found, unusable)
        while True:
            self._skip_space()
            name = self._string()
            if name is None:
                return None
            self._skip_space()
            if not self._take(":"):
                return None
            self._skip_space()
            if name == key:
                unusable = unusable or seen
                seen = True
            elif "\\" in name and _escaped_spelling_of(name, key):
                unusable = True
            if self.position < len(self.text) and self.text[self.position] == '"':
                value = self._string()
                if value is None:
                    return None
                if name == key:
                    if "\\" in value:
                        unusable = True
                    found = value
            elif not self._skip_value(0):
                return None
            self._skip_space()
            if self._take(","):
                continue
            if not self._take("}"):
                return None
            return self._finish(found, unusable)

    def object(self, key: str) -> str | None:
        """The raw text of the top-level member `key` when it is an object,
        braces included; None when there is none, it is not an object, it
        repeats or the document is malformed."""
        self._skip_space()
        if not self._take("{"):
            return None
        found = None
        repeated = False
        self._skip_space()
        if self._take("}"):
            return self._finish_object(found, repeated)
        while True:
            self._skip_space()
            name = self._string()
            if name is None:
                return None
            self._skip_space()
            if not self._take(":"):
                return None
            self._skip_space()
            begin = self.position
            if not self._skip_value(0):
                return None
            if name == key:
                if found is not None or self.text[begin] != "{":
                    repeated = True
                else:
                    found = self.text[begin : self.position]
            elif "\\" in name and _escaped_spelling_of(name, key):
                repeated = True
            self._skip_space()
            if self._take(","):
                continue
            if not self._take("}"):
                return None
            return self._finish_object(found, repeated)

    def _finish(self, found, unusable):
        self._skip_space()
        if self.position != len(self.text) or unusable:
            return None
        return found

    def _finish_object(self, found, repeated):
        self._skip_space()
        if self.position != len(self.text) or repeated:
            return None
        return found

    def _skip_space(self) -> None:
        while self.position < len(self.text) and self.text[self.position] in _SPACE:
            self.position += 1

    def _take(self, character: str) -> bool:
        if self.position < len(self.text) and self.text[self.position] == character:
            self.position += 1
            return True
        return False

    def _string(self) -> str | None:
        """A string's raw text, quotes excluded; the escapes stay as written."""
        if not self._take('"'):
            return None
        begin = self.position
        while self.position < len(self.text):
            character = self.text[self.position]
            if character == '"':
                value = self.text[begin : self.position]
                self.position += 1
                return value
            if ord(character) < 0x20:
                return None
            self.position += 2 if character == "\\" else 1
        return None

    def _skip_value(self, depth: int) -> bool:
        if depth > MAX_DEPTH or self.position >= len(self.text):
            return False
        first = self.text[self.position]
        if first == '"':
            return self._string() is not None
        if first in "{[":
            close = "}" if first == "{" else "]"
            self.position += 1
            self._skip_space()
            if self._take(close):
                return True
            while True:
                self._skip_space()
                if first == "{":
                    if self._string() is None:
                        return False
                    self._skip_space()
                    if not self._take(":"):
                        return False
                    self._skip_space()
                if not self._skip_value(depth + 1):
                    return False
                self._skip_space()
                if self._take(","):
                    continue
                return self._take(close)
        # A number, true, false or null: it runs to the next delimiter.
        begin = self.position
        while self.position < len(self.text) and self.text[self.position] not in ",}]" + _SPACE:
            self.position += 1
        return self.position != begin


def _escaped_spelling_of(name: str, key: str) -> bool:
    """Whether `name`, a raw key that holds an escape, spells `key` once decoded:
    the key repeated in another spelling, which is no more usable than the key
    repeated (Scanner's escapedSpellingOf in the launcher). Only an escape that
    decodes to an ASCII character can spell a key."""
    decoded = []
    index = 0
    while index < len(name):
        character = name[index]
        if character != "\\":
            decoded.append(character)
            index += 1
            continue
        index += 1
        if index >= len(name):
            return False
        escape = name[index]
        if escape in '"\\/':
            decoded.append(escape)
        elif escape == "u":
            digits = name[index + 1 : index + 5]
            if len(digits) != 4 or any(digit not in "0123456789abcdefABCDEF" for digit in digits):
                return False
            value = int(digits, 16)
            if value >= 0x80:
                return False
            decoded.append(chr(value))
            index += 4
        else:
            return False
        index += 1
    return "".join(decoded) == key


class _LayoutParser:
    """The launcher's JSON subset for the layout (JsonParser in
    darwin/device/block/android_layout.cpp): objects, arrays, strings of printable
    ASCII with the escapes it allows, non-negative integers and null; a repeated
    key, any other number or literal and nesting deeper than 8 are errors. The
    text is the file's bytes, one character each."""

    def __init__(self, text: str) -> None:
        self.text = text
        self.position = 0

    def parse(self):
        value = self.value(0)
        self.skip_space()
        if self.position != len(self.text):
            raise IdentityError("partition layout: unexpected text after the document")
        return value

    def skip_space(self) -> None:
        while self.position < len(self.text) and self.text[self.position] in _SPACE:
            self.position += 1

    def peek(self) -> str:
        self.skip_space()
        if self.position >= len(self.text):
            raise IdentityError("partition layout: the document ends early")
        return self.text[self.position]

    def expect(self, character: str) -> None:
        if self.peek() != character:
            raise IdentityError(f"partition layout: expected '{character}'")
        self.position += 1

    def value(self, depth: int):
        if depth > MAX_LAYOUT_DEPTH:
            raise IdentityError("partition layout: the document nests too deeply")
        first = self.peek()
        if first == "{":
            self.position += 1
            result: dict = {}
            if self.peek() == "}":
                self.position += 1
                return result
            while True:
                if self.peek() != '"':
                    raise IdentityError("partition layout: an object key must be a string")
                key = self.string()
                if key in result:
                    raise IdentityError(f"partition layout: duplicate key {key}")
                self.expect(":")
                result[key] = self.value(depth + 1)
                if self.peek() == ",":
                    self.position += 1
                    continue
                self.expect("}")
                return result
        if first == "[":
            self.position += 1
            items: list = []
            if self.peek() == "]":
                self.position += 1
                return items
            while True:
                items.append(self.value(depth + 1))
                if self.peek() == ",":
                    self.position += 1
                    continue
                self.expect("]")
                return items
        if first == '"':
            return self.string()
        if "0" <= first <= "9":
            return self.integer()
        if self.text[self.position : self.position + 4] == "null":
            self.position += 4
            return None
        raise IdentityError("partition layout: unexpected character in the document")

    def integer(self) -> int:
        begin = self.position
        value = 0
        while self.position < len(self.text) and "0" <= self.text[self.position] <= "9":
            digit = ord(self.text[self.position]) - ord("0")
            if value > (UINT64_MAX - digit) // 10:
                raise IdentityError("partition layout: an integer is too large")
            value = value * 10 + digit
            self.position += 1
        if self.position - begin > 1 and self.text[begin] == "0":
            raise IdentityError("partition layout: an integer has a leading zero")
        if self.position < len(self.text) and self.text[self.position] in ".eE":
            raise IdentityError("partition layout: numbers must be non-negative integers")
        return value

    def string(self) -> str:
        self.position += 1
        result = []
        while True:
            if self.position >= len(self.text):
                raise IdentityError("partition layout: a string is not terminated")
            character = self.text[self.position]
            self.position += 1
            if character == '"':
                return "".join(result)
            if ord(character) < 0x20 or ord(character) >= 0x7F:
                raise IdentityError(
                    "partition layout: a string has a control or non-ASCII character"
                )
            if character != "\\":
                result.append(character)
                continue
            if self.position >= len(self.text):
                raise IdentityError("partition layout: a string is not terminated")
            escape = self.text[self.position]
            self.position += 1
            decoded = {
                '"': '"',
                "\\": "\\",
                "/": "/",
                "b": "\b",
                "f": "\f",
                "n": "\n",
                "r": "\r",
                "t": "\t",
            }
            if escape not in decoded:
                raise IdentityError("partition layout: a string has an unsupported escape")
            result.append(decoded[escape])


def _u64(value: int) -> int:
    return value & UINT64_MAX


def _require_keys(obj, keys: tuple, label: str) -> None:
    if not isinstance(obj, dict):
        raise IdentityError(f"partition layout: {label} must be an object")
    if len(obj) != len(keys):
        raise IdentityError(f"partition layout: {label} keys differ from the contract")
    for key in keys:
        if key not in obj:
            raise IdentityError(f"partition layout: {label} lacks {key}")


def _member(obj: dict, key: str):
    if key not in obj:
        raise IdentityError(f"partition layout: missing {key}")
    return obj[key]


def _integer_of(obj: dict, key: str, minimum: int = 0) -> int:
    value = _member(obj, key)
    if not isinstance(value, int) or isinstance(value, bool) or value < minimum:
        raise IdentityError(f"partition layout: {key} must be an integer of at least {minimum}")
    return value


def _string_of(obj: dict, key: str) -> str:
    value = _member(obj, key)
    if not isinstance(value, str) or not value:
        raise IdentityError(f"partition layout: {key} must be a non-empty string")
    return value


def _guid_of(obj: dict, key: str) -> str:
    value = _string_of(obj, key)
    if not _GUID_RE.fullmatch(value):
        raise IdentityError(f"partition layout: {key} is not a canonical lower-case UUID")
    return value


def _name_of(obj: dict) -> str:
    name = _string_of(obj, "name")
    if len(name) > 36 or not _NAME_RE.fullmatch(name):
        raise IdentityError(f"partition layout: unsafe partition name {name}")
    return name


def _digest_of(obj: dict) -> str:
    digest = _string_of(obj, "sha256")
    if not SHA256_RE.fullmatch(digest):
        raise IdentityError("partition layout: sha256 is not a lower-case hexadecimal digest")
    return digest


def _align_up(value: int, alignment: int) -> int:
    return _u64(_u64(value + alignment - 1) // alignment * alignment)


def _entry_count_of(obj: dict) -> int:
    count = _integer_of(obj, "partition_entry_count", 1)
    if count > MAX_ENTRY_COUNT or count * GPT_ENTRY % SECTOR != 0:
        raise IdentityError("partition layout: partition entry count is unsupported")
    return count


def _check_data_disk(data, system_names: set) -> None:
    _require_keys(
        data,
        (
            "layout_version",
            "alignment_bytes",
            "partition_entry_count",
            "disk_guid",
            "trailing_free_bytes",
            "capacity_gib",
            "partitions",
        ),
        "data disk",
    )
    if _integer_of(data, "layout_version", 1) > 0xFFFFFFFF:
        raise IdentityError("partition layout: layout_version is too large")
    alignment = _integer_of(data, "alignment_bytes", 4096)
    if alignment % 4096 != 0:
        raise IdentityError("partition layout: data disk alignment must be a multiple of 4 KiB")
    _entry_count_of(data)
    _guid_of(data, "disk_guid")
    trailing = _integer_of(data, "trailing_free_bytes", 1)
    if trailing % alignment != 0:
        raise IdentityError("partition layout: data disk trailing space must be aligned")
    capacity = _member(data, "capacity_gib")
    _require_keys(capacity, ("minimum", "default", "maximum"), "data disk capacity")
    minimum = _integer_of(capacity, "minimum", 1)
    fallback = _integer_of(capacity, "default", minimum)
    maximum = _integer_of(capacity, "maximum", fallback)
    if maximum > 1 << 20:
        raise IdentityError("partition layout: data disk capacity range is unreasonable")
    partitions = _member(data, "partitions")
    expected = ("misc", "metadata", "userdata")
    if not isinstance(partitions, list) or len(partitions) != len(expected):
        raise IdentityError(
            "partition layout: data disk partitions must be misc, metadata and userdata"
        )
    previous_end = 0
    uniques: set = set()
    offset = 0
    for index, wanted in enumerate(expected):
        item = partitions[index]
        _require_keys(
            item,
            ("name", "start_bytes", "size_bytes", "type_guid", "unique_guid"),
            "data partition",
        )
        name = _name_of(item)
        if name != wanted:
            raise IdentityError(f"partition layout: data partition {index} must be {wanted}")
        if name in system_names:
            raise IdentityError(
                f"partition layout: data partition {name} repeats a system disk name"
            )
        offset = _integer_of(item, "start_bytes", alignment)
        size = 0
        size_value = _member(item, "size_bytes")
        if index + 1 == len(expected):
            if size_value is not None:
                raise IdentityError("partition layout: the last data partition must fill the disk")
        else:
            size = _integer_of(item, "size_bytes", 1)
            if size % alignment != 0:
                raise IdentityError(f"partition layout: data partition {name} is not aligned")
        if offset % alignment != 0 or offset < previous_end:
            raise IdentityError(
                f"partition layout: data partition {name} is misaligned or out of order"
            )
        previous_end = _u64(offset + size)
        _guid_of(item, "type_guid")
        unique = _guid_of(item, "unique_guid")
        if unique in uniques:
            raise IdentityError(f"partition layout: data partition {name} duplicates a unique GUID")
        uniques.add(unique)
    if _u64(offset + trailing) >= minimum * GIBIBYTE:
        raise IdentityError("partition layout: the smallest data disk leaves userdata no room")


def read_layout(path: Path) -> dict:
    """What the launcher's layout reader takes from the file at `path`: the
    system disk's digest and each system partition's, by name. Every refusal of
    the launcher's reader is one here (schema 2, the exact keys of every object,
    the geometry of both disks)."""
    try:
        details = os.lstat(path)
        if not stat.S_ISREG(details.st_mode) or not 0 < details.st_size <= MAX_LAYOUT:
            raise IdentityError(f"{path}: not a regular file of at most 1 MiB")
        data = path.read_bytes()
    except OSError as error:
        raise IdentityError(f"{path}: {error}") from error
    if len(data) != details.st_size:
        raise IdentityError(f"{path}: cannot read it whole")
    document = _LayoutParser(data.decode("latin-1")).parse()
    _require_keys(document, ("schema_version", "sector_size", "system_disk", "data_disk"), "layout")
    if _integer_of(document, "schema_version") != LAYOUT_SCHEMA:
        raise IdentityError("partition layout: only schema version 2 is supported")
    if _integer_of(document, "sector_size") != SECTOR:
        raise IdentityError("partition layout: the sector size must be 512 bytes")
    system = _member(document, "system_disk")
    _require_keys(
        system,
        (
            "size_bytes",
            "sha256",
            "alignment_bytes",
            "partition_entry_count",
            "disk_guid",
            "partitions",
        ),
        "system disk",
    )
    disk_bytes = _integer_of(system, "size_bytes", SECTOR)
    alignment = _integer_of(system, "alignment_bytes", 4096)
    entry_count = _entry_count_of(system)
    if disk_bytes % alignment != 0 or alignment % 4096 != 0:
        raise IdentityError(
            "partition layout: the system disk size and alignment must be multiples of 4 KiB"
        )
    disk_digest = _digest_of(system)
    _guid_of(system, "disk_guid")
    partitions = _member(system, "partitions")
    if not isinstance(partitions, list) or not partitions or len(partitions) > entry_count:
        raise IdentityError("partition layout: system disk partitions must be a non-empty array")
    table_sectors = entry_count * GPT_ENTRY // SECTOR
    cursor = _align_up((2 + table_sectors) * SECTOR, alignment)
    digests: dict = {}
    uniques: set = set()
    for item in partitions:
        _require_keys(
            item,
            (
                "name",
                "start_bytes",
                "size_bytes",
                "image_bytes",
                "sha256",
                "type_guid",
                "unique_guid",
            ),
            "system partition",
        )
        name = _name_of(item)
        offset = _integer_of(item, "start_bytes")
        size = _integer_of(item, "size_bytes", alignment)
        image = _integer_of(item, "image_bytes", 1)
        digest = _digest_of(item)
        if offset % alignment != 0 or size % alignment != 0:
            raise IdentityError(f"partition layout: partition {name} is not aligned")
        if image > size or size - image >= alignment:
            raise IdentityError(f"partition layout: partition {name} is not exact fit")
        if offset != cursor:
            raise IdentityError(
                f"partition layout: partition {name} is not packed against its predecessor"
            )
        _guid_of(item, "type_guid")
        unique = _guid_of(item, "unique_guid")
        if name in digests or unique in uniques:
            raise IdentityError(
                f"partition layout: partition {name} duplicates a name or unique GUID"
            )
        digests[name] = digest
        uniques.add(unique)
        cursor = _u64(offset + size)
    if cursor > _u64((disk_bytes // SECTOR - table_sectors - 1) * SECTOR):
        raise IdentityError("partition layout: the last partition overlaps the backup GPT")
    if _align_up(_u64(cursor + (table_sectors + 1) * SECTOR), alignment) != disk_bytes:
        raise IdentityError("partition layout: the system disk has bytes beyond its exact fit")
    for required in ("init_boot", "recovery"):
        if required not in digests:
            raise IdentityError(f"partition layout: the system disk lacks {required}")
    _check_data_disk(_member(document, "data_disk"), set(digests))
    return {"system_disk_sha256": disk_digest, "partitions": digests}


def _staged_as_built(text: str, release_id: str, layout_disk: str) -> str | None:
    """The digest of the manifest a staged unsigned proof was staged from, when
    its manifest states one under staging's rule (see the module's text); None
    when it states none or does not state it by that rule. A statement that is
    no digest is an error, and so is a staged proof that records a whole-disk
    digest (the producer's or staging's) that the layout's contradicts: the
    directory was refreshed with another disk after staging, so the proof
    has no identity, neither the alternate digest nor its own bytes."""
    if _Scanner(text).member("acceptance") != UNSIGNED_PROOF or not release_id.startswith(
        PROOF_ID_PREFIX
    ):
        return None
    staging = _Scanner(text).object("proof_staging")
    if staging is None:
        return None
    producer = _Scanner(text).object("producer")
    staged_disk = _Scanner(staging).member(STAGED_DISK_MEMBER)
    producer_disk = (
        _Scanner(producer).member(PRODUCER_DISK_MEMBER) if producer is not None else None
    )
    for recorded in (staged_disk, producer_disk):
        if recorded is not None and recorded != layout_disk:
            raise IdentityError(
                "the proof records a whole-disk digest that the partition layout contradicts"
            )
    if (
        producer is None
        or staged_disk is None
        or staged_disk != producer_disk
        or staged_disk != layout_disk
    ):
        return None
    stated = _Scanner(staging).member(AS_BUILT_MEMBER)
    if stated is None:
        return None
    if not SHA256_RE.fullmatch(stated):
        raise IdentityError(f"proof_staging.{AS_BUILT_MEMBER} is no digest")
    return stated


def read_identity(release: Path) -> dict:
    """The identity of the release rooted at `release`: its ID, the digest of
    its manifest's own bytes, the digest its layout gives the system partition
    and, for a staged proof that states one by staging's rule, the digest of the
    manifest it was staged from (None for every other release)."""
    manifest_path = release / "release-manifest.json"
    layout_path = release / "guest/partition-layout.json"
    try:
        if (
            manifest_path.is_symlink()
            or not manifest_path.is_file()
            or not 0 < manifest_path.stat().st_size <= MAX_MANIFEST
        ):
            raise IdentityError(f"{manifest_path}: not a regular file of 1 byte to 4 MiB")
        manifest_bytes = manifest_path.read_bytes()
    except OSError as error:
        raise IdentityError(f"{manifest_path}: {error}") from error
    text = manifest_bytes.decode("latin-1")
    release_id = _Scanner(text).member("release_id")
    if release_id is None or not RELEASE_ID_RE.fullmatch(release_id):
        raise IdentityError(f"{manifest_path}: no valid release_id")
    layout = read_layout(layout_path)
    if "system" not in layout["partitions"]:
        raise IdentityError(f"{layout_path}: no system partition digest")
    try:
        as_built = _staged_as_built(text, release_id, layout["system_disk_sha256"])
    except IdentityError as error:
        raise IdentityError(f"{manifest_path}: {error}") from error
    return {
        "release_id": release_id,
        "release_manifest_sha256": hashlib.sha256(manifest_bytes).hexdigest(),
        "system_partition_sha256": layout["partitions"]["system"],
        AS_BUILT_KEY: as_built,
    }


def manifest_digests(identity: dict) -> tuple[str, ...]:
    """The manifest digests a blob may name to be made from the release."""
    digests = (identity["release_manifest_sha256"],)
    as_built = identity.get(AS_BUILT_KEY)
    return digests if as_built is None else digests + (as_built,)


def differing(booted: dict, blob: dict) -> list[str]:
    """The keys of `RELEASE_KEYS` that a blob's identity does not share with
    the booted release's: the blob's manifest digest is one the release has
    when it is either of the digests `manifest_digests` names."""
    return [
        key
        for key in RELEASE_KEYS
        if (
            blob[key] not in manifest_digests(booted)
            if key == "release_manifest_sha256"
            else booted[key] != blob[key]
        )
    ]
