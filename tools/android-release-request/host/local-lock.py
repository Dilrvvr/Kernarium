# SPDX-License-Identifier: GPL-2.0-or-later
"""Durable local authority underneath the Mac fence."""

import os
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent.parent / "requests/unit-kit"))
from unit import (
    D1,
    D2,
    D4,
    DIR,
    Refusal,
    directory,
    flock,
    mark_closed,
    noreplace,
    path_state,
    read,
    require,
)


def mark(A, token):
    closed = A / "r38-closed"
    D1(closed, True)
    mark_closed(closed / token)


def mutate(action, path, owner):
    token = owner.split()[-1]
    require(re.fullmatch(r"[a-f0-9]{32}", token), "invalid token")
    A = path.parent
    with flock(A / ".r38-fence"):
        if action == "close":
            mark(A, token)
        elif action == "acquire":
            if (
                path_state(A / "r38-closed") != "absent"
                and path_state(A / "r38-closed" / token) != "absent"
            ):
                raise SystemExit(73)
            candidate = A / (".r38-local-" + token)
            D1(candidate)
            D2(candidate / "owner", (owner + "\n").encode())
            with directory(A) as fd:
                noreplace(fd, fd, candidate.name, path.name)
                D4(fd)
        elif action == "release":
            mark(A, token)
            require(read(path / "owner") == owner + "\n", "local lock owner mismatch")
            retired = ".r38-retired-" + token
            with directory(A) as fd:
                noreplace(fd, fd, path.name, retired)
                D4(fd)
                child = os.open(retired, DIR, dir_fd=fd)
                try:
                    os.unlink("owner", dir_fd=child)
                    D4(child)
                finally:
                    os.close(child)
                os.rmdir(retired, dir_fd=fd)
                D4(fd)
        else:
            raise Refusal("invalid Mac lock action")


if __name__ == "__main__":
    try:
        command, path, owner = sys.argv[1:]
        mutate(command, Path(path), owner)
    except (FileExistsError, BlockingIOError):
        sys.exit(75)
    except OSError:
        sys.exit(74)
    except Refusal as error:
        print(error, file=sys.stderr)
        sys.exit(1)
