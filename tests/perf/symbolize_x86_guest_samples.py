#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Rank the files of an image by their share of an x86-64 guest profile.

The profile comes from the x86-64 gadget engine's guest sampler
(DARWIN_UML_X86_GUEST_SAMPLES, darwin/cpu/x86_64/gadgets/guest_sampler.hpp)
and, for the macOS x86-64 JIT, a FEXCore code map the embedding writes
(DARWIN_UML_X86_JIT_CODE_MAP). Neither names a file: the host sees code only
as pages of bytes. Each page is known by a content digest (the first eight
bytes of the SHA-256 of its 4 KiB; code_page_digest.hpp), and this tool finds the
same digest among the executable pages of the ELF and PE files under the
trees given with --root. A sampled block then belongs to the file, section
and symbol that page and offset lie in; where a file has no symbol the table
says so.

ELF files are placed by their program headers and section headers, symbols
come from .symtab and .dynsym. PE files are placed by their section table
(each executable section as the loader lays it out in memory) and, for
symbols, by the export table: an export is the nearest one at or before the
address, so it is an approximation. Nothing is fetched: no debug-info download
and no symbol server.

Input is untrusted: every count, size and extent of a profile, a code map or
an ELF or PE header is checked before it is used, and a file that is not a
regular file (a link, a pipe) is not opened. The work is bounded before it is
done: the pages an image maps, the pages of all the trees and the entries of a
map directory each have a limit. A bad profile or map, a malformed x86 ELF or
PE image, or a limit reached is one error line and a non-zero exit. A file of
a tree that is no such image (another machine, no ELF or PE header, not a
regular file) is skipped and counted.

