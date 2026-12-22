#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Propose the lock for a new Deckarium image release.

This is one of two network tools of the Steam x86-64 producer (the other is
`prepare-inputs.py`). It writes nothing outside --work and --out and needs no
privilege. It reads the `core`, `extra` and `multilib` lists of one Arch Linux Archive day
and the Debian snapshot's index of the four packages that run pacman, and asks
each guest graphics repository whether the pinned base commit is still where
its release tag says. It also totals the download a build would make. Its
result is `pins.json`, a proposed `sources.json`, beside a report; a person
reviews both before the lock changes. The five keyring master keys are the
trust anchor: they carry over from the current lock and only a person changes
them.
"""

from __future__ import annotations

import argparse
import csv
import datetime
import json
import lzma
import shutil
import subprocess
import sys
import urllib.error
import urllib.request
from pathlib import Path

__import__("sys").dont_write_bytecode = True

sys.path.insert(0, str(Path(__file__).resolve().parent))
import arch_repo  # noqa: E402
import steam_inputs as inputs  # noqa: E402

USER_AGENT = "uml-steam-pin-resolver"
MINIMUM_AGE = datetime.timedelta(hours=24)
# How many days back from the newest eligible one a day may be searched for complete lists.
SEARCH_DAYS = 7
DEBIAN_SUITE = "trixie"
DEBIAN_INDEX = "main/binary-amd64/Packages.xz"
DEBIAN_KEYRING = Path("/usr/share/keyrings/debian-archive-keyring.pgp")
MEBIBYTE = 1 << 20


class Fetcher:
    """HTTP reads with one client name and a hard timeout per request."""

    def get(self, url: str, limit: int = 64 * MEBIBYTE, timeout: int = 120) -> tuple[int, bytes]:
        request = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
        try:
            with urllib.request.urlopen(request, timeout=timeout) as response:
                data = response.read(limit + 1)
                if len(data) > limit:
                    raise RuntimeError(f"{url} is larger than {limit} bytes")
                return response.status, data
        except urllib.error.HTTPError as error:
            return error.code, b""
        except (urllib.error.URLError, TimeoutError, OSError) as error:
            return 0, str(error).encode()

    def final_url(self, url: str, timeout: int = 120) -> str | None:
        """Where a request ends after redirects, without reading the body."""
        request = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
        try:
            with urllib.request.urlopen(request, timeout=timeout) as response:
                return response.geturl()
        except (urllib.error.URLError, TimeoutError, OSError):
            return None


class Report:
    def __init__(self, echo: bool = True) -> None:
        self.lines: list[str] = []
        self.echo = echo

    def say(self, line: str = "") -> None:
        self.lines.append(line)
        if self.echo:
            print(line, flush=True)


def candidate_days(
    now: datetime.datetime, minimum_age: datetime.timedelta = MINIMUM_AGE
) -> list[str]:
    """Archive days newest first whose last second is at least `minimum_age` before `now`."""
    latest = (now - minimum_age).date() - datetime.timedelta(days=1)
    return [
        f"{day:%Y/%m/%d}"
        for day in (latest - datetime.timedelta(days=step) for step in range(SEARCH_DAYS))
    ]


def resolve_arch(
    fetcher: Fetcher,
    work: Path,
    current: dict,
    now: datetime.datetime,
    report: Report,
    day: str | None = None,
) -> tuple[dict, arch_repo.Repository]:
    """The newest eligible day that has every pinned list, the lists' digests and the keyring row.

    `day` names one day instead; that day must have every pinned list.
    """
    days = [day] if day else candidate_days(now)
    for candidate in days:
        inputs.arch_day(candidate)
        lock = {"arch_snapshot": candidate}
        found: dict[str, tuple[bytes, str]] = {}
        for repository in inputs.ARCH_REPOSITORIES:
            url = f"{inputs.arch_repository_url(lock, repository)}/{repository}.db"
            status, body = fetcher.get(url, limit=64 * MEBIBYTE)
            report.say(f"GET {url} -> {status}, {len(body)} bytes")
            if status == 200 and body:
                found[repository] = (body, inputs.sha256_bytes(body))
        if len(found) != len(inputs.ARCH_REPOSITORIES):
            continue
        directory = work / "arch" / candidate.replace("/", "-")
        directory.mkdir(parents=True, exist_ok=True)
        lists = []
        for repository, (body, _) in found.items():
            path = directory / f"{repository}.db"
            path.write_bytes(body)
            lists.append(arch_repo.read_list(path, repository))
        repository = arch_repo.Repository.from_lists(lists)
        keyring = repository.packages.get(inputs.KEYRING_PACKAGE)
        if keyring is None:
            raise RuntimeError(f"the lists of {candidate} have no {inputs.KEYRING_PACKAGE}")
        report.say(f"arch day {candidate}: {len(repository.packages)} packages in the pinned lists")
        return {
            "day": candidate,
            "lists": {name: digest for name, (_, digest) in found.items()},
            "keyring": {
                "package": keyring.name,
                "version": keyring.version,
                "sha256": keyring.sha256,
                "size": keyring.csize,
                "master_keys": list(current["arch_keyring"]["master_keys"]),
            },
        }, repository
    raise RuntimeError(f"no Arch Linux Archive day with every pinned list among {', '.join(days)}")


def resolve_snapshot(fetcher: Fetcher, now: datetime.datetime, report: Report) -> str:
    """The newest Debian snapshot at least a day old."""
    stamps: list[str] = []
    first = now.replace(day=1)
    previous = first - datetime.timedelta(days=1)
    for moment in (first, previous):
        url = f"{inputs.DEBIAN_SNAPSHOT}/?year={moment.year}&month={moment.month}"
        status, body = fetcher.get(url, limit=8 * MEBIBYTE)
        report.say(f"GET {url} -> {status}, {len(body)} bytes")
        if status == 200:
            stamps += inputs.parse_snapshot_listing(body.decode("utf-8", "replace"))
    chosen = inputs.newest_before(sorted(set(stamps)), now, MINIMUM_AGE)
    if chosen is None:
        raise RuntimeError(f"no Debian snapshot at least {MINIMUM_AGE} old")
    report.say(f"debian snapshot: {chosen} of {len(set(stamps))} listed")
    return chosen


def parse_packages(text: str) -> dict[str, dict[str, str]]:
    """The stanzas of a Debian Packages index by package name (the first stanza of a name wins)."""
    stanzas: dict[str, dict[str, str]] = {}
    for block in text.split("\n\n"):
        fields: dict[str, str] = {}
        for line in block.splitlines():
            if line[:1] in (" ", "\t") or ":" not in line:
                continue
            key, _, value = line.partition(":")
            fields[key] = value.strip()
        if "Package" in fields:
            stanzas.setdefault(fields["Package"], fields)
    return stanzas


def release_hash(release: bytes, path: str) -> tuple[str, int]:
    """The SHA-256 and size an InRelease file records for `path`."""
    in_sha256 = False
    for line in release.decode("utf-8", "replace").splitlines():
        if line.startswith("SHA256:"):
            in_sha256 = True
        elif in_sha256 and line[:1] == " ":
            fields = line.split()
            if len(fields) == 3 and fields[2] == path:
                return fields[0], int(fields[1])
        elif line[:1] != " ":
            in_sha256 = False
    raise RuntimeError(f"the Release file records no {path}")


def verify_inrelease(path: Path, report: Report) -> bool:
    """Whether gpgv, given Debian's archive keyring, accepts the clear-signed Release file.

    A signature that gpgv rejects is an error: the Release file's hashes vouch for the host packages.
    False means the check could not run, which leaves the pins incomplete.
    """
    gpgv = shutil.which("gpgv")
    if gpgv is None or not DEBIAN_KEYRING.is_file():
        report.say(
            "InRelease signature NOT checked: gpgv or the Debian archive keyring is missing here"
        )
        return False
    result = subprocess.run(
        [gpgv, "--keyring", str(DEBIAN_KEYRING), str(path)],
        capture_output=True,
        text=True,
        timeout=60,
        stdin=subprocess.DEVNULL,
        check=False,
    )
    report.say(f"InRelease signature: {'good' if result.returncode == 0 else 'BAD'}")
    if result.returncode != 0:
        raise RuntimeError(f"the Debian InRelease file {path} has no good signature")
    return True


def resolve_host_packages(
    fetcher: Fetcher, work: Path, now: datetime.datetime, report: Report
) -> dict:
    """The snapshot and the lock entries of the Debian packages that run pacman on the build host."""
    snapshot = resolve_snapshot(fetcher, now, report)
    base = f"{inputs.DEBIAN_SNAPSHOT}/{snapshot}"
    status, release = fetcher.get(f"{base}/dists/{DEBIAN_SUITE}/InRelease", limit=4 * MEBIBYTE)
    report.say(f"GET {base}/dists/{DEBIAN_SUITE}/InRelease -> {status}, {len(release)} bytes")
    if status != 200:
        raise RuntimeError(f"snapshot {snapshot} has no {DEBIAN_SUITE} Release file")
    directory = work / "debian" / snapshot
    directory.mkdir(parents=True, exist_ok=True)
    (directory / "InRelease").write_bytes(release)
    signed = verify_inrelease(directory / "InRelease", report)
    digest, size = release_hash(release, DEBIAN_INDEX)
    url = f"{base}/dists/{DEBIAN_SUITE}/{DEBIAN_INDEX}"
    status, index = fetcher.get(url, limit=64 * MEBIBYTE)
    report.say(f"GET {url} -> {status}, {len(index)} bytes")
    if status != 200 or inputs.sha256_bytes(index) != digest or len(index) != size:
        raise RuntimeError("the package index differs from the hash the Release file records")
    stanzas = parse_packages(lzma.decompress(index).decode("utf-8", "replace"))
    entries = []
    for name in inputs.HOST_PACKAGES:
        fields = stanzas.get(name)
        if fields is None:
            raise RuntimeError(f"the snapshot's index has no package {name}")
        entries.append(
            {
                "name": name,
                "version": fields["Version"],
                "filename": fields["Filename"],
                "sha256": fields["SHA256"],
                "size": int(fields["Size"]),
            }
        )
    return {"snapshot": snapshot, "signature_checked": signed, "packages": entries}


def check_graphics_sources(sources: Path, report: Report) -> dict:
    """Whether each pinned base commit is what its release tag still names."""
    findings = {}
    git = shutil.which("git")
    with sources.open(newline="", encoding="utf-8") as stream:
        rows = [
            row
            for row in csv.DictReader(
                (line for line in stream if not line.startswith("#")), delimiter="\t"
            )
        ]
    for row in rows:
        if row["component"] == "vk-gl-cts":
            continue  # the CTS never enters the image
        name = row["component"]
        if git is None:
            findings[name] = {"checked": False, "why": "git is not installed on this host"}
            continue
        reference = f"refs/tags/{row['release_ref']}"
        result = subprocess.run(
            [git, "ls-remote", row["repository"], reference, reference + "^{}"],
            capture_output=True,
            text=True,
            timeout=120,
            stdin=subprocess.DEVNULL,
            check=False,
        )
        peeled = {}
        for line in result.stdout.splitlines():
            commit, _, ref = line.partition("\t")
            peeled[ref] = commit
        commit = peeled.get(reference + "^{}") or peeled.get(reference)
        ok = result.returncode == 0 and commit == row["base_commit"]
        findings[name] = {
            "checked": True,
            "ok": ok,
            "tag": row["release_ref"],
            "tag_commit": commit,
            "pinned_commit": row["base_commit"],
        }
        report.say(f"git ls-remote {name} {row['release_ref']}: {'ok' if ok else 'DIFFERS'}")
    return findings


def estimate_arch(
    repository: arch_repo.Repository, arch: dict, hosts: dict, packages: Path, report: Report
) -> dict:
    """The download of a build: both roots' packages and signatures, the lists, the keyring, the host packages."""
    base = inputs.image_packages(packages)
    builder = inputs.package_list("builder", packages)
    base_selection = arch_repo.resolve(repository, base)
    selection = arch_repo.resolve(repository, base + builder)
    inputs.require_gamescope_series((item.package.name, item.package.version) for item in selection)
    result: dict = {}
    for label, chosen in (("base", base_selection), ("builder", selection)):
        result[label] = {
            "packages": len(chosen),
            "bytes": sum(item.package.csize for item in chosen),
            "installed_bytes": sum(item.package.isize for item in chosen),
        }
        report.say(
            f"{label} root: {len(chosen)} packages, "
            f"{result[label]['bytes'] / MEBIBYTE:.1f} MiB to download, "
            f"{result[label]['installed_bytes'] / MEBIBYTE:.1f} MiB installed"
        )
    keyring_bytes = arch["keyring"]["size"]
    host_bytes = sum(entry["size"] for entry in hosts["packages"])
    signature_bytes = sum(len(item.package.signature) for item in selection)
    result["keyring_bytes"] = keyring_bytes
    result["host_bytes"] = host_bytes
    result["download_bytes"] = (
        result["builder"]["bytes"] + signature_bytes + keyring_bytes + host_bytes
    )
    return result


