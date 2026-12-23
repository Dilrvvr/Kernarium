#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""What Deckarium's own acknowledgements test builds on in this repository.

Deckarium/tests/tooling/test_acknowledgements.py imports the release fixture and
the reader from here, and is registered only where that repository is checked
out. This imports both the same way and walks the two releases it builds, so a
change that would break it fails here as well.
"""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

# Importing from the tree leaves no bytecode caches beside the sources.
sys.dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "tests/tooling/rootfs"))
import deckarium_acknowledgements as notices  # noqa: E402
import steam_release_fixture as fx  # noqa: E402

# The reader's names that test reads.
READER = (
    "BOOT_BASE_DESCRIPTOR",
    "CEPHES",
    "COPYRIGHTS",
    "FEX",
    "GENERATOR_DIGEST",
    "GRAPHICS_ROWS",
    "HOST_CONTRACTS",
    "HOST_DIGEST",
    "IMAGE_PROGRAMS",
    "INSTALLER_ROW",
    "INVENTORY",
    "LICENCE_HEADER",
    "LICENCE_NAMES",
    "LLVM_ARCHIVES",
    "MAIL_TRANSPORT_FIELDS",
    "PACKAGES",
    "PACKAGE_HEADER",
    "PLATFORMS",
    "PROJECT",
    "PROVENANCE",
    "RESOURCE",
    "RUNTIME_NOTICES",
    "SOURCE_DIGEST",
    "X86_CONTRACTS",
    "accepted_inventory",
    "generate",
    "generated_from",
    "host_notice_digest",
    "licence_names",
    "named_licence",
    "read_inventory",
    "x86_notice_text",
)
SHARED = (
    "GENERATED_FROM",
    "Problem",
    "SHARED_GENERATOR",
    "SOURCE_DIGESTS",
    "Texts",
    "generator_digest",
    "render",
)
INVENTORY = (
    "package\tversion\tlicences\nbash\t5.2\tGPL-3+\ndeckarium-image-files\t-\tGPL-2.0-or-later\n"
)


class Interfaces(unittest.TestCase):
    def test_the_names_it_reads_are_there(self) -> None:
        self.assertEqual([name for name in READER if not hasattr(notices, name)], [])
        self.assertEqual([name for name in SHARED if not hasattr(notices.ack, name)], [])

    def test_a_published_release_reads_without_a_problem(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            fixture = fx.Fixture(Path(scratch))
            directory = fixture.publish()
            manifest = notices.image_release.verify_release(directory, fixture.repo)
            image = notices.read_inventory(ROOT, manifest, directory)
            self.assertEqual((image.problems, image.producer_pending), ([], []))
            self.assertIn(
                {
                    "title": "bash 5.2 (x86_64) · MIT",
                    "text": fixture.package_notice("bash", "MIT").decode(),
                },
                image.project["texts"],
            )

    def test_a_historical_release_is_accepted_and_read(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            fixture = fx.Fixture(Path(scratch))
            runtime = fixture.provenance()["vulkan_runtime"]
            inventory = INVENTORY + "".join(
                f"{name}\t{version}\t{terms}\n"
                for name, version, terms in (
                    ("mesa", runtime["mesa"]["release"], "MIT"),
                    ("vulkan-loader", runtime["vulkan_loader"]["release"], "Apache-2.0"),
                    ("steam-client-installer", fx.LEGACY_INSTALLER_VERSION, "Apache-2.0"),
                )
            )
            release, descriptor = fixture.legacy_descriptor(
                fixture.publish(), "bash\t5.2\n", inventory
            )
            fx.write(fixture.repo, notices.image_release.DESCRIPTOR, descriptor)
            fx.commit(fixture.repo, "record historical acceptance")
            installed = fixture.install(release)
            fixture.stage()
            self.assertTrue(fixture.package().is_dir())
            fx.write(
                fixture.repo,
                notices.LICENCE_NAMES,
                (ROOT / notices.LICENCE_NAMES).read_text(encoding="utf-8"),
            )
            image = notices.accepted_inventory(fixture.repo, installed)
            self.assertEqual(image.problems + image.producer_pending, [])


if __name__ == "__main__":
    unittest.main()
