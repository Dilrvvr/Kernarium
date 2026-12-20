#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The x86-64 LTP producer fetches in one step, builds offline, and publishes only a verified image.

The tests run `build.sh` itself, from a copy whose `PATH` line and index digest
are the only edits, against fake `debootstrap`, `git`, `chroot`, `unshare`,
`mount`, `mountpoint`, `umount`, `mkfs.erofs` and `sudo` first on `PATH`, and
assert the exit status, the messages and the order of the tools' calls.
"""

from __future__ import annotations

import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOTFS = pathlib.Path(__file__).resolve().parents[3] / "tools/rootfs"
PRODUCER = ROOTFS / "ltp-x86_64"
README = (PRODUCER / "README.md").read_text(encoding="utf-8")
SCRIPT = (PRODUCER / "build.sh").read_text(encoding="utf-8")
RELEASE = (ROOTFS / "ltp-release.env").read_text(encoding="utf-8")
INDEX = "-----BEGIN PGP SIGNED MESSAGE-----\nfixture index\n"
SNAPSHOT_MIRROR = re.compile(r"^https://snapshot\.debian\.org/archive/debian/[0-9]{8}T[0-9]{6}Z$")

# One script serves every fake tool: it acts on the name it is called by and on
# the scenario in state.json beside it, and it logs each call and whether it ran
# in a new network namespace.
FAKE = r"""#!{python}
import json
import os
import shutil
import sys
import tarfile
from pathlib import Path

here = Path(__file__).resolve().parent
tool = Path(sys.argv[0]).name
args = sys.argv[1:]
state = json.loads((here / "state.json").read_text())
offline = os.environ.get("FAKE_OFFLINE") == "1"
with (here / "log").open("a") as log:
    log.write(json.dumps([tool, args, offline]) + "\n")
marks = here / "mounted"
marks.mkdir(exist_ok=True)


def mark(target):
    return marks / target.replace("/", "_")


def check_build_root(root):
    mtab = root / "etc/mtab"
    if not mtab.is_symlink() or os.readlink(mtab) != "../proc/self/mounts":
        sys.exit("the mount table is not linked")
    for name in ("proc", "sys", "dev"):
        if not mark(str(root / name)).exists():
            sys.exit(name + " is not mounted in the chroot")
    if not (root / "usr/src/ltp/Makefile").is_file():
        sys.exit("the release source is not in the chroot")


if tool == "uname":
    print({"-s": "Linux", "-m": "x86_64"}[args[0]])
elif tool == "sudo":
    if args[:1] == ["-n"]:
        args = args[1:]
    os.execvp(args[0], args)
elif tool == "unshare":
    if args[0] != "--net":
        sys.exit("unshare without a new network namespace")
    os.environ["FAKE_OFFLINE"] = "1"
    os.execvp(args[1], args[1:])
elif tool == "mv":
    if args[:3] != ["-T", "-n", "--"]:
        sys.exit("mv must not replace")
    if not os.path.lexists(args[4]):
        shutil.move(args[3], args[4])
elif tool == "mount":
    mark(args[-1]).write_text("")
elif tool == "umount":
    mark(args[-1]).unlink(missing_ok=True)
elif tool == "mountpoint":
    sys.exit(0 if mark(args[-1]).exists() else 1)
elif tool == "git":
    if args[0] == "clone":
        destination = Path(args[-1])
        destination.mkdir()
        (destination / "Makefile").write_text("all:\n")
        (here / "cloned-tag").write_text(args[args.index("--branch") + 1])
    else:
        print(state.get("commit", state["pinned_commit"]))
