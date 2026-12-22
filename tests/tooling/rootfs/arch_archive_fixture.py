# SPDX-License-Identifier: GPL-2.0-or-later
"""A synthetic Arch Linux Archive day and Debian snapshot for the Steam x86-64 image tests.

The lists are real list files (`arch_list_fixture.write_list`) whose rows carry the SHA-256 and size of the
fake package bytes beside them, so the producer's tool reads and checks them as it reads the pinned ones.
"""

from __future__ import annotations

import base64
import hashlib
import io
import json
import urllib.parse
from dataclasses import dataclass
from pathlib import Path

import steam_inputs as lockfile
from arch_list_fixture import desc, signature, write_list


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


@dataclass(frozen=True)
class Fake:
    name: str
    version: str
    repository: str
    depends: tuple[str, ...] = ()

    @property
    def filename(self) -> str:
        return f"{self.name}-{self.version}-x86_64.pkg.tar.zst"

    @property
    def content(self) -> bytes:
        return f"package {self.name} {self.version}\n".encode()

    @property
    def signature(self) -> bytes:
        return base64.b64decode(signature(self.name))


# The version of `bash` carries an epoch: its file name has a colon, which the archive's URL spells %3A.
PACKAGES = (
    Fake("glibc", "2.42-1", "core"),
    Fake("systemd", "259-1", "core", ("glibc",)),
    Fake("bash", "1:5.3-2", "core", ("glibc",)),
    Fake("archlinux-keyring", "20261204-1", "core"),
    Fake("cmake", "4.1-1", "extra", ("glibc",)),
    # In the lists, and in no closure: a package the roots never install.
    Fake("unused", "1-1", "extra"),
    Fake("lib32-unused", "1-1", "multilib"),
)
LISTS = {
    "base": ("bash", "systemd"),
    "desktop": (),
    "fonts": (),
    "lib32": (),
    "builder": ("cmake",),
    "first": ("systemd",),
}


class FakeArchive:
    """The lists, packages and host packages of one synthetic day, and the lock that pins them."""

    def __init__(
        self,
        directory: Path,
        real_lock: dict,
        *,
        sizes: dict[str, int] | None = None,
        installed: dict[str, int] | None = None,
    ) -> None:
        """`sizes` overrides the size a list row records for a package (the package's own size is unchanged);
        `installed` the installed size."""
        directory.mkdir(parents=True, exist_ok=True)
        self.directory = directory
        self.sizes = sizes or {}
        self.installed = installed or {}
        self.packages = {item.name: item for item in PACKAGES}
        self.requested: list[str] = []
        self.unserved: set[str] = set()
        self.host_content = {
            entry["name"]: f"host package {entry['name']}\n".encode()
            for entry in real_lock["host_packages"]
        }
        self.lists = self.make_lists(directory / "lists")
        keyring = self.packages["archlinux-keyring"]
        self.lock = json.loads(json.dumps(real_lock))
        self.lock["arch_repositories"] = {name: sha(data) for name, data in self.lists.items()}
        self.lock["arch_keyring"] = {
            **real_lock["arch_keyring"],
            "version": keyring.version,
            "sha256": sha(keyring.content),
            "size": len(keyring.content),
        }
        self.lock["host_packages"] = [
            {
                **entry,
                "sha256": sha(self.host_content[entry["name"]]),
                "size": len(self.host_content[entry["name"]]),
            }
            for entry in real_lock["host_packages"]
        ]
        self.package_lists = directory / "package-lists"
        self.package_lists.mkdir()
        for name, names in LISTS.items():
            (self.package_lists / f"{name}.txt").write_text("".join(f"{item}\n" for item in names))
        self.contents = self.serve_map(self.lock)

    def make_lists(self, directory: Path) -> dict[str, bytes]:
        directory.mkdir()
        found = {}
        for repository in lockfile.ARCH_REPOSITORIES:
            rows = [
                desc(
                    item.name,
                    item.version,
                    depends=item.depends,
                    csize=self.sizes.get(item.name, len(item.content)),
                    isize=self.installed.get(item.name, 3000),
                    sha256=sha(item.content),
                    pgpsig=base64.b64encode(item.signature).decode(),
                )
                for item in PACKAGES
                if item.repository == repository
            ]
            found[repository] = write_list(directory / f"{repository}.db", rows).read_bytes()
        return found

    def url(self, repository: str, filename: str, lock: dict | None = None) -> str:
        base = lockfile.arch_repository_url(lock or self.lock, repository)
        return f"{base}/{urllib.parse.quote(filename, safe='')}"

    def serve_map(self, lock: dict) -> dict[str, bytes]:
        found = {}
        for repository, data in self.lists.items():
            found[self.url(repository, f"{repository}.db", lock)] = data
        for item in PACKAGES:
            found[self.url(item.repository, item.filename, lock)] = item.content
            found[self.url(item.repository, item.filename + ".sig", lock)] = item.signature
        for entry in lock["host_packages"]:
            found[lockfile.host_package_url(lock, entry)] = self.host_content[entry["name"]]
        return found

    def list_urls(self) -> list[str]:
        return [
            self.url(repository, f"{repository}.db") for repository in lockfile.ARCH_REPOSITORIES
        ]

    def package_urls(self) -> set[str]:
        return {
            self.url(item.repository, item.filename + suffix)
            for item in PACKAGES
            for suffix in ("", ".sig")
        }

    def host_urls(self) -> set[str]:
        return {lockfile.host_package_url(self.lock, entry) for entry in self.lock["host_packages"]}

    def serve(self, request, timeout=None):
        url = getattr(request, "full_url", request)
        self.requested.append(url)
        if url in self.unserved or url not in self.contents:
            raise AssertionError(f"unexpected request: {url}")
        return io.BytesIO(self.contents[url])

    def replace_list(self, repository: str, rows: list[tuple[str, str]]) -> bytes:
        """Another list for `repository`, served under the lock's own URL."""
        path = write_list(self.directory / f"other-{repository}.db", rows)
        self.contents[self.url(repository, f"{repository}.db")] = path.read_bytes()
        return path.read_bytes()
