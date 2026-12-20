#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The tracked-tree listing that the tree-reading tooling tests share.

On a scratch repository that holds a tracked file, a new unignored one, files
that .gitignore covers (a directory, a pattern, a nested clone), a tracked file
deleted from the working tree and a link, the listing is what Git lists and no
more: an ignored file is never met, however it is named. The same files in a
copy without Git (an exported tree) give the same list once the ignored ones
are absent from it.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import tracked_tree  # noqa: E402

TRACKED = ("a.txt", "sub/b.py", "sub/deep/c.py", "subway/d.py", "gone.txt", "build/e.py")
UNTRACKED_UNIGNORED = ("sub/new.py",)
IGNORED = (
    "external/sources/lib/CMakeLists.txt",
    "sub/ignored.py",
    "sub/deep/cache.pyc",
    "scratch.erofs",
    "Nested/inner.py",
)
IGNORE_RULES = "/external/*\n*.pyc\n*.erofs\nsub/ignored.py\n/Nested/\n"


def git(root: Path, *arguments: str) -> None:
    subprocess.run(
        ["git", "-C", str(root), *arguments],
        check=True,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def write(root: Path, name: str) -> None:
    (root / name).parent.mkdir(parents=True, exist_ok=True)
    (root / name).write_text("x\n", encoding="utf-8")


def as_text(paths: list[Path]) -> list[str]:
    return [path.as_posix() for path in paths]


class TrackedTree(unittest.TestCase):
    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name) / "repo"
        self.root.mkdir()
        git(self.root, "init", "-q")
        (self.root / ".gitignore").write_text(IGNORE_RULES, encoding="utf-8")
        for name in TRACKED:
            write(self.root, name)
        # A link to a directory is a directory to a walk, a link to nothing a file.
        os.symlink("sub", self.root / "link")
        os.symlink("nowhere", self.root / "dangling")
        git(self.root, "add", "-f", ".gitignore", *TRACKED, "link", "dangling")
        git(
            self.root,
            "-c",
            "user.name=t",
            "-c",
            "user.email=t@example.invalid",
            "-c",
            "commit.gpgsign=false",
            "commit",
            "-q",
            "-m",
            "t",
        )
        for name in (*UNTRACKED_UNIGNORED, *IGNORED[:-1]):
            write(self.root, name)
        # A clone nested in the checkout, ignored as a whole; a second one that no
        # rule covers, which Git lists as a directory and never descends into.
        git(self.root, "init", "-q", str(self.root / "Nested"))
        write(self.root, "Nested/inner.py")
        git(self.root, "init", "-q", str(self.root / "Other"))
        write(self.root, "Other/inner.py")
        (self.root / "gone.txt").unlink()

    def test_the_listing_is_what_git_lists_and_no_ignored_file(self) -> None:
        found = as_text(tracked_tree.files(self.root))
        self.assertEqual(
            found,
            sorted(
                [
                    ".gitignore",
                    "a.txt",
                    "build/e.py",
                    "dangling",
                    "sub/b.py",
                    "sub/deep/c.py",
                    "sub/new.py",
                    "subway/d.py",
                ]
            ),
        )
        for name in IGNORED:
            self.assertNotIn(name, found)

    def test_a_directory_filter_is_a_whole_directory_name(self) -> None:
        self.assertEqual(
            as_text(tracked_tree.files(self.root, "sub")),
            ["sub/b.py", "sub/deep/c.py", "sub/new.py"],
        )
        self.assertEqual(as_text(tracked_tree.files(self.root, "subway")), ["subway/d.py"])
        self.assertEqual(as_text(tracked_tree.files(self.root, "sub/deep")), ["sub/deep/c.py"])
        self.assertEqual(as_text(tracked_tree.files(self.root, "external")), [])

    def test_pruned_names_leave_out_a_name_at_any_depth_and_a_top_name_at_the_top(self) -> None:
        found = as_text(tracked_tree.files(self.root, pruned_names={"deep"}, pruned_top={"sub"}))
        self.assertEqual(found, [".gitignore", "a.txt", "build/e.py", "dangling", "subway/d.py"])
        found = as_text(tracked_tree.files(self.root, pruned_names={"build", "deep"}))
        self.assertNotIn("build/e.py", found)
        self.assertNotIn("sub/deep/c.py", found)
        self.assertIn("sub/b.py", found)

    def test_glob_is_one_directory_of_the_listing(self) -> None:
        self.assertEqual(
            as_text(tracked_tree.glob(self.root, "sub/*.py")), ["sub/b.py", "sub/new.py"]
        )
        self.assertEqual(as_text(tracked_tree.glob(self.root, "*.txt")), ["a.txt"])
        self.assertEqual(tracked_tree.glob(self.root, "sub/*.pyc"), [])

    def test_a_tree_without_git_is_walked_and_the_ignored_files_it_lacks_are_not_missed(
        self,
    ) -> None:
        exported = self.root.parent / "export"
        shutil.copytree(self.root, exported, symlinks=True, ignore=shutil.ignore_patterns(".git"))
        # An export holds no ignored file: the same files, without Git.
        for name in IGNORED:
            if (exported / name).is_file():
                (exported / name).unlink()
        shutil.rmtree(exported / "Nested", ignore_errors=True)
        shutil.rmtree(exported / "Other", ignore_errors=True)
        self.assertIsNone(tracked_tree.listed(exported))
        self.assertEqual(
            as_text(tracked_tree.files(exported)),
            as_text(tracked_tree.files(self.root)),
        )
        self.assertEqual(
            as_text(tracked_tree.files(exported, "sub", pruned_names={"deep"})),
            ["sub/b.py", "sub/new.py"],
        )
        self.assertEqual(
            as_text(tracked_tree.glob(exported, "sub/*.py")), ["sub/b.py", "sub/new.py"]
        )

    def test_a_checkout_that_git_cannot_list_falls_back_to_the_walk(self) -> None:
        broken = self.root.parent / "broken"
        broken.mkdir()
        (broken / ".git").write_text("gitdir: nowhere\n", encoding="utf-8")
        write(broken, "x.py")
        self.assertIsNone(tracked_tree.listed(broken))
        self.assertEqual(as_text(tracked_tree.files(broken)), ["x.py"])


if __name__ == "__main__":
    unittest.main()