def proposed_lock(arch: dict, hosts: dict, sources: Path) -> dict:
    return {
        "schema": inputs.LOCK_SCHEMA,
        "arch_snapshot": arch["day"],
        "arch_repositories": dict(arch["lists"]),
        "arch_keyring": dict(arch["keyring"]),
        "debian_snapshot": hosts["snapshot"],
        "host_packages": hosts["packages"],
        "guest_graphics_sources_sha256": inputs.sha256_file(sources),
    }


def incomplete_reasons(pins: dict) -> list[str]:
    """Why the proposed pins cannot stand as complete: an unchecked Debian release signature, or a
    guest graphics source whose pinned commit is not where its release tag says."""
    reasons = []
    if not pins["debian"]["signature_checked"]:
        reasons.append(
            "the Debian InRelease signature was not checked (gpgv or the keyring is missing)"
        )
    for name, item in sorted(pins["graphics_sources"].items()):
        if item.get("checked") and not item.get("ok", False):
            reasons.append(f"the pinned commit of {name} differs from its release tag")
    return reasons


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True, help="scratch directory this tool owns")
    parser.add_argument("--out", type=Path, required=True, help="where pins.json and report.txt go")
    parser.add_argument(
        "--day", help="the Arch Linux Archive day to pin (YYYY/MM/DD); default: the newest eligible"
    )
    parser.add_argument(
        "--lock",
        type=Path,
        default=inputs.LOCK,
        help="the current lock (its master keys carry over)",
    )
    parser.add_argument("--packages", type=Path, default=inputs.PACKAGES)
    parser.add_argument("--graphics-sources", type=Path, default=inputs.GRAPHICS_SOURCES)
    options = parser.parse_args(argv)
    options.work.mkdir(parents=True, exist_ok=True)
    options.out.mkdir(parents=True, exist_ok=True)
    report = Report()
    fetcher = Fetcher()
    now = datetime.datetime.now(datetime.timezone.utc)
    report.say(f"resolve-pins started {now:%Y-%m-%dT%H:%M:%SZ}")
    current = inputs.read_lock(options.lock)
    pins: dict = {"generated_utc": f"{now:%Y-%m-%dT%H:%M:%SZ}"}
    pins["arch"], repository = resolve_arch(
        fetcher, options.work, current, now, report, options.day
    )
    pins["debian"] = resolve_host_packages(fetcher, options.work, now, report)
    pins["graphics_sources"] = check_graphics_sources(options.graphics_sources, report)
    pins["proposed_lock"] = proposed_lock(pins["arch"], pins["debian"], options.graphics_sources)
    pins["estimate"] = estimate_arch(
        repository, pins["arch"], pins["debian"], options.packages, report
    )
    report.say(
        f"estimated download: {pins['estimate']['download_bytes'] / MEBIBYTE:.0f} MiB "
        "(builder-root packages and signatures, keyring, host packages; the pinned lists and "
        "the guest graphics sources, which are shallow Git fetches, are not counted)"
    )
    report.say(
        "master keys carry over from the current lock: compare them with archlinux.org before accepting a lock"
    )
    reasons = incomplete_reasons(pins)
    for reason in reasons:
        report.say(f"INCOMPLETE: {reason}")
    report.say("pins: INCOMPLETE, see report" if reasons else "pins: complete")
    (options.out / "pins.json").write_text(json.dumps(pins, indent=2, sort_keys=True) + "\n")
    (options.out / "report.txt").write_text("\n".join(report.lines) + "\n")
    return 3 if reasons else 0


if __name__ == "__main__":
    raise SystemExit(main())
