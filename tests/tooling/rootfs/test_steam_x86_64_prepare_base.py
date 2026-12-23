#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the Deckarium roots' preparation script against stub tools.

The stubs stand in for sudo, the Debian host packages (dpkg-deb), pacman, pacman-key, gpg, unshare, mount, tar's
compressor and zstd, so the script's own logic runs on a synthetic package cache: how the keyring is checked, how
pacman is run and with what, what the sealed archives hold, and when a kept root is built again. The stub gpg
judges a signature by its bytes: a signature is good only over the file whose digest it names.
"""

from __future__ import annotations

import fnmatch
import hashlib
import io
import os
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

__import__("sys").dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[3]
sys.path.append(str(ROOT / "tests/tooling/kernarium"))
sys.path.append(str(ROOT / "tools/rootfs/steam-x86_64"))
import automation_shards  # noqa: E402
import steam_inputs as lockfile  # noqa: E402

SCRIPT = ROOT / "tools/rootfs/steam-x86_64/prepare-base.sh"
POLICY = "a" * 64
MASTER_KEYS = [f"{number:040X}" for number in range(1, 6)]
VERIFY_TIME = "1797379199"
# The package files of the cache, in the order each list names them. The epoch is a character of a real file name.
FIRST = ["glibc-2.42-1-x86_64.pkg.tar.zst", "systemd-258-1-x86_64.pkg.tar.zst"]
BASE = [*FIRST, "bash-1:5.3-1-x86_64.pkg.tar.zst"]
BUILDER = [*BASE, "cmake-4.1-1-x86_64.pkg.tar.zst"]
KEYRING = "archlinux-keyring-20261204-1-any.pkg.tar.zst"
# The lock's four host packages, in the lock's order, which is the order the script unpacks them in.
HOST_DEBS = [
    "pacman-package-manager_7.0.0-1+b1_amd64.deb",
    "libalpm15_15.0.0-1+b1_amd64.deb",
    "libgpgme11t64_1.24.2-3_amd64.deb",
    "makepkg_7.0.0-1+b1_amd64.deb",
]
# The signer of the keyring package in the stub's ring; the ring's keys and their trust are `ring` of run_script.
SIGNER = "packager"
# What the base root must provide, as the script's own check lists it.
COMMANDS = (
    "agetty blkid e2fsck gamescope getent ldconfig ldd locale-gen mkfs.ext4 mount mountpoint passwd pgrep "
    "python3 runuser sudo systemctl timeout udevadm useradd usermod Xwayland xwininfo"
).split()
EXTRACT = (
    "usr/include/* usr/share/man/* usr/share/info/* usr/share/gtk-doc/* usr/bin/*-32 usr/lib32/*.a"
    " usr/lib32/libgo.so* usr/lib32/libgphobos.so* usr/lib32/libgdruntime.so* usr/lib32/libgfortran.so*"
    " usr/lib32/libquadmath.so* usr/lib32/libobjc.so* usr/lib32/lib*san.so*"
)

STUBS = {
    "sudo": """#!/bin/sh
[ "$1" = -n ] && shift
exec "$@"
""",
    # The compressor is not what is under test: the archive stays a plain tar. What the script asked of tar to
    # create the archive is logged before the options only GNU tar has are dropped.
    "tar": """#!/bin/sh
flags=
for argument; do
  case "$argument" in
  --zstd|--xattrs|--xattrs-include=*|--numeric-owner) flags="$flags $argument" ;;
  esac
done
case "$1$2$3$4$5" in
*-cf*) printf 'tar-create%s\\n' "$flags" >> "$STUB_LOG" ;;
esac
for argument; do
  shift
  case "$argument" in
  --zstd|--xattrs|--xattrs-include=*|--numeric-owner) ;;
  *) set -- "$@" "$argument" ;;
  esac
done
exec "$REAL_TAR" "$@"
""",
    "zstd": """#!/bin/sh
for last; do :; done
exec cat -- "$last"
""",
    "dpkg-deb": """#!/bin/sh
[ "$1" = -x ] || exit 96
mkdir -p "$3/usr/bin" "$3/usr/lib/x86_64-linux-gnu" "$3/usr/share/makepkg"
printf 'dpkg-deb -x %s\\n' "$(basename "$2")" >> "$STUB_LOG"
""",
    "pacman": """#!/bin/sh
config= operation=
while [ "$#" -gt 0 ]; do
  case "$1" in
  --version)
    printf 'pacman --version ld=%s makepkg=%s path=%s\\n' "$LD_LIBRARY_PATH" "$MAKEPKG_LIBRARY" \\
      "${PATH%%:*}" >> "$STUB_LOG"
    [ -z "$STUB_PACMAN_BROKEN" ] || exit 127
    echo 'Pacman v7.0.0'
    exit 0 ;;
  --config) config=$2; shift 2 ;;
  -U|-Q) operation=$1; shift; break ;;
  *) echo "unexpected pacman option $1" >&2; exit 98 ;;
  esac
