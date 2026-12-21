#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The arm64 LTP derivation runs against fake host tools and refuses every unverified image.

The tests call `derive.main` with fake `git`, `mount`, `umount`, `unshare`,
`chroot`, `fsck.erofs`, `dump.erofs` and `mkfs.erofs` first on `PATH`. A fake
image is a tar archive, so a "build" can change the tree in any way a real one
could, and the tests assert the exit status and what the run says.
"""

from __future__ import annotations

import contextlib
import functools
import hashlib
import importlib.util
import io
import json
import os
import pathlib
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import types
import unittest
from collections.abc import Iterator
from unittest import mock

ROOTFS = pathlib.Path(__file__).resolve().parents[3] / "tools/rootfs"
sys.path.append(str(pathlib.Path(__file__).resolve().parents[1] / "kernarium"))
import automation_shards  # noqa: E402

PRODUCER = ROOTFS / "ltp-arm64"
README = (PRODUCER / "README.md").read_text(encoding="utf-8")

# Loading the producer must not leave a bytecode cache beside it.
sys.dont_write_bytecode = True
SPEC = importlib.util.spec_from_file_location("ltp_arm64_derive", PRODUCER / "derive.py")
derive = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(derive)

TAG = "20260930"
COMMIT = "a" * 40
OLD_TAG = "20260529"
BIG = 10**15
OUTPUT = "ltp-arm64.erofs"

# Two scripts serve the fake tools; each acts on the name it is called by and on
# the scenario in the state directory beside it, and logs each call as a start
# mark followed by the name and the arguments, each ended by a NUL. The tools are
# started some three hundred times, so the simple ones are a shell script, the
# others a Python script that imports almost nothing, and the scenario is one
# small file per setting rather than a JSON document to parse.
FAKE_SHELL = r"""#!/bin/sh
here=${0%/*}
tool=${0##*/}
{
    printf '\001%s\0' "$tool"
    for argument in "$@"; do printf '%s\0' "$argument"; done
} >>"$here/log"
case $tool in
git)
    if [ "$1" = clone ]; then
        for destination; do :; done
        mkdir "$destination" && printf 'all:\n' >"$destination/Makefile"
    else
        cat "$here/state/commit"
    fi
    ;;
dump.erofs)
    printf 'Filesystem compr_algs:                       %s\n' "$(cat "$here/state/compression")"
    printf 'Filesystem inode count:                      42\n'
    printf 'Filesystem UUID:                             00000000-0000-0000-0000-000000000000\n'
    ;;
mount) ;;
umount)
    for target; do :; done
    name=${target##*/}
    if [ -f "$here/state/umount_hangs" ] && grep -qxF "$name" "$here/state/umount_hangs"; then
        exec sleep 30
    fi
    if [ -f "$here/state/umount_fails" ] && grep -qxF "$name" "$here/state/umount_fails"; then
        exit 32
    fi
    ;;
chroot) cat "$here/state/audit" ;;
*)
    echo "unexpected tool $tool" >&2
    exit 1
    ;;
esac
"""

FAKE_PYTHON = r"""#!{python} -S
import os
import sys
import time

here = os.path.dirname(os.path.realpath(__file__))
tool = os.path.basename(sys.argv[0])
args = sys.argv[1:]
join = os.path.join


def setting(name, default=None):
    try:
        with open(join(here, "state", name), encoding="utf-8") as handle:
            return handle.read()
    except FileNotFoundError:
        return default


def names(name):
    return [line for line in setting(name, "").split("\n") if line]


with open(join(here, "log"), "a", encoding="utf-8") as log:
    log.write("\x01" + "".join(word + "\0" for word in [tool, *args]))


def write(path, text):
    with open(path, "w", encoding="utf-8") as handle:
        handle.write(text)


def replace_keeping_time(path, data):
    before = os.stat(path)
    with open(path, "wb") as handle:
        handle.write(data)
    os.utime(path, ns=(before.st_atime_ns, before.st_mtime_ns))


