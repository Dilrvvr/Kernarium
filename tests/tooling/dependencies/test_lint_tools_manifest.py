#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline tests for lint-tools archive manifests and prefix verification."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import csv
import hashlib
import io
import os
from pathlib import Path
import shutil
import shlex
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile


REPO_ROOT = Path(__file__).resolve().parents[3]
PREPARE_SCRIPT = REPO_ROOT / "dependencies/prepare.sh"
BUILD_SCRIPT = REPO_ROOT / "dependencies/build-lint-tools.sh"
VERIFY_CMAKE = REPO_ROOT / "dependencies/cmake/VerifyLintToolsPrefix.cmake"
LINT_MANIFEST = REPO_ROOT / "dependencies/lint-tools/archives.tsv"
LLVM_MANIFEST = REPO_ROOT / "dependencies/llvm/archives.tsv"


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def parse_manifest_rows(path: Path) -> list[tuple[str, str, str]]:
    with path.open(encoding="utf-8") as stream:
        rows = list(
            csv.reader(
                (line for line in stream if line.strip() and not line.startswith("#")),
                delimiter="\t",
            )
        )
    assert rows and rows[0] == ["name", "url", "sha256"]
    return [(row[0], row[1], row[2]) for row in rows[1:]]


def run_command(args: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
    if "input" not in kwargs:
        kwargs["stdin"] = subprocess.DEVNULL
    return subprocess.run(
        args,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=30,
        check=False,
        **kwargs,
    )


class ManifestTests(unittest.TestCase):
    def test_tracked_manifests_validate(self) -> None:
        for manifest in (LINT_MANIFEST, LLVM_MANIFEST):
            result = run_command(
                [
                    str(PREPARE_SCRIPT),
                    "--validate-manifest-only",
                    "--archive-manifest",
                    str(manifest),
                ]
            )
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_invalid_manifest_fixtures_fail(self) -> None:
        valid_rows = parse_manifest_rows(LINT_MANIFEST)
        valid_name, valid_url, valid_sha = valid_rows[0]
        cases = (
            ("bad-header", f"wrong\turl\tsha256\n{valid_name}\t{valid_url}\t{valid_sha}\n"),
            ("short-row", f"name\turl\tsha256\n{valid_name}\t{valid_url}\n"),
            (
                "http-url",
                f"name\turl\tsha256\n{valid_name}\thttp://example.invalid/{valid_name}\t{valid_sha}\n",
            ),
            (
                "url-credentials",
                f"name\turl\tsha256\n{valid_name}\thttps://user:pw@example.invalid/{valid_name}\t{valid_sha}\n",
            ),
            (
                "bad-sha256",
                f"name\turl\tsha256\n{valid_name}\t{valid_url}\tnot-a-sha256\n",
            ),
            (
                "duplicate-name",
                "name\turl\tsha256\n"
                f"{valid_name}\t{valid_url}\t{valid_sha}\n"
                f"{valid_name}\t{valid_url}\t{valid_sha}\n",
            ),
            (
                "unsafe-name",
                f"name\turl\tsha256\n../{valid_name}\t{valid_url}\t{valid_sha}\n",
            ),
        )
        with tempfile.TemporaryDirectory(prefix="uml-lint-manifest.") as tmp:
            tmp_dir = Path(tmp)
            for label, content in cases:
                manifest = tmp_dir / f"{label}.tsv"
                manifest.write_text(content, encoding="utf-8")
                result = run_command(
                    [
                        str(PREPARE_SCRIPT),
                        "--validate-manifest-only",
                        "--archive-manifest",
                        str(manifest),
                    ]
                )
                self.assertNotEqual(result.returncode, 0, f"{label} unexpectedly passed validation")

    def test_verify_empty_cache_fails_offline(self) -> None:
        with tempfile.TemporaryDirectory(prefix="uml-lint-empty-cache.") as tmp:
            cache_root = Path(tmp) / "cache"
            cache_root.mkdir()
            result = run_command(
                [
                    str(PREPARE_SCRIPT),
                    "--verify",
                    "--cache",
                    str(cache_root),
                    "--archive-manifest",
                    str(LINT_MANIFEST),
                ]
            )
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse((cache_root / "archives").exists())

            (cache_root / "archives").mkdir()
            result2 = run_command(
                [
                    str(PREPARE_SCRIPT),
                    "--verify",
                    "--cache",
                    str(cache_root),
                    "--archive-manifest",
                    str(LINT_MANIFEST),
                ]
            )
            self.assertNotEqual(result2.returncode, 0)


# Fixture versions and archives exercise the actual prepare, build and verify paths.
RELEASES = {
    "ruff": ("ruff-1.2.3-aarch64-apple-darwin.tar.gz", "ruff 1.2.3"),
    "gersemi": ("gersemi-1.2.3-macos-arm", "gersemi 1.2.3 (frozen)"),
    "shfmt": ("shfmt-v1.2.3-darwin-arm64", "v1.2.3"),
    "shellcheck": ("shellcheck-v1.2.3.darwin.aarch64.tar.xz", "version: 1.2.3"),
    "swiftlint": ("swiftlint-1.2.3-macos.zip", "1.2.3"),
    "rumdl": ("rumdl-v1.2.3-aarch64-apple-darwin.tar.gz", "rumdl 1.2.3"),
}
LLVM_TOP = "llvm-project-1.2.3.src"
VERSIONS = {
    "clang-format": "clang-format version 1.2.3",
    **{tool: info[1] for tool, info in RELEASES.items()},
}


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def tar_member(archive: tarfile.TarFile, name: str, data: bytes, mode: int = 0o644) -> None:
    member = tarfile.TarInfo(name)
    member.size = len(data)
    member.mode = mode
    archive.addfile(member, io.BytesIO(data))


class LintFixture:
    def __init__(
        self,
        root: Path,
        stub: Path,
        *,
        payloads: dict[str, Path] | None = None,
        archive_fault: str = "",
    ) -> None:
        self.root = root
        self.prefix = root / "prefix"
        self.cache = root / "cache"
        self.work = root / "work"
        self.archives = self.cache / "archives"
        self.archives.mkdir(parents=True)
        self.deps = root / "dependencies"
        for script in (
            BUILD_SCRIPT,
            VERIFY_CMAKE,
            PREPARE_SCRIPT,
            BUILD_SCRIPT.with_name("build-common.sh"),
            BUILD_SCRIPT.with_name("series-field.sh"),
            BUILD_SCRIPT.with_name("publish-prefix.py"),
        ):
            target = root / script.relative_to(REPO_ROOT)
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(script, target)
        self.shell = root / BUILD_SCRIPT.relative_to(REPO_ROOT)
        self.cmake_script = root / VERIFY_CMAKE.relative_to(REPO_ROOT)
        self.lint_manifest = root / LINT_MANIFEST.relative_to(REPO_ROOT)
        self.llvm_manifest = root / LLVM_MANIFEST.relative_to(REPO_ROOT)
        self.lint_manifest.parent.mkdir()
        self.llvm_manifest.parent.mkdir()
        self.payloads = {tool: stub for tool in VERSIONS}
        self.payloads.update(payloads or {})
        self.cached: dict[str, Path] = {}
        pins = []
        rows = ["name\turl\tsha256"]
        for tool, (name, _) in RELEASES.items():
            data = self.payloads[tool].read_bytes()
            archive = root / name
            if name.endswith(".zip"):
                with zipfile.ZipFile(archive, "w") as output:
                    member = zipfile.ZipInfo("swiftlint")
                    member.create_system = 3
                    member.external_attr = 0o100755 << 16
                    output.writestr(member, data)
            elif ".tar." in name:
                mode = "w:xz" if name.endswith(".xz") else "w:gz"
                member_name = {
                    "ruff": "ruff-aarch64-apple-darwin/ruff",
                    "shellcheck": "shellcheck-v1.2.3/shellcheck",
                    "rumdl": "rumdl",
                }[tool]
                with tarfile.open(archive, mode) as output:
                    if tool == "rumdl" and archive_fault == "linked":
                        member = tarfile.TarInfo("rumdl")
                        member.type = tarfile.SYMTYPE
                        member.linkname = "other"
                        output.addfile(member)
                        tar_member(output, "other", data)
                    else:
                        tar_member(output, member_name, data)
                    if tool == "rumdl" and archive_fault == "duplicate":
                        tar_member(output, "nested/rumdl", data)
                    if tool == "rumdl" and archive_fault == "unsafe":
                        tar_member(output, "../other", b"unrelated")
            else:
                archive.write_bytes(data)
            row, archive_sha = self.cache_archive(tool, archive)
            rows.append(row)
            if archive_sha != digest(data):
                pins.append(f"# payload-sha256 {archive_sha} {digest(data)}")

        # A tiny LLVM-shaped archive lets CMake observe the real configured search
        # scope and gives Ninja a clang-format target without compiling LLVM.
        llvm = root / f"{LLVM_TOP}.tar.xz"
        fake_package = root / "outside"
        fake_package.mkdir()
        (fake_package / "OutsideConfig.cmake").write_text(
            'message(FATAL_ERROR "picked ambient package")\n', encoding="utf-8"
        )
        expected_python = subprocess.check_output(
            ["/usr/bin/xcrun", "--sdk", "macosx", "--find", "python3"],
            timeout=10,
            text=True,
        ).strip()
        cmake_lists = f"""
cmake_minimum_required(VERSION 3.27)
project(FakeLLVM LANGUAGES NONE)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
if(NOT Python3_EXECUTABLE STREQUAL "{expected_python}")
    message(FATAL_ERROR "wrong LLVM Python: ${{Python3_EXECUTABLE}}")
endif()
list(PREPEND CMAKE_SYSTEM_PREFIX_PATH "{fake_package}")
find_package(Outside CONFIG QUIET)
find_package(PkgConfig QUIET)
find_package(LibXml2 QUIET)
if(PkgConfig_FOUND OR LibXml2_FOUND)
    message(FATAL_ERROR "found an unwanted LLVM dependency")
endif()
file(MAKE_DIRECTORY "${{CMAKE_BINARY_DIR}}/bin")
add_custom_target(clang-format COMMAND "${{CMAKE_COMMAND}}" -E copy
    "${{CMAKE_CURRENT_SOURCE_DIR}}/stub" "${{CMAKE_BINARY_DIR}}/bin/clang-format")
"""
        with tarfile.open(llvm, "w:xz") as output:
            for subtree in ("llvm", "cmake", "third-party", "clang"):
                directory = tarfile.TarInfo(f"{LLVM_TOP}/{subtree}")
                directory.type = tarfile.DIRTYPE
                directory.mode = 0o755
                output.addfile(directory)
            tar_member(output, f"{LLVM_TOP}/llvm/CMakeLists.txt", cmake_lists.encode())
            tar_member(
                output,
                f"{LLVM_TOP}/llvm/stub",
                self.payloads["clang-format"].read_bytes(),
                mode=0o755,
            )
        llvm_row, llvm_sha = self.cache_archive("clang-format", llvm)
        self.llvm_manifest.write_text(f"{rows[0]}\n{llvm_row}\n", encoding="utf-8")
        pins.append(f"# payload-sha256 {llvm_sha} {sha256_file(self.payloads['clang-format'])}")
        self.lint_manifest.write_text("\n".join(rows + pins) + "\n", encoding="utf-8")

    def cache_archive(self, tool: str, archive: Path) -> tuple[str, str]:
        name = archive.name
        sha = sha256_file(archive)
        dest = self.archives / f"{sha}-{name}"
        archive.rename(dest)
        self.cached[tool] = dest
        return f"{name}\thttps://example.invalid/{name}\t{sha}", sha

    def make_prefix(self) -> Path:
        bin_dir = self.prefix / "bin"
        bin_dir.mkdir(parents=True)
        lines = [
            "LINT_TOOLS_RECEIPT_SCHEMA=1",
            f"LINT_TOOLS_MANIFEST_SHA256={sha256_file(self.lint_manifest)}",
            f"LLVM_MANIFEST_SHA256={sha256_file(self.llvm_manifest)}",
        ]
        for tool, version in VERSIONS.items():
            shutil.copyfile(self.payloads[tool], bin_dir / tool)
            (bin_dir / tool).chmod(0o755)
            key = tool.upper().replace("-", "_")
            lines.append(f"TOOL_{key}_SHA256={sha256_file(self.payloads[tool])}")
            lines.append(f"TOOL_{key}_VERSION='{version}'")
        (self.prefix / "receipt.env").write_text("\n".join(lines) + "\n", encoding="utf-8")
        return self.prefix

    def build(self, *extra: str, **kwargs: object) -> subprocess.CompletedProcess[str]:
        return run_command(
            [
                str(self.shell),
                "--prefix",
                str(self.prefix),
                "--cache",
                str(self.cache),
                "--work-root",
                str(self.work),
                *extra,
            ],
            **kwargs,
        )


class LintFixtureTests(unittest.TestCase):
    cmake_bin = "cmake"

    @classmethod
    def setUpClass(cls) -> None:
        temp = tempfile.TemporaryDirectory(prefix="uml-lint-stubs.")
        cls.addClassCleanup(temp.cleanup)
        root = Path(temp.name)
        code = root / "stub.cpp"
        output_cases = "\n".join(
            f'    if (std::strcmp(tool, "{tool}") == 0) std::puts("{line}" EXTRA);'
            for tool, line in VERSIONS.items()
        )
        code.write_text(
            f"""#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

int main(int argc, char **argv) {{
    if (const char *marker = std::getenv("LINT_FIXTURE_MARKER")) {{
        if (auto *file = std::fopen(marker, "w")) std::fclose(file);
        return 3;
    }}
#ifdef SUBSTITUTE
    if (argc == 23) return 88;
#endif
    const char *tool = std::strrchr(argv[0], '/');
    tool = tool ? tool + 1 : argv[0];
    bool swiftlint = std::strcmp(tool, "swiftlint") == 0;
    if (argc != 2 || std::strcmp(argv[1], swiftlint ? "version" : "--version")) return 2;
    char cwd[16];
    const char *home = std::getenv("HOME");
    const char *xdg = std::getenv("XDG_CONFIG_HOME");
    if (!getcwd(cwd, sizeof(cwd)) || std::strcmp(cwd, "/") ||
        !home || !xdg || std::strcmp(home, xdg) || std::getchar() != EOF ||
        std::getenv("SHELLCHECK_OPTS")) return 4;
{output_cases}
    return 0;
}}
""",
            encoding="utf-8",
        )
        cls.stubs = {}
        for name, arch, extra in (
            ("valid", "arm64", ""),
            ("substitute", "arm64", ""),
            ("long", "arm64", "0"),
            ("x86", "x86_64", ""),
        ):
            stub = root / name
            flags = '-DEXTRA="' + extra + '"'
            defines = [flags, "-DSUBSTITUTE"] if name == "substitute" else [flags]
            result = run_command(
                [
                    "/usr/bin/xcrun",
                    "--sdk",
                    "macosx",
                    "clang++",
                    "-arch",
                    arch,
                    *defines,
                    str(code),
                    "-o",
                    str(stub),
                ]
            )
            if result.returncode != 0:
                raise RuntimeError(result.stderr)
            cls.stubs[name] = stub

    def fixture(self, **kwargs: object) -> LintFixture:
        temp = tempfile.TemporaryDirectory(prefix="uml-lint-fixture.")
        self.addCleanup(temp.cleanup)
        return LintFixture(Path(temp.name).resolve(), self.stubs["valid"], **kwargs)

    def verify_both(
        self, fixture: LintFixture, prefix: Path, error: str = "", **kwargs: object
    ) -> None:
        for command in (
            [str(fixture.shell), "--verify-only", "--prefix", str(prefix)],
            [
                self.cmake_bin,
                f"-DPREFIX={prefix}",
                f"-DMANIFEST={fixture.lint_manifest}",
                f"-DLLVM_MANIFEST={fixture.llvm_manifest}",
                "-P",
                str(fixture.cmake_script),
            ],
        ):
            with self.subTest(entry=command[0], error=error):
                result = run_command(command, **kwargs)
                if error:
                    self.assertNotEqual(result.returncode, 0, result.stdout)
                    self.assertIn(error, " ".join(result.stderr.split()))
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)


