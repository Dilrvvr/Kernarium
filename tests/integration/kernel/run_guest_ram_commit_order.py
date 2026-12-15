#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A page of guest RAM reaches its caller only after the host holds it again.

The guest releases free RAM to the host a chunk at a time and commits a chunk
again when the allocator first hands out one of its pages (the guest RAM
paragraph of kernel/common/README.md). Darwin keeps a released page's
contents only until it wants the memory and does not count it, so a page
written before the host commit returns is used but uncounted, and on iOS
unwired, and a hibernation could miss it. Two things must hold:

- No page of a chunk is used before the commit of the chunk returns, even by a
  second CPU that takes another page of the chunk meanwhile. A library
  inserted into the launcher (guest_ram_probe.cpp) delays every commit by a
  millisecond and then asks Darwin for the state of the range's pages. A page
  that is dirty while still marked reusable was written before the commit.
  The guest releases its free memory (``trim once``) and then every vCPU
  allocates at once, in rounds: tmpfs files, which take single pages, and
  forks, which take page tables and kernel stacks.
- The kernel never asks the host to commit past the end of guest RAM. The
  guest has ``mem=`` of whole host pages that are not a whole number of
  chunks, so its last chunk is partial, and a commit of the whole chunk would
  name pages beyond the backing; the host refuses it and the guest warns.

The run reports every failed check, not the first. It reads the whole console,
from the first line of boot, for kernel and lock-debugging reports, and fails
on a query of the pages' state that failed or came back incomplete.
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import os
import pathlib
import re
import shutil
import sys
import tempfile
import time


REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "kernel"))

from guest import Guest, GuestFile  # noqa: E402
from guest_console import console_argument  # noqa: E402
from run_guest_page_cache_trim import (  # noqa: E402
    ManagementConsole,
    number,
    pass_amounts,
)


# 256 MiB and one 16 KiB host page: whole host pages, and not a whole number of
# chunks of 128 KiB or of 32 KiB.
MEMORY = "262160K"
VCPUS = 4
BOOT_SECONDS = 180
ROUNDS = 5
# Every commit waits this long, so another CPU that takes a page of the chunk
# meanwhile has all of it to write before the commit returns.
DELAY_MICROSECONDS = 1000
# What each round must at least do: the guest releases this much, and over the
# run this many commits are delayed and this many delayed commits have every
# page of their range queried, or the run proved nothing. A run delays 3700 to
# 4400 commits, and each is sampled unless its query fails, which fails the run.
RELEASED_MINIMUM_KIB = 32 * 1024
DELAYED_MINIMUM = 500
SAMPLED_MINIMUM = 2000
# Each CPU holds this share of the memory the guest had free, in tmpfs files,
# and forks for the rest of the round.
HOLD_SHARE = 0.5
ROUND_SECONDS = 8
LOAD_TIMEOUT_SECONDS = 240

LOAD = "/opt/uml-test/ram_commit_load.py"
FILL = "/mnt/ram-commit"
COMMIT_REFUSED = "Darwin guest RAM: host could not commit"
FAILURE = re.compile(
    r"WARNING:|BUG:|Oops|Call Trace:|Kernel panic|Darwin UML panic|"
    r"Darwin POSIX|Kernel mode fault|rcu: INFO|INFO: task|"
    r"possible circular locking|possible recursive locking|"
    r"inconsistent lock state|possible irq lock inversion|possible .*deadlock"
)
LOCKDEP_STARTED = "Lock dependency validator:"

GUEST_LOAD = r"""
import os, sys, time

cpu, hold_mib, seconds, directory = (
    int(sys.argv[1]), int(sys.argv[2]), float(sys.argv[3]), sys.argv[4])
os.sched_setaffinity(0, {cpu})
block = b"\x5a" * (1 << 20)
path = f"{directory}/load{cpu}"
descriptor = os.open(path, os.O_CREAT | os.O_WRONLY | os.O_TRUNC, 0o600)
for _ in range(hold_mib):
    os.write(descriptor, block)
end = time.monotonic() + seconds
forks = 0
while time.monotonic() < end:
    for _ in range(16):
        child = os.fork()
        if child == 0:
            os._exit(0)
        os.waitpid(child, 0)
        forks += 1
os.close(descriptor)
os.unlink(path)
print(f"cpu{cpu}: held {hold_mib} MiB, {forks} forks")
"""