def build(root):
    if setting("build") == "hang":
        time.sleep(120)
    if not os.path.isfile(join(root, "usr/src/ltp/Makefile")):
        sys.exit("the release source is not in the chroot")
    os.makedirs(join(root, "opt/ltp/testcases/bin"))
    write(join(root, "opt/ltp/Version"), setting("installed", "20260930") + "\n")
    write(join(root, "opt/ltp/testcases/bin/case"), "case")
    for mutation in names("mutations"):
        if mutation == "delete-home-source":
            import shutil

            shutil.rmtree(join(root, "home/uml/ltp-20260529"))
        elif mutation == "rewrite-keep-mtime":
            replace_keeping_time(join(root, "usr/bin/tool"), b"TOOL-BINARY-V2")
        elif mutation == "split-hardlink":
            import shutil

            copy = join(root, "usr/bin/hl2.copy")
            shutil.copy2(join(root, "usr/bin/hl2"), copy)
            os.unlink(join(root, "usr/bin/hl2"))
            os.rename(copy, join(root, "usr/bin/hl2"))
        elif mutation == "chmod":
            os.chmod(join(root, "etc/shadow"), 0o644)
        elif mutation == "chmod-root":
            os.chmod(root, 0o700)
        elif mutation == "add-file":
            write(join(root, "etc/new"), "new")
        elif mutation == "retarget-link":
            os.unlink(join(root, "usr/bin/alias"))
            os.symlink("other", join(root, "usr/bin/alias"))
        elif mutation == "remove-file":
            os.unlink(join(root, "etc/passwd"))
        else:
            sys.exit("unknown mutation " + mutation)


if tool == "fsck.erofs":
    extraction = [arg for arg in args if arg.startswith("--extract=")]
    if not extraction:
        sys.exit(int(setting("fsck_status", "0")))
    if setting("extract_ignores_term"):
        import signal

        signal.signal(signal.SIGTERM, signal.SIG_IGN)
    write(join(here, "extract.pid"), str(os.getpid()))
    time.sleep(int(setting("extract_sleep", "0")))
    if setting("extract_status"):
        sys.exit(int(setting("extract_status")))
    destination = extraction[0].split("=", 1)[1]
    os.makedirs(destination)
    os.execvp("tar", ["tar", "-xpf", args[-1], "-C", destination])
elif tool == "mkfs.erofs":
    if args == ["--version"]:
        print("mkfs.erofs 1.8.6")
    else:
        image, tree = args[-2], args[-1]
        drop = setting("mkfs_drop")
        if not drop:
            os.execvp("tar", ["tar", "-cf", image, "-C", tree, "."])
        import subprocess

        aside = image + ".dropped"
        os.rename(join(tree, drop), aside)
        subprocess.run(["tar", "-cf", image, "-C", tree, "."], check=True)
        os.rename(aside, join(tree, drop))
elif tool == "unshare":
    if args[:2] != ["--net", "chroot"]:
        sys.exit("the build must run in a chroot without a network")
    build(args[2])
else:
    sys.exit("unexpected tool " + tool)