elif tool == "debootstrap":
    options = {a.split("=", 1)[0]: a.split("=", 1)[1] for a in args if a.startswith("--") and "=" in a}
    target = Path(args[-2])
    if "--make-tarball" in options:
        if offline:
            sys.exit("the download needs a network")
        lists = target / "var/lib/apt/lists"
        lists.mkdir(parents=True)
        index = state.get("index", {index!r})
        (lists / "snapshot.debian.org_archive_debian_X_dists_trixie_InRelease").write_text(index)
        (lists / "snapshot.debian.org_archive_debian_X_dists_trixie_Release").write_text("release")
        (target / "var/cache/apt/archives").mkdir(parents=True)
        (target / "var/cache/apt/archives/pkg.deb").write_text("deb")
        with tarfile.open(options["--make-tarball"], "w") as archive:
            archive.add(target / "var", arcname="var")
        shutil.rmtree(target)
    elif "--unpack-tarball" in options:
        if not offline:
            sys.exit("the unpack must run without a network")
        if not Path(options["--unpack-tarball"]).is_file():
            sys.exit("no tarball")
        for name in ("etc", "usr/bin", "var/log", "var/lib/apt/lists", "var/cache/apt", "tmp", "run"):
            (target / name).mkdir(parents=True, exist_ok=True)
        (target / "var/log/dpkg.log").write_text("log")
        (target / "var/lib/apt/lists/x").write_text("x")
        (target / "etc/machine-id").write_text("id")
        header = bytearray(64)
        header[0:7] = b"\x7fELF\x02\x01\x01"
        header[18:20] = int(state.get("elf_machine", 62)).to_bytes(2, "little")
        (target / "usr/bin/tool").write_bytes(bytes(header))
    else:
        sys.exit("debootstrap must either download or unpack")
elif tool == "chroot":
    root, command = Path(args[0]), args[1:]
    if command[0] == "/bin/bash":
        if not offline:
            sys.exit("the LTP build must run without a network")
        check_build_root(root)
        if state.get("build_fails"):
            sys.exit(1)
        version = state.get("installed", (here / "cloned-tag").read_text())
        (root / "opt/ltp").mkdir(parents=True)
        (root / "opt/ltp/Version").write_text(version + "\n")
    elif command[:2] == ["dpkg", "--audit"]:
        print(state.get("audit", ""), end="")
    elif command[0] == "dpkg-query":
        print("bash\t5.2\ncoreutils\t9.7")
    elif command[0] != "apt-get":
        sys.exit("unexpected chroot command " + command[0])
elif tool == "mkfs.erofs":
    Path(args[-2]).write_text("erofs image")
else:
    sys.exit("unexpected tool " + tool)
