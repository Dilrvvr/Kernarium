#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The x86-64 LTP producer pins what it downloads and links the mount table; its README names the LTP."""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import pathlib
import re
import unittest

ROOTFS = pathlib.Path(__file__).resolve().parents[3] / "tools/rootfs"
PRODUCER = ROOTFS / "ltp-x86_64"
SCRIPT = (PRODUCER / "build.sh").read_text(encoding="utf-8")
README = (PRODUCER / "README.md").read_text(encoding="utf-8")
RELEASE = (ROOTFS / "ltp-release.env").read_text(encoding="utf-8")


def pin(name: str) -> str:
    """The value of a pin in build.sh or in the release file it sources."""
    for text in (SCRIPT, RELEASE):
        match = re.search(rf"^{name}=(\S+)$", text, re.MULTILINE)
        if match is not None:
            return match.group(1)
    raise AssertionError(f"neither build.sh nor ltp-release.env assigns {name}")


class ProducerPinTests(unittest.TestCase):
    def test_the_release_tag_is_pinned_to_a_commit_and_the_clone_is_checked(self) -> None:
        self.assertIn('. "$SCRIPT_DIR/../ltp-release.env"', SCRIPT)
        self.assertRegex(pin("LTP_TAG"), r"^[0-9]{8}$")
        self.assertRegex(pin("LTP_COMMIT"), r"^[0-9a-f]{40}$")
        self.assertNotRegex(SCRIPT, r"(?m)^LTP_(TAG|COMMIT)=")
        clone = SCRIPT.index('git clone --quiet --depth 1 --branch "$LTP_TAG"')
        check = SCRIPT.index('rev-parse HEAD)" = "$LTP_COMMIT"')
        copy = SCRIPT.index('sudo cp -a "$work_dir/ltp"')
        self.assertLess(clone, check)
        self.assertLess(check, copy)

    def test_debian_comes_from_a_fixed_snapshot(self) -> None:
        self.assertRegex(pin("DEBIAN_SNAPSHOT"), r"^[0-9]{8}T[0-9]{6}Z$")
        self.assertEqual(
            pin("DEBIAN_MIRROR"),
            "https://snapshot.debian.org/archive/debian/$DEBIAN_SNAPSHOT",
        )
        self.assertIn('"$DEBIAN_SUITE" "$root" "$DEBIAN_MIRROR"', SCRIPT)
        self.assertNotIn("deb.debian.org", SCRIPT)

    def test_the_installed_version_check_and_the_readme_follow_the_tag(self) -> None:
        self.assertIn('"$(cat "$root/opt/ltp/Version")" = "$LTP_TAG"', SCRIPT)
        self.assertIn(f"LTP {pin('LTP_TAG')} built", README.replace("\n", " "))

    def test_the_mount_table_is_linked_before_ltp_is_built(self) -> None:
        link = SCRIPT.index('ln -sf ../proc/self/mounts "$root/etc/mtab"')
        self.assertLess(SCRIPT.index("debootstrap --arch=amd64"), link)
        self.assertLess(link, SCRIPT.index('printf \'%s\\n\' "==> Building LTP'))


if __name__ == "__main__":
    unittest.main()
