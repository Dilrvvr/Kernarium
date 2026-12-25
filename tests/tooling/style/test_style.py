#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

"""Exercise style policy against temporary repositories and pinned tools."""

from contextlib import redirect_stderr, redirect_stdout
from functools import cache
import io
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[3]
FORMATTER = ROOT / "scripts/check-formatting.py"
LINTER = ROOT / "scripts/check-lint.py"
FORMAT = runpy.run_path(str(FORMATTER))
LINT = runpy.run_path(str(LINTER))
MANIFEST = "tools/style/excludes.tsv"
DIALECTS = "tools/style/shell-dialects.tsv"
MOPS = "tools/arm64-tests/mops-resume-corpus.py"
FIXTURES = {
    "cpp": ("native/fresh.cpp", "int f(){return 1;}\n"),
    "swift": ("apple/fresh.swift", "func f()->Int{return 1}\n"),
    "python": ("python/new/fresh.py", "value=1\n"),
    "cmake": (
        "build/nested/CMakeLists.txt",
        "fixture_target(  NAME  sample SOURCES sample.cpp )\n",
    ),
    "shell": ("scripts/fresh.sh", "#!/bin/sh\nif true;then\n  echo hi\nfi\n"),
}


@cache
def fixture_tools():
    return FORMAT["verify_tools"](ROOT)


class RepoCase(unittest.TestCase):
    commit_configuration = True

    def setUp(self):
        scratch = tempfile.TemporaryDirectory(dir=BUILD, prefix="style-fixture-")
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        self.repo = self.root / "repo"
        self.repo.mkdir()
        self.git("init", "-q", "--template=", "-b", "main")
        self.put(MANIFEST, f"corpus\t{MOPS}\tpinned fixture\noverlay\tgenerated/\theld tree\n")
        self.put(DIALECTS, "# path\tdialect\n")
        configs = set(FORMAT["CONFIG"].values()) | set(LINT["CONFIG"].values())
        configs.remove(".gersemirc")
        for path in configs:
            shutil.copyfile(ROOT / path, self.repo / path)
        self.put(".gersemirc", "line_length: 100\ndefinitions: [fixture-commands.cmake]\n")
        self.put(
            "fixture-commands.cmake",
            "function(fixture_target)\n"
            '    cmake_parse_arguments(FIXTURE "" "NAME" "SOURCES" ${ARGN})\n'
            "endfunction()\n",
        )
        paths = (
            MANIFEST,
            DIALECTS,
            ".gersemirc",
            "fixture-commands.cmake",
            *sorted(configs),
        )
        if self.commit_configuration:
            self.stage_and_commit("Fixture configuration", *paths)
        else:
            self.git("add", "--", *paths)

    def run_command(self, *args, expected=0, text=None, **kwargs):
        result = subprocess.run(
            args,
            cwd=self.repo,
            capture_output=True,
            text=True,
            timeout=25,
            env=(
                None
                if args[0] == "/usr/bin/git"
                else {**os.environ, "UML_LINT_TOOLS_PREFIX": str(fixture_tools().parent)}
            ),
            **kwargs,
        )
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, expected, output)
        if text is not None:
            self.assertIn(text, output)
        return result.stdout

    def git(self, *args, **kwargs):
        return self.run_command("/usr/bin/git", *args, **kwargs).strip()

    def put(self, path, content):
        file = self.repo / path
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(content)
        return file

    def stage_and_commit(self, message, *paths):
        self.git("add", "--", *paths)
        self.git("-c", "commit.gpgsign=false", "commit", "-q", "-F", "-", input=message + "\n")

    def commit(self, message, *paths):
        self.stage_and_commit(message, *paths)
        return self.git("rev-parse", "HEAD")

    def remove_loose_blob(self, rev, path):
        oid = self.git("rev-parse", f"{rev}:{path}")
        (self.repo / ".git/objects" / oid[:2] / oid[2:]).unlink()
        return oid

    def formatter(self, *args, **kwargs):
        return self.run_command(sys.executable, FORMATTER, *args, **kwargs)

    def linter(self, language, *args, expected=0, text=None, absent=None, subprocess_cli=False):
        args = ("--language", language, *args)
        if subprocess_cli:
            self.assertIsNone(absent)
            return self.run_command(sys.executable, LINTER, *args, expected=expected, text=text)
        return self.run_cli(LINT["main"], LINTER, args, expected, text, absent)

    def run_cli(self, main, entrypoint, args, expected, text, absent=None):
        # Use real, authenticated tools without rescanning the prefix for
        # each CLI call within this fixture process.
        out = io.StringIO()
        error = io.StringIO()
        cwd = Path.cwd()
        tools = fixture_tools()
        verify_tools = {"verify_tools": lambda *args: tools}
        try:
            os.chdir(self.repo)
            with (
                patch.object(sys, "argv", [str(entrypoint), *args]),
                patch.dict(FORMAT["main"].__globals__, verify_tools),
                patch.dict(LINT["FORMAT"], verify_tools),
                redirect_stdout(out),
                redirect_stderr(error),
            ):
                result = main()
        except SystemExit as failure:
            result = failure.code
        except (OSError, ValueError) as failure:
            result = 1
            error.write(str(failure))
        finally:
            os.chdir(cwd)
        self.assertEqual(result, expected, out.getvalue() + error.getvalue())
        if text:
            self.assertIn(text, out.getvalue() + error.getvalue())
        if absent:
            self.assertNotIn(absent, out.getvalue() + error.getvalue())
        return out.getvalue()


class FormattingCases(RepoCase):
    def formatter(self, *args, expected=0, text=None):
        if "--tools-prefix" in args or "diff" in args:
            return super().formatter(*args, expected=expected, text=text)
        return self.run_cli(FORMAT["main"], FORMATTER, args, expected, text)

    def test_all_five_new_source_families_discovered_without_policy_edits(self):
        initial_configs = self.git("ls-tree", "-r", "HEAD")
        for path, content in FIXTURES.values():
            self.put(path, content)
        self.put("untracked.cpp", "int f(){return 9;}\n")
        self.commit("Add ordinary sources", *(path for path, _ in FIXTURES.values()))
        self.formatter("--mode", "check", expected=1, text="5 formatting differences")
        self.assertEqual(self.git("status", "--porcelain"), "?? untracked.cpp")
        self.formatter("--mode", "fix", text="5 formatting differences")
        self.formatter("--mode", "check", text="0 formatting differences")
        for path, content in FIXTURES.values():
            with self.subTest(path=path):
                self.assertNotEqual((self.repo / path).read_text(), content)
        self.assertEqual((self.repo / "untracked.cpp").read_text(), "int f(){return 9;}\n")
        self.assertTrue(
            set(initial_configs.splitlines()) <= set(self.git("ls-tree", "-r", "HEAD").splitlines())
        )
        self.assertEqual(
            set(self.git("diff", "--name-only").splitlines()),
            {path for path, _ in FIXTURES.values()},
        )

    def test_staged_blob_and_diff_keep_worktree_and_index_intact(self):
        path = "thing's file.py"
        self.put(path, "value = 1\n")
        base = self.commit("Add initial source", path)
        self.put(path, "value=2\n")
        self.git("add", "--", path)
        self.put(path, "value = 3\n")
        self.formatter("--language", "python", "--scope", "staged", expected=1, text=path)
        self.formatter("--language", "python", "--scope", "changed", "--base", base)
        patch_text = self.formatter(
            "--language", "python", "--scope", "staged", "--mode", "diff", expected=1
        )
        self.assertIn("-value=2\n+value = 2\n", patch_text)
        self.assertEqual(self.git("show", f":{path}"), "value=2")
        self.assertEqual((self.repo / path).read_text(), "value = 3\n")

    def test_staged_exclusions_come_from_the_index(self):
        self.put("new.py", "value=2\n")
        self.git("add", "--", "new.py")
        self.put(MANIFEST, "permanent\tnew.py\tunstaged suppression\n")
        self.formatter("--language", "python", "--scope", "staged", expected=1, text="new.py")

    def test_deleted_renamed_paths_and_historical_blob(self):
        self.put("old.py", "value=2\n")
        self.put("gone.py", "other=3\n")
        left = self.commit("Add two sources", "old.py", "gone.py")
        self.git("mv", "old.py", "new.py")
        self.git("rm", "gone.py")
        self.git("-c", "commit.gpgsign=false", "commit", "-q", "-F", "-", input="Move source\n")
        right = self.git("rev-parse", "HEAD")
        (self.repo / "new.py").unlink()
        output = self.formatter(
            "--language",
            "python",
            "--scope",
            "changed",
            "--rev-range",
            f"{left}..{right}",
            expected=1,
            text="new.py",
        )
        self.assertNotIn("gone.py", output)
        self.assertNotIn("old.py", output)

    def test_missing_base_empty_diff_and_outside_request_are_errors(self):
        self.formatter("--scope", "changed", expected=2, text="requires --base")
        self.formatter("--scope", "changed", "--base", "nonexistent", expected=1)
        self.formatter(
            "--language",
            "python",
            "--scope",
            "changed",
            "--base",
            "HEAD",
            expected=1,
            text="no eligible files",
        )
        self.formatter(
            "--language",
            "python",
            "--scope",
            "paths",
            "--paths",
            "../other.py",
            expected=1,
            text="invalid repository path",
        )

    def test_dirty_file_preflight_checks_staged_and_unstaged_edits(self):
        for name in ("a-clean.py", "z-dirty.py"):
            self.put(name, "value=1\n")
        self.commit("Add sources", "a-clean.py", "z-dirty.py")
        self.put("z-dirty.py", "value=2\n")
        for stage in (False, True):
            if stage:
                self.git("add", "--", "z-dirty.py")
            self.formatter(
                "--language",
                "python",
                "--mode",
                "fix",
                expected=1,
                text="refusing to format dirty paths: z-dirty.py",
            )
            self.assertEqual((self.repo / "a-clean.py").read_text(), "value=1\n")
        self.formatter("--language", "python", "--mode", "fix", "--allow-dirty")
        self.assertEqual((self.repo / "z-dirty.py").read_text(), "value = 2\n")
        self.assertEqual(self.git("show", ":z-dirty.py"), "value=2")

    def test_index_flags_cannot_hide_changes_from_fix(self):
        self.put("case.py", "value=1\n")
        self.commit("Add unformatted source", "case.py")
        for flag in ("assume-unchanged", "skip-worktree", "intent-to-add"):
            with self.subTest(flag=flag):
                path = "case.py" if flag != "intent-to-add" else "added.py"
                self.put(path, "value=2\n")
                if flag == "intent-to-add":
                    self.git("add", "--intent-to-add", "--", path)
                else:
                    self.git("update-index", f"--{flag}", "--", path)
                self.formatter(
                    "--language",
                    "python",
                    "--mode",
                    "fix",
                    "--scope",
                    "paths",
                    "--paths",
                    path,
                    expected=1,
                    text=f"refusing to format dirty paths: {path}",
                )
                self.assertEqual((self.repo / path).read_text(), "value=2\n")
                self.formatter(
                    "--language",
                    "python",
                    "--mode",
                    "fix",
                    "--scope",
                    "paths",
                    "--paths",
                    path,
                    "--allow-dirty",
                )
                self.assertEqual((self.repo / path).read_text(), "value = 2\n")
                if flag != "intent-to-add":
                    self.assertEqual(self.git("show", f":{path}"), "value=1")
                    self.git("update-index", f"--no-{flag}", "--", path)

    def test_save_after_final_check_survives_exchange(self):
        source = self.put("case.py", "value=1\n")
        other = self.put("other.py", "value=2\n")
        self.commit("Add unformatted sources", source.name, other.name)
        scope = FORMAT["replace_source"].__globals__
        exchange = scope["exchange_paths"]
        saved = False

        def save_in_window(directory, temporary, name):
            nonlocal saved
            if not saved and name == source.name:
                saved = True
                self.run_command(
                    sys.executable,
                    "-c",
                    """
import os
from pathlib import Path
import sys

path = Path(sys.argv[1])
temporary = path.with_suffix(".saving")
temporary.write_text("value=999\\n")
os.replace(temporary, path)
""",
                    source,
                )
            exchange(directory, temporary, name)

        with patch.dict(scope, exchange_paths=save_in_window):
            self.formatter(
                "--language", "python", "--mode", "fix", expected=1, text="case.py: write conflict"
            )
        self.assertTrue(saved)
        self.assertEqual(source.read_text(), "value=999\n")
        self.assertEqual(other.read_text(), "value = 2\n")
        self.assertEqual(list(self.repo.glob(".format-*")), [])

    def test_exclusions_and_symlink_targets_never_written(self):
        held = (MOPS, "generated/nested/new.py")
        for file in (*held, "directory/member.py", "substituted.py", "safe.py"):
            self.put(file, "value=1\n")
        target = self.root / "outside.py"
        target.write_text("unnamed=3\n")
        (self.repo / "tracked-link.py").symlink_to(target)
        self.commit(
            "Add regular sources and a symlink",
            *held,
            "directory/member.py",
            "substituted.py",
            "safe.py",
            "tracked-link.py",
        )
        (self.repo / "substituted.py").unlink()
        (self.repo / "substituted.py").symlink_to(target)
        (self.repo / "directory").rename(self.root / "outside-directory")
        (self.repo / "directory").symlink_to(
            self.root / "outside-directory", target_is_directory=True
        )
        self.formatter(
            "--language", "python", "--mode", "fix", "--allow-dirty", text="1 eligible files"
        )
        self.assertEqual(target.read_text(), "unnamed=3\n")
        self.assertEqual((self.root / "outside-directory/member.py").read_text(), "value=1\n")
        for file in held:
            self.assertEqual((self.repo / file).read_text(), "value=1\n")
        self.assertEqual((self.repo / "safe.py").read_text(), "value = 1\n")

    def test_hardlink_target_unchanged_and_mode_preserved(self):
        target = self.root / "external.py"
        target.write_text("value=1\n")
        target.chmod(0o751)
        path = self.repo / "local.py"
        os.link(target, path)
        self.commit("Add executable source", "local.py")
        self.formatter("--language", "python", "--mode", "fix")
        self.assertEqual(target.read_text(), "value=1\n")
        self.assertEqual(path.read_text(), "value = 1\n")
        self.assertEqual(path.stat().st_mode & 0o777, 0o751)

    def test_line_range_and_report_only(self):
        path = self.put("selected.cpp", "int a=1;\nint b=2;\n")
        self.commit("Add ranged source", path.name)
        self.formatter(
            "--language", "cpp", "--mode", "check", "--report-only", text="1 formatting differences"
        )
        self.formatter("--language", "cpp", "--mode", "fix", "--line-range", "2:2")
        self.assertEqual(path.read_text(), "int a=1;\nint b = 2;\n")

    def test_prefix_refusal_and_xcode_version_mismatch(self):
        for prefix in (self.root / "missing", self.root / "unverified"):
            if prefix.name == "unverified":
                (prefix / "bin").mkdir(parents=True)
                rogue = prefix / "bin/ruff"
                rogue.write_text("#!/bin/sh\nprintf 'RUN_UNVERIFIED\\n'\n")
                rogue.chmod(0o755)
            result = self.formatter(
                "--language",
                "python",
                "--tools-prefix",
                prefix,
                expected=1,
                text="Publish it with dependencies/build-lint-tools.sh",
            )
            self.assertNotIn("RUN_UNVERIFIED", result)
        # Each listed build is held to its own swift-format, not to another build's.
        verify_swift = FORMAT["verify_swift"]
        builds = {("1.0", "first"): "1.2.3", ("2.0", "second"): "4.5.6"}
        for (version, build), own in builds.items():
            for shipped in builds.values():
                printed = {
                    "xcodebuild": f"Xcode {version}\nBuild version {build}\n".encode(),
                    "swift-format": f"{shipped}\n".encode(),
                }

                def tools(command, *args, output=printed, **kwargs):
                    return output[command[1]]

                with patch.dict(verify_swift.__globals__, invoke=tools, XCODE_BUILDS=builds):
                    if shipped == own:
                        self.assertEqual(verify_swift(self.repo), build)
                    else:
                        with self.assertRaisesRegex(ValueError, f"{own} is required"):
                            verify_swift(self.repo)

    def test_shebang_and_sourced_bash_adapter(self):
        self.put("tools/sourced.sh", "items=( one two )\n")
        self.put("tools/command", "#!/usr/bin/env -S bash -e\nitems=( one two )\n")
        (self.repo / "tools/command").chmod(0o755)
        self.put(DIALECTS, "tools/sourced.sh\tbash\n")
        self.commit("Add Bash sources", DIALECTS, "tools/sourced.sh", "tools/command")
        self.formatter("--language", "shell", "--mode", "fix")
        self.assertIn("items=(one two)", (self.repo / "tools/sourced.sh").read_text())
        self.assertIn("items=(one two)", (self.repo / "tools/command").read_text())


