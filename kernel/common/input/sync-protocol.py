#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Synchronize the private Virtio-input registration header into a kernel tree.

Every run, with or without --verify, also checks that no event type of the
header is one the tree's own input-event-codes.h already defines, so a kernel
base that grows a colliding type is caught here instead of on the wire.
"""

import sys
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tooling"))
from protocol_sync import DEFINE, literal_value, parse_args, strip_comments, sync_header

HEADER = "virtio_input_uml.h"
DESTINATION = "drivers/virtio/virtio_input_uml.h"
UPSTREAM = "include/uapi/linux/input-event-codes.h"


def numbers(text, prefix):
    """Return {name: value} for the integer macros of text whose names start with prefix."""
    values = {}
    for line in strip_comments(text).splitlines():
        define = DEFINE.match(line)
        if not define or not define.group(1).startswith(prefix):
            continue
        value = literal_value(define.group(2))
        if value is not None:
            values[define.group(1)] = value
    return values


def collisions(ours, theirs):
    return [
        f"{name} (event type {value:#x}) is also {other} in {UPSTREAM}"
        for name, value in ours.items()
        for other, other_value in theirs.items()
        if other_value == value
    ]


def main():
    parser, args = parse_args(__doc__)
    source = Path(__file__).with_name(HEADER)
    sync_header(parser, args, source, DESTINATION, "Virtio-input registration header copy is stale")
    upstream = args.kernel_source / UPSTREAM
    if not upstream.is_file():
        parser.error(f"{upstream} is missing")
    ours = numbers(source.read_text(), "VIRTIO_INPUT_UML_EV_")
    if not ours:
        parser.error(f"{HEADER} defines no event type")
    problems = collisions(ours, numbers(upstream.read_text(), "EV_"))
    if problems:
        parser.error(
            "Virtio-input registration codes collide with the kernel:\n  " + "\n  ".join(problems)
        )


if __name__ == "__main__":
    main()