class Probe:
    """The control and result files of the library inserted into the launcher."""

    def __init__(self, directory: pathlib.Path) -> None:
        self._directory = directory

    def delay(self, microseconds: int) -> None:
        (self._directory / "delay").write_text(f"{microseconds}\n")

    def no_delay(self) -> None:
        (self._directory / "delay").unlink(missing_ok=True)

    def counts(self) -> dict[str, int]:
        """What the library has counted so far: releases, commits, delayed
        commits, those of them sampled and the pages that took, queries that
        failed, violating pages, and the first violating address. The library
        rewrites them every 50 ms."""
        path = self._directory / "counts"
        names = (
            "releases",
            "commits",
            "delayed",
            "sampled",
            "pages",
            "failed",
            "violations",
            "first",
        )
        for _ in range(100):
            try:
                fields = path.read_text().split()
                if len(fields) == len(names):
                    return dict(zip(names, map(int, fields)))
            except (OSError, ValueError):
                pass
            time.sleep(0.05)
        raise RuntimeError("the probe library wrote no counts: was it inserted?")

    def settled(self) -> dict[str, int]:
        """The counts after the library has certainly written the last ones."""
        time.sleep(0.2)
        return self.counts()


def one_round(
    guest: Guest, console: ManagementConsole, probe: Probe, number_of_round: int, hold_mib: int
) -> str:
    """Release the free memory, then have every vCPU allocate it again while
    every commit is slow."""
    # Memory the guest releases is memory it has used: fill most of it, free
    # it, and let one pass hand it to the host.
    guest.check_command(
        f"dd if=/dev/zero of={FILL}/fill bs=1M count={4 * hold_mib} 2>/dev/null; rm {FILL}/fill",
        120,
    )
    reply = console.accepted("trim once")
    released = pass_amounts(reply)[2]
    if released < RELEASED_MINIMUM_KIB:
        raise RuntimeError(f"round {number_of_round}: trim once replied {reply!r}")
    before = probe.settled()
    probe.delay(DELAY_MICROSECONDS)
    try:
        output = guest.check_command(
            "for cpu in " + " ".join(str(cpu) for cpu in range(VCPUS)) + "; do "
            f"python3 {LOAD} $cpu {hold_mib} {ROUND_SECONDS} {FILL} "
            "> /run/ram-commit-$cpu.log 2>&1 & done; wait; "
            "cat /run/ram-commit-*.log",
            LOAD_TIMEOUT_SECONDS,
        )
    finally:
        probe.no_delay()
    after = probe.settled()
    held = len(re.findall(r"^cpu\d+: held ", output, re.MULTILINE))
    if held != VCPUS:
        raise RuntimeError(f"round {number_of_round}: the load reported:\n{output}")
    return (
        f"round {number_of_round}: released {released // 1024} MiB, "
        f"{after['delayed'] - before['delayed']} delayed commits, "
        f"{after['violations'] - before['violations']} pages written before "
        "their commit"
    )