class EquivalenceCases(RepoCase):
    def test_language_equivalence_mutants(self):
        cases = (
            (
                "cpp",
                "#define A(x) x\nint f(){return A(1);}\n",
                "#define A(x) x\nint f() { return A(1); }\n",
                "#define A (x) x\nint f() { return A(1); }\n",
            ),
            (
                "cpp",
                "#define S(x) #x\nconst char* a = S(a+b);\n",
                "#define S(x) #x\nconst char *a = S( a+b );\n",
                "#define S(x) #x\nconst char *a = S(a + b);\n",
            ),
            ("cpp", 'const char* a = "a b";\n', 'const char *a="a b";\n', 'const char *a="ab";\n'),
            ("cmake", "SeT(  a [=[x y]=] )\n", "set(a [=[x y]=])\n", "set(a [=[xy]=])\n"),
            ("cmake", 'set(a  -DNAME="a b")\n', 'set(a -DNAME="a b")\n', 'set(a -DNAME= "a b")\n'),
            (
                "python",
                "a=1  # noqa: F841\nb=2\n",
                "a = 1  # noqa: F841\n\nb = 2\n",
                "a = 1\nb = 2  # noqa: F841\n",
            ),
            (
                "python",
                "import math  # noqa: F401\n",
                "\nimport math  # noqa: F401\n",
                "# noqa: F401\nimport math\n",
            ),
            (
                "shell",
                "#!/bin/sh\ncat <<EOF\na b\nEOF\n",
                "#!/bin/sh\ncat  <<EOF\na b\nEOF\n",
                "#!/bin/sh\ncat <<EOF\nab\nEOF\n",
            ),
            (
                "swift",
                'let action = handler(value)\nlet items = [1, 2]\nlet map = ["a": 1,]\n',
                'let action = handler( value )\nlet items = [\n    1, 2,\n]\nlet map = ["a": 1]\n',
                'let action = handler\n(value)\nlet items = [1, 2]\nlet map = ["a": 1]\n',
            ),
            (
                "swift",
                '// swift-tools-version: 6.0\nlet a = """\n a\n """\n',
                '// swift-tools-version: 6.0\nlet a = "a"\n',
                '// swift-tools-version: 5.9\nlet a = "a"\n',
            ),
        )
        for family, original, formatting, mutant in cases:
            with self.subTest(family=family, original=original):
                tool = ROOT / f"tools/style/verify-{family}-equivalence.py"
                context = ("--standalone",) if family == "cpp" else ()
                before = self.put("before", original)
                after = self.put("after", formatting)
                self.run_command(sys.executable, tool, before, after, *context, text="equivalent")
                self.put("after", mutant)
                self.run_command(
                    sys.executable,
                    tool,
                    before,
                    after,
                    *context,
                    expected=1,
                    text="differ beyond formatting",
                )

    def test_shell_dash_heredoc_leading_tabs(self):
        tool = ROOT / "tools/style/verify-shell-equivalence.py"
        equal_cases = (
            (
                "#!/bin/sh\nif true; then\n\tcat <<-EOF\n\t$value\n\tEOF\nfi\n",
                "#!/bin/sh\nif true; then\n\tcat <<-EOF\n\t\t$value\n\t\tEOF\nfi\n",
            ),
            ("#!/bin/sh\ncat <<-EOF\n$value\nEOF\n", "#!/bin/sh\ncat <<-EOF\n\t$value\n\tEOF\n"),
            ("#!/bin/sh\ncat <<-EOF\n\tEOF\n", "#!/bin/sh\ncat <<-EOF\nEOF\n"),
            (
                "#!/bin/sh\nif true; then\n\tcat <<-'EOF'\n\t$value\n\t  indented\n\tEOF\nfi\n",
                "#!/bin/sh\nif true; then\n\tcat <<-'EOF'\n\t\t$value\n\t\t  indented\n\tEOF\nfi\n",
            ),
            (
                "#!/bin/sh\ncat <<-EOF\n\t\\\\\n\tb\nEOF\n",
                "#!/bin/sh\ncat <<-EOF\n\t\t\\\\\n\t\tb\nEOF\n",
            ),
            (
                "#!/bin/sh\ncat <<-'EOF'\n\t\\\n\tb\n\tEOF\n",
                "#!/bin/sh\ncat <<-'EOF'\n\t\t\\\n\t\tb\n\t\tEOF\n",
            ),
        )
        for original, reformatted in equal_cases:
            with self.subTest(kind="equal", original=original):
                before = self.put("before", original)
                after = self.put("after", reformatted)
                self.run_command(sys.executable, tool, before, after, text="equivalent")

        different_cases = (
            ("#!/bin/sh\ncat <<EOF\n\t$value\nEOF\n", "#!/bin/sh\ncat <<EOF\n\t\t$value\nEOF\n"),
            ("#!/bin/sh\ncat <<'EOF'\n\ta\nEOF\n", "#!/bin/sh\ncat <<'EOF'\n\t\ta\nEOF\n"),
            (
                "#!/bin/sh\ncat <<-EOF\n\t$value\ta\n\tEOF\n",
                "#!/bin/sh\ncat <<-EOF\n\t$value\t\ta\n\tEOF\n",
            ),
            (
                "#!/bin/sh\ncat <<-'EOF'\n\ta\tb\n\tEOF\n",
                "#!/bin/sh\ncat <<-'EOF'\n\ta\t\tb\n\tEOF\n",
            ),
            (
                "#!/bin/sh\ncat <<-EOF\n\t  $value\n\tEOF\n",
                "#!/bin/sh\ncat <<-EOF\n\t   $value\n\tEOF\n",
            ),
            ("#!/bin/sh\ncat <<-'EOF'\n\t a\n\tEOF\n", "#!/bin/sh\ncat <<-'EOF'\n\t  a\n\tEOF\n"),
            ("#!/bin/sh\ncat <<-EOF\n\t \ta\n\tEOF\n", "#!/bin/sh\ncat <<-EOF\n\t \t\ta\n\tEOF\n"),
            ("#!/bin/sh\ncat <<-EOF\n\\\nb\nEOF\n", "#!/bin/sh\ncat <<-EOF\n\t\\\n\tb\nEOF\n"),
            (
                "#!/bin/sh\nif true; then\n\tcat <<-EOF\n\t\\\n\tb\n\tEOF\nfi\n",
                "#!/bin/sh\nif true; then\n\tcat <<-EOF\n\t\t\\\n\t\tb\n\tEOF\nfi\n",
            ),
            ("#!/bin/sh\ncat <<-EOF\n\\\n\tb\nEOF\n", "#!/bin/sh\ncat <<-EOF\n\t\\\n\tb\nEOF\n"),
            ("#!/bin/sh\ncat <<-EOF\n\\\n\tb\nEOF\n", "#!/bin/sh\ncat <<-EOF\n\\\n\t\tb\nEOF\n"),
        )
        for original, mutant in different_cases:
            with self.subTest(kind="different", original=original):
                before = self.put("before", original)
                after = self.put("after", mutant)
                self.run_command(
                    sys.executable, tool, before, after, expected=1, text="differ beyond formatting"
                )

    def test_python_revision_comparison_and_zero_file_refusal(self):
        tool = ROOT / "tools/style/verify-python-equivalence.py"
        before_code = "x=1  # type: ignore[assignment]\ny=2  # noqa: F841\n"
        after_code = "x = 1  # type: ignore[assignment]\n\ny = 2  # noqa: F841\n"
        self.put("pkg/sample.py", before_code)
        self.put("pkg/other.py", "z=3\n")
        self.put(MOPS, "a=1\n")
        self.put("generated/g.py", "b=1\n")
        self.put("notes.txt", "v1\n")
        base = self.commit(
            "Add Python fixtures",
            "pkg/sample.py",
            "pkg/other.py",
            MOPS,
            "generated/g.py",
            "notes.txt",
        )

        # Zero files changed fails loudly.
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{base}..{base}",
            expected=1,
            text="checked zero files",
        )

        # Excluded and non-Python edits alone also count as zero checked files.
        self.put(MOPS, "a = 1\n")
        self.put("generated/g.py", "b = 1\n")
        self.put("notes.txt", "v2\n")
        only_excluded = self.commit(
            "Edit excluded and text files", MOPS, "generated/g.py", "notes.txt"
        )
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{base}..{only_excluded}",
            expected=1,
            text="checked zero files",
        )

        # Reformatting commits pass even when staged and working trees contain broken edits.
        self.put("pkg/sample.py", after_code)
        self.put("pkg/other.py", "z = 3\n")
        self.put("notes.txt", "v3\n")
        reformatted = self.commit("Format pkg", "pkg/sample.py", "pkg/other.py", "notes.txt")
        self.put("pkg/sample.py", "def broken(:\n")
        self.git("add", "--", "pkg/sample.py")
        self.put("pkg/sample.py", "x = 999\n")
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{only_excluded}..{reformatted}",
            text="equivalent (2 files)",
        )
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{only_excluded}..{reformatted}",
            "--paths",
            "pkg/other.py",
            text="equivalent (1 files)",
        )
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{only_excluded}..{reformatted}",
            "--paths",
            "missing",
            expected=1,
            text="checked zero files",
        )

        # Restore working tree and index before committing a directive shift.
        self.git("reset", "--hard", reformatted)
        self.put("pkg/sample.py", "x = 1  # noqa: F841\n\ny = 2  # type: ignore[assignment]\n")
        mutant = self.commit("Shift directives", "pkg/sample.py")
        self.put("pkg/sample.py", after_code)
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{reformatted}..{mutant}",
            expected=1,
            text="differ beyond formatting",
        )
        self.git("reset", "--hard", mutant)

        # File mode changes, added files, and deleted files are rejected.
        self.git("switch", "-c", "mode-check", reformatted)
        (self.repo / "pkg/sample.py").chmod(0o755)
        chmod_rev = self.commit("Change mode", "pkg/sample.py")
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{reformatted}..{chmod_rev}",
            expected=1,
            text="file mode changed",
        )

        self.git("switch", "-c", "add-check", reformatted)
        self.put("pkg/added.py", "w = 4\n")
        add_rev = self.commit("Add Python file", "pkg/added.py")
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{reformatted}..{add_rev}",
            expected=1,
            text="missing or non-regular",
        )

        self.git("switch", "-c", "del-check", reformatted)
        self.git("rm", "-q", "pkg/other.py")
        self.git(
            "-c", "commit.gpgsign=false", "commit", "-q", "-F", "-", input="Delete Python file\n"
        )
        del_rev = self.git("rev-parse", "HEAD")
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{reformatted}..{del_rev}",
            expected=1,
            text="missing or non-regular",
        )

    def test_swift_revision_comparison_and_zero_file_refusal(self):
        tool = ROOT / "tools/style/verify-swift-equivalence.py"
        before_code = 'let items=[1,2]\nlet text="""\n a\n """\n'
        after_code = 'let items = [\n    1, 2,\n]\nlet text = "a"\n'
        self.put("pkg/Sample.swift", before_code)
        self.put("pkg/Other.swift", "let z=3\n")
        self.put("generated/G.swift", "let b=1\n")
        self.put("notes.txt", "v1\n")
        base = self.commit(
            "Add Swift fixtures",
            "pkg/Sample.swift",
            "pkg/Other.swift",
            "generated/G.swift",
            "notes.txt",
        )

        # Zero files changed fails loudly.
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{base}..{base}",
            expected=1,
            text="checked zero files",
        )

        # Excluded and non-Swift edits alone also count as zero checked files.
        self.put("generated/G.swift", "let b = 1\n")
        self.put("notes.txt", "v2\n")
        only_excluded = self.commit(
            "Edit excluded and text files", "generated/G.swift", "notes.txt"
        )
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{base}..{only_excluded}",
            expected=1,
            text="checked zero files",
        )

        # Reformatting commits pass even when staged and working trees contain broken edits.
        self.put("pkg/Sample.swift", after_code)
        self.put("pkg/Other.swift", "let z = 3\n")
        self.put("notes.txt", "v3\n")
        reformatted = self.commit("Format pkg", "pkg/Sample.swift", "pkg/Other.swift", "notes.txt")
        self.put("pkg/Sample.swift", "func broken( {\n")
        self.git("add", "--", "pkg/Sample.swift")
        self.put("pkg/Sample.swift", "let x = 999\n")
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{only_excluded}..{reformatted}",
            text="equivalent (2 files)",
        )
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{only_excluded}..{reformatted}",
            "--paths",
            "pkg/Other.swift",
            text="equivalent (1 files)",
        )
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{only_excluded}..{reformatted}",
            "--paths",
            "missing",
            expected=1,
            text="checked zero files",
        )

        # Restore working tree and index before committing a string-literal mutant.
        self.git("reset", "--hard", reformatted)
        self.put("pkg/Sample.swift", 'let items = [\n    1, 2,\n]\nlet text = "b"\n')
        mutant = self.commit("Mutate string literal", "pkg/Sample.swift")
        self.put("pkg/Sample.swift", after_code)
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{reformatted}..{mutant}",
            expected=1,
            text="string literals: pkg/Sample.swift",
        )
        self.git("reset", "--hard", mutant)

        # File mode changes, added files, and deleted files are rejected.
        self.git("switch", "-c", "mode-check", reformatted)
        (self.repo / "pkg/Sample.swift").chmod(0o755)
        chmod_rev = self.commit("Change mode", "pkg/Sample.swift")
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{reformatted}..{chmod_rev}",
            expected=1,
            text="file mode changed",
        )

        self.git("switch", "-c", "add-check", reformatted)
        self.put("pkg/Added.swift", "let w = 4\n")
        add_rev = self.commit("Add Swift file", "pkg/Added.swift")
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{reformatted}..{add_rev}",
            expected=1,
            text="missing or non-regular",
        )

        self.git("switch", "-c", "del-check", reformatted)
        self.git("rm", "-q", "pkg/Other.swift")
        self.git(
            "-c", "commit.gpgsign=false", "commit", "-q", "-F", "-", input="Delete Swift file\n"
        )
        del_rev = self.git("rev-parse", "HEAD")
        self.run_command(
            sys.executable,
            tool,
            "--rev-range",
            f"{reformatted}..{del_rev}",
            expected=1,
            text="missing or non-regular",
        )

    def test_cpp_self_comparison_and_missing_compile_context(self):
        tool = ROOT / "tools/style/verify-cpp-equivalence.py"
        header = ROOT / "tests/unit/arm64/arm64_jit_v2_rows.hpp"
        self.run_command(sys.executable, tool, header, header, text="equivalent")
        before = self.put(
            "before.cpp", "#include <assert.h>\nvoid f(int a, int b) { assert(a+b); }\n"
        )
        after = self.put("after.cpp", before.read_text().replace("a+b", "a + b"))
        self.run_command(
            sys.executable,
            tool,
            before,
            after,
            expected=2,
            text="unverified: preprocessing requires the owning compile commands",
        )
        self.put("before.cpp", '#include "missing-fixture.hpp"\nint n=1;\n')
        self.put("after.cpp", before.read_text().replace("n=1", "n = 1"))
        self.run_command(
            sys.executable,
            tool,
            before,
            after,
            "--standalone",
            expected=2,
            text="unverified: standalone preprocessing failed",
        )


