#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Merge an upstream commit while keeping the fork's Actions configuration."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile


FORK_PATHS = (".github/workflows", ".github/fork-sync")


def git(*args, env=None, check=True):
    result = subprocess.run(
        ["git", *args], capture_output=True, text=True, env=env
    )
    if check and result.returncode:
        raise RuntimeError(f"git {args[0]} failed:\n{result.stdout}{result.stderr}")
    return result


def merge_upstream(ref):
    if git("rev-parse", "--verify", "MERGE_HEAD", check=False).returncode == 0:
        raise RuntimeError("Complete or abort the existing merge before syncing.")
    if git("status", "--porcelain", "--untracked-files=all").stdout:
        raise RuntimeError("Refusing to sync a working tree with uncommitted files.")

    fork_sha = git("rev-parse", "HEAD").stdout.strip()
    upstream_sha = git(
        "rev-parse", "--verify", "--end-of-options", f"{ref}^{{commit}}"
    ).stdout.strip()
    ancestry = git("merge-base", "--is-ancestor", upstream_sha, fork_sha, check=False)
    if ancestry.returncode == 0:
        print(f"Already synced through upstream {upstream_sha}.")
        return
    if ancestry.returncode != 1:
        raise RuntimeError(ancestry.stderr)
    git("merge-base", fork_sha, upstream_sha)

    if git("ls-tree", upstream_sha, "--", ".github/fork-sync").stdout:
        raise RuntimeError("Upstream now uses .github/fork-sync; manual review is required.")
    for path in FORK_PATHS:
        if git("cat-file", "-t", f"{fork_sha}:{path}").stdout.strip() != "tree":
            raise RuntimeError(f"Expected a tracked directory: {path}")

    # Compute the merge using the fork's Actions files on both sides.
    with tempfile.TemporaryDirectory(prefix="kernarium-sync-index-") as scratch:
        env = dict(os.environ, GIT_INDEX_FILE=str(Path(scratch) / "index"))
        git("read-tree", upstream_sha, env=env)
        git("rm", "-r", "-f", "--cached", "--ignore-unmatch", "--", *FORK_PATHS, env=env)
        for path in FORK_PATHS:
            git("read-tree", f"--prefix={path}/", f"{fork_sha}:{path}", env=env)
        prepared_tree = git("write-tree", env=env).stdout.strip()
        prepared_sha = git(
            "commit-tree", prepared_tree, "-p", upstream_sha,
            "-m", "ci: preserve fork automation during upstream sync",
        ).stdout.strip()

    try:
        result = git("merge", "--no-ff", "--no-commit", prepared_sha, check=False)
        if result.returncode:
            conflicts = git("diff", "--name-only", "--diff-filter=U").stdout
            raise RuntimeError(
                "Upstream merge failed; manual review is required.\n"
                + result.stdout + result.stderr + conflicts
            )
        git("diff", "--cached", "--exit-code", fork_sha, "--", *FORK_PATHS)
        merged_tree = git("write-tree").stdout.strip()
    finally:
        if git("rev-parse", "--verify", "MERGE_HEAD", check=False).returncode == 0:
            git("merge", "--abort")

    # Publish only the final merge, with the original upstream commit as parent.
    merged_sha = git(
        "commit-tree", merged_tree, "-p", fork_sha, "-p", upstream_sha,
        "-m", "chore: sync upstream",
        "-m", f"Upstream-Commit: {upstream_sha}",
    ).stdout.strip()
    git("merge", "--ff-only", merged_sha)
    print(f"Synced upstream {upstream_sha}; fork workflows were preserved.")


if __name__ == "__main__":
    try:
        if len(sys.argv) != 2:
            raise RuntimeError("Usage: merge_upstream.py <upstream-commit>")
        merge_upstream(sys.argv[1])
    except (RuntimeError, OSError) as error:
        print(str(error), file=sys.stderr)
        sys.exit(1)
