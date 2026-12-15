#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Fetch the native client installer into the session user's game disk."""

from __future__ import annotations

from contextlib import contextmanager
from enum import IntEnum
import errno
import fcntl
import hashlib
import http.client
import io
import json
import os
from pathlib import Path
import re
import secrets
import signal
import socket
import ssl
import stat
import sys
import tempfile
import time
from urllib.error import URLError
from urllib.parse import urljoin, urlsplit
from urllib.request import HTTPErrorProcessor, build_opener
import zipfile
import zlib


CDN = "https://client-update.steamstatic.com"
MANIFEST = "steam_client_steamrt64"
PACKAGE_KEY = "steam_steamrt_steamrt64"
MEMBER = "steamrt64/steam"
CLIENT_DIR = (".local", "share", "Steam", "steamrt64")
RECORD_DIR = (".local", "state", "kernarium")
MAX_MANIFEST = 4 << 20
MAX_PACKAGE = 64 << 20
MAX_MEMBER = 64 << 20
CHUNK = 64 << 10
TIMEOUT = 20
MAX_REDIRECTS = 5
REDIRECTS = {301, 302, 303, 307, 308}
DIR_FLAGS = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW
PACKAGE_NAME = re.compile(r"steam_steamrt_[a-z0-9]+\.zip\.[0-9a-f]{40}")
TOKEN = re.compile(r'"[^"\r\n]*"|\S')
OFFLINE_ERRORS = {errno.ECONNREFUSED, errno.ENETDOWN, errno.ENETUNREACH,
                  errno.EHOSTDOWN, errno.EHOSTUNREACH, errno.EADDRNOTAVAIL}


class State(IntEnum):
    READY = 0
    OFFLINE = 10
    SERVER = 11
    CHECK_FAILED = 12
    TLS = 13
    OFFER_CHANGED = 14
    DISK = 15


class FetchError(Exception):
    def __init__(self, state: State, detail: str) -> None:
        super().__init__(detail)
        self.state = state


def parse_manifest(data: bytes) -> tuple[str, str, int, str]:
    def object_fields(tokens, depth: int = 0) -> dict:
        fields = {}
        if depth >= 16:
            raise ValueError
        for key in tokens:
            if key == "}":
                return fields
            value = next(tokens)
            if not key.startswith('"') or len(key) < 2 or key[1:-1] in fields:
                raise ValueError
            if value == "{":
                fields[key[1:-1]] = object_fields(tokens, depth + 1)
            elif value.startswith('"') and len(value) >= 2:
                fields[key[1:-1]] = value[1:-1]
            else:
                raise ValueError
        raise ValueError

    try:
        tokens = (match[0] for match in TOKEN.finditer(data.decode("utf-8-sig")))
        platform = next(tokens)
        if not platform.startswith('"') or len(platform) < 2 or next(tokens) != "{":
            raise ValueError
        fields = object_fields(tokens)
        # The vendor appends signature objects to the package table. Check
        # their syntax and keep the package identity tied to the first object.
        seen = {platform}
        for name in tokens:
            if not name.startswith('"') or len(name) < 2 or name in seen or next(tokens) != "{":
                raise ValueError
            seen.add(name)
            object_fields(tokens)

        version = fields["version"]
        if not re.fullmatch(r"[0-9]{1,20}", version):
            raise ValueError
        if platform != '"steamrt64"' or PACKAGE_KEY not in fields:
            raise FetchError(State.OFFER_CHANGED, "manifest does not offer the installer entry")
        package = fields[PACKAGE_KEY]
        name, size, digest = (package[key] for key in ("file", "size", "sha2"))
        if (not re.fullmatch(r"[A-Za-z0-9_.-]+", name)
                or not re.fullmatch(r"[0-9]{1,20}", size)
                or not re.fullmatch(r"[0-9a-f]{64}", digest)):
            raise ValueError
        expected_size = int(size)
        if expected_size == 0:
            raise ValueError
    except (ValueError, KeyError, TypeError, StopIteration):
        raise FetchError(State.SERVER, "unreadable manifest or package entry") from None
    if not PACKAGE_NAME.fullmatch(name):
        raise FetchError(State.OFFER_CHANGED, "manifest names a different kind of installer package")
    if expected_size > MAX_PACKAGE:
        raise FetchError(State.OFFER_CHANGED, "manifest package size outside limit")
    return version, name, expected_size, digest


def check_url(url: str) -> None:
    try:
        target = urlsplit(url)
    except ValueError:
        raise FetchError(State.OFFER_CHANGED, "invalid download URL") from None
    if target.scheme != "https" or target.netloc != urlsplit(CDN).netloc:
        raise FetchError(State.OFFER_CHANGED, "download URL is outside its HTTPS origin")


class RawHTTPStatus(HTTPErrorProcessor):
    """Leave redirect responses for the bounded downloader to handle."""

    def http_response(self, request, response):
        return response

    https_response = http_response


def network_state(error: Exception) -> State:
    if isinstance(error, ssl.SSLError):
        return State.TLS
    if isinstance(error, socket.gaierror) or getattr(error, "errno", None) in OFFLINE_ERRORS:
        return State.OFFLINE
    return State.SERVER