class LintCases(RepoCase):
    # Each history test can include the configuration in its first commit.
    commit_configuration = False

    def test_all_four_linters_report_new_findings(self):
        fixtures = {
            "python": ("fresh.py", "import math\n"),
            "swift": ("fresh.swift", "let unused = [].count == 0\n"),
            "shell": ("fresh.sh", "#!/bin/sh\nunused=hi\necho hello\n"),
            "markdown": ("fresh.md", "Title\n=====\n\n```\ncode\n```\n"),
        }
        for family, (path, data) in fixtures.items():
            with self.subTest(family=family):
                name = LINT["BASELINES"][family]
                self.put(name, "")
                self.put(path, data)
                self.stage_and_commit("Add lint source", path, name)
                self.linter(family, expected=1, text=f"{path}:")

    BASELINE = "tools/style/baselines/python.tsv"

    def enroll(self, *, subprocess_cli=False):
        contents = self.linter("python", "--initialize", subprocess_cli=subprocess_cli)
        self.put(self.BASELINE, contents)
        self.stage_and_commit("Enroll baseline", self.BASELINE)
        return contents

    def test_missing_parent_blob_is_not_first_enrollment(self):
        self.put("one.py", "import math\n")
        self.stage_and_commit("Add source without a baseline", "one.py")
        initial = self.enroll()
        peers = {family: path for family, path in LINT["BASELINES"].items() if family != "python"}
        # Reuse the same blob to exercise ancestry for each baseline family.
        for path in peers.values():
            self.put(path, initial)
        self.stage_and_commit("Enroll the other baseline families", *peers.values())
        self.linter("python", text="1 findings, 0 new, 0 stale")
        for family, path in peers.items():
            LINT["verify_shrinkage"](
                self.repo, fixture_tools(), family, path, LINT["baseline"](initial)
            )

        self.put("two.py", "import os\n")
        self.git("add", "--", "two.py")
        grown = self.linter_baseline_snapshot("python")
        for path in LINT["BASELINES"].values():
            self.put(path, grown)
        parent = self.git("rev-parse", "HEAD")
        self.stage_and_commit("Grow the baselines", *LINT["BASELINES"].values(), "two.py")
        self.linter("python", expected=1, text="committed baseline grew")
        oid = self.remove_loose_blob(parent, self.BASELINE)
        self.linter("python", expected=1, text=oid)
        for family, path in peers.items():
            with self.subTest(family=family), self.assertRaisesRegex(ValueError, oid):
                LINT["verify_shrinkage"](
                    self.repo, fixture_tools(), family, path, LINT["baseline"](grown)
                )

    def test_rekey_skips_unpaired_sources_with_missing_objects(self):
        self.put("old.swift", "let old = 1\n")
        self.put(LINT["BASELINES"]["swift"], LINT["HEADER"])
        before = self.commit(
            "Add Swift source and empty baseline", "old.swift", LINT["BASELINES"]["swift"]
        )
        self.remove_loose_blob(before, "old.swift")
        (self.repo / "old.swift").unlink()
        self.linter("swift", "--rekey", text="re-keyed 0 allowances")

        self.git("rm", "--", "old.swift")
        self.put("new.swift", "let new = 2\n")
        after = self.commit("Replace the source with a different path", "new.swift")
        self.remove_loose_blob(after, "new.swift")
        self.assertEqual(
            LINT["rekey_transitions"](self.repo, fixture_tools(), "swift", before, after), []
        )

    def test_git_blob_batches_are_bounded(self):
        read_blobs = FORMAT["git_blobs"]
        scope = read_blobs.__globals__
        limit = 64
        paths = [f"source-{n}.py" for n in range(limit + 1)]
        for path in paths:
            self.put(path, "value = 1\n")
        self.stage_and_commit("Add sources for the blob reader", *paths)
        invoke = scope["invoke"]
        sizes = []

        def record_batch(command, root, data, **kwargs):
            sizes.append(len(data.splitlines()))
            return invoke(command, root, data, **kwargs)

        with patch.dict(scope, invoke=record_batch):
            blobs = read_blobs(self.repo, [f"HEAD:{path}" for path in paths])
        self.assertEqual(list(blobs.values()), [b"value = 1\n"] * len(paths))
        self.assertEqual(sizes, [limit, 1])

    def test_ruff_shadowing_survives_embedded_line_number_changes(self):
        path = "shadowed.py"
        code = "import math\n\nprint(math.pi)\nfor math in range(2):\n    print(math)\n"
        self.put(path, code)
        self.stage_and_commit("Add shadowed import", path)
        contents = self.enroll(subprocess_cli=True)
        self.assertIn("\nF402\t", contents)
        self.put(path, "# A comment above the import.\n" + code)
        self.linter("python", text="0 new, 0 stale")
        self.assertEqual((self.repo / self.BASELINE).read_text(), contents)

    def test_normalize_diagnostic_path_and_coordinates(self):
        normalize = LINT["without_location"]
        before = "Problem in /work/old/thing.py:18:3, imported from line 100"
        after = "Problem in nested/new.py:20:3, imported from line 102"
        self.assertEqual(normalize(before), normalize(after))
        self.assertNotIn("thing.py", normalize(before))
        self.assertNotIn("100", normalize(before))
        self.assertEqual(
            normalize("Cannot open '/old path/file.py'"),
            normalize("Cannot open 'new folder/other.py'"),
        )

    def test_identical_rename_preserves_allowance_and_new_copy_fails(self):
        self.put("before.py", "import math\n")
        self.stage_and_commit("Add undiscovered import", "before.py")
        contents = self.enroll(subprocess_cli=True)
        self.assertIn("\nF401\t", contents)
        (self.repo / "nested").mkdir()
        self.git("mv", "--", "before.py", "nested/after.py")
        self.linter("python", text="0 new, 0 stale")
        self.assertEqual((self.repo / self.BASELINE).read_text(), contents)
        self.put("nested/a-copy.py", "import math\n")
        self.git("add", "--", "nested/a-copy.py")
        self.linter("python", expected=1, text="nested/a-copy.py:1: F401:")

    def test_fixed_or_deleted_finding_requires_atomic_refresh(self):
        for name, module in (("fixed.py", "math"), ("deleted.py", "os")):
            self.put(name, f"import {module}\n")
        self.stage_and_commit("Add two unused imports", "fixed.py", "deleted.py")
        contents = self.enroll()
        self.put("fixed.py", "value = 1\n")
        self.linter(
            "python", expected=1, text="python3 scripts/check-lint.py --language python --refresh"
        )
        self.linter("python", "--refresh", text="refreshed 1 stale allowances")
        self.stage_and_commit("Remove first allowance", self.BASELINE, "fixed.py")
        self.git("rm", "--", "deleted.py")
        self.linter(
            "python", expected=1, text="python3 scripts/check-lint.py --language python --refresh"
        )
        self.linter("python", "--refresh", text="refreshed 1 stale allowances")
        self.stage_and_commit("Remove remaining allowance", self.BASELINE)
        self.linter("python", text="0 new, 0 stale")
        self.put(self.BASELINE, contents)
        self.linter("python", expected=1, text="working baseline grew")
        self.stage_and_commit("Restore old allowances", self.BASELINE)
        self.linter("python", expected=1, text="committed baseline grew")

    def test_refresh_rejects_new_findings_and_keeps_allowances(self):
        path = "case.py"
        self.put(path, "import math\n")
        self.stage_and_commit("Add unused import", path)
        contents = self.enroll()
        self.put(path, "import os\n")
        self.linter("python", "--refresh", expected=1, text="case.py:1: F401:")
        self.assertEqual((self.repo / self.BASELINE).read_text(), contents)

    def test_grown_baseline_is_reported_before_a_lint_that_fails(self):
        self.put("case.py", "import math\n")
        self.stage_and_commit("Add unused import", "case.py")
        contents = self.enroll()
        self.put("ruff.toml", "not a configuration\n")
        self.linter("python", expected=1, text="ruff.toml")
        self.put(self.BASELINE, contents.replace("\t1\n", "\t2\n"))
        for option in ((), ("--refresh",)):
            self.linter("python", *option, expected=1, text="working baseline grew")

    def test_a_left_out_path_is_warned_of_only_under_a_history_that_holds(self):
        self.put("case.py", "import math\n")
        self.put("other.py", "value = 1\n")
        self.stage_and_commit("Add sources", "case.py", "other.py")
        contents = self.enroll()
        (self.repo / "case.py").unlink()
        (self.repo / "case.py").symlink_to("missing.py")
        warning = "refusing symlink: case.py"
        self.linter("python", expected=1, text=warning)
        self.put("ruff.toml", "not a configuration\n")
        self.linter("python", expected=1, text=warning)
        self.put(self.BASELINE, contents.replace("\t1\n", "\t2\n"))
        for option in ((), ("--refresh",)):
            self.linter("python", *option, expected=1, text="working baseline grew", absent=warning)

    def test_baseline_rejects_path_columns(self):
        for path in ("/outside.py", "../outside.py"):
            self.put(self.BASELINE, f"{path}\tF401\t{'0' * 64}\t1\n")
            self.linter("python", expected=1, text="invalid number of fields")

    def test_two_branch_shrinks_merge_with_or_without_a_conflict(self):
        modules = ("math", "os", "sys", "time", "json", "re")
        for module in modules:
            self.put(f"{module}_test.py", f"import {module}\n")
        self.stage_and_commit(
            "Add independently fixable warnings", *(f"{m}_test.py" for m in modules)
        )
        selection = LINT["Selection"](self.repo)
        _, counts, locations = LINT["collect"](selection, fixture_tools(), "python")
        enrolled = LINT["render"](counts)
        self.put(self.BASELINE, enrolled)
        enrollment = self.commit("Enroll baseline", self.BASELINE)
        digest_order = sorted(locations)

        for conflict in (False, True):
            with self.subTest(conflict=conflict):
                ours = digest_order[0]
                theirs = digest_order[1 if conflict else -2]
                for branch, removed, refresh in (
                    (f"topic-{conflict}", ours, False),
                    (f"upstream-{conflict}", theirs, not conflict),
                ):
                    self.git("switch", "-c", branch, enrollment)
                    [(fixed, _, _)] = locations[removed]
                    self.put(fixed, "value = 1\n")
                    remaining = counts.copy()
                    del remaining[removed]
                    expected = LINT["render"](remaining)
                    if refresh:
                        self.linter("python", "--refresh", text="refreshed 1 stale allowances")
                        self.assertEqual((self.repo / self.BASELINE).read_text(), expected)
                    else:
                        self.put(self.BASELINE, expected)
                    self.stage_and_commit("Remove one unused import", fixed, self.BASELINE)

                self.git("switch", f"topic-{conflict}")
                self.run_command(
                    "/usr/bin/git",
                    "-c",
                    "commit.gpgsign=false",
                    "merge",
                    "--no-edit",
                    f"upstream-{conflict}",
                    expected=int(conflict),
                    text="CONFLICT" if conflict else None,
                )
                if conflict:
                    self.linter("python", expected=1, text="baseline merge conflict")
                    self.linter("python", "--refresh", text="resolved baseline contents")
                    self.stage_and_commit("Merge both lint reductions", self.BASELINE)
                self.linter("python", text="0 new, 0 stale")
                self.assertEqual(
                    len((self.repo / self.BASELINE).read_text().splitlines()),
                    len(enrolled.splitlines()) - 2,
                )

    def test_descendant_keeps_second_parent_baseline_cap(self):
        self.put("first.py", "import math\n")
        self.put("second.py", "import os\n")
        self.stage_and_commit("Add two findings", "first.py", "second.py")
        self.enroll()
        self.git("switch", "-c", "topic")
        self.put("first.py", "value = 1\n")
        self.linter("python", "--refresh")
        self.stage_and_commit("Shrink topic baseline", "first.py", self.BASELINE)
        ours = (self.repo / self.BASELINE).read_text()
        self.git("switch", "main")
        self.put("second.py", "value = 2\n")
        self.linter("python", "--refresh")
        self.stage_and_commit("Shrink main baseline", "second.py", self.BASELINE)
        self.git("switch", "topic")
        self.run_command(
            "/usr/bin/git",
            "-c",
            "commit.gpgsign=false",
            "merge",
            "--no-edit",
            "main",
            expected=1,
            text="CONFLICT",
        )
        self.put(self.BASELINE, ours)
        self.put("second.py", "import os\n")
        self.stage_and_commit("Reintroduce a finding in the merge", self.BASELINE, "second.py")
        self.put("unrelated.txt", "Another commit\n")
        self.stage_and_commit("Add unrelated file", "unrelated.txt")
        self.linter("python", "--refresh", expected=1, text="committed baseline grew")
        self.assertEqual((self.repo / self.BASELINE).read_text(), ours)

    def test_lint_excludes_corpus_script_and_tree(self):
        for path in (MOPS, "generated/new.py", "fresh.py"):
            self.put(path, "import math\n" if path != "fresh.py" else "value = 1\n")
        baseline = "tools/style/baselines/python.tsv"
        self.put(baseline, "")
        self.stage_and_commit(
            "Add new source and held files", MOPS, "generated/new.py", "fresh.py", baseline
        )
        self.linter("python", text="checked 1 files, 0 findings")

    def enroll_language(self, language):
        baseline_path = f"tools/style/baselines/{language}.tsv"
        contents = self.linter(language, "--initialize")
        self.put(baseline_path, contents)
        self.stage_and_commit(f"Enroll {language} baseline", baseline_path)
        return baseline_path, contents

    def test_rekey_passes_across_languages_and_blocks_later_additions(self):
        shell_script = (
            "#!/bin/sh\n"
            "read_vals() {\n"
            '\tcase "$1" in\n'
            '\t"A") set -- $value; first=${1-} ;;\n'
            "\tesac\n"
            '\tsort > "$staging.tsv"\n'
            "\tmkdir -p /tmp/x && \\\n"
            "\t\techo ok || echo fail\n"
            "}\n"
        )
        bash_script = (
            "#!/usr/bin/env bash\n"
            "check_dep() {\n"
            '\tcase "$1" in\n'
            "\t*OpenGL*|*OpenGLES*) return 0 ;;\n"
            "\t@rpath/$fw.framework/$fw) return 0 ;;\n"
            "\tesac\n"
            "}\n"
        )
        python_script = "def f( ):\n    x=1\n    return 0\n"
        swift_script = "func f( ) -> Bool { return [].count == 0 }\n"
        self.put("a.sh", shell_script)
        self.put("b.sh", bash_script)
        self.put("c.py", python_script)
        self.put("d.swift", swift_script)
        self.stage_and_commit("Add sources with lint findings", "a.sh", "b.sh", "c.py", "d.swift")

        for language, paths in (
            ("shell", ("a.sh", "b.sh")),
            ("python", ("c.py",)),
            ("swift", ("d.swift",)),
        ):
            with self.subTest(language=language):
                baseline_path, before_text = self.enroll_language(language)
                self.run_cli(
                    FORMAT["main"],
                    FORMATTER,
                    (
                        "--language",
                        language,
                        "--mode",
                        "fix",
                        "--scope",
                        "paths",
                        "--paths",
                        *paths,
                    ),
                    0,
                    None,
                )
                self.linter(language, expected=1, text="stale")
                self.linter(language, "--rekey", text="re-keyed")
                sweep = self.commit(f"Reformat {language} fixture", *paths, baseline_path)
                # Before .git-blame-ignore-revs lists the sweep, verify_shrinkage rejects it.
                self.linter(language, expected=1, text="committed baseline grew")
                ignore = (
                    (self.repo / ".git-blame-ignore-revs").read_text()
                    if (self.repo / ".git-blame-ignore-revs").exists()
                    else ""
                )
                self.put(".git-blame-ignore-revs", ignore + f"{sweep}\n")
                self.stage_and_commit(f"Ignore {language} sweep", ".git-blame-ignore-revs")
                self.linter(language, text="0 new, 0 stale")
                # A later ordinary commit cannot restore old rows or add a new row.
                self.put(baseline_path, before_text)
                self.linter(language, expected=1, text="working baseline grew")
                self.stage_and_commit("Sneak old baseline row", baseline_path)
                self.linter(language, expected=1, text="committed baseline grew")

    def test_rekey_refuses_added_moved_rule_file_description_or_extra_rows(self):
        self.put("one.py", "def f( ):\n    x=1\n    return 0\n")
        self.put("two.py", "value = 1\n")
        self.stage_and_commit("Add Python files", "one.py", "two.py")
        baseline_path, original = self.enroll_language("python")
        base_commit = self.git("rev-parse", "HEAD")

        # (a) Commit adds a finding (even if listed in .git-blame-ignore-revs).
        self.put("one.py", "def f():\n    x = 1\n    z = 2\n    return 0\n")
        self.linter("python", "--rekey", expected=1, text="new")
        self.assertEqual((self.repo / baseline_path).read_text(), original)

        # Build a commit that adds a finding + updates baseline, listed in ignore-revs.
        self.git("switch", "-c", "bad-add", base_commit)
        self.put("one.py", "def f():\n    x = 1\n    z = 2\n    return 0\n")
        self.put(baseline_path, original + "F841\t" + ("a" * 64) + "\t1\n")
        bad_add = self.commit("Add finding in sweep", "one.py", baseline_path)
        self.put(".git-blame-ignore-revs", f"{bad_add}\n")
        self.stage_and_commit("List bad-add", ".git-blame-ignore-revs")
        self.linter("python", expected=1, text="committed baseline grew")

        # (b) Commit moves finding to another rule (F841 -> F401) in same file.
        self.git("switch", "-c", "bad-rule", base_commit)
        self.put("one.py", "import math\ndef f():\n    return 0\n")
        self.linter("python", "--rekey", expected=1, text="new")
        self.put(baseline_path, self.linter_baseline_snapshot("python"))
        bad_rule = self.commit("Trade rule in sweep", "one.py", baseline_path)
        self.put(".git-blame-ignore-revs", f"{bad_rule}\n")
        self.stage_and_commit("List bad-rule", ".git-blame-ignore-revs")
        self.linter("python", expected=1, text="committed baseline grew")

        # (c) Commit moves finding to another file (one.py -> two.py), same rule.
        self.git("switch", "-c", "bad-file", base_commit)
        self.put("one.py", "def f():\n    return 0\n")
        self.put("two.py", "def g():\n    x = 1\n    return 0\n")
        self.linter("python", "--rekey", expected=1, text="new")
        self.put(baseline_path, self.linter_baseline_snapshot("python"))
        bad_file = self.commit("Move finding across files", "one.py", "two.py", baseline_path)
        self.put(".git-blame-ignore-revs", f"{bad_file}\n")
        self.stage_and_commit("List bad-file", ".git-blame-ignore-revs")
        self.linter("python", expected=1, text="committed baseline grew")

        # (d) Commit changes diagnostic description under same file and rule (x -> y in F841).
        self.git("switch", "-c", "bad-desc", base_commit)
        self.put("one.py", "def f():\n    y = 1\n    return 0\n")
        self.linter("python", "--rekey", expected=1, text="new")
        self.put(baseline_path, self.linter_baseline_snapshot("python"))
        bad_desc = self.commit("Change finding description", "one.py", baseline_path)
        self.put(".git-blame-ignore-revs", f"{bad_desc}\n")
        self.stage_and_commit("List bad-desc", ".git-blame-ignore-revs")
        self.linter("python", expected=1, text="committed baseline grew")

        # (e) Listed formatter commit also keeps old row alongside new row in baseline.
        self.git("switch", "-c", "bad-extra-row", base_commit)
        self.run_cli(
            FORMAT["main"],
            FORMATTER,
            ("--language", "python", "--mode", "fix", "--scope", "paths", "--paths", "one.py"),
            0,
            None,
        )
        rekeyed_line = self.linter_baseline_snapshot("python")
        self.put(baseline_path, original + rekeyed_line.splitlines()[-1] + "\n")
        bad_extra = self.commit("Format and duplicate baseline row", "one.py", baseline_path)
        self.put(".git-blame-ignore-revs", f"{bad_extra}\n")
        self.stage_and_commit("List bad-extra", ".git-blame-ignore-revs")
        self.linter("python", expected=1, text="committed baseline grew")

    def test_rekey_refuses_mixed_edit_and_hand_edit_in_listed_commit(self):
        # Reviewer's mixed-edit case: quote an enrolled SC2086 site and unquote another
        # in the same file (same rule and description).
        clean_before = (
            '#!/bin/sh\na=${1-}\nif true; then\nmkdir -p /tmp/x && \\\necho "$a" || echo fail\nfi\n'
        )
        mixed_before = '#!/bin/sh\ndir=${1-}\ncache=${2-}\necho $dir\nmkdir -p "$cache"\n'
        mixed_after = '#!/bin/sh\ndir=${1-}\ncache=${2-}\necho "$dir"\nmkdir -p $cache\n'
        self.put("clean.sh", clean_before)
        self.put("mixed.sh", mixed_before)
        self.stage_and_commit("Add shell scripts", "clean.sh", "mixed.sh")
        baseline_path, original = self.enroll_language("shell")
        base_commit = self.git("rev-parse", "HEAD")

        # Pure mixed edit in one file: --rekey and listed commit both refuse.
        self.put("mixed.sh", mixed_after)
        self.linter("shell", "--rekey", expected=1, text="1 new, 1 stale")
        self.assertEqual((self.repo / baseline_path).read_text(), original)

        self.git("switch", "-c", "listed-mixed", base_commit)
        self.put("mixed.sh", mixed_after)
        self.put(baseline_path, self.linter_baseline_snapshot("shell"))
        mixed_commit = self.commit("Mixed quote swap", "mixed.sh", baseline_path)
        self.put(".git-blame-ignore-revs", f"{mixed_commit}\n")
        self.stage_and_commit("List mixed commit", ".git-blame-ignore-revs")
        self.linter("shell", expected=1, text="committed baseline grew")

        # Listed commit formats clean.sh while hand-editing mixed.sh (even after shfmt):
        # clean.sh keeps its transition, while mixed.sh gets no re-key and fails.
        self.git("switch", "-c", "listed-with-hand-edit", base_commit)
        self.run_cli(
            FORMAT["main"],
            FORMATTER,
            ("--language", "shell", "--mode", "fix", "--scope", "paths", "--paths", "clean.sh"),
            0,
            None,
        )
        self.put("mixed.sh", mixed_after)
        self.run_cli(
            FORMAT["main"],
            FORMATTER,
            (
                "--language",
                "shell",
                "--mode",
                "fix",
                "--scope",
                "paths",
                "--paths",
                "mixed.sh",
                "--allow-dirty",
            ),
            0,
            None,
        )
        self.linter("shell", "--rekey", expected=1, text="mixed.sh:5: SC2086:")
        self.put(baseline_path, self.linter_baseline_snapshot("shell"))
        combo_commit = self.commit(
            "Format clean.sh and hand-edit mixed.sh",
            "clean.sh",
            "mixed.sh",
            baseline_path,
        )
        self.put(".git-blame-ignore-revs", f"{combo_commit}\n")
        self.stage_and_commit("List combo commit", ".git-blame-ignore-revs")
        self.linter("shell", expected=1, text="committed baseline grew")

    def test_lint_fails_loudly_on_shallow_grafted_and_replace_history(self):
        self.put("a.py", "def f():\n    x = 1\n    return 0\n")
        self.stage_and_commit("Add Python file", "a.py")
        baseline_path, _ = self.enroll_language("python")
        enrolled_commit = self.git("rev-parse", "HEAD")

        # Unlisted illegal baseline replacement on top of enrolled_commit.
        self.put("a.py", "def f():\n    y = 1\n    return 0\n")
        self.put(baseline_path, self.linter_baseline_snapshot("python"))
        illegal = self.commit("Unlisted baseline swap", "a.py", baseline_path)

        # Verify full history catches it first.
        self.linter("python", expected=1, text="committed baseline grew")

        # Shallow depth-1 clone fails loudly rather than passing silently.
        shallow = self.root / "shallow-clone"
        self.run_command(
            "/usr/bin/git",
            "clone",
            "-q",
            "--depth=1",
            f"file://{self.repo}",
            str(shallow),
        )
        saved_repo = self.repo
        try:
            self.repo = shallow
            self.linter(
                "python", expected=1, text="shallow repository lacks full baseline ancestry"
            )
        finally:
            self.repo = saved_repo

        # git replace --graft to make illegal a parentless root fails loudly.
        self.git("replace", "--graft", illegal)
        self.linter("python", expected=1, text="replace refs obscure baseline ancestry")
        self.git("replace", "-d", illegal)

        # .git/info/grafts making illegal parentless fails loudly.
        grafts = self.repo / ".git/info/grafts"
        grafts.parent.mkdir(parents=True, exist_ok=True)
        grafts.write_text(f"{illegal}\n")
        self.linter("python", expected=1, text="graft file obscures baseline ancestry")
        grafts.unlink()

        # Orphan parentless root commit carrying a non-empty baseline fails loudly.
        self.git("checkout", "--orphan", "orphan-root", illegal)
        orphan = self.commit(
            "Orphan baseline",
            "a.py",
            baseline_path,
            ".gersemirc",
            "fixture-commands.cmake",
            MANIFEST,
            DIALECTS,
            *sorted(set(FORMAT["CONFIG"].values()) | set(LINT["CONFIG"].values())),
        )
        self.assertNotEqual(orphan, enrolled_commit)
        self.linter("python", expected=1, text="lacks parent baseline history")

    def linter_baseline_snapshot(self, language):
        selection = LINT["Selection"](self.repo)
        _, counts, _ = LINT["collect"](selection, fixture_tools(), language)
        return LINT["render"](counts)

    def test_rekey_survives_merge_with_independent_shrink(self):
        self.put("a.py", "def f( ):\n    x=1\n    return 0\n")
        self.put("b.py", "import math\n")
        self.stage_and_commit("Add two Python files", "a.py", "b.py")
        baseline_path, _ = self.enroll_language("python")
        base_commit = self.git("rev-parse", "HEAD")

        self.git("switch", "-c", "sweep-branch", base_commit)
        self.run_cli(
            FORMAT["main"],
            FORMATTER,
            ("--language", "python", "--mode", "fix", "--scope", "paths", "--paths", "a.py"),
            0,
            None,
        )
        self.linter("python", "--rekey", text="re-keyed 1 allowances")
        sweep = self.commit("Format a.py", "a.py", baseline_path)
        self.put(".git-blame-ignore-revs", f"{sweep}\n")
        sweep_listed = self.commit("List sweep", ".git-blame-ignore-revs")

        self.git("switch", "-c", "shrink-branch", base_commit)
        self.put("b.py", "value = 1\n")
        self.linter("python", "--refresh", text="refreshed 1 stale allowances")
        self.stage_and_commit("Fix b.py", "b.py", baseline_path)

        # Merging shrink-branch while retaining sweep-branch's old b.py row is refused.
        self.git("switch", "-c", "bad-merge", "sweep-branch")
        ours_sweep = (self.repo / baseline_path).read_text()
        self.run_command(
            "/usr/bin/git",
            "-c",
            "commit.gpgsign=false",
            "merge",
            "--no-edit",
            "shrink-branch",
            expected=1,
            text="CONFLICT",
        )
        self.put(baseline_path, ours_sweep)
        self.put("b.py", "import math\n")
        self.stage_and_commit("Keep un-shrunk row in merge", baseline_path, "b.py")
        self.linter("python", expected=1, text="committed baseline grew")

        self.git("switch", "sweep-branch")
        self.run_command(
            "/usr/bin/git",
            "-c",
            "commit.gpgsign=false",
            "merge",
            "--no-edit",
            "shrink-branch",
            expected=1,
            text="CONFLICT",
        )
        self.linter("python", "--refresh", text="resolved baseline contents")
        self.stage_and_commit("Merge shrink into sweep", baseline_path)
        self.linter("python", text="0 new, 0 stale")

        # Merging sweep-branch into shrink-branch (other direction) also resolves cleanly.
        self.git("switch", "shrink-branch")
        self.run_command(
            "/usr/bin/git",
            "-c",
            "commit.gpgsign=false",
            "merge",
            "--no-edit",
            sweep_listed,
            expected=1,
            text="CONFLICT",
        )
        self.linter("python", "--refresh", text="resolved baseline contents")
        self.stage_and_commit("Merge sweep into shrink", baseline_path, ".git-blame-ignore-revs")
        self.linter("python", text="0 new, 0 stale")

    def test_rekey_accepts_formatter_dropped_rows_and_refuses_added_rows(self):
        before = (
            "from os import (\n"
            "  getcwd,\n"
            "  sep,\n"
            ")\n\n"
            "def f( ):\n"
            "    x=1\n"
            "    return getcwd() + sep\n"
        )
        pure_drop = (
            "from sys import (\n  argv,\n  platform,\n)\n\ndef g():\n    return (argv, platform)\n"
        )
        self.put("imp.py", before)
        self.put("only_drop.py", pure_drop)
        self.stage_and_commit("Add import-lint Python fixtures", "imp.py", "only_drop.py")
        baseline_path, original = self.enroll_language("python")
        base_commit = self.git("rev-parse", "HEAD")

        # Added row in the same formatter commit (extra row or retained dropped row) is refused.
        self.git("switch", "-c", "add-row-with-drop", base_commit)
        self.run_cli(
            FORMAT["main"],
            FORMATTER,
            ("--language", "python", "--mode", "fix", "--scope", "paths", "--paths", "imp.py"),
            0,
            None,
        )
        self.linter("python", "--rekey", text="re-keyed 1 allowances, dropped 1")
        rekeyed = (self.repo / baseline_path).read_text()
        self.put(baseline_path, rekeyed + "F401\t" + ("b" * 64) + "\t1\n")
        bad_added = self.commit("Format imp.py and add extra row", "imp.py", baseline_path)
        self.put(".git-blame-ignore-revs", f"{bad_added}\n")
        self.stage_and_commit("List bad-added", ".git-blame-ignore-revs")
        self.linter("python", expected=1, text="committed baseline grew")

        self.git("switch", "-c", "keep-dropped-row", base_commit)
        self.run_cli(
            FORMAT["main"],
            FORMATTER,
            ("--language", "python", "--mode", "fix", "--scope", "paths", "--paths", "imp.py"),
            0,
            None,
        )
        dropped_rows = [line for line in original.splitlines() if line.startswith("I001\t")]
        self.assertEqual(len(dropped_rows), 2)
        self.put(baseline_path, rekeyed + dropped_rows[0] + "\n")
        bad_kept = self.commit(
            "Format imp.py without dropping resolved row", "imp.py", baseline_path
        )
        self.put(".git-blame-ignore-revs", f"{bad_kept}\n")
        self.stage_and_commit("List bad-kept", ".git-blame-ignore-revs")
        self.linter("python", expected=1, text="committed baseline grew")

        # Hand-edit alongside formatting fails even when findings only shrink.
        self.git("switch", "-c", "hand-edit-drop", base_commit)
        self.put(
            "imp.py",
            "from os import getcwd, sep\n\ndef f():\n    x = 1\n    return getcwd() + sep\n",
        )
        self.put(baseline_path, self.linter_baseline_snapshot("python"))
        bad_hand = self.commit("Hand-edit imp.py", "imp.py", baseline_path)
        self.put(".git-blame-ignore-revs", f"{bad_hand}\n")
        self.stage_and_commit("List bad-hand", ".git-blame-ignore-revs")
        self.linter("python", expected=1, text="committed baseline grew")

        # Clean formatter-only sweeps that drop resolved rows (with or without re-keys) pass,
        # including chained sweeps before .git-blame-ignore-revs is updated at enforcement.
        self.git("switch", "-c", "clean-drops", base_commit)
        self.run_cli(
            FORMAT["main"],
            FORMATTER,
            ("--language", "python", "--mode", "fix", "--scope", "paths", "--paths", "imp.py"),
            0,
            None,
        )
        self.linter("python", "--rekey", text="re-keyed 1 allowances, dropped 1")
        sweep1 = self.commit("Format imp.py", "imp.py", baseline_path)
        self.run_cli(
            FORMAT["main"],
            FORMATTER,
            (
                "--language",
                "python",
                "--mode",
                "fix",
                "--scope",
                "paths",
                "--paths",
                "only_drop.py",
            ),
            0,
            None,
        )
        self.linter(
            "python", "--rekey", "--pending-sweep", sweep1, text="re-keyed 0 allowances, dropped 1"
        )
        sweep2 = self.commit("Format only_drop.py", "only_drop.py", baseline_path)
        self.linter("python", expected=1, text="committed baseline grew")
        self.linter("python", "--pending-sweep", sweep1, expected=2, subprocess_cli=True)
        self.put(".git-blame-ignore-revs", f"{sweep1}\n{sweep2}\n")
        self.stage_and_commit("List both Python sweeps", ".git-blame-ignore-revs")
        self.linter("python", text="0 new, 0 stale")

    def test_rekey_preserves_top_level_namespace_detection(self):
        self.put("mypkg/README.txt", "marker\n")
        self.put(
            "tests/support.py",
            "import os\nimport sys\n\n"
            "sys.path.insert(0, os.getcwd())\n"
            "import aaa  # noqa: E402\n"
            "import mypkg  # noqa: E402\n\n\n"
            "def f():\n    return aaa,mypkg\n",
        )
        self.stage_and_commit(
            "Add namespace-sensitive fixture", "mypkg/README.txt", "tests/support.py"
        )
        baseline_path, _ = self.enroll_language("python")
        self.run_cli(
            FORMAT["main"],
            FORMATTER,
            ("--language", "python", "--mode", "fix", "--scope", "paths", "--paths", "tests"),
            0,
            None,
        )
        self.linter("python", "--rekey", text="re-keyed 0 allowances")
        sweep = self.commit("Format tests", "tests/support.py", baseline_path)
        self.put(".git-blame-ignore-revs", f"{sweep}\n")
        self.stage_and_commit("List namespace-sensitive sweep", ".git-blame-ignore-revs")
        self.linter("python", text="0 new, 0 stale")

    def test_rekey_refuses_new_or_changed_findings_from_added_directory(self):
        # Formatting fixes the top import block while a second import block (or an
        # untouched sibling) only acquires an I001 finding when a new directory
        # makes `mypkg` first-party; same-layout transitions must reject it.
        source = (
            "from os import (\n"
            "  getcwd,\n"
            "  sep,\n"
            ")\n"
            "HERE = getcwd() + sep\n\n"
            "import aaa  # noqa: E402\n"
            "import mypkg  # noqa: E402\n\n"
            "print(aaa, mypkg)\n"
        )
        sibling = "import aaa  # noqa: E402\nimport mypkg  # noqa: E402\n\nprint(aaa, mypkg)\n"
        fix_only = "from os import (\n  getcwd,\n  sep,\n)\nHERE = getcwd() + sep\n"
        self.put("imports.py", source)
        self.put("sibling.py", sibling)
        self.put("fix_only.py", fix_only)
        self.stage_and_commit("Add imports fixtures", "imports.py", "sibling.py", "fix_only.py")
        baseline_path, original = self.enroll_language("python")
        base_commit = self.git("rev-parse", "HEAD")

        # (a) Formatted file + new package directory in the same commit is refused.
        self.git("switch", "-c", "pkg-transfer", base_commit)
        self.run_cli(
            FORMAT["main"],
            FORMATTER,
            ("--language", "python", "--mode", "fix", "--scope", "paths", "--paths", "imports.py"),
            0,
            None,
        )
        self.put("mypkg/README.txt", "First-party package\n")
        self.git("add", "--", "mypkg/README.txt")
        self.linter("python", "--rekey", expected=1, text="I001 findings increased (0 -> 1)")
        self.assertEqual((self.repo / baseline_path).read_text(), original)
        self.put(baseline_path, self.linter_baseline_snapshot("python"))
        bad_sweep = self.commit(
            "Format imports and introduce package", "imports.py", "mypkg/README.txt", baseline_path
        )
        self.put(".git-blame-ignore-revs", f"{bad_sweep}\n")
        self.stage_and_commit("List pkg-transfer sweep", ".git-blame-ignore-revs")
        self.linter("python", expected=1, text="I001 findings increased (0 -> 1)")

        # (b) Untouched already-formatted sibling gaining a finding from the new directory fails.
        self.git("switch", "-c", "pkg-untouched-sibling", base_commit)
        self.run_cli(
            FORMAT["main"],
            FORMATTER,
            (
                "--language",
                "python",
                "--mode",
                "fix",
                "--scope",
                "paths",
                "--paths",
                "fix_only.py",
            ),
            0,
            None,
        )
        self.put("mypkg/README.txt", "First-party package\n")
        self.git("add", "--", "mypkg/README.txt")
        self.linter("python", "--rekey", expected=1, text="sibling.py:1: I001:")
        self.assertEqual((self.repo / baseline_path).read_text(), original)
        self.put(baseline_path, self.linter_baseline_snapshot("python"))
        bad_sibling = self.commit(
            "Format fix_only and introduce package",
            "fix_only.py",
            "mypkg/README.txt",
            baseline_path,
        )
        self.put(".git-blame-ignore-revs", f"{bad_sibling}\n")
        self.stage_and_commit("List pkg-untouched-sibling sweep", ".git-blame-ignore-revs")
        self.linter("python", expected=1, text="committed baseline grew")

        # (c) Genuine formatter-only drop without adding a package directory passes.
        self.git("switch", "-c", "genuine-drop", base_commit)
        self.run_cli(
            FORMAT["main"],
            FORMATTER,
            ("--language", "python", "--mode", "fix", "--scope", "paths", "--paths", "imports.py"),
            0,
            None,
        )
        self.linter("python", "--rekey", text="re-keyed 0 allowances, dropped 1")
        good_sweep = self.commit("Format imports only", "imports.py", baseline_path)
        self.put(".git-blame-ignore-revs", f"{good_sweep}\n")
        self.stage_and_commit("List genuine drop", ".git-blame-ignore-revs")
        self.linter("python", text="0 new, 0 stale")

    def spawned(self, run):
        """The commands `run` started, as lists of words, in the order they began."""
        real = subprocess.run
        commands = []

        def record(command, *args, **kwargs):
            commands.append([os.path.basename(str(command[0])), *map(str, command[1:])])
            return real(command, *args, **kwargs)

        with patch.object(subprocess, "run", record):
            run()
        return commands

    def test_the_baseline_of_every_revision_of_a_history_is_read_in_one_process(self):
        self.put("one.py", "import math\n")
        before_enrollment = self.commit("Add a source before the baseline", "one.py")
        self.enroll()
        revisions = [before_enrollment]
        for number in range(6):
            self.put("one.py", f"import math\n# {number}\n")
            revisions.append(self.commit(f"Change the source {number}", "one.py"))
        oids = None

        def read():
            nonlocal oids
            oids = LINT["committed_baseline_oids"](self.repo, revisions, self.BASELINE)

        commands = self.spawned(read)
        # One read of every baseline directory, and one `git ls-tree` for the revision that has none.
        self.assertEqual(
            [command[:2] for command in commands], [["git", "cat-file"], ["git", "ls-tree"]]
        )
        # Each as the one revision at a time reads it, a revision before the entry included.
        self.assertEqual(
            oids,
            {
                rev: LINT["committed_baseline_oid"](self.repo, rev, self.BASELINE)
                for rev in revisions
            },
        )
        self.assertIsNone(oids[before_enrollment])
        self.assertIsNotNone(oids[revisions[-1]])
        # A directory that names a missing tree is the revision-by-revision read's error.
        tree = self.git("rev-parse", f"{revisions[-1]}:tools/style/baselines")
        (self.repo / ".git/objects" / tree[:2] / tree[2:]).unlink()
        for read_oids in (
            lambda: LINT["committed_baseline_oids"](self.repo, revisions, self.BASELINE),
            lambda: LINT["committed_baseline_oid"](self.repo, revisions[-1], self.BASELINE),
        ):
            with self.assertRaises(ValueError):
                read_oids()

    REKEY_SOURCE = "def f( ):\n    x=1\n    return 0\n"

    def sweep_of_python_sources(self, count):
        """(the commit before, the commit after) a formatting sweep of COUNT sources."""
        paths = [f"module_{number}.py" for number in range(count)]
        for number, path in enumerate(paths):
            self.put(path, self.REKEY_SOURCE + f"value_{number} = {number}\n")
        before = self.commit("Add unformatted sources", *paths)
        self.run_cli(
            FORMAT["main"],
            FORMATTER,
            ("--language", "python", "--mode", "fix", "--scope", "paths", "--paths", *paths),
            0,
            None,
        )
        return before, self.commit("Format the sources", *paths)

    def test_the_python_sources_of_a_sweep_are_formatted_in_one_ruff_run(self):
        before, after = self.sweep_of_python_sources(6)
        results = {}

        def rekey(name):
            results[name] = LINT["rekey_transitions"](
                self.repo, fixture_tools(), "python", before, after
            )

        formatted = lambda commands: [c for c in commands if c[:2] == ["ruff", "format"]]  # noqa: E731
        together = formatted(self.spawned(lambda: rekey("together")))
        # The same sweep, each source formatted on its own as it was.
        scope = LINT["rekey_transitions"].__globals__
        with patch.dict(scope, format_python_together=lambda *arguments: None):
            one_by_one = formatted(self.spawned(lambda: rekey("one by one")))
        self.assertEqual(len(together), 1, together)
        self.assertEqual(len(one_by_one), 6, one_by_one)
        self.assertTrue(results["together"])
        self.assertEqual(results["together"], results["one by one"])

    def test_python_sources_that_cannot_be_formatted_together_are_formatted_one_by_one(self):
        sources = {"a.py": b"value=1\n", "b.py": b"def f( ):\n    return 1\n"}

        def together(sources, scratch_name="scratch"):
            jobs = [(path, "python", None) for path in sources]
            selection = type("Selection", (), {"read": lambda self, path: sources[path]})()
            scratch = self.root / scratch_name
            scratch.mkdir()
            config = self.repo / "ruff.toml"
            return LINT["format_python_together"](
                selection, fixture_tools(), jobs, str(config), scratch
            )

        formatted, originals = together(sources)
        self.assertEqual(formatted, {"a.py": b"value = 1\n", "b.py": b"def f():\n    return 1\n"})
        self.assertEqual(originals, sources)
        # A source Ruff cannot parse, or two paths that one directory entry would hold.
        self.assertIsNone(together({**sources, "broken.py": b"def (:\n"}, "unparsable"))
        self.assertIsNone(together({"Case.py": b"value=1\n", "case.py": b"value=2\n"}, "case"))
        self.assertIsNone(together({"cafe\u0301.py": b"a=1\n", "caf\u00e9.py": b"a=2\n"}, "form"))

    def test_only_a_python_snapshot_makes_the_directories_of_the_tree(self):
        self.put("scripts/deep/one.py", self.REKEY_SOURCE)
        self.put("scripts/deep/one.sh", "#!/bin/sh\nif true;then\n  echo hi\nfi\n")
        before = self.commit(
            "Add unformatted sources", "scripts/deep/one.py", "scripts/deep/one.sh"
        )
        for language, path in (("python", "one.py"), ("shell", "one.sh")):
            self.run_cli(
                FORMAT["main"],
                FORMATTER,
                (
                    "--language",
                    language,
                    "--mode",
                    "fix",
                    "--scope",
                    "paths",
                    "--paths",
                    f"scripts/deep/{path}",
                ),
                0,
                None,
            )
        after = self.commit("Format the sources", "scripts/deep/one.py", "scripts/deep/one.sh")
        scope = LINT["rekey_transitions"].__globals__
        write_snapshot = scope["write_snapshot"]
        for language, expected in (
            ("python", ["scripts", "scripts/deep", "tools", "tools/style"]),
            ("shell", []),
        ):
            written = []

            def record(work_root, config_name, config_data, directories, blobs, written=written):
                written.append(sorted(directories))
                return write_snapshot(work_root, config_name, config_data, directories, blobs)

            with self.subTest(language=language), patch.dict(scope, write_snapshot=record):
                LINT["rekey_transitions"](self.repo, fixture_tools(), language, before, after)
                self.assertTrue(written)
                self.assertEqual(written, [expected] * len(written))

    def kept_results(self):
        return sorted((self.repo / ".build/style-cache").glob("rekey-python-*.json"))

    def sweep_transitions_of(self, before, after, tools=None):
        return LINT["sweep_transitions"](
            self.repo, tools or fixture_tools(), "python", before, after
        )

    def test_a_sweep_that_was_linted_once_is_not_linted_again(self):
        before, after = self.sweep_of_python_sources(3)
        (self.repo / ".build").mkdir()
        results = []
        first = self.spawned(lambda: results.append(self.sweep_transitions_of(before, after)))
        self.assertTrue([command for command in first if command[0] == "ruff"])
        self.assertEqual(len(self.kept_results()), 1)
        second = self.spawned(lambda: results.append(self.sweep_transitions_of(before, after)))
        self.assertEqual(second, [])
        direct = LINT["rekey_transitions"](self.repo, fixture_tools(), "python", before, after)
        self.assertTrue(direct)
        # The same transitions in the same order, which the allowances they carry depend on.
        for result in (*results, direct):
            self.assertEqual(
                [[list(old.items()), list(new.items())] for old, new in result],
                [[list(old.items()), list(new.items())] for old, new in direct],
            )

    def test_a_kept_result_is_used_only_for_the_tools_and_code_that_made_it(self):
        before, after = self.sweep_of_python_sources(3)
        (self.repo / ".build").mkdir()
        linted = lambda commands: [c for c in commands if c[0] == "ruff"]  # noqa: E731

        def again(tools=None):
            return linted(self.spawned(lambda: self.sweep_transitions_of(before, after, tools)))

        self.assertTrue(again())
        self.assertEqual(again(), [])
        # Tools of another receipt: the same executables, as another prefix holds them.
        tools = fixture_tools()
        other = self.root / "other-tools"
        (other / "bin").mkdir(parents=True)
        for tool in tools.iterdir():
            (other / "bin" / tool.name).symlink_to(tool)
        receipt = (tools.parent / "receipt.env").read_text()
        (other / "receipt.env").write_text(receipt + "TOOL_RUFF_VERSION='another'\n")
        self.assertTrue(again(other / "bin"))
        self.assertTrue(again())
        self.assertEqual(again(), [])
        # Other code.
        scope = LINT["sweep_transitions"].__globals__
        with patch.dict(scope, code_identity=lambda: "another", CODE_AT_START="another"):
            self.assertTrue(again())
        self.assertTrue(again())
        self.assertEqual(again(), [])

    CHECKER_FILES = (
        "scripts/check-lint.py",
        "scripts/check-formatting.py",
        "tools/style/sync-excludes.py",
    )

    def loaded_checker(self):
        """The linter as a process loads it from a copy of the files its identity reads, and
        the copy: a save is a write to the copy."""
        copy = self.root / "checker"
        shutil.rmtree(copy, ignore_errors=True)
        for name in self.CHECKER_FILES:
            (copy / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / name, copy / name)
        return runpy.run_path(str(copy / "scripts/check-lint.py")), copy

    @staticmethod
    def saved(path):
        path.write_text(path.read_text() + "\n# saved\n")

    def swept_by(self, lint, before, after):
        """(the ruff commands, the transitions) of a sweep by a linter loaded from a copy."""
        result = []
        commands = self.spawned(
            lambda: result.append(
                lint["sweep_transitions"](self.repo, fixture_tools(), "python", before, after)
            )
        )
        return [c for c in commands if c[0] == "ruff"], result[0]

    def test_a_checker_saved_after_it_loaded_neither_reads_nor_writes_a_kept_result(self):
        before, after = self.sweep_of_python_sources(3)
        (self.repo / ".build").mkdir()
        direct = LINT["rekey_transitions"](self.repo, fixture_tools(), "python", before, after)

        def items(transitions):
            return [[list(old.items()), list(new.items())] for old, new in transitions]

        for name in self.CHECKER_FILES:
            with self.subTest(name):
                shutil.rmtree(self.repo / ".build/style-cache", ignore_errors=True)
                # A save between loading the linter and its first sweep.
                lint, copy = self.loaded_checker()
                self.saved(copy / name)
                self.assertTrue(self.swept_by(lint, before, after)[0])
                self.assertEqual(self.kept_results(), [])
                lint, copy = self.loaded_checker()
                self.assertTrue(self.swept_by(lint, before, after)[0])
                self.assertEqual(len(self.kept_results()), 1)
                self.assertEqual(self.swept_by(lint, before, after)[0], [])
                # A save that leaves the file as it was changes nothing.
                (copy / name).write_bytes((copy / name).read_bytes())
                self.assertEqual(self.swept_by(lint, before, after)[0], [])
                kept = self.kept_results()[0].read_bytes()
                # A save that changes it, after the linter loaded: the second sweep does not read
                # the result the first kept, writes none of its own, and answers as the code it
                # runs does.
                self.saved(copy / name)
                commands, transitions = self.swept_by(lint, before, after)
                self.assertTrue(commands)
                self.assertEqual(items(transitions), items(direct))
                self.assertEqual(self.kept_results()[0].read_bytes(), kept)
                shutil.rmtree(self.repo / ".build/style-cache")
                self.assertTrue(self.swept_by(lint, before, after)[0])
                self.assertEqual(self.kept_results(), [])
                # The result of a process that loaded the saved file is not read by the one that
                # did not, and is not replaced by it.
                fresh = runpy.run_path(str(copy / "scripts/check-lint.py"))
                self.assertTrue(self.swept_by(fresh, before, after)[0])
                made = self.kept_results()[0].read_bytes()
                self.assertTrue(self.swept_by(lint, before, after)[0])
                self.assertEqual(self.kept_results()[0].read_bytes(), made)
                self.assertEqual(self.swept_by(fresh, before, after)[0], [])

    def test_a_checker_saved_during_a_sweep_keeps_no_result_of_it(self):
        before, after = self.sweep_of_python_sources(3)
        (self.repo / ".build").mkdir()
        for name in self.CHECKER_FILES:
            with self.subTest(name):
                lint, copy = self.loaded_checker()
                scope = lint["sweep_transitions"].__globals__
                rekey = scope["rekey_transitions"]

                def saving(*arguments, rekey=rekey, name=name, copy=copy):
                    transitions = rekey(*arguments)
                    self.saved(copy / name)
                    return transitions

                with patch.dict(scope, rekey_transitions=saving):
                    commands, transitions = self.swept_by(lint, before, after)
                self.assertTrue(commands)
                self.assertTrue(transitions)
                self.assertEqual(self.kept_results(), [])

    def test_a_checker_file_that_is_gone_keeps_and_reads_no_result(self):
        before, after = self.sweep_of_python_sources(3)
        (self.repo / ".build").mkdir()
        lint, copy = self.loaded_checker()
        self.assertTrue(self.swept_by(lint, before, after)[0])
        self.assertEqual(self.swept_by(lint, before, after)[0], [])
        (copy / "tools/style/sync-excludes.py").unlink()
        commands, transitions = self.swept_by(lint, before, after)
        self.assertTrue(commands)
        self.assertTrue(transitions)

    def test_a_kept_result_that_cannot_be_read_is_made_again(self):
        before, after = self.sweep_of_python_sources(3)
        (self.repo / ".build").mkdir()
        expected = self.sweep_transitions_of(before, after)
        (entry,) = self.kept_results()
        for damage in (
            "not json",
            "[]",
            json.dumps({"key": "x"}),
            '{"key": null, "transitions": 1}',
        ):
            entry.write_text(damage)
            with self.subTest(damage=damage):
                self.assertEqual(self.sweep_transitions_of(before, after), expected)
                self.assertEqual(json.loads(entry.read_text())["transitions"][0][0][0][0], "F841")
        # A key that holds with transitions of another shape is not trusted either.
        kept = json.loads(entry.read_text())
        kept["transitions"] = [[[["F841", "00", 0]], []]]
        entry.write_text(json.dumps(kept))
        self.assertEqual(self.sweep_transitions_of(before, after), expected)

    def test_a_tree_without_a_build_directory_keeps_no_result(self):
        before, after = self.sweep_of_python_sources(2)
        result = self.sweep_transitions_of(before, after)
        self.assertEqual(
            result, LINT["rekey_transitions"](self.repo, fixture_tools(), "python", before, after)
        )
        self.assertFalse((self.repo / ".build").exists())


