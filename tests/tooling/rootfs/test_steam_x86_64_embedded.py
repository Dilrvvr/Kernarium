#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""scripts/check-embedded-artifacts.py --deckarium-image refuses an image behind its commit.

Each case builds a synthetic repository, publishes, accepts, installs, stages and
packages a release (steam_release_fixture.py), changes one thing and runs the script.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import contextlib
import io
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import steam_release_fixture as fx  # noqa: E402
from steam_release_fixture import image_release  # noqa: E402

SCRIPT = fx.ROOT / "scripts/check-embedded-artifacts.py"


class EmbeddedImage(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.fixture = fx.Fixture(self.root)
        self.repo = self.fixture.repo
        self.installed, self.staged, self.app = self.fixture.accepted()

    def run_check(self, *arguments: str, decision: str | None = None, app: bool = True):
        environment = {
            key: value for key, value in os.environ.items() if key != "PENDING_INPUTS_DECISION"
        }
        if decision is not None:
            environment["PENDING_INPUTS_DECISION"] = decision
        command = [
            sys.executable,
            "-B",
            str(SCRIPT),
            "--repository",
            str(self.repo),
            "--deckarium-image",
        ]
        if app:
            command += ["--app", str(self.app)]
        return subprocess.run(
            command + list(arguments),
            env=environment,
            check=False,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def passes(self, result) -> None:
        self.assertEqual(result.returncode, 0, result.stderr)

    def fails(self, result, *needles: str) -> None:
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        for needle in needles:
            self.assertIn(needle, result.stderr)

    @staticmethod
    def flip(path: Path) -> None:
        with path.open("r+b") as stream:
            stream.seek(-1, 2)
            stream.write(b"!")

    def test_the_accepted_release_passes_staged_and_packaged(self) -> None:
        result = self.run_check()
        self.passes(result)
        self.assertIn("input paths are the ones on this commit", result.stdout)
        self.passes(self.run_check(app=False))

    def test_nothing_accepted_fails_whatever_is_staged(self) -> None:
        fx.write(self.repo, image_release.DESCRIPTOR, image_release.render_no_release())
        fx.commit(self.repo, "accept nothing")
        self.fails(self.run_check(), "no Deckarium image release is accepted")

    def test_a_malformed_descriptor_fails(self) -> None:
        fx.write(self.repo, image_release.DESCRIPTOR, "DECKARIUM_IMAGE_ACCEPTED_SCHEMA=9\n")
        fx.commit(self.repo, "break the descriptor")
        self.fails(self.run_check(), "descriptor or its input list is unreadable")

    def test_a_staged_release_that_is_not_the_accepted_one_fails(self) -> None:
        other = self.fixture.publish("zstd3-1m", "other-1")
        with contextlib.redirect_stdout(io.StringIO()):
            self.fixture.stager.main(
                [
                    "--release",
                    str(other),
                    "--repository",
                    str(self.repo),
                    "--output",
                    str(self.staged),
                ]
            )
        self.fails(self.run_check(app=False), "is not the accepted Deckarium image release")

    def test_a_staged_image_changed_after_staging_fails(self) -> None:
        self.flip(self.staged / "guest/system.erofs")
        self.fails(self.run_check(app=False), "the staged system", "differs in digest")

    def test_a_staged_file_that_is_not_the_installed_ones_fails(self) -> None:
        (self.staged / "guest/disk-policy.json").write_text('{"data_layout": 2, "x": 1}\n')
        self.fails(self.run_check(app=False), "the staged system")

    def test_a_staged_extra_file_fails(self) -> None:
        (self.staged / "guest/extra").write_text("x")
        self.fails(self.run_check(app=False), "the staged system")

    def test_a_missing_staged_system_fails(self) -> None:
        shutil.rmtree(self.staged)
        self.fails(self.run_check(app=False), "the staged system")

    def test_a_staged_system_that_is_a_link_is_refused(self) -> None:
        moved = self.root / "moved"
        self.staged.rename(moved)
        self.staged.symlink_to(moved)
        self.fails(self.run_check(app=False), "not a real directory")

    def test_the_accepted_release_must_be_installed(self) -> None:
        shutil.rmtree(self.repo / ".build/deckarium")
        self.fails(self.run_check(), "is not installed here")

    def test_an_installed_release_that_differs_from_the_descriptor_fails(self) -> None:
        self.flip(self.installed / "guest/system.erofs")
        self.fails(self.run_check(), "is not the one the descriptor accepted")

    def test_a_packaged_image_changed_after_packaging_fails(self) -> None:
        self.flip(self.app / "deckarium-system/guest/system.erofs")
        self.fails(self.run_check(), "the packaged system", "differs in digest")

    def test_a_packaged_system_from_another_stage_fails(self) -> None:
        other = self.fixture.publish("zstd3-1m", "other-1")
        shutil.rmtree(self.app / "deckarium-system")
        shutil.copytree(
            other,
            self.app / "deckarium-system",
            ignore=shutil.ignore_patterns("provenance.json", "packages.tsv", "binaries.tsv"),
        )
        self.fails(self.run_check(), "the packaged system")

    def test_a_packaged_file_that_is_not_the_staged_one_fails(self) -> None:
        (self.app / "deckarium-system/inventory/licences.tsv").write_text(
            "package\tlicence\nother\tMIT\n"
        )
        self.fails(self.run_check(), "the packaged")

    def test_a_missing_packaged_system_fails(self) -> None:
        shutil.rmtree(self.app / "deckarium-system")
        self.fails(self.run_check(), "the packaged system")

    def test_a_changed_input_names_the_path_and_the_commits(self) -> None:
        fx.write(self.repo, f"{fx.RELATIVE}/overlay/etc/example", "two\n")
        fx.commit(self.repo, "change the overlay")
        result = self.run_check()
        self.fails(
            result,
            f"{fx.RELATIVE}/overlay changed",
            "change the overlay",
            f"PENDING_INPUTS_DECISION={fx.RELEASE_ID}",
        )

    def test_a_decision_covers_the_pending_change_of_that_release_only(self) -> None:
        fx.write(self.repo, f"{fx.RELATIVE}/overlay/etc/example", "two\n")
        fx.commit(self.repo, "change the overlay")
        covered = self.run_check(decision=fx.RELEASE_ID)
        self.passes(covered)
        self.assertIn("the archive will not carry it", covered.stderr)
        self.fails(self.run_check(decision="another-release"), "has no pending change")

    def test_an_excluded_change_is_not_pending(self) -> None:
        fx.write(self.repo, f"{fx.RELATIVE}/README.md", "docs two\n")
        fx.commit(self.repo, "document")
        self.passes(self.run_check())

    def test_a_dirty_input_fails_and_no_decision_covers_it(self) -> None:
        fx.write(self.repo, f"{fx.RELATIVE}/build.sh", "#!/bin/sh\necho dirty\n")
        self.fails(
            self.run_check(decision=fx.RELEASE_ID), "uncommitted changes", f"{fx.RELATIVE}/build.sh"
        )

    def test_a_dirty_descriptor_fails(self) -> None:
        fx.write(self.repo, image_release.DESCRIPTOR, image_release.render_no_release())
        self.fails(self.run_check(), "uncommitted changes")

    def test_an_input_added_to_the_list_is_pending(self) -> None:
        fx.write(self.repo, "tools/rootfs/extra.txt", "x\n")
        fx.write(
            self.repo,
            image_release.INPUT_LIST,
            (self.repo / image_release.INPUT_LIST).read_text()
            + "input\ttools/rootfs/extra.txt\tnew\n",
        )
        fx.commit(self.repo, "add an input")
        self.fails(self.run_check(), "is an input now and was not when the release was built")

    def test_a_removed_input_is_reported(self) -> None:
        (self.repo / f"{fx.RELATIVE}/build.sh").unlink()
        fx.commit(self.repo, "remove an input")
        self.fails(self.run_check(), f"{fx.RELATIVE}/build.sh was removed")

    def test_a_directory_that_is_not_a_work_tree_fails(self) -> None:
        elsewhere = self.root / "plain"
        elsewhere.mkdir()
        result = subprocess.run(
            [
                sys.executable,
                "-B",
                str(SCRIPT),
                "--repository",
                str(elsewhere),
                "--deckarium-image",
            ],
            check=False,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
        )
        self.fails(result, "not a Git work tree")

    def test_the_check_is_named_with_the_other_artifacts(self) -> None:
        result = subprocess.run(
            [sys.executable, "-B", str(SCRIPT), "--repository", str(self.repo)],
            check=False,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("--deckarium-image", result.stderr)


if __name__ == "__main__":
    unittest.main()
