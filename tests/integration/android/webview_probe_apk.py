# SPDX-License-Identifier: GPL-2.0-or-later
"""The WebView probe: one 32-bit application that creates a WebView, built without Android's SDK.

The package is armeabi-v7a only (its one library is any 32-bit library; the code never loads it), so the zygote that
starts it is the 32-bit one, and a receiver (webview_probe_dex.py) creates a WebView in that process and reports its
bitness and user agent as the broadcast's result data, which `am broadcast` prints. It targets API 29 like
getdents_probe_apk.py, which builds the library and shares the signing and manifest helpers.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import pathlib

import getdents_probe_apk as getdents
import orientation_probe_apk as binary_xml
import webview_probe_dex

PACKAGE = "org.example.andarium.webviewprobe"
RECEIVER = webview_probe_dex.CLASS_NAME


def component() -> str:
    return f"{PACKAGE}/{RECEIVER}"


def manifest_tree() -> binary_xml.Element:
    """An application with one exported receiver that has no intent filter."""
    return binary_xml.Element(
        "manifest",
        (("package", PACKAGE), ("versionCode", 1)),
        (
            binary_xml.Element(
                "uses-sdk",
                (("minSdkVersion", getdents.MIN_SDK), ("targetSdkVersion", getdents.TARGET_SDK)),
            ),
            binary_xml.Element(
                "application",
                (("label", "WebView Probe"),),
                (binary_xml.Element("receiver", (("name", RECEIVER), ("exported", True))),),
            ),
        ),
    )


def build_apk(
    destination: pathlib.Path, any_library: pathlib.Path, workdir: pathlib.Path | None = None
) -> pathlib.Path:
    """The signed package at `destination`; `any_library` is a 32-bit shared library that makes it a 32-bit package."""
    files = {
        "classes.dex": webview_probe_dex.build_dex(),
        f"{getdents.ABI_DIRECTORY}/lib{getdents.PROBE_LIBRARY}.so": any_library.read_bytes(),
    }
    return binary_xml.build_apk(destination, workdir, manifest_tree(), files)