class PrefixVerifierTests(LintFixtureTests):
    def test_valid_prefix_passes_without_execution(self) -> None:
        fixture = self.fixture()
        prefix = fixture.make_prefix()
        marker = fixture.root / "executed"
        self.verify_both(fixture, prefix, env={**os.environ, "LINT_FIXTURE_MARKER": str(marker)})
        self.assertFalse(marker.exists())

    def test_cmake_refuses_alternate_manifest(self) -> None:
        fixture = self.fixture()
        prefix = fixture.make_prefix()
        alternate = fixture.root / "alternate.tsv"
        shutil.copyfile(fixture.lint_manifest, alternate)
        result = run_command(
            [
                self.cmake_bin,
                f"-DPREFIX={prefix}",
                f"-DMANIFEST={alternate}",
                "-P",
                str(fixture.cmake_script),
            ]
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("MANIFEST must refer to the tracked manifest", result.stderr)

    def test_substitute_with_self_consistent_receipt_is_not_executed(self) -> None:
        for tool in ("clang-format", "gersemi", "ruff"):
            with self.subTest(tool=tool):
                fixture = self.fixture()
                prefix = fixture.make_prefix()
                shutil.copyfile(self.stubs["substitute"], prefix / "bin" / tool)
                receipt = prefix / "receipt.env"
                key = tool.upper().replace("-", "_")
                before = f"TOOL_{key}_SHA256={sha256_file(self.stubs['valid'])}"
                after = f"TOOL_{key}_SHA256={sha256_file(self.stubs['substitute'])}"
                receipt.write_text(receipt.read_text().replace(before, after))
                marker = fixture.root / "executed"
                self.verify_both(
                    fixture,
                    prefix,
                    "SHA-256 mismatch against tracked payload pin",
                    env={**os.environ, "LINT_FIXTURE_MARKER": str(marker)},
                )
                self.assertFalse(marker.exists())

    def test_missing_altered_and_linked_members(self) -> None:
        for kind in ("missing", "altered", "symlink", "hardlink", "receipt"):
            with self.subTest(kind=kind):
                fixture = self.fixture()
                prefix = fixture.make_prefix()
                target = prefix / "bin/ruff"
                if kind == "altered":
                    with target.open("ab") as stream:
                        stream.write(b"changed")
                    error = "SHA-256 mismatch"
                else:
                    if kind == "receipt":
                        target = prefix / "receipt.env"
                    original = fixture.root / "original"
                    target.rename(original)
                    if kind in ("symlink", "receipt"):
                        target.symlink_to(original)
                    elif kind == "hardlink":
                        os.link(original, target)
                    error = "missing, linked, or invalid file"
                self.verify_both(fixture, prefix, error)

    def test_linked_prefix_and_bin_are_refused(self) -> None:
        fixture = self.fixture()
        prefix = fixture.make_prefix()
        link = fixture.root / "link"
        link.symlink_to(prefix)
        self.verify_both(fixture, link, "missing, linked, or invalid directory")
        bin_dir = prefix / "bin"
        moved = fixture.root / "moved"
        bin_dir.rename(moved)
        bin_dir.symlink_to(moved)
        self.verify_both(fixture, prefix, "missing, linked, or invalid directory")

    def test_extra_bin_members_are_refused(self) -> None:
        fixture = self.fixture()
        prefix = fixture.make_prefix()
        for extra in ("rogue", ".hidden", "ruff gersemi"):
            with self.subTest(extra=extra):
                member = prefix / "bin" / extra
                member.symlink_to("missing")
                self.verify_both(fixture, prefix, "unexpected prefix member")
                member.unlink()

    def test_inventory_requires_read_access(self) -> None:
        fixture = self.fixture()
        prefix = fixture.make_prefix()
        for directory in (prefix, prefix / "bin"):
            with self.subTest(directory=directory.name):
                extra = directory / "rogue"
                shutil.copy2(self.stubs["valid"], extra)
                self.verify_both(fixture, prefix, "unexpected prefix member")
                directory.chmod(0o111)
                try:
                    self.verify_both(fixture, prefix, "could not enumerate prefix directory")
                finally:
                    directory.chmod(0o755)
                    extra.unlink()

    def test_candidate_path_cannot_supply_verifier_helpers(self) -> None:
        fixture = self.fixture()
        prefix = fixture.make_prefix()
        bin_dir = prefix / "bin"
        marker = fixture.root / "helper-executed"
        for helper in ("dirname", "uname"):
            planted = bin_dir / helper
            planted.write_text(
                f'#!/bin/sh\nprintf "%s\\n" {helper} >>"$LINT_FIXTURE_MARKER"\n'
                f'exec /usr/bin/{helper} "$@"\n',
                encoding="utf-8",
            )
            planted.chmod(0o755)
        self.verify_both(
            fixture,
            prefix,
            "unexpected prefix member",
            env={
                **os.environ,
                "PATH": f"{bin_dir}:{os.environ['PATH']}",
                "LINT_FIXTURE_MARKER": str(marker),
            },
        )
        self.assertFalse(marker.exists())

    def test_wrong_architecture_and_mode_are_refused(self) -> None:
        fixture = self.fixture(payloads={"rumdl": self.stubs["x86"]})
        prefix = fixture.make_prefix()
        self.verify_both(fixture, prefix, "does not include arm64 architecture")
        fixture = self.fixture()
        prefix = fixture.make_prefix()
        (prefix / "bin/rumdl").chmod(0o644)
        self.verify_both(fixture, prefix, "tool is not executable")

    def test_version_and_manifest_receipt_fields_are_bound(self) -> None:
        fixture = self.fixture()
        prefix = fixture.make_prefix()
        receipt = prefix / "receipt.env"
        original = receipt.read_text()
        for old, new in (
            (VERSIONS["swiftlint"], "swiftlint unpinned"),
            (sha256_file(fixture.lint_manifest), "0" * 64),
            (sha256_file(fixture.llvm_manifest), "0" * 64),
        ):
            receipt.write_text(original.replace(old, new))
            self.verify_both(fixture, prefix, "receipt differs from tracked")

    def test_absent_verify_and_existing_output_are_refused(self) -> None:
        fixture = self.fixture()
        absent = fixture.root / "absent/prefix"
        self.verify_both(fixture, absent, "missing, linked, or invalid directory")
        self.assertFalse(absent.parent.exists())
        fixture.make_prefix()
        result = fixture.build()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("output prefix already exists", result.stderr)


class BuilderTests(LintFixtureTests):
    def test_altered_archive_is_refused(self) -> None:
        fixture = self.fixture()
        fixture.cached["gersemi"].write_bytes(b"altered raw archive")
        result = fixture.build()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("archive SHA-256 mismatch", result.stderr)
        self.assertFalse(fixture.prefix.exists())

    def test_cache_replacement_after_staging_cannot_change_build(self) -> None:
        fixture = self.fixture()
        wrappers = fixture.root / "wrappers"
        wrappers.mkdir()
        cmake = wrappers / "cmake"
        target = shlex.quote(str(fixture.cached["gersemi"]))
        cmake.write_text(
            f'#!/bin/sh\nif [ "$1" = -S ]; then\n'
            f"    printf changed > {target}.new\n    /bin/mv {target}.new {target}\nfi\n"
            f'exec {shlex.quote(self.cmake_bin)} "$@"\n'
        )
        cmake.chmod(0o755)
        result = fixture.build(env={**os.environ, "PATH": f"{wrappers}:{os.environ['PATH']}"})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(fixture.cached["gersemi"].read_bytes(), b"changed")
        self.verify_both(fixture, fixture.prefix)

    def test_llvm_discovery_and_version_probes_are_isolated(self) -> None:
        fixture = self.fixture()
        home = fixture.root / "caller-home"
        home.mkdir()
        result = fixture.build(
            cwd=home,
            input="caller stdin\n",
            env={
                **os.environ,
                "HOME": str(home),
                "SHELLCHECK_OPTS": "--unknown-test-flag",
                "CMAKE_PREFIX_PATH": str(fixture.root / "outside"),
            },
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.verify_both(fixture, fixture.prefix)

    def test_independent_clang_format_enrollment(self) -> None:
        fixture = self.fixture()
        pins = fixture.lint_manifest.read_text()
        fixture.lint_manifest.write_text(pins.rsplit("\n", 2)[0] + "\n")
        result = fixture.build()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("clang-format build needs enrollment", result.stderr)
        self.assertFalse(fixture.prefix.exists())
        (candidate,) = fixture.work.glob("logs.*/clang-format")
        self.assertEqual(sha256_file(candidate), sha256_file(self.stubs["valid"]))

        fixture.lint_manifest.write_text(pins)
        fixture.cached["clang-format"].unlink()
        shutil.copyfile(self.stubs["substitute"], candidate)
        result = fixture.build("--clang-format", str(candidate))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("SHA-256 mismatch against tracked payload pin", result.stderr)

        shutil.copyfile(self.stubs["valid"], candidate)
        result = fixture.build("--clang-format", str(candidate))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.verify_both(fixture, fixture.prefix)

    def test_longer_version_token_is_refused(self) -> None:
        fixture = self.fixture(payloads={"shfmt": self.stubs["long"]})
        result = fixture.build()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("version probe for shfmt did not report the pinned line", result.stderr)

    def test_linked_duplicate_and_unsafe_archive_members_are_refused(self) -> None:
        for fault, error in (
            ("linked", "archive member is not a regular file"),
            ("duplicate", "expected exactly one archive member"),
            ("unsafe", "unsafe archive member path"),
        ):
            with self.subTest(fault=fault):
                fixture = self.fixture(archive_fault=fault)
                result = fixture.build()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(error, result.stderr)
                self.assertFalse(fixture.prefix.exists())

    def test_failed_stage_allocation_cleans_work_directory(self) -> None:
        fixture = self.fixture()
        wrappers = fixture.root / "wrappers"
        wrappers.mkdir()
        mktemp = wrappers / "mktemp"
        mktemp.write_text(
            '#!/bin/sh\ncase "$2" in */.lint-tools.*) exit 1;; esac\nexec /usr/bin/mktemp "$@"\n'
        )
        mktemp.chmod(0o755)
        result = fixture.build(env={**os.environ, "PATH": f"{wrappers}:{os.environ['PATH']}"})
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue(fixture.work.is_dir())
        self.assertEqual(list(fixture.work.iterdir()), [])


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--mode", choices=("manifest", "verifier", "builder", "all"), default="all")
    parser.add_argument("--cmake", default="cmake")
    parser.add_argument("-k", metavar="PATTERN")
    options = parser.parse_args()

    LintFixtureTests.cmake_bin = shutil.which(options.cmake) or options.cmake
    suite = unittest.TestSuite()
    loader = unittest.TestLoader()
    if options.k:
        loader.testNamePatterns = [f"*{options.k}*"]
    if options.mode in ("manifest", "all"):
        suite.addTests(loader.loadTestsFromTestCase(ManifestTests))
    if options.mode in ("verifier", "all"):
        suite.addTests(loader.loadTestsFromTestCase(PrefixVerifierTests))
    if options.mode in ("builder", "all"):
        suite.addTests(loader.loadTestsFromTestCase(BuilderTests))
    runner = unittest.TextTestRunner(verbosity=2)
    result = runner.run(suite)
    return 0 if result.wasSuccessful() and result.testsRun else 1


if __name__ == "__main__":
    raise SystemExit(main())
