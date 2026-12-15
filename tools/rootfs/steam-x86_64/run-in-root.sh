#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run COMMAND chrooted into a Debian ROOT as root, in private mount and PID
# namespaces with /proc and /dev, so nothing it mounts outlives the command.
# Usage: run-in-root.sh ROOT COMMAND [ARG...]
set -euo pipefail
if [ "$#" -lt 2 ]; then
	printf '%s\n' 'Usage: run-in-root.sh ROOT COMMAND [ARG...]' >&2
	exit 2
fi
root=$(realpath -- "$1")
shift
[ -d "$root/proc" ] && [ -d "$root/dev" ] || {
	printf '%s\n' "run-in-root.sh: not a root: $root" >&2
	exit 2
}
exec sudo -n unshare --mount --pid --fork --mount-proc="$root/proc" -- \
	sh -c 'mount --rbind /dev "$1/dev" && mount --make-rslave "$1/dev" && root=$1 && shift && exec chroot "$root" "$@"' \
	sh "$root" "$@"
