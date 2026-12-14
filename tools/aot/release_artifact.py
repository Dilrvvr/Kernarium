#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The AOT artifact of an Android release: build, verify, describe, install.

An artifact is the blob tools/aot/rewrite.py generates from one release's
system image (and the APEX and partition images it holds), kept as a
directory beside the release that names it. It is the only form in which the
AOT component reaches a product: a build wraps the blob in
UmlArm64Aot.framework and generates nothing.

    blob.bin        the rewritten libraries
    manifest.json   what the blob holds (rewrite.py's manifest)
    licences.json   the notice each library states in the image
    artifact.json   what ties the three to the release and to the tools

artifact.json names the release (its ID, the SHA-256 of its manifest and of
the system partition the libraries were read from), the digest and layout
version of the blob, the digest of the other two files, the libraries the
rewrite was asked for, and the SHA-256 of every file the rewrite is a function
of (the rewriter, its tables and tools/aot/libraries.txt). The inputs must
match the tree being built, with a rewriter exception for descriptor-pinned
legacy v3 blobs.

`build` runs on the Mac against an installed release and needs an fsck.erofs
that decodes Zstandard (README.md). `verify` reads the directory and, with
`--release --fsck-erofs`, checks the I8MM inventory against the source ELFs.
`describe` prints a new acceptance descriptor. For native I8MM it must
reproduce the blob from the release with the current tools.
`verify --accepted` checks the artifact against an existing descriptor.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import filecmp
import hashlib
import json
import mmap
import os
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

import elf64
import rewrite

ARTIFACT_SCHEMA = 1
ARTIFACT_FILES = ("artifact.json", "blob.bin", "licences.json", "manifest.json")
BLOB_MAGIC = b"UMLAOT20"
BLOB_MIN_VERSION = 4
LEGACY_BLOB_MAGIC = b"UMLAOT19"
LEGACY_BLOB_VERSION = 3
# The release fields of the blob header, which rewrite.py writes and the
# runtime compares with the release a launch boots: the ID, then the SHA-256
# of the release's manifest and of its system partition.
BLOB_RELEASE_ID_OFFSET = 0x30
BLOB_RELEASE_ID_BYTES = 96
BLOB_MANIFEST_SHA256_OFFSET = BLOB_RELEASE_ID_OFFSET + BLOB_RELEASE_ID_BYTES
BLOB_SYSTEM_SHA256_OFFSET = BLOB_MANIFEST_SHA256_OFFSET + 32
BLOB_HEADER_BYTES = BLOB_SYSTEM_SHA256_OFFSET + 32
# The layout the runtime reads (tools/aot/rewrite.py: build_blob and
# Library.fill_entries; darwin/cpu/arm64/aot/aot_runtime.cpp): a header, one
# record for each library, the ENTER routine, the units in library order and
# the page-digest hash. A unit holds a library's native code, its entry table
# (one record of GROUP_RECORD bytes for each GROUP_WORDS source words: a byte
# for each word, then the signed anchor, relative to the record) and the
# stored hash of each of its text pages.
BLOB_HEADER = struct.Struct("<8sIIIIIIII")
BLOB_LIBRARY_RECORD = 256
BLOB_LIBRARY_FIELDS = struct.Struct("<QQIIIIQIIII")
BLOB_LIBRARY_FIELDS_AT = 152
BLOB_PAGE = 4096
BLOB_PAGE_HASH_BYTES = 32
BLOB_GROUP_WORDS = 16
BLOB_GROUP_RECORD = BLOB_GROUP_WORDS + 4
BLOB_HASH_SLOT = struct.Struct("<QII")
# The registers and routines of a unit's native code that the entry table is
# read through (tools/aot/rewrite.py: T0, T1, T2, _entry_jump and the refill
# thunk): a lookup forms the table's address in T0, an access whose probe
# misses names its word in T1 and enters a refill routine that sets T2.
NATIVE_T0, NATIVE_T1, NATIVE_T2 = 26, 27, 28
NATIVE_REFILL_TOTALS = (1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64)
NATIVE_LSR_T2_T1_6 = 0xD3400000 | 6 << 16 | 63 << 10 | NATIVE_T1 << 5 | NATIVE_T2
# Every file the blob is a function of, relative to the repository root.
GENERATOR_INPUTS = (
    "tools/aot/a64decode.py",
    "tools/aot/asm.py",
    "tools/aot/elf64.py",
    "tools/aot/extract_image.py",
    "tools/aot/libraries.txt",
    "tools/aot/licences.py",
    "tools/aot/rewrite.py",
    "tests/unit/arm64/a64_instruction_decode_partitions.tsv",
    "darwin/cpu/arm64/layout/assembly_offsets.h",
)
ACCEPTED_DESCRIPTOR = "android/lineage-24/metadata/accepted-aot.env"
ACCEPTED_FIELDS = (
    ("LINEAGE24_ACCEPTED_AOT_SCHEMA", True),
    ("LINEAGE24_ACCEPTED_AOT_RELEASE_ID", False),
    ("LINEAGE24_ACCEPTED_AOT_ARTIFACT_SHA256", False),
    ("LINEAGE24_ACCEPTED_AOT_BLOB_SHA256", False),
    ("LINEAGE24_ACCEPTED_AOT_BLOB_VERSION", True),
    ("LINEAGE24_ACCEPTED_AOT_ARCHIVES", False),
)
# The one switch for an archive of Andarium's Release or AltStore configuration: the
# component is in its iOS device runtimes, and allowed in its app, only when the
# descriptor says "yes". Every other product takes an accepted artifact.
ARCHIVES_KEY = "LINEAGE24_ACCEPTED_AOT_ARCHIVES"
ARCHIVE_STATES = ("no", "yes")
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
RELEASE_ID_RE = re.compile(r"^[a-z0-9][a-z0-9._-]{0,63}$")


class ArtifactError(Exception):
    pass


def fail(message: str) -> None:
    raise ArtifactError(message)


def repository_root() -> Path:
    return Path(__file__).resolve().parents[2]


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        while chunk := handle.read(8 << 20):
            digest.update(chunk)
    return digest.hexdigest()


def _no_duplicates(pairs: list) -> dict:
    result: dict = {}
    for key, value in pairs:
        if key in result:
            fail(f"repeated JSON key {key!r}")
        result[key] = value
    return result


def _read_json(path: Path, digest: str | None = None) -> tuple[dict, str]:
    try:
        data = path.read_bytes()
        actual = hashlib.sha256(data).hexdigest()
        if digest is not None and actual != digest:
            fail(f"{path.name} differs from the artifact's digest")
        value = json.loads(data.decode("utf-8"), object_pairs_hook=_no_duplicates)
    except (OSError, ValueError) as error:
        fail(f"{path}: {error}")
    if not isinstance(value, dict):
        fail(f"{path}: not a JSON object")
    return value, actual


def load_json(path: Path) -> dict:
    return _read_json(path)[0]


def library_list(repo: Path) -> tuple[list[str], list[str]]:
    """The libraries and the boot-code patterns of tools/aot/libraries.txt."""
    libraries: list[str] = []
    boot: list[str] = []
    for line in (repo / "tools/aot/libraries.txt").read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        kind, _, path = line.partition(" ")
        if kind not in ("library", "boot") or not path.startswith("/") or " " in path:
            fail(f"tools/aot/libraries.txt: unrecognised line: {line}")
        (libraries if kind == "library" else boot).append(path)
    return libraries, boot


def blob_version(repo: Path) -> int:
    """BLOB_VERSION of the rewriter in the tree."""
    match = re.search(r"^BLOB_VERSION = (\d+)$", (repo / "tools/aot/rewrite.py").read_text(), re.M)
    if match is None:
        fail("tools/aot/rewrite.py states no BLOB_VERSION")
    return int(match.group(1))


def generator_digests(repo: Path) -> dict[str, str]:
    try:
        return {path: sha256_file(repo / path) for path in GENERATOR_INPUTS}
    except OSError as error:
        fail(f"cannot read a generator input: {error}")


def generator_changes(description: dict, repo: Path) -> list[str]:
    """The files the rewrite is a function of that are not what the artifact
    was built with, in tree order; a file the artifact does not record or the
    tree lacks counts."""
    recorded = description["generator"]
    changed = []
    for path in GENERATOR_INPUTS:
        try:
            current = sha256_file(repo / path)
        except OSError:
            current = None
        if recorded.get(path) != current:
            changed.append(path)
    return changed


def release_identity(release: Path) -> dict:
    """What a release states that an artifact binds to. Where the release records
    the digests of its partitions, its layout must state the recorded ones."""
    android = str(repository_root() / "android/lineage-24/tools")
    if android not in sys.path:
        sys.path.append(android)
    import android_image

    manifest_path = release / "release-manifest.json"
    layout_path = release / "guest/partition-layout.json"
    manifest = load_json(manifest_path)
    layout = load_json(layout_path)
    release_id = manifest.get("release_id")
    if not isinstance(release_id, str) or not RELEASE_ID_RE.match(release_id):
        fail(f"{manifest_path}: no valid release_id")
    partitions = [
        entry
        for entry in layout.get("system_disk", {}).get("partitions", [])
        if entry.get("name") == "system"
    ]
    if len(partitions) != 1 or not SHA256_RE.match(str(partitions[0].get("sha256"))):
        fail(f"{layout_path}: no system partition digest")
    record = android_image.manifest_partition_record(manifest, ArtifactError)
    if record is not None:
        android_image.check_layout_record(layout_path.read_bytes(), record, ArtifactError)
    return {
        "release_id": release_id,
        "directory_name": manifest.get("directory_name"),
        "release_manifest_sha256": sha256_file(manifest_path),
        "system_partition_sha256": partitions[0]["sha256"],
    }


def read_blob_header(blob: Path) -> tuple[bytes, int, dict]:
    """The magic, the layout version and the release the header names (ID,
    manifest digest, system partition digest) of a blob."""
    with open(blob, "rb") as handle:
        return parse_blob_header(handle.read(BLOB_HEADER_BYTES))


def parse_blob_header(header: bytes) -> tuple[bytes, int, dict]:
    """read_blob_header of a blob's first bytes, wherever they came from (the
    code section of a packaged framework)."""
    if len(header) < BLOB_HEADER_BYTES:
        fail("blob.bin is shorter than its header")
    magic, version = struct.unpack_from("<8sI", header, 0)
    raw = header[BLOB_RELEASE_ID_OFFSET:BLOB_MANIFEST_SHA256_OFFSET]
    return (
        magic,
        version,
        {
            "release_id": raw.split(b"\0", 1)[0].decode("ascii", "replace"),
            "release_manifest_sha256": header[
                BLOB_MANIFEST_SHA256_OFFSET:BLOB_SYSTEM_SHA256_OFFSET
            ].hex(),
            "system_partition_sha256": header[BLOB_SYSTEM_SHA256_OFFSET:BLOB_HEADER_BYTES].hex(),
        },
    )


def check_blob_format(magic: str, version: int) -> None:
    """Check that the magic and version are compatible independently of freshness."""
    if magic == LEGACY_BLOB_MAGIC.decode():
        if version != LEGACY_BLOB_VERSION:
            fail(f"layout mark {magic} requires version {LEGACY_BLOB_VERSION}, found {version}")
    elif magic == BLOB_MAGIC.decode():
        if version < BLOB_MIN_VERSION:
            fail(
                f"layout mark {magic} requires at least version {BLOB_MIN_VERSION}, found {version}"
            )
    else:
        fail(
            f"the artifact's blob has layout mark {magic}, the "
            f"tools of this tree read {BLOB_MAGIC.decode()}: it was built "
            "for another layout and needs building again"
        )


_I8MM_WATCH_MASKS = (
    (0xBF00F400, 0x0F00F000),
    *(
        (0x9FE0FC00, value)
        for value in (0x0E809C00, 0x0E80A400, 0x0E80AC00, 0x0E40EC00, 0x0E40FC00, 0x0EC0FC00)
    ),
    (0xBFFFFC00, 0x0EA16800),
    (0xFFFFFC00, 0x1E634000),
    (0x1E000000, 0x04000000),
    (0x9E000000, 0x80000000),
)
_I8MM_WATCH = tuple(
    tuple(
        (mask, value)
        for mask, value in _I8MM_WATCH_MASKS
        if ((mask & 0x1F000000) & (group << 24)) == value & 0x1F000000
    )
    for group in range(32)
)


def _watched_instruction(word: int) -> bool:
    family = _I8MM_WATCH[(word >> 24) & 31]
    return bool(family and any(word & mask == value for mask, value in family))


def _i8mm_inventory(libraries, index, name, broken):
    native = {}
    stepped = set()
    if index >= len(libraries):
        return native, stepped
    library = libraries[index]
    if not isinstance(library, dict):
        broken("malformed manifest library")
    entry = library.get("i8mm")
    if entry is None:
        return native, stepped
    if (
        library.get("path") != name
        or not isinstance(entry, dict)
        or set(entry) != {"native", "stepped"}
    ):
        broken("malformed manifest I8MM inventory")

    def aligned(value):
        return type(value) is int and value >= 0 and value % 4 == 0

    pairs, steps = entry["native"], entry["stepped"]
    if (
        not isinstance(pairs, list)
        or not isinstance(steps, list)
        or any(
            not isinstance(pair, (tuple, list))
            or len(pair) != 2
            or not all(aligned(value) for value in pair)
            for pair in pairs
        )
        or not all(aligned(value) for value in steps)
    ):
        broken("malformed manifest I8MM offsets")
    native = dict(pairs)
    stepped = set(steps)
    if (
        len(native) != len(pairs)
        or len(set(native.values())) != len(pairs)
        or len(stepped) != len(steps)
        or native.keys() & stepped
    ):
        broken("manifest I8MM offsets are not one-to-one")
    if native and name not in rewrite.I8MM_DISPATCHED:
        broken("native I8MM in a library outside the dispatched allow-list")
    return native, stepped


def _entry_target(table, table_at, number):
    group, entry = divmod(number, BLOB_GROUP_WORDS)
    record = group * BLOB_GROUP_RECORD
    delta = table[record + entry]
    if not delta:
        return None
    (relative,) = struct.unpack_from("<i", table, record + BLOB_GROUP_WORDS)
    return table_at + record + relative + 4 * delta


def _branch_target(blob, at):
    (word,) = struct.unpack_from("<I", blob, at)
    if word & 0xFC000000 != 0x14000000:
        return None
    return at + 4 * _signed(word & 0x3FFFFFF, 26)


def _check_i8mm_entries(blob, base, start, table_at, words, table, rows_from, stop, native, broken):
    for source, code in native.items():
        number = (source - base) // 4
        if not 0 <= number < words:
            broken(f"I8MM source {source:#x} lies outside the table's span")
        at = _entry_target(table, table_at, number)
        if at is not None and rows_from <= at <= stop - 4:
            at = _branch_target(blob, at)
        if at is None or not start <= at < table_at:
            broken(f"I8MM source {source:#x} does not have a code entry")
        (first,) = struct.unpack_from("<I", blob, at)
        if first & 0xFFC003FF == 0xD1000318 and at + 8 < table_at:
            (second,) = struct.unpack_from("<I", blob, at + 4)
            if second & 0xFFF8001F == 0xB7F80018:
                at += 8
            elif (
                second == 0xB6F80058
                and at + 12 < table_at
                and _branch_target(blob, at + 8) is not None
            ):
                at += 12
        if at != start + code:
            broken(f"I8MM source {source:#x} does not reach its recorded code position")


def _check_i8mm_source(blob, name, base, start, table, words, inventory, source, broken):
    native, stepped = inventory
    try:
        elf = elf64.Elf(source(name).read_bytes())
        text = elf.executable_segment()
    except (OSError, ValueError, elf64.ElfError, struct.error) as error:
        broken(f"cannot read the source ELF: {error}")
    exact = set()
    contents = elf.data[text.offset : text.offset + text.filesz // 4 * 4]
    for index, (word,) in enumerate(struct.iter_unpack("<I", contents)):
        if ((word >> 24) & 31) not in (14, 15) or not rewrite.i8mm_encoding(word):
            continue
        at = text.vaddr + 4 * index
        number = (at - base) // 4
        if 0 <= number < words:
            group, entry = divmod(number, BLOB_GROUP_WORDS)
            if table[group * BLOB_GROUP_RECORD + entry]:
                exact.add(at)
    if native.keys() | stepped != exact:
        broken("the native and stepped I8MM offsets do not cover all source sites")
    if native:
        allowed = rewrite.i8mm_symbol_ranges(elf)
        for at, code in native.items():
            if not any(lo <= at < hi for lo, hi in allowed):
                broken(f"I8MM source {at:#x} is outside a sized _i8mm symbol")
            if elf.read_vaddr(at, 4) != blob[start + code : start + code + 4]:
                broken(f"I8MM source {at:#x} differs from its copied word")


def check_blob_layout(blob, manifest=None, source=None) -> None:
    """Refuse a blob whose offsets, counts and entries do not lie where the
    runtime reads them (`blob` is its bytes or a map of them).

    The runtime checks the header, the records and the page-digest hash once,
    when it admits the directory; this check does that and also reads the
    entry table of every library, which the runtime does not read through
    before the guest runs: a group's anchor and entries must name native code
    inside the library's unit, and a table must not run past it."""
    size = len(blob)
    if size < BLOB_HEADER_BYTES:
        fail("blob.bin is shorter than its header")
    (_, _, header_bytes, libraries, records, enter, hash_at, slots, _) = BLOB_HEADER.unpack_from(
        blob, 0
    )
    if libraries == 0:
        fail("blob.bin holds no library")
    if (
        records < BLOB_HEADER_BYTES
        or records + BLOB_LIBRARY_RECORD * libraries > enter
        or enter >= size
    ):
        fail("blob.bin: the library records do not lie between the header and ENTER")
    if slots == 0 or slots & (slots - 1):
        fail(f"blob.bin: the page-digest hash has {slots} slots, not a power of two")
    if hash_at > size or BLOB_HASH_SLOT.size * slots > size - hash_at:
        fail("blob.bin: the page-digest hash runs past the end of the blob")

    units = []
    inventory = [] if manifest is None else manifest.get("libraries", [])
    if not isinstance(inventory, list) or len(inventory) > libraries:
        fail("manifest.json has an invalid library inventory")
    for index in range(libraries):
        at = records + BLOB_LIBRARY_RECORD * index
        name = bytes(blob[at : at + 96]).split(b"\0", 1)[0].decode("ascii", "replace")
        (
            table_base,
            table_end,
            table_offset,
            table_words,
            _,
            pages,
            _,
            _,
            _,
            unit_offset,
            page_hashes,
        ) = BLOB_LIBRARY_FIELDS.unpack_from(blob, at + BLOB_LIBRARY_FIELDS_AT)
        units.append(
            (
                name,
                table_base,
                table_end,
                table_offset,
                table_words,
                pages,
                unit_offset,
                page_hashes,
            )
        )
    starts = [unit[6] for unit in units]
    if (
        starts[0] <= enter
        or any(a >= b for a, b in zip(starts, starts[1:]))
        or starts[-1] >= hash_at
    ):
        fail("blob.bin: the units are not in order between ENTER and the page-digest hash")
    if enter % 4 or starts[0] % 4:
        fail("blob.bin: ENTER is not word-aligned")
    for at in range(enter, starts[0], 4):
        (word,) = struct.unpack_from("<I", blob, at)
        if _watched_instruction(word):
            fail(f"blob.bin: watched instruction {word:08x} in ENTER")

    for index, (name, base, end, table_at, words, pages, start, hashes) in enumerate(units):
        stop = starts[index + 1] if index + 1 < libraries else hash_at

        def broken(what: str) -> None:
            fail(f"blob.bin: library {index} ({name}): {what}")

        if base > end or (end - base) % 4 or words != (end - base) // 4:
            broken("the table's span is not the words it names")
        groups = (words + BLOB_GROUP_WORDS - 1) // BLOB_GROUP_WORDS
        if table_at < start or table_at + BLOB_GROUP_RECORD * groups > stop:
            broken("the entry table is not inside the unit")
        if pages * BLOB_PAGE < end - base:
            broken("the stored page hashes do not cover the table's span")
        if hashes < start or hashes + BLOB_PAGE_HASH_BYTES * pages > stop:
            broken("the stored page hashes are not inside the unit")
        if hashes < table_at + BLOB_GROUP_RECORD * groups:
            broken("the stored page hashes do not follow the entry table")
        table = bytes(blob[table_at : table_at + BLOB_GROUP_RECORD * groups])
        # An entry names code (before the table) or a row of branches (after
        # the table and the page hashes, which the generator lays out in that
        # order, rows last): never the table or the hashes, and a group's
        # entries lie in one of the two.
        rows_from = hashes + BLOB_PAGE_HASH_BYTES * pages
        if any(at % 4 for at in (start, table_at, rows_from, stop)):
            broken("the code and rows are not word-aligned")
        group = 0
        for *entries, relative in struct.iter_unpack("<16Bi", table):
            top = max(entries)
            if top:
                record = table_at + BLOB_GROUP_RECORD * group
                anchor = record + relative
                low = anchor + 4 * min(filter(None, entries))
                high = anchor + 4 * top
                if (
                    anchor % 4
                    or high >= stop
                    or not ((start <= low and high < table_at) or rows_from <= low)
                ):
                    broken(
                        f"group {group}'s anchor and entries name "
                        "native code outside the unit's code and rows"
                    )
                if low >= rows_from:
                    for delta in filter(None, entries):
                        at = anchor + 4 * delta
                        if struct.unpack_from("<I", blob, at)[0] == 0:
                            broken(f"group {group} points to a zero row word at {at:#x}")
            group += 1

        for at in range(rows_from, stop, 4):
            (word,) = struct.unpack_from("<I", blob, at)
            if word == 0:
                continue
            target = _branch_target(blob, at)
            if target is None or not start <= target < table_at:
                broken(f"row word {word:08x} at {at:#x} is not a branch into its unit's code")

        native, stepped = _i8mm_inventory(inventory, index, name, broken)
        _check_native_table(blob, start, table_at, words, broken, native)
        _check_i8mm_entries(
            blob, base, start, table_at, words, table, rows_from, stop, native, broken
        )
        if source is not None:
            _check_i8mm_source(
                blob, name, base, start, table, words, (native, stepped), source, broken
            )

    occupied = 0
    digests = bytes(blob[hash_at : hash_at + BLOB_HASH_SLOT.size * slots])
    for slot, (digest, library, page) in enumerate(BLOB_HASH_SLOT.iter_unpack(digests)):
        if digest == 0:
            continue
        occupied += 1
        if library >= libraries or page >= units[library][5]:
            fail(
                f"blob.bin: the page-digest hash names library {library} "
                f"page {page}, which the blob does not hold"
            )
        # A lookup probes from the digest's own slot to an empty one, so
        # every slot in between must be occupied.
        probe = digest & (slots - 1)
        while probe != slot:
            if not digests[BLOB_HASH_SLOT.size * probe : BLOB_HASH_SLOT.size * probe + 8].strip(
                b"\0"
            ):
                fail("blob.bin: the page-digest hash has an entry a lookup cannot reach")
            probe = (probe + 1) & (slots - 1)
    if occupied >= slots:
        fail("blob.bin: the page-digest hash has no empty slot")


def _signed(value: int, bits: int) -> int:
    return value - (1 << bits) if value >> (bits - 1) else value


def _refill_slot(code, index: int):
    """The word a refill stub at `index` (a MOVZ of T1 and a branch) names,
    when the branch leads to a refill routine, else None."""
    count = len(code)
    slot = (code[index] >> 5) & 0xFFFF
    at = index
    for _ in range(4):
        if at + 1 >= count or (code[at + 1] & 0xFC000000) != 0x14000000:
            return None
        at = at + 1 + _signed(code[at + 1] & 0x3FFFFFF, 26)
        # A stub of a later 64 KiB of the table supplies the rest of the
        # slot before it branches on; a routine for a probe that left the
        # first byte adjusts the address and falls into the next.
        while (
            0 <= at < count and (code[at] & 0xFFC003FF) == 0x91000000 | NATIVE_T0 << 5 | NATIVE_T0
        ):
            at += 1
        if not 0 <= at < count:
            return None
        word = code[at]
        if (word & 0xFFE0001F) == 0xF2A00000 | NATIVE_T1:
            slot |= ((word >> 5) & 0xFFFF) << 16
            continue
        if (word & 0xFFE0001F) == 0xD2800000 | NATIVE_T2:
            imm = (word >> 5) & 0xFFFF
            if imm & 0xFF in (0, 1) and imm >> 8 in NATIVE_REFILL_TOTALS:
                return slot
        return None
    return None


def _check_native_table(blob, start: int, table_at: int, words: int, broken, native) -> None:
    """The native code of a unit reads the entry table the record names, and
    every word a miss restarts through it has an entry.

    The runtime finds the table by the record; the code forms its address
    itself (ADRP and ADD, the head of every lookup the unit makes), so a
    record that names another table sends the native lookups through a table
    nothing checked. A load or store whose probe misses refills and starts
    again through the table at its own word (a MOVZ of the word's byte offset
    into T1 and a branch to a refill routine); a zero byte there is a word
    without an entry, which the lookup answers for an indirect branch and a
    restart cannot, and it would branch to the group's anchor."""
    count = (table_at - start) // 4
    if count <= 0:
        broken("the unit has no native code before its entry table")
    code = memoryview(bytes(blob[start : start + 4 * count])).cast("I")
    positions = set(native.values())
    lookups = 0
    for index in range(count):
        word = code[index]
        family = _I8MM_WATCH[(word >> 24) & 31]
        if family and any(word & mask == value for mask, value in family):
            position = 4 * index
            if position not in positions or not rewrite.i8mm_encoding(word):
                broken(
                    f"watched instruction {word:08x} at {position:#x} "
                    "is not a recorded native I8MM word"
                )
            positions.remove(position)
        if (word & 0x9F00001F) == 0x90000000 | NATIVE_T0:
            # Nothing else forms an address in T0 by ADRP: one that does not
            # head a lookup (a shifted ADD, another instruction after it, or
            # the end of the code before them) would read a table nothing
            # checked.
            if (
                index + 2 >= count
                or (code[index + 1] & 0xFFC003FF) != 0x91000000 | NATIVE_T0 << 5 | NATIVE_T0
                or code[index + 2] != NATIVE_LSR_T2_T1_6
            ):
                broken(f"word {index} forms an address in T0 that is not the head of a lookup")
            pages = _signed(((word >> 5) & 0x7FFFF) << 2 | (word >> 29) & 3, 21)
            address = (
                ((start + 4 * index) & ~0xFFF) + (pages << 12) + ((code[index + 1] >> 10) & 0xFFF)
            )
            if address != table_at:
                broken(
                    f"a lookup at word {index} reads the table at "
                    f"{address:#x}, not the record's {table_at:#x}"
                )
            lookups += 1
        elif (word & 0xFFE0001F) == 0xD2800000 | NATIVE_T1:
            slot = _refill_slot(code, index)
            if slot is None:
                continue
            number = slot // 4
            if slot % 4 or number >= words:
                broken(f"the refill at word {index} names slot {slot:#x}, outside the table's span")
            record = table_at + BLOB_GROUP_RECORD * (number // BLOB_GROUP_WORDS)
            if blob[record + number % BLOB_GROUP_WORDS] == 0:
                broken(f"the refill at word {index} restarts word {number}, which has no entry")
    if lookups == 0:
        broken("the native code reads no entry table")
    if positions:
        broken(f"recorded I8MM position {min(positions):#x} has no native I8MM word")


def _check_blob_file(path: Path, manifest: dict, source=None) -> None:
    with open(path, "rb") as handle:
        with mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ) as blob:
            check_blob_layout(blob, manifest, source)


def _source_file(root: Path, mounts: dict[str, Path], name: str) -> Path:
    # The generator records canonical guest paths after following image
    # links. Do not turn a record's raw name into a host path.
    if rewrite.follow_in_image(root, mounts, name) != name:
        fail(f"{name!r} is not a canonical regular file of the image")
    path = rewrite.resolve_library(root, mounts, name).resolve()
    if not any(path.is_relative_to(directory.resolve()) for directory in (root, *mounts.values())):
        fail(f"{name!r} is outside the image")
    return path


def _check_regular_files(artifact: Path) -> None:
    if artifact.is_symlink() or not artifact.is_dir():
        fail(f"{artifact}: not a regular directory")
    names = set()
    for entry in artifact.iterdir():
        mode = entry.lstat().st_mode
        if not stat.S_ISREG(mode):
            fail(f"{artifact}: {entry.name} is not a regular file")
        names.add(entry.name)
    if names != set(ARTIFACT_FILES):
        fail(
            f"{artifact}: files differ from the artifact's "
            f"(missing={sorted(set(ARTIFACT_FILES) - names)}, "
            f"extra={sorted(names - set(ARTIFACT_FILES))})"
        )


ARTIFACT_KEYS = {"schema", "release", "blob", "files", "libraries", "generator"}
RELEASE_KEYS = ("release_id", "release_manifest_sha256", "system_partition_sha256")
BLOB_KEYS = {"bytes", "sha256", "magic", "version"}


def verify(
    artifact: Path,
    *,
    repo: Path | None = None,
    release: Path | None = None,
    accepted: Path | None = None,
    generator: bool = True,
    fsck_erofs: Path | None = None,
    _sources: tuple[Path, dict[str, Path]] | None = None,
) -> dict:
    """Check an artifact directory and return its artifact.json.

    With `release`, the artifact must be the one built from that release's
    system partition. With `accepted`, it must be the one the descriptor
    names. With `generator`, the rewrite inputs must match, except for the
    rewriter itself when an accepted descriptor pins a legacy v3 blob."""
    description, _, _ = _verify(
        artifact,
        repo=repo,
        release=release,
        accepted=accepted,
        generator=generator,
        fsck_erofs=fsck_erofs,
        sources=_sources,
    )
    return description


def _verify(
    artifact: Path,
    *,
    repo: Path | None = None,
    release: Path | None = None,
    accepted: Path | None = None,
    generator: bool = True,
    fsck_erofs: Path | None = None,
    sources: tuple[Path, dict[str, Path]] | None = None,
) -> tuple[dict, str, dict]:
    if fsck_erofs is not None and release is None:
        fail("--fsck-erofs requires --release")
    repo = repo or repository_root()
    _check_regular_files(artifact)
    description, description_sha = _read_json(artifact / "artifact.json")
    if set(description) != ARTIFACT_KEYS:
        fail("artifact.json keys differ from the artifact contract")
    if description["schema"] != ARTIFACT_SCHEMA:
        fail(f"artifact.json schema is not {ARTIFACT_SCHEMA}")
    bound = description["release"]
    if (
        not isinstance(bound, dict)
        or set(bound) != set(RELEASE_KEYS)
        or not RELEASE_ID_RE.match(str(bound["release_id"]))
        or not SHA256_RE.match(str(bound["release_manifest_sha256"]))
        or not SHA256_RE.match(str(bound["system_partition_sha256"]))
    ):
        fail("artifact.json release is malformed")
    blob = description["blob"]
    if (
        not isinstance(blob, dict)
        or set(blob) != BLOB_KEYS
        or not SHA256_RE.match(str(blob["sha256"]))
        or not isinstance(blob["magic"], str)
        or not isinstance(blob["version"], int)
        or not isinstance(blob["bytes"], int)
    ):
        fail("artifact.json blob is malformed")
    check_blob_format(blob["magic"], blob["version"])
    legacy = blob["magic"] == LEGACY_BLOB_MAGIC.decode()
    files = description["files"]
    if (
        not isinstance(files, dict)
        or set(files) != {"licences.json", "manifest.json"}
        or not all(SHA256_RE.match(str(value)) for value in files.values())
    ):
        fail("artifact.json files are malformed")
    libraries = description["libraries"]
    if (
        not isinstance(libraries, dict)
        or set(libraries) != {"library", "boot"}
        or not all(
            isinstance(value, list) and all(isinstance(item, str) for item in value)
            for value in libraries.values()
        )
    ):
        fail("artifact.json libraries are malformed")

    blob_path = artifact / "blob.bin"
    if blob_path.stat().st_size != blob["bytes"] or sha256_file(blob_path) != blob["sha256"]:
        fail("blob.bin differs from the artifact's digest")
    magic, version, header_release = read_blob_header(blob_path)
    if magic != (LEGACY_BLOB_MAGIC if legacy else BLOB_MAGIC) or version != blob["version"]:
        fail(
            "blob.bin header differs from artifact.json (layout mark "
            f"{magic.decode('ascii', 'replace')} version {version}, "
            f"artifact.json names {blob['magic']} version {blob['version']})"
        )
    for key in RELEASE_KEYS:
        if header_release[key] != bound[key]:
            fail(f"blob.bin names another release than artifact.json ({key})")
    manifest, _ = _read_json(artifact / "manifest.json", files["manifest.json"])
    if (
        manifest.get("release_id") != bound["release_id"]
        or manifest.get("blob_bytes") != blob["bytes"]
    ):
        fail("manifest.json differs from the blob")
    licences, _ = _read_json(artifact / "licences.json", files["licences.json"])
    if licences.get("release_id") != bound["release_id"]:
        fail("licences.json names another release")

    if generator:
        recorded = description["generator"]
        if not isinstance(recorded, dict):
            fail("artifact.json generator is malformed")
        current = generator_digests(repo)
        if set(recorded) != set(current):
            fail("artifact.json names other generator inputs than the tree")
        changed = generator_changes(description, repo)
        # Descriptor-pinned compatible blobs may keep their old rewriter.
        # The archive checker still reports the rewriter as a pending input.
        pinned_previous = accepted is not None and (legacy or blob["version"] == 4)
        if pinned_previous:
            changed = [path for path in changed if path != "tools/aot/rewrite.py"]
        if changed:
            fail(
                "the artifact was built with other generator inputs than "
                f"this tree's: {', '.join(changed)}"
            )
        if not pinned_previous and blob["version"] != blob_version(repo):
            fail("the blob's layout version is not the tree's BLOB_VERSION")
        listed_libraries, listed_boot = library_list(repo)
        if libraries != {"library": listed_libraries, "boot": listed_boot}:
            fail("the artifact's library list is not tools/aot/libraries.txt")

    if release is not None:
        identity = release_identity(release)
        for key in RELEASE_KEYS:
            if bound[key] != identity[key]:
                fail(f"the artifact was not built from this release ({key})")
    if accepted is not None:
        expected = read_accepted(accepted)
        values = accepted_values(description, description_sha)
        for key, _ in ACCEPTED_FIELDS:
            if key != ARCHIVES_KEY and expected[key] != values[key]:
                fail(f"the artifact differs from accepted descriptor {key}")
    if sources is not None:
        root, mounts = sources
        _check_blob_file(blob_path, manifest, lambda name: _source_file(root, mounts, name))
    elif fsck_erofs is not None and not legacy:
        with tempfile.TemporaryDirectory(prefix=".aot-source-", dir=artifact.parent) as scratch:
            root, mounts = _extract_sources(
                release, fsck_erofs, Path(scratch), repo, libraries["library"]
            )
            _check_blob_file(blob_path, manifest, lambda name: _source_file(root, mounts, name))
    else:
        _check_blob_file(blob_path, manifest)
    return description, description_sha, manifest


def accepted_values(
    description: dict, artifact_json_sha256: str, archives: str = "no"
) -> dict[str, str]:
    return {
        "LINEAGE24_ACCEPTED_AOT_SCHEMA": str(description["schema"]),
        "LINEAGE24_ACCEPTED_AOT_RELEASE_ID": description["release"]["release_id"],
        "LINEAGE24_ACCEPTED_AOT_ARTIFACT_SHA256": artifact_json_sha256,
        "LINEAGE24_ACCEPTED_AOT_BLOB_SHA256": description["blob"]["sha256"],
        "LINEAGE24_ACCEPTED_AOT_BLOB_VERSION": str(description["blob"]["version"]),
        ARCHIVES_KEY: archives,
    }


def render_accepted(description: dict, artifact_json_sha256: str, archives: str = "no") -> str:
    if archives not in ARCHIVE_STATES:
        fail(f"archives must be one of {ARCHIVE_STATES}")
    values = accepted_values(description, artifact_json_sha256, archives)
    lines = [
        "# SPDX-License-Identifier: GPL-2.0-or-later",
        "# Accepted AOT artifact of an Android release (tools/aot/release_artifact.py).",
    ]
    for key, numeric in ACCEPTED_FIELDS:
        lines.append(f"{key}={values[key]}" if numeric else f"{key}='{values[key]}'")
    return "\n".join(lines) + "\n"


def read_accepted(path: Path) -> dict[str, str]:
    values: dict[str, str] = {}
    for number, line in enumerate(path.read_text().splitlines(), 1):
        if not line or line.startswith("#"):
            continue
        match = re.fullmatch(r"([A-Z0-9_]+)=(?:'([^']*)'|([0-9]+))", line)
        if match is None:
            fail(f"{path}:{number}: unrecognised line")
        key = match.group(1)
        if key in values:
            fail(f"{path}:{number}: repeated key {key}")
        values[key] = match.group(2) if match.group(2) is not None else match.group(3)
    if set(values) != {key for key, _ in ACCEPTED_FIELDS}:
        fail(f"{path}: keys differ from the accepted-artifact contract")
    if values[ARCHIVES_KEY] not in ARCHIVE_STATES:
        fail(f"{path}: {ARCHIVES_KEY} is not one of {ARCHIVE_STATES}")
    return values


def trees_for(libraries: list[str]) -> list[tuple[str, str]]:
    """The images beyond the system partition the libraries come from, in
    first-use order: ("apex", name) for a path under /apex/<name>, and
    ("partition", name) for one under /vendor, /product, /system_ext or
    /odm (darwin/cpu/arm64/aot/CMakeLists.txt does the same for a build that
    generates)."""
    trees: list[tuple[str, str]] = []
    for library in libraries:
        apex = re.match(r"^/apex/([^/]+)/", library)
        partition = re.match(r"^/(vendor|product|system_ext|odm)/", library)
        tree = (
            ("apex", apex.group(1))
            if apex
            else ("partition", partition.group(1))
            if partition
            else None
        )
        if tree and tree not in trees:
            trees.append(tree)
    return trees


def _run(arguments: list[str]) -> None:
    subprocess.run(arguments, check=True)


def write_description(
    staging: Path, identity: dict, libraries: list[str], boot: list[str], repo: Path
) -> dict:
    """Write artifact.json for the blob, manifest and notices in `staging`."""
    magic, version, _ = read_blob_header(staging / "blob.bin")
    description = {
        "schema": ARTIFACT_SCHEMA,
        "release": {key: identity[key] for key in RELEASE_KEYS},
        "blob": {
            "bytes": (staging / "blob.bin").stat().st_size,
            "sha256": sha256_file(staging / "blob.bin"),
            "magic": magic.decode("ascii", "replace"),
            "version": version,
        },
        "files": {name: sha256_file(staging / name) for name in ("licences.json", "manifest.json")},
        "libraries": {"library": libraries, "boot": boot},
        "generator": generator_digests(repo),
    }
    (staging / "artifact.json").write_text(json.dumps(description, indent=2, sort_keys=True) + "\n")
    return description


def _extract_sources(release, fsck_erofs, work, repo, libraries):
    extract = [
        sys.executable,
        "-B",
        str(repo / "tools/aot/extract_image.py"),
        "--release",
        str(release),
        "--fsck-erofs",
        str(fsck_erofs),
    ]
    image = work / "image"
    _run([*extract, "--out", str(image)])
    mounts = {}
    for kind, name in trees_for(libraries):
        directory = work / f"{kind}-{name}"
        if kind == "apex":
            _run(
                [
                    *extract,
                    "--apex",
                    name,
                    "--system-root",
                    str(image / "root"),
                    "--out",
                    str(directory),
                ]
            )
            mounts[f"/apex/{name}"] = directory / "root"
        else:
            _run([*extract, "--partition", name, "--out", str(directory)])
            mounts[f"/{name}"] = directory / "root"
    return image / "root", mounts


def _rewrite_release(root, mounts, output, repo, identity, libraries, boot, jobs):
    mount_args = [
        arg for guest, directory in mounts.items() for arg in ("--mount", f"{guest}={directory}")
    ]
    command = [
        sys.executable,
        "-B",
        str(repo / "tools/aot/rewrite.py"),
        "--root",
        str(root),
        *mount_args,
        "--release-id",
        identity["release_id"],
        "--release-manifest-sha256",
        identity["release_manifest_sha256"],
        "--system-partition-sha256",
        identity["system_partition_sha256"],
        "--out",
        str(output),
    ]
    for path in (*libraries, *boot):
        command += ["--library", path]
    if jobs:
        command += ["--jobs", str(jobs)]
    _run(command)


def describe(
    artifact: Path,
    *,
    release: Path | None = None,
    fsck_erofs: Path | None = None,
    archives: str = "no",
    repo: Path | None = None,
    jobs: int = 0,
) -> str:
    """Issue a descriptor for a structurally verified, qualified artifact."""
    if fsck_erofs is not None and release is None:
        fail("--fsck-erofs requires --release")
    repo = repo or repository_root()
    description, digest, manifest = _verify(artifact, repo=repo, release=release)
    if any(unit["i8mm"]["native"] for unit in manifest.get("libraries", []) if unit.get("i8mm")):
        if release is None or fsck_erofs is None:
            fail("describe of a native I8MM artifact requires --release and --fsck-erofs")
        libraries, boot = library_list(repo)
        with tempfile.TemporaryDirectory(prefix=".aot-qualify-", dir=artifact.parent) as scratch:
            work = Path(scratch)
            root, mounts = _extract_sources(release, fsck_erofs, work, repo, libraries)
            output = work / "rewritten"
            _rewrite_release(
                root, mounts, output, repo, description["release"], libraries, boot, jobs
            )
            regenerated = output / "blob.bin"
            if sha256_file(regenerated) != description["blob"]["sha256"] or not filecmp.cmp(
                regenerated, artifact / "blob.bin", shallow=False
            ):
                fail("blob.bin differs from the blob regenerated from --release")
    return render_accepted(description, digest, archives)


def build(
    release: Path, fsck_erofs: Path, out: Path, *, repo: Path | None = None, jobs: int = 0
) -> dict:
    """Build the artifact of an installed release into `out` (which must not
    exist)."""
    repo = repo or repository_root()
    if out.exists() or out.is_symlink():
        fail(f"{out} exists")
    identity = release_identity(release)
    libraries, boot = library_list(repo)
    out.parent.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=f".{out.name}.", dir=out.parent))
    try:
        root, mounts = _extract_sources(release, fsck_erofs, work, repo, libraries)
        rewritten = work / "rewritten"
        _rewrite_release(root, mounts, rewritten, repo, identity, libraries, boot, jobs)
        staging = work / "artifact"
        staging.mkdir()
        for name in ("blob.bin", "licences.json", "manifest.json"):
            shutil.copyfile(rewritten / name, staging / name)
        description = write_description(staging, identity, libraries, boot, repo)
        verify(staging, repo=repo, release=release, _sources=(root, mounts))
        os.replace(staging, out)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    return description


