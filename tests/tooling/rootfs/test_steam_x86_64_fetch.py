#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Drive the guest installer fetcher with local HTTP response fixtures."""

import errno
import hashlib
import importlib.util
import io
import json
import os
import socket
import ssl
import stat
import tempfile
import unittest
import warnings
import zipfile
from concurrent.futures import ThreadPoolExecutor
from contextlib import redirect_stderr, redirect_stdout
from email.message import Message
from pathlib import Path
from unittest import mock
from urllib.error import URLError
from urllib.request import HTTPSHandler, build_opener

ROOT = Path(__file__).resolve().parents[3]
SCRIPT = ROOT / "tools/rootfs/steam-x86_64/overlay/usr/local/libexec/kernarium-steam-fetch.py"
spec = importlib.util.spec_from_file_location("installer_fetch", SCRIPT)
fetcher = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fetcher)
PACKAGE = fetcher.PACKAGE_KEY + ".zip." + "e" * 40
CLIENT = b"\x7fELF\x02\x01\x01" + bytes(9) + b"\x03\0\x3e\0" + bytes(44) + b"fixture"


def archive(*entries):
    data = io.BytesIO()
    with warnings.catch_warnings(), zipfile.ZipFile(data, "w") as package:
        warnings.simplefilter("ignore", UserWarning)
        for name, body in entries:
            package.writestr(name, body)
    return data.getvalue()


def digest(data):
    return hashlib.sha256(data).hexdigest()


def manifest(package, *, name=PACKAGE, size=None, sha=None, key=fetcher.PACKAGE_KEY):
    return (
        f'"steamrt64" {{ "version" "1790000001" '
        f'"{key}" {{ "file" "{name}" "size" "{len(package) if size is None else size}" '
        f'"sha2" "{sha or digest(package)}" }} }}'
    ).encode()


class Response(io.BytesIO):
    def __init__(self, body, length=None, url=fetcher.CDN, status=200, location=None):
        super().__init__(body)
        self.headers = Message()
        if length is not None:
            self.headers["Content-Length"] = str(length)
        if location is not None:
            self.headers["Location"] = location
        self.url = url
        self.code = self.status = status
        self.msg = "fixture"
        self.read_sizes = []

    def geturl(self):
        return self.url

    def info(self):
        return self.headers

    def read(self, count):
        self.read_sizes.append(count)
        return super().read(count)