def run(
    emulator: pathlib.Path,
    rootfs: pathlib.Path,
    engine: str,
    library: pathlib.Path,
    private: pathlib.Path,
) -> list[str]:
    environment = dict(os.environ)
    environment["DYLD_INSERT_LIBRARIES"] = str(library.resolve())
    environment["UML_GUEST_RAM_PROBE_DIRECTORY"] = str(private)
    probe = Probe(private)
    failures: list[str] = []
    with Guest(
        emulator,
        rootfs,
        MEMORY,
        "tmpfs",
        (f"ncpus={VCPUS}", console_argument(private)),
        init_shell=True,
        engine=engine,
        environment=environment,
        payloads={LOAD: GuestFile(GUEST_LOAD.encode(), 0o755)},
    ) as guest:
        guest.boot_to_shell(BOOT_SECONDS)
        console = ManagementConsole(guest, private)
        guest.check_command(f"mkdir -p {FILL} && mount -t tmpfs tmpfs {FILL}", 30)
        available = number(
            guest.check_command(
                "echo AVAILABLE=$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)", 30
            ),
            "AVAILABLE",
        )
        hold_mib = int(available // 1024 * HOLD_SHARE) // VCPUS
        rounds = []
        for index in range(1, ROUNDS + 1):
            rounds.append(one_round(guest, console, probe, index, hold_mib))
        counts = probe.settled()
        # Every chunk's first use takes its stripe during boot, and lockdep
        # turns itself off after its first report, so the whole console is
        # read, from the first line of boot to the power-off.
        powered_off = guest.shutdown(60)
        transcript = guest.output()
        lines = len(transcript.splitlines())
        failure = FAILURE.search(transcript)
        if failure is not None:
            failures.append(
                f"the guest printed {failure[0]!r}:\n"
                + transcript[max(0, failure.start() - 2000) :][:6000]
            )
        refused = re.search(rf"^.*{COMMIT_REFUSED}.*$", transcript, re.MULTILINE)
        if refused is not None:
            failures.append(
                "the guest asked the host to commit memory it has not got: " + refused[0].strip()
            )
        if counts["violations"]:
            failures.append(
                f"{counts['violations']} pages were written before the commit "
                f"that covers them returned, the first at {counts['first']:#x}"
            )
        if counts["releases"] < 1:
            failures.append("the guest never released memory to the host")
        if counts["delayed"] < DELAYED_MINIMUM:
            failures.append(
                f"only {counts['delayed']} commits were delayed; the run needs "
                f"{DELAYED_MINIMUM} to prove anything"
            )
        if counts["failed"]:
            failures.append(
                f"{counts['failed']} queries of the pages' state failed or "
                "came back incomplete, so those ranges were not checked"
            )
        if counts["sampled"] < SAMPLED_MINIMUM:
            failures.append(
                f"only {counts['sampled']} delayed commits had every page of "
                f"their range queried; the run needs {SAMPLED_MINIMUM} to "
                "prove anything"
            )
        if not powered_off:
            failures.append("the guest did not power off")
        print("\n".join(rounds))
        print(
            f"{counts['releases']} releases, {counts['commits']} commits of "
            f"which {counts['delayed']} delayed by {DELAY_MICROSECONDS} us, "
            f"{counts['sampled']} of them sampled over {counts['pages']} "
            f"pages ({counts['failed']} queries failed), "
            f"{counts['violations']} pages written before their commit"
        )
        print(
            f"scanned {lines} console lines from the first line of boot; the "
            "lock dependency validator's start line is "
            + ("among them" if LOCKDEP_STARTED in transcript else "not among them")
        )
    return failures


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--emulator", required=True, type=pathlib.Path)
    parser.add_argument("--rootfs", required=True, type=pathlib.Path)
    parser.add_argument("--probe-library", required=True, type=pathlib.Path)
    parser.add_argument("--engine", choices=("jit", "gadgets"), default="jit")
    arguments = parser.parse_args()

    # Short, so the management console's directory fits sun_path inside it.
    private = pathlib.Path(tempfile.mkdtemp(prefix="uml-rcom-"))
    os.environ["TMPDIR"] = str(private)
    tempfile.tempdir = str(private)
    try:
        failures = run(
            arguments.emulator.resolve(),
            arguments.rootfs.resolve(),
            arguments.engine,
            arguments.probe_library,
            private,
        )
    finally:
        shutil.rmtree(private, ignore_errors=True)
    if failures:
        print("FAILED:\n" + "\n".join(failures), file=sys.stderr)
        return 1
    print(
        "no page of a chunk was written before the host held it again, and "
        "no commit passed the end of RAM"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