done
root=$(sed -n 's/^RootDir = //p' "$config")
conf=$(basename "$config" .conf)
conf=${conf%-root}
case "$operation" in
-Q) sort "$root/var/lib/pacman/installed.txt" ;;
-U)
  [ "$STUB_IN_UNSHARE" = 1 ] || { echo 'pacman ran outside private mounts' >&2; exit 95; }
  [ "$conf" != "$STUB_FAIL" ] || exit 100
  gnupg=$(sed -n 's/^GPGDir = //p' "$config")
  grep -qx "faked-system-time $ARCH_VERIFY_TIME!" "${gnupg%/}/gpg.conf" || {
    echo 'the signatures are not judged at the pinned time' >&2
    exit 94
  }
  flags= names=
  for argument; do
    case "$argument" in
    --*) flags="$flags $argument" ;;
    *) names="$names $(basename "$argument")"
       [ -f "$argument.sig" ] || exit 92 ;;
    esac
  done
  printf 'pacman -U %s%s:%s\\n' "$conf" "$flags" "$names" >> "$STUB_LOG"
  mkdir -p "$STUB_CONFIGS"
  cp "$config" "$STUB_CONFIGS/$conf.conf"
  cp "${gnupg%/}/gpg.conf" "$STUB_CONFIGS/$conf.gpg.conf"
  mkdir -p "$root/usr/bin" "$root/var/lib/pacman/local" "$root/var/lib/pacman/sync" "$root/var/cache/pacman/pkg" \\
    "$root/var/log" "$root/etc/pacman.d/gnupg"
  echo 9 > "$root/var/lib/pacman/local/ALPM_DB_VERSION"
  : > "$root/var/lib/pacman/sync/core.db"
  : > "$root/var/log/pacman.log"
  : > "$root/etc/pacman.d/gnupg/pubring.gpg"
  for name in $names; do
    : > "$root/var/cache/pacman/pkg/$name"
    stem=${name%.pkg.tar.zst}; stem=${stem%-*}
    release=${stem##*-}; stem=${stem%-*}
    version=${stem##*-}; package=${stem%-*}
    grep -q "^$package " "$root/var/lib/pacman/installed.txt" 2>/dev/null ||
      printf '%s %s-%s\\n' "$package" "$version" "$release" >> "$root/var/lib/pacman/installed.txt"
  done
  for command in $STUB_COMMANDS; do
    if [ "$command" = "$STUB_OMIT" ] && { [ -z "$STUB_OMIT_ROOT" ] || [ "$STUB_OMIT_ROOT" = "$conf" ]; }; then
      continue
    fi
    : > "$root/usr/bin/$command"
  done ;;
esac
""",
    "pacman-key": """#!/bin/sh
config= gnupg=
while [ "$#" -gt 0 ]; do
  case "$1" in
  --config) config=$2; shift 2 ;;
  --gpgdir) gnupg=$2; shift 2 ;;
  --init)
    mkdir -p "$gnupg"
    printf 'pacman-key --init sigs=%s makepkg=%s\\n' "$(sed -n 's/^LocalFileSigLevel = //p' "$config")" \\
      "$MAKEPKG_LIBRARY" >> "$STUB_LOG"
    [ "$STUB_KEY_FAIL" != init ] || exit 1
    shift ;;
  --populate-from)
    [ -f "$2/archlinux-trusted" ] || exit 93
    printf 'pacman-key --populate-from %s\\n' "$2" >> "$STUB_LOG"
    shift 2 ;;
  --populate)
    printf 'pacman-key --populate %s\\n' "$2" >> "$STUB_LOG"
    [ "$STUB_KEY_FAIL" != populate ] || exit 1
    shift 2 ;;
  *) exit 98 ;;
  esac
done
""",
    # --export-ownertrust is one write, as gpg's buffered output is: the script's grep -q ends the pipe at the
    # first match. --verify judges the signature file by its bytes. Each line of it is one signature,
    # `signer=NAME digest=SHA256`, good over the file whose digest it names and made by a key of the ring
    # (STUB_KEYS, `NAME:trust` words); anything else is not a signature. The status lines are the ones gpg
    # prints, and so is the exit code: 0 for a good signature however far its key is trusted (STUB_GPG_EXIT
    # replaces it).
    "gpg": """#!/bin/sh
