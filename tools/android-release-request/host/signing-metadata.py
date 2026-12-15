# SPDX-License-Identifier: GPL-2.0-or-later
"""Stream only the two key-map members of the built target-files archive."""

import io
import sys
import zipfile

members = "META/apexkeys.txt", "META/apkcerts.txt"
body = io.BytesIO()
with zipfile.ZipFile(sys.argv[1]) as source, zipfile.ZipFile(body, "w") as target:
    for name in members:
        if source.getinfo(name).file_size > 4 * 1024 * 1024:
            raise SystemExit("target key map exceeds the metadata transfer bound")
        target.writestr(name, source.read(name))
sys.stdout.buffer.write(body.getvalue())
