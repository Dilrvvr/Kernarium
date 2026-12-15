#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# bind-ios-x86-digests.sh rewrites the digest rows of an iOS x86 platform
# receipt from a built prefix: one sha256 row for every installed header and
# every installed licence file, in C-locale path order, after the receipt's
# other rows. The verifier (cmake/VerifyIosX86Prefix.cmake) holds a prefix to
# exactly those rows. Run it after a change to a pin, to the FEX series or to a
# licence has been built into a prefix, then review the receipt's diff. The
# defines: rows name the symbols each archive must define and are edited by
# hand.
set -eu

usage() {
	printf '%s\n' "Usage: dependencies/bind-ios-x86-digests.sh PREFIX RECEIPT" >&2
	exit 2
}

[ $# -eq 2 ] || usage
PREFIX=$1
RECEIPT=$2
[ -d "$PREFIX/include" ] || {
	printf '%s\n' "no include directory in $PREFIX" >&2; exit 1
}
[ -d "$PREFIX/share/uml-dependencies/licenses" ] ||
	{
		printf '%s\n' "no licence directory in $PREFIX" >&2; exit 1
	}
[ -f "$RECEIPT" ] || {
	printf '%s\n' "no receipt $RECEIPT" >&2; exit 1
}

ROWS=$(mktemp "${TMPDIR:-/tmp}/uml-bind-digests.XXXXXX")
trap 'rm -f -- "$ROWS"' EXIT HUP INT TERM
(
	CDPATH= cd -- "$PREFIX"
	find include share/uml-dependencies/licenses -type f | LC_ALL=C sort
) | while IFS= read -r path; do
	digest=$(shasum -a 256 <"$PREFIX/$path" | awk '{ print $1 }')
	printf 'sha256:%s\t%s\n' "$path" "$digest"
done >"$ROWS"
[ -s "$ROWS" ] || {
	printf '%s\n' "no header or licence in $PREFIX" >&2; exit 1
}

{
	grep -v '^sha256:' "$RECEIPT"
	cat "$ROWS"
} >"$RECEIPT.new"
mv -- "$RECEIPT.new" "$RECEIPT"
