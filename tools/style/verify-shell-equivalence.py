#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

"""Compare typed shell ASTs, ignoring <<- leading tab indentation."""

import json
from pathlib import Path
import runpy

COMMON = runpy.run_path(str(Path(__file__).with_name("verify-common.py")))


def is_quoted_delimiter(word):
    for part in (word or {}).get("Parts") or ():
        kind = part.get("Type")
        if kind in {"SglQuoted", "DblQuoted"} or (kind == "Lit" and "\\" in part.get("Value", "")):
            return True
    return False


def ends_with_continuation(line):
    stripped = line.rstrip("\r")
    return (len(stripped) - len(stripped.rstrip("\\"))) % 2 == 1


def continuation_lines(redir, lines):
    hdoc = redir.get("Hdoc")
    if lines is None or not isinstance(hdoc, dict) or is_quoted_delimiter(redir.get("Word")):
        return set()
    pos = hdoc.get("Pos") or {}
    end = hdoc.get("End") or {}
    start_line = pos.get("Line")
    end_line = end.get("Line")
    if not start_line or not end_line:
        return set()
    word_end_line = ((redir.get("Word") or {}).get("End") or {}).get("Line", 0)
    protected = set()
    # Unquoted lines consisting solely of `\`+newline are folded before Hdoc.Pos.
    line_no = start_line - 1
    while (
        line_no > word_end_line
        and line_no <= len(lines)
        and lines[line_no - 1].lstrip("\t") == "\\"
    ):
        protected.add(line_no)
        protected.add(line_no + 1)
        line_no -= 1
    for line_no in range(start_line, min(end_line, len(lines)) + 1):
        if ends_with_continuation(lines[line_no - 1]):
            protected.add(line_no)
            protected.add(line_no + 1)
    return protected


def without_heredoc_tabs(parts, protected=(), *, lines=None):
    normalized = []
    at_line_start = True
    for part in parts:
        raw_pos = (part.get("Pos") or {}).get("Line")
        raw_end = (part.get("End") or {}).get("Line")
        part = without_positions(part, lines=lines)
        if part.get("Type") == "Lit":
            value = part["Value"]
            if (
                raw_pos is not None
                and raw_end is not None
                and raw_end - raw_pos != value.count("\n")
            ):
                # A line continuation was folded inside this literal: keep indentation intact.
                at_line_start = value.endswith("\n")
                normalized.append(part)
                continue
            chunks = []
            for index, segment in enumerate(value.split("\n")):
                if index > 0:
                    at_line_start = True
                line_no = (raw_pos + index) if raw_pos is not None else None
                if at_line_start and line_no not in protected:
                    segment = segment.lstrip("\t")
                chunks.append(segment)
                if segment:
                    at_line_start = False
            value = "\n".join(chunks)
            if not value:
                continue
            part = {**part, "Value": value}
        else:
            at_line_start = False
        normalized.append(part)
    return normalized


def without_positions(value, *, lines=None):
    if isinstance(value, dict):
        result = {}
        dash_heredoc = value.get("Op") == "<<-"
        protected = continuation_lines(value, lines) if dash_heredoc else ()
        for key, member in value.items():
            if isinstance(member, dict) and set(member) == {"Offset", "Line", "Col"}:
                continue
            if key == "Hdoc" and dash_heredoc and isinstance(member, dict):
                parts = without_heredoc_tabs(
                    member.get("Parts") or (),
                    protected,
                    lines=lines,
                )
                if not parts:
                    continue
                normalized_hdoc = without_positions(member, lines=lines)
                normalized_hdoc["Parts"] = parts
                result[key] = normalized_hdoc
                continue
            result[key] = without_positions(member, lines=lines)
        return result
    if isinstance(value, list):
        return [without_positions(member, lines=lines) for member in value]
    return value


def options(parser):
    parser.add_argument("--dialect", choices=("sh", "bash", "dash", "ksh"))
    parser.add_argument("--tools-prefix")


def verify(before, after, args):
    root = COMMON["SOURCE"]
    fmt = COMMON["FORMAT"]
    dialect = fmt["shell_of"](before, args.dialect)
    if dialect is None or fmt["shell_of"](after, args.dialect) != dialect:
        raise ValueError("a common shell dialect is required")
    first_line = lambda data: data.split(b"\n", 1)[0] if data.startswith(b"#!") else None
    if first_line(before) != first_line(after):
        return False
    tools = fmt["verify_tools"](root, args.tools_prefix)
    parser = {"sh": "posix", "dash": "posix", "ksh": "mksh"}.get(dialect, dialect)
    signatures = []
    for data in (before, after):
        if dialect in {"sh", "bash"}:
            COMMON["invoke"]([f"/bin/{dialect}", "-n"], root, data)
        ast = COMMON["invoke"]([tools / "shfmt", "-ln", parser, "--to-json"], root, data)
        lines = data.decode("utf-8", errors="surrogateescape").splitlines()
        signatures.append(without_positions(json.loads(ast), lines=lines))
    return signatures[0] == signatures[1]


if __name__ == "__main__":
    COMMON["main"](verify, options)
