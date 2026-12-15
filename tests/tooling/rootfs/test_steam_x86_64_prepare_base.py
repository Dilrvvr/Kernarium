#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the Deckarium roots' preparation script against stub tools.

The stubs stand in for sudo, mmdebstrap, tar's compressor, chroot and the
chroot runner, so the script's own logic runs on a synthetic root: how the
builder root gets the host's resolver, what its archive holds afterwards, and
when the base root is rebuilt.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import hashlib
import os
from pathlib import Path
import shutil
import stat
import subprocess
import tarfile
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[3]
SCRIPT = ROOT / "tools/rootfs/steam-x86_64/prepare-base.sh"
POLICY = "a" * 64
IMAGE_LINK = "../run/systemd/resolve/stub-resolv.conf"
HOST_NAMESERVER = "nameserver 192.0.2.53"
SOURCES = [
    "deb [check-valid-until=no] http://snapshot.test/debian/ trixie main",
    "deb [check-valid-until=no] http://snapshot.test/debian-security/ trixie-security main",
    "deb [check-valid-until=no] http://snapshot.test/debian/ trixie-backports main",
]
INDEX_NAME = "snapshot.test_debian_dists_trixie_InRelease"
INDEX_CONTENT = b"pinned index\n"
EXTRA_INRELEASE = "extra.test_debian_dists_trixie_InRelease"
EXTRA_RELEASE = "extra.test_debian_dists_trixie_Release"
# What the base root must provide, as the script's own check lists it.
COMMANDS = (
    "agetty blkid e2fsck getent ldconfig ldd locale-gen mkfs.ext4 mount mountpoint passwd pgrep "
    "python3 runuser sudo systemctl timeout udevadm useradd usermod"
).split()

STUBS = {
    "sudo": """#!/bin/sh
[ "$1" = -n ] && shift
exec "$@"
""",
    # The compressor is not what is under test: the archive stays a plain tar.
    "tar": """#!/bin/sh
for argument; do
  shift
  [ "$argument" = --zstd ] || set -- "$@" "$argument"
done
exec "$REAL_TAR" "$@"
""",
    "mmdebstrap": """#!/bin/sh
for argument; do
  printf 'arg:%s\\n' "$argument"
  case "$argument" in
    --setup-hook=*) setup_hook=${argument#*=} ;;
    --skip=update) skip_update=1 ;;
  esac
done >> "$STUB_LOG"
while [ "$1" != trixie ]; do shift; done
target=$2
[ "$skip_update" = 1 ] || exit 98
mkdir -p "$target"
if [ -n "$setup_hook" ]; then
  MMDEBSTRAP_APT_CONFIG=/dev/null STUB_PHASE=base sh -ec "$setup_hook" sh "$target" || exit "$?"
fi
echo 'install base' >> "$STUB_LOG"
mkdir -p "$target/etc" "$target/usr/bin" "$target/usr/sbin" "$target/proc" "$target/dev"
for name in $STUB_COMMANDS; do
  [ "$name" = "$STUB_OMIT" ] && continue
  : > "$target/usr/sbin/$name"
  chmod +x "$target/usr/sbin/$name"
done
case "$STUB_RESOLV" in
dangling) ln -s ../run/systemd/resolve/stub-resolv.conf "$target/etc/resolv.conf" ;;
file) echo 'nameserver 192.0.2.7' > "$target/etc/resolv.conf" ;;
esac
""",
    "apt-get": """#!/bin/sh
[ "$*" = "update --error-on=any" ] || exit 96
if [ "$STUB_PHASE" = base ] && [ "$APT_CONFIG" != /dev/null ]; then exit 97; fi
mkdir -p var/lib/apt/lists
case "$STUB_BAD_INDEX" in
  "$STUB_PHASE") printf '%s\\n' 'changed index' ;;
  "missing-$STUB_PHASE")
    if [ -e "var/lib/apt/lists/$STUB_INDEX_NAME" ]; then
      rm "var/lib/apt/lists/$STUB_INDEX_NAME"
    fi
    exit 0 ;;
  *) printf '%s\\n' 'pinned index' ;;
esac > "var/lib/apt/lists/$STUB_INDEX_NAME.partial"
mv "var/lib/apt/lists/$STUB_INDEX_NAME.partial" "var/lib/apt/lists/$STUB_INDEX_NAME"
case "$STUB_BAD_INDEX" in
  "extra-$STUB_PHASE") : > "var/lib/apt/lists/$STUB_EXTRA_INDEX" ;;
  "linked-$STUB_PHASE")
    rm "var/lib/apt/lists/$STUB_INDEX_NAME"
    ln -s "$STUB_INDEX_TARGET" "var/lib/apt/lists/$STUB_INDEX_NAME" ;;
esac
""",
    "chroot": """#!/bin/sh
shift
case "$*" in
"dpkg --audit"|"dpkg --print-foreign-architectures"|"apt-get clean") ;;
dpkg-query*) printf 'pkg\\t1\\n' ;;
*) echo "unexpected chroot: $*" >&2; exit 99 ;;
esac
""",
}
# The chroot runner records what the root's resolver is while a command runs in it.
RUN_IN_ROOT = """#!/bin/sh
root=$1
shift
if [ -L "$root/etc/resolv.conf" ]; then
  kind=link
elif [ -f "$root/etc/resolv.conf" ]; then
  kind="file:$(head -n 1 "$root/etc/resolv.conf")"
else
  kind=absent
fi
echo "run $kind: $*" >> "$STUB_LOG"
if [ -n "$STUB_FAIL" ]; then
  case "$*" in *"$STUB_FAIL"*) exit 100 ;; esac
fi
case "$*" in
  *"apt-get update"*) shift 2; (cd -- "$root" && STUB_PHASE=builder "$@") ;;
esac
"""