class BranchCases(RepoCase):
    def test_diverged_overlapping_history_keeps_both_refs_and_scope(self):
        self.put("sweep/overlap.py", "value = 0\n")
        self.put("sweep/upstream.py", "value=0\n")
        self.put("elsewhere/edit.py", "value = 0\n")
        base = self.commit(
            "Add initial sources", "sweep/overlap.py", "sweep/upstream.py", "elsewhere/edit.py"
        )
        self.git("switch", "-c", "topic")
        self.put("sweep/overlap.py", "value=7\n")
        self.commit("Topic edits overlap", "sweep/overlap.py")
        self.put("elsewhere/edit.py", "value=8\n")
        topic = self.commit("Topic edits elsewhere", "elsewhere/edit.py")
        self.git("switch", "main")
        self.put("sweep/overlap.py", "value = 2\n")
        self.commit("Main edits overlap", "sweep/overlap.py")
        self.put("sweep/upstream.py", "value = 0\n")
        main = self.commit("Main sweeps its sources", "sweep/upstream.py")
        self.git("switch", "topic")
        self.run_command(ROOT / "scripts/reformat-branch.sh", "main", "python", "sweep")
        self.assertEqual(self.git("rev-parse", "HEAD"), topic)
        self.assertEqual(self.git("rev-parse", "main"), main)
        self.assertEqual(self.git("merge-base", "main", "topic"), base)
        self.assertEqual(self.git("diff", "--name-only"), "sweep/overlap.py")
        self.assertEqual((self.repo / "sweep/overlap.py").read_text(), "value = 7\n")