A page whose digest no file of the trees has is anonymous (a JIT's output, a
page of a loader's relocated copy, or a file outside the trees). It is
reported with the size and protection of the run of pages around it that the
host sees; the host sees runs of pages, not the guest kernel's mappings, so a
run may span several, and a capped one is a lower bound.

usage: symbolize_x86_guest_samples.py [PROFILE] [--root LABEL=DIR ...]
       [--code-map FILE_OR_DIR] [--top N] [--symbols N] [--json]
Labels name where a tree lives: system (the system image), seed, data (the
data disk) or any word.
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import bisect
import collections
import dataclasses
import hashlib
import json
import mmap
import os
import pathlib
import stat
import struct
import sys

PAGE = 4096
IMAGE_SCN_MEM_EXECUTE = 0x20000000
IMAGE_SCN_CNT_CODE = 0x00000020
PF_X = 1
PT_LOAD = 1
SHT_SYMTAB = 2
SHT_DYNSYM = 11
SHT_NOBITS = 8
SHF_ALLOC = 2
SHF_EXECINSTR = 4
ELF_MACHINES = {3: "i386", 62: "x86-64"}
PE_MACHINES = {0x14C: "i386", 0x8664: "x86-64"}
CODE_MAP_EXTERNAL = (0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFFF)
CODE_MAP_EXECUTABLE = {(0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFEE), (0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFEF)}


RESERVED_DIGESTS = (0, 0xFFFFFFFFFFFFFFFF)


def unreserved_digest(value: int) -> int:
    """0 means "no digest" and all-ones is FEXCore's code-map sentinel."""
    return 1 if value in RESERVED_DIGESTS else value


def page_digest(page: bytes) -> int:
    """The 64-bit content identity of one 4 KiB page, as code_page_digest.hpp
    computes it: the first eight bytes of its SHA-256, big-endian."""
    return unreserved_digest(int.from_bytes(hashlib.sha256(page).digest()[:8], "big"))


class FormatError(ValueError):
    pass


class UnsupportedImage(FormatError):
    """A file that is not an x86 ELF or PE image: it is skipped, where a
    malformed image of those is an error."""


class UnreadableFile(FormatError):
    """A file of a tree that could not be opened as a regular file."""


# The most of anything an input may claim, past which it is refused rather
# than expanded.
MAX_PROGRAM_HEADERS = 4096
MAX_SECTION_HEADERS = 65535
MAX_PE_SECTIONS = 96
MAX_SYMBOL_TABLES = 4
MAX_SYMBOL_BYTES = 1 << 28
MAX_EXPORTS = 1 << 16
MAX_PROFILE_BYTES = 1 << 30
MAX_PROFILE_LINE = 1 << 20
MAX_PROFILE_RECORDS = 1 << 24
MAX_MAP_BYTES = 1 << 30
MAX_MAP_FILES = 4096
MAX_MAP_ENTRIES = 1 << 24
MAX_MAP_NAME = 4096
# The executable pages one image may map, and all the trees together.
MAX_IMAGE_PAGES = 1 << 20
MAX_INDEX_PAGES = 1 << 21
MAX_COUNT = (1 << 63) - 1
MAX_WORD = (1 << 64) - 1


def open_regular(path: pathlib.Path | str) -> tuple[int, os.stat_result]:
    """A descriptor for a regular file, opened without following a link and
    without waiting for a writer, with its status."""
    flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC
    try:
        descriptor = os.open(path, flags)
    except OSError as error:
        raise UnreadableFile(f"cannot read {path}: {error.strerror}") from None
    try:
        status = os.fstat(descriptor)
    except OSError as error:
        os.close(descriptor)
        raise UnreadableFile(f"cannot read {path}: {error.strerror}") from None
    if not stat.S_ISREG(status.st_mode):
        os.close(descriptor)
        raise UnreadableFile(f"cannot read {path}: not a regular file")
    return descriptor, status


def page_spans(extents: list[tuple[int, int]]) -> list[tuple[int, int]]:
    """The runs of pages (first, last) that byte extents (offset, length)
    touch, each page in one run however the extents overlap. The pages are
    not listed: a run is as short to hold as it is long."""
    spans = sorted(
        (offset // PAGE, (offset + length - 1) // PAGE) for offset, length in extents if length > 0
    )
    runs: list[tuple[int, int]] = []
    last = -1
    for first, final in spans:
        first = max(first, last + 1)
        if final >= first:
            runs.append((first, final))
            last = final
    return runs


def span_pages(spans: list[tuple[int, int]]) -> int:
    return sum(final - first + 1 for first, final in spans)


def merged_pages(extents: list[tuple[int, int]]) -> list[int]:
    """The indexes of the pages that byte extents (offset, length) touch,
    each page once, however the extents overlap."""
    return [page for first, final in page_spans(extents) for page in range(first, final + 1)]


def checked_spans(
    spans: list[tuple[int, int]], file_size: int, allowance: int
) -> list[tuple[int, int]]:
    """`spans` if the image maps no more pages than its file can hold (and
    `allowance` more, for sections that begin inside a page), and no more
    than an image may. An image whose sections overlap in the file would
    otherwise be read and hashed once for each."""
    pages = span_pages(spans)
    if pages > MAX_IMAGE_PAGES or pages > file_size // PAGE + 1 + allowance:
        raise FormatError(f"the executable sections map {pages} pages, more than the file holds")
    return spans


# ---- ELF -------------------------------------------------------------------


@dataclasses.dataclass(frozen=True)
class Section:
    name: str
    flags: int
    address: int
    offset: int
    size: int


@dataclasses.dataclass(frozen=True)
class Segment:
    offset: int
    file_size: int
    address: int
    flags: int


class ElfFile:
    """The parts of an x86 ELF file the profile needs, read from `data`."""

    def __init__(self, data) -> None:
        self.data = data
        self._raw_sections: list[tuple] = []
        size = len(data)
        # What is not an x86 little-endian ELF file is not this tool's
        # image; what is one, and is cut or inconsistent, is an error.
        if size < 20 or data[:4] != b"\x7fELF" or data[5] != 1:
            raise UnsupportedImage("not a little-endian ELF file")
        if data[4] not in (1, 2):
            raise UnsupportedImage("unknown ELF class")
        if struct.unpack_from("<H", data, 18)[0] not in ELF_MACHINES:
            raise UnsupportedImage("not an x86 ELF file")
        self.wide = data[4] == 2
        if size < (64 if self.wide else 52):
            raise FormatError("truncated ELF header")
        try:
            machine = struct.unpack_from("<H", data, 18)[0]
            self.machine = ELF_MACHINES[machine]
            if self.wide:
                (phoff, shoff) = struct.unpack_from("<QQ", data, 32)
                (phentsize, phnum, shentsize, shnum, shstrndx) = struct.unpack_from(
                    "<HHHHH", data, 54
                )
            else:
                (phoff, shoff) = struct.unpack_from("<II", data, 28)
                (phentsize, phnum, shentsize, shnum, shstrndx) = struct.unpack_from(
                    "<HHHHH", data, 42
                )
            self.segments = self._segments(phoff, phentsize, phnum)
            self.sections = self._sections(shoff, shentsize, shnum, shstrndx)
        except struct.error:
            raise FormatError("truncated ELF header") from None
        self._symbols: list[tuple[int, int, str]] | None = None
        self._starts: list[int] = []

    def _segments(self, phoff: int, size: int, count: int) -> list[Segment]:
        if count == 0:
            return []
        minimum = 56 if self.wide else 32
        if size < minimum:
            raise FormatError("program header entries are too small")
        if count > MAX_PROGRAM_HEADERS:
            raise FormatError("too many program headers")
        if phoff + size * count > len(self.data):
            raise FormatError("program headers lie past the end of the file")
        segments = []
        for index in range(count):
            at = phoff + index * size
            if self.wide:
                kind, flags, offset, address, _, file_size = struct.unpack_from(
                    "<IIQQQQ", self.data, at
                )
            else:
                kind, offset, address, _, file_size, _, flags = struct.unpack_from(
                    "<IIIIIII", self.data, at
                )
            if kind != PT_LOAD:
                continue
            # What a segment maps is checked against the file before any
            # page of it is counted.
            if flags & PF_X and file_size and offset + file_size > len(self.data):
                raise FormatError("a segment lies past the end of the file")
            segments.append(Segment(offset, file_size, address, flags))
        return segments

    def _sections(self, shoff: int, size: int, count: int, names_index: int) -> list[Section]:
        # An ELF file may have no sections: the segments place the code on
        # their own. A table that is declared has to be there.
        if count == 0 or shoff == 0:
            return []
        minimum = 64 if self.wide else 40
        if size < minimum:
            raise FormatError("section header entries are too small")
        if count > MAX_SECTION_HEADERS:
            raise FormatError("too many section headers")
        if shoff + size * count > len(self.data):
            raise FormatError("the section table lies past the end of the file")
        raw = []
        for index in range(count):
            at = shoff + index * size
            if self.wide:
                fields = struct.unpack_from("<IIQQQQIIQQ", self.data, at)
            else:
                fields = struct.unpack_from("<IIIIIIIIII", self.data, at)
            # A section that has bytes in the file (all but SHT_NULL and
            # SHT_NOBITS) has them all.
            if (
                fields[1] not in (0, SHT_NOBITS)
                and fields[5]
                and fields[4] + fields[5] > len(self.data)
            ):
                raise FormatError("a section lies past the end of the file")
            raw.append(fields)
        self._raw_sections = raw
        names = b""
        if 0 < names_index < len(raw):
            offset, length = raw[names_index][4], raw[names_index][5]
            if offset + length <= len(self.data):
                names = bytes(self.data[offset : offset + length])
        sections = []
        for fields in raw:
            start = fields[0]
            end = names.find(b"\0", start) if names else -1
            name = names[start:end].decode("latin-1") if end >= 0 else ""
            sections.append(Section(name, fields[2], fields[3], fields[4], fields[5]))
        return sections

    def executable_spans(self) -> list[tuple[int, int]]:
        """Runs of the file's pages that an executable segment maps."""
        return checked_spans(
            page_spans(
                [
                    (segment.offset, segment.file_size)
                    for segment in self.segments
                    if segment.flags & PF_X
                ]
            ),
            len(self.data),
            0,
        )

    def executable_pages(self) -> list[int]:
        """Indexes of the file's pages that an executable segment maps."""
        return [
            page for first, final in self.executable_spans() for page in range(first, final + 1)
        ]

    def page(self, index: int) -> bytes:
        """The page as a mapping of the file holds it: zeros past the end."""
        chunk = bytes(self.data[index * PAGE : (index + 1) * PAGE])
        return chunk + bytes(PAGE - len(chunk))

    def address_of(self, offset: int) -> int | None:
        for segment in self.segments:
            if segment.offset <= offset < segment.offset + segment.file_size:
                return segment.address + offset - segment.offset
        return None

    def section_at(self, address: int) -> str:
        for section in self.sections:
            if (
                section.flags & SHF_ALLOC
                and section.address <= address < section.address + section.size
            ):
                return section.name
        return "?"

    def symbol_at(self, address: int) -> tuple[str, int] | None:
        if self._symbols is None:
            self._symbols = self._load_symbols()
            self._starts = [value for value, _, _ in self._symbols]
        at = bisect.bisect_right(self._starts, address) - 1
        # The nearest symbol at or before the address that contains it; a
        # few earlier ones are tried for a short symbol inside a long one.
        for back in range(8):
            if at - back < 0:
                break
            value, size, name = self._symbols[at - back]
            if value <= address < value + max(size, 1):
                return name, address - value
        return None

    def _load_symbols(self) -> list[tuple[int, int, str]]:
        found: dict[tuple[int, str], int] = {}
        tables = 0
        for position, fields in enumerate(self._raw_sections):
            kind, link = fields[1], fields[6]
            if kind not in (SHT_SYMTAB, SHT_DYNSYM) or link >= len(self.sections):
                continue
            tables += 1
            if tables > MAX_SYMBOL_TABLES:
                break
            table = self.sections[position]
            names_section = self.sections[link]
            # A table or its names that the file cannot hold, or that claim
            # more than a symbol table can be, are not read.
            if (
                table.size > MAX_SYMBOL_BYTES
                or names_section.size > MAX_SYMBOL_BYTES
                or table.offset + table.size > len(self.data)
                or names_section.offset + names_section.size > len(self.data)
            ):
                continue
            names = bytes(
                self.data[names_section.offset : names_section.offset + names_section.size]
            )
            entry = 24 if self.wide else 16
            body = bytes(self.data[table.offset : table.offset + table.size])
            for at in range(0, len(body) - entry + 1, entry):
                if self.wide:
                    name, info, _, index, value, size = struct.unpack_from("<IBBHQQ", body, at)
                else:
                    name, value, size, info, _, index = struct.unpack_from("<IIIBBH", body, at)
                symbol_type = info & 15
                if index == 0 or index >= 0xFF00 or not value:
                    continue
                if symbol_type not in (0, 2, 10) or (symbol_type == 0 and not size):
                    continue
                end = names.find(b"\0", name)
                text = names[name:end].decode("latin-1") if end >= 0 else ""
                if not text or text.startswith("$"):
                    continue
                found[(value, text)] = size
        return sorted((value, size, name) for (value, name), size in found.items())


# ---- PE --------------------------------------------------------------------


@dataclasses.dataclass(frozen=True)
class PeSection:
    name: str
    virtual_size: int
    rva: int
    raw_size: int
    raw_offset: int
    flags: int

    @property
    def executable(self) -> bool:
        return bool(self.flags & (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE))

    @property
    def loaded_size(self) -> int:
        """The bytes of the section the loader copies, as it lays them out."""
        return min(self.raw_size, self.virtual_size or self.raw_size)


class PeFile:
    """The parts of an x86 PE image the profile needs. The loaded image is
    modelled as the section table says: each section at its RVA, zeros past
    its data, no relocation applied."""

    def __init__(self, data) -> None:
        self.data = data
        if len(data) < 0x40 or data[:2] != b"MZ":
            raise UnsupportedImage("not a PE file")
        try:
            self._parse(data)
        except struct.error:
            raise FormatError("truncated PE header") from None
        self._exports: list[tuple[int, str]] | None = None
        self._starts: list[int] = []

    def _parse(self, data) -> None:
        (lfanew,) = struct.unpack_from("<I", data, 0x3C)
        if lfanew + 4 > len(data) or data[lfanew : lfanew + 4] != b"PE\0\0":
            raise UnsupportedImage("not a PE file")
        if lfanew + 24 > len(data):
            raise FormatError("truncated PE header")
        machine, count, _, _, _, optional_size, _ = struct.unpack_from("<HHIIIHH", data, lfanew + 4)
        if machine not in PE_MACHINES:
            raise UnsupportedImage("not an x86 PE file")
        self.machine = PE_MACHINES[machine]
        optional = lfanew + 24
        (magic,) = struct.unpack_from("<H", data, optional)
        directory = optional + (112 if magic == 0x20B else 96)
        self.export_rva = self.export_size = 0
        if magic in (0x10B, 0x20B) and optional_size >= directory - optional + 8:
            self.export_rva, self.export_size = struct.unpack_from("<II", data, directory)
        if count > MAX_PE_SECTIONS:
            raise FormatError("too many PE sections")
        table = optional + optional_size
        if table + 40 * count > len(data):
            raise FormatError("the PE section table lies past the end of the file")
        self.sections = []
        for index in range(count):
            at = table + index * 40
            name, vsize, rva, raw_size, raw_offset = struct.unpack_from("<8sIIII", data, at)
            (flags,) = struct.unpack_from("<I", data, at + 36)
            section = PeSection(
                name.rstrip(b"\0").decode("latin-1"), vsize, rva, raw_size, raw_offset, flags
            )
            # What a section loads comes out of the file: the data must be
            # there before a page of it is counted or an export read.
            if section.loaded_size and raw_offset + section.loaded_size > len(data):
                raise FormatError("a PE section's data lies past the end of the file")
            self.sections.append(section)

    def executable_spans(self) -> list[tuple[int, int]]:
        """Runs of the loaded image's pages that an executable section has
        data in."""
        return checked_spans(
            page_spans(
                [
                    (section.rva, section.loaded_size)
                    for section in self.sections
                    if section.executable
                ]
            ),
            len(self.data),
            MAX_PE_SECTIONS,
        )

    def executable_pages(self) -> list[int]:
        """Indexes of the loaded image's pages that an executable section
        has data in."""
        return [
            page for first, final in self.executable_spans() for page in range(first, final + 1)
        ]

    def page(self, index: int) -> bytes:
        image = bytearray(PAGE)
        base = index * PAGE
        for section in self.sections:
            if not section.executable:
                continue
            low = max(base, section.rva)
            high = min(base + PAGE, section.rva + section.loaded_size)
            if low >= high:
                continue
            start = section.raw_offset + low - section.rva
            chunk = bytes(self.data[start : start + high - low])
            image[low - base : low - base + len(chunk)] = chunk
        return bytes(image)

    def section_at(self, rva: int) -> str:
        for section in self.sections:
            if section.rva <= rva < section.rva + max(section.virtual_size, section.raw_size):
                return section.name
        return "?"

    def symbol_at(self, rva: int) -> tuple[str, int] | None:
        if self._exports is None:
            self._exports = self._load_exports()
            self._starts = [value for value, _ in self._exports]
        at = bisect.bisect_right(self._starts, rva) - 1
        if at < 0:
            return None
        value, name = self._exports[at]
        # An export names the code from its entry to the next one's, so a
        # long distance means the code is not an export's.
        if rva - value > 0x10000:
            return None
        return name, rva - value

    def _read_rva(self, rva: int, size: int) -> bytes:
        for section in self.sections:
            if section.rva <= rva < section.rva + section.raw_size:
                start = section.raw_offset + rva - section.rva
                return bytes(self.data[start : start + size])
        return b""

    def _load_exports(self) -> list[tuple[int, str]]:
        if not self.export_rva:
            return []
        try:
            return self._read_exports()
        except struct.error:
            return []

    def _read_exports(self) -> list[tuple[int, str]]:
        header = self._read_rva(self.export_rva, 40)
        if len(header) < 40:
            return []
        (
            _,
            _,
            _,
            _,
            _,
            base,
            functions,
            names,
            address_of_functions,
            address_of_names,
            address_of_ordinals,
        ) = struct.unpack("<IIHHIIIIIII", header)
        # No DLL has more exports than a 16-bit ordinal names.
        if functions > MAX_EXPORTS or names > MAX_EXPORTS:
            return []
        table = self._read_rva(address_of_functions, 4 * functions)
        name_table = self._read_rva(address_of_names, 4 * names)
        ordinal_table = self._read_rva(address_of_ordinals, 2 * names)
        if (
            len(table) < 4 * functions
            or len(name_table) < 4 * names
            or len(ordinal_table) < 2 * names
        ):
            return []
        named: dict[int, str] = {}
        for index in range(names):
            (name_rva,) = struct.unpack_from("<I", name_table, 4 * index)
            (ordinal,) = struct.unpack_from("<H", ordinal_table, 2 * index)
            raw = self._read_rva(name_rva, 256)
            named[ordinal] = raw.split(b"\0", 1)[0].decode("latin-1")
        found = []
        for index in range(functions):
            (rva,) = struct.unpack_from("<I", table, 4 * index)
            # An RVA inside the export directory forwards to another DLL.
            if not rva or self.export_rva <= rva < self.export_rva + self.export_size:
                continue
            found.append((rva, named.get(index, f"ordinal#{base + index}")))
        return sorted(found)


# ---- the files of the trees ------------------------------------------------


@dataclasses.dataclass
class IndexedFile:
    path: str
    root: str
    kind: str
    size: int
    content_id: str
    image: ElfFile | PeFile
    order: int = 0

    def locate(self, page: int, offset: int) -> tuple[str, str]:
        """The section and symbol (with its offset) at `offset` in the
        indexed page `page`. A file that changed or went since it was
        indexed has neither."""
        try:
            if isinstance(self.image, ElfFile):
                address = self.image.address_of(page * PAGE + offset)
                if address is None:
                    return "?", ""
                section = self.image.section_at(address)
                symbol = self.image.symbol_at(address)
            else:
                address = page * PAGE + offset
                section = self.image.section_at(address)
                symbol = self.image.symbol_at(address)
        except (FormatError, struct.error):
            return "?", ""
        return section, f"{symbol[0]}+{symbol[1]:#x}" if symbol else ""


class Index:
    """The executable pages of the ELF and PE files under the roots."""

    def __init__(self) -> None:
        self.files: list[IndexedFile] = []
        self.pages: dict[int, list[tuple[int, int]]] = {}
        self.labels: dict[str, int] = {}
        self.skipped = 0
        # The executable pages hashed so far, against MAX_INDEX_PAGES.
        self.pages_hashed = 0

    def add_root(self, label: str, root: pathlib.Path) -> None:
        self.labels.setdefault(label, len(self.labels))
        for directory, names, files in os.walk(root):
            names.sort()
            for name in sorted(files):
                path = pathlib.Path(directory) / name
                shown = str(path.relative_to(root))
                try:
                    # Links are not followed, and a file is opened as it
                    # is checked: a link put in its place meanwhile is refused.
                    if not stat.S_ISREG(os.lstat(path).st_mode):
                        continue
                    self.add_file(label, path, shown)
                except (OSError, UnsupportedImage, UnreadableFile):
                    self.skipped += 1
                except (FormatError, struct.error, ValueError) as error:
                    # An x86 ELF or PE image that is malformed: the tree is
                    # not one to rank by.
                    raise FormatError(f"{shown}: {error}") from None

    def add_file(self, label: str, path: pathlib.Path, shown: str) -> None:
        self.labels.setdefault(label, len(self.labels))
        descriptor, status = open_regular(path)
        try:
            size = status.st_size
            magic = os.pread(descriptor, 4, 0)
            if magic[:4] != b"\x7fELF" and magic[:2] != b"MZ":
                return
            with mmap.mmap(descriptor, 0, access=mmap.ACCESS_READ) as data:
                image: ElfFile | PeFile = ElfFile(data) if magic[:4] == b"\x7fELF" else PeFile(data)
                # The work is counted before any page is read or hashed.
                spans = image.executable_spans()
                pages = span_pages(spans)
                if self.pages_hashed + pages > MAX_INDEX_PAGES:
                    raise FormatError(
                        f"the trees hold more than {MAX_INDEX_PAGES} executable pages"
                    )
                self.pages_hashed += pages
                digests = [
                    (index, page_digest(image.page(index)))
                    for first, final in spans
                    for index in range(first, final + 1)
                ]
                # The map closes with this block: symbols are read from the
                # file again, in slices, when a lookup asks.
                image.data = _LazyFile(path, status)
        finally:
            os.close(descriptor)
        if not digests:
            return
        identity = hashlib.sha256(
            b"".join(digest.to_bytes(8, "little") for _, digest in digests)
            + size.to_bytes(8, "little")
        ).hexdigest()[:16]
        position = len(self.files)
        self.files.append(
            IndexedFile(
                shown,
                label,
                "ELF" if isinstance(image, ElfFile) else "PE",
                size,
                identity,
                image,
                self.labels[label],
            )
        )
        for index, digest in digests:
            self.pages.setdefault(digest, []).append((position, index))

    def find(self, digest: int) -> list[tuple[IndexedFile, int]]:
        return [(self.files[position], page) for position, page in self.pages.get(digest, [])]


class _LazyFile:
    """The bytes of a large file, read in slices when a lookup asks. Each
    slice opens the file the way the index did and is refused if the file is
    not the one that was indexed."""

    def __init__(self, path: pathlib.Path, status: os.stat_result) -> None:
        self.path = path
        self.size = status.st_size
        self.identity = (status.st_dev, status.st_ino)

    def __len__(self) -> int:
        return self.size

    def __getitem__(self, key):
        descriptor, status = open_regular(self.path)
        try:
            if (status.st_dev, status.st_ino) != self.identity or status.st_size != self.size:
                raise FormatError(f"{self.path} changed since it was indexed")
            if isinstance(key, slice):
                start, stop, _ = key.indices(self.size)
                return os.pread(descriptor, max(stop - start, 0), start)
            return os.pread(descriptor, 1, key)[0]
        finally:
            os.close(descriptor)


# ---- the profile -----------------------------------------------------------


@dataclasses.dataclass
class Block:
    count: int
    epoch: int
    generation: int
    begin: int
    end: int
    mode: str
    thread: int
    digest: int


@dataclasses.dataclass
class PageInfo:
    digest: int
    protection: str
    immutable: bool
    run_begin: int
    run_end: int
    capped: bool


@dataclasses.dataclass
class Profile:
    header: dict[str, int]
    blocks: list[Block]
    pages: dict[tuple[int, int, int, int], PageInfo]
    code: dict[int, list[tuple[int, int]]]
    host: list[tuple[int, str]]
    gadget: list[tuple[int, str]]


def _decimal(text: str, what: str, limit: int = MAX_COUNT) -> int:
    if not (text.isascii() and text.isdigit()) or len(text) > 20:
        raise FormatError(f"{what} {text[:24]!r} is not a count")
    value = int(text)
    if value > limit:
        raise FormatError(f"{what} {text} is out of range")
    return value


def _word(text: str, what: str) -> int:
    try:
        value = int(text, 0)
    except ValueError:
        raise FormatError(f"{what} {text[:24]!r} is not a number") from None
    if not 0 <= value <= MAX_WORD:
        raise FormatError(f"{what} {text[:24]!r} is out of range")
    return value


def read_profile(path: pathlib.Path) -> Profile:
    descriptor, status = open_regular(path)
    if status.st_size > MAX_PROFILE_BYTES:
        os.close(descriptor)
        raise FormatError(f"{path}: larger than {MAX_PROFILE_BYTES} bytes")
    header: dict[str, int] = {}
    blocks: list[Block] = []
    pages: dict[tuple[int, int, int, int], PageInfo] = {}
    code: dict[int, list[tuple[int, int]]] = {}
    host: list[tuple[int, str]] = []
    gadget: list[tuple[int, str]] = []
    records = 0
    with os.fdopen(descriptor, "rb") as handle:
        for raw in iter(lambda: handle.readline(MAX_PROFILE_LINE + 1), b""):
            if len(raw) > MAX_PROFILE_LINE:
                raise FormatError(f"{path}: a line is longer than {MAX_PROFILE_LINE} bytes")
            line = raw.decode("utf-8", "replace").rstrip("\r\n")
            if line.startswith("# x86 guest code samples"):
                for field in line.split("\t")[1:]:
                    key, _, value = field.rpartition(" ")
                    if not key:
                        raise FormatError(f"{path}: the header's {field[:40]!r} has no name")
                    header[key] = _decimal(value, f"the header's {key[:24]}")
                continue
            if not line or line.startswith("#"):
                continue
            records += 1
            if records > MAX_PROFILE_RECORDS:
                raise FormatError(f"{path}: more than {MAX_PROFILE_RECORDS} records")
            fields = line.split("\t")
            kind = fields[0]
            try:
                if kind == "block":
                    block = Block(
                        _decimal(fields[1], "a sample count"),
                        _decimal(fields[2], "an epoch"),
                        _decimal(fields[3], "a generation"),
                        _word(fields[4], "a block begin"),
                        _word(fields[5], "a block end"),
                        fields[6],
                        _word(fields[7], "a thread"),
                        _word(fields[8], "a digest"),
                    )
                    if block.begin > block.end:
                        raise FormatError("a block ends before it begins")
                    if block.mode not in ("long64", "compat32"):
                        raise FormatError(f"unknown mode {block.mode[:16]!r}")
                    blocks.append(block)
                elif kind == "page":
                    run_begin = _word(fields[7], "a run begin")
                    run_end = _word(fields[8], "a run end")
                    if run_begin > run_end:
                        raise FormatError("a run ends before it begins")
                    if len(fields[5]) != 3 or any(c not in "rwx-" for c in fields[5]):
                        raise FormatError("a protection is not rwx or -")
                    digest = _word(fields[4], "a digest")
                    pages[
                        (
                            _decimal(fields[1], "an epoch"),
                            _decimal(fields[2], "a generation"),
                            _word(fields[3], "a page address"),
                            digest,
                        )
                    ] = PageInfo(
                        digest, fields[5], fields[6] == "1", run_begin, run_end, fields[9] == "1"
                    )
                elif kind == "code":
                    ranges = []
                    for item in fields[2].split(","):
                        low, _, high = item.partition("-")
                        begin, end = int(low, 16), int(high, 16)
                        if not 0 <= begin <= end <= PAGE:
                            raise FormatError("an executed range is not inside its page")
                        ranges.append((begin, end))
                    code[_word(fields[1], "a digest")] = ranges
                elif kind == "host":
                    host.append((_decimal(fields[1], "a sample count"), fields[2]))
                elif kind == "gadget":
                    gadget.append((_decimal(fields[1], "a sample count"), fields[2]))
            except (IndexError, ValueError) as error:
                raise FormatError(f"{path}: cannot read {line[:80]!r}: {error}") from None
    return Profile(header, blocks, pages, code, host, gadget)


@dataclasses.dataclass
class CodeMap:
    """What FEXCore code maps hold: for each file id, which block offsets
    were compiled, and how many page contents the recorder refused."""

    entries: dict[int, set[int]]
    refused: int = 0


def _read_map(
    path: pathlib.Path, descriptor: int, status: os.stat_result, result: CodeMap, budget: list[int]
) -> None:
    if status.st_size > MAX_MAP_BYTES:
        os.close(descriptor)
        raise FormatError(f"{path}: larger than {MAX_MAP_BYTES} bytes")
    with os.fdopen(descriptor, "rb") as handle:
        buffer = b""
        while True:
            chunk = handle.read(1 << 20)
            buffer += chunk
            at = 0
            while at + 12 <= len(buffer):
                file_id, offset = struct.unpack_from("<QI", buffer, at)
                marker = (file_id, offset)
                if marker == CODE_MAP_EXTERNAL:
                    # The library's id and its name, padded to four bytes.
                    if at + 20 > len(buffer):
                        break
                    end = buffer.find(b"\0", at + 20)
                    if end < 0:
                        if len(buffer) - at > MAX_MAP_NAME + 24:
                            raise FormatError(f"{path}: a library name has no end")
                        break
                    if end - at > MAX_MAP_NAME + 20:
                        raise FormatError(f"{path}: a library name is too long")
                    (library,) = struct.unpack_from("<Q", buffer, at + 12)
                    name = buffer[at + 20 : end]
                    # The recorder's own note of what it did not name: a
                    # library of id 0, which no page has.
                    if library == 0 and name.startswith(b"refused "):
                        digits = name[8:].decode("latin-1")
                        if digits.isascii() and digits.isdigit() and len(digits) <= 20:
                            result.refused += int(digits)
                    padded = (end + 1 - at + 3) & ~3
                    if at + padded > len(buffer):
                        break
                    at += padded
                elif marker in CODE_MAP_EXECUTABLE:
                    if at + 20 > len(buffer):
                        break
                    at += 20
                else:
                    budget[0] -= 1
                    if budget[0] < 0:
                        raise FormatError(f"code maps hold more than {MAX_MAP_ENTRIES} blocks")
                    result.entries.setdefault(file_id, set()).add(offset)
                    at += 12
            buffer = buffer[at:]
            if not chunk:
                break
        if buffer:
            raise FormatError(f"{path}: the map ends inside a record")


def read_code_map(path: pathlib.Path) -> CodeMap:
    """The entry blocks of FEXCore code maps. `path` is one file or a
    directory of them; in a directory only regular files are read, and a link
    or a pipe is left alone. The embedding writes the page digest as the id
    and the offset within the page."""
    result = CodeMap({})
    budget = [MAX_MAP_ENTRIES]
    try:
        if os.path.isdir(path) and not os.path.islink(path):
            # The entries are counted as they are read: a directory of
            # millions is refused at the limit, not listed first.
            names = []
            with os.scandir(path) as entries:
                for entry in entries:
                    names.append(entry.name)
                    if len(names) > MAX_MAP_FILES:
                        raise FormatError(f"{path}: more than {MAX_MAP_FILES} entries")
            for name in sorted(names):
                member = pathlib.Path(path) / name
                if not stat.S_ISREG(os.lstat(member).st_mode):
                    continue
                descriptor, status = open_regular(member)
                _read_map(member, descriptor, status, result, budget)
        else:
            descriptor, status = open_regular(path)
            _read_map(path, descriptor, status, result, budget)
    except OSError as error:
        raise FormatError(f"cannot read {path}: {error.strerror}") from None
    return result


# ---- attribution -----------------------------------------------------------


@dataclasses.dataclass
class Row:
    kind: str
    where: str
    path: str
    content_id: str = ""
    samples: int = 0
    executed_bytes: int = 0
    jit_entries: int = 0
    aliases: int = 0
    sections: collections.Counter = dataclasses.field(default_factory=collections.Counter)
    symbols: collections.Counter = dataclasses.field(default_factory=collections.Counter)


# What the sampler counts when a table is full or a carrier cannot be
# sampled, which the report says when any of it happened.
LIMIT_KEYS = (
    "dropped blocks",
    "dropped pages",
    "dropped code",
    "dropped host",
    "dropped gadgets",
    "skipped carriers",
    "failed dumps",
)


@dataclasses.dataclass
class Report:
    rows: list[Row]
    total_samples: int
    guest_samples: int
    host_samples: int
    unattributed_samples: int
    unmatched_executed_bytes: int
    unmatched_jit_entries: int
    top_host: list[tuple[int, str]]
    # Guest samples the profile counted but its tables had no room to list.
    lost_samples: int = 0
    # Of those, the samples whose page content the sampler could not name.
    ambiguous_samples: int = 0
    limits: dict[str, int] = dataclasses.field(default_factory=dict)
    skipped_files: int = 0
    refused_pages: int = 0


def describe_size(size: int) -> str:
    for unit, scale in (("GiB", 1 << 30), ("MiB", 1 << 20), ("KiB", 1 << 10)):
        if size >= scale:
            return f"{size / scale:.1f} {unit}"
    return f"{size} B"


def percent(part: int, whole: int) -> str:
    """`part` of `whole` to a tenth of a percent, in whole numbers."""
    tenths = part * 1000 // max(whole, 1)
    return f"{tenths // 10}.{tenths % 10}%"


def attribute(profile: Profile, index: Index, code_map: CodeMap | None = None) -> Report:
    by_file: dict[int, Row] = {}
    anonymous: dict[tuple[int, int, int, int, str], Row] = {}
    unresolved = Row("unresolved", "-", "[page not described]")
    listed = 0
    unattributed = 0

    def file_row(found: list[tuple[IndexedFile, int]]) -> tuple[Row, IndexedFile, int]:
        # Identical files under several names: the first root given, then
        # the path.
        chosen = min(found, key=lambda item: (item[0].order, item[0].path, item[1]))
        file, page = chosen
        row = by_file.setdefault(
            id(file),
            Row(
                file.kind,
                file.root,
                file.path,
                file.content_id,
                aliases=len({id(item[0]) for item in found}) - 1,
            ),
        )
        return row, file, page

    for block in profile.blocks:
        listed += block.count
        found = index.find(block.digest) if block.digest else []
        if found:
            row, file, page = file_row(found)
            section, symbol = file.locate(page, block.begin % PAGE)
            row.samples += block.count
            row.sections[section] += block.count
            row.symbols[symbol or f"{section} (no symbol)"] += block.count
            continue
        info = profile.pages.get(
            (block.epoch, block.generation, block.begin - block.begin % PAGE, block.digest)
        )
        if info is None:
            unresolved.samples += block.count
            unattributed += block.count
            continue
        key = (block.epoch, block.generation, info.run_begin, info.run_end, info.protection)
        label = (
            f"[anonymous {info.protection} {info.run_begin:#x}-{info.run_end:#x}, "
            f"{'at least ' if info.capped else ''}"
            f"{describe_size(info.run_end - info.run_begin)}]"
        )
        row = anonymous.setdefault(key, Row("anon", "-", label))
        row.samples += block.count
        unattributed += block.count

    unmatched_bytes = 0
    for digest, ranges in profile.code.items():
        found = index.find(digest)
        size = sum(high - low for low, high in ranges)
        if found:
            row, _, _ = file_row(found)
            row.executed_bytes += size
        else:
            unmatched_bytes += size

    unmatched_entries = 0
    for digest, offsets in (code_map.entries if code_map else {}).items():
        found = index.find(digest)
        if found:
            row, _, _ = file_row(found)
            row.jit_entries += len(offsets)
        else:
            unmatched_entries += len(offsets)

    rows = list(by_file.values()) + list(anonymous.values())
    if unresolved.samples:
        rows.append(unresolved)
    rows.sort(key=lambda row: (-row.samples, -row.executed_bytes, -row.jit_entries, row.path))
    # The profile's own count of guest samples is the whole; the blocks it
    # could list are what is attributed, and the rest were lost to a full
    # table.
    counted = profile.header.get("guest")
    guest = max(counted, listed) if counted is not None else listed
    host_samples = profile.header.get("host", 0)
    return Report(
        rows,
        guest + host_samples,
        guest,
        host_samples,
        unattributed,
        unmatched_bytes,
        unmatched_entries,
        sorted(profile.host, reverse=True)[:10],
        lost_samples=guest - listed,
        ambiguous_samples=min(profile.header.get("ambiguous", 0), guest - listed),
        limits={key: profile.header[key] for key in LIMIT_KEYS if profile.header.get(key)},
        skipped_files=index.skipped,
        refused_pages=code_map.refused if code_map else 0,
    )


def render(report: Report, top: int, symbols: int) -> str:
    lines = []
    total = max(report.guest_samples, 1)
    lines.append(
        f"guest samples {report.guest_samples}, host samples "
        f"{report.host_samples} "
        f"({percent(report.host_samples, report.total_samples)} of all), "
        f"not in a file {report.unattributed_samples} "
        f"({percent(report.unattributed_samples, total)} of guest)"
    )
    if report.lost_samples:
        lines.append(
            f"{report.lost_samples} guest samples "
            f"({percent(report.lost_samples, total)}) were counted "
            f"but not listed: {report.ambiguous_samples} ambiguous "
            "(their page's content had changed or was not "
            "described), the rest from full tables"
        )
    if report.limits:
        lines.append(
            "profile limits reached: "
            + ", ".join(f"{key} {value}" for key, value in report.limits.items())
        )
    lines.append(
        f"{'rank':>4} {'share':>6} {'samples':>8} {'kind':<6} "
        f"{'where':<8} {'code bytes':>10} {'jit entries':>11} "
        f"{'content id':<16}  path"
    )
    for rank, row in enumerate(report.rows[:top], 1):
        lines.append(
            f"{rank:>4} {percent(row.samples, total):>6} "
            f"{row.samples:>8} {row.kind:<6} {row.where:<8} "
            f"{row.executed_bytes if row.kind in ('ELF', 'PE') else '-':>10} "
            f"{row.jit_entries if row.kind in ('ELF', 'PE') else '-':>11} "
            f"{row.content_id or '-':<16}  {row.path}"
            f"{f' (+{row.aliases} identical)' if row.aliases else ''}"
        )
        for name, count in row.symbols.most_common(symbols):
            lines.append(f"{'':>20}{count:>8}  {name}")
    if len(report.rows) > top:
        rest = sum(row.samples for row in report.rows[top:])
        lines.append(f"      {len(report.rows) - top} more rows, {rest} samples")
    lines.append(
        f"executed code in pages no file of the trees has: "
        f"{report.unmatched_executed_bytes} bytes; JIT entry blocks "
        f"likewise: {report.unmatched_jit_entries}"
    )
    if report.refused_pages:
        lines.append(
            f"the JIT's code map refused {report.refused_pages} page "
            "contents: its blocks are not listed"
        )
    if report.skipped_files:
        lines.append(
            f"{report.skipped_files} files of the trees were skipped as unreadable or malformed"
        )
    return "\n".join(lines)


def as_json(report: Report) -> dict:
    return {
        "guest_samples": report.guest_samples,
        "host_samples": report.host_samples,
        "unattributed_samples": report.unattributed_samples,
        "lost_samples": report.lost_samples,
        "ambiguous_samples": report.ambiguous_samples,
        "profile_limits": report.limits,
        "skipped_files": report.skipped_files,
        "jit_refused_pages": report.refused_pages,
        "unmatched_executed_bytes": report.unmatched_executed_bytes,
        "unmatched_jit_entries": report.unmatched_jit_entries,
        "rows": [
            {
                "kind": row.kind,
                "where": row.where,
                "path": row.path,
                "content_id": row.content_id,
                "samples": row.samples,
                "executed_bytes": row.executed_bytes,
                "jit_entries": row.jit_entries,
                "identical_files": row.aliases,
                "sections": dict(row.sections.most_common()),
                "symbols": dict(row.symbols.most_common(20)),
            }
            for row in report.rows
        ],
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument(
        "profile",
        type=pathlib.Path,
        nargs="?",
        help="the gadget engine's sample file; a JIT run has only its code map",
    )
    parser.add_argument(
        "--root",
        action="append",
        default=[],
        metavar="LABEL=DIR",
        help="a tree of files, labelled with where it lives",
    )
    parser.add_argument(
        "--code-map",
        type=pathlib.Path,
        help="a FEXCore code map the JIT wrote, or a directory of them",
    )
    parser.add_argument("--top", type=int, default=30)
    parser.add_argument(
        "--symbols", type=int, default=0, help="the symbols to list under each file"
    )
    parser.add_argument("--json", action="store_true")
    arguments = parser.parse_args(argv)
    if arguments.profile is None and arguments.code_map is None:
        parser.error("name a profile, a code map or both")
    index = Index()
    roots = []
    for item in arguments.root:
        label, separator, directory = item.partition("=")
        if not separator or not label or not directory:
            parser.error(f"--root wants LABEL=DIR, not {item!r}")
        if not pathlib.Path(directory).is_dir():
            parser.error(f"{directory} is not a directory")
        roots.append((label, pathlib.Path(directory)))
    try:
        for label, directory in roots:
            index.add_root(label, directory)
        profile = (
            read_profile(arguments.profile)
            if arguments.profile
            else Profile({}, [], {}, {}, [], [])
        )
        code_map = read_code_map(arguments.code_map) if arguments.code_map else None
        report = attribute(profile, index, code_map)
    except (OSError, FormatError, OverflowError) as error:
        print(f"{error}", file=sys.stderr)
        return 1
    if arguments.json:
        json.dump(as_json(report), sys.stdout, indent=2)
        print()
    else:
        print(render(report, arguments.top, arguments.symbols))
    return 0


if __name__ == "__main__":
    sys.exit(main())