def write_executable(path: Path, text: str) -> None:
    path.write_text(text)
    path.chmod(path.stat().st_mode | stat.S_IXUSR)


class PrepareBase(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        work = Path(self.directory.name)
        self.kit = work / "kit"
        self.bin = work / "bin"
        self.inputs = work / "inputs"
        self.log = work / "stub.log"
        self.index_target = work / "matching-index"
        self.index_target.write_bytes(INDEX_CONTENT)
        for path in (self.kit, self.bin, self.inputs):
            path.mkdir()
        self.index_sums = self.inputs / ".inrelease-test"
        shutil.copy(SCRIPT, self.kit / SCRIPT.name)
        write_executable(self.kit / "run-in-root.sh", RUN_IN_ROOT)
        for name, text in STUBS.items():
            write_executable(self.bin / name, text)
        self.write_inputs()
        self.resolver = work / "host-resolv.conf"
        self.resolver.write_text(f"{HOST_NAMESERVER}\n")
        self.log.write_text("")

    def write_inputs(self) -> None:
        self.index_sums.mkdir()
        (self.inputs / "base.list").write_text("systemd-sysv\nsudo\n")
        (self.inputs / "builder.list").write_text("cmake\nninja-build\n")
        (self.inputs / "backports.list").write_text("gamescope\n")
        (self.inputs / "debian-sources.list").write_text("\n".join(SOURCES) + "\n")
        (self.index_sums / "debian-inrelease.sha256").write_text(
            f"{hashlib.sha256(INDEX_CONTENT).hexdigest()}  {INDEX_NAME}\n"
        )

    def run_script(
        self,
        *,
        resolv: str = "dangling",
        policy: str = POLICY,
        fail: str = "",
        omit: str = "",
        bad_index: str = "",
        extra_index: str = EXTRA_RELEASE,
    ) -> subprocess.CompletedProcess:
        environment = dict(os.environ)
        environment.update(
            PATH=f"{self.bin}{os.pathsep}{environment['PATH']}",
            REAL_TAR=shutil.which("tar") or "tar",
            STUB_LOG=str(self.log),
            STUB_RESOLV=resolv,
            STUB_FAIL=fail,
            STUB_OMIT=omit,
            STUB_BAD_INDEX=bad_index,
            STUB_INDEX_NAME=INDEX_NAME,
            STUB_EXTRA_INDEX=extra_index,
            STUB_INDEX_TARGET=str(self.index_target),
            STUB_COMMANDS=" ".join(COMMANDS),
        )
        return subprocess.run(
            [
                "bash",
                str(self.kit / SCRIPT.name),
                str(self.inputs),
                policy,
                self.index_sums.name,
                str(self.resolver),
            ],
            env=environment,
            capture_output=True,
            text=True,
            timeout=60,
        )

    def log_lines(self) -> list[str]:
        return self.log.read_text().splitlines()

    def member(self, archive: str, name: str) -> tarfile.TarInfo | None:
        with tarfile.open(self.inputs / archive) as tar:
            names = {os.path.normpath(entry.name): entry for entry in tar.getmembers()}
        return names.get(name)

    def content(self, archive: str, name: str) -> str:
        with tarfile.open(self.inputs / archive) as tar:
            for entry in tar.getmembers():
                if os.path.normpath(entry.name) == name:
                    extracted = tar.extractfile(entry)
                    assert extracted is not None
                    return extracted.read().decode()
        raise AssertionError(f"{name} is not in {archive}")

    def test_a_dangling_resolver_link_gives_way_to_the_hosts_and_comes_back(self) -> None:
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        runs = [line for line in self.log_lines() if line.startswith("run ")]
        self.assertEqual(len(runs), 2, runs)
        for line in runs:
            self.assertTrue(line.startswith(f"run file:{HOST_NAMESERVER}: env "), line)
        for archive in ("base.tar.zst", "builder.tar.zst"):
            entry = self.member(archive, "etc/resolv.conf")
            self.assertIsNotNone(entry, archive)
            assert entry is not None
            self.assertTrue(entry.issym(), archive)
            self.assertEqual(entry.linkname, IMAGE_LINK, archive)
            self.assertIsNone(self.member(archive, "etc/resolv.conf.image"), archive)
        self.assertIsNone(self.member("builder.tar.zst", "usr/sbin/policy-rc.d"))
        self.assertEqual((self.inputs / ".roots-policy").read_text().strip(), POLICY)
        self.assertEqual(sorted(path.name for path in self.inputs.glob("*-root")), [])

    def test_a_resolver_file_of_the_image_is_put_back(self) -> None:
        result = self.run_script(resolv="file")
        self.assertEqual(result.returncode, 0, result.stderr)
        entry = self.member("builder.tar.zst", "etc/resolv.conf")
        assert entry is not None
        self.assertTrue(entry.isreg())
        self.assertEqual(
            self.content("builder.tar.zst", "etc/resolv.conf"), "nameserver 192.0.2.7\n"
        )
        self.assertIsNone(self.member("builder.tar.zst", "etc/resolv.conf.image"))

    def test_a_root_without_a_resolver_gets_none(self) -> None:
        result = self.run_script(resolv="none")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIsNone(self.member("builder.tar.zst", "etc/resolv.conf"))
        self.assertIsNone(self.member("builder.tar.zst", "etc/resolv.conf.image"))

    def test_a_host_without_a_nameserver_stops_before_anything_is_built(self) -> None:
        self.resolver.write_text("# nothing\n")
        result = self.run_script()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("nameserver", result.stderr)
        self.assertEqual(self.log_lines(), [])
        self.assertFalse((self.inputs / "base.tar.zst").exists())

    def test_each_source_line_is_one_argument_of_the_base_build(self) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        arguments = [line[len("arg:") :] for line in self.log_lines() if line.startswith("arg:")]
        self.assertEqual(arguments[-3:], SOURCES)
        self.assertIn("--include=systemd-sysv,sudo", arguments)

    def test_wrong_index_refuses_base_packages(self) -> None:
        result = self.run_script(bad_index="base")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(f"{INDEX_NAME}: FAILED", result.stdout)
        self.assertNotIn("install base", self.log_lines())
        self.assertFalse((self.inputs / "base.tar.zst").exists())

    def test_wrong_or_missing_index_refuses_builder_packages(self) -> None:
        for index in ("builder", "missing-builder"):
            with self.subTest(index=index):
                self.log.write_text("")
                result = self.run_script(bad_index=index)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(INDEX_NAME, result.stdout + result.stderr)
                self.assertFalse(
                    any(
                        line.startswith("run ") and "apt-get install" in line
                        for line in self.log_lines()
                    )
                )
                self.assertFalse((self.inputs / "builder.tar.zst").exists())

    def test_an_extra_release_file_refuses_packages(self) -> None:
        for phase, extra in (("base", EXTRA_INRELEASE), ("builder", EXTRA_RELEASE)):
            with self.subTest(phase=phase):
                self.fresh_inputs()
                result = self.run_script(bad_index=f"extra-{phase}", extra_index=extra)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("APT Release files differ from their checksum list", result.stderr)
                self.assertIn(extra, result.stderr)
                self.assertFalse(
                    any(
                        line.startswith("run ") and "apt-get install" in line
                        for line in self.log_lines()
                    )
                )
                if phase == "base":
                    self.assertNotIn("install base", self.log_lines())

    def test_a_linked_pinned_index_refuses_packages_even_with_matching_bytes(self) -> None:
        for phase in ("base", "builder"):
            with self.subTest(phase=phase):
                self.fresh_inputs()
                result = self.run_script(bad_index=f"linked-{phase}")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(f"unsafe APT Release file: {INDEX_NAME}", result.stderr)
                self.assertFalse(
                    any(
                        line.startswith("run ") and "apt-get install" in line
                        for line in self.log_lines()
                    )
                )
                if phase == "base":
                    self.assertNotIn("install base", self.log_lines())

    def test_a_linked_index_checksum_file_is_refused(self) -> None:
        sums = self.index_sums / "debian-inrelease.sha256"
        target = sums.rename(self.index_target.with_name("retained-index-sums"))
        sums.symlink_to(target)
        result = self.run_script()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("unsafe APT checksum file", result.stderr)
        self.assertNotIn("install base", self.log_lines())

    def test_a_bare_release_filename_cannot_vouch_for_an_index(self) -> None:
        sums = self.index_sums / "debian-inrelease.sha256"
        with sums.open("a") as output:
            output.write(f"{EXTRA_RELEASE}\n")
        result = self.run_script(bad_index="extra-base")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("improperly formatted", result.stderr)
        self.assertNotIn("install base", self.log_lines())

    def test_a_failed_builder_keeps_the_base_for_the_next_run(self) -> None:
        result = self.run_script(fail="apt-get install")
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue((self.inputs / "base.tar.zst").is_file())
        self.assertEqual((self.inputs / ".base-policy").read_text().strip(), POLICY)
        self.assertFalse((self.inputs / "builder.tar.zst").exists())
        self.assertFalse((self.inputs / ".roots-policy").exists())
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.log_lines().count("arg:trixie"), 1)
        self.assertTrue((self.inputs / "builder.tar.zst").is_file())

    def test_a_base_of_another_policy_is_rebuilt(self) -> None:
        self.assertNotEqual(self.run_script(fail="apt-get update").returncode, 0)
        self.assertEqual(self.run_script(policy="b" * 64).returncode, 0)
        self.assertEqual(self.log_lines().count("arg:trixie"), 2)
        self.assertEqual((self.inputs / ".base-policy").read_text().strip(), "b" * 64)

    def test_a_base_that_lacks_a_command_the_image_needs_is_refused(self) -> None:
        result = self.run_script(omit="useradd")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("useradd", result.stderr)
        self.assertFalse((self.inputs / "base.tar.zst").exists())
        self.assertFalse((self.inputs / ".base-policy").exists())

    def test_a_prepared_pair_is_reused_for_its_policy_only(self) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        self.log.write_text("")
        self.assertEqual(self.run_script().returncode, 0)
        self.assertEqual(self.log_lines(), [])
        result = self.run_script(policy="c" * 64)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("another lock", result.stderr)

    # ---- the backports, and the digests that keep a cached root honest

    def hooks(self) -> list[str]:
        return [
            line[len("arg:") :]
            for line in self.log_lines()
            if line.startswith("arg:--customize-hook=")
        ]

    def test_the_base_installs_the_backports_the_list_names(self) -> None:
        (self.inputs / "backports.list").write_text("gamescope\nlibextra\n")
        self.assertEqual(self.run_script().returncode, 0)
        self.assertEqual(
            self.hooks(),
            [
                '--customize-hook=chroot "$1" env DEBIAN_FRONTEND=noninteractive apt-get '
                "install -y --no-install-recommends -t trixie-backports gamescope libextra"
            ],
        )

    def test_an_empty_backports_list_installs_nothing_from_backports(self) -> None:
        (self.inputs / "backports.list").write_text("")
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.hooks(), [])

    def test_the_recorded_digests_are_those_of_the_four_archives(self) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        recorded = dict(
            line.split("  ")[::-1]
            for line in (self.inputs / ".roots-sums").read_text().splitlines()
        )
        self.assertEqual(
            sorted(recorded),
            ["base.packages.tsv", "base.tar.zst", "builder.packages.tsv", "builder.tar.zst"],
        )
        for name, digest in recorded.items():
            self.assertEqual(
                hashlib.sha256((self.inputs / name).read_bytes()).hexdigest(), digest, name
            )
        self.assertEqual(
            sorted(
                line.split("  ")[1]
                for line in (self.inputs / ".base-sums").read_text().splitlines()
            ),
            ["base.packages.tsv", "base.tar.zst"],
        )

    def test_a_changed_base_archive_is_rebuilt_not_trusted(self) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        genuine = (self.inputs / "base.tar.zst").read_bytes()
        (self.inputs / "base.tar.zst").write_bytes(genuine + b"tampered")
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("do not match their recorded digests", result.stdout)
        self.assertEqual(self.log_lines().count("arg:trixie"), 2, "the base was built again")
        self.assertNotIn(b"tampered", (self.inputs / "base.tar.zst").read_bytes())
        self.assertEqual(self.run_script().returncode, 0)
        self.assertEqual(self.log_lines().count("arg:trixie"), 2, "and the rebuilt pair is kept")

    def test_a_changed_builder_archive_is_rebuilt_and_the_intact_base_is_kept(self) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        (self.inputs / "builder.tar.zst").write_bytes(b"tampered")
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            self.log_lines().count("arg:trixie"), 1, "the intact base is not built again"
        )
        self.assertNotEqual((self.inputs / "builder.tar.zst").read_bytes(), b"tampered")
        self.assertTrue(self.member("builder.tar.zst", "etc"))

    def test_a_failed_rebuild_leaves_no_unverified_builder_for_the_next_run(self) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        (self.inputs / "builder.tar.zst").write_bytes(b"tampered")
        self.assertNotEqual(self.run_script(fail="apt-get install").returncode, 0)
        self.assertFalse((self.inputs / "builder.tar.zst").exists())
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.member("builder.tar.zst", "etc"))

    def test_a_changed_kept_base_is_never_extracted_into_the_builder(self) -> None:
        self.assertNotEqual(self.run_script(fail="apt-get install").returncode, 0)
        (self.inputs / "base.tar.zst").write_bytes(b"tampered")
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            self.log_lines().count("arg:trixie"), 2, "the kept base did not match its digest"
        )
        self.assertTrue(self.member("builder.tar.zst", "etc"))

    def prepared_afresh(self) -> list[str]:
        """Prepare the roots from nothing and return the rows of the sums the script recorded for them."""
        self.fresh_inputs()
        self.assertEqual(self.run_script().returncode, 0)
        return (self.inputs / ".roots-sums").read_text().splitlines(keepends=True)

    def test_sums_that_do_not_list_exactly_the_archives_are_not_trusted(self) -> None:
        """A row that matches is no proof of the archive it does not name, so the names are compared first."""

        def row_for(name: str) -> str:
            return f"{hashlib.sha256((self.inputs / name).read_bytes()).hexdigest()}  {name}\n"

        def only_packages_row(rows: list[str]) -> None:
            kept = "".join(row for row in rows if row.endswith("  base.packages.tsv\n"))
            (self.inputs / ".roots-sums").write_text(kept)
            (self.inputs / ".base-sums").write_text(kept)

        def without_the_builder_row(rows: list[str]) -> None:
            (self.inputs / ".roots-sums").write_text(
                "".join(row for row in rows if "  builder.tar.zst" not in row)
            )

        def with_an_extra_row(rows: list[str]) -> None:
            (self.inputs / "other.tsv").write_text("another file\n")
            (self.inputs / ".roots-sums").write_text("".join(rows) + row_for("other.tsv"))

        def with_another_file_in_place_of_a_row(rows: list[str]) -> None:
            # Four rows that all match, one of them for a file that is not the builder's package list.
            (self.inputs / "other.tsv").write_text("another file\n")
            (self.inputs / ".roots-sums").write_text(
                "".join(row for row in rows if not row.endswith("  builder.packages.tsv\n"))
                + row_for("other.tsv")
            )

        def with_a_repeated_row(rows: list[str]) -> None:
            (self.inputs / ".roots-sums").write_text("".join(rows) + rows[0])

        def with_a_line_that_is_no_row(rows: list[str]) -> None:
            (self.inputs / ".roots-sums").write_text("".join(rows) + "# kept for later\n")

        def with_a_bare_archive_name(rows: list[str]) -> None:
            # The review's sequence: the archive's row is gone, its bare name stands in, and the
            # other rows are valid, which sha256sum alone accepts without the strict option.
            (self.inputs / ".roots-sums").write_text(
                "".join(row if "  base.tar.zst" not in row else "base.tar.zst\n" for row in rows)
            )

        def as_a_link(rows: list[str]) -> None:
            (self.inputs / "sums.copy").write_text("".join(rows))
            (self.inputs / ".roots-sums").unlink()
            (self.inputs / ".roots-sums").symlink_to("sums.copy")

        def with_a_linked_archive(rows: list[str]) -> None:
            (self.inputs / "builder.copy").write_bytes(
                (self.inputs / "builder.tar.zst").read_bytes()
            )
            (self.inputs / "builder.tar.zst").unlink()
            (self.inputs / "builder.tar.zst").symlink_to("builder.copy")

        cases = {
            "only the package list row": (only_packages_row, True),
            "no row for the builder archive": (without_the_builder_row, False),
            "a row for another file": (with_an_extra_row, False),
            "a row for another file in place of one": (with_another_file_in_place_of_a_row, False),
            "a repeated row": (with_a_repeated_row, False),
            "a line that is no row": (with_a_line_that_is_no_row, False),
            "a bare archive name in place of its row": (with_a_bare_archive_name, True),
            "a sums file that is a link": (as_a_link, False),
            "an archive that is a link": (with_a_linked_archive, False),
        }
        for name, (change, tampered) in cases.items():
            with self.subTest(name):
                rows = self.prepared_afresh()
                self.assertEqual(len(rows), 4)
                if tampered:
                    (self.inputs / "base.tar.zst").write_bytes(
                        (self.inputs / "base.tar.zst").read_bytes() + b"tampered"
                    )
                change(rows)
                self.log.write_text("")
                result = self.run_script()
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertNotEqual(
                    self.log_lines(),
                    [],
                    "the roots were reused on sums that did not vouch for them",
                )
                self.assertNotIn(b"tampered", (self.inputs / "base.tar.zst").read_bytes())
                recorded = (self.inputs / ".roots-sums").read_text().splitlines()
                self.assertEqual(
                    sorted(line.split("  ")[1] for line in recorded),
                    [
                        "base.packages.tsv",
                        "base.tar.zst",
                        "builder.packages.tsv",
                        "builder.tar.zst",
                    ],
                )
                self.assertFalse((self.inputs / ".roots-sums").is_symlink())
                self.assertFalse((self.inputs / "builder.tar.zst").is_symlink())
                self.log.write_text("")
                self.assertEqual(self.run_script().returncode, 0)
                self.assertEqual(self.log_lines(), [], "and the rebuilt roots are then kept")

    def test_a_base_sums_file_that_names_only_the_package_list_does_not_vouch_for_the_archive(
        self,
    ) -> None:
        self.assertNotEqual(self.run_script(fail="apt-get install").returncode, 0)
        recorded = (self.inputs / ".base-sums").read_text().splitlines(keepends=True)
        (self.inputs / ".base-sums").write_text(
            "".join(row for row in recorded if row.endswith("  base.packages.tsv\n"))
        )
        (self.inputs / "base.tar.zst").write_bytes(b"tampered")
        self.assertEqual(self.run_script().returncode, 0)
        self.assertEqual(self.log_lines().count("arg:trixie"), 2, "the kept base was built again")
        self.assertNotEqual((self.inputs / "base.tar.zst").read_bytes(), b"tampered")

    def kept_base(self) -> tuple[list[str], Path]:
        """A base the builder's failure left behind: the rows recorded for it, and a copy of the inputs to start over from."""
        self.fresh_inputs()
        self.assertNotEqual(self.run_script(fail="apt-get install").returncode, 0)
        rows = (self.inputs / ".base-sums").read_text().splitlines(keepends=True)
        self.assertEqual(
            sorted(row.split("  ")[1].strip() for row in rows),
            ["base.packages.tsv", "base.tar.zst"],
        )
        snapshot = self.inputs.with_name("inputs.kept")
        shutil.copytree(self.inputs, snapshot, symlinks=True)
        return rows, snapshot

    def fresh_inputs(self) -> None:
        shutil.rmtree(self.inputs)
        self.inputs.mkdir()
        self.write_inputs()
        self.log.write_text("")

    def damaged_base_is_built_again(self, snapshot: Path, damage) -> None:
        """Start over from the kept base, damage its sums, tamper with its archive: it is fetched and verified again."""
        shutil.rmtree(self.inputs)
        shutil.copytree(snapshot, self.inputs, symlinks=True)
        damage()
        (self.inputs / "base.tar.zst").write_bytes(
            (self.inputs / "base.tar.zst").read_bytes() + b"tampered"
        )
        self.log.write_text("")
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            self.log_lines().count("arg:trixie"), 1, "the base was fetched and verified again"
        )
        self.assertNotIn(b"tampered", (self.inputs / "base.tar.zst").read_bytes())
        self.assertEqual(
            sorted(
                line.split("  ")[1]
                for line in (self.inputs / ".base-sums").read_text().splitlines()
            ),
            ["base.packages.tsv", "base.tar.zst"],
        )

    def test_a_kept_base_is_compared_under_strict_checksum_syntax(self) -> None:
        """A row that matches and a bare archive name pass sha256sum without the strict option."""
        rows, snapshot = self.kept_base()
        archive = "base.tar.zst\n"
        row = {line.split("  ")[1].strip(): line for line in rows}
        cases = {
            "the package row, then the bare archive name": row["base.packages.tsv"] + archive,
            "the bare archive name, then the package row": archive + row["base.packages.tsv"],
            "the archive row, then the bare package list name": row["base.tar.zst"]
            + "base.packages.tsv\n",
            "a stray line after both rows": "".join(rows) + "stray\n",
        }
        for name, sums in cases.items():
            with self.subTest(name):
                self.damaged_base_is_built_again(
                    snapshot, lambda sums=sums: (self.inputs / ".base-sums").write_text(sums)
                )
        self.log.write_text("")
        self.assertEqual(self.run_script().returncode, 0)
        self.assertEqual(self.log_lines(), [], "the rebuilt base is then kept")

    def test_a_kept_base_without_a_usable_digest_file_is_built_again(self) -> None:
        _, snapshot = self.kept_base()
        cases = {
            "a missing file": lambda: (self.inputs / ".base-sums").unlink(),
            "an empty file": lambda: (self.inputs / ".base-sums").write_text(""),
            "a file of one newline": lambda: (self.inputs / ".base-sums").write_text("\n"),
        }
        for name, damage in cases.items():
            with self.subTest(name):
                self.damaged_base_is_built_again(snapshot, damage)

    def test_roots_prepared_without_digests_are_not_trusted(self) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        (self.inputs / ".roots-sums").unlink()
        self.assertEqual(self.run_script().returncode, 0)
        self.assertTrue((self.inputs / ".roots-sums").is_file())
        (self.inputs / ".base-sums").unlink()
        (self.inputs / ".roots-sums").unlink()
        self.assertEqual(self.run_script().returncode, 0)
        self.assertEqual(
            self.log_lines().count("arg:trixie"), 2, "a base without digests is built again"
        )


if __name__ == "__main__":
    unittest.main()
