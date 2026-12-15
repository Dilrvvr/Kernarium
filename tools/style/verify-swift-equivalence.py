#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

"""Compare SwiftSyntax structure, token spellings and decoded string literals."""

import argparse
import os
import runpy
import subprocess
import sys
import tempfile
from pathlib import Path

COMMON = runpy.run_path(str(Path(__file__).with_name("verify-common.py")))
FORMAT = COMMON["FORMAT"]
POLICY = FORMAT["POLICY"]
invoke = FORMAT["invoke"]

SWIFT = r"""
import Foundation
import SwiftParser
import SwiftSyntax

func signature(_ node: Syntax) -> [Data] {
    if let text = node.as(StringLiteralExprSyntax.self)?.representedLiteralValue {
        return [Data("string".utf8), Data(text.utf8)]
    }
    if let list = node.as(ArrayElementListSyntax.self) {
        let total = list.count
        return [Data("arrayElementList".utf8)]
            + list.enumerated().flatMap { idx, elem -> [Data] in
                let lastCommaId = (idx + 1 == total) ? elem.trailingComma?.id : nil
                return [Data("arrayElement".utf8)]
                    + elem.children(viewMode: .sourceAccurate)
                        .filter { $0.id != lastCommaId }
                        .flatMap(signature)
                    + [Data()]
            }
            + [Data()]
    }
    if let list = node.as(DictionaryElementListSyntax.self) {
        let total = list.count
        return [Data("dictionaryElementList".utf8)]
            + list.enumerated().flatMap { idx, elem -> [Data] in
                let lastCommaId = (idx + 1 == total) ? elem.trailingComma?.id : nil
                return [Data("dictionaryElement".utf8)]
                    + elem.children(viewMode: .sourceAccurate)
                        .filter { $0.id != lastCommaId }
                        .flatMap(signature)
                    + [Data()]
            }
            + [Data()]
    }
    if let token = node.as(TokenSyntax.self) {
        return [Data(String(describing: token.tokenKind).utf8), Data(token.text.utf8)]
    }
    return [Data(String(describing: node.kind).utf8)]
        + node.children(viewMode: .sourceAccurate).flatMap(signature)
        + [Data()]
}

func stringLiterals(_ node: Syntax) -> [[Data]] {
    if let literal = node.as(StringLiteralExprSyntax.self) {
        if let text = literal.representedLiteralValue {
            return [[Data("string".utf8), Data(text.utf8)]]
        }
        return [signature(Syntax(literal))]
    }
    return node.children(viewMode: .sourceAccurate).flatMap(stringLiterals)
}

func parse(_ path: String) throws -> SourceFileSyntax {
    let source = try String(contentsOfFile: path, encoding: .utf8)
    let tree = Parser.parse(source: source)
    guard !tree.hasError else {
        fputs("Swift parse error in \(path)\n", stderr)
        exit(1)
    }
    return tree
}

let dir = CommandLine.arguments[1]
guard let count = Int(CommandLine.arguments[2]) else {
    fputs("Invalid pair count\n", stderr)
    exit(1)
}
for idx in 0..<count {
    let before = try parse("\(dir)/\(idx).before.swift")
    let after = try parse("\(dir)/\(idx).after.swift")
    let stringsEqual = stringLiterals(Syntax(before)) == stringLiterals(Syntax(after))
    let astEqual = signature(Syntax(before)) == signature(Syntax(after))
    let status = (astEqual && stringsEqual) ? "equal" : (!stringsEqual ? "string-diff" : "different")
    print("\(idx) \(status)")
}
"""


def directive(data):
    line = data.partition(b"\n")[0]
    return line if line.startswith((b"// swift-tools-version:", b"#!")) else None


