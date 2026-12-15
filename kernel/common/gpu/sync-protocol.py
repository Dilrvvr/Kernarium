#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Synchronize the private Virtio-GPU extensions header into a kernel tree.

Every run, with or without --verify, also checks that no feature bit, event bit,
command, response or format code of the header is one the tree's own
virtio_gpu.h already uses, or one the header uses twice, so a kernel base that
grows a colliding code is caught here instead of on the wire.
"""

import re
import sys
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tooling"))
from protocol_sync import literal_value, parse_args, strip_comments, sync_header

HEADER = "virtio_gpu_uml.h"
DESTINATION = "drivers/gpu/drm/virtio/virtgpu_uml.h"
UPSTREAM = "include/uapi/linux/virtio_gpu.h"

DEFINE = re.compile(r"^\s*#\s*define\s+(VIRTIO_GPU_\w+)\s+(.+?)\s*$")
ENUMERATOR = re.compile(r"^\s*(VIRTIO_GPU_\w+)\s*(?:=\s*(.+?))?\s*,?\s*$")

# The wire codes the header owns, by the class they must not share with the tree.
CLASSES = (
    ("feature bit", re.compile(r"^VIRTIO_GPU_F_")),
    ("event bit", re.compile(r"^VIRTIO_GPU_EVENT_")),
    ("control code", re.compile(r"^VIRTIO_GPU_(CMD|RESP)_")),
    ("format code", re.compile(r"^VIRTIO_GPU_(UML_)?FORMAT_")),
)


def numbers(text):
    """Return {name: value} for the integer macros and enumerators of text."""
    values, previous = {}, None

    for line in strip_comments(text).splitlines():
        define = DEFINE.match(line)
        if define:
            value = literal_value(define.group(2))
            if value is not None:
                values[define.group(1)] = value
            continue
        enumerator = ENUMERATOR.match(line)
        if not enumerator:
            continue
        name, expression = enumerator.groups()
        if expression is not None:
            value = literal_value(expression)
        else:
            value = None if previous is None else previous + 1
        if value is not None:
            values[name] = value
        previous = value
    return values


def collisions(ours, theirs):
    problems = []
    for label, pattern in CLASSES:
        for name, value in ours.items():
            if not pattern.match(name):
                continue
            for other, other_value in theirs.items():
                if other != name and pattern.match(other) and other_value == value:
                    problems.append(f"{name} ({label} {value:#x}) is also {other} in {UPSTREAM}")
    return problems


def duplicates(values):
    problems = []
    for label, pattern in CLASSES:
        seen = {}
        for name, value in values.items():
            if not pattern.match(name):
                continue
            if value in seen:
                problems.append(f"{name} ({label} {value:#x}) is also {seen[value]} in {HEADER}")
            seen.setdefault(value, name)
    return problems


def main():
    parser, args = parse_args(__doc__)
    source = Path(__file__).with_name(HEADER)
    sync_header(parser, args, source, DESTINATION, "Virtio-GPU extensions header copy is stale")
    upstream = args.kernel_source / UPSTREAM
    if not upstream.is_file():
        parser.error(f"{upstream} is missing")
    ours = numbers(source.read_text())
    if not any(name.startswith("VIRTIO_GPU_F_UML_") for name in ours):
        parser.error(f"{HEADER} defines no feature bit")
    problems = duplicates(ours) + collisions(ours, numbers(upstream.read_text()))
    if problems:
        parser.error("Virtio-GPU extension codes collide:\n  " + "\n  ".join(problems))


if __name__ == "__main__":
    main()
