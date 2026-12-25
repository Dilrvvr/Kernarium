#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check tracked Xcode project formatting and property list syntax in place."""

import argparse
import io
import plistlib
import runpy
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest.mock import patch

SOURCE = Path(__file__).resolve().parents[3]
FORMAT = runpy.run_path(str(SOURCE / "scripts/check-formatting.py"))
invoke = FORMAT["invoke"]
XCRUN = "/usr/bin/xcrun"
PLIST_SUFFIXES = {".plist", ".entitlements", ".xcprivacy"}
# Xcode runs the C preprocessor on these templates before parsing them.
PREPROCESSED_PLISTS = {"Andarium/Config/Info.plist", "Deckarium/Config/Info.plist"}


def check(root):
    # xcprojformatter ships with Xcode and has no --version option: the build names it.
    FORMAT["verify_xcode"](root)
    projects = changed = plists = invalid = skipped = 0
    failed = False
    policy = FORMAT["POLICY"]
    # The source formatters' exclusions reserve this metadata for Apple tools.
    for path, mode, _, stage in FORMAT["index_entries"](root):
        suffix = Path(path).suffix
        if suffix != ".xcproj" and suffix not in PLIST_SUFFIXES:
            continue
        if path in PREPROCESSED_PLISTS:
            skipped += 1
            continue
        try:
            if stage != b"0" or mode.decode() not in policy["REGULAR_MODES"]:
                raise ValueError("expected a tracked regular file without conflicts")
            data = policy["regular_path"](root, path).read_bytes()
            if suffix == ".xcproj":
                projects += 1
                canonical = invoke([XCRUN, "xcprojformatter"], root, data, timeout=5)
                if canonical != data:
                    changed += 1
                    print(f"{path}: xcprojformatter would change this project", file=sys.stderr)
            else:
                plists += 1
                try:
                    invoke(["/usr/bin/plutil", "-lint", "-s", "--", "-"], root, data, timeout=5)
                except ValueError as error:
                    invalid += 1
                    raise ValueError(f"plutil -lint: {error}") from error
        except (OSError, ValueError, subprocess.TimeoutExpired) as error:
            failed = True
            print(f"{path}: {error}", file=sys.stderr)
    print(
        f"projects checked {projects} changed {changed}; "
        f"plists checked {plists} invalid {invalid} skipped {skipped}"
    )
    return int(failed or changed != 0)


CANONICAL_PROJECT = b"""{
  "default-configuration": "Release",
  "configurations": [
    "Release",
  ],
  "localizations": {
    "development": "en",
    "supported": [
      "en",
    ],
  },
  "files": [
  ],
}
"""
MALFORMED_PLIST = b'<plist version="1.0"><dict>'


class AppleMetadataCases(unittest.TestCase):
    def result(self, root, expected):
        output = io.StringIO()
        with redirect_stdout(output), redirect_stderr(output):
            status = check(root)
        self.assertEqual(status, expected, output.getvalue())
        return output.getvalue()

    def test_discovers_committed_metadata_and_preserves_bytes(self):
        project = "New App/New.xcodeproj/project.xcproj"
        plist = "New App/Config/Info.plist"
        skipped = ("Andarium/Config/Info.plist", "Deckarium/Config/Info.plist")
        files = {
            project: CANONICAL_PROJECT,
            plist: plistlib.dumps({"Fixture": True}, fmt=plistlib.FMT_BINARY),
            "New App/App.entitlements": plistlib.dumps({"Fixture": True}),
            "New App/PrivacyInfo.xcprivacy": plistlib.dumps({"Fixture": True}),
            **dict.fromkeys(skipped, MALFORMED_PLIST),
        }
        with tempfile.TemporaryDirectory(dir=BUILD, prefix="apple-metadata-") as scratch:
            root = Path(scratch)
            invoke(["/usr/bin/git", "init", "-q", "--template="], root, timeout=5)

            def commit_files():
                for path, data in files.items():
                    source = root / path
                    source.parent.mkdir(parents=True, exist_ok=True)
                    source.write_bytes(data)
                invoke(["/usr/bin/git", "add", "--", *files], root, timeout=5)
                invoke(
                    ["/usr/bin/git", "-c", "commit.gpgsign=false", "commit", "-q", "-F", "-"],
                    root,
                    b"Metadata fixture\n",
                    timeout=5,
                )

            commit_files()
            (root / "Untracked.plist").write_bytes(MALFORMED_PLIST)
            self.assertIn(
                "projects checked 1 changed 0; plists checked 3 invalid 0 skipped 2",
                self.result(root, 0),
            )

            files[project] = b" " + CANONICAL_PROJECT
            files[plist] = MALFORMED_PLIST
            commit_files()
            output = self.result(root, 1)
            self.assertIn(f"{project}: xcprojformatter would change this project", output)
            self.assertIn(f"{plist}: plutil -lint:", output)
            self.assertIn(
                "projects checked 1 changed 1; plists checked 3 invalid 1 skipped 2", output
            )
            for path, data in files.items():
                self.assertEqual((root / path).read_bytes(), data, path)
            self.assertEqual(FORMAT["git"](root, "status", "--porcelain", "-uno"), b"")

            # Replacing a regular tracked input must never read its link target.
            source = root / plist
            source.unlink()
            source.symlink_to("missing.plist")
            self.assertIn(f"{plist}: refusing symlink:", self.result(root, 1))

    def test_unlisted_xcode_build_is_refused_before_checking_files(self):
        # A listed version with another build: the build decides.
        calls = []

        def xcodebuild(command, root, **kwargs):
            calls.append(command)
            return b"Xcode 27.3\nBuild version 27C48\n"

        with patch.dict(FORMAT["verify_xcode"].__globals__, invoke=xcodebuild):
            with self.assertRaises(ValueError) as refused:
                check(SOURCE)
        self.assertEqual(calls, [[XCRUN, "xcodebuild", "-version"]])
        message = str(refused.exception)
        for part in (
            "27C48 is not a validated build",
            "add its row to XCODE_BUILDS in scripts/check-formatting.py",
            "`xcrun swift-format --version`",
            "`cmake --workflow --preset check-style`",
        ):
            self.assertIn(part, message)
        # One sentence on one line.
        self.assertNotIn("\n", message)
        self.assertNotIn(". ", message)

    def test_each_listed_xcode_build_is_accepted(self):
        verify_xcode = FORMAT["verify_xcode"]
        self.assertTrue(FORMAT["XCODE_BUILDS"])
        for (version, build), swift_format in FORMAT["XCODE_BUILDS"].items():
            printed = f"Xcode {version}\nBuild version {build}\n".encode()

            def xcodebuild(*args, output=printed, **kwargs):
                return output

            with patch.dict(verify_xcode.__globals__, invoke=xcodebuild):
                self.assertEqual(verify_xcode(SOURCE), (build, swift_format))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("check", "fixtures"))
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    if args.mode == "fixtures":
        BUILD = args.directory
        unittest.main(argv=[sys.argv[0]], verbosity=2)
    try:
        sys.exit(check(args.directory))
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"Apple metadata: {error}\n")
