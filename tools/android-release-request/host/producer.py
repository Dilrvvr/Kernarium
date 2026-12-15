# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the checkout and load release tools from the frozen Git tree."""

import io
import os
import subprocess
import sys
import tarfile
import tempfile
from contextlib import contextmanager
from pathlib import Path

TOOLS = "android/lineage-24/tools"


def git(repo, *args, allow_local=False):
    env = {name: value for name, value in os.environ.items() if not name.startswith("GIT_")}
    env.update(
        GIT_NO_LAZY_FETCH="1",
        GIT_OPTIONAL_LOCKS="0",
        GIT_ALLOW_PROTOCOL="file" if allow_local else "none",
        GIT_NO_REPLACE_OBJECTS="1",
        GIT_CONFIG_NOSYSTEM="1",
        GIT_CONFIG_GLOBAL=os.devnull,
    )
    return subprocess.run(
        ["git", "-C", repo, *args],
        env=env,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        check=True,
        timeout=30,
    ).stdout


def check(repo, revision, tree, *, allow_untracked=False):
    untracked = "no" if allow_untracked else "all"
    if (
        git(repo, "rev-parse", "HEAD").strip() != revision.encode()
        or git(repo, "rev-parse", "--verify", f"{revision}^{{tree}}").strip() != tree.encode()
        or git(repo, "status", "--porcelain", f"--untracked-files={untracked}")
    ):
        raise ValueError("a clean checkout at the pinned producer HEAD and tree is required")


@contextmanager
def tools_at(repo, revision, tree, scratch):
    check(repo, revision, tree)
    raw = git(
        repo,
        "archive",
        "--format=tar",
        revision,
        TOOLS,
        "kernel/common/artifacts",
        "kernel/common/abi",
    )
    with tempfile.TemporaryDirectory(prefix="producer-tools-", dir=scratch) as directory:
        root = Path(directory)
        with tarfile.open(fileobj=io.BytesIO(raw)) as archive:
            for member in archive:
                relative = Path(member.name)
                if relative.is_absolute() or ".." in relative.parts:
                    raise ValueError("unsafe producer archive name")
                if member.isdir():
                    (root / relative).mkdir(exist_ok=True)
                elif member.isfile():
                    with (
                        archive.extractfile(member) as source,
                        (root / relative).open("xb") as target,
                    ):
                        target.write(source.read())
                else:
                    raise ValueError("unsupported producer archive member")
        yield root / TOOLS


def checkout(repo, revision, tree, destination):
    repo = Path(repo).resolve(strict=True)
    check(repo, revision, tree, allow_untracked=True)
    git(
        repo,
        "clone",
        "--shared",
        "--no-checkout",
        "--template=",
        "--",
        str(repo),
        str(destination),
        allow_local=True,
    )
    git(destination, "-c", "core.hooksPath=" + os.devnull, "checkout", "--detach", revision)
    check(destination, revision, tree)


if __name__ == "__main__":
    if sys.argv[1:2] == ["--checkout"]:
        checkout(*sys.argv[2:])
    else:
        check(*sys.argv[1:])
