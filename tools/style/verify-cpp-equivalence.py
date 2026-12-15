#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

"""Compare raw Apple Clang token spellings and preprocessor boundaries."""

from pathlib import Path
import re
import runpy
import subprocess

COMMON = runpy.run_path(str(Path(__file__).with_name("verify-common.py")))
TOKEN = re.compile(
    rb"(\w+) '(.*?)'\t([^\n]*?(?:\[UnClean='.*?'\][^\n]*?)?)"
    rb"\tLoc=<<stdin>:[0-9]+:[0-9]+>\n",
    re.S,
)


def signature(data, language):
    root = COMMON["SOURCE"]
    result = subprocess.run(
        ["/usr/bin/xcrun", "clang", "-cc1", "-x", language, "-dump-raw-tokens", "-"],
        cwd=root,
        input=data,
        capture_output=True,
        timeout=25,
    )
    if result.returncode:
        raise ValueError(f"Clang raw lexer failed: {result.stderr.decode(errors='replace')}")
    offset = 0
    tokens = []
    directive = []
    spaced = False
    while offset < len(result.stderr):
        token = TOKEN.match(result.stderr, offset)
        if not token:
            raise ValueError("could not parse Clang raw tokens")
        offset = token.end()
        kind, spelling, flags = token.groups()
        if kind == b"comment" or (kind == b"unknown" and spelling.isspace()):
            spaced = True
            continue
        begins_line = b"[StartOfLine]" in flags
        if directive and begins_line:
            tokens.append(tuple(directive))
            directive = []
        if directive or (begins_line and kind == b"hash"):
            if (
                len(directive) == 3
                and directive[1][1] == b"define"
                and kind == b"l_paren"
                and spaced
            ):
                directive.append((b"space", b" "))
            directive.append((kind, spelling))
        else:
            tokens.append((kind, spelling))
        spaced = False
    if directive:
        tokens.append(tuple(directive))
    return tokens


def verify(before, after, args):
    if before == after:
        return True
    tokens = signature(before, args.language)
    if tokens != signature(after, args.language):
        return False
    # Whitespace between tokens is observable after macro stringification.
    # Includes, compiler flags and generated definitions can all introduce
    # stringifying macros. Only an explicitly standalone input can use stdin.
    unverified = COMMON["Unverified"]
    if not args.standalone:
        raise unverified("preprocessing requires the owning compile commands")
    command = ["/usr/bin/xcrun", "clang", "-E", "-P", "-x", args.language, "-"]
    root = COMMON["SOURCE"]
    expand = COMMON["invoke"]
    try:
        return signature(expand(command, root, before), args.language) == signature(
            expand(command, root, after), args.language
        )
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        raise unverified(f"standalone preprocessing failed: {error}") from error


def options(parser):
    parser.add_argument(
        "--language", choices=("c", "c++", "objective-c", "objective-c++"), default="c++"
    )
    parser.add_argument(
        "--standalone",
        action="store_true",
        help="preprocess self-contained snippets without project compile flags",
    )


if __name__ == "__main__":
    COMMON["main"](verify, options)
