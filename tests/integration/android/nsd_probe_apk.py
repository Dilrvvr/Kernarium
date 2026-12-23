#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""An application that searches the local network for one service, built without Android's SDK.

It stands for any application that finds devices with NsdManager: its one activity searches for the
service type of the intent's `type` extra and, once a service with the name of the `name` extra
appears, resolves it (nsd_probe_dex.py holds the code). The package targets API 29, the highest a host
can sign without Android's tools, so it is exempt from Android's own local network permission. The
log tag is `NsdProbe`:

    adb shell am start -n org.example.andarium.nsdprobe/.Finder --es type _ipp._tcp --es name NAME
    adb logcat -d -s NsdProbe

Run as a program it writes the signed package: `nsd_probe_apk.py OUTPUT.apk`. A throwaway key signs
it, so it belongs to no one.
"""

from __future__ import annotations

import pathlib
import sys

sys.dont_write_bytecode = True

import nsd_probe_dex  # noqa: E402
import orientation_probe_apk as binary_xml  # noqa: E402

PACKAGE = "org.example.andarium.nsdprobe"
COMPONENT = f"{PACKAGE}/{nsd_probe_dex.CLASS_NAME}"


def manifest_tree() -> binary_xml.Element:
    """A debuggable application with the INTERNET permission and one exported activity."""
    return binary_xml.Element(
        "manifest",
        (("package", PACKAGE), ("versionCode", 1)),
        (
            binary_xml.Element(
                "uses-sdk",
                (
                    ("minSdkVersion", binary_xml.MIN_SDK),
                    ("targetSdkVersion", binary_xml.TARGET_SDK),
                ),
            ),
            binary_xml.Element("uses-permission", (("name", "android.permission.INTERNET"),)),
            binary_xml.Element(
                "application",
                (("label", "Service Finder"), ("debuggable", True)),
                (
                    binary_xml.Element(
                        "activity", (("name", nsd_probe_dex.CLASS_NAME), ("exported", True))
                    ),
                ),
            ),
        ),
    )


def build_apk(destination: pathlib.Path, workdir: pathlib.Path | None = None) -> pathlib.Path:
    """The signed package at `destination`."""
    dex = nsd_probe_dex.build_dex()
    return binary_xml.build_apk(destination, workdir, manifest_tree(), {"classes.dex": dex})


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} OUTPUT.apk", file=sys.stderr)
        return 2
    build_apk(pathlib.Path(sys.argv[1]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