homedir= export= verify= sig= file=
while [ "$#" -gt 0 ]; do
  case "$1" in
  --homedir) homedir=$2; shift 2 ;;
  --batch) shift ;;
  --status-fd) [ "$2" = 1 ] || exit 98; shift 2 ;;
  --export-ownertrust) export=1; shift ;;
  --verify) verify=1; sig=$2; file=$3; shift 3 ;;
  *) exit 98 ;;
  esac
done
if [ -n "$export" ]; then
  if [ -n "$STUB_EXPORT_PACE" ]; then
    # Written in pieces, as a slow writer would: the first lines are out before the last.
    printf '# List of assigned trust values\n'
    for key in $STUB_TRUSTED; do sleep "$STUB_EXPORT_PACE"; printf '%s:4:\n' "$key"; done
    exit 0
  fi
  text='# List of assigned trust values'
  for key in $STUB_TRUSTED; do text="$text
$key:4:"; done
  printf '%s\\n' "$text"
  exit 0
fi
[ -n "$verify" ] || exit 98
printf 'gpg --verify %s %s %s\\n' "$homedir" "$sig" "$file" >> "$STUB_LOG"
grep -qx "faked-system-time $ARCH_VERIFY_TIME!" "$homedir/gpg.conf" || {
  echo 'gpg: the signature is not judged at the pinned time' >&2
  exit 2
}
actual=$(sha256sum "$file")
actual=${actual%% *}
status=0
found=0
while read -r line; do
  case "$line" in
  "signer="*" digest="*) ;;
  *) continue ;;
  esac
  found=1
  signer=${line#signer=}; signer=${signer%% digest=*}
  digest=${line##* digest=}
  trust=
  for word in $STUB_KEYS; do
    [ "${word%%:*}" = "$signer" ] && trust=${word#*:}
  done
  if [ "$digest" != "$actual" ]; then
    echo "[GNUPG:] BADSIG $signer $signer"
    status=1
  elif [ -z "$trust" ]; then
    echo "[GNUPG:] ERRSIG $signer 1 8 00 0 9"
    echo "[GNUPG:] NO_PUBKEY $signer"
    status=2
  else
    case "$trust" in
    expired) echo "[GNUPG:] EXPKEYSIG $signer $signer" ;;
    revoked) echo "[GNUPG:] REVKEYSIG $signer $signer" ;;
    *) echo "[GNUPG:] GOODSIG $signer $signer" ;;
    esac
    echo "[GNUPG:] VALIDSIG $signer 2026-09-01 1788220800 0 4 0 1 10 00 $signer"
    case "$trust" in
    unreported) ;;
    expired|revoked) echo "[GNUPG:] TRUST_FULLY 0 pgp" ;;
    *) echo "[GNUPG:] TRUST_$(echo "$trust" | tr a-z A-Z) 0 pgp" ;;
    esac
  fi
done < "$sig"
[ "$found" = 1 ] || { echo 'gpg: no valid OpenPGP data found.' >&2; exit 2; }
exit "${STUB_GPG_EXIT:-$status}"
""",
    "gpgconf": """#!/bin/sh
printf 'gpgconf %s\\n' "$*" >> "$STUB_LOG"
""",
    "unshare": """#!/bin/sh
options=
while [ "$#" -gt 0 ]; do
  case "$1" in
  --) shift; break ;;
  *) options="$options $1"; shift ;;
  esac
done
printf 'unshare%s\\n' "$options" >> "$STUB_LOG"
STUB_IN_UNSHARE=1 exec "$@"
""",
    "mount": """#!/bin/sh
[ "$STUB_IN_UNSHARE" = 1 ] || { echo 'mount outside a private namespace' >&2; exit 97; }
printf 'mount %s\\n' "$*" >> "$STUB_LOG"
""",
}


def write_executable(path: Path, text: str) -> None:
    path.write_text(text)
    path.chmod(path.stat().st_mode | stat.S_IXUSR)


def keyring_package() -> bytes:
    """A plain tar standing in for the keyring package: its trust file marks the five master keys fully trusted."""
    return keyring_package_of(MASTER_KEYS)


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def signature_over(data: bytes, signer: str = SIGNER) -> bytes:
    """What the stub gpg takes for `signer`'s detached signature of `data`."""
    return f"signer={signer} digest={sha256(data)}\n".encode()


def host_deb(name: str) -> bytes:
    return f"deb {name}".encode()


def host_argument(name: str, content: bytes | None = None) -> str:
    """The argument that names a host package to the script: the digest of the file the lock pins, and its name."""
    return f"{sha256(host_deb(name) if content is None else content)}:{name}"


