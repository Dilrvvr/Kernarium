#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""sideload/altstore-pal.json, the source AltStore PAL reads from `main`.

The marketplace installs what the source names, so the file is held, offline:

- it is plain JSON: no comment, trailing comma or non-finite number;
- the source, the application and each version have their fields;
- each link of a version is a file of release andarium-<version>-<build> of the
  Kernarium-AltStore-PAL repository of the account of sideload/source.json: a package's
  own file, never one of a Kernarium release;
- nothing is listed twice, and versions are newest first, none above the tree's;
- the privacy texts and entitlements are those of the AltStore configuration in the tree
  of the newest version's tag andarium-<version>, or in the working tree while it builds
  that version. The file follows a release, so it may trail the working tree.
"""

from __future__ import annotations

import argparse
import copy
import dataclasses
import datetime
import functools
import json
import os
import plistlib
import posixpath
import re
import subprocess
import sys
import unittest
from collections.abc import Callable
from pathlib import Path
from urllib.parse import urlsplit

ROOT = Path(".")
SOURCE = "sideload/altstore-pal.json"
PACKAGES = "Kernarium-AltStore-PAL"
PROJECT = "Andarium/Andarium.xcodeproj/project.xcproj"
USAGE_KEY = re.compile(r"NS\w+UsageDescription")
PACKAGE_KEY = re.compile(r"[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}")
NUMBER = re.compile(r"[0-9]+(\.[0-9]+)*")

# The content of a repository file, None for one that is not there.
Reader = Callable[[str], "str | None"]


@dataclasses.dataclass(frozen=True)
class App:
    """What the AltStore configuration of one tree builds."""

    identifier: str
    version: str
    deployment_target: str
    privacy: dict[str, str]
    entitlements: list[str]


def run(command: list[str], **options: object) -> subprocess.CompletedProcess[str]:
    return subprocess.run(command, capture_output=True, encoding="utf-8", timeout=60, **options)


def git(root: Path, *arguments: str) -> str | None:
    """What Git says in the checkout at `root`, None when it fails or `root` is none."""
    if not (root / ".git").exists():
        return None
    skipped = ("GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE")
    environment = {name: value for name, value in os.environ.items() if name not in skipped}
    environment["GIT_NO_LAZY_FETCH"] = "1"
    done = run(["git", "-C", str(root), *arguments], env=environment, stdin=subprocess.DEVNULL)
    return done.stdout if done.returncode == 0 else None


def xcconfig(read: Reader, path: str) -> dict[str, str]:
    """The assignments of a configuration file and its includes, the last one winning.
    An `#include?` names a developer's local file, which sets nothing read here."""
    text = read(path)
    if text is None:
        raise ValueError(f"{path}: no such file")
    found: dict[str, str] = {}
    for line in text.splitlines():
        line = line.split("//")[0].strip()
        include = re.fullmatch(r'#include\s+"([^"]+)"', line)
        if include:
            beside = posixpath.join(posixpath.dirname(path), include[1])
            found.update(xcconfig(read, posixpath.normpath(beside)))
        elif "=" in line and not line.startswith("#"):
            name, value = line.split("=", 1)
            found[name.strip()] = value.strip()
    return found