class WorkflowCases(unittest.TestCase):
    def test_style_workflow_and_unit_are_isolated(self):
        pattern = (
            "^style-(format-(cpp|swift|python|cmake|shell)|"
            "lint-(swift|python|shell|markdown)|runner-formatting-fixtures-shard[1-3]|"
            "runner-lint(-rekey|-sweep)?-fixtures|reformat-branch-fixture|workflow-isolation)$"
        )
        style = subprocess.check_output(
            [
                "ctest",
                "--test-dir",
                BUILD,
                "-N",
                "--no-tests=error",
                "-R",
                pattern,
                "--show-only=json-v1",
            ],
            cwd=ROOT,
            timeout=10,
        )
        self.assertEqual(len(json.loads(style)["tests"]), 17)
        presets = json.loads((ROOT / "CMakePresets.json").read_text())
        style_configures = [
            p["name"]
            for p in presets["configurePresets"]
            if p.get("cacheVariables", {}).get("UML_BUILD_STYLE_TESTS")
        ]
        self.assertEqual(style_configures, ["macos-style"])
        unit = BUILD.with_name("macos-unit")
        if (unit / "CTestTestfile.cmake").is_file():
            listed = subprocess.check_output(
                ["ctest", "--test-dir", unit, "-N", "--no-tests=error", "--show-only=json-v1"],
                cwd=ROOT,
                timeout=10,
            )
            self.assertFalse(
                any(test["name"].startswith("style-") for test in json.loads(listed)["tests"])
            )

    # The unit build registers no style test, so the shard coverage test there
    # never sees these shards.
    def test_the_formatting_shards_run_every_formatting_case_once(self):
        sys.path.insert(0, str(ROOT / "tests/tooling/cmake"))
        import test_tooling_shard_coverage as coverage

        tests = coverage.registered_tests("ctest", BUILD)
        self.assertEqual(coverage.check_shard_groups(tests), [])
        self.assertEqual(sum("--shard" in test.get("command", []) for test in tests), 3)


