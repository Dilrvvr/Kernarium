#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Make the shared sources available to the regular Steam builder runner.
set -euo pipefail
[ "$#" -ge 3 ] || { echo "Usage: run-in-builder.sh ROOT SOURCE COMMAND [ARG...]" >&2; exit 2; }
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(realpath -- "$1")
source=$(realpath -- "$2")
shift 2
[ -d "$root/mnt" ] && [ -d "$source" ] || exit 2
exec sudo -n unshare --mount -- sh -eu -c '
    root=$1 source=$2
    shift 2
    mount --bind "$source" "$root/mnt"
    mount -o remount,bind,ro "$root/mnt"
    exec "$@"
' sh "$root" "$source" "$here/../run-in-root.sh" "$root" "$@"
