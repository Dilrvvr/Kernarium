# SPDX-License-Identifier: GPL-2.0-or-later
"""Shared operations for synchronizing private kernel wire headers."""

import argparse
import re
from pathlib import Path

DEFINE = re.compile(r"^\s*#\s*define\s+(\w+)\s+(.+?)\s*$")
SAFE_LITERAL_EXPRESSION = re.compile(r"^[0-9a-fA-FxX<>()|+\-uUlL ]+$")


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//[^\n]*", " ", text)


def literal_value(expression):
    """Evaluate the literal-only expressions used by Virtio GPU and input."""
    expression = re.sub(r"(?<=[0-9a-fA-F])[uUlL]+\b", "", expression.strip())
    if not SAFE_LITERAL_EXPRESSION.match(expression):
        return None
    try:
        return int(eval(expression, {"__builtins__": {}}, {}))  # noqa: S307 (digits and operators only)
    except (SyntaxError, ValueError, TypeError):
        return None


def parse_args(description):
    parser = argparse.ArgumentParser(description=description)
    parser.add_argument("--kernel-source", type=Path, required=True)
    parser.add_argument("--verify", action="store_true")
    return parser, parser.parse_args()


def sync_header(parser, args, source, relative_destination, stale_message):
    destination = args.kernel_source / relative_destination
    if not (args.kernel_source / "Makefile").is_file() or not destination.parent.is_dir():
        parser.error("--kernel-source must name a prepared Linux source tree")
    if args.verify:
        if not destination.is_file() or source.read_bytes() != destination.read_bytes():
            parser.error(stale_message)
    else:
        destination.write_bytes(source.read_bytes())