def altstore_app(read: Reader) -> App | None:
    """The application as the AltStore configuration of the tree behind `read` builds it,
    None for a tree without this project file or without that configuration."""
    text = read(PROJECT)
    if text is None:
        return None
    # The project file is JSON with trailing commas.
    project = json.loads(re.sub(r'("(?:\\.|[^"\\])*")|,(?=\s*[}\]])', lambda m: m[1] or "", text))
    target = next(item for item in project["targets"] if item["name"] == "Andarium")
    listed = next((c for c in project["configurations"] if c["name"] == "AltStore"), None)
    if listed is None:
        return None
    # The build's order: the target, the project, the project's configuration file.
    levels = [
        target["build-settings"],
        project["build-settings"],
        xcconfig(read, f"Andarium/{listed['file']}"),
    ]

    def setting(name: str) -> str | None:
        for level in levels:
            for key in level:
                if key.startswith(f"{name}[") and not key.startswith(f"{name}[config="):
                    raise ValueError(f"{key}: a condition this test does not follow")
            for key in (f"{name}[config=AltStore]", name):
                if key in level:
                    value = re.sub(r"\$\((\w+)\)", lambda m: setting(m[1]) or "", level[key])
                    if "$" in value:
                        raise ValueError(f"{key}: a reference this test does not follow")
                    return value
        return None

    # The distribution's definitions alone: the other ones guard no usage text.
    definitions = (setting("DISTRIBUTION_PLIST_DEFINITION") or "").split()
    preprocessed = run(
        ["cc", "-E", "-P", "-traditional", "-undef", "-x", "c"]
        + [f"-D{item}" for item in definitions]
        + ["-"],
        input=read(f"Andarium/{setting('INFOPLIST_FILE')}"),
        check=True,
    ).stdout
    plist = plistlib.loads(preprocessed.strip().encode())
    privacy = {key: value for key, value in plist.items() if USAGE_KEY.fullmatch(key)}
    for level in levels:
        for key in level:
            name = key.split("[")[0]
            usage = name.removeprefix("INFOPLIST_KEY_")
            if usage != name and USAGE_KEY.fullmatch(usage) and setting(name) is not None:
                privacy[usage] = setting(name)
    entitlements = read(f"Andarium/{setting('CODE_SIGN_ENTITLEMENTS')}") or ""
    return App(
        identifier=setting("PRODUCT_BUNDLE_IDENTIFIER") or "",
        version=setting("MARKETING_VERSION") or "",
        deployment_target=setting("IPHONEOS_DEPLOYMENT_TARGET") or "",
        privacy=privacy,
        entitlements=sorted(plistlib.loads(entitlements.encode())),
    )


@functools.cache
def working_app(root: Path) -> App:
    return altstore_app(
        lambda path: (
            (root / path).read_text(encoding="utf-8") if (root / path).is_file() else None
        )
    )


@functools.cache
def release_apps(root: Path, version: str) -> tuple[App, ...]:
    """The applications a listed `version` may describe: the one of its tag's tree, and the
    working tree's while that builds the version."""
    tag = f"andarium-{version}"
    apps = []
    if git(root, "rev-parse", "--verify", "--quiet", f"refs/tags/{tag}^{{commit}}") is not None:
        apps.append(altstore_app(lambda path: git(root, "show", f"{tag}:{path}")))
    if working_app(root).version == version:
        apps.append(working_app(root))
    return tuple(app for app in apps if app is not None)


def load(data: bytes) -> object:
    """The JSON value of `data`, refused where a key is given twice."""

    def pairs(items: list[tuple[str, object]]) -> dict[str, object]:
        keys = [key for key, _ in items]
        for key in keys:
            if keys.count(key) > 1:
                raise ValueError(f"the key {key} is listed twice")
        return dict(items)

    def constant(name: str) -> None:
        raise ValueError(f"{name} is no JSON number")

    return json.loads(data.decode("utf-8"), object_pairs_hook=pairs, parse_constant=constant)


def account(root: Path) -> str:
    """The account that publishes the sideload source, so that no test names it."""
    address = json.loads((root / "sideload/source.json").read_bytes())["sourceURL"]
    return urlsplit(address).path.split("/")[1]


def missing_text(owner: dict, keys: tuple[str, ...], label: str) -> list[str]:
    return [
        f"{label} has no {key}"
        for key in keys
        if not (isinstance(owner.get(key), str) and owner[key])
    ]