def install(
    artifact: Path,
    release: Path,
    destination_root: Path,
    *,
    repo: Path | None = None,
    accepted: Path | None = None,
) -> Path:
    """Verify an artifact against the release it was built from and copy it
    below `destination_root`, in a directory named like the release's."""
    repo = repo or repository_root()
    identity = release_identity(release)
    verify(artifact, repo=repo, release=release, accepted=accepted)
    name = identity["directory_name"]
    if not isinstance(name, str) or "/" in name or name in ("", ".", ".."):
        fail("the release names no directory")
    if destination_root.is_symlink():
        fail("destination root must not be a symlink")
    destination = destination_root / name
    if destination.exists() or destination.is_symlink():
        fail("the AOT artifact is already installed")
    destination_root.mkdir(parents=True, exist_ok=True)
    staging = Path(tempfile.mkdtemp(prefix=f".{name}.", dir=destination_root))
    try:
        for file in ARTIFACT_FILES:
            shutil.copyfile(artifact / file, staging / file, follow_symlinks=False)
        verify(staging, repo=repo, release=release, accepted=accepted)
        os.replace(staging, destination)
    except BaseException:
        shutil.rmtree(staging, ignore_errors=True)
        raise
    return destination


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    commands = parser.add_subparsers(dest="command", required=True)
    build_parser = commands.add_parser("build")
    build_parser.add_argument("--release", type=Path, required=True)
    build_parser.add_argument("--fsck-erofs", type=Path, required=True)
    build_parser.add_argument("--out", type=Path, required=True)
    build_parser.add_argument("--jobs", type=int, default=0)
    verify_parser = commands.add_parser("verify")
    verify_parser.add_argument("--artifact", type=Path, required=True)
    verify_parser.add_argument("--release", type=Path)
    verify_parser.add_argument(
        "--fsck-erofs", type=Path, help="extract --release and check source I8MM words"
    )
    verify_parser.add_argument("--accepted", type=Path)
    verify_parser.add_argument("--no-generator", action="store_true")
    describe_parser = commands.add_parser("describe")
    describe_parser.add_argument("--artifact", type=Path, required=True)
    describe_parser.add_argument("--release", type=Path)
    describe_parser.add_argument("--fsck-erofs", type=Path)
    describe_parser.add_argument("--jobs", type=int, default=0)
    describe_parser.add_argument(
        "--archives",
        choices=ARCHIVE_STATES,
        default="no",
        help="whether the archive configurations may carry the component",
    )
    install_parser = commands.add_parser("install")
    install_parser.add_argument("--artifact", type=Path, required=True)
    install_parser.add_argument("--release", type=Path, required=True)
    install_parser.add_argument("--destination-root", type=Path)
    arguments = parser.parse_args(argv)
    repo = repository_root()
    try:
        if arguments.command == "build":
            description = build(
                arguments.release.resolve(),
                arguments.fsck_erofs.resolve(),
                arguments.out.resolve(),
                jobs=arguments.jobs,
            )
            print(
                f"built the AOT artifact of "
                f"{description['release']['release_id']}: "
                f"{description['blob']['bytes']} bytes, sha256 "
                f"{description['blob']['sha256']}"
            )
        elif arguments.command == "verify":
            description = verify(
                arguments.artifact.resolve(),
                release=arguments.release.resolve() if arguments.release else None,
                accepted=arguments.accepted.resolve() if arguments.accepted else None,
                generator=not arguments.no_generator,
                fsck_erofs=arguments.fsck_erofs,
            )
            print(f"AOT artifact of {description['release']['release_id']} verified")
        elif arguments.command == "describe":
            sys.stdout.write(
                describe(
                    arguments.artifact.resolve(),
                    release=arguments.release,
                    fsck_erofs=arguments.fsck_erofs,
                    archives=arguments.archives,
                    jobs=arguments.jobs,
                )
            )
        else:
            root = arguments.destination_root or repo / ".build/android/aot"
            destination = install(
                arguments.artifact.resolve(), arguments.release.resolve(), root.resolve()
            )
            print(f"installed AOT artifact: {destination}")
    except ArtifactError as error:
        print(f"release_artifact.py: {error}", file=sys.stderr)
        return 1
    except subprocess.CalledProcessError as error:
        print(f"release_artifact.py: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