def keyring_package_of(keys: list[str]) -> bytes:
    trusted = "".join(f"{key}:4:\n" for key in keys) + f"{'F' * 40}:3:\n"
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w") as archive:
        data = trusted.encode()
        member = tarfile.TarInfo("usr/share/pacman/keyrings/archlinux-trusted")
        member.size = len(data)
        archive.addfile(member, io.BytesIO(data))
    return buffer.getvalue()


class PrepareBaseHarness(unittest.TestCase):
    """The stub tools, a synthetic cache and the script run against them; no test of its own."""

    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        work = Path(self.directory.name)
        self.kit = work / "kit"
        self.bin = work / "bin"
        self.inputs = work / "inputs"
        self.configs = work / "configs"
        self.log = work / "stub.log"
        for path in (self.kit, self.bin, self.inputs):
            path.mkdir()
        shutil.copy(SCRIPT, self.kit / SCRIPT.name)
        for name, text in STUBS.items():
            write_executable(self.bin / name, text)
        self.write_inputs()
        self.log.write_text("")

    def write_inputs(self) -> None:
        packages = self.inputs / "arch/packages"
        packages.mkdir(parents=True)
        for name in (*BUILDER, KEYRING):
            content = keyring_package() if name == KEYRING else name.encode()
            (packages / name).write_bytes(content)
            # Only the keyring's signature is verified by a tool of the script's own.
            (packages / f"{name}.sig").write_bytes(
                signature_over(content) if name == KEYRING else b"signature"
            )
        (self.inputs / "host").mkdir()
        for name in HOST_DEBS:
            (self.inputs / "host" / name).write_bytes(host_deb(name))
        (self.inputs / "first.pkgs").write_text("".join(f"{name}\n" for name in FIRST))
        (self.inputs / "base.pkgs").write_text("".join(f"{name}\n" for name in BASE))
        (self.inputs / "builder.pkgs").write_text("".join(f"{name}\n" for name in BUILDER))

    def run_script(
        self,
        *,
        policy: str = POLICY,
        fail: str = "",
        omit: str = "",
        omit_root: str = "",
        trusted: list[str] | None = None,
        broken: bool = False,
        ring: str = f"{SIGNER}:fully",
        key_fail: str = "",
        host: list[str] | None = None,
        environment: dict[str, str | None] | None = None,
    ) -> subprocess.CompletedProcess:
        """Run the script; `ring` is the stub gpg's keys with their trust (`NAME:fully`), `host` the arguments that
        name the host packages (the four of the lock by default)."""
        variables = dict(os.environ)
        variables.update(
            PATH=f"{self.bin}{os.pathsep}{variables['PATH']}",
            REAL_TAR=shutil.which("tar") or "tar",
            STUB_LOG=str(self.log),
            STUB_CONFIGS=str(self.configs),
            STUB_FAIL=fail,
            STUB_OMIT=omit,
            STUB_OMIT_ROOT=omit_root,
            STUB_TRUSTED=" ".join(MASTER_KEYS if trusted is None else trusted),
            STUB_PACMAN_BROKEN="1" if broken else "",
            STUB_KEYS=ring,
            STUB_KEY_FAIL=key_fail,
            STUB_COMMANDS=" ".join(COMMANDS),
            ARCH_VERIFY_TIME=VERIFY_TIME,
            ARCH_MASTER_KEYS=" ".join(MASTER_KEYS),
            ARCH_NOT_UNPACKED=" ".join(lockfile.NOT_UNPACKED),
        )
        for name, value in (environment or {}).items():
            if value is None:
                variables.pop(name, None)
            else:
                variables[name] = value
        return subprocess.run(
            [
                "bash",
                str(self.kit / SCRIPT.name),
                str(self.inputs),
                policy,
                *([host_argument(name) for name in HOST_DEBS] if host is None else host),
            ],
            env=variables,
            capture_output=True,
            text=True,
            timeout=60,
        )

    def log_lines(self) -> list[str]:
        return self.log.read_text().replace(str(self.inputs), "<inputs>").splitlines()

    def transactions(self, root: str) -> list[list[str]]:
        """The package files each pacman transaction into `root` named, in order."""
        prefix = f"pacman -U {root} "
        return [
            line.partition(":")[2].split() for line in self.log_lines() if line.startswith(prefix)
        ]

    def base_builds(self) -> int:
        return len(self.transactions("base")) // 2

    def config(self, root: str) -> list[str]:
        return (
            (self.configs / f"{root}.conf")
            .read_text()
            .replace(str(self.inputs), "<inputs>")
            .splitlines()
        )

    def member(self, archive: str, name: str) -> tarfile.TarInfo | None:
        with tarfile.open(self.inputs / archive) as tar:
            names = {os.path.normpath(entry.name): entry for entry in tar.getmembers()}
        return names.get(name)

    def names(self, archive: str) -> set[str]:
        with tarfile.open(self.inputs / archive) as tar:
            return {os.path.normpath(entry.name) for entry in tar.getmembers()}

    def fresh_inputs(self) -> None:
        shutil.rmtree(self.inputs)
        self.inputs.mkdir()
        self.write_inputs()
        self.log.write_text("")