def version_problems(entry: dict, label: str, owner: str, target: str) -> list[str]:
    """What is wrong with one version of the application, `owner` the account's name."""
    found = missing_text(
        entry,
        ("version", "buildVersion", "date", "downloadURL", "minOSVersion"),
        label,
    )
    size, assets = entry.get("size"), entry.get("assetURLs")
    if type(size) is not int or size <= 0:
        found.append(f"{label}: size is not a whole number of bytes")
    if not isinstance(assets, dict):
        found.append(f"{label} has no assetURLs")
    if found:
        return found
    version, build = entry["version"], entry["buildVersion"]
    if not NUMBER.fullmatch(version):
        found.append(f"{label}: version is not a dotted number")
    if not re.fullmatch(r"[1-9][0-9]*", build):
        found.append(f"{label}: buildVersion is not a number")
    try:
        datetime.datetime.fromisoformat(entry["date"])
    except ValueError:
        found.append(f"{label}: date is not ISO 8601")
    minimum = entry["minOSVersion"]
    if not NUMBER.fullmatch(minimum):
        found.append(f"{label}: minOSVersion is no iOS version")
    elif numbers(minimum) > numbers(target):
        found.append(f"{label}: minOSVersion is above the iOS {target} the project needs")
    packages = [key for key in assets if PACKAGE_KEY.fullmatch(key)]
    for key in ("manifest", "signature"):
        if key not in assets:
            found.append(f"{label}: assetURLs has no {key}")
    if not packages:
        found.append(f"{label}: assetURLs names no package")
    names = {"manifest": "manifest.json", "signature": "signature"}
    names.update({key: f"{key}.ipa" for key in packages})
    downloads = f"https://github.com/{owner}/{PACKAGES}/releases/download/"
    release = f"andarium-{version}-{build}"
    links = [("downloadURL", entry["downloadURL"], "manifest.json")]
    links += [(key, link, names.get(key)) for key, link in assets.items()]
    for key, link, name in links:
        if not (isinstance(link, str) and link.startswith(downloads)):
            found.append(f"{label}: {key} is not in a release of the {PACKAGES} repository")
            continue
        tag, _, file = link.removeprefix(downloads).partition("/")
        if tag != release:
            found.append(f"{label}: {key} is of release {tag}, the version and build say {release}")
        elif file != name:
            found.append(f"{label}: {key} is not the package's own file {name}")
    return found


def numbers(version: str) -> list[int]:
    parts = [int(part) for part in version.split(".")]
    while parts and parts[-1] == 0:
        parts.pop()
    return parts


def permission_problems(root: Path, permissions: dict, version: str) -> list[str]:
    apps = release_apps(root, version)
    if not apps:
        # An export without Git has no tags to read an earlier release's texts from.
        if not (root / ".git").exists():
            return []
        return [f"appPermissions: no AltStore tree of {version}: see the tag andarium-{version}"]
    privacy = permissions.get("privacy")
    entitlements = permissions.get("entitlements")
    if not isinstance(privacy, dict) or not isinstance(entitlements, list):
        return ["appPermissions has no privacy texts or no entitlements"]
    if any(
        (privacy, sorted(entitlements)) == (app.privacy, app.entitlements) for app in apps
    ):
        return []
    app = apps[0]
    found = [
        f"appPermissions: {key} differs from the Info.plist of AltStore {version}"
        for key in sorted(privacy.keys() | app.privacy.keys())
        if privacy.get(key) != app.privacy.get(key)
    ]
    if sorted(entitlements) != app.entitlements:
        found.append(f"appPermissions: entitlements differ from those of AltStore {version}")
    return found


def problems(data: bytes, root: Path) -> list[str]:
    """What is wrong with `data` as the source of the tree at `root`, none when nothing is."""
    try:
        source = load(data)
    except ValueError as error:
        return [f"not readable as JSON: {error}"]
    if not isinstance(source, dict) or not isinstance(source.get("apps"), list):
        return ["the source has no apps"]
    found = missing_text(source, ("name", "iconURL", "website"), "the source")
    if len(source["apps"]) != 1:
        return found + ["the source does not list exactly one application"]
    app = source["apps"][0]
    tree = working_app(root)
    found += missing_text(
        app,
        (
            "name",
            "bundleIdentifier",
            "marketplaceID",
            "developerName",
            "localizedDescription",
            "iconURL",
        ),
        "the app",
    )
    if app.get("bundleIdentifier") != tree.identifier:
        found.append(f"the app is not {tree.identifier}, the AltStore build")
    owner = account(root)
    for text in (source.get("iconURL"), app.get("iconURL")):
        parts = urlsplit(str(text))
        # /<account>/<repository>/<branch>/<path in the repository>
        path = parts.path.split("/", 4)[-1]
        if not (
            parts.scheme == "https"
            and parts.netloc == "raw.githubusercontent.com"
            and parts.path.startswith(f"/{owner}/")
            and path.startswith("sideload/")
            and (root / path).is_file()
        ):
            found.append(f"iconURL is no file of sideload/ on main: {text}")
    if not str(source.get("website")).startswith("https://"):
        found.append("website is no https address")

    entries = app.get("versions")
    if not (isinstance(entries, list) and entries and all(isinstance(e, dict) for e in entries)):
        return found + ["the app has no versions"]
    listed: list[tuple[list[int], int]] = []
    for index, entry in enumerate(entries):
        label = f"entry {index}"
        wrong = version_problems(entry, label, owner, tree.deployment_target)
        found += wrong
        version, build = str(entry.get("version")), str(entry.get("buildVersion"))
        if not (NUMBER.fullmatch(version) and build.isdigit()):
            continue
        key = (numbers(version), int(build))
        if key in listed:
            found.append(f"{label}: version {version} build {build} is listed twice")
        elif listed and (key[1] >= listed[-1][1] or key[0] > listed[-1][0]):
            found.append(f"{label}: the versions are not newest first")
        listed.append(key)
        if key[0] > numbers(tree.version):
            found.append(f"{label}: version {version} is newer than the tree's {tree.version}")

    permissions = app.get("appPermissions")
    newest = str(entries[0].get("version"))
    if not isinstance(permissions, dict):
        found.append("the app has no appPermissions")
    elif NUMBER.fullmatch(newest):
        found += permission_problems(root, permissions, newest)
    return found