@contextmanager
def response_for(opener, url: str):
    for _ in range(MAX_REDIRECTS + 1):
        check_url(url)
        try:
            response = opener.open(url, timeout=TIMEOUT)
        except (URLError, OSError, http.client.HTTPException) as error:
            reason = error.reason if isinstance(error, URLError) else error
            raise FetchError(network_state(reason), "connection failed") from None

        with response:
            check_url(response.geturl())
            if response.status in REDIRECTS:
                locations = response.headers.get_all("Location", [])
                if len(locations) != 1 or not locations[0]:
                    raise FetchError(State.OFFER_CHANGED, "redirect has no single location")
                location = locations[0]
                if not location.isascii() or any(char <= " " or char == "\x7f" for char in location):
                    raise FetchError(State.OFFER_CHANGED, "invalid redirect location")
                try:
                    url = urljoin(url, location)
                except ValueError:
                    raise FetchError(State.OFFER_CHANGED, "invalid redirect location") from None
                # Leaving the context closes the redirect without draining its body.
                continue
            if response.status != 200:
                state = State.OFFER_CHANGED if response.status in (404, 410) else State.SERVER
                raise FetchError(state, f"HTTP {response.status}")
            yield response
            return
    raise FetchError(State.OFFER_CHANGED, "too many redirects")


