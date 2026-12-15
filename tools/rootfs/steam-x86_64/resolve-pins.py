#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Propose the lock for a new Deckarium image release.

This is one of two network tools of the Steam x86-64 producer (the other is
`prepare-inputs.py`). It writes nothing outside --work and --out and needs no
privilege: it reads snapshot.debian.org's month listings and Release files and
asks each guest graphics repository whether the pinned base commit is still
where its release tag says. It also totals the download a build would make. Its result is
`pins.json`, a proposed `sources.json`, beside a report; a person reviews both
before the lock changes.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import csv
import datetime
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import urllib.error
import urllib.request

sys.path.insert(0, str(Path(__file__).resolve().parent))
import steam_inputs as inputs  # noqa: E402

USER_AGENT = "uml-steam-pin-resolver"
MINIMUM_SNAPSHOT_AGE = datetime.timedelta(hours=24)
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


def month_listings(now: datetime.datetime, archive: str) -> list[str]:
    """This month's and the previous month's listing URLs of a snapshot archive."""
    first = now.replace(day=1)
    previous = first - datetime.timedelta(days=1)
    return [
        f"{inputs.SNAPSHOT}/{archive}/?year={moment.year}&month={moment.month}"
        for moment in (first, previous)
    ]


def resolve_snapshot(
    fetcher: Fetcher, archive: str, suites: tuple[str, ...], now: datetime.datetime, report: Report
) -> dict:
    stamps: list[str] = []
    for url in month_listings(now, archive):
        status, body = fetcher.get(url, limit=8 * MEBIBYTE)
        report.say(f"GET {url} -> {status}, {len(body)} bytes")
        if status == 200:
            stamps += inputs.parse_snapshot_listing(body.decode("utf-8", "replace"))
    chosen = inputs.newest_before(sorted(set(stamps)), now, MINIMUM_SNAPSHOT_AGE)
    if chosen is None and not stamps:
        # The archive redirects any moment to the snapshot at or before it.
        moment = now - MINIMUM_SNAPSHOT_AGE
        probe = f"{inputs.SNAPSHOT}/{archive}/{moment:%Y%m%dT%H%M%SZ}/dists/{suites[0]}/InRelease"
        final = fetcher.final_url(probe)
        report.say(f"listing gave no timestamp; {probe} ends at {final}")
        found = re.search(r"/([0-9]{8}T[0-9]{6}Z)/", final or "")
        chosen = found[1] if found else None
    if chosen is None:
        raise RuntimeError(f"no {archive} snapshot at least {MINIMUM_SNAPSHOT_AGE} old")
    releases = {}
    for suite in suites:
        url = f"{inputs.SNAPSHOT}/{archive}/{chosen}/dists/{suite}/InRelease"
        status, body = fetcher.get(url, limit=4 * MEBIBYTE)
        report.say(f"GET {url} -> {status}, {len(body)} bytes")
        if status != 200:
            raise RuntimeError(f"snapshot {chosen} of {archive} has no {suite} Release file")
        date = re.search(rb"^Date: (.+)$", body, re.M)
        releases[suite] = {
            "bytes": len(body),
            "sha256": inputs.sha256_bytes(body),
            "date": date[1].decode() if date else None,
        }
    report.say(f"snapshot {archive}: {chosen} of {len(set(stamps))} listed")
    return {"timestamp": chosen, "releases": releases}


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


def parse_print_uris(output: str) -> list[tuple[str, int]]:
    """(file name, bytes) of every package `apt-get --print-uris` lists."""
    packages = []
    for line in output.splitlines():
        fields = line.split()
        if line.startswith("'") and len(fields) >= 3 and fields[2].isdigit():
            packages.append((fields[1], int(fields[2])))
    return packages


