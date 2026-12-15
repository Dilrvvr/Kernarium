#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

"""Compare Python ASTs and the statements carrying lint and type directives."""

import ast
import argparse
import io
import os
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tokenize

COMMON = runpy.run_path(str(Path(__file__).with_name("verify-common.py")))
FORMAT = COMMON["FORMAT"]
POLICY = FORMAT["POLICY"]
DIRECTIVE = re.compile(r"#\s*(?:noqa\b|type:\s*ignore\b|ruff:\s*noqa\b)", re.I)


def signature(data):
    plain = ast.parse(data)
    tree = ast.parse(data, type_comments=True)
    # TypeIgnore.lineno is a field rather than an AST position attribute.
    for entry in tree.type_ignores:
        entry.lineno = 0
    statements = [
        (index, node) for index, node in enumerate(ast.walk(tree)) if isinstance(node, ast.stmt)
    ]
    directives = []
    for token in tokenize.tokenize(io.BytesIO(data).readline):
        if token.type != tokenize.COMMENT or not DIRECTIVE.match(token.string):
            continue
        line, col = token.start
        containing = [
            (index, node)
            for index, node in statements
            if node.lineno <= line <= node.end_lineno
            and (line > node.lineno or col >= node.col_offset)
        ]
        owner = max(containing, default=(None, None), key=lambda pair: pair[0])[0]
        if owner is None:
            following = [(node.lineno, index) for index, node in statements if node.lineno > line]
            owner = min(following, default=(None, None))[1]
        directives.append((owner, bool(token.line[:col].strip()), token.string))
    shebang = data.split(b"\n", 1)[0] if data.startswith(b"#!") else None
    return (
        ast.dump(plain, include_attributes=False),
        ast.dump(tree, include_attributes=False),
        directives,
        shebang,
    )


def git_blobs(root, rev, paths):
    if not paths:
        return {}
    query = "".join(f"{rev}:{path}\n" for path in paths).encode()
    raw = FORMAT["invoke"](["/usr/bin/git", "cat-file", "--batch"], root, data=query, timeout=60)
    blobs = {}
    offset = 0
    for path in paths:
        newline = raw.find(b"\n", offset)
        if newline < 0:
            raise ValueError(f"truncated git cat-file response for {rev}:{path}")
        header = raw[offset:newline].decode()
        offset = newline + 1
        parts = header.split()
        if len(parts) != 3 or parts[1] != "blob":
            raise ValueError(f"expected blob at {rev}:{path}, got: {header}")
        size = int(parts[2])
        blobs[path] = raw[offset : offset + size]
        offset += size + 1
    return blobs


def verify_revisions(rev_range, paths):
    left_spec, sep, right_spec = rev_range.partition("..")
    if not sep or not left_spec or not right_spec or right_spec.startswith("."):
        raise ValueError("--rev-range requires two revisions as LEFT..RIGHT")
    root = Path(
        os.fsdecode(FORMAT["git"](Path.cwd(), "rev-parse", "--show-toplevel").rstrip(b"\n"))
    )
    left = FORMAT["revision"](root, left_spec)
    right = FORMAT["revision"](root, right_spec)
    left_tracked = POLICY["tracked_paths"](root, left)
    right_tracked = POLICY["tracked_paths"](root, right)
    POLICY["require_regular"](right_tracked, POLICY["MANIFEST"])
    excludes = POLICY["read_manifest"](
        FORMAT["git"](root, "show", f"{right}:{POLICY['MANIFEST']}").decode()
    )
    excluded_trees = tuple(path for path in excludes if path.endswith("/"))
    requested = [POLICY["normalized"](path.removesuffix("/")) for path in paths]

    targets = []
    for path in sorted(FORMAT["diff_paths"](root, left, right)):
        if Path(path).suffix not in {".py", ".pyi"}:
            continue
        if path in excludes or path.startswith(excluded_trees):
            continue
        if requested and not any(POLICY["covered"](path, prefix) for prefix in requested):
            continue
        left_mode = left_tracked.get(path)
        right_mode = right_tracked.get(path)
        if left_mode not in POLICY["REGULAR_MODES"] or right_mode not in POLICY["REGULAR_MODES"]:
            raise ValueError(f"{path}: Python file missing or non-regular between revisions")
        if left_mode != right_mode:
            raise ValueError(f"{path}: file mode changed ({left_mode} -> {right_mode})")
        targets.append(path)

    if not targets:
        raise ValueError("checked zero files: no changed eligible Python files between revisions")

    before_blobs = git_blobs(root, left, targets)
    after_blobs = git_blobs(root, right, targets)
    failed = []
    for path in targets:
        if signature(before_blobs[path]) != signature(after_blobs[path]):
            failed.append(path)
    if failed:
        raise ValueError(
            f"inputs differ beyond formatting ({len(failed)}/{len(targets)}): "
            + ", ".join(failed[:10])
        )
    return len(targets)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", nargs="?", type=Path)
    parser.add_argument("after", nargs="?", type=Path)
    parser.add_argument("--rev-range", help="compare two named revisions LEFT..RIGHT")
    parser.add_argument(
        "--paths", nargs="+", default=(), help="optional repository-relative paths or directories"
    )
    args = parser.parse_args()
    prog = Path(sys.argv[0]).name
    if args.rev_range is not None:
        if args.before is not None or args.after is not None:
            parser.error("--rev-range cannot be combined with positional files")
        try:
            checked = verify_revisions(args.rev_range, args.paths)
        except (OSError, ValueError, SyntaxError, subprocess.TimeoutExpired) as error:
            sys.exit(f"{prog}: {error}")
        print(f"{prog}: equivalent ({checked} files)")
        return
    if args.before is None or args.after is None or args.paths:
        parser.error("provide BEFORE and AFTER files, or --rev-range LEFT..RIGHT")
    try:
        if signature(COMMON["read"](args.before)) != signature(COMMON["read"](args.after)):
            raise ValueError("inputs differ beyond formatting")
    except (OSError, ValueError, SyntaxError, subprocess.TimeoutExpired) as error:
        sys.exit(f"{prog}: {error}")
    print(f"{prog}: equivalent")


if __name__ == "__main__":
    main()