"""

SHELL_TOOLS = ("git", "dump.erofs", "mount", "umount", "chroot")
PYTHON_TOOLS = ("fsck.erofs", "mkfs.erofs", "unshare")
# What a scenario sets when it says nothing, for the settings the shell tools read.
DEFAULTS = {"commit": COMMIT, "compression": "zstd", "audit": ""}


def make_source_tree(root: pathlib.Path) -> None:
    for name in (
        "proc",
        "dev",
        "usr/bin",
        "usr/src",
        "etc",
        "var/lib/dpkg",
        "home/uml/ltp-20260529",
    ):
        (root / name).mkdir(parents=True)
    (root / "opt/ltp/testcases/bin").mkdir(parents=True)
    (root / "opt/ltp/Version").write_text(OLD_TAG + "\n")
    (root / "opt/ltp/testcases/bin/old").write_text("old")
    (root / "home/uml/ltp-20260529/Makefile").write_text("old source")
    (root / "usr/bin/tool").write_text("tool-binary-v1")
    os.chmod(root / "usr/bin/tool", 0o755)
    os.symlink("tool", root / "usr/bin/alias")
    (root / "usr/bin/hl1").write_text("shared")
    os.link(root / "usr/bin/hl1", root / "usr/bin/hl2")
    (root / "etc/passwd").write_text("root:x:0:0\n")
    (root / "etc/shadow").write_text("root:*:0\n")
    os.chmod(root / "etc/shadow", 0o600)
    (root / "var/lib/dpkg/status").write_text("Package: bash\n")


@functools.cache
def source_image() -> bytes:
    """The source image of every case: the tree above as a tar archive, made once."""
    with tempfile.TemporaryDirectory() as directory:
        tree = pathlib.Path(directory) / "tree"
        tree.mkdir()
        make_source_tree(tree)
        archive = pathlib.Path(directory) / "rootfs.erofs"
        subprocess.run(["tar", "-cf", str(archive), "-C", str(tree), "."], check=True)
        return archive.read_bytes()


def sha256_of(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def tracked_names(calls: list[tuple[str, list[str]]], tool: str) -> list[str]:
    return [args[-1].rsplit("/", 1)[1] for name, args in calls if name == tool]


class DerivationCase(unittest.TestCase):
    """One fake host: a source image, a pin file and the tools on PATH."""

    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.path = pathlib.Path(self.directory.name)
        self.fakes = self.path / "fakes"
        self.fakes.mkdir()
        for name, text in (
            ("fake.sh", FAKE_SHELL),
            ("fake.py", FAKE_PYTHON.replace("{python}", sys.executable)),
        ):
            script = self.fakes / name
            script.write_text(text, encoding="utf-8")
            script.chmod(0o755)
        for tools, script in ((SHELL_TOOLS, "fake.sh"), (PYTHON_TOOLS, "fake.py")):
            for tool in tools:
                os.symlink(script, self.fakes / tool)
        self.state: dict = {}
        self.write_state()

        self.source = self.path / "rootfs.erofs"
        self.source.write_bytes(source_image())
        self.manifest = self.path / "manifest.json"
        self.pin_source()
        self.release = self.path / "ltp-release.env"
        self.write_release(TAG, COMMIT)
        self.work = self.path / "work"
        self.work.mkdir()
        self.out = self.path / "out"
        self.out.mkdir()
        self.output = self.out / OUTPUT
        self.free = mock.Mock(return_value=BIG)

        stack = contextlib.ExitStack()
        self.addCleanup(stack.close)
        search = f"{self.fakes}{os.pathsep}{os.environ['PATH']}"
        chroot = {**derive.CHROOT_ENVIRONMENT, "PATH": search}
        for name, value in (
            ("MANIFEST", self.manifest),
            ("RELEASE", self.release),
            ("CHROOT_ENVIRONMENT", chroot),
            ("POLL_SECONDS", 0.5),
        ):
            stack.enter_context(mock.patch.object(derive, name, value))
        stack.enter_context(mock.patch.object(derive, "free_bytes", self.free))
        stack.enter_context(mock.patch.object(derive.os, "geteuid", return_value=0))
        stack.enter_context(mock.patch.object(derive.platform, "system", return_value="Linux"))
        stack.enter_context(mock.patch.object(derive.platform, "machine", return_value="aarch64"))
        stack.enter_context(mock.patch.dict(os.environ, {"PATH": search}))

    def pin_source(self) -> None:
        self.manifest.write_text(
            json.dumps(
                {
                    "image": "rootfs.erofs",
                    "size": self.source.stat().st_size,
                    "sha256": sha256_of(self.source),
                }
            )
        )

    def write_state(self) -> None:
        """One file per setting, which is what the fake reads: a list is one entry per line."""
        directory = self.fakes / "state"
        shutil.rmtree(directory, ignore_errors=True)
        directory.mkdir()
        for name, value in {**DEFAULTS, **self.state}.items():
            text = "\n".join(value) if isinstance(value, list) else str(value)
            (directory / name).write_text(text, encoding="utf-8")

    def write_release(self, tag: str, commit: str) -> None:
        self.release.write_text(
            f"LTP_TAG={tag}\nLTP_COMMIT={commit}\nLTP_REPOSITORY=https://example.invalid/ltp\n"
        )

    def calls(self) -> list[tuple[str, list[str]]]:
        log = self.fakes / "log"
        if not log.exists():
            return []
        records = log.read_text(encoding="utf-8").split("\x01")[1:]
        words = [record.split("\0")[:-1] for record in records]
        return [(call[0], call[1:]) for call in words]

    def derive(self, *extra: str, **state: object) -> tuple[int, str, str]:
        """Run the producer with the scenario in ``state``; return status, stdout, stderr."""
        self.state.update(state)
        self.write_state()
        argv = [
            "--source", str(self.source),
            "--output", str(self.output),
            "--work", str(self.work),
            "--reserve-gib", "0",
            *extra,
        ]  # fmt: skip
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            status = derive.main(argv)
        return status, out.getvalue(), err.getvalue()

    def assertRefused(self, result: tuple[int, str, str], *needles: str) -> None:
        status, _, err = result
        self.assertEqual(status, 1, err)
        for needle in needles:
            self.assertIn(needle, err)
        self.assertEqual(sorted(path.name for path in self.out.iterdir()), [])

    def stage(self) -> pathlib.Path:
        return self.work / "ltp-arm64-stage"

    def extracted(self, image: pathlib.Path) -> pathlib.Path:
        root = self.path / "inspect"
        shutil.rmtree(root, ignore_errors=True)
        root.mkdir()
        subprocess.run(["tar", "-xpf", str(image), "-C", str(root)], check=True)
        return root


class ReleasePinTests(unittest.TestCase):
    def test_the_shared_release_file_names_a_tag_and_its_commit(self) -> None:
        pins = derive.read_release()
        self.assertRegex(pins["LTP_TAG"], r"^[0-9]{8}$")
        self.assertRegex(pins["LTP_COMMIT"], r"^[0-9a-f]{40}$")
        self.assertTrue(pins["LTP_REPOSITORY"].startswith("https://"))

    def test_a_release_file_without_a_full_commit_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "release.env"
            path.write_text("LTP_TAG=20260930\nLTP_COMMIT=2279d708\nLTP_REPOSITORY=https://x\n")
            with self.assertRaises(derive.DerivationError):
                derive.read_release(path)
            path.write_text("LTP_TAG=20260930\n")
            with self.assertRaises(derive.DerivationError):
                derive.read_release(path)

    def test_the_readme_names_the_selector_and_the_pin_file(self) -> None:
        self.assertIn("UML_LTP_ROOTFS", README)
        self.assertIn("ltp-release.env", README)


class InventoryTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.root = pathlib.Path(self.directory.name)
        make_source_tree(self.root)

    def test_the_root_entry_modes_links_and_targets_are_recorded(self) -> None:
        entries = derive.inventory(self.root)
        self.assertEqual(entries["."]["mode"], stat.S_IMODE(os.stat(self.root).st_mode))
        self.assertEqual(entries["usr/bin/alias"]["target"], "tool")
        self.assertEqual(entries["usr/bin/hl1"]["link_group"], "usr/bin/hl1")
        self.assertEqual(entries["usr/bin/hl2"]["link_group"], "usr/bin/hl1")
        self.assertEqual(entries["usr/bin/hl2"]["link_count"], 2)
        self.assertEqual(entries["usr/bin/hl1"]["sha256"], entries["usr/bin/hl2"]["sha256"])
        self.assertEqual(entries["etc/shadow"]["mode"], 0o600)

    def test_a_directory_time_is_not_recorded_but_a_file_time_is(self) -> None:
        before = derive.inventory(self.root)
        os.utime(self.root / "usr/bin", ns=(1, 1))
        self.assertEqual(derive.differences(before, derive.inventory(self.root)), [])
        os.utime(self.root / "etc/passwd", ns=(1, 1))
        after = derive.inventory(self.root)
        self.assertEqual(derive.differences(before, after), ["changed etc/passwd (mtime_ns)"])
        self.assertEqual(derive.differences(before, after, times=False), [])

    def test_the_replaced_path_is_the_only_one_left_out(self) -> None:
        before = derive.inventory(self.root)
        (self.root / "opt/ltp/Version").write_text("20260930\n")
        (self.root / "opt/ltp/extra").write_text("new")
        after = derive.inventory(self.root)
        self.assertEqual(derive.differences(before, after), [])
        self.assertEqual(
            derive.differences(before, after, excluded=None),
            ["changed opt/ltp/Version (mtime_ns, sha256)", "added opt/ltp/extra"],
        )

    def test_extended_attributes_are_compared_by_name_and_value(self) -> None:
        key = str(self.root / "etc/passwd")
        table = {key: {"security.capability": b"one"}}
        with (
            mock.patch.object(derive, "list_xattrs", lambda path: list(table.get(path, {}))),
            mock.patch.object(derive, "read_xattr", lambda path, name: table[path][name]),
        ):
            before = derive.inventory(self.root)
            table[key] = {"security.capability": b"two"}
            changed = ["changed etc/passwd (xattrs)"]
            self.assertEqual(derive.differences(before, derive.inventory(self.root)), changed)
            del table[key]
            self.assertEqual(derive.differences(before, derive.inventory(self.root)), changed)

    def test_owners_and_device_numbers_are_compared(self) -> None:
        device = str(self.root / "dev/null")
        numbers = {"rdev": os.makedev(1, 3), "uid": 0}
        real = os.lstat

        def lstat(path: str) -> object:
            if path != device:
                return real(path)
            return mock.Mock(
                st_mode=stat.S_IFCHR | 0o666,
                st_uid=numbers["uid"],
                st_gid=0,
                st_rdev=numbers["rdev"],
                st_nlink=1,
                st_mtime_ns=1,
                st_dev=1,
                st_ino=1,
            )

        (self.root / "dev/null").write_text("")
        with mock.patch.object(derive, "lstat", lstat):
            before = derive.inventory(self.root)
            self.assertEqual(before["dev/null"]["rdev"], [1, 3])
            numbers["rdev"] = os.makedev(1, 5)
            numbers["uid"] = 1000
            self.assertEqual(
                derive.differences(before, derive.inventory(self.root)),
                ["changed dev/null (rdev, uid)"],
            )


class SourceCheckTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.path = pathlib.Path(self.directory.name)
        self.image = self.path / "rootfs.erofs"
        self.image.write_bytes(b"not an image")
        self.manifest = self.path / "manifest.json"

    def write_manifest(self, size: int, digest: str) -> None:
        self.manifest.write_text(
            json.dumps({"image": "rootfs.erofs", "size": size, "sha256": digest})
        )

    def test_the_pinned_image_is_accepted(self) -> None:
        digest = hashlib.sha256(b"not an image").hexdigest()
        self.write_manifest(12, digest)
        self.assertEqual(derive.check_source(self.image, self.manifest), digest)

    def test_a_wrong_size_or_digest_is_refused(self) -> None:
        self.write_manifest(13, hashlib.sha256(b"not an image").hexdigest())
        with self.assertRaisesRegex(derive.DerivationError, "size"):
            derive.check_source(self.image, self.manifest)
        self.write_manifest(12, "0" * 64)
        with self.assertRaisesRegex(derive.DerivationError, "digest"):
            derive.check_source(self.image, self.manifest)


class DerivationTests(DerivationCase):
    def test_a_clean_build_publishes_the_image_and_a_receipt(self) -> None:
        status, out, err = self.derive()
        self.assertEqual(status, 0, err)
        self.assertEqual(
            sorted(path.name for path in self.out.iterdir()), [OUTPUT, OUTPUT + ".json"]
        )
        receipt = json.loads((self.out / (OUTPUT + ".json")).read_text())
        self.assertEqual(receipt["output"]["sha256"], sha256_of(self.output))
        self.assertEqual(receipt["output"]["file"], OUTPUT)
        self.assertEqual(receipt["ltp"]["tag"], TAG)
        self.assertEqual(receipt["ltp"]["commit"], COMMIT)
        self.assertEqual(receipt["ltp"]["replaced_version"], OLD_TAG)
        self.assertEqual(receipt["source"]["sha256"], sha256_of(self.source))
        self.assertEqual(json.loads(out[out.index("{") :])["sha256"], receipt["output"]["sha256"])
        root = self.extracted(self.output)
        self.assertEqual((root / "opt/ltp/Version").read_text(), TAG + "\n")
        self.assertFalse((root / "opt/ltp/testcases/bin/old").exists())
        self.assertTrue((root / "home/uml/ltp-20260529/Makefile").is_file())
        self.assertFalse((root / "usr/src/ltp").exists())
        self.assertEqual(sorted(path.name for path in self.work.iterdir()), [])

    def test_the_only_fetch_comes_first_and_the_build_has_no_network(self) -> None:
        self.assertEqual(self.derive()[0], 0)
        calls = self.calls()
        names = [name for name, _ in calls]
        self.assertEqual(names.count("git"), 2)
        self.assertEqual([args[0] for name, args in calls if name == "git"], ["clone", "-C"])
        self.assertLess(names.index("git"), names.index("fsck.erofs"))
        builds = [args for name, args in calls if name == "unshare"]
        self.assertEqual(len(builds), 1)
        self.assertEqual(builds[0][:2], ["--net", "chroot"])
        self.assertEqual(names.count("mount"), 2)
        self.assertEqual(sorted(tracked_names(calls, "umount")), ["dev", "proc"])

    def test_a_build_that_changes_the_tree_outside_ltp_is_refused_and_names_the_entry(self) -> None:
        cases = {
            "delete-home-source": "removed home/uml/ltp-20260529",
            "rewrite-keep-mtime": "changed usr/bin/tool (sha256)",
            "split-hardlink": "changed usr/bin/hl1 (link_count, link_group)",
            "chmod": "changed etc/shadow (mode)",
            "chmod-root": "changed . (mode)",
            "add-file": "added etc/new",
            "retarget-link": "changed usr/bin/alias (mtime_ns, target)",
            "remove-file": "removed etc/passwd",
        }
        for mutation, expected in cases.items():
            with self.subTest(mutation):
                shutil.rmtree(self.stage(), ignore_errors=True)
                self.assertRefused(self.derive(mutations=[mutation]), expected)

    def test_a_split_hard_link_names_both_halves(self) -> None:
        result = self.derive(mutations=["split-hardlink"])
        self.assertRefused(result, "changed usr/bin/hl1", "changed usr/bin/hl2")

    def test_a_wrong_installed_release_or_an_incomplete_package_is_refused(self) -> None:
        self.assertRefused(self.derive(installed=OLD_TAG), "reports 20260529, not 20260930")
        shutil.rmtree(self.stage())
        result = self.derive(installed=TAG, audit="bash: half-installed\n")
        self.assertRefused(result, "dpkg --audit")

    def test_a_tag_that_is_not_the_pinned_commit_is_refused_before_the_extraction(self) -> None:
        self.assertRefused(self.derive(commit="b" * 40), f"is not commit {COMMIT}")
        self.assertNotIn("fsck.erofs", [name for name, _ in self.calls()])

    def test_every_input_is_checked_before_anything_is_fetched_or_extracted(self) -> None:
        self.source.write_bytes(self.source.read_bytes() + b"x")
        self.assertRefused(self.derive(), "not the pinned")
        self.assertEqual(self.calls(), [])
        self.assertFalse(self.stage().exists())
        self.pin_source()
        self.assertRefused(self.derive(compression="lz4hc"), "not compressed with zstd")
        self.assertNotIn("git", [name for name, _ in self.calls()])
        self.assertFalse(self.stage().exists())

    def test_a_host_that_is_not_native_arm64_linux_or_not_root_is_refused(self) -> None:
        with mock.patch.object(derive.platform, "machine", return_value="x86_64"):
            self.assertRefused(self.derive(), "native arm64 Linux")
        self.assertEqual(self.calls(), [])
        self.assertFalse(self.stage().exists())
        with mock.patch.object(derive.os, "geteuid", return_value=1000):
            self.assertRefused(self.derive(), "need root")

    def test_an_existing_output_is_never_replaced(self) -> None:
        self.output.write_bytes(b"earlier")
        status, _, err = self.derive()
        self.assertEqual(status, 1)
        self.assertIn("refusing to replace", err)
        self.assertEqual(self.output.read_bytes(), b"earlier")
        self.assertEqual(self.calls(), [])
        (self.out / (OUTPUT + ".json")).write_text("{}")
        self.assertEqual(self.derive()[0], 1)
        self.assertEqual((self.out / (OUTPUT + ".json")).read_text(), "{}")
        self.assertEqual(self.output.read_bytes(), b"earlier")

    def test_an_output_inside_the_stage_is_refused_before_the_stage_exists(self) -> None:
        self.output = self.stage() / OUTPUT
        status, _, err = self.derive()
        self.assertEqual(status, 1)
        self.assertIn("lies inside the stage", err)
        self.assertEqual(self.calls(), [])
        self.assertFalse(self.stage().exists())

    def test_a_stage_left_behind_is_not_reused(self) -> None:
        self.stage().mkdir()
        self.assertRefused(self.derive(), "refusing to reuse")
        self.assertEqual(self.calls(), [])

    def test_the_free_space_is_checked_before_and_after_the_extraction(self) -> None:
        self.free.return_value = 0
        self.assertRefused(self.derive(), "too little free space")
        self.assertNotIn("fsck.erofs", [name for name, _ in self.calls()])
        self.free.return_value = BIG
        self.free.side_effect = [BIG, 0]
        self.assertRefused(self.derive("--reserve-gib", "1"), "left less than")

    def test_a_failed_unmount_fails_the_run_after_all_unmounts_were_tried(self) -> None:
        self.assertRefused(self.derive(umount_fails=["dev"]), "stayed mounted")
        self.assertEqual(tracked_names(self.calls(), "umount"), ["dev", "proc"])

    def test_an_unmount_that_hangs_is_given_up_and_the_others_are_still_tried(self) -> None:
        with mock.patch.object(derive, "QUICK_TIMEOUT", 1):
            self.assertRefused(self.derive(umount_hangs=["dev"]), "stayed mounted")
        self.assertEqual(tracked_names(self.calls(), "umount"), ["dev", "proc"])

    def test_a_build_that_never_ends_is_stopped_and_unmounted(self) -> None:
        with mock.patch.object(derive, "BUILD_TIMEOUT", 1):
            self.assertRefused(self.derive(build="hang"), "did not finish within 1 s")
        self.assertEqual(tracked_names(self.calls(), "umount"), ["dev", "proc"])

    def test_an_image_that_does_not_hold_the_verified_tree_is_not_published(self) -> None:
        self.assertRefused(
            self.derive(mkfs_drop="usr/bin/tool"),
            "differ between the source image and the new image",
            "removed usr/bin/tool",
        )
        shutil.rmtree(self.stage())
        self.assertRefused(
            self.derive(mkfs_drop="opt/ltp/Version"),
            "differ between the verified tree and the new image",
            "removed opt/ltp/Version",
        )

    def test_an_image_that_fails_its_check_is_not_published(self) -> None:
        self.assertRefused(self.derive(fsck_status=1))

    def test_the_receipt_is_published_before_the_image_and_neither_replaces(self) -> None:
        links = []
        real = os.link

        def link(source: str, destination: str, **keywords: object) -> None:
            links.append(pathlib.Path(destination).name)
            real(source, destination, **keywords)

        with mock.patch.object(derive.os, "link", link):
            self.assertEqual(self.derive()[0], 0)
        self.assertEqual(links, [OUTPUT + ".json", OUTPUT])

    def test_a_failure_in_either_publication_step_leaves_nothing_behind(self) -> None:
        real = os.link

        def failing_link(name: str):
            def link(source: str, destination: str, **keywords: object) -> None:
                if pathlib.Path(destination).name == name:
                    raise OSError("interrupted")
                real(source, destination, **keywords)

            return link

        for failing in (OUTPUT + ".json", OUTPUT):
            with self.subTest(failing):
                shutil.rmtree(self.stage(), ignore_errors=True)
                with mock.patch.object(derive.os, "link", failing_link(failing)):
                    self.assertRefused(self.derive(), "interrupted")

    def test_a_receipt_without_an_image_is_an_interrupted_publication_and_is_replaced(self) -> None:
        (self.out / (OUTPUT + ".json")).write_text("{}")
        self.assertEqual(self.derive()[0], 0)
        receipt = json.loads((self.out / (OUTPUT + ".json")).read_text())
        self.assertEqual(receipt["output"]["file"], OUTPUT)


class PublicationTests(DerivationCase):
    def receipt(self) -> dict:
        return {"output": {}}

    def test_publication_refuses_to_replace_an_image_or_its_receipt(self) -> None:
        temporary = self.out / ".pending"
        temporary.write_bytes(b"new image")
        self.output.write_bytes(b"earlier")
        (self.out / (OUTPUT + ".json")).write_text("{}")
        with self.assertRaisesRegex(derive.DerivationError, "refusing to replace"):
            derive.publish(self.output, self.receipt(), temporary)
        self.assertEqual(self.output.read_bytes(), b"earlier")
        self.assertEqual((self.out / (OUTPUT + ".json")).read_text(), "{}")
        self.output.unlink()
        derive.publish(self.output, self.receipt(), temporary)
        self.assertEqual(self.output.read_bytes(), b"new image")
        with self.assertRaisesRegex(derive.DerivationError, "refusing to replace"):
            derive.publish(self.output, self.receipt(), temporary)
        self.assertEqual(
            sorted(path.name for path in self.out.iterdir()), [".pending", OUTPUT, OUTPUT + ".json"]
        )


class KeptTreeTests(DerivationCase):
    def keep(self) -> None:
        status, out, err = self.derive("--tree-only")
        self.assertEqual(status, 0, err)
        self.assertIn("verified tree kept", out)
        self.assertEqual(list(self.out.iterdir()), [])

    def test_a_kept_tree_makes_the_same_image_a_build_would(self) -> None:
        self.keep()
        status, _, err = self.derive("--from-tree")
        self.assertEqual(status, 0, err)
        self.assertEqual((self.extracted(self.output) / "opt/ltp/Version").read_text(), TAG + "\n")
        self.assertEqual([name for name, _ in self.calls()].count("unshare"), 1)

    def test_a_kept_tree_that_changed_is_refused_and_names_the_entry(self) -> None:
        edits = {
            "usr/bin/tool": lambda path: path.write_text("tampered-binary"),
            "opt/ltp/testcases/bin/case": lambda path: path.write_text("tampered"),
            "etc/shadow": lambda path: os.chmod(path, 0o644),
            "etc/passwd": lambda path: path.unlink(),
            "etc/extra": lambda path: path.write_text("extra"),
        }
        for name, edit in edits.items():
            with self.subTest(name):
                shutil.rmtree(self.stage(), ignore_errors=True)
                self.keep()
                edit(self.stage() / "root" / name)
                result = self.derive("--from-tree")
                self.assertRefused(result, "changed since it was verified", name)

    def test_a_kept_tree_bound_to_other_pins_or_another_source_is_refused(self) -> None:
        self.keep()
        self.write_release(TAG, "c" * 40)
        self.assertRefused(self.derive("--from-tree"), "other LTP pins")
        self.write_release("20270101", COMMIT)
        self.assertRefused(self.derive("--from-tree"), "other LTP pins")
        self.write_release(TAG, COMMIT)
        self.source.write_bytes(self.source.read_bytes() + b"x")
        self.pin_source()
        self.assertRefused(self.derive("--from-tree"), "another source image")

    def test_a_rewritten_inventory_or_tree_record_is_refused(self) -> None:
        self.keep()
        inventory = self.stage() / "tree.inventory"
        lines = inventory.read_text().splitlines()
        inventory.write_text("\n".join(lines[:-1]) + "\n")
        self.assertRefused(self.derive("--from-tree"), "does not match tree.json")
        (self.stage() / "tree.json").write_text("not json")
        self.assertRefused(self.derive("--from-tree"), "holds no verified tree")

    def test_a_missing_tree_is_refused(self) -> None:
        self.assertRefused(self.derive("--from-tree"), "holds no verified tree")

    def test_the_two_phase_options_exclude_each_other(self) -> None:
        with self.assertRaises(SystemExit):
            self.derive("--tree-only", "--from-tree")


class ExtractionTests(DerivationCase):
    def stuck(self, **state: object) -> pathlib.Path:
        self.state.update(extract_sleep=60, **state)
        self.write_state()
        return self.path / "target"

    def started(self) -> bool:
        return (self.fakes / "extract.pid").exists()

    def alive(self) -> bool:
        pid = int((self.fakes / "extract.pid").read_text())
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return False
        return True

    @contextlib.contextmanager
    def deadline_passes_once_started(self) -> Iterator[None]:
        """Run the extraction's clock an hour ahead from the moment the fake has started.

        The deadline is then met as soon as the extraction runs, however long the
        host takes to start the fake, and the test waits for no wall time.
        """
        clock = types.SimpleNamespace(
            monotonic=lambda: time.monotonic() + (3600 if self.started() else 0)
        )
        with (
            mock.patch.object(derive, "time", clock),
            mock.patch.object(derive, "POLL_SECONDS", 0.05),
        ):
            yield

    def test_an_extraction_past_its_deadline_is_ended(self) -> None:
        target = self.stuck()
        started = time.monotonic()
        with (
            self.deadline_passes_once_started(),
            self.assertRaisesRegex(derive.DerivationError, "in time"),
        ):
            derive.extract(self.source, target, 0, timeout=60)
        self.assertLess(time.monotonic() - started, 30)
        self.assertFalse(self.alive())

    def test_an_extraction_that_ignores_termination_is_killed(self) -> None:
        target = self.stuck(extract_ignores_term=True)
        started = time.monotonic()
        with (
            mock.patch.object(derive, "TERMINATE_GRACE", 0.2),
            self.deadline_passes_once_started(),
            self.assertRaisesRegex(derive.DerivationError, "in time"),
        ):
            derive.extract(self.source, target, 0, timeout=60)
        self.assertLess(time.monotonic() - started, 30)
        self.assertFalse(self.alive())

    def test_an_extraction_that_runs_the_host_out_of_space_is_ended(self) -> None:
        target = self.stuck()
        self.free.side_effect = lambda path: 0 if self.started() else BIG
        with (
            mock.patch.object(derive, "POLL_SECONDS", 0.05),
            self.assertRaisesRegex(derive.DerivationError, "would leave less than"),
        ):
            derive.extract(self.source, target, 1 << 30, timeout=60)
        self.assertFalse(self.alive())

    def test_an_extraction_that_fails_is_reported(self) -> None:
        self.state.update(extract_status=3)
        self.write_state()
        with self.assertRaises(subprocess.CalledProcessError):
            derive.extract(self.source, self.path / "target", 0)


if __name__ == "__main__":
    automation_shards.main()