def request(opener, name: str, limit: int, output, *, size: int | None = None,
            digest: str | None = None) -> None:
    with response_for(opener, f"{CDN}/{name}") as response:
        length = response.headers.get_all("Content-Length", [])
        if length:
            if len(length) != 1 or not re.fullmatch(r"[0-9]{1,20}", length[0]):
                raise FetchError(State.CHECK_FAILED, "invalid Content-Length")
            declared = int(length[0])
            if declared > limit or (size is not None and declared != size):
                raise FetchError(State.CHECK_FAILED, "Content-Length outside expected size")
        count = 0
        checksum = hashlib.sha256()
        percent = -1
        while True:
            try:
                chunk = response.read(min(CHUNK, limit - count + 1))
            except http.client.IncompleteRead:
                raise FetchError(State.CHECK_FAILED, "truncated response") from None
            except (OSError, http.client.HTTPException) as error:
                raise FetchError(network_state(error), "connection interrupted") from None
            if not chunk:
                break
            count += len(chunk)
            if count > limit:
                raise FetchError(State.CHECK_FAILED, "response exceeds size limit")
            output.write(chunk)
            checksum.update(chunk)
            if size is not None and (current := count * 100 // size) > percent:
                percent = current
                print(f"progress {count} {size}", flush=True)
        if ((length and count != declared) or (size is not None and count != size)
                or (digest is not None and checksum.hexdigest() != digest)):
            raise FetchError(State.CHECK_FAILED, "download size or SHA-256 differs")


def unpack(archive, output) -> str:
    try:
        with zipfile.ZipFile(archive) as package:
            entries = package.infolist()
            if len(entries) != 1 or entries[0].orig_filename != MEMBER:
                raise FetchError(State.CHECK_FAILED, "unexpected ZIP members")
            member = entries[0]
            kind = stat.S_IFMT(member.external_attr >> 16)
            if kind not in (0, stat.S_IFREG) or not 64 <= member.file_size <= MAX_MEMBER:
                raise FetchError(State.CHECK_FAILED, "ZIP member type or size outside limit")
            with package.open(member) as source:
                header = source.read(64)
                if (len(header) != 64 or header[:7] != b"\x7fELF\x02\x01\x01"
                        or header[16:18] not in (b"\x02\0", b"\x03\0") or header[18:20] != b"\x3e\0"):
                    raise FetchError(State.CHECK_FAILED, "member is not an x86-64 ELF executable")
                checksum = hashlib.sha256(header)
                output.write(header)
                count = len(header)
                while chunk := source.read(min(CHUNK, MAX_MEMBER - count + 1)):
                    count += len(chunk)
                    if count > MAX_MEMBER:
                        raise FetchError(State.CHECK_FAILED, "expanded ZIP exceeds size limit")
                    checksum.update(chunk)
                    output.write(chunk)
                if count != member.file_size:
                    raise FetchError(State.CHECK_FAILED, "expanded ZIP size differs")
    except (zipfile.BadZipFile, EOFError, NotImplementedError, RuntimeError, ValueError, zlib.error):
        raise FetchError(State.CHECK_FAILED, "invalid ZIP archive") from None
    return checksum.hexdigest()


@contextmanager
def directory(start: int, parts: tuple[str, ...], *, create: bool = False):
    fd = os.dup(start)
    try:
        for part in parts:
            if create:
                try:
                    os.mkdir(part, 0o755, dir_fd=fd)
                    os.fsync(fd)
                except FileExistsError:
                    pass
            child = os.open(part, DIR_FLAGS, dir_fd=fd)
            os.close(fd)
            fd = child
        yield fd
    finally:
        os.close(fd)


def usable_client(parent: int) -> bool:
    try:
        info = os.stat("steam", dir_fd=parent, follow_symlinks=False)
    except FileNotFoundError:
        return False
    if stat.S_ISDIR(info.st_mode):
        raise FetchError(State.DISK, "client leaf is a directory")
    if not stat.S_ISREG(info.st_mode) or not info.st_size:
        return False
    groups = (os.getgid(), *os.getgroups())
    execute = stat.S_IXUSR if info.st_uid == os.getuid() else (
        stat.S_IXGRP if info.st_gid in groups else stat.S_IXOTH)
    return bool(info.st_mode & execute)


@contextmanager
def staged(parent: int, leaf: str):
    name = f".{leaf}.{secrets.token_hex(8)}"
    fd = os.open(name, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600, dir_fd=parent)
    try:
        with os.fdopen(fd, "wb") as output:
            yield name, output
    finally:
        remove_staged(parent, name)


def install(home: int, parent: int) -> None:
    started = time.monotonic_ns()
    opener = build_opener(RawHTTPStatus())
    manifest = io.BytesIO()
    request(opener, MANIFEST, MAX_MANIFEST, manifest)
    version, name, size, digest = parse_manifest(manifest.getvalue())

    with tempfile.TemporaryFile(dir="/tmp") as archive:
        request(opener, name, size, archive, size=size, digest=digest)
        with staged(parent, "steam") as (binary, output):
            member_digest = unpack(archive, output)
            finish(output, 0o755)
            if not usable_client(parent):
                publish(home, parent, binary, started, version, name, size,
                        hashlib.sha256(manifest.getvalue()).hexdigest(), digest, member_digest)


def finish(output, mode: int) -> None:
    output.flush()
    os.fchmod(output.fileno(), mode)
    os.fsync(output.fileno())
    output.close()


def boot_id() -> str:
    return Path("/proc/sys/kernel/random/boot_id").read_text().strip()


def publish(home: int, parent: int, binary: str, started: int, version: str, name: str,
            size: int, manifest_digest: str, digest: str, member_digest: str) -> None:
    with directory(home, RECORD_DIR, create=True) as record_dir:
        record = {
            "boot_id": boot_id(),
            "manifest_version": version, "package": name, "package_size": size,
            "manifest_sha256": manifest_digest, "package_sha256": digest, "member_sha256": member_digest,
            "start_monotonic_ns": started, "end_monotonic_ns": time.monotonic_ns(),
        }
        payload = json.dumps(record, sort_keys=True)
        with staged(record_dir, "installer.json") as (receipt, output):
            output.write((payload + "\n").encode())
            finish(output, 0o644)
            if usable_client(parent):
                return
            os.replace(binary, "steam", src_dir_fd=parent, dst_dir_fd=parent)
            os.fsync(parent)
            try:
                os.replace(receipt, "installer.json", src_dir_fd=record_dir, dst_dir_fd=record_dir)
                os.fsync(record_dir)
            except OSError as error:
                # Once published, the runnable client is the commit point.
                print(f"Installer record could not be published: {error.strerror}", file=sys.stderr)
            print(f"Installer fetched {payload}", file=sys.stderr, flush=True)


def remove_staged(parent: int, name: str) -> None:
    try:
        os.unlink(name, dir_fd=parent)
    except FileNotFoundError:
        pass


def clean_stages(parent: int, leaf: str) -> None:
    pattern = re.compile(rf"\.{re.escape(leaf)}\.[0-9a-f]{{16}}")
    for name in os.listdir(parent):
        if pattern.fullmatch(name):
            try:
                info = os.stat(name, dir_fd=parent, follow_symlinks=False)
            except FileNotFoundError:
                continue
            if stat.S_ISREG(info.st_mode) or stat.S_ISLNK(info.st_mode):
                remove_staged(parent, name)


@contextmanager
def home_directory(home: Path):
    root = os.open("/", DIR_FLAGS)
    try:
        with directory(root, home.parts[1:]) as fd:
            yield fd
    finally:
        os.close(root)


def fetch(home: Path) -> State:
    try:
        with home_directory(home) as home_fd:
            # The directory lock serializes fetchers even if the client or receipt is replaced.
            fcntl.flock(home_fd, fcntl.LOCK_EX)
            with directory(home_fd, CLIENT_DIR, create=True) as parent:
                clean_stages(parent, "steam")
                if not usable_client(parent):
                    try:
                        with directory(home_fd, RECORD_DIR) as record_dir:
                            clean_stages(record_dir, "installer.json")
                    except FileNotFoundError:
                        pass
                    install(home_fd, parent)
    except FetchError as error:
        print(f"Installer fetch {error.state.name}: {error}", file=sys.stderr)
        return error.state
    except OSError as error:
        print(f"Installer fetch DISK: {error.strerror}", file=sys.stderr)
        return State.DISK
    return State.READY


def terminate(number: int, frame: object) -> None:
    raise SystemExit(128 + number)


if __name__ == "__main__":
    for number in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(number, terminate)
    raise SystemExit(fetch(Path.home()))
