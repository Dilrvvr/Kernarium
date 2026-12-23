#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The service-discovery probe (nsd_probe_apk.py) reads back as the package it is meant to be.

The DEX is assembled by hand, so it is read with the independent reader of
test_installation_identity_runner.py: the table order and the digests, the class with its
superclass and listener interfaces, and every method the two interfaces declare. A method the
interfaces declare and the class lacks would only fail when NsdManager calls it.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import hashlib
import pathlib
import sys
import unittest
import zlib

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "android"))
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import nsd_probe_apk  # noqa: E402
import nsd_probe_dex  # noqa: E402
from test_installation_identity_runner import DexReader  # noqa: E402

INFO = "Landroid/net/nsd/NsdServiceInfo;"
TEXT = "Ljava/lang/String;"


class NsdProbeApplicationTests(unittest.TestCase):
    def dex(self) -> DexReader:
        return DexReader(nsd_probe_dex.build_dex())

    def test_the_tables_are_sorted_and_the_digests_match(self) -> None:
        reader = self.dex()
        data = reader.data
        self.assertEqual(reader.magic, b"dex\n035\0")
        self.assertEqual(reader.file_size, len(data))
        self.assertEqual(reader.signature, hashlib.sha1(data[32:]).digest())
        self.assertEqual(reader.checksum, zlib.adler32(data[12:]))
        self.assertEqual(reader.strings, sorted(reader.strings))
        self.assertEqual(reader.types, sorted(reader.types))
        self.assertEqual(
            [(owner, name, proto) for owner, proto, name in reader.methods],
            sorted((owner, name, proto) for owner, proto, name in reader.methods),
        )

    def test_the_class_is_an_activity_that_listens_to_discovery_and_resolution(self) -> None:
        reader = self.dex()
        this, _, superclass, interfaces, *_ = reader.class_defs[0]
        self.assertEqual(reader.descriptor(this), "Lorg/example/andarium/nsdprobe/Finder;")
        self.assertEqual(reader.descriptor(superclass), "Landroid/app/Activity;")
        self.assertEqual(
            [reader.descriptor(item) for item in reader.type_list(interfaces)],
            [
                "Landroid/net/nsd/NsdManager$DiscoveryListener;",
                "Landroid/net/nsd/NsdManager$ResolveListener;",
            ],
        )
        prefix = reader.descriptor(this) + "."
        self.assertEqual(
            sorted(reader.class_methods()),
            sorted(
                prefix + method
                for method in (
                    "<init>()V",
                    "onCreate(Landroid/os/Bundle;)V",
                    f"onStartDiscoveryFailed({TEXT}I)V",
                    f"onStopDiscoveryFailed({TEXT}I)V",
                    f"onDiscoveryStarted({TEXT})V",
                    f"onDiscoveryStopped({TEXT})V",
                    f"onServiceFound({INFO})V",
                    f"onServiceLost({INFO})V",
                    f"onResolveFailed({INFO}I)V",
                    f"onServiceResolved({INFO})V",
                )
            ),
        )
        for name, (_, code) in reader.class_methods().items():
            (registers, ins, outs), units = reader.code(code)
            self.assertLessEqual(ins, registers, name)
            self.assertLessEqual(outs, 5, name)
            self.assertTrue(units, name)

    def test_the_activity_can_be_started_from_a_shell(self) -> None:
        tree = nsd_probe_apk.manifest_tree()
        self.assertEqual(dict(tree.attributes)["package"], nsd_probe_apk.PACKAGE)
        application = next(child for child in tree.children if child.tag == "application")
        (activity,) = application.children
        self.assertEqual(activity.tag, "activity")
        self.assertEqual(
            dict(activity.attributes),
            {"name": nsd_probe_dex.CLASS_NAME, "exported": True},
        )


if __name__ == "__main__":
    unittest.main()
