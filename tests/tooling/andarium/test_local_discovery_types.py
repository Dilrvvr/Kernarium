#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The service types Android's apps can find devices by.

Info.plist's NSBonjourServices is the one list: iOS lets Andarium browse only
those types, and the application hands the runtime the list of its built
Info.plist. This holds it to what the user network takes, since a list with one
bad entry, or too many, is refused as a whole.
"""

from __future__ import annotations

import pathlib
import re
import unittest

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
INFO_PLIST = REPOSITORY / "Andarium" / "Config" / "Info.plist"
BRIDGE = REPOSITORY / "darwin" / "device" / "network" / "slirp" / "mdns_bridge.hpp"
KEY = "<key>NSBonjourServices</key>"
# What mdns::parse_types takes: an underscore, up to 62 letters, digits and
# hyphens (one DNS label), and the protocol.
SERVICE_TYPE = re.compile(r"_[A-Za-z0-9-]{1,62}\._(tcp|udp)")


def bridge_type_limit() -> int:
    found = re.search(r"type_limit = (\d+);", BRIDGE.read_text(encoding="utf-8"))
    if found is None:
        raise AssertionError("the bridge no longer states type_limit")
    return int(found.group(1))


class LocalDiscoveryTypesTests(unittest.TestCase):
    def setUp(self) -> None:
        self.text = INFO_PLIST.read_text(encoding="utf-8")

    def types(self) -> list[str]:
        self.assertEqual(self.text.count(KEY), 1, "Info.plist lists NSBonjourServices once")
        found = re.search(re.escape(KEY) + r"\s*<array>(.*?)</array>", self.text, re.DOTALL)
        self.assertIsNotNone(found, "NSBonjourServices is an array")
        block = found.group(1)
        entries = re.findall(r"<string>(.*?)</string>", block)
        stripped = re.sub(r"<!--.*?-->|<string>.*?</string>|\s", "", block, flags=re.DOTALL)
        self.assertEqual(stripped, "", "the list holds type strings and comments alone")
        return entries

    def test_every_build_carries_the_list(self) -> None:
        before = self.text.split(KEY)[0]
        opened = len(re.findall(r"^#if", before, re.MULTILINE))
        closed = len(re.findall(r"^#endif", before, re.MULTILINE))
        self.assertEqual(opened, closed, "no build configuration drops the list")

    def test_the_user_network_takes_the_whole_list(self) -> None:
        types = self.types()
        self.assertGreaterEqual(len(types), 30)
        self.assertLessEqual(len(types), bridge_type_limit())
        self.assertEqual([entry for entry in types if not SERVICE_TYPE.fullmatch(entry)], [])
        folded = [entry.lower() for entry in types]
        self.assertEqual(sorted(set(folded)), sorted(folded), "no type is listed twice")

    def test_no_type_needs_what_the_user_network_lacks(self) -> None:
        # Matter's devices are reached over IPv6, and the guest's network is IPv4 alone.
        self.assertEqual(
            [entry for entry in self.types() if entry.lower().startswith("_matter")], []
        )


if __name__ == "__main__":
    unittest.main()
