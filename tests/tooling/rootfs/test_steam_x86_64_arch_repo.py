#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the Arch repository list reader and resolver of the Steam x86-64 image."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import sys  # noqa: E402
import tempfile  # noqa: E402
import unittest  # noqa: E402
from pathlib import Path  # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tools/rootfs/steam-x86_64"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import arch_repo  # noqa: E402
from arch_list_fixture import desc, signature, write_list  # noqa: E402

# pacman's own vercmp test table: (first, second, order).
VERCMP = """
1.5.0 1.5.0 0
1.5.1 1.5.0 1
1.5.1 1.5 1
1.5.0-1 1.5.0-1 0
1.5.0-1 1.5.0-2 -1
1.5.0-1 1.5.1-1 -1
1.5.0-2 1.5.1-1 -1
1.5-1 1.5.1-1 -1
1.5-2 1.5.1-1 -1
1.5-2 1.5.1-2 -1
1.5 1.5-1 0
1.5-1 1.5 0
1.1-1 1.1 0
1.0-1 1.1 -1
1.1-1 1.0 1
1.5b-1 1.5-1 -1
1.5b 1.5 -1
1.5b-1 1.5 -1
1.5b 1.5.1 -1
1.0a 1.0alpha -1
1.0alpha 1.0b -1
1.0b 1.0beta -1
1.0beta 1.0rc -1
1.0rc 1.0 -1
1.5.a 1.5 1
1.5.b 1.5.a 1
1.5.1 1.5.b 1
1.5.b-1 1.5.b 0
1.5-1 1.5.b -1
2.0 2_0 0
2.0_a 2_0.a 0
2.0a 2.0.a -1
2___a 2_a 1
0:1.0 0:1.0 0
0:1.0 0:1.1 -1
1:1.0 0:1.0 1
1:1.0 0:1.1 1
1:1.0 2:1.1 -1
1:1.0 0:1.0-1 1
1:1.0-1 0:1.1-1 1
0:1.0 1.0 0
0:1.0 1.1 -1
0:1.1 1.0 1
1:1.0 1.0 1
1:1.0 1.1 1
1:1.1 1.1 1
"""


class Vercmp(unittest.TestCase):
    def test_pacmans_own_table(self) -> None:
        for line in VERCMP.strip().splitlines():
            first, second, order = line.split()
            with self.subTest(first=first, second=second):
                self.assertEqual(arch_repo.vercmp(first, second), int(order))
                self.assertEqual(arch_repo.vercmp(second, first), -int(order))


class Dependencies(unittest.TestCase):
    def package(self, name: str, version: str, provides: tuple[str, ...] = ()) -> arch_repo.Package:
        with tempfile.TemporaryDirectory() as temporary:
            path = write_list(Path(temporary) / "x.db", [desc(name, version, provides=provides)])
            return arch_repo.read_list(path, "core")[0]

    def test_a_versioned_dependency_is_met_by_name_and_version(self) -> None:
        package = self.package("glibc", "2.40-1")
        self.assertTrue(arch_repo.satisfies(package, arch_repo.parse_dependency("glibc>=2.40")))
        self.assertTrue(arch_repo.satisfies(package, arch_repo.parse_dependency("glibc=2.40")))
        self.assertFalse(arch_repo.satisfies(package, arch_repo.parse_dependency("glibc>2.40-1")))
        self.assertFalse(arch_repo.satisfies(package, arch_repo.parse_dependency("glibc<2.40")))

    def test_a_versioned_dependency_needs_a_versioned_provision(self) -> None:
        unversioned = self.package("a", "1-1", provides=("lib",))
        versioned = self.package("b", "1-1", provides=("lib=2",))
        self.assertTrue(arch_repo.satisfies(unversioned, arch_repo.parse_dependency("lib")))
        self.assertFalse(arch_repo.satisfies(unversioned, arch_repo.parse_dependency("lib>=1")))
        self.assertTrue(arch_repo.satisfies(versioned, arch_repo.parse_dependency("lib>=1")))
        self.assertFalse(arch_repo.satisfies(versioned, arch_repo.parse_dependency("lib>=3")))

    def test_a_dependency_must_be_one_word_and_a_comparison(self) -> None:
        for text in ("a b", "a>=", "a>=1 b", "", "a=="):
            with self.subTest(text=text), self.assertRaises(arch_repo.RepositoryError):
                arch_repo.parse_dependency(text)