class Fetch(unittest.TestCase):
    def setUp(self):
        self.home = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.parent = self.home.joinpath(*fetcher.CLIENT_DIR)
        self.binary = self.parent / "steam"
        self.receipt = self.home.joinpath(*fetcher.RECORD_DIR, "installer.json")
        self.payload = archive((fetcher.MEMBER, CLIENT))
        self.answers = {
            fetcher.MANIFEST: Response(manifest(self.payload)),
            PACKAGE: Response(self.payload, len(self.payload)),
        }
        self.opener = self.enterContext(mock.patch.object(fetcher, "build_opener")).return_value
        self.opener.open.side_effect = self.open
        self.enterContext(mock.patch.object(fetcher, "boot_id", return_value="fixture-boot"))
        self.enterContext(redirect_stdout(io.StringIO()))
        self.enterContext(redirect_stderr(io.StringIO()))

    def open(self, url, *, timeout):
        self.assertEqual(timeout, fetcher.TIMEOUT)
        self.assertTrue(url.startswith(fetcher.CDN + "/"))
        answer = self.answers[url.rsplit("/", 1)[-1]]
        if isinstance(answer, Exception):
            raise answer
        return answer

    def fails(self, state):
        self.assertEqual(fetcher.fetch(self.home), state)
        self.assertFalse(self.receipt.exists())
        self.assertFalse(list(self.parent.glob(".steam.*")))

    def test_exit_states_are_distinct_and_match_the_supervisor_protocol(self):
        codes = {name: int(state) for name, state in fetcher.State.__members__.items()}
        self.assertEqual(list(codes.values()), [0, 10, 11, 12, 13, 14, 15])

    def test_publishes_executable_and_record_once(self):
        self.assertEqual(fetcher.fetch(self.home), fetcher.State.READY)
        self.assertEqual(self.binary.read_bytes(), CLIENT)
        self.assertEqual(stat.S_IMODE(self.binary.stat().st_mode), 0o755)
        record = json.loads(self.receipt.read_bytes())
        self.assertEqual(record["manifest_version"], "1790000001")
        self.assertEqual(record["package_sha256"], digest(self.payload))
        self.assertEqual(record["member_sha256"], digest(CLIENT))
        self.assertGreaterEqual(record["end_monotonic_ns"], record["start_monotonic_ns"])
        self.opener.open.reset_mock()
        self.assertEqual(fetcher.fetch(self.home), fetcher.State.READY)
        self.opener.open.assert_not_called()

    def test_existing_executable_is_kept_without_fetch(self):
        self.parent.mkdir(parents=True)
        self.binary.write_bytes(b"retained")
        self.binary.chmod(0o700)
        self.assertEqual(fetcher.fetch(self.home), fetcher.State.READY)
        self.opener.open.assert_not_called()
        self.assertEqual(self.binary.read_bytes(), b"retained")
        self.assertFalse(self.receipt.exists())

    def test_client_appearing_during_download_is_kept(self):
        def add_client(url, **options):
            if url.endswith(PACKAGE):
                self.binary.write_bytes(b"retained")
                self.binary.chmod(0o700)
            return self.open(url, **options)

        self.opener.open.side_effect = add_client
        self.assertEqual(fetcher.fetch(self.home), fetcher.State.READY)
        self.assertEqual(self.binary.read_bytes(), b"retained")
        self.assertFalse(self.receipt.exists())

    def test_client_appearing_while_the_receipt_is_staged_is_kept(self):
        finish = fetcher.finish

        def finish_receipt(output, mode):
            finish(output, mode)
            if mode == 0o644:
                self.binary.write_bytes(b"retained")
                self.binary.chmod(0o700)

        with mock.patch.object(fetcher, "finish", finish_receipt):
            self.assertEqual(fetcher.fetch(self.home), fetcher.State.READY)
        self.assertEqual(self.binary.read_bytes(), b"retained")
        self.assertFalse(self.receipt.exists())

    def test_two_fetchers_download_only_once(self):
        with ThreadPoolExecutor(2) as pool:
            results = list(pool.map(fetcher.fetch, (self.home, self.home), timeout=10))
        self.assertEqual(results, [fetcher.State.READY] * 2)
        self.assertEqual(self.opener.open.call_count, 2)

    def test_replace_leaf_symlink_without_following_it(self):
        self.parent.mkdir(parents=True)
        target = self.home / "outside"
        target.write_bytes(b"target")
        target.chmod(0o755)
        self.binary.symlink_to(target)
        self.assertEqual(fetcher.fetch(self.home), fetcher.State.READY)
        self.assertFalse(self.binary.is_symlink())
        self.assertEqual(self.binary.read_bytes(), CLIENT)
        self.assertEqual(target.read_bytes(), b"target")

    def test_refuse_intermediate_symlink(self):
        target = self.home / "outside"
        target.mkdir()
        (self.home / ".local").symlink_to(target)
        self.fails(fetcher.State.DISK)
        self.opener.open.assert_not_called()
        self.assertEqual(list(target.iterdir()), [])

    def test_refuse_directory_leaf(self):
        self.binary.mkdir(parents=True)
        self.fails(fetcher.State.DISK)
        self.opener.open.assert_not_called()
        self.assertTrue(self.binary.is_dir())

    def test_disk_full_leaves_old_leaf_and_no_record(self):
        self.parent.mkdir(parents=True)
        self.binary.touch()
        with mock.patch.object(fetcher.os, "fsync", side_effect=OSError(errno.ENOSPC, "full")):
            self.fails(fetcher.State.DISK)
        self.assertEqual(self.binary.read_bytes(), b"")

    def test_staging_name_cannot_replace_an_existing_file(self):
        self.parent.mkdir(parents=True)
        occupied = self.parent / ".steam.unchanged"
        occupied.write_bytes(b"another file")
        with mock.patch.object(fetcher.secrets, "token_hex", return_value="unchanged"):
            self.assertEqual(fetcher.fetch(self.home), fetcher.State.DISK)
        self.assertEqual(occupied.read_bytes(), b"another file")
        self.assertFalse(self.binary.exists())
        self.assertFalse(self.receipt.exists())

    def test_interruption_stages_are_removed_before_retry_without_following_links(self):
        self.parent.mkdir(parents=True)
        self.receipt.parent.mkdir(parents=True)
        previous = self.parent / (".steam." + "a" * 16)
        previous.write_bytes(CLIENT)
        outside = self.home / "keep"
        outside.write_bytes(b"untouched")
        previous_receipt = self.receipt.parent / (".installer.json." + "b" * 16)
        previous_receipt.symlink_to(outside)
        similar = self.parent / (".steam." + "a" * 16 + ".save")
        similar.write_bytes(b"untouched")
        directory = self.parent / (".steam." + "c" * 16)
        directory.mkdir()

        def open_after_cleanup(url, **options):
            self.assertFalse(previous.exists())
            self.assertFalse(previous_receipt.is_symlink())
            return self.open(url, **options)

        self.opener.open.side_effect = open_after_cleanup
        self.assertEqual(fetcher.fetch(self.home), fetcher.State.READY)
        self.assertEqual(outside.read_bytes(), b"untouched")
        self.assertEqual(similar.read_bytes(), b"untouched")
        self.assertTrue(directory.is_dir())

    def test_publication_syncs_the_containing_directories_in_order(self):
        command = []
        sync = os.fsync
        replace = os.replace
        known = {self.parent: "binary", self.receipt.parent: "receipt"}

        def sync_directory(fd):
            inode = os.fstat(fd).st_ino
            for path, name in known.items():
                if path.exists() and path.stat().st_ino == inode:
                    command.append(("sync", name))
            sync(fd)

        def record_replace(source, target, **options):
            command.append(("rename", "binary" if target == "steam" else "receipt"))
            replace(source, target, **options)

        self.parent.mkdir(parents=True)
        self.receipt.parent.mkdir(parents=True)
        with (
            mock.patch.object(os, "fsync", sync_directory),
            mock.patch.object(os, "replace", record_replace),
        ):
            self.assertEqual(fetcher.fetch(self.home), fetcher.State.READY)
        self.assertEqual(
            command,
            [("rename", "binary"), ("sync", "binary"), ("rename", "receipt"), ("sync", "receipt")],
        )

    def test_publish_failure_leaves_old_leaf_and_no_record(self):
        self.parent.mkdir(parents=True)
        self.binary.write_bytes(b"nonexecutable")
        with mock.patch.object(
            fetcher.os, "replace", side_effect=OSError(errno.ENOSPC, "full")
        ) as replace:
            self.fails(fetcher.State.DISK)
        source, target = replace.call_args.args
        self.assertTrue(source.startswith(".steam."))
        self.assertEqual(target, "steam")
        self.assertEqual(
            replace.call_args.kwargs["src_dir_fd"], replace.call_args.kwargs["dst_dir_fd"]
        )
        self.assertEqual(self.binary.read_bytes(), b"nonexecutable")
        self.assertFalse(list(self.receipt.parent.iterdir()))

    def test_receipt_directory_link_is_refused(self):
        target = self.home / "outside"
        target.mkdir()
        self.receipt.parent.parent.mkdir(parents=True)
        self.receipt.parent.symlink_to(target)
        self.fails(fetcher.State.DISK)
        self.assertFalse(self.binary.exists())
        self.assertEqual(list(target.iterdir()), [])

    def test_transport_states(self):
        for error, state in (
            (URLError(socket.gaierror()), fetcher.State.OFFLINE),
            (
                URLError(ConnectionRefusedError(errno.ECONNREFUSED, "refused")),
                fetcher.State.OFFLINE,
            ),
            (URLError(ssl.SSLCertVerificationError()), fetcher.State.TLS),
            (TimeoutError(), fetcher.State.SERVER),
            (Response(b"unavailable", status=503), fetcher.State.SERVER),
            (Response(b"missing", status=404), fetcher.State.OFFER_CHANGED),
        ):
            with self.subTest(state=state):
                self.answers[fetcher.MANIFEST] = error
                self.fails(state)

    def test_invalid_manifest_states(self):
        for body in (
            b"<html>",
            b"\xff",
            manifest(self.payload, name="../" + PACKAGE),
            manifest(self.payload).replace(b'"version"', b'"wrong"'),
            manifest(self.payload, sha="short"),
            manifest(self.payload, size=0),
            manifest(self.payload).replace(b'"sha2"', b'"size"'),
        ):
            with self.subTest(body=body):
                self.opener.open.reset_mock()
                self.answers[fetcher.MANIFEST] = Response(body)
                self.fails(fetcher.State.SERVER)
                self.assertEqual(self.opener.open.call_count, 1)
        self.assertFalse(self.binary.exists())

    def test_well_formed_manifest_that_offers_a_different_entry(self):
        for body in (
            manifest(self.payload, key="changed"),
            manifest(self.payload, name="different.zip"),
            manifest(self.payload).replace(b'"steamrt64"', b'"other-platform"', 1),
        ):
            with self.subTest(body=body):
                self.opener.open.reset_mock()
                self.answers[fetcher.MANIFEST] = Response(body)
                self.fails(fetcher.State.OFFER_CHANGED)
                self.assertEqual(self.opener.open.call_count, 1)

    def test_manifest_with_signature_objects_uses_only_the_primary_entry(self):
        body = manifest(self.payload)
        body = body.replace(b" } }", b' "zipvz" "unused" "sha2vz" "unused" } }')
        self.answers[fetcher.MANIFEST] = Response(
            body + b'\n"kvsign2" { "sample" "synthetic-one" }'
            b'\n"kvsignatures" { "sample" "synthetic-two" }\n'
        )
        self.assertEqual(fetcher.fetch(self.home), fetcher.State.READY)
        self.assertEqual(self.binary.read_bytes(), CLIENT)
        self.assertEqual(
            json.loads(self.receipt.read_bytes())["package_sha256"], digest(self.payload)
        )

    def test_malformed_or_ambiguous_manifest_trailers_are_refused(self):
        for trailer in (
            b" garbage",
            b' "kvsign2" "not-an-object"',
            b' "kvsign2" { "key" "value"',
            b' "kvsign2" { "key" "one" "key" "two" }',
            b' "kvsign2" {} "kvsign2" {}',
            b' "steamrt64" {}',
            b' "kvsign2" {} "',
        ):
            with self.subTest(trailer=trailer):
                self.opener.open.reset_mock()
                self.answers[fetcher.MANIFEST] = Response(manifest(self.payload) + trailer)
                self.fails(fetcher.State.SERVER)
                self.assertEqual(self.opener.open.call_count, 1)

    def test_initial_url_requires_https(self):
        with mock.patch.object(fetcher, "CDN", "http://example.invalid"):
            self.fails(fetcher.State.OFFER_CHANGED)
        self.opener.open.assert_not_called()

    def test_redirect_passes_through_urllib_without_reading_the_body(self):
        base = fetcher.CDN

        class LocalResponses(HTTPSHandler):
            def https_open(self, req):
                response = replies.pop(0)
                response.url = req.full_url
                return response

        redirect = Response(b"ignored", status=302, location="/next")
        final = Response(b"manifest")
        replies = [redirect, final]
        opener = build_opener(fetcher.RawHTTPStatus(), LocalResponses())
        output = io.BytesIO()
        fetcher.request(opener, "fixture", 16, output)
        self.assertEqual(output.getvalue(), b"manifest")
        self.assertEqual(final.url, base + "/next")
        self.assertEqual(redirect.read_sizes, [])
        self.assertTrue(redirect.closed)

    def test_redirect_requires_https_and_same_origin(self):
        for url in (
            fetcher.CDN.replace("https:", "http:") + "/target",
            "https://example.invalid/target",
            "https://[bad",
            "/bad path",
            "/café",
            "",
        ):
            with self.subTest(url=url):
                self.opener.open.reset_mock()
                redirect = Response(b"ignored", status=302, location=url)
                self.answers[fetcher.MANIFEST] = redirect
                self.fails(fetcher.State.OFFER_CHANGED)
                self.assertEqual(self.opener.open.call_count, 1)
                self.assertEqual(redirect.read_sizes, [])
                self.assertTrue(redirect.closed)

    def test_redirect_loop_has_a_fixed_limit(self):
        redirects = []

        def respond(*args, **kwargs):
            response = Response(b"ignored", status=308, location="/loop")
            redirects.append(response)
            return response

        self.opener.open.side_effect = respond
        self.fails(fetcher.State.OFFER_CHANGED)
        self.assertEqual(len(redirects), fetcher.MAX_REDIRECTS + 1)
        self.assertTrue(all(response.closed and not response.read_sizes for response in redirects))

    def test_result_url_checked_before_body(self):
        response = Response(b"body", url="http://example.invalid")
        self.answers[fetcher.MANIFEST] = response
        self.fails(fetcher.State.OFFER_CHANGED)
        self.assertEqual(response.read_sizes, [])

    def test_a_missing_package_is_an_offer_change(self):
        self.answers[PACKAGE] = Response(b"gone", status=410)
        self.fails(fetcher.State.OFFER_CHANGED)
        self.assertFalse(self.binary.exists())

    def test_declared_manifest_cap_checked_before_reading(self):
        response = Response(b"body", fetcher.MAX_MANIFEST + 1)
        self.answers[fetcher.MANIFEST] = response
        self.fails(fetcher.State.CHECK_FAILED)
        self.assertEqual(response.read_sizes, [])

    def test_undeclared_manifest_capped_while_reading(self):
        response = Response(b"a" * 64)
        self.answers[fetcher.MANIFEST] = response
        with mock.patch.object(fetcher, "MAX_MANIFEST", 8):
            self.fails(fetcher.State.CHECK_FAILED)
        self.assertEqual(response.read_sizes, [9])

    def test_package_size_cap_checked_before_request(self):
        self.answers[fetcher.MANIFEST] = Response(
            manifest(self.payload, size=fetcher.MAX_PACKAGE + 1)
        )
        self.fails(fetcher.State.OFFER_CHANGED)
        self.assertEqual(self.opener.open.call_count, 1)

    def test_declared_package_size_checked_before_reading(self):
        for length in (len(self.payload) - 1, len(self.payload) + 1):
            with self.subTest(length=length):
                self.answers[fetcher.MANIFEST] = Response(manifest(self.payload))
                response = Response(self.payload, length)
                self.answers[PACKAGE] = response
                self.fails(fetcher.State.CHECK_FAILED)
                self.assertEqual(response.read_sizes, [])

    def test_actual_package_size_checked_before_zip(self):
        for data in (self.payload[:-1], self.payload + b"x"):
            with self.subTest(size=len(data)), mock.patch.object(fetcher, "unpack") as unpack:
                self.answers[fetcher.MANIFEST] = Response(manifest(self.payload, sha=digest(data)))
                self.answers[PACKAGE] = Response(data)
                self.fails(fetcher.State.CHECK_FAILED)
                unpack.assert_not_called()

    def test_digest_checked_before_zip(self):
        self.answers[fetcher.MANIFEST] = Response(manifest(self.payload, sha="0" * 64))
        with mock.patch.object(fetcher, "unpack") as unpack:
            self.fails(fetcher.State.CHECK_FAILED)
            unpack.assert_not_called()

    def bad_zip(self, data):
        self.answers[fetcher.MANIFEST] = Response(manifest(data))
        self.answers[PACKAGE] = Response(data)
        self.fails(fetcher.State.CHECK_FAILED)
        self.assertFalse(self.binary.exists())

    def test_requires_one_member_with_exact_name(self):
        for entries in (
            (),
            (("steam", CLIENT),),
            ((fetcher.MEMBER, CLIENT), ("also", CLIENT)),
            ((fetcher.MEMBER, CLIENT), (fetcher.MEMBER, CLIENT)),
        ):
            with self.subTest(entries=entries):
                self.bad_zip(archive(*entries))

    def test_member_size_checked_before_opening(self):
        data = archive((fetcher.MEMBER, CLIENT))
        with (
            mock.patch.object(fetcher, "MAX_MEMBER", len(CLIENT) - 1),
            mock.patch.object(
                zipfile.ZipFile, "open", side_effect=AssertionError("ZIP member opened")
            ) as opening,
        ):
            self.bad_zip(data)
            opening.assert_not_called()

    def test_zip_symlink_and_bad_zip_are_rejected(self):
        member = zipfile.ZipInfo(fetcher.MEMBER)
        member.create_system = 3
        member.external_attr = (stat.S_IFLNK | 0o777) << 16
        self.bad_zip(archive((member, CLIENT)))
        self.bad_zip(b"invalid zip")

    def test_member_must_be_little_endian_64_bit_x86_elf(self):
        for offset in (0, 4, 5, 6, 16, 18):
            with self.subTest(offset=offset):
                wrong = CLIENT[:offset] + b"\0" + CLIENT[offset + 1 :]
                self.bad_zip(archive((fetcher.MEMBER, wrong)))


if __name__ == "__main__":
    unittest.main()