"""

TOOLS = (
    "uname",
    "sudo",
    "unshare",
    "mv",
    "mount",
    "umount",
    "mountpoint",
    "git",
    "debootstrap",
    "chroot",
    "mkfs.erofs",
)


def release_value(text: str, name: str) -> str:
    match = re.search(rf"^{name}=(\S+)$", text, re.MULTILINE)
    assert match is not None, name
    return match.group(1)


@unittest.skipIf(os.geteuid() == 0, "the producer refuses to run as root")
class ProducerCase(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.path = pathlib.Path(self.directory.name).resolve()
        self.fakes = self.path / "fakes"
        self.fakes.mkdir()
        script = self.fakes / "fake.py"
        text = FAKE.replace("{python}", sys.executable).replace("{index!r}", repr(INDEX))
        script.write_text(text, encoding="utf-8")
        script.chmod(0o755)
        for tool in TOOLS:
            os.symlink("fake.py", self.fakes / tool)
        os.symlink(sys.executable, self.fakes / "python3")
        self.state: dict = {"pinned_commit": release_value(RELEASE, "LTP_COMMIT")}
        self.install(RELEASE)
        self.out = self.path / "out"
        self.output = self.out / "ltp.erofs"
        self.work = self.path / "work"

    def install(self, release: str) -> None:
        """Copy the producer beside the files it reads, with its PATH and index digest edited."""
        tree = self.path / "tree"
        shutil.rmtree(tree, ignore_errors=True)
        (tree / "ltp-x86_64").mkdir(parents=True)
        (tree / "x86_64-desktop").mkdir()
        shutil.copy(ROOTFS / "producer.sh", tree)
        shutil.copy(ROOTFS / "x86_64-desktop/verify-elf.py", tree / "x86_64-desktop")
        (tree / "ltp-release.env").write_text(release, encoding="utf-8")
        path_line = re.compile(r"^PATH=\S+$", re.MULTILINE)
        pin_line = re.compile(r"^DEBIAN_INRELEASE_SHA256=[0-9a-f]{64}$", re.MULTILINE)
        self.assertEqual(len(path_line.findall(SCRIPT)), 1)
        self.assertEqual(len(pin_line.findall(SCRIPT)), 1)
        search = f"PATH={self.fakes}:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
        digest = hashlib.sha256(INDEX.encode()).hexdigest()
        edited = path_line.sub(search, SCRIPT)
        edited = pin_line.sub(f"DEBIAN_INRELEASE_SHA256={digest}", edited)
        self.script = tree / "ltp-x86_64/build.sh"
        self.script.write_text(edited, encoding="utf-8")
        self.script.chmod(0o755)

    def build(self, **state: object) -> subprocess.CompletedProcess:
        self.state.update(state)
        (self.fakes / "state.json").write_text(json.dumps(self.state), encoding="utf-8")
        environment = {**os.environ, "PATH": f"{self.fakes}{os.pathsep}{os.environ['PATH']}"}
        environment.pop("FAKE_OFFLINE", None)
        return subprocess.run(
            ["bash", str(self.script), "--work", str(self.work), "--output", str(self.output)],
            env=environment,
            capture_output=True,
            text=True,
            timeout=120,
            check=False,
        )

    def calls(self) -> list[tuple[str, list[str], bool]]:
        log = self.fakes / "log"
        if not log.exists():
            return []
        return [tuple(json.loads(line)) for line in log.read_text().splitlines()]

    def positions(self, tool: str, needle: str) -> list[int]:
        return [
            position
            for position, (name, args, _) in enumerate(self.calls())
            if name == tool and any(needle in arg for arg in args)
        ]

    def mounts_left(self) -> list[str]:
        return (
            sorted(os.listdir(self.fakes / "mounted")) if (self.fakes / "mounted").exists() else []
        )

    def assertNothingPublished(self, result: subprocess.CompletedProcess, message: str) -> None:
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn(message, result.stderr)
        self.assertEqual(sorted(path.name for path in self.out.iterdir()), [])


class ProducerFlowTests(ProducerCase):
    def test_a_clean_build_publishes_the_image_and_its_sidecars(self) -> None:
        result = self.build()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            sorted(path.name for path in self.out.iterdir()),
            ["ltp.erofs", "ltp.erofs.elf.tsv", "ltp.erofs.packages.tsv", "ltp.erofs.sha256"],
        )
        digest = hashlib.sha256(self.output.read_bytes()).hexdigest()
        self.assertEqual((self.out / "ltp.erofs.sha256").read_text(), f"{digest}  ltp.erofs\n")
        self.assertEqual(
            (self.out / "ltp.erofs.packages.tsv").read_text(), "bash\t5.2\ncoreutils\t9.7\n"
        )
        self.assertEqual(self.mounts_left(), [])

    def test_the_release_comes_from_the_shared_pin_file(self) -> None:
        self.assertEqual(self.build().returncode, 0)
        (position,) = self.positions("git", "clone")
        clone = self.calls()[position][1]
        self.assertEqual(clone[clone.index("--branch") + 1], release_value(RELEASE, "LTP_TAG"))
        self.assertEqual(clone[-2], release_value(RELEASE, "LTP_REPOSITORY"))

    def test_another_pin_file_changes_the_tag_the_commit_and_the_version_checked(self) -> None:
        other = RELEASE.replace(release_value(RELEASE, "LTP_TAG"), "20270101")
        other = other.replace(release_value(RELEASE, "LTP_COMMIT"), "d" * 40)
        self.install(other)
        self.state["pinned_commit"] = "d" * 40
        result = self.build()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((self.fakes / "cloned-tag").read_text(), "20270101")
        self.assertTrue(self.output.is_file())

    def test_everything_fetched_comes_first_and_the_rest_has_no_network(self) -> None:
        self.assertEqual(self.build().returncode, 0)
        calls = self.calls()
        (download,) = self.positions("debootstrap", "--make-tarball=")
        (clone,) = self.positions("git", "clone")
        (unpack,) = self.positions("debootstrap", "--unpack-tarball=")
        (build,) = self.positions("chroot", "/bin/bash")
        self.assertLess(max(download, clone), unpack)
        self.assertLess(unpack, build)
        online = [
            position
            for position, (name, args, offline) in enumerate(calls)
            if not offline and (name == "debootstrap" or (name == "chroot" and "/bin/bash" in args))
        ]
        self.assertEqual(online, [download])
        self.assertTrue(calls[unpack][2] and calls[build][2])
        mirrors = {args[-1] for name, args, _ in calls if name == "debootstrap"}
        self.assertEqual(len(mirrors), 1)
        self.assertRegex(mirrors.pop(), SNAPSHOT_MIRROR)
        include = [arg for arg in calls[download][1] if arg.startswith("--include=")]
        self.assertEqual(include, [arg for arg in calls[unpack][1] if arg.startswith("--include=")])
        self.assertEqual(len(include), 1)

    def test_proc_sys_and_dev_are_mounted_for_the_build_and_unmounted_after(self) -> None:
        # The fake chroot refuses a build without the mount table link or a mount.
        self.assertEqual(self.build().returncode, 0)
        mounts = [args[-1] for name, args, _ in self.calls() if name == "mount"]
        self.assertEqual([path.rsplit("/", 1)[1] for path in mounts], ["proc", "sys", "dev"])
        unmounts = [args[-1] for name, args, _ in self.calls() if name == "umount"]
        self.assertEqual(
            sorted(path.rsplit("/", 1)[1] for path in unmounts), ["dev", "proc", "sys"]
        )

    def test_an_index_other_than_the_pinned_one_stops_the_build_before_anything_is_unpacked(
        self,
    ) -> None:
        result = self.build(index="tampered index\n")
        self.assertNothingPublished(result, "InRelease has digest")
        self.assertEqual(self.positions("git", "clone"), [])
        self.assertEqual(self.positions("debootstrap", "--unpack-tarball="), [])

    def test_a_tag_that_is_not_the_pinned_commit_stops_the_build_before_unpacking(self) -> None:
        result = self.build(commit="b" * 40)
        self.assertNothingPublished(result, f"is not commit {release_value(RELEASE, 'LTP_COMMIT')}")
        self.assertEqual(self.positions("debootstrap", "--unpack-tarball="), [])

    def test_a_wrong_installed_version_fails_and_nothing_stays_mounted(self) -> None:
        result = self.build(installed="20260529")
        self.assertNothingPublished(result, "does not report version")
        self.assertEqual(self.mounts_left(), [])

    def test_a_build_that_fails_unmounts_through_the_exit_hook(self) -> None:
        result = self.build(build_fails=True)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertEqual(sorted(path.name for path in self.out.iterdir()), [])
        self.assertEqual(self.mounts_left(), [])
        unmounts = [args[-1] for name, args, _ in self.calls() if name == "umount"]
        self.assertEqual(
            sorted(path.rsplit("/", 1)[1] for path in unmounts), ["dev", "proc", "sys"]
        )

    def test_an_incomplete_package_state_fails_before_the_image_is_built(self) -> None:
        result = self.build(audit="bash: half-installed\n")
        self.assertNothingPublished(result, "dpkg --audit reported incomplete packages")
        self.assertEqual(self.positions("mkfs.erofs", ""), [])

    def test_a_payload_for_another_architecture_fails_before_the_image_is_built(self) -> None:
        result = self.build(elf_machine=183)
        self.assertNothingPublished(result, "non-x86 ELF payload")
        self.assertEqual(self.positions("mkfs.erofs", ""), [])

    def test_an_existing_output_is_refused_before_anything_runs(self) -> None:
        self.out.mkdir()
        self.output.write_text("earlier")
        result = self.build()
        self.assertEqual(result.returncode, 1)
        self.assertIn("refusing to replace", result.stderr)
        self.assertEqual(self.output.read_text(), "earlier")
        self.assertEqual(self.calls(), [])


class ProducerPinTests(unittest.TestCase):
    def test_the_snapshot_and_its_index_are_pinned(self) -> None:
        self.assertRegex(SCRIPT, r"(?m)^DEBIAN_SNAPSHOT=[0-9]{8}T[0-9]{6}Z$")
        self.assertRegex(SCRIPT, r"(?m)^DEBIAN_INRELEASE_SHA256=[0-9a-f]{64}$")
        self.assertRegex(
            SCRIPT, r"(?m)^DEBIAN_MIRROR=https://snapshot\.debian\.org/archive/debian/"
        )
        self.assertNotIn("deb.debian.org", SCRIPT)

    def test_the_release_pins_live_only_in_the_shared_file(self) -> None:
        self.assertRegex(release_value(RELEASE, "LTP_TAG"), r"^[0-9]{8}$")
        self.assertRegex(release_value(RELEASE, "LTP_COMMIT"), r"^[0-9a-f]{40}$")
        self.assertNotRegex(SCRIPT, r"(?m)^LTP_(TAG|COMMIT|REPOSITORY)=")

    def test_the_readme_leaves_the_release_to_the_pin_file(self) -> None:
        self.assertNotIn(release_value(RELEASE, "LTP_TAG"), README)
        self.assertIn("ltp-release.env", README)


if __name__ == "__main__":
    unittest.main()
