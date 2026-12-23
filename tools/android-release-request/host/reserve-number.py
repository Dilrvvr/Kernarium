# SPDX-License-Identifier: GPL-2.0-or-later
"""Durable numbered reservation and complete-record observation."""

import os
import re
import stat
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent.parent / "requests/unit-kit"))
from unit import D3, Refusal, file_bytes, flock, path_state, require


def ledger(data, token):
    require((not data or data.endswith(b"\n")) and b"\0" not in data, "invalid ledger")
    numbers = []
    reservation = []
    for line in data.split(b"\n"):
        require(
            re.fullmatch(rb"(?:[1-9][0-9]{0,9}(?:[ \t]+#[^\r]*)?|#[^\r]*)?", line),
            "invalid ledger row",
        )
        if line and not line.startswith(b"#"):
            number = int(line.split()[0])
            numbers.append(number)
            if number == 81:
                reservation.append(line)
    if not reservation:
        return numbers, "no-81"
    return numbers, (
        "81-by-token " + token
        if len(reservation) == 1
        and re.fullmatch(rb"81 # reserved [0-9]{8} " + token.encode(), reservation[0])
        else "81-other"
    )


def check_reservation(data, token):
    numbers, status = ledger(data, token)
    require(status == "no-81" and max(numbers, default=0) == 80, "number inventory floor")


def reserve(A, path, day, token):
    require(
        re.fullmatch(r"[a-f0-9]{32}", token) and re.fullmatch(r"[0-9]{8}", day),
        "invalid reservation identity",
    )
    with flock(A / ".r38-fence"):
        if (
            path_state(A / "r38-closed") != "absent"
            and path_state(A / "r38-closed" / token) != "absent"
        ):
            raise SystemExit(73)
        with os.fdopen(
            os.open(path, os.O_RDWR | os.O_APPEND | os.O_NOFOLLOW | os.O_NONBLOCK), "rb"
        ) as stream:
            require(stat.S_ISREG(os.fstat(stream.fileno()).st_mode), "invalid ledger")
            check_reservation(stream.read(), token)
            D3(stream.fileno(), f"81 # reserved {day} {token}\n".encode())


if __name__ == "__main__":
    if sys.argv[1] == "--observe":
        try:
            print(ledger(file_bytes(Path(sys.argv[2])), sys.argv[3])[1])
        except Refusal:
            print("invalid")
        except OSError:
            print("unknown")
    else:
        try:
            A, path, day, token = sys.argv[1:]
            reserve(Path(A), Path(path), day, token)
            print("PASS build 81 reserved in the authoritative number inventory")
        except BlockingIOError:
            sys.exit(75)
        except OSError:
            sys.exit(74)
        except Refusal:
            sys.exit(1)