class PalSourceTest(unittest.TestCase):
    root = ROOT

    def setUp(self) -> None:
        self.data = (self.root / SOURCE).read_bytes()
        self.source = json.loads(self.data)

    def changed(self, change: Callable[[dict], object]) -> list[str]:
        source = copy.deepcopy(self.source)
        change(source)
        return problems(json.dumps(source).encode(), self.root)

    def refused(self, change: Callable[[dict], object], expected: str) -> None:
        found = self.changed(change)
        self.assertTrue(any(expected in item for item in found), f"{expected!r} not in {found}")

    def entry(self, change: Callable[[dict], object]) -> Callable[[dict], object]:
        return lambda source: change(source["apps"][0]["versions"][0])

    def test_the_tracked_file(self) -> None:
        self.assertEqual(problems(self.data, self.root), [])

    def test_a_file_that_is_not_json_is_refused(self) -> None:
        text = self.data.decode()
        for broken in (
            text.replace('"news": []', '"news": [],'),
            "// PAL\n" + text,
            text.replace('"news": []', '"news": [NaN]'),
        ):
            self.assertNotEqual(broken, text)
            found = problems(broken.encode(), self.root)
            self.assertTrue(found[0].startswith("not readable as JSON"), found)

    def test_a_missing_or_malformed_field_is_refused(self) -> None:
        for key in ("name", "iconURL", "website"):
            self.refused(lambda s, key=key: s.pop(key), f"the source has no {key}")
        for key in (
            "name",
            "bundleIdentifier",
            "marketplaceID",
            "developerName",
            "localizedDescription",
            "iconURL",
        ):
            self.refused(lambda s, key=key: s["apps"][0].pop(key), f"the app has no {key}")
        self.refused(lambda s: s["apps"][0].update(bundleIdentifier="org.example"), "is not com.")
        self.refused(lambda s: s["apps"][0].pop("appPermissions"), "no appPermissions")
        for key in ("version", "buildVersion", "date", "downloadURL", "minOSVersion"):
            self.refused(self.entry(lambda e, key=key: e.pop(key)), f"entry 0 has no {key}")
        self.refused(self.entry(lambda e: e.pop("size")), "size is not a whole number")
        self.refused(self.entry(lambda e: e.pop("assetURLs")), "entry 0 has no assetURLs")
        self.refused(self.entry(lambda e: e["assetURLs"].pop("signature")), "has no signature")
        self.refused(self.entry(lambda e: e.update(buildVersion=21)), "has no buildVersion")
        self.refused(self.entry(lambda e: e.update(date="22 December")), "date is not ISO 8601")
        self.refused(self.entry(lambda e: e.update(minOSVersion="99.0")), "minOSVersion is above")
        self.refused(lambda s: s["apps"][0].update(iconURL=s["website"]), "iconURL is no file")

    def test_a_link_outside_the_packages_releases_is_refused(self) -> None:
        first = self.source["apps"][0]["versions"][0]
        link = first["downloadURL"]
        of_a_release = f"Andarium-{first['version']}-{first['buildVersion']}.ipa"
        main = link.replace(PACKAGES, "Kernarium")
        self.assertNotEqual(main, link)
        outside = f"is not in a release of the {PACKAGES} repository"
        for wrong in (
            main,
            link.replace("https:", "http:"),
            link.replace("github.com", "example.com"),
        ):
            self.refused(
                self.entry(lambda e, wrong=wrong: e.update(downloadURL=wrong)),
                f"downloadURL {outside}",
            )
            self.refused(
                self.entry(lambda e, wrong=wrong: e["assetURLs"].update(manifest=wrong)),
                f"manifest {outside}",
            )
        for wrong in (link + "?x=1", link.replace("manifest.json", of_a_release)):
            self.refused(
                self.entry(lambda e, wrong=wrong: e.update(downloadURL=wrong)),
                "own file manifest.json",
            )

        def release_file(entry: dict) -> None:
            key = next(key for key in entry["assetURLs"] if PACKAGE_KEY.fullmatch(key))
            entry["assetURLs"][key] = link.replace("manifest.json", of_a_release)

        self.refused(self.entry(release_file), "is not the package's own file")

    def test_a_version_or_build_other_than_the_releases_is_refused(self) -> None:
        first = self.source["apps"][0]["versions"][0]
        for wrong in (
            {"version": f"{first['version']}.1"},
            {"buildVersion": str(int(first["buildVersion"]) + 1)},
        ):
            self.refused(
                self.entry(lambda e, wrong=wrong: e.update(wrong)), "the version and build say"
            )
        link = first["downloadURL"]
        other = re.sub(r"(andarium-[0-9.]+)-[0-9]+/", r"\1-1/", link)
        self.refused(
            self.entry(lambda e: e["assetURLs"].update(manifest=other)), "manifest is of release"
        )

    def test_something_listed_twice_is_refused(self) -> None:
        def again(items: Callable[[dict], list]) -> Callable[[dict], object]:
            return lambda source: items(source).append(copy.deepcopy(items(source)[0]))

        self.refused(again(lambda s: s["apps"][0]["versions"]), "is listed twice")
        self.refused(again(lambda s: s["apps"]), "exactly one application")
        text = self.data.decode()
        twice = re.sub(r'\n( +)("signature": "[^"\n]+",)', r"\n\1\2\n\1\2", text)
        self.assertNotEqual(twice, text)
        found = problems(twice.encode(), self.root)
        self.assertEqual(found, ["not readable as JSON: the key signature is listed twice"])

    def test_privacy_texts_and_entitlements_other_than_the_apps_are_refused(self) -> None:
        def permissions(change: Callable[[dict], object]) -> Callable[[dict], object]:
            return lambda source: change(source["apps"][0]["appPermissions"])

        camera = "NSCameraUsageDescription"
        self.refused(permissions(lambda p: p["privacy"].update({camera: "Camera."})), camera)
        self.refused(permissions(lambda p: p["privacy"].pop(camera)), camera)
        contacts = "NSContactsUsageDescription"
        self.refused(permissions(lambda p: p["privacy"].update({contacts: "No."})), contacts)
        self.refused(permissions(lambda p: p["entitlements"].pop()), "entitlements differ")
        self.refused(
            permissions(lambda p: p["entitlements"].append("get-task-allow")), "entitlements differ"
        )

    def test_a_version_of_the_tree_is_held_to_the_working_tree(self) -> None:
        tree = working_app(self.root)
        first = self.source["apps"][0]["versions"][0]
        build = str(int(first["buildVersion"]) + 1)

        def release(source: dict, privacy: dict[str, str]) -> None:
            entry = json.loads(
                json.dumps(first).replace(
                    f"andarium-{first['version']}-{first['buildVersion']}/",
                    f"andarium-{tree.version}-{build}/",
                )
            )
            entry.update(version=tree.version, buildVersion=build)
            app = source["apps"][0]
            app["versions"] = [entry, *app["versions"]]
            app["appPermissions"] = {"privacy": privacy, "entitlements": tree.entitlements}

        self.assertEqual(self.changed(lambda s: release(s, tree.privacy)), [])
        key = next(iter(tree.privacy))
        self.refused(lambda s: release(s, {**tree.privacy, key: "Other."}), key)

    def test_versions_out_of_order_or_ahead_of_the_tree_are_refused(self) -> None:
        def older_first(source: dict) -> None:
            versions = source["apps"][0]["versions"]
            build = str(int(versions[0]["buildVersion"]) + 1)
            versions.append({**versions[0], "buildVersion": build})

        self.refused(older_first, "not newest first")
        self.refused(self.entry(lambda e: e.update(version="999.0")), "newer than the tree's")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, default=ROOT)
    arguments, rest = parser.parse_known_args()
    PalSourceTest.root = arguments.root.resolve()
    unittest.main(argv=[sys.argv[0], *rest])
