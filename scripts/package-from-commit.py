#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build a device's runtimes from the commit, then package them.

Kernarium/scripts/package-ios-frameworks.sh runs this when its --sdk names the
device. The commit is resolved once. Its files are cloned into a run folder of
their own below .build, the ignored inputs the build needs (the dependency
prefixes, the accepted kernels and boot bases, the Android release) are linked in, and the
commit's own copy of the script configures and builds the runtimes there, in
folders that did not exist before, and packages them. What a package holds is
then what the commit makes: no build tree that an earlier build left, and no
edit made while packaging, can reach it.

Uncommitted changes to a runtime input are refused, unless
--ignore-uncommitted asks for the commit without them, which the package records
and the check of an application refuses. The run folder is removed
when the run ends, also after a failure or an interrupt. Each run has a folder
of its own and the package is published in one step, so two runs do not disturb
each other and a run that does not finish leaves the previous package.
"""

from __future__ import annotations

import argparse
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import packaged_runtime as record  # noqa: E402

# The ignored folders below .build that a runtime build reads, linked into the
# clone as a checkout links them.
LINKED = ("dependencies", "kernel", "android", "rootfs")
RUN_PREFIX = "kernarium-package-run."
FAMILIES = {
    "all": (record.LINUX, record.ANDROID, record.GPU),
    "android": (record.ANDROID, record.GPU),
    "x86_64": (record.X86_64, record.GPU),
}
STOP_SECONDS = 60


class Interrupted(BaseException):
    def __init__(self, number: int):
        super().__init__(number)
        self.number = number


def say(text: str) -> None:
    print(f"package-from-commit: {text}", file=sys.stderr, flush=True)


def git(*arguments: str) -> None:
    done = subprocess.run(
        ["git", *arguments],
        check=False,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=600,
    )
    if done.returncode != 0:
        raise record.RuntimeRecordError(f"git {arguments[0]} failed: {done.stderr.strip()}")


def uncommitted(root: Path, runtimes: str) -> list[str]:
    return sorted(
        {name for family in FAMILIES[runtimes] for name in record.uncommitted(root, family)}
    )


def clone_commit(root: Path, commit: str, source: Path) -> None:
    """A clone of its own, sharing the checkout's objects, at the commit."""
    git("clone", "--quiet", "--shared", "--no-checkout", "--template=", str(root), str(source))
    git(
        "-C",
        str(source),
        "-c",
        "core.hooksPath=/dev/null",
        "-c",
        "core.autocrlf=false",
        "-c",
        "advice.detachedHead=false",
        "checkout",
        "--quiet",
        "--detach",
        commit,
    )


def link_ignored_inputs(root: Path, source: Path) -> None:
    (source / ".build").mkdir()
    for name in LINKED:
        folder = root / ".build" / name
        if folder.is_dir():
            (source / ".build" / name).symlink_to(folder.resolve(), target_is_directory=True)


def run_environment(root: Path, run: Path) -> dict[str, str]:
    """The environment of the clone's script: where the package goes and what it may read of
    the checkout (the Simulator's build trees), with every path the caller named made whole."""
    environment = dict(os.environ)
    environment["KERNARIUM_PACKAGE_RUN"] = str(run)
    environment["KERNARIUM_PACKAGE_LIVE_ROOT"] = str(root)
    environment["KERNARIUM_PACKAGE_FRONT"] = str(os.getpid())
    output = environment.get("KERNARIUM_XCFRAMEWORK_OUTPUT") or str(
        root / ".build/kernarium-xcframeworks"
    )
    # Not normalized: package-output.py resolves `..` after the links before it.
    environment["KERNARIUM_XCFRAMEWORK_OUTPUT"] = os.path.join(os.getcwd(), output)
    for name in ("KERNARIUM_DEVICE_GPU_PREFIX", "KERNARIUM_SIMULATOR_GPU_PREFIX"):
        if environment.get(name):
            environment[name] = os.path.abspath(environment[name])
    return environment


