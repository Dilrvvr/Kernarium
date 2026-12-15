#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Contract of the x86-64 guest-sample symbolizer on synthetic ELF and PE
files, a hand-written profile and a code map, none copied from an image."""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import contextlib
import importlib.util
import io
import json
import os
import pathlib
import signal
import struct
import sys
import tempfile
import unittest
import unittest.mock


SCRIPT = pathlib.Path(__file__).resolve().parents[2] / "perf/symbolize_x86_guest_samples.py"
SPEC = importlib.util.spec_from_file_location("symbolize_x86", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
tool = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = tool  # dataclasses resolve their module by name
SPEC.loader.exec_module(tool)

PAGE = 4096
TEXT_VADDR = 0x401000
# (name, st_info, value, size): functions in .text, a data object and an
# arm-style mapping symbol, which must not name code.
ELF_SYMBOLS = [
    ("alpha", 0x12, TEXT_VADDR, 0x100),
    ("beta", 0x12, TEXT_VADDR + 0x100, 0x40),
    ("big", 0x12, TEXT_VADDR + 0x200, 0x1000),
    ("$x", 0x00, TEXT_VADDR, 0),
    ("table", 0x11, TEXT_VADDR + 0x1300, 0x10),
]


def code(length: int, seed: int) -> bytes:
    """Bytes no two pages of which agree."""
    return bytes((index * 7 + index // 251 + seed) & 0xFF for index in range(length))


def build_elf(machine: int = 62, symbols: bool = True, seed: int = 3) -> bytes:
    """An ELF64 whose executable segment is the file's pages 1 and 2 and whose
    data segment is page 3, with .text, .data, and optionally .symtab."""
    text = code(0x1800, seed)
    data = code(0x200, seed + 50)
    strtab = b"\0"
    table = [struct.pack("<IBBHQQ", 0, 0, 0, 0, 0, 0)]
    for name, info, value, size in ELF_SYMBOLS:
        table.append(struct.pack("<IBBHQQ", len(strtab), info, 0, 1, value, size))
        strtab += name.encode() + b"\0"
    table = b"".join(table)
    names = b"\0.text\0.data\0.symtab\0.strtab\0.shstrtab\0"
    text_offset, data_offset = 0x1000, 0x3000
    symtab_offset = data_offset + len(data)
    strtab_offset = symtab_offset + len(table)
    names_offset = strtab_offset + len(strtab)
    shoff = names_offset + len(names)
    sections = [
        (0, 0, 0, 0, 0, 0, 0, 0, 0, 0),
        (1, 1, 6, TEXT_VADDR, text_offset, len(text), 0, 0, 16, 0),
        (7, 1, 3, 0x405000, data_offset, len(data), 0, 0, 8, 0),
    ]
    if symbols:
        sections += [
            (13, 2, 0, 0, symtab_offset, len(table), 4, 1, 8, 24),
            (21, 3, 0, 0, strtab_offset, len(strtab), 0, 0, 1, 0),
        ]
    sections.append((29, 3, 0, 0, names_offset, len(names), 0, 0, 1, 0))
    header = struct.pack(
        "<4sBBBBB7sHHIQQQIHHHHHH",
        b"\x7fELF",
        2,
        1,
        1,
        0,
        0,
        b"",
        3,
        machine,
        1,
        TEXT_VADDR,
        64,
        shoff,
        0,
        64,
        56,
        3,
        64,
        len(sections),
        len(sections) - 1,
    )
    segments = [
        struct.pack(
            "<IIQQQQQQ", 1, 5, text_offset, TEXT_VADDR, TEXT_VADDR, len(text), len(text), 0x1000
        ),
        struct.pack(
            "<IIQQQQQQ", 1, 6, data_offset, 0x405000, 0x405000, len(data), len(data) + 0x100, 0x1000
        ),
        struct.pack("<IIQQQQQQ", 4, 4, 0, 0, 0, 0, 0, 8),
    ]
    image = bytearray(header + b"".join(segments))
    image += bytes(text_offset - len(image)) + text
    image += bytes(data_offset - len(image)) + data
    image += table + strtab + names
    for fields in sections:
        image += struct.pack(
            "<IIQQQQIIQQ",
            fields[0],
            fields[1],
            fields[2],
            fields[3],
            fields[4],
            fields[5],
            fields[6],
            fields[7],
            fields[8],
            fields[9],
        )
    return bytes(image)


EXPORTS = [("ExportA", 0x1000), ("ExportB", 0x1200)]


def build_pe(machine: int = 0x8664, seed: int = 9) -> bytes:
    """A PE32+ image with a .text section of three pages and an export
    section, laid out with a 512-byte file alignment as ordinary DLLs are."""
    text = code(0x1400, seed)
    edata = bytearray(0x100)
    table, name_table, ordinals, names = 0x3028, 0x3030, 0x3038, 0x3040
    struct.pack_into(
        "<IIHHIIIIIII", edata, 0, 0, 0, 0, 0, 0x3100, 1, 2, 2, table, name_table, ordinals
    )
    cursor = names - 0x3000
    for index, (name, rva) in enumerate(EXPORTS):
        struct.pack_into("<I", edata, table - 0x3000 + 4 * index, rva)
        struct.pack_into("<I", edata, name_table - 0x3000 + 4 * index, 0x3000 + cursor)
        struct.pack_into("<H", edata, ordinals - 0x3000 + 2 * index, index)
        edata[cursor : cursor + len(name) + 1] = name.encode() + b"\0"
        cursor += len(name) + 1
    optional = bytearray(240)
    struct.pack_into("<H", optional, 0, 0x20B)
    struct.pack_into("<II", optional, 112, 0x3000, len(edata))
    text_offset, edata_offset = 0x400, 0x1800
    coff = struct.pack("<HHIIIHH", machine, 2, 0, 0, 0, len(optional), 0x22)
    sections = [
        struct.pack(
            "<8sIIIIIIHHI",
            b".text",
            len(text),
            0x1000,
            (len(text) + 511) // 512 * 512,
            text_offset,
            0,
            0,
            0,
            0,
            0x60000020,
        ),
        struct.pack(
            "<8sIIIIIIHHI",
            b".edata",
            len(edata),
            0x3000,
            len(edata),
            edata_offset,
            0,
            0,
            0,
            0,
            0x40000040,
        ),
    ]
    head = bytearray(0x80) + b"PE\0\0" + coff + bytes(optional) + b"".join(sections)
    head[:2] = b"MZ"
    struct.pack_into("<I", head, 0x3C, 0x80)
    image = bytearray(head)
    image += bytes(text_offset - len(image)) + text
    image += bytes(edata_offset - len(image)) + bytes(edata)
    return bytes(image)


def file_page(image: bytes, index: int) -> bytes:
    chunk = image[index * PAGE : (index + 1) * PAGE]
    return chunk + bytes(PAGE - len(chunk))


def profile_text(
    blocks=(),
    pages=(),
    codes=(),
    host=(),
    gadgets=(),
    guest=0,
    host_samples=0,
    epoch=1,
    extra="",
    ambiguous=0,
) -> str:
    lines = [
        f"# x86 guest code samples\tpasses 10\tsamples {guest + host_samples}"
        f"\tguest {guest}\thost {host_samples}\ttranslations 5"
        f"\tambiguous {ambiguous}\tdropped blocks 0\tdropped pages 0\tdropped code 0"
        f"\tdropped host 0\tdropped gadgets 0\tskipped carriers 0"
        f"\tfailed dumps 0{extra}"
    ]
    lines += [
        f"block\t{count}\t{epoch}\t{generation}\t{begin:#x}\t{end:#x}"
        f"\tlong64\t{thread:#x}\t{digest:#x}"
        for count, generation, begin, end, thread, digest in blocks
    ]
    lines += [
        f"page\t{epoch}\t{generation}\t{address:#x}\t{digest:#x}\t"
        f"{protection}\t{immutable}\t{low:#x}\t{high:#x}\t{capped}"
        for generation, address, digest, protection, immutable, low, high, capped in pages
    ]
    lines += [f"code\t{digest:#x}\t{ranges}" for digest, ranges in codes]
    lines += [f"host\t{count}\t{name}" for count, name in host]
    lines += [f"gadget\t{count}\t{name}" for count, name in gadgets]
    return "\n".join(lines) + "\n"


def code_map_bytes(entries: list[tuple[int, int]], libraries=()) -> bytes:
    """A FEXCore code map as CodeMapWriter writes it: library records
    ({-1, -1}, the id, the name, padding to four bytes) and 12-byte entries."""
    out = b""
    for file_id, name in libraries:
        record = (
            struct.pack("<QIQ", 0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFFF, file_id) + name.encode() + b"\0"
        )
        out += record + bytes(-len(record) % 4)
    for file_id, offset in entries:
        out += struct.pack("<QI", file_id, offset)
    return out


class DigestTests(unittest.TestCase):
    def test_digest_is_the_head_of_the_sha256_the_emulator_computes(self) -> None:
        # The same constants the C++ test pins (x86_64_gadget_sampler_tests).
        self.assertEqual(tool.page_digest(bytes(PAGE)), 0xAD7FACB2586FC6E9)
        self.assertEqual(tool.page_digest(bytes(range(256)) * 16), 0xC8F5D0341D54D951)

    def test_digest_has_sixty_four_independent_bits(self) -> None:
        # Two CRC-32 of a page differ by one constant, which left 32 bits.
        pages = [
            bytes((index * 7 + page * 13 + (index >> 3)) & 0xFF for index in range(PAGE))
            for page in range(12)
        ]
        differences = {
            (digest >> 32) ^ (digest & 0xFFFFFFFF) for digest in map(tool.page_digest, pages)
        }
        self.assertEqual(len(differences), len(pages))

    def test_digest_is_never_zero_and_never_all_ones(self) -> None:
        self.assertNotEqual(tool.page_digest(b""), 0)
        self.assertEqual(tool.unreserved_digest(0), 1)
        self.assertEqual(tool.unreserved_digest(0xFFFFFFFFFFFFFFFF), 1)
        self.assertEqual(tool.unreserved_digest(0xFFFFFFFFFFFFFFFE), 0xFFFFFFFFFFFFFFFE)


class FileTests(unittest.TestCase):
    def test_elf_places_a_page_in_a_section_and_a_symbol(self) -> None:
        elf = tool.ElfFile(build_elf())
        self.assertEqual(elf.machine, "x86-64")
        self.assertEqual(elf.executable_pages(), [1, 2])
        self.assertEqual(elf.address_of(0x1100), TEXT_VADDR + 0x100)
        self.assertEqual(elf.section_at(TEXT_VADDR + 0x100), ".text")
        self.assertEqual(elf.symbol_at(TEXT_VADDR + 0x104), ("beta", 4))
        self.assertEqual(elf.symbol_at(TEXT_VADDR + 0x800), ("big", 0x600))
        # In .text but past every symbol, and a data symbol that is no code.
        self.assertIsNone(elf.symbol_at(TEXT_VADDR + 0x1500))
        self.assertIsNone(elf.symbol_at(TEXT_VADDR + 0x1304))

    def test_elf_page_is_the_page_of_the_file(self) -> None:
        image = build_elf()
        elf = tool.ElfFile(image)
        self.assertEqual(elf.page(1), image[PAGE : 2 * PAGE])
        # The page past the end of a file reads as zeros.
        self.assertEqual(elf.page(len(image) // PAGE + 5), bytes(PAGE))

    def test_stripped_elf_has_a_section_and_no_symbol(self) -> None:
        elf = tool.ElfFile(build_elf(symbols=False))
        self.assertEqual(elf.section_at(TEXT_VADDR + 8), ".text")
        self.assertIsNone(elf.symbol_at(TEXT_VADDR + 8))

    def test_other_machines_and_garbage_are_refused(self) -> None:
        with self.assertRaises(tool.FormatError):
            tool.ElfFile(build_elf(machine=183))
        with self.assertRaises(tool.FormatError):
            tool.ElfFile(b"\x7fELF\x02\x02" + bytes(100))
        with self.assertRaises(tool.FormatError):
            tool.PeFile(build_pe(machine=0xAA64))
        with self.assertRaises(tool.FormatError):
            tool.PeFile(b"MZ" + bytes(100))

    def test_pe_lays_sections_out_as_the_loader_does(self) -> None:
        image = build_pe()
        pe = tool.PeFile(image)
        self.assertEqual(pe.machine, "x86-64")
        self.assertEqual(pe.executable_pages(), [1, 2])
        # Raw data at 0x400 with a 512-byte file alignment lands at RVA 0x1000.
        self.assertEqual(pe.page(1), image[0x400 : 0x400 + PAGE])
        # The last page holds the rest of the section and zeros.
        self.assertEqual(pe.page(2)[:0x400], image[0x400 + PAGE : 0x400 + PAGE + 0x400])
        self.assertEqual(pe.page(2)[0x400:], bytes(PAGE - 0x400))
        self.assertEqual(pe.section_at(0x1210), ".text")
        self.assertEqual(pe.symbol_at(0x1210), ("ExportB", 0x10))
        self.assertEqual(pe.symbol_at(0x1004), ("ExportA", 4))
        self.assertIsNone(pe.symbol_at(0x500))


class ProfileTests(unittest.TestCase):
    def test_profile_and_code_map_are_read(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            profile = root / "profile.tsv"
            profile.write_text(
                profile_text(
                    blocks=[(7, 3, 0x7F0000010100, 0x7F0000010108, 0x1234, 0xAB)],
                    pages=[(3, 0x7F0000010000, 0xAB, "r-x", 1, 0x7F0000010000, 0x7F0000020000, 0)],
                    codes=[(0xAB, "0-10,20-40")],
                    host=[(2, "tlb_miss")],
                    gadgets=[(7, "uml_x86_64_gadget_add")],
                    guest=7,
                    host_samples=2,
                )
            )
            parsed = tool.read_profile(profile)
            self.assertEqual(parsed.header["guest"], 7)
            self.assertEqual(parsed.header["dropped blocks"], 0)
            self.assertEqual(parsed.blocks[0].digest, 0xAB)
            self.assertEqual(parsed.blocks[0].epoch, 1)
            page = parsed.pages[(1, 3, 0x7F0000010000, 0xAB)]
            self.assertEqual(page.protection, "r-x")
            self.assertTrue(page.immutable)
            self.assertEqual(parsed.code[0xAB], [(0, 0x10), (0x20, 0x40)])
            self.assertEqual(parsed.host, [(2, "tlb_miss")])
            self.assertEqual(parsed.gadget, [(7, "uml_x86_64_gadget_add")])
            (root / "bad.tsv").write_text("block\t1\n")
            with self.assertRaises(tool.FormatError):
                tool.read_profile(root / "bad.tsv")

    def test_code_map_skips_library_and_executable_records(self) -> None:
        marker = struct.pack("<QIQ", 0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFEF, 5)
        data = (
            code_map_bytes([(0xAB, 0x10), (0xAB, 0x20)], libraries=[(0xAB, "page-ab"), (0xCD, "c")])
            + marker
            + code_map_bytes([(0xCD, 4), (0xAB, 0x10)])
        )
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "map"
            path.write_bytes(data)
            self.assertEqual(tool.read_code_map(path).entries, {0xAB: {0x10, 0x20}, 0xCD: {4}})
            # A directory of maps is read as one.
            other = pathlib.Path(directory) / "maps"
            other.mkdir()
            (other / "1").write_bytes(code_map_bytes([(1, 2)]))
            (other / "2").write_bytes(code_map_bytes([(1, 3)]))
            self.assertEqual(tool.read_code_map(other).entries, {1: {2, 3}})


class RankingTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        root = pathlib.Path(self.directory.name)
        self.elf = build_elf()
        self.pe = build_pe()
        self.system = root / "system"
        self.seed = root / "seed"
        self.data = root / "data"
        (self.system / "usr/lib").mkdir(parents=True)
        (self.seed / "opt").mkdir(parents=True)
        (self.data / "games").mkdir(parents=True)
        (self.system / "usr/lib/libalpha.so.1").write_bytes(self.elf)
        (self.system / "usr/lib/readme.txt").write_text("not code\n" * 20)
        (self.system / "usr/lib/libarm.so").write_bytes(build_elf(machine=183))
        (self.system / "usr/lib/libshort.so").write_bytes(b"\x7fELF\x02\x01" + bytes(100))
        (self.system / "usr/lib/link.so").symlink_to("libalpha.so.1")
        (self.seed / "opt/libalpha-copy.so").write_bytes(self.elf)
        (self.data / "games/engine.dll").write_bytes(self.pe)
        self.roots = [("system", self.system), ("seed", self.seed), ("data", self.data)]

    def index(self) -> "tool.Index":
        index = tool.Index()
        for label, path in self.roots:
            index.add_root(label, path)
        return index

    def test_files_are_found_by_the_digest_of_a_page(self) -> None:
        index = self.index()
        self.assertEqual(
            sorted(file.path for file in index.files),
            ["games/engine.dll", "opt/libalpha-copy.so", "usr/lib/libalpha.so.1"],
        )
        self.assertEqual(index.skipped, 2)
        found = index.find(tool.page_digest(file_page(self.elf, 1)))
        self.assertEqual({(file.root, page) for file, page in found}, {("system", 1), ("seed", 1)})
        self.assertEqual(index.find(tool.page_digest(bytes(PAGE))), [])
        # The data segment is not executable, so its page is not indexed.
        self.assertEqual(index.find(tool.page_digest(file_page(self.elf, 3))), [])

    def test_ranking_names_files_sections_symbols_and_anonymous_runs(self) -> None:
        index = self.index()
        elf_digest = tool.page_digest(file_page(self.elf, 1))
        elf_page2 = tool.page_digest(file_page(self.elf, 2))
        pe_digest = tool.page_digest(tool.PeFile(self.pe).page(1))
        anon_digest = 0xDEAD
        guest_base = 0x7F0000100000
        blocks = [
            (50, 3, guest_base + 0x100, guest_base + 0x120, 0x1, elf_digest),
            (10, 4, guest_base + 0x100, guest_base + 0x120, 0x1, elf_digest),
            (30, 5, 0x7E0000002210, 0x7E0000002230, 0x2, pe_digest),
            (20, 3, 0x7D0000000000 + 0x40, 0x7D0000000060, 0x3, anon_digest),
            (5, 9, 0x7C0000000040, 0x7C0000000050, 0x4, 0),
        ]
        pages = [
            (3, guest_base, elf_digest, "r-x", 1, guest_base, guest_base + 0x2000, 0),
            (3, 0x7D0000000000, anon_digest, "rwx", 0, 0x7D0000000000, 0x7D0000020000, 1),
        ]
        codes = [
            (elf_digest, "0-100,200-300"),
            (elf_page2, "10-20"),
            (pe_digest, "0-40"),
            (0xFEED, "0-8"),
        ]
        profile = pathlib.Path(self.directory.name) / "profile.tsv"
        profile.write_text(
            profile_text(blocks, pages, codes, host=[(4, "tlb_miss")], guest=115, host_samples=4)
        )
        entries = code_map_bytes(
            [(elf_digest, 0x100), (elf_digest, 0x140), (pe_digest, 0x210), (0xBEEF, 4)]
        )
        code_map = pathlib.Path(self.directory.name) / "code.map"
        code_map.write_bytes(entries)

        report = tool.attribute(tool.read_profile(profile), index, tool.read_code_map(code_map))
        rows = {row.path: row for row in report.rows}
        alpha = rows["usr/lib/libalpha.so.1"]
        self.assertEqual((alpha.kind, alpha.where, alpha.samples), ("ELF", "system", 60))
        self.assertEqual(alpha.aliases, 1)
        self.assertEqual(alpha.executed_bytes, 0x100 + 0x100 + 0x10)
        self.assertEqual(alpha.jit_entries, 2)
        self.assertEqual(alpha.sections, {".text": 60})
        self.assertEqual(alpha.symbols, {"beta+0x0": 60})
        self.assertEqual(len(alpha.content_id), 16)
        engine = rows["games/engine.dll"]
        self.assertEqual((engine.kind, engine.where, engine.samples), ("PE", "data", 30))
        self.assertEqual(engine.symbols, {"ExportB+0x10": 30})
        self.assertEqual(engine.executed_bytes, 0x40)
        self.assertEqual(engine.jit_entries, 1)
        anonymous = [row for row in report.rows if row.kind == "anon"]
        self.assertEqual(len(anonymous), 1)
        self.assertEqual(anonymous[0].samples, 20)
        self.assertIn("rwx", anonymous[0].path)
        self.assertIn("at least 128.0 KiB", anonymous[0].path)
        # The copy under the seed tree is the same content; the first root
        # given names the file. A page with no record is unresolved.
        self.assertNotIn("opt/libalpha-copy.so", rows)
        self.assertEqual(rows["[page not described]"].samples, 5)
        self.assertEqual([row.samples for row in report.rows], [60, 30, 20, 5])
        self.assertEqual(report.guest_samples, 115)
        self.assertEqual(report.host_samples, 4)
        self.assertEqual(report.unattributed_samples, 25)
        self.assertEqual(report.unmatched_executed_bytes, 8)
        self.assertEqual(report.unmatched_jit_entries, 1)

    def test_command_line_prints_a_table_and_json(self) -> None:
        elf_digest = tool.page_digest(file_page(self.elf, 1))
        profile = pathlib.Path(self.directory.name) / "profile.tsv"
        profile.write_text(
            profile_text(
                [(9, 1, 0x7F0000000100, 0x7F0000000140, 1, elf_digest)],
                [],
                [(elf_digest, "0-40")],
                guest=9,
            )
        )
        arguments = [str(profile)]
        for label, path in self.roots:
            arguments += ["--root", f"{label}={path}"]
        text = io.StringIO()
        with contextlib.redirect_stdout(text):
            self.assertEqual(tool.main(arguments + ["--symbols", "2"]), 0)
        lines = text.getvalue().splitlines()
        self.assertTrue(lines[0].startswith("guest samples 9"))
        self.assertIn("share", lines[1])
        row = lines[2]
        for expected in ("100.0%", "ELF", "system", "usr/lib/libalpha.so.1", "(+1 identical)"):
            self.assertIn(expected, row)
        self.assertIn("beta+0x0", lines[3])
        report = io.StringIO()
        with contextlib.redirect_stdout(report):
            self.assertEqual(tool.main(arguments + ["--json"]), 0)
        document = json.loads(report.getvalue())
        self.assertEqual(document["rows"][0]["path"], "usr/lib/libalpha.so.1")
        self.assertEqual(document["rows"][0]["executed_bytes"], 0x40)
        self.assertEqual(document["guest_samples"], 9)

    def test_a_code_map_alone_ranks_files_by_their_jit_entries(self) -> None:
        elf_digest = tool.page_digest(file_page(self.elf, 1))
        code_map = pathlib.Path(self.directory.name) / "jit.map"
        code_map.write_bytes(code_map_bytes([(elf_digest, 0x10), (elf_digest, 0x20)]))
        arguments = ["--code-map", str(code_map)]
        for label, path in self.roots:
            arguments += ["--root", f"{label}={path}"]
        report = io.StringIO()
        with contextlib.redirect_stdout(report):
            self.assertEqual(tool.main(arguments + ["--json"]), 0)
        document = json.loads(report.getvalue())
        self.assertEqual(document["guest_samples"], 0)
        self.assertEqual(document["rows"][0]["path"], "usr/lib/libalpha.so.1")
        self.assertEqual(document["rows"][0]["jit_entries"], 2)
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
            tool.main(arguments[2:])

    def test_bad_arguments_and_profiles_are_refused(self) -> None:
        profile = pathlib.Path(self.directory.name) / "profile.tsv"
        profile.write_text("block\t1\n")
        for arguments in (
            [str(profile), "--root", "nolabel"],
            [str(profile), "--root", f"x={self.directory.name}/missing"],
        ):
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
                tool.main(arguments)
        with contextlib.redirect_stderr(io.StringIO()) as errors:
            self.assertEqual(tool.main([str(profile)]), 1)
        self.assertIn("cannot read", errors.getvalue())


@contextlib.contextmanager
def within(seconds: int):
    """Turns a hang into a failure: the block takes no longer than this."""

    def expired(signal_number, frame):
        raise TimeoutError(f"took longer than {seconds} seconds")

    previous = signal.signal(signal.SIGALRM, expired)
    signal.alarm(seconds)
    try:
        yield
    finally:
        signal.alarm(0)
        signal.signal(signal.SIGALRM, previous)


def elf64_header(
    phoff=64, phentsize=56, phnum=0, shoff=0, shentsize=64, shnum=0, shstrndx=0
) -> bytes:
    return struct.pack(
        "<4sBBBBB7sHHIQQQIHHHHHH",
        b"\x7fELF",
        2,
        1,
        1,
        0,
        0,
        b"",
        3,
        62,
        1,
        0x401000,
        phoff,
        shoff,
        0,
        64,
        phentsize,
        phnum,
        shentsize,
        shnum,
        shstrndx,
    )


def one_segment_elf(file_size: int, count: int = 1) -> bytes:
    """A 64-bit ELF of a few hundred bytes whose executable segment claims
    `file_size` bytes of file; `count` copies of that segment."""
    segment = struct.pack("<IIQQQQQQ", 1, 5, 0, 0x401000, 0x401000, file_size, file_size, 0x1000)
    return elf64_header(phnum=count) + segment * count + bytes(64)


class HostileInputTests(unittest.TestCase):
    """Inputs that claim more than they hold, or are not what they name: each
    ends in an error or a skip, quickly and in bounded memory."""

    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.root = pathlib.Path(self.directory.name)

    def run_main(self, arguments: list[str]) -> tuple[int, str, str]:
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err), within(20):
            code = tool.main(arguments)
        return code, out.getvalue(), err.getvalue()

    def test_a_segment_longer_than_its_file_is_refused_unexpanded(self) -> None:
        for size in (1 << 40, 1 << 20):
            with within(10), self.assertRaises(tool.FormatError):
                tool.ElfFile(one_segment_elf(size))

    def test_overlapping_segments_are_counted_once(self) -> None:
        size = 64 + 56 * 1000 + 64
        elf = tool.ElfFile(one_segment_elf(size, count=1000))
        self.assertEqual(elf.executable_pages(), list(range((size - 1) // PAGE + 1)))
        self.assertEqual(tool.merged_pages([(0, 3 * PAGE)] * 5000 + [(PAGE, 10)]), [0, 1, 2])

    def test_entry_sizes_and_counts_must_fit_the_header_and_the_file(self) -> None:
        cases = [
            elf64_header(phentsize=0, phnum=65535) + bytes(64),
            elf64_header(phnum=4097) + bytes(64),
            elf64_header(phentsize=56, phnum=50) + bytes(64),
        ]
        for data in cases:
            with within(10), self.assertRaises(tool.FormatError):
                tool.ElfFile(data)
        # A section table that is declared and is no table (entry size zero,
        # 65535 of them, every one a symbol table) is an error.
        sections = elf64_header(shoff=64, shentsize=0, shnum=65535) + struct.pack(
            "<IIQQQQIIQQ", 0, 2, 0, 0, 64, 64, 0, 0, 8, 24
        )
        with within(10), self.assertRaises(tool.FormatError):
            tool.ElfFile(sections + bytes(64))

    def test_a_file_cut_by_one_byte_is_a_format_error(self) -> None:
        # What the fixtures end with is a section table (ELF) and an export
        # section (PE); both are declared, so both have to be whole.
        for name, data in (
            ("elf", build_elf()),
            ("elf without symbols", build_elf(symbols=False)),
            ("pe", build_pe()),
        ):
            tree = self.root / "cut" / name.replace(" ", "-")
            tree.mkdir(parents=True)
            (tree / "whole.bin").write_bytes(data)
            index = tool.Index()
            with within(20):
                index.add_root("system", tree)
            self.assertEqual(len(index.files), 1, name)
            (tree / "whole.bin").write_bytes(data[:-1])
            with within(20), self.assertRaises(tool.FormatError, msg=name) as caught:
                tool.Index().add_root("system", tree)
            self.assertIn("whole.bin", str(caught.exception), name)
            profile = self.root / "profile.tsv"
            profile.write_text(profile_text(guest=0))
            code, out, err = self.run_main([str(profile), "--root", f"system={tree}"])
            self.assertEqual((code, out, len(err.strip().splitlines())), (1, "", 1), name)

    def test_an_elf_file_without_sections_is_still_accepted(self) -> None:
        segment = struct.pack("<IIQQQQQQ", 1, 5, 0x1000, 0x401000, 0x401000, 0x800, 0x800, 0x1000)
        image = elf64_header(phnum=1, shoff=0, shnum=0) + segment
        image += bytes(0x1000 - len(image)) + code(0x800, 5)
        elf = tool.ElfFile(image)
        self.assertEqual((elf.sections, elf.executable_pages()), ([], [1]))
        tree = self.root / "tree"
        tree.mkdir()
        (tree / "bare.so").write_bytes(image)
        index = tool.Index()
        index.add_root("system", tree)
        self.assertEqual([file.path for file in index.files], ["bare.so"])
        self.assertEqual(index.skipped, 0)

    def test_truncated_headers_are_format_errors(self) -> None:
        pe = build_pe()
        for data in (
            build_elf()[:52],
            build_elf()[:63],
            b"\x7fELF\x02\x01" + bytes(46),
            pe[: 0x80 + 24 + 1],
            pe[: 0x80 + 4 + 10],
        ):
            with self.assertRaises(tool.FormatError):
                if data[:2] == b"MZ":
                    tool.PeFile(data)
                else:
                    tool.ElfFile(data)

    def test_pe_sections_that_claim_more_than_the_file_are_refused(self) -> None:
        optional = bytearray(240)
        struct.pack_into("<H", optional, 0, 0x20B)
        coff = struct.pack("<HHIIIHH", 0x8664, 16, 0, 0, 0, len(optional), 0x22)
        sections = b"".join(
            struct.pack(
                "<8sIIIIIIHHI",
                b".text",
                1 << 28,
                0x1000 + index * (1 << 28),
                1 << 28,
                0x400,
                0,
                0,
                0,
                0,
                0x60000020,
            )
            for index in range(16)
        )
        head = bytearray(0x80) + b"PE\0\0" + coff + bytes(optional) + sections
        head[:2] = b"MZ"
        struct.pack_into("<I", head, 0x3C, 0x80)
        with within(10), self.assertRaises(tool.FormatError):
            tool.PeFile(bytes(head) + bytes(0x400))
        many = struct.pack("<HHIIIHH", 0x8664, 500, 0, 0, 0, 0, 0x22)
        head = bytearray(0x80) + b"PE\0\0" + many + bytes(500 * 40)
        head[:2] = b"MZ"
        struct.pack_into("<I", head, 0x3C, 0x80)
        with self.assertRaises(tool.FormatError):
            tool.PeFile(bytes(head))

    def test_a_tree_skips_what_is_no_image_and_refuses_a_malformed_one(self) -> None:
        tree = self.root / "tree"
        tree.mkdir()
        (tree / "good.so").write_bytes(build_elf())
        (tree / "arm.so").write_bytes(build_elf(machine=183))
        (tree / "dos.exe").write_bytes(b"MZ" + bytes(200))
        (tree / "tiny").write_bytes(b"\x7fEL")
        (tree / "notes.txt").write_text("not code\n" * 20)
        index = tool.Index()
        with within(20):
            index.add_root("system", tree)
        self.assertEqual([file.path for file in index.files], ["good.so"])
        self.assertEqual(index.skipped, 2)
        profile = self.root / "profile.tsv"
        profile.write_text(profile_text(guest=0))
        code, out, _ = self.run_main([str(profile), "--root", f"system={tree}"])
        self.assertEqual(code, 0)
        self.assertIn("2 files of the trees were skipped", out)

    def test_a_malformed_x86_image_is_one_error_line_and_a_failure(self) -> None:
        profile = self.root / "profile.tsv"
        profile.write_text(profile_text(guest=0))
        elf, pe = build_elf(), build_pe()
        malformed = {
            "elf cut at 128": elf[:128],
            "elf cut inside its header": elf[:30],
            "elf cut after its header": elf[:64],
            "elf of 32 bits cut": b"\x7fELF\x01\x01" + bytes(12) + struct.pack("<H", 3) + bytes(20),
            "elf segment past the file": one_segment_elf(1 << 40),
            "pe cut inside its coff header": pe[: 0x80 + 4 + 10],
            "pe cut inside its section table": pe[: 0x80 + 24 + 100],
            "pe section data past the file": pe[:0x500],
        }
        for name, data in malformed.items():
            tree = self.root / "trees" / name.replace(" ", "-")
            tree.mkdir(parents=True)
            (tree / "good.so").write_bytes(elf)
            (tree / "bad.bin").write_bytes(data)
            index = tool.Index()
            with within(20), self.assertRaises(tool.FormatError, msg=name) as caught:
                index.add_root("system", tree)
            self.assertIn("bad.bin", str(caught.exception), name)
            code, out, err = self.run_main([str(profile), "--root", f"system={tree}"])
            self.assertEqual(code, 1, name)
            self.assertEqual(out, "", name)
            self.assertEqual(len(err.strip().splitlines()), 1, (name, err))
            self.assertNotIn("Traceback", err, name)

    def test_overlapping_pe_sections_are_refused_before_a_page_is_hashed(self) -> None:
        optional = bytearray(240)
        struct.pack_into("<H", optional, 0, 0x20B)
        count = 96
        coff = struct.pack("<HHIIIHH", 0x8664, count, 0, 0, 0, len(optional), 0x22)
        # Every section loads the same 64 KiB of the file at an address of
        # its own: 96 times the pages the file has.
        sections = b"".join(
            struct.pack(
                "<8sIIIIIIHHI",
                b".text",
                1 << 16,
                0x1000 + index * (1 << 24),
                1 << 16,
                0x400,
                0,
                0,
                0,
                0,
                0x60000020,
            )
            for index in range(count)
        )
        head = bytearray(0x80) + b"PE\0\0" + coff + bytes(optional) + sections
        head[:2] = b"MZ"
        struct.pack_into("<I", head, 0x3C, 0x80)
        image = bytes(head) + bytes(0x400 + (1 << 16) - len(head))
        with within(10), self.assertRaises(tool.FormatError):
            tool.PeFile(image).executable_pages()
        tree = self.root / "tree"
        tree.mkdir()
        (tree / "bomb.dll").write_bytes(image)
        index = tool.Index()
        with (
            unittest.mock.patch.object(tool, "page_digest", side_effect=AssertionError("hashed")),
            within(20),
            self.assertRaises(tool.FormatError),
        ):
            index.add_root("system", tree)
        self.assertEqual(index.pages_hashed, 0)

    def test_the_trees_pages_have_a_budget(self) -> None:
        tree = self.root / "tree"
        tree.mkdir()
        for name in ("a.so", "b.so"):
            (tree / name).write_bytes(build_elf(seed=ord(name[0])))
        hashed = []
        real = tool.page_digest

        def counting(page: bytes) -> int:
            hashed.append(1)
            return real(page)

        profile = self.root / "profile.tsv"
        profile.write_text(profile_text(guest=0))
        with (
            unittest.mock.patch.object(tool, "MAX_INDEX_PAGES", 3),
            unittest.mock.patch.object(tool, "page_digest", counting),
        ):
            index = tool.Index()
            with within(20), self.assertRaises(tool.FormatError) as caught:
                index.add_root("system", tree)
            self.assertIn("b.so", str(caught.exception))
            self.assertIn("more than 3 executable pages", str(caught.exception))
            # The first file's two pages were hashed; the second's were not.
            self.assertEqual(len(hashed), 2)
            code, out, err = self.run_main([str(profile), "--root", f"system={tree}"])
        self.assertEqual((code, out, len(err.strip().splitlines())), (1, "", 1))

    def test_a_directory_of_maps_is_counted_as_it_is_read(self) -> None:
        maps = self.root / "maps"
        maps.mkdir()
        for index in range(50):
            (maps / f"{index:03}.map").write_bytes(b"")
        real_scandir = os.scandir
        read = []

        class Counting:
            def __init__(self, path):
                self.inner = real_scandir(path)

            def __enter__(self):
                self.inner.__enter__()
                return self

            def __exit__(self, *details):
                return self.inner.__exit__(*details)

            def __iter__(self):
                for entry in self.inner:
                    read.append(entry.name)
                    yield entry

        with (
            unittest.mock.patch.object(tool, "MAX_MAP_FILES", 5),
            unittest.mock.patch.object(os, "scandir", Counting),
            unittest.mock.patch.object(os, "listdir", side_effect=AssertionError("listed")),
            within(20),
            self.assertRaises(tool.FormatError),
        ):
            tool.read_code_map(maps)
        # The sixth entry is the one that went over the limit.
        self.assertEqual(len(read), 6)
        with unittest.mock.patch.object(tool, "MAX_MAP_FILES", 5):
            code, out, err = self.run_main(["--code-map", str(maps)])
        self.assertEqual((code, out, len(err.strip().splitlines())), (1, "", 1))

    def test_a_header_that_is_not_counts_is_one_error_line_and_a_failure(self) -> None:
        for name, old, new in (
            ("negative total", "guest 0", "guest -5"),
            ("sign", "guest 0", "guest +5"),
            ("not a number", "host 0", "host many"),
            ("too long", "passes 10", "passes " + "9" * 30),
            ("out of range", "passes 10", "passes " + "9" * 20),
            ("unnamed", "passes 10", "10"),
        ):
            profile = self.root / "bad.tsv"
            profile.write_text(profile_text(guest=0).replace(old, new, 1))
            code, out, err = self.run_main([str(profile)])
            self.assertEqual(code, 1, name)
            self.assertEqual(out, "", name)
            self.assertEqual(len(err.strip().splitlines()), 1, (name, err))
            self.assertNotIn("Traceback", err, name)

    def test_ambiguous_samples_are_shown_apart_from_the_full_tables(self) -> None:
        profile = self.root / "profile.tsv"
        profile.write_text(
            profile_text(
                blocks=[(4, 3, 0x1000, 0x1005, 1, 0xAB)],
                guest=10,
                ambiguous=5,
                extra="\tdropped blocks 1",
            )
        )
        report = tool.attribute(tool.read_profile(profile), tool.Index())
        self.assertEqual((report.lost_samples, report.ambiguous_samples), (6, 5))
        self.assertIn("5 ambiguous", tool.render(report, 10, 0))
        self.assertEqual(tool.as_json(report)["ambiguous_samples"], 5)

    def test_bad_profiles_are_one_error_line_and_a_failure(self) -> None:
        good_block = "block\t5\t1\t3\t0x1000\t0x1005\tlong64\t0x1\t0xab"
        header = profile_text().splitlines()[0]
        bad = {
            "negative count": good_block.replace("\t5\t", "\t-5\t", 1),
            "huge count": good_block.replace("\t5\t", "\t" + "9" * 400 + "\t", 1),
            "inverted range": good_block.replace("0x1005", "0xfff"),
            "unknown mode": good_block.replace("long64", "weird"),
            "missing fields": "block\t1\t2",
            "protection": "page\t1\t3\t0x1000\t0xab\tr?x\t0\t0x1000\t0x2000\t0",
            "run inverted": "page\t1\t3\t0x1000\t0xab\tr-x\t0\t0x2000\t0x1000\t0",
            "range outside the page": "code\t0xab\t0-2000",
            "address too big": good_block.replace("0x1000", "0x1" + "0" * 20, 1),
            "not a count": good_block.replace("\t5\t", "\t5.5\t", 1),
            "counting error": "host\t1e3\tsymbol",
        }
        for name, record in bad.items():
            profile = self.root / "bad.tsv"
            profile.write_text(header + "\n" + record + "\n")
            code, out, err = self.run_main([str(profile)])
            self.assertEqual(code, 1, name)
            self.assertEqual(out, "", name)
            self.assertEqual(len(err.strip().splitlines()), 1, (name, err))
            self.assertNotIn("Traceback", err, name)

    def test_profile_and_code_map_sizes_are_bounded(self) -> None:
        profile = self.root / "profile.tsv"
        profile.write_text(header_only := profile_text())
        long_line = self.root / "long.tsv"
        long_line.write_text(header_only + "host\t1\t" + "x" * (1 << 20) + "\n")
        code, _, err = self.run_main([str(long_line)])
        self.assertEqual(code, 1)
        self.assertIn("longer than", err)
        records = self.root / "records.tsv"
        records.write_text(header_only + "host\t1\ta\n" * 5)
        with unittest.mock.patch.object(tool, "MAX_PROFILE_RECORDS", 3):
            code, _, err = self.run_main([str(records)])
        self.assertEqual((code, len(err.strip().splitlines())), (1, 1))
        with unittest.mock.patch.object(tool, "MAX_PROFILE_BYTES", 10):
            code, _, err = self.run_main([str(profile)])
        self.assertEqual((code, len(err.strip().splitlines())), (1, 1))
        blocks = self.root / "blocks.map"
        blocks.write_bytes(code_map_bytes([(1, offset) for offset in range(6)]))
        with unittest.mock.patch.object(tool, "MAX_MAP_ENTRIES", 4):
            code, _, err = self.run_main(["--code-map", str(blocks)])
        self.assertEqual((code, len(err.strip().splitlines())), (1, 1))

    def test_inputs_that_are_not_regular_files_are_not_opened(self) -> None:
        fifo = self.root / "profile.fifo"
        os.mkfifo(fifo)
        code, _, err = self.run_main([str(fifo)])
        self.assertEqual((code, len(err.strip().splitlines())), (1, 1))
        self.assertIn("not a regular file", err)
        real = self.root / "real.tsv"
        real.write_text(profile_text())
        link = self.root / "link.tsv"
        link.symlink_to(real)
        code, _, err = self.run_main([str(link)])
        self.assertEqual(code, 1)
        code, _, err = self.run_main(["--code-map", str(fifo)])
        self.assertEqual((code, len(err.strip().splitlines())), (1, 1))

    def test_a_directory_of_maps_reads_only_its_regular_files(self) -> None:
        maps = self.root / "maps"
        maps.mkdir()
        (maps / "good.map").write_bytes(code_map_bytes([(7, 1)]))
        os.mkfifo(maps / "pipe.map")
        outside = self.root / "outside.map"
        outside.write_bytes(code_map_bytes([(9, 9)]))
        (maps / "link.map").symlink_to(outside)
        with within(20):
            result = tool.read_code_map(maps)
        self.assertEqual(result.entries, {7: {1}})

    def test_a_cut_map_is_an_error(self) -> None:
        for data in (
            code_map_bytes([(1, 2)])[:7],
            code_map_bytes([], libraries=[(5, "name")])[:18],
            struct.pack("<QIQ", 0xFFFF_FFFF_FFFF_FFFF, 0xFFFF_FFFF, 5) + b"x" * 5000,
        ):
            path = self.root / "cut.map"
            path.write_bytes(data)
            with self.assertRaises(tool.FormatError):
                tool.read_code_map(path)

    def test_the_jit_recorders_refusals_are_reported(self) -> None:
        path = self.root / "refused.map"
        path.write_bytes(code_map_bytes([(7, 1)], libraries=[(0, "refused 12")]))
        result = tool.read_code_map(path)
        self.assertEqual((result.entries, result.refused), ({7: {1}}, 12))
        code, out, _ = self.run_main(["--code-map", str(path)])
        self.assertEqual(code, 0)
        self.assertIn("refused 12 page contents", out)

    def test_samples_the_tables_had_no_room_for_stay_in_the_total(self) -> None:
        profile = self.root / "profile.tsv"
        profile.write_text(
            profile_text(
                blocks=[(1, 3, 0x1000, 0x1005, 1, 0xAB)], guest=10, extra="\tdropped blocks 9"
            )
        )
        report = tool.attribute(tool.read_profile(profile), tool.Index())
        self.assertEqual((report.guest_samples, report.lost_samples), (10, 9))
        text = tool.render(report, 10, 0)
        self.assertIn("9 guest samples (90.0%) were counted but not listed", text)
        self.assertIn("dropped blocks 9", text)
        self.assertIn("not in a file 1 (10.0% of guest)", text)

    def test_symbols_are_not_read_through_a_link_put_in_a_files_place(self) -> None:
        tree = self.root / "tree"
        tree.mkdir()
        (tree / "lib.so").write_bytes(build_elf())
        index = tool.Index()
        index.add_root("system", tree)
        file = index.files[0]
        self.assertEqual(file.locate(1, 0x104), (".text", "beta+0x4"))
        # The file goes and a link to another, identical one takes its place.
        (self.root / "copy.so").write_bytes(build_elf())
        (tree / "lib.so").unlink()
        (tree / "lib.so").symlink_to(self.root / "copy.so")
        file.image._symbols = None
        self.assertEqual(file.locate(1, 0x104), ("?", ""))


if __name__ == "__main__":
    unittest.main()
