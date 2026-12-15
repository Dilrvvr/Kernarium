# SPDX-License-Identifier: GPL-2.0-or-later
"""The getdents probe: one 32-bit application, built without Android's SDK.

A 32-bit application that lists a directory with the old getdents system call (ARM number 141) runs on
Android 15 and 16 and is killed with SIGSYS on the accepted Android 17 release, whose app seccomp policy
lacks the call (route p0036 restores it). A test of the policy needs an application the zygote forks: a
broadcast receiver (getdents_probe_dex.py) that loads `libkgetdentsprobe.so` (getdents/getdents_probe.cpp),
which makes the call and reports what happened as the broadcast's result data, which `am broadcast` prints.

The package is armeabi-v7a only, so the zygote that starts it is the 32-bit one, and it targets API 29, the
highest a host can sign without Android's tools (the JAR signature of orientation_probe_apk.py is scheme v1):
no permission review, no old-application layer, no compatibility handling. It is not debuggable.

The native library is built with the host's clang and lld, freestanding for armeabi-v7a (the source includes
no Android header), with oldapp_probe_apk.py's builder.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import pathlib

import getdents_probe_dex
import oldapp_probe_apk
import orientation_probe_apk as binary_xml

PACKAGE = "org.example.andarium.getdentsprobe"
RECEIVER = getdents_probe_dex.CLASS_NAME
PROBE_SOURCE = pathlib.Path(__file__).resolve().parent / "getdents" / "getdents_probe.cpp"
PROBE_LIBRARY = getdents_probe_dex.LIBRARY
#: The libraries the probe's undefined symbols resolve in (oldapp_probe_apk.compile_library).
PROBE_NEEDED = ("libc.so",)
ABI_DIRECTORY = "lib/armeabi-v7a"
MIN_SDK = 21
TARGET_SDK = 29


def component() -> str:
    return f"{PACKAGE}/{RECEIVER}"


def manifest_tree() -> binary_xml.Element:
    """An application with one exported receiver that has no intent filter."""
    return binary_xml.Element(
        "manifest",
        (("package", PACKAGE), ("versionCode", 1)),
        (
            binary_xml.Element(
                "uses-sdk", (("minSdkVersion", MIN_SDK), ("targetSdkVersion", TARGET_SDK))
            ),
            binary_xml.Element(
                "application",
                (("label", "Getdents Probe"),),
                (binary_xml.Element("receiver", (("name", RECEIVER), ("exported", True))),),
            ),
        ),
    )


def compile_library(destination: pathlib.Path, *, clang: str, lld: str) -> pathlib.Path:
    """The probe's library for armeabi-v7a, built with the host's tools."""
    return oldapp_probe_apk.compile_library(
        (PROBE_SOURCE,),
        destination,
        f"lib{PROBE_LIBRARY}.so",
        clang=clang,
        lld=lld,
        needed=PROBE_NEEDED,
        include=PROBE_SOURCE.parent,
    )


def build_apk(
    destination: pathlib.Path, probe_library: pathlib.Path, workdir: pathlib.Path | None = None
) -> pathlib.Path:
    """The signed package at `destination`."""
    files = {
        "classes.dex": getdents_probe_dex.build_dex(),
        f"{ABI_DIRECTORY}/lib{PROBE_LIBRARY}.so": probe_library.read_bytes(),
    }
    return binary_xml.build_apk(destination, workdir, manifest_tree(), files)
