# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise selector inspection with a disassembler fixture and mutable input."""

import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


INSPECTOR = Path(__file__).resolve().parents[2] / "perf" / "inspect_x86_dispatch.py"


class DispatchInspectorTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix="uml-dispatch-fixture-")
        self.addCleanup(folder.cleanup)
        self.directory = Path(folder.name)
        self.elf = self.directory / "sample.elf"
        header = bytearray(64)
        header[:7] = b"\x7fELF\x02\x01\x01"
        header[18:20] = b"\x3e\x00"
        self.elf.write_bytes(header + b"original")
        self.digest = hashlib.sha256(self.elf.read_bytes()).hexdigest()
        self.trusted = self.directory / "trusted"
        self.trusted.mkdir()
        self.tool = self.trusted / "fixture-objdump"

    def write_tool(self, path, body):
        path.write_text(f"#!{sys.executable}\n{body}")
        path.chmod(0o700)

    def inspect(self, tool, *arguments, digest=None, search_path=None):
        env = os.environ.copy()
        if search_path is not None:
            env["PATH"] = search_path
        return subprocess.run(
            [
                sys.executable,
                "-B",
                str(INSPECTOR),
                str(self.elf),
                "--sha256",
                digest or self.digest,
                "--objdump",
                str(tool),
                *arguments,
            ],
            cwd=self.directory,
            env=env,
            capture_output=True,
            text=True,
            timeout=12,
        )

    def test_replacing_input_does_not_change_imports_or_ranges(self):
        self.write_tool(
            self.tool,
            f"""
from pathlib import Path
import sys
source = Path({str(self.elf)!r})
replacement = source.with_suffix(".new")
replacement.write_bytes(source.read_bytes()[:64] + b"replacement")
replacement.replace(source)
obj = Path(sys.argv[-1]).read_bytes()
if "--dynamic-syms" in sys.argv:
    print("0000 *UND*", "original_import" if obj.endswith(b"original") else "other")
else:
    print("1234: nop" if obj.endswith(b"original") else "1234: ret")
""",
        )
        result = self.inspect(
            self.tool, "--import", "original_import", "--range", "1234:1235", "--range", "1234:1236"
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("original_import", result.stdout)
        self.assertEqual(result.stdout.count("1234: nop"), 2, result.stdout)
        self.assertTrue(self.elf.read_bytes().endswith(b"replacement"))

    def test_uppercase_digest_matches(self):
        self.write_tool(self.tool, 'print("1234: nop")\n')
        result = self.inspect(self.tool, "--range", "1234:1235", digest=self.digest.upper())
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_sparse_elf_above_snapshot_limit_is_rejected(self):
        with self.elf.open("r+b") as elf:
            elf.truncate(256 * 1024 * 1024 + 1)
        self.write_tool(self.tool, 'print("1234: nop")\n')
        result = self.inspect(self.tool, "--range", "1234:1235")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ELF exceeds 256 MiB", result.stderr)

    def test_relative_path_and_working_directory_are_ignored(self):
        self.write_tool(self.tool, 'print("1234: nop")\n')
        self.write_tool(self.directory / self.tool.name, 'print("1234: ret")\n')
        untrusted = self.directory / "untrusted"
        untrusted.mkdir()
        self.write_tool(untrusted / self.tool.name, 'print("1234: ret")\n')
        search = os.pathsep.join(("", ".", "untrusted", str(self.directory), str(self.trusted)))
        result = self.inspect(self.tool.name, "--range", "1234:1235", search_path=search)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("1234: nop", result.stdout)
        rejected = self.inspect(f"./{self.tool.name}", "--range", "1234:1235")
        self.assertNotEqual(rejected.returncode, 0)
        self.assertIn("absolute path or a tool name", rejected.stderr)

    def test_symbol_capture_is_bounded(self):
        self.write_tool(
            self.tool,
            """
print("0000 *UND* original_import")
print("x" * (4 * 1024 * 1024))
""",
        )
        result = self.inspect(self.tool, "--import", "original_import")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("objdump output exceeds 4 MiB", result.stderr)


if __name__ == "__main__":
    unittest.main()
