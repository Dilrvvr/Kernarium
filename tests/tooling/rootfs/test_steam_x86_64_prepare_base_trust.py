#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""What the roots' preparation script trusts, and how it ends.

The script runs against the stub tools of `test_steam_x86_64_prepare_base.py`, whose gpg judges a signature by its
bytes. Here: the keyring package's own signature, the Debian packages the script unpacks and runs as root, the
agents of the private keyring when the build fails, and a cache whose publication a kill cut short.
"""

from __future__ import annotations

import sys
from pathlib import Path

__import__("sys").dont_write_bytecode = True

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.append(str(Path(__file__).resolve().parents[1] / "kernarium"))
import automation_shards  # noqa: E402
import test_steam_x86_64_prepare_base as fixture  # noqa: E402
from test_steam_x86_64_prepare_base import (  # noqa: E402
    HOST_DEBS,
    KEYRING,
    MASTER_KEYS,
    POLICY,
    SIGNER,
    host_argument,
    host_deb,
    signature_over,
)

KILL_CLEANUP = "gpgconf --homedir <inputs>/.pacman-work/gnupg --kill all"
BAD_KEYRING_SIGNATURE = "the keyring package signature does not verify"


class Harness(fixture.PrepareBaseHarness):
    def keyring(self) -> Path:
        return self.inputs / "arch/packages" / KEYRING

    def set_signature(self, data: bytes) -> None:
        signature = self.keyring().with_name(f"{KEYRING}.sig")
        signature.unlink(missing_ok=True)
        signature.write_bytes(data)

    def pacman_ran(self) -> bool:
        return any(line.startswith("pacman -U") for line in self.log_lines())

    def agents_stopped(self) -> bool:
        return any(line.startswith(KILL_CLEANUP) for line in self.log_lines())

    def unpacked(self) -> list[str]:
        return [
            line.removeprefix("dpkg-deb -x ")
            for line in self.log_lines()
            if line.startswith("dpkg-deb -x ")
        ]


class KeyringSignature(Harness):
    def good(self) -> bytes:
        return signature_over(self.keyring().read_bytes())

    def test_the_signature_is_verified_in_the_private_ring_before_any_transaction(self) -> None:
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        lines = self.log_lines()
        verified = [index for index, line in enumerate(lines) if line.startswith("gpg --verify")]
        self.assertEqual(len(verified), 1)
        packages = "<inputs>/arch/packages"
        self.assertEqual(
            lines[verified[0]],
            f"gpg --verify <inputs>/.pacman-work/gnupg {packages}/{KEYRING}.sig {packages}/{KEYRING}",
        )
        # The ring is populated, and its trust checked, before it judges anything.
        self.assertLess(lines.index("pacman-key --populate archlinux"), verified[0])
        first_transaction = next(i for i, line in enumerate(lines) if line.startswith("pacman -U"))
        self.assertLess(verified[0], first_transaction)

    def test_the_signature_is_judged_at_the_pinned_time(self) -> None:
        # The stub gpg refuses to verify in a ring whose configuration does not fake the pinned time.
        self.assertEqual(self.run_script().returncode, 0)
        self.assertEqual(len([line for line in self.log_lines() if "gpg --verify" in line]), 1)

    def test_a_key_the_masters_trust_fully_or_ultimately_is_accepted(self) -> None:
        for trust in ("fully", "ultimate"):
            with self.subTest(trust=trust):
                self.fresh_inputs()
                result = self.run_script(ring=f"{SIGNER}:{trust}")
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_file_of_several_signatures_is_accepted_when_each_is_good_and_trusted(self) -> None:
        self.set_signature(self.good() + signature_over(self.keyring().read_bytes(), "second"))
        result = self.run_script(ring=f"{SIGNER}:fully second:ultimate")
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_signature_that_does_not_verify_stops_the_build_before_pacman_runs(self) -> None:
        data = self.keyring().read_bytes()
        other = b"a package that was signed, and is not this one"
        cases = {
            "a signature over other bytes": (signature_over(other), f"{SIGNER}:fully"),
            "a signature by a key the ring lacks": (
                signature_over(data, "stranger"),
                f"{SIGNER}:fully",
            ),
            "a key of marginal trust": (None, f"{SIGNER}:marginal"),
            "a key of undefined trust": (None, f"{SIGNER}:undefined"),
            "a key that is never trusted": (None, f"{SIGNER}:never"),
            "a key that has expired": (None, f"{SIGNER}:expired"),
            "a key that was revoked": (None, f"{SIGNER}:revoked"),
            "bytes that are no signature": (b"signature", f"{SIGNER}:fully"),
            "an empty file": (b"", f"{SIGNER}:fully"),
            "a good signature and one over other bytes": (
                self.good() + signature_over(other),
                f"{SIGNER}:fully",
            ),
            "a good signature and one by a key the ring lacks": (
                self.good() + signature_over(data, "stranger"),
                f"{SIGNER}:fully",
            ),
            "a good signature whose trust gpg does not report": (None, f"{SIGNER}:unreported"),
            "a good signature, then one whose trust gpg does not report": (
                self.good() + signature_over(data, "second"),
                f"{SIGNER}:fully second:unreported",
            ),
            "a signature whose trust gpg does not report, then a good one": (
                signature_over(data, "second") + self.good(),
                f"{SIGNER}:fully second:unreported",
            ),
            "a good signature and one by a marginal key": (
                self.good() + signature_over(data, "second"),
                f"{SIGNER}:fully second:marginal",
            ),
        }
        for name, (signature, ring) in cases.items():
            with self.subTest(name):
                self.fresh_inputs()
                if signature is not None:
                    self.set_signature(signature)
                result = self.run_script(ring=ring)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(BAD_KEYRING_SIGNATURE, result.stderr)
                self.assertFalse(self.pacman_ran())
                self.assertFalse((self.inputs / "base.tar.zst").exists())
                self.assertTrue(self.agents_stopped())

    def test_gpg_must_succeed_whatever_its_status_lines_say(self) -> None:
        result = self.run_script(environment={"STUB_GPG_EXIT": "2"})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(BAD_KEYRING_SIGNATURE, result.stderr)
        self.assertTrue(any("gpg --verify" in line for line in self.log_lines()))
        self.assertFalse(self.pacman_ran())

    def test_the_sidecar_must_be_a_file_of_its_own(self) -> None:
        signature = self.keyring().with_name(f"{KEYRING}.sig")
        for name in ("a missing signature", "a signature that is a link"):
            with self.subTest(name):
                self.fresh_inputs()
                if name == "a missing signature":
                    signature.unlink()
                else:
                    (self.inputs / "copy.sig").write_bytes(self.good())
                    signature.unlink()
                    signature.symlink_to(self.inputs / "copy.sig")
                result = self.run_script()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(BAD_KEYRING_SIGNATURE, result.stderr)
                self.assertFalse(self.pacman_ran())

    def test_the_masters_are_trusted_before_the_signature_is_asked_of_the_ring(self) -> None:
        result = self.run_script(trusted=MASTER_KEYS[:-1])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("is not trusted after populating", result.stderr)
        self.assertEqual([line for line in self.log_lines() if "gpg --verify" in line], [])


class HostPackages(Harness):
    def test_exactly_the_named_packages_are_unpacked_in_the_order_given(self) -> None:
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.unpacked(), HOST_DEBS)

    def test_another_package_of_the_cache_is_never_unpacked(self) -> None:
        # A version the lock does not pin, one that sorts after the pinned file, one that sorts before it, and
        # a file that is no package at all.
        stale = [
            "pacman-package-manager_9.9.9-1_amd64.deb",
            "zzz-extra_1_amd64.deb",
            "aaa-extra_1_amd64.deb",
            "notes.txt",
        ]
        for name in stale:
            (self.inputs / "host" / name).write_bytes(b"stale")
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.unpacked(), HOST_DEBS)
        for name in stale:
            self.assertEqual((self.inputs / "host" / name).read_bytes(), b"stale")

    def test_an_older_pin_runs_while_the_newer_package_stays_in_the_cache(self) -> None:
        older = "makepkg_6.1.0-1_amd64.deb"
        content = b"the older makepkg"
        (self.inputs / "host" / older).write_bytes(content)
        host = [host_argument(name) for name in HOST_DEBS[:3]] + [host_argument(older, content)]
        result = self.run_script(host=host)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.unpacked(), [*HOST_DEBS[:3], older])
        self.assertTrue((self.inputs / "host" / HOST_DEBS[3]).is_file())

    def test_a_named_package_that_is_not_the_one_pinned_is_refused_before_anything_runs(
        self,
    ) -> None:
        for name in HOST_DEBS:
            with self.subTest(name):
                self.fresh_inputs()
                (self.inputs / "host" / name).write_bytes(b"another package")
                result = self.run_script()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(
                    f"the host package {name} is not the one the lock pins", result.stderr
                )
                self.assertEqual(self.log_lines(), [])
                self.assertFalse((self.inputs / "base.tar.zst").exists())

    def test_a_named_package_the_cache_lacks_is_refused_before_anything_runs(self) -> None:
        for name in HOST_DEBS:
            with self.subTest(name):
                self.fresh_inputs()
                path = self.inputs / "host" / name
                path.unlink()
                result = self.run_script()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(f"the cache lacks the host package {name}", result.stderr)
                self.assertEqual(self.log_lines(), [])
        for name, make in {
            "a directory": lambda path: path.mkdir(),
            "a link": lambda path: path.symlink_to(self.inputs / "copy.deb"),
        }.items():
            with self.subTest(name):
                self.fresh_inputs()
                (self.inputs / "copy.deb").write_bytes(host_deb(HOST_DEBS[0]))
                path = self.inputs / "host" / HOST_DEBS[0]
                path.unlink()
                make(path)
                result = self.run_script()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("the cache lacks the host package", result.stderr)
                self.assertEqual(self.log_lines(), [])

    def test_a_malformed_argument_is_refused_before_anything_is_touched(self) -> None:
        good = host_argument(HOST_DEBS[0])
        digest = good.split(":")[0]
        cases = {
            "no package at all": ([], "no host package is named"),
            "no digest": ([HOST_DEBS[0]], "not a SHA-256"),
            "a short digest": ([f"{digest[:63]}:{HOST_DEBS[0]}"], "not a SHA-256"),
            "a long digest": ([f"{digest}0:{HOST_DEBS[0]}"], "not a SHA-256"),
            "an upper case digest": ([f"{digest.upper()}:{HOST_DEBS[0]}"], "not a SHA-256"),
            "a digest that is no hexadecimal": ([f"{'g' * 64}:{HOST_DEBS[0]}"], "not a SHA-256"),
            "an empty name": ([f"{digest}:"], "not a plain host package name"),
            "a name with a directory": (
                [f"{digest}:../{HOST_DEBS[0]}"],
                "not a plain host package name",
            ),
            "a name that is a path": (
                [f"{digest}:/etc/{HOST_DEBS[0]}"],
                "not a plain host package name",
            ),
            "a name that is an option": ([f"{digest}:-x.deb"], "not a plain host package name"),
            "a hidden name": ([f"{digest}:.hidden.deb"], "not a plain host package name"),
            "a name with a space": ([f"{digest}:a b.deb"], "not a plain host package name"),
            "a name that is no package": ([f"{digest}:makepkg.tar"], "not a host package name"),
            "a package named twice": ([good, good], "is named twice"),
        }
        for name, (host, message) in cases.items():
            with self.subTest(name):
                result = self.run_script(host=host)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stderr)
                # Nothing is touched: no unpacking, no work directory, no root.
                self.assertEqual(self.log_lines(), [])
                self.assertFalse((self.inputs / ".pacman-work").exists())
                self.assertEqual(sorted(self.inputs.glob("*.tar.zst")), [])

    def test_the_policy_must_be_a_digest(self) -> None:
        for policy in ("", "a" * 63, "A" * 64, "z" * 64):
            with self.subTest(policy=policy):
                result = self.run_script(policy=policy)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("the policy is not a SHA-256", result.stderr)
                self.assertEqual(self.log_lines(), [])


class Cleanup(Harness):
    def test_the_agents_are_stopped_whichever_step_of_the_keyring_fails(self) -> None:
        cases = {
            "the keyring cannot be initialized": {"key_fail": "init"},
            "the keys cannot be populated": {"key_fail": "populate"},
            "a master key is not trusted": {"trusted": MASTER_KEYS[1:]},
            "the signature does not verify": {"ring": ""},
        }
        for name, options in cases.items():
            with self.subTest(name):
                self.fresh_inputs()
                result = self.run_script(**options)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(self.pacman_ran())
                self.assertTrue(self.agents_stopped(), self.log_lines())

    def test_no_agent_is_stopped_before_there_is_a_keyring(self) -> None:
        # A failure before the keyring exists has nothing to stop.
        self.keyring().unlink()
        self.assertNotEqual(self.run_script().returncode, 0)
        self.assertFalse(self.agents_stopped())


class Publication(Harness):
    """The archives are renamed into place first and the sums and the policy are written after them."""

    def publish(self) -> None:
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.base_builds(), 1)
        self.log.write_text("")

    def test_archives_the_publication_did_not_finish_are_built_again(self) -> None:
        policy = self.inputs / ".roots-policy"
        sums = self.inputs / ".roots-sums"
        cases = {
            "the policy was never written": lambda: policy.unlink(),
            "neither the sums nor the policy were written": lambda: (
                policy.unlink(),
                sums.unlink(),
            ),
            "the policy file is empty": lambda: policy.write_text(""),
            "the policy file holds a line of nothing": lambda: policy.write_text("\n"),
            "the policy was cut short": lambda: policy.write_text(POLICY[:20]),
            "the policy was cut short before its line ended": lambda: policy.write_text(
                POLICY[:63]
            ),
            "the policy has more than a digest": lambda: policy.write_text(f"{POLICY}\n{POLICY}\n"),
            "the policy is no digest": lambda: policy.write_text("z" * 64 + "\n"),
        }
        for name, damage in cases.items():
            with self.subTest(name):
                self.fresh_inputs()
                self.publish()
                damage()
                result = self.run_script()
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("not completely published", result.stdout)
                # The base is intact and is reused; the builder is made again.
                self.assertEqual(self.transactions("base"), [])
                self.assertEqual(len(self.transactions("builder")), 2)
                self.assertEqual(policy.read_text().strip(), POLICY)
                self.assertEqual(len(sums.read_text().splitlines()), 4)
                self.log.write_text("")
                self.assertEqual(self.run_script().returncode, 0)
                self.assertEqual(self.log_lines(), [], "and the published pair is then kept")

    def test_a_damaged_base_is_built_again_with_the_unfinished_publication(self) -> None:
        self.publish()
        (self.inputs / ".roots-policy").unlink()
        (self.inputs / "base.tar.zst").write_bytes(b"tampered")
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.base_builds(), 1, "a base that is not intact is not kept")
        self.assertNotEqual((self.inputs / "base.tar.zst").read_bytes(), b"tampered")

    def test_the_policy_of_another_lock_is_still_refused(self) -> None:
        self.publish()
        (self.inputs / ".roots-policy").write_text("b" * 64 + "\n")
        result = self.run_script()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("belong to another lock", result.stderr)
        self.assertEqual(self.log_lines(), [])
        self.assertTrue((self.inputs / "builder.tar.zst").is_file())

    def test_the_markers_of_a_published_pair_are_dropped_before_its_roots_are_replaced(
        self,
    ) -> None:
        self.publish()
        # With one archive gone nothing says the pair is another lock's; the roots are made again, and a kill
        # on the way must not leave the new archives under the markers of the old.
        (self.inputs / "builder.tar.zst").unlink()
        result = self.run_script(fail="builder")
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse((self.inputs / ".roots-policy").exists())
        self.assertFalse((self.inputs / ".roots-sums").exists())
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((self.inputs / ".roots-policy").read_text().strip(), POLICY)


if __name__ == "__main__":
    automation_shards.main()
