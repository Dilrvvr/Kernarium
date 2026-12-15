#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

"""Compare CMake command names and exact argument spellings."""

from pathlib import Path
import re
import runpy

COMMON = runpy.run_path(str(Path(__file__).with_name("verify-common.py")))
TOKEN = re.compile(
    rb"""
    (?P<space>\s+)
    | (?P<bracket>\#?\[(?P<equals>=*)\[.*?\](?P=equals)\])
    | (?P<comment>\#[^\n]*)
    | (?P<quoted>"(?:\\[\s\S]|[^"\\])*")
    | (?P<paren>[()])
    | (?P<word>(?:\\[\s\S]|[^\s()[\#"\\]|\[(?![=]*\[))+)
""",
    re.S | re.X,
)
NAME = re.compile(rb"[A-Za-z_][A-Za-z0-9_]*")


def commands(data):
    tokens = []
    offset = 0
    adjacent = False
    while offset < len(data):
        match = TOKEN.match(data, offset)
        if not match:
            raise ValueError(f"unsupported CMake syntax at byte {offset}")
        value = match[0]
        offset = match.end()
        if match.lastgroup in {"space", "comment"} or value.startswith(b"#"):
            adjacent = False
            continue
        # A legacy unquoted argument can contain an adjacent quoted part,
        # for example -DNAME="a b". Its spelling includes that boundary.
        argument = match.lastgroup != "paren"
        if adjacent and argument:
            tokens[-1] += value
        else:
            tokens.append(value)
        adjacent = argument
    result = []
    offset = 0
    while offset < len(tokens):
        name = tokens[offset]
        if not NAME.fullmatch(name) or tokens[offset + 1 : offset + 2] != [b"("]:
            raise ValueError("expected a CMake command invocation")
        offset += 2
        depth = 1
        args = []
        while offset < len(tokens) and depth:
            token = tokens[offset]
            offset += 1
            depth += (token == b"(") - (token == b")")
            if depth:
                args.append(token)
        if depth:
            raise ValueError("unterminated CMake command")
        result.append((name.lower(), args))
    return result


if __name__ == "__main__":
    COMMON["main"](lambda before, after, args: commands(before) == commands(after))