def estimate_debian(work: Path, lock: dict, names: dict[str, list[str]], report: Report) -> dict:
    """The packages a base root and a builder root would download, as apt plans them.

    The plan runs against an empty dpkg state, so it counts every dependency and
    leaves out the packages minbase installs before apt runs; the figure is an
    estimate. Nothing is installed and apt runs without privilege.
    """
    state = work / "apt"
    shutil.rmtree(state, ignore_errors=True)
    for directory in ("state/lists/partial", "cache/archives/partial"):
        (state / directory).mkdir(parents=True)
    (state / "status").write_text("")
    keyring = "/usr/share/keyrings/debian-archive-keyring.pgp"
    (state / "sources.list").write_text(
        "\n".join(inputs.snapshot_source_lines(lock, signed_by=keyring)) + "\n"
    )
    options = [
        "-o",
        f"Dir::State={state / 'state'}",
        "-o",
        f"Dir::State::status={state / 'status'}",
        "-o",
        f"Dir::Cache={state / 'cache'}",
        "-o",
        f"Dir::Etc::sourcelist={state / 'sources.list'}",
        "-o",
        "Dir::Etc::sourceparts=/nonexistent",
        "-o",
        "APT::Architecture=amd64",
        "-o",
        "Debug::NoLocking=1",
        "-o",
        "Acquire::Languages=none",
        "-o",
        "APT::Install-Recommends=false",
    ]
    update = subprocess.run(
        ["apt-get", *options, "update"],
        capture_output=True,
        text=True,
        timeout=1200,
        stdin=subprocess.DEVNULL,
        check=False,
    )
    index_bytes = sum(
        path.stat().st_size for path in (state / "state/lists").glob("*") if path.is_file()
    )
    report.say(f"apt-get update: rc={update.returncode}, indexes {index_bytes / MEBIBYTE:.1f} MiB")
    if update.returncode != 0:
        return {
            "estimated": False,
            "why": (update.stderr.strip().splitlines() or ["apt-get update failed"])[-1],
        }
    result = {"estimated": True, "indexes_bytes": index_bytes}
    for label, request in (("base", names["base"]), ("builder", names["base"] + names["builder"])):
        plan = subprocess.run(
            ["apt-get", *options, "--print-uris", "-y", "install", "apt", *request],
            capture_output=True,
            text=True,
            timeout=600,
            stdin=subprocess.DEVNULL,
            check=False,
        )
        packages = parse_print_uris(plan.stdout)
        report.say(
            f"apt-get --print-uris {label}: rc={plan.returncode}, {len(packages)} packages, "
            f"{sum(size for _, size in packages) / MEBIBYTE:.1f} MiB"
        )
        if plan.returncode != 0 or not packages:
            result[label] = {
                "estimated": False,
                "why": (plan.stderr.strip().splitlines() or ["apt-get failed"])[-1],
            }
            continue
        result[label] = {
            "estimated": True,
            "packages": len(packages),
            "bytes": sum(size for _, size in packages),
        }
    shutil.rmtree(state, ignore_errors=True)
    return result


def proposed_lock(pins: dict, sources: Path) -> dict:
    return {
        "schema": inputs.LOCK_SCHEMA,
        "debian_suite": "trixie",
        "debian_architecture": "amd64",
        "debian_snapshot": pins["debian"]["timestamp"],
        "debian_security_snapshot": pins["debian_security"]["timestamp"],
        "debian_inrelease_sha256": {
            suite: release["sha256"]
            for archive in ("debian", "debian_security")
            for suite, release in pins[archive]["releases"].items()
        },
        "guest_graphics_sources_sha256": inputs.sha256_file(sources),
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True, help="scratch directory this tool owns")
    parser.add_argument("--out", type=Path, required=True, help="where pins.json and report.txt go")
    parser.add_argument("--packages", type=Path, default=inputs.PACKAGES)
    parser.add_argument("--graphics-sources", type=Path, default=inputs.GRAPHICS_SOURCES)
    parser.add_argument("--skip-estimate", action="store_true")
    options = parser.parse_args(argv)
    options.work.mkdir(parents=True, exist_ok=True)
    options.out.mkdir(parents=True, exist_ok=True)
    report = Report()
    fetcher = Fetcher()
    now = datetime.datetime.now(datetime.timezone.utc)
    report.say(f"resolve-pins started {now:%Y-%m-%dT%H:%M:%SZ}")
    pins: dict = {"generated_utc": f"{now:%Y-%m-%dT%H:%M:%SZ}"}
    pins["debian"] = resolve_snapshot(fetcher, "debian", inputs.DEBIAN_SUITES, now, report)
    pins["debian_security"] = resolve_snapshot(
        fetcher, "debian-security", inputs.SECURITY_SUITES, now, report
    )
    pins["graphics_sources"] = check_graphics_sources(options.graphics_sources, report)
    lock = proposed_lock(pins, options.graphics_sources)
    pins["proposed_lock"] = lock
    pins["estimate"] = {"skipped": True}
    if not options.skip_estimate:
        names = {
            "base": inputs.package_list("base", options.packages),
            "builder": inputs.package_list("builder", options.packages),
        }
        pins["estimate"] = estimate_debian(options.work, lock, names, report)
    debian = pins["estimate"].get("builder", {})
    total = pins["estimate"].get("indexes_bytes", 0) + debian.get("bytes", 0)
    pins["download_estimate_bytes"] = total
    report.say(
        f"estimated download: {total / MEBIBYTE:.0f} MiB "
        "(Debian builder-root packages and indexes; "
        "guest graphics sources are shallow Git fetches, not counted)"
    )
    complete = all(
        item.get("ok", False) for item in pins["graphics_sources"].values() if item.get("checked")
    )
    report.say("pins: complete" if complete else "pins: INCOMPLETE, see report")
    (options.out / "pins.json").write_text(json.dumps(pins, indent=2, sort_keys=True) + "\n")
    (options.out / "report.txt").write_text("\n".join(report.lines) + "\n")
    return 0 if complete else 3


if __name__ == "__main__":
    raise SystemExit(main())
