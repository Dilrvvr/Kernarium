# SPDX-License-Identifier: GPL-2.0-or-later
"""State shared by the media runner's stand-in guest and tool process."""

import json
from pathlib import Path
import tempfile


def write_state(path: Path, data: dict) -> None:
    handle = tempfile.NamedTemporaryFile(
        mode="w", encoding="utf-8", dir=path.parent, prefix=f".{path.name}.", delete=False
    )
    pending = Path(handle.name)
    try:
        with handle:
            json.dump(data, handle)
        pending.replace(path)
    finally:
        pending.unlink(missing_ok=True)