class ReadList(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()

    def read(self, rows, **keywords):
        return arch_repo.read_list(write_list(self.directory / "core.db", rows, **keywords), "core")

    def test_a_list_is_read_with_every_field_and_sorted_by_name(self) -> None:
        packages = self.read(
            [
                desc("zlib", "1.3-2", depends=("glibc",), licences=("Zlib",)),
                desc(
                    "bash",
                    "5.2-1",
                    depends=("readline>=8", "glibc"),
                    provides=("sh",),
                    conflicts=("old",),
                    licences=("GPL-3.0-or-later", "custom:foo"),
                ),
            ]
        )
        self.assertEqual([package.name for package in packages], ["bash", "zlib"])
        bash = packages[0]
        self.assertEqual(
            (bash.version, bash.csize, bash.isize, bash.repository), ("5.2-1", 1000, 3000, "core")
        )
        self.assertEqual(bash.depends, ("readline>=8", "glibc"))
        self.assertEqual(bash.provides, ("sh",))
        self.assertEqual(bash.conflicts, ("old",))
        self.assertEqual(bash.licences, ("GPL-3.0-or-later", "custom:foo"))
        self.assertEqual(bash.signature, b"signature of bash")

    def test_the_epoch_stays_in_the_version_and_the_file_name(self) -> None:
        (package,) = self.read([desc("mesa", "1:26.3.1-3")])
        self.assertEqual(package.version, "1:26.3.1-3")
        self.assertEqual(package.filename, "mesa-1:26.3.1-3-x86_64.pkg.tar.zst")

    def test_an_architecture_other_than_x86_64_or_any_is_refused(self) -> None:
        with self.assertRaisesRegex(arch_repo.RepositoryError, "architecture"):
            self.read([desc("a", arch="aarch64")])
        (package,) = self.read([desc("a", arch="any")])
        self.assertEqual(package.arch, "any")

    def test_a_row_must_describe_the_directory_that_holds_it(self) -> None:
        directory, text = desc("a")
        with self.assertRaisesRegex(arch_repo.RepositoryError, "another package"):
            self.read([("b-1-1", text)])

    def test_a_file_name_that_is_not_the_package_is_refused(self) -> None:
        directory, text = desc("a")
        with self.assertRaisesRegex(arch_repo.RepositoryError, "file name"):
            self.read([(directory, text.replace("a-1-1-x86_64", "evil-1-1-x86_64"))])

    def test_a_package_built_with_xz_is_listed_but_a_file_name_of_another_kind_is_not(self) -> None:
        directory, text = desc("a")
        (package,) = self.read(
            [(directory, text.replace("a-1-1-x86_64.pkg.tar.zst", "a-1-1-x86_64.pkg.tar.xz"))]
        )
        self.assertEqual(package.filename, "a-1-1-x86_64.pkg.tar.xz")
        for suffix in (".pkg.tar.gz", ".tar.zst", ".pkg.tar.zst.sig", ""):
            with (
                self.subTest(suffix=suffix),
                self.assertRaisesRegex(arch_repo.RepositoryError, "file name"),
            ):
                self.read([(directory, text.replace(".pkg.tar.zst", suffix))])

    def test_a_repeated_package_is_refused(self) -> None:
        with self.assertRaisesRegex(arch_repo.RepositoryError, "repeats"):
            self.read([desc("a", "1-1"), desc("a", "2-1")])

    def test_a_missing_or_malformed_field_is_refused(self) -> None:
        directory, text = desc("a")
        for label, broken in (
            ("sha", text.replace("%SHA256SUM%", "%SHA%")),
            ("short sha", text.replace(("%02x" % (97 % 256)) * 32, "abc")),
            ("signature", text.replace(signature("a"), "not base64!!")),
            ("size", text.replace("1000", "-5")),
            ("name", text.replace("%NAME%\na", "%NAME%\nA B")),
            ("two names", text.replace("%NAME%\na", "%NAME%\na\nb")),
            ("empty signature", text.replace(signature("a"), "")),
        ):
            with self.subTest(label), self.assertRaises(arch_repo.RepositoryError):
                self.read([(directory, broken)])

    def test_text_before_the_first_field_and_a_repeated_field_are_refused(self) -> None:
        directory, text = desc("a")
        with self.assertRaisesRegex(arch_repo.RepositoryError, "before the first field"):
            self.read([(directory, "junk\n" + text)])
        with self.assertRaisesRegex(arch_repo.RepositoryError, "repeats"):
            self.read([(directory, text + "%NAME%\na\n")])

    def test_only_name_version_desc_rows_are_read(self) -> None:
        for label, extra in (
            ("files", [("a-1-1/files", b"%FILES%\n")]),
            ("top-level file", [("stray", b"x")]),
            ("deep", [("a-1-1/b/desc", b"x")]),
            ("parent", [("../a-1-1/desc", b"x")]),
        ):
            with (
                self.subTest(label),
                self.assertRaisesRegex(arch_repo.RepositoryError, "unexpected"),
            ):
                self.read([desc("a")], extra=extra)

    def test_an_empty_list_a_symlink_and_a_non_list_are_refused(self) -> None:
        with self.assertRaisesRegex(arch_repo.RepositoryError, "names no package"):
            self.read([])
        real = write_list(self.directory / "real.db", [desc("a")])
        link = self.directory / "link.db"
        link.symlink_to(real)
        with self.assertRaisesRegex(arch_repo.RepositoryError, "regular file"):
            arch_repo.read_list(link, "core")
        garbage = self.directory / "garbage.db"
        garbage.write_bytes(b"this is not a tar archive" * 100)
        with self.assertRaisesRegex(arch_repo.RepositoryError, "not a readable"):
            arch_repo.read_list(garbage, "core")

    def test_the_first_list_that_names_a_package_wins(self) -> None:
        core = arch_repo.read_list(
            write_list(self.directory / "core.db", [desc("a", "1-1")]), "core"
        )
        extra = arch_repo.read_list(
            write_list(
                self.directory / "extra.db",
                [desc("a", "2-1"), desc("b", "1-1", provides=("virt",))],
            ),
            "extra",
        )
        repository = arch_repo.Repository.from_lists([core, extra])
        self.assertEqual(repository.packages["a"].version, "1-1")
        self.assertEqual([package.name for package in repository.providers["virt"]], ["b"])


class Resolve(unittest.TestCase):
    def repository(self, rows) -> arch_repo.Repository:
        directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        return arch_repo.Repository.from_lists(
            [arch_repo.read_list(write_list(directory / "x.db", rows), "core")]
        )

    def names(self, selection) -> list[str]:
        return [item.package.name for item in selection]

    def test_a_selected_package_must_be_a_zstd_file(self) -> None:
        directory, text = desc("old", "1-1")
        xz = (directory, text.replace(".pkg.tar.zst", ".pkg.tar.xz"))
        repository = self.repository([desc("new"), xz])
        self.assertEqual(self.names(arch_repo.resolve(repository, ["new"])), ["new"])
        with self.assertRaisesRegex(arch_repo.RepositoryError, "old is not a .pkg.tar.zst file"):
            arch_repo.resolve(repository, ["new", "old"])

    def test_dependencies_are_followed_to_a_closed_sorted_set(self) -> None:
        repository = self.repository(
            [
                desc("app", depends=("lib", "tool>=2")),
                desc("lib", depends=("libc",)),
                desc("libc"),
                desc("tool", "2-1"),
                desc("unrelated"),
            ]
        )
        selection = arch_repo.resolve(repository, ["app"])
        self.assertEqual(self.names(selection), ["app", "lib", "libc", "tool"])
        by_name = {item.package.name: item for item in selection}
        self.assertEqual(by_name["app"].reason, "explicit")
        self.assertEqual(by_name["libc"].reason, "dependency")
        self.assertEqual(by_name["libc"].required_by, ("lib",))

    def test_an_unknown_package_and_an_unmet_dependency_are_errors(self) -> None:
        repository = self.repository(
            [
                desc("app", depends=("missing",)),
                desc("old", "1-1"),
                desc("needs-new", depends=("old>=2",)),
            ]
        )
        with self.assertRaisesRegex(arch_repo.RepositoryError, "no package nothing"):
            arch_repo.resolve(repository, ["nothing"])
        with self.assertRaisesRegex(arch_repo.RepositoryError, "missing"):
            arch_repo.resolve(repository, ["app"])
        with self.assertRaisesRegex(arch_repo.RepositoryError, "old>=2"):
            arch_repo.resolve(repository, ["needs-new"])

    def test_one_provider_meets_a_virtual_dependency(self) -> None:
        repository = self.repository(
            [desc("app", depends=("virt",)), desc("impl", provides=("virt",))]
        )
        self.assertEqual(self.names(arch_repo.resolve(repository, ["app"])), ["app", "impl"])

    def test_several_providers_are_an_error_until_one_is_named(self) -> None:
        repository = self.repository(
            [
                desc("app", depends=("virt",)),
                desc("one", provides=("virt",)),
                desc("two", provides=("virt",)),
            ]
        )
        with self.assertRaisesRegex(arch_repo.RepositoryError, "one, two each provide"):
            arch_repo.resolve(repository, ["app"])
        self.assertEqual(self.names(arch_repo.resolve(repository, ["app", "two"])), ["app", "two"])
        self.assertEqual(self.names(arch_repo.resolve(repository, ["two", "app"])), ["app", "two"])

    def test_an_exact_name_wins_over_a_provider(self) -> None:
        repository = self.repository(
            [
                desc("app", depends=("sh",)),
                desc("sh"),
                desc("other", provides=("sh",)),
            ]
        )
        self.assertEqual(self.names(arch_repo.resolve(repository, ["app"])), ["app", "sh"])

    def test_a_chosen_provider_meets_a_dependency_met_later(self) -> None:
        repository = self.repository(
            [
                desc("a", depends=("virt",)),
                desc("b", depends=("virt",)),
                desc("one", provides=("virt",)),
                desc("two", provides=("virt",), depends=("a",)),
            ]
        )
        with self.assertRaises(arch_repo.RepositoryError):
            arch_repo.resolve(repository, ["a", "b"])
        self.assertEqual(
            self.names(arch_repo.resolve(repository, ["a", "b", "one"])), ["a", "b", "one"]
        )

    def test_two_chosen_packages_that_conflict_are_an_error(self) -> None:
        repository = self.repository([desc("a", conflicts=("b",)), desc("b")])
        with self.assertRaisesRegex(arch_repo.RepositoryError, "a conflicts with b"):
            arch_repo.resolve(repository, ["a", "b"])
        self.assertEqual(self.names(arch_repo.resolve(repository, ["a"])), ["a"])

    def test_a_dependency_cycle_resolves(self) -> None:
        repository = self.repository([desc("a", depends=("b",)), desc("b", depends=("a",))])
        self.assertEqual(self.names(arch_repo.resolve(repository, ["a"])), ["a", "b"])

    def test_the_closure_of_names_follows_the_selection_only(self) -> None:
        repository = self.repository(
            [
                desc("app", depends=("lib",)),
                desc("lib", depends=("libc",)),
                desc("libc"),
                desc("tool", depends=("lib",)),
            ]
        )
        selection = arch_repo.resolve(repository, ["app", "tool"])
        self.assertEqual(arch_repo.closure(selection, ["tool"]), {"tool", "lib", "libc"})
        self.assertEqual(arch_repo.closure(selection, ["libc"]), {"libc"})
        with self.assertRaisesRegex(arch_repo.RepositoryError, "no package ghost"):
            arch_repo.closure(selection, ["ghost"])

    def test_the_package_table_marks_each_root_and_keeps_licence_elements(self) -> None:
        repository = self.repository(
            [
                desc("app", depends=("lib",), licences=("MIT", "custom:x y")),
                desc("lib"),
                desc("make"),
            ]
        )
        selection = arch_repo.resolve(repository, ["app", "make"])
        rows = arch_repo.packages_tsv(selection, {"app", "lib"}).splitlines()
        self.assertEqual(rows[0], arch_repo.PACKAGES_HEADER)
        cells = {row.split("\t")[0]: row.split("\t") for row in rows[1:]}
        self.assertEqual(sorted(cells), ["app", "lib", "make"])
        self.assertEqual(cells["app"][8:], ["explicit", "base", "MIT custom:x y"])
        self.assertEqual(cells["lib"][8:10], ["dependency", "base"])
        self.assertEqual(cells["make"][8:10], ["explicit", "builder"])
        self.assertEqual(cells["app"][4:6], ["1000", "3000"])
        self.assertEqual(len(cells["app"][6]), 64)
        self.assertEqual(len(cells["app"][7]), 64)


if __name__ == "__main__":
    unittest.main()
