#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""What tradefed asks `aapt` and `aapt2` about a test APK, for a host without
the Android build tools: the badging lines its parser reads and the boolean
attributes of the manifest's application element (from which it grants the
storage app-op after an install). Both come from the APK's binary manifest;
resources are not looked up, so a label that names a resource prints as the
package name. Not a general aapt."""

from __future__ import annotations

import struct
import sys
import zipfile
from collections.abc import Sequence

STRING_POOL = 0x0001
START_ELEMENT = 0x0102
UTF8_POOL = 0x100
NO_STRING = 0xFFFFFFFF
REFERENCE, DECIMAL, BOOLEAN = 0x01, 0x10, 0x12
ANDROID = "http://schemas.android.com/apk/res/android"

Element = tuple[str, dict[str, str]]


def read_strings(data: bytes, offset: int) -> list[str]:
    header = struct.unpack_from("<HHI", data, offset)[1]
    count, _styles, flags, start, _ = struct.unpack_from("<IIIII", data, offset + 8)
    found = []
    for item in struct.unpack_from(f"<{count}I", data, offset + header):
        position = offset + start + item
        if flags & UTF8_POOL:
            # The length in UTF-16 units, then the length in bytes, each one or two bytes.
            position += 2 if data[position] & 0x80 else 1
            length = data[position]
            position += 1
            if length & 0x80:
                length = ((length & 0x7F) << 8) | data[position]
                position += 1
            found.append(data[position : position + length].decode("utf-8", "replace"))
        else:
            length = struct.unpack_from("<H", data, position)[0]
            position += 2
            if length & 0x8000:
                length = ((length & 0x7FFF) << 16) | struct.unpack_from("<H", data, position)[0]
                position += 2
            found.append(data[position : position + 2 * length].decode("utf-16-le", "replace"))
    return found


def parse_manifest(data: bytes) -> list[Element]:
    """The elements of a binary XML file in document order, each with its
    attributes as text."""
    strings: list[str] = []
    elements: list[Element] = []
    offset = 8
    while offset + 8 <= len(data):
        kind, _, size = struct.unpack_from("<HHI", data, offset)
        if size < 8:
            raise ValueError("malformed binary XML chunk")
        if kind == STRING_POOL:
            strings = read_strings(data, offset)
        elif kind == START_ELEMENT:
            _, _, _, name, start, _, count = struct.unpack_from("<IIIIHHH", data, offset + 8)
            attributes = {}
            base = offset + 16 + start
            for index in range(count):
                _, key, raw, _, _, value_type, value = struct.unpack_from(
                    "<IIIHBBI", data, base + 20 * index
                )
                if raw != NO_STRING:
                    text = strings[raw]
                elif value_type == BOOLEAN:
                    text = "true" if value else "false"
                elif value_type == REFERENCE:
                    text = f"@0x{value:x}"
                else:
                    text = str(value)
                attributes[strings[key] if key != NO_STRING else ""] = text
            elements.append((strings[name], attributes))
        offset += size
    return elements


def manifest(apk: str) -> list[Element]:
    with zipfile.ZipFile(apk) as archive:
        return parse_manifest(archive.read("AndroidManifest.xml"))


def first(elements: Sequence[Element], name: str) -> dict[str, str]:
    return next((attributes for found, attributes in elements if found == name), {})


def badging(apk: str) -> str:
    elements = manifest(apk)
    top = first(elements, "manifest")
    package = top.get("package", "")
    lines = [
        f"package: name='{package}' versionCode='{top.get('versionCode', '')}' "
        f"versionName='{top.get('versionName', '')}' platformBuildVersionName='' "
        f"platformBuildVersionCode='' compileSdkVersion='{top.get('compileSdkVersion', '')}' "
        "compileSdkVersionCodename=''"
    ]
    sdk = first(elements, "uses-sdk")
    if "minSdkVersion" in sdk:
        lines.append(f"sdkVersion:'{sdk['minSdkVersion']}'")
    if "targetSdkVersion" in sdk:
        lines.append(f"targetSdkVersion:'{sdk['targetSdkVersion']}'")
    for name, attributes in elements:
        if name in ("uses-permission", "uses-feature"):
            lines.append(f"{name}: name='{attributes.get('name', '')}'")
    application = first(elements, "application")
    label = application.get("label", package)
    if label.startswith("@"):
        label = package
    lines += [f"application-label:'{label}'", f"application: label='{label}' icon=''"]
    if application.get("debuggable") == "true":
        lines.append("application-debuggable")
    for name, attributes in elements:
        if name == "uses-library":
            suffix = "-not-required" if attributes.get("required") == "false" else ""
            lines.append(f"uses-library{suffix}:'{attributes.get('name', '')}'")
    activity = first(elements, "activity")
    if activity:
        lines.append(f"launchable-activity: name='{activity.get('name', '')}'  label='' icon=''")
    with zipfile.ZipFile(apk) as archive:
        abis = sorted(
            {
                n.split("/")[1]
                for n in archive.namelist()
                if n.startswith("lib/") and n.count("/") >= 2
            }
        )
    if abis:
        lines.append("native-code: " + " ".join(f"'{abi}'" for abi in abis))
    return "\n".join(lines)


def application_tree(apk: str) -> str:
    """The boolean attributes of the application element, as `aapt2 dump
    xmltree` writes them."""
    lines = [f"N: android={ANDROID}", "  E: application"]
    for key, value in first(manifest(apk), "application").items():
        if value in ("true", "false"):
            number = "0xffffffff" if value == "true" else "0x0"
            lines.append(f"    A: {ANDROID}:{key}=(type 0x12){number}")
    return "\n".join(lines)


def main(arguments: Sequence[str]) -> int:
    if (
        len(arguments) >= 3
        and arguments[:1] == ["dump"]
        and arguments[1] in ("badging", "packagename")
    ):
        text = badging(arguments[2])
        print(text.split("'")[1] if arguments[1] == "packagename" else text)
        return 0
    if arguments[:2] == ["dump", "xmltree"]:
        apk = next((item for item in arguments[2:] if item.endswith(".apk")), None)
        if apk is not None:
            print(application_tree(apk))
            return 0
    if (
        len(arguments) >= 2
        and arguments[0] == "dump"
        and arguments[1]
        in (
            "permissions",
            "strings",
            "resources",
            "configurations",
        )
    ):
        return 0
    if arguments[:1] in (["version"], ["v"]):
        print("Android Asset Packaging Tool (aapt) 2.19-uml-stand-in")
        return 0
    print(f"aapt stand-in: unsupported arguments {list(arguments)!r}", file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