# The lint cases run as three registered tests. Each case builds repositories of
# its own and starts hundreds of processes, and together they need more than one
# test's time on a busy host. A case that neither set names runs in
# runner-lint-fixtures.
LINT_REKEY_CASES = {
    "test_rekey_preserves_top_level_namespace_detection",
    "test_rekey_refuses_added_moved_rule_file_description_or_extra_rows",
    "test_rekey_refuses_mixed_edit_and_hand_edit_in_listed_commit",
    "test_rekey_refuses_new_or_changed_findings_from_added_directory",
    "test_rekey_skips_unpaired_sources_with_missing_objects",
    "test_rekey_survives_merge_with_independent_shrink",
}
LINT_SWEEP_CASES = {
    "test_rekey_accepts_formatter_dropped_rows_and_refuses_added_rows",
    "test_rekey_passes_across_languages_and_blocks_later_additions",
}
LINT_BATCH_CASES = {
    "test_the_baseline_of_every_revision_of_a_history_is_read_in_one_process",
    "test_the_python_sources_of_a_sweep_are_formatted_in_one_ruff_run",
    "test_python_sources_that_cannot_be_formatted_together_are_formatted_one_by_one",
    "test_only_a_python_snapshot_makes_the_directories_of_the_tree",
    "test_a_sweep_that_was_linted_once_is_not_linted_again",
    "test_a_kept_result_is_used_only_for_the_tools_and_code_that_made_it",
    "test_a_checker_saved_after_it_loaded_neither_reads_nor_writes_a_kept_result",
    "test_a_checker_saved_during_a_sweep_keeps_no_result_of_it",
    "test_a_checker_file_that_is_gone_keeps_and_reads_no_result",
    "test_a_kept_result_that_cannot_be_read_is_made_again",
    "test_a_tree_without_a_build_directory_keeps_no_result",
}


def lint_cases(group):
    names = unittest.defaultTestLoader.getTestCaseNames(LintCases)
    listed = {
        "runner-lint-rekey-fixtures": LINT_REKEY_CASES,
        "runner-lint-sweep-fixtures": LINT_SWEEP_CASES,
        "runner-lint-batch-fixtures": LINT_BATCH_CASES,
    }
    unknown = (LINT_REKEY_CASES | LINT_SWEEP_CASES | LINT_BATCH_CASES) - set(names)
    if unknown:
        raise ValueError(f"no such lint case: {sorted(unknown)}")
    if group in listed:
        return [LintCases(name) for name in names if name in listed[group]]
    return [LintCases(name) for name in names if not any(name in s for s in listed.values())]


if __name__ == "__main__":
    group, build_dir = sys.argv[1:]
    BUILD = Path(build_dir).resolve()
    groups = {
        "reformat-branch-fixture": (BranchCases,),
        "workflow-isolation": (WorkflowCases,),
    }
    if group.startswith("runner-lint-"):
        suite = unittest.TestSuite(lint_cases(group))
    else:
        suite = unittest.TestSuite(
            unittest.defaultTestLoader.loadTestsFromTestCase(case) for case in groups[group]
        )
    sys.exit(not unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful())