def group_alive(group: int) -> bool:
    try:
        os.killpg(group, 0)
    except (ProcessLookupError, PermissionError):
        return False
    return True


def stop_group(process: subprocess.Popen) -> None:
    """Stop the clone's script and every build it started, and wait for them."""
    group = process.pid
    if not group_alive(group):
        return
    os.killpg(group, signal.SIGTERM)
    deadline = time.monotonic() + STOP_SECONDS
    while group_alive(group) and time.monotonic() < deadline:
        process.poll()
        time.sleep(0.1)
    if group_alive(group):
        os.killpg(group, signal.SIGKILL)
    process.wait(timeout=STOP_SECONDS)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, required=True, help="the checkout to package")
    parser.add_argument("--runtimes", choices=sorted(FAMILIES), required=True)
    parser.add_argument(
        "--ignore-uncommitted",
        action="store_true",
        help="package the commit although runtime inputs have uncommitted changes; "
        "no application build takes the package",
    )
    parser.add_argument("script_arguments", nargs="*", help="the packaging script's own arguments")
    options = parser.parse_args(argv)
    root = options.root.resolve()

    try:
        commit = record.head_commit(root) if record.is_work_tree(root) else None
        if commit is None:
            say(
                f"{root} is not the top level of a Git work tree with a commit, and a device "
                "package is built from a commit"
            )
            return 1
        dirty = uncommitted(root, options.runtimes)
    except record.RuntimeRecordError as error:
        say(f"error: {error}")
        return 1
    if dirty:
        listing = "".join(f"\n  {name}" for name in dirty)
        if not options.ignore_uncommitted:
            say(
                f"error: {len(dirty)} runtime input files have uncommitted changes, which a "
                f"device package never holds:{listing}\nCommit them, or pass "
                f"--ignore-uncommitted to package the commit {record.short(commit)} without them, "
                "which no application build takes."
            )
            return 1
        say(
            f"warning: packaging the commit {record.short(commit)} without the uncommitted "
            f"changes of:{listing}\nThe package records it, and no device build or archive of "
            "an application takes it."
        )

    # The script in the clone writes the record: it must hear of the flag also when this
    # program was called without it.
    arguments = list(options.script_arguments)
    if options.ignore_uncommitted and "--ignore-uncommitted" not in arguments:
        arguments.append("--ignore-uncommitted")

    handlers = (signal.SIGHUP, signal.SIGINT, signal.SIGTERM)

    def interrupted(number, frame):
        raise Interrupted(number)

    run = None
    process = None
    try:
        for number in handlers:
            signal.signal(number, interrupted)
        (root / ".build").mkdir(exist_ok=True)
        run = Path(tempfile.mkdtemp(prefix=RUN_PREFIX, dir=root / ".build")).resolve()
        source = run / "source"
        say(f"building the runtimes of {record.short(commit)} in {run}")
        clone_commit(root, commit, source)
        link_ignored_inputs(root, source)
        process = subprocess.Popen(
            [
                "/bin/sh",
                str(source / record.PACKAGING_SCRIPT),
                *arguments,
            ],
            env=run_environment(root, run),
            stdin=subprocess.DEVNULL,
            start_new_session=True,
        )
        status = process.wait()
        return status if status >= 0 else 128 - status
    except Interrupted as signalled:
        say(f"interrupted by signal {signalled.number}: the previous package is left as it was")
        return 128 + signalled.number
    except (record.RuntimeRecordError, OSError, subprocess.SubprocessError) as error:
        say(f"error: {error}")
        return 1
    finally:
        # A second signal must not leave the run folder half removed.
        for number in handlers:
            signal.signal(number, signal.SIG_IGN)
        if process is not None:
            stop_group(process)
        if run is not None:
            try:
                shutil.rmtree(run)
            except OSError as error:
                say(f"warning: could not remove the run folder {run}: {error}")


if __name__ == "__main__":
    sys.exit(main())