def verify_pairs(root, pairs):
    directive_diffs = [
        name for name, before, after in pairs if directive(before) != directive(after)
    ]
    if directive_diffs:
        return directive_diffs, [], directive_diffs

    FORMAT["verify_swift"](root)
    swiftc = Path(invoke(["/usr/bin/xcrun", "--find", "swiftc"], root).decode().strip())
    libraries = swiftc.parents[1] / "lib/swift/host"
    with tempfile.TemporaryDirectory(prefix="verify-swift-") as scratch:
        directory = Path(scratch)
        source = directory / "verify.swift"
        binary = directory / "verify"
        pairs_dir = directory / "pairs"
        pairs_dir.mkdir()
        source.write_text(SWIFT)
        invoke(
            [
                "/usr/bin/xcrun",
                "swiftc",
                "-module-cache-path",
                directory / "cache",
                "-I",
                libraries,
                "-L",
                libraries,
                "-Xlinker",
                "-rpath",
                "-Xlinker",
                libraries,
                "-o",
                binary,
                source,
            ],
            root,
            timeout=60,
        )
        for idx, (_, before, after) in enumerate(pairs):
            (pairs_dir / f"{idx}.before.swift").write_bytes(before)
            (pairs_dir / f"{idx}.after.swift").write_bytes(after)
        result = invoke([binary, pairs_dir, str(len(pairs))], root, timeout=60).decode()

    failed = []
    string_diffs = []
    seen = set()
    for line in result.strip().splitlines():
        parts = line.split()
        if (
            len(parts) != 2
            or not parts[0].isdigit()
            or parts[1]
            not in {
                "equal",
                "string-diff",
                "different",
            }
        ):
            raise ValueError("unexpected SwiftSyntax verifier output")
        idx = int(parts[0])
        if idx < 0 or idx >= len(pairs) or idx in seen:
            raise ValueError("unexpected SwiftSyntax verifier index")
        seen.add(idx)
        if parts[1] != "equal":
            failed.append(pairs[idx][0])
            if parts[1] == "string-diff":
                string_diffs.append(pairs[idx][0])
    if len(seen) != len(pairs):
        raise ValueError("incomplete SwiftSyntax verifier output")
    return failed, string_diffs, []


def verify(before, after, args):
    failed, _, _ = verify_pairs(COMMON["SOURCE"], [("input", before, after)])
    return not failed


def git_blobs(root, rev, paths):
    if not paths:
        return {}
    query = "".join(f"{rev}:{path}\n" for path in paths).encode()
    raw = invoke(["/usr/bin/git", "cat-file", "--batch"], root, data=query, timeout=60)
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
        if Path(path).suffix != ".swift":
            continue
        if path in excludes or path.startswith(excluded_trees):
            continue
        if requested and not any(POLICY["covered"](path, prefix) for prefix in requested):
            continue
        left_mode = left_tracked.get(path)
        right_mode = right_tracked.get(path)
        if left_mode not in POLICY["REGULAR_MODES"] or right_mode not in POLICY["REGULAR_MODES"]:
            raise ValueError(f"{path}: Swift file missing or non-regular between revisions")
        if left_mode != right_mode:
            raise ValueError(f"{path}: file mode changed ({left_mode} -> {right_mode})")
        targets.append(path)

    if not targets:
        raise ValueError("checked zero files: no changed eligible Swift files between revisions")

    before_blobs = git_blobs(root, left, targets)
    after_blobs = git_blobs(root, right, targets)
    pairs = [(path, before_blobs[path], after_blobs[path]) for path in targets]
    failed, string_diffs, directive_diffs = verify_pairs(root, pairs)
    if failed:
        details = []
        if string_diffs:
            details.append(f"string literals: {', '.join(string_diffs[:5])}")
        if directive_diffs:
            details.append(f"line-1 directives: {', '.join(directive_diffs[:5])}")
        suffix = f" ({'; '.join(details)})" if details else ""
        raise ValueError(
            f"inputs differ beyond formatting ({len(failed)}/{len(targets)}): "
            + ", ".join(failed[:10])
            + suffix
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
        except (OSError, ValueError, subprocess.TimeoutExpired) as error:
            sys.exit(f"{prog}: {error}")
        print(f"{prog}: equivalent ({checked} files)")
        print(
            f"{prog}: string literals equal ({checked}/{checked}); "
            f"line-1 directives equal ({checked}/{checked})"
        )
        return
    if args.before is None or args.after is None or args.paths:
        parser.error("provide BEFORE and AFTER files, or --rev-range LEFT..RIGHT")
    try:
        failed, _, _ = verify_pairs(
            COMMON["SOURCE"], [("input", COMMON["read"](args.before), COMMON["read"](args.after))]
        )
        if failed:
            raise ValueError("inputs differ beyond formatting")
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        sys.exit(f"{prog}: {error}")
    print(f"{prog}: equivalent")


if __name__ == "__main__":
    main()
