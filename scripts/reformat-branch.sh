#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later

# Format the intersection of branch changes and the requested sweep paths.
set -eu

if [ "$#" -lt 3 ]; then
	printf 'Usage: %s SWEEP_BASE LANGUAGE PATH [PATH ...]\n' "$0" >&2
	exit 2
fi
base=$1
language=$2
shift 2
root=$(/usr/bin/git rev-parse --show-toplevel)
runner=$(CDPATH= cd -- "$(/usr/bin/dirname -- "$0")" && pwd)/check-formatting.py
base=$(/usr/bin/git rev-parse --verify --end-of-options "$base^{commit}")
base=$(/usr/bin/git merge-base "$base" HEAD)
CDPATH= cd -- "$root"
exec python3 "$runner" --language "$language" --mode fix --scope changed \
	--base "$base" --allow-empty-diff --paths "$@"
