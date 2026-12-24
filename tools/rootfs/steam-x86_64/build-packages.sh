#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build the image's own packages (metadata/rebuilt-packages.tsv) from Arch's recipes, without network, in
# the build-only root `prepare-inputs.py --packages` prepared. Status 0 with OUTPUT/receipt.json once every
# row has its package or Arch's with the reason, 3 while rows are left (run it again).
# Usage: build-packages.sh --inputs DIR --work DIR --output DIR [--only BASE]... [--budget SECONDS]
#        [--timeout SECONDS] [--jobs N]
set -euo pipefail
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
[ "$(uname -s)-$(uname -m)" = Linux-x86_64 ] || {
	printf '%s\n' 'build-packages.sh: native x86-64 Linux is required' >&2; exit 1
}
for tool in sudo unshare zstd tar git ip timeout flock taskset python3; do
	command -v "$tool" >/dev/null || {
		printf 'build-packages.sh: the build host lacks %s\n' "$tool" >&2; exit 1
	}
done
exec python3 -B "$here/package_stage.py" "$@"