class PrepareBase(PrepareBaseHarness):
    def test_each_root_is_installed_from_the_files_in_two_transactions_the_first_list_first(
        self,
    ) -> None:
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.transactions("base"), [FIRST, BASE])
        self.assertEqual(self.transactions("builder"), [FIRST, BUILDER])
        for line in self.log_lines():
            if line.startswith("pacman -U"):
                self.assertIn(" --noconfirm --needed:", line)
        self.assertEqual((self.inputs / ".roots-policy").read_text().strip(), POLICY)
        self.assertEqual(sorted(path.name for path in self.inputs.glob("*-root")), [])
        self.assertFalse((self.inputs / ".pacman-work").exists())

    def test_pacman_is_the_pinned_debian_package_unpacked_beside_the_build(self) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        lines = self.log_lines()
        self.assertEqual(
            [line for line in lines if line.startswith("dpkg-deb")],
            [f"dpkg-deb -x {name}" for name in HOST_DEBS],
        )
        work = "<inputs>/.pacman-work"
        self.assertIn(
            f"pacman --version ld={work}/host/usr/lib/x86_64-linux-gnu makepkg={work}/host/usr/share/makepkg"
            f" path={work}/host/usr/bin",
            lines,
        )
        self.assertIn(
            f"pacman-key --init sigs=Required makepkg={work}/host/usr/share/makepkg", lines
        )

    def test_a_pacman_that_does_not_run_stops_before_anything_is_built(self) -> None:
        result = self.run_script(broken=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("the pinned pacman does not run on this host", result.stderr)
        self.assertEqual(
            [line for line in self.log_lines() if "pacman-key" in line or "-U" in line], []
        )
        self.assertFalse((self.inputs / "base.tar.zst").exists())

    def test_the_keyring_must_be_exactly_one_package(self) -> None:
        keyring = self.inputs / "arch/packages" / KEYRING
        other = keyring.with_name("archlinux-keyring-20260101-1-any.pkg.tar.zst")
        shutil.copy(keyring, other)
        result = self.run_script()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("there is not exactly one archlinux-keyring package", result.stderr)
        self.assertEqual(self.transactions("base"), [])
        other.unlink()
        keyring.unlink()
        result = self.run_script()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("there is not exactly one archlinux-keyring package", result.stderr)
        self.assertEqual(self.transactions("base"), [])

    def test_a_keyring_with_other_master_keys_than_the_locks_is_refused(self) -> None:
        keyring = self.inputs / "arch/packages" / KEYRING
        for name, keys in {
            "an extra master key": [*MASTER_KEYS, "A" * 40],
            "a missing master key": MASTER_KEYS[:-1],
            "another master key": [*MASTER_KEYS[:-1], "B" * 40],
        }.items():
            with self.subTest(name):
                keyring.write_bytes(keyring_package_of(keys))
                self.log.write_text("")
                result = self.run_script()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("does not carry exactly the pinned master keys", result.stderr)
                self.assertFalse(any(line.startswith("pacman-key") for line in self.log_lines()))
                self.assertEqual(self.transactions("base"), [])

    def test_the_keyring_is_populated_from_the_package_and_each_master_key_must_be_trusted(
        self,
    ) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        lines = self.log_lines()
        keyrings = "<inputs>/.pacman-work/keyring/usr/share/pacman/keyrings"
        self.assertEqual(
            [line for line in lines if line.startswith("pacman-key --populate")],
            [f"pacman-key --populate-from {keyrings}", "pacman-key --populate archlinux"],
        )
        for missing in MASTER_KEYS:
            with self.subTest(missing=missing):
                self.fresh_inputs()
                result = self.run_script(trusted=[key for key in MASTER_KEYS if key != missing])
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(
                    f"the master key {missing} is not trusted after populating", result.stderr
                )
                self.assertEqual(self.transactions("base"), [])
                self.assertFalse((self.inputs / "base.tar.zst").exists())

    def test_a_trust_listing_that_is_written_in_pieces_is_read_whole(self) -> None:
        # grep -q ends a pipe at its first match; the writer's next line would then kill the
        # pipeline of a key that is trusted.
        result = self.run_script(environment={"STUB_EXPORT_PACE": "0.1"})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("is not trusted", result.stderr)

    def test_signatures_are_judged_at_the_pinned_time(self) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        for root in ("base", "builder"):
            self.assertEqual(
                (self.configs / f"{root}.gpg.conf").read_text().splitlines()[-1],
                f"faked-system-time {VERIFY_TIME}!",
            )
        result = self.run_script(policy="b" * 64, environment={"ARCH_VERIFY_TIME": None})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ARCH_VERIFY_TIME", result.stderr)

    def test_the_masters_the_lock_names_are_required(self) -> None:
        result = self.run_script(environment={"ARCH_MASTER_KEYS": None})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ARCH_MASTER_KEYS", result.stderr)
        self.assertEqual(self.log_lines(), [])

    def test_what_the_base_root_leaves_out_is_required(self) -> None:
        result = self.run_script(environment={"ARCH_NOT_UNPACKED": None})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ARCH_NOT_UNPACKED", result.stderr)
        self.assertEqual(self.log_lines(), [])

    def test_the_package_manager_is_configured_for_the_root_and_requires_every_signature(
        self,
    ) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        for root in ("base", "builder"):
            with self.subTest(root=root):
                lines = self.config(root)
                directory = f"<inputs>/{root}-root"
                self.assertEqual(
                    [line for line in lines if not line.startswith("NoExtract")],
                    [
                        "[options]",
                        f"RootDir = {directory}",
                        f"DBPath = {directory}/var/lib/pacman/",
                        f"CacheDir = {directory}/var/cache/pacman/pkg/",
                        f"LogFile = {directory}/var/log/pacman.log",
                        "GPGDir = <inputs>/.pacman-work/gnupg/",
                        f"HookDir = {directory}/usr/share/libalpm/hooks/",
                        f"HookDir = {directory}/etc/pacman.d/hooks/",
                        "Architecture = x86_64",
                        "SigLevel = Required DatabaseOptional",
                        "LocalFileSigLevel = Required",
                    ],
                )
        # The shipped root leaves out what only a build reads; the builder root keeps it.
        self.assertIn(f"NoExtract = {EXTRACT}", self.config("base"))
        self.assertFalse([line for line in self.config("builder") if line.startswith("NoExtract")])

    def test_the_base_root_keeps_the_32_bit_libraries_a_program_can_load(self) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        line = next(line for line in self.config("base") if line.startswith("NoExtract"))
        patterns = line.partition(" = ")[2].split()

        def left_out(path: str) -> bool:
            # pacman matches a pattern as fnmatch does without FNM_PATHNAME, so `*` crosses `/`.
            return any(fnmatch.fnmatchcase(path, pattern) for pattern in patterns)

        for name in (
            "libgo.so.25",
            "libgphobos.so.7",
            "libgdruntime.so.7",
            "libgfortran.so.5",
            "libquadmath.so.0",
            "libobjc.so.4",
            "libasan.so.8",
            "libubsan.so.1",
            "libc.a",
        ):
            with self.subTest(left=name):
                self.assertTrue(left_out(f"usr/lib32/{name}"))
        for path in (
            "usr/lib32/libgomp.so.1",
            "usr/lib32/libgcc_s.so.1",
            "usr/lib32/libstdc++.so.6",
            "usr/lib32/libatomic.so.1",
            "usr/lib32/ld-linux.so.2",
            "usr/lib32/gconv/EUC-JP.so",
            "usr/lib/libgfortran.so.5",
            "usr/bin/bash",
        ):
            with self.subTest(kept=path):
                self.assertFalse(left_out(path))
        self.assertTrue(left_out("usr/bin/fc-cache-32"))

    def test_a_package_the_cache_lacks_or_a_missing_signature_is_refused_before_pacman_runs(
        self,
    ) -> None:
        packages = self.inputs / "arch/packages"
        for name, damage in {
            "a missing package": lambda: (packages / BASE[2]).unlink(),
            "a missing signature": lambda: (packages / f"{BASE[2]}.sig").unlink(),
            "a package that is a directory": lambda: (
                (packages / BASE[2]).unlink() or (packages / BASE[2]).mkdir()
            ),
        }.items():
            with self.subTest(name):
                self.fresh_inputs()
                damage()
                result = self.run_script()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(f"the cache lacks {BASE[2]} or its signature", result.stderr)
                self.assertFalse((self.inputs / "base.tar.zst").exists())

    def test_a_list_that_names_no_package_is_refused(self) -> None:
        (self.inputs / "first.pkgs").write_text("")
        result = self.run_script()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("first.pkgs names no package", result.stderr)
        self.assertEqual(self.transactions("base"), [])

    def test_every_transaction_runs_in_private_mounts_that_end_with_it(self) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        lines = self.log_lines()
        for root in ("base", "builder"):
            proc = f"--mount-proc=<inputs>/{root}-root/proc"
            starts = [
                index
                for index, line in enumerate(lines)
                if line == f"unshare --mount --pid --fork {proc}"
            ]
            self.assertEqual(len(starts), 2, root)
            for index in starts:
                self.assertEqual(
                    lines[index + 1 : index + 5],
                    [
                        f"mount --rbind /dev <inputs>/{root}-root/dev",
                        f"mount --make-rslave <inputs>/{root}-root/dev",
                        f"mount -t sysfs -o ro,nosuid,nodev,noexec sysfs <inputs>/{root}-root/sys",
                        f"mount -t tmpfs -o mode=0755,nosuid,nodev tmpfs <inputs>/{root}-root/run",
                    ][:4],
                )
                self.assertEqual(
                    lines[index + 5],
                    f"mount -t tmpfs -o mode=1777,nosuid,nodev tmpfs <inputs>/{root}-root/tmp",
                )
                self.assertTrue(lines[index + 6].startswith(f"pacman -U {root} "), lines[index + 6])

    def test_the_sealed_roots_keep_the_installed_state_and_nothing_a_build_or_a_download_left(
        self,
    ) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        for archive in ("base.tar.zst", "builder.tar.zst"):
            with self.subTest(archive):
                names = self.names(archive)
                self.assertIn("var/lib/pacman/local/ALPM_DB_VERSION", names)
                self.assertNotIn("var/lib/pacman/sync", names)
                self.assertNotIn("var/lib/pacman/sync/core.db", names)
                self.assertNotIn("var/log/pacman.log", names)
                self.assertNotIn("etc/pacman.d/gnupg", names)
                self.assertNotIn("etc/pacman.d/gnupg/pubring.gpg", names)
                self.assertFalse(
                    [name for name in names if name.startswith("var/cache/pacman/pkg/")]
                )
                self.assertIn("var/cache/pacman/pkg", names)
        creates = [line for line in self.log_lines() if line.startswith("tar-create")]
        self.assertEqual(
            creates, ["tar-create --zstd --xattrs --xattrs-include=* --numeric-owner"] * 2
        )

    def test_the_package_lists_are_what_pacman_reports_sorted_by_name(self) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        self.assertEqual(
            (self.inputs / "base.packages.tsv").read_text(),
            "bash\t1:5.3-1\nglibc\t2.42-1\nsystemd\t258-1\n",
        )
        self.assertEqual(
            (self.inputs / "builder.packages.tsv").read_text(),
            "bash\t1:5.3-1\ncmake\t4.1-1\nglibc\t2.42-1\nsystemd\t258-1\n",
        )

    def test_the_agents_of_the_private_keyring_are_stopped_even_when_a_transaction_fails(
        self,
    ) -> None:
        for fail in ("", "base"):
            with self.subTest(fail=fail):
                self.fresh_inputs()
                self.run_script(fail=fail)
                self.assertTrue(
                    any(
                        line.startswith("gpgconf --homedir <inputs>/.pacman-work/gnupg --kill all")
                        for line in self.log_lines()
                    )
                )

    def test_what_an_earlier_failed_run_left_never_reaches_the_roots(self) -> None:
        for name in ("base-root", "builder-root", ".pacman-work"):
            (self.inputs / name).mkdir()
            (self.inputs / name / "stale").write_text("left behind")
        self.assertEqual(self.run_script().returncode, 0)
        for archive in ("base.tar.zst", "builder.tar.zst"):
            self.assertNotIn("stale", self.names(archive))

    def test_a_failed_builder_keeps_the_base_for_the_next_run(self) -> None:
        result = self.run_script(fail="builder")
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue((self.inputs / "base.tar.zst").is_file())
        self.assertEqual((self.inputs / ".base-policy").read_text().strip(), POLICY)
        self.assertFalse((self.inputs / "builder.tar.zst").exists())
        self.assertFalse((self.inputs / ".roots-policy").exists())
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.base_builds(), 1)
        self.assertTrue((self.inputs / "builder.tar.zst").is_file())

    def test_a_base_of_another_policy_is_rebuilt(self) -> None:
        self.assertNotEqual(self.run_script(fail="builder").returncode, 0)
        self.assertEqual(self.run_script(policy="b" * 64).returncode, 0)
        self.assertEqual(self.base_builds(), 2)
        self.assertEqual((self.inputs / ".base-policy").read_text().strip(), "b" * 64)

    def test_a_base_that_lacks_a_command_the_image_needs_is_refused(self) -> None:
        for command in ("useradd", "gamescope", "Xwayland", "xwininfo"):
            with self.subTest(command=command):
                self.fresh_inputs()
                result = self.run_script(omit=command)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(f"the root lacks: {command}", result.stderr)
                self.assertFalse((self.inputs / "base.tar.zst").exists())
                self.assertFalse((self.inputs / ".base-policy").exists())

    def test_a_builder_that_lacks_a_command_is_refused_and_the_base_is_kept(self) -> None:
        result = self.run_script(omit="useradd", omit_root="builder")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("the root lacks: useradd", result.stderr)
        self.assertTrue((self.inputs / "base.tar.zst").is_file())
        self.assertFalse((self.inputs / "builder.tar.zst").exists())

    def test_a_prepared_pair_is_reused_for_its_policy_only(self) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        self.log.write_text("")
        self.assertEqual(self.run_script().returncode, 0)
        self.assertEqual(self.log_lines(), [])
        result = self.run_script(policy="c" * 64)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("another lock", result.stderr)

    # ---- the digests that keep a cached root honest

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
        self.assertEqual(self.base_builds(), 2, "the base was built again")
        self.assertNotIn(b"tampered", (self.inputs / "base.tar.zst").read_bytes())
        self.assertEqual(self.run_script().returncode, 0)
        self.assertEqual(self.base_builds(), 2, "and the rebuilt pair is kept")

    def test_a_changed_builder_archive_is_rebuilt_and_the_intact_base_is_kept(self) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        (self.inputs / "builder.tar.zst").write_bytes(b"tampered")
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.base_builds(), 1, "the intact base is not built again")
        self.assertEqual(len(self.transactions("builder")), 4, "the builder is built again")
        self.assertNotEqual((self.inputs / "builder.tar.zst").read_bytes(), b"tampered")
        self.assertTrue(self.member("builder.tar.zst", "usr/bin"))

    def test_a_failed_rebuild_leaves_no_unverified_builder_for_the_next_run(self) -> None:
        self.assertEqual(self.run_script().returncode, 0)
        (self.inputs / "builder.tar.zst").write_bytes(b"tampered")
        self.assertNotEqual(self.run_script(fail="builder").returncode, 0)
        self.assertFalse((self.inputs / "builder.tar.zst").exists())
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.member("builder.tar.zst", "usr/bin"))

    def test_a_changed_kept_base_is_built_again_and_never_trusted(self) -> None:
        self.assertNotEqual(self.run_script(fail="builder").returncode, 0)
        (self.inputs / "base.tar.zst").write_bytes(b"tampered")
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.base_builds(), 2, "the kept base did not match its digest")
        self.assertTrue(self.member("base.tar.zst", "usr/bin"))
        self.assertTrue(self.member("builder.tar.zst", "usr/bin"))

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
            # The archive's row is gone, its bare name stands in, and the other rows are valid, which
            # sha256sum alone accepts without the strict option.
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
        self.assertNotEqual(self.run_script(fail="builder").returncode, 0)
        recorded = (self.inputs / ".base-sums").read_text().splitlines(keepends=True)
        (self.inputs / ".base-sums").write_text(
            "".join(row for row in recorded if row.endswith("  base.packages.tsv\n"))
        )
        (self.inputs / "base.tar.zst").write_bytes(b"tampered")
        self.assertEqual(self.run_script().returncode, 0)
        self.assertEqual(self.base_builds(), 2, "the kept base was built again")
        self.assertNotEqual((self.inputs / "base.tar.zst").read_bytes(), b"tampered")

    def kept_base(self) -> tuple[list[str], Path]:
        """A base the builder's failure left behind: the rows recorded for it, and a copy of the inputs to start over from."""
        self.fresh_inputs()
        self.assertNotEqual(self.run_script(fail="builder").returncode, 0)
        rows = (self.inputs / ".base-sums").read_text().splitlines(keepends=True)
        self.assertEqual(
            sorted(row.split("  ")[1].strip() for row in rows),
            ["base.packages.tsv", "base.tar.zst"],
        )
        snapshot = self.inputs.with_name("inputs.kept")
        shutil.copytree(self.inputs, snapshot, symlinks=True)
        return rows, snapshot

    def damaged_base_is_built_again(self, snapshot: Path, damage) -> None:
        """Start over from the kept base, damage its sums, tamper with its archive: it is built and verified again."""
        shutil.rmtree(self.inputs)
        shutil.copytree(snapshot, self.inputs, symlinks=True)
        damage()
        (self.inputs / "base.tar.zst").write_bytes(
            (self.inputs / "base.tar.zst").read_bytes() + b"tampered"
        )
        self.log.write_text("")
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.base_builds(), 1, "the base was built and verified again")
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
        self.assertEqual(self.base_builds(), 2, "a base without digests is built again")


if __name__ == "__main__":
    automation_shards.main()
