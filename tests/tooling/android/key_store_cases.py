# SPDX-License-Identifier: GPL-2.0-or-later
"""The cases of tests/support/android/key_store_refusal_cases.txt, which the tools' reader of a
guest folder and the launcher's (tests/unit/block/android_identity_tests.cpp) are both tested
against."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import os
from dataclasses import dataclass
from pathlib import Path

CASES = Path(__file__).resolve().parents[2] / "support/android/key_store_refusal_cases.txt"


@dataclass(frozen=True)
class Name:
    name: str
    locked: bool


@dataclass(frozen=True)
class Record:
    name: str
    tools_locked: bool
    launcher_recognises: bool
    content: bytes
    # The name beside it that instance.json is a link to, when it is one, and
    # whether that name is there (a link to nothing when it is not).
    link_target: str | None = None
    target_exists: bool = False


def lay_out(folder: Path, record: Record) -> None:
    """The case's instance.json in `folder`: the record, or the link and what it leads to."""
    if record.link_target is None:
        (folder / "instance.json").write_bytes(record.content)
        return
    if record.target_exists:
        (folder / record.link_target).write_bytes(record.content)
    (folder / "instance.json").symlink_to(record.link_target)


def snapshot(folder: Path) -> dict[str, bytes]:
    """What `folder` holds, a link as where it leads: a link to nothing reads."""
    return {
        entry.name: os.readlink(entry).encode() if entry.is_symlink() else entry.read_bytes()
        for entry in folder.iterdir()
    }


def read() -> tuple[list[Name], list[Record]]:
    names: list[Name] = []
    records: list[Record] = []
    for line in CASES.read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#"):
            continue
        kind, rest = line.split(" ", 1)
        if kind == "name":
            name, locked = rest.split(" ")
            assert locked in ("yes", "no"), line
            names.append(Name(name, locked == "yes"))
        elif kind == "record":
            name, tools, launcher, text = rest.split(" ", 3)
            assert tools in ("locked", "free") and launcher in ("tools", "unrecognised"), line
            content = bytes.fromhex(text[4:]) if text.startswith("hex:") else text.encode("utf-8")
            records.append(Record(name, tools == "locked", launcher == "tools", content))
        elif kind == "link":
            name, tools, launcher, target, *text = rest.split(" ", 4)
            assert tools in ("locked", "free") and launcher in ("tools", "unrecognised"), line
            content = text[0].encode("utf-8") if text else b""
            records.append(
                Record(name, tools == "locked", launcher == "tools", content, target, bool(text))
            )
        else:
            raise AssertionError(line)
    assert len(names) > 5 and len(records) > 20
    return names, records
