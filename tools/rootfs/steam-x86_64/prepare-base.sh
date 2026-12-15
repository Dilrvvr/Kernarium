#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Network preparation of the Debian roots, called by prepare-inputs.py only.
# The base root is what the image ships; the builder root is that root plus
# the development packages the splash renderer, the VA-API backend and the
# guest graphics runtime build against.
# Usage: prepare-base.sh INPUTS POLICY INDEX_SUMS_DIRECTORY [RESOLVER]
# RESOLVER is the host file the builder root reads names through.
set -euo pipefail
inputs=$1
policy=$2
sums_directory=$3
resolver=${4:-/etc/resolv.conf}
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
base=$inputs/base-root
builder=$inputs/builder-root
fail()
{
	printf '%s\n' "prepare-base.sh: $*" >&2
	exit 1
}
# A kept archive is reused only when the sums recorded as it was made are a
# regular file whose lines are exactly one digest row for each name given after it
# (a line that is no row, a repeat or another name leaves the lists unequal), and
# every one of those names is a regular file that still matches its digest. A row
# that matches proves nothing about a file it does not name, so the names come
# first. The check is strict, because sha256sum skips a line that is no row (a bare
# archive name, which the name comparison cannot tell from a row) and passes the
# rest. A file that does not match is rebuilt, never trusted or extracted.
intact()
{
	local sums=$1 listed expected name
	shift
	[ -f "$inputs/$sums" ] && [ ! -L "$inputs/$sums" ] || return 1
	listed=$(sed 's/^[0-9a-f]\{64\}  //' "$inputs/$sums" | LC_ALL=C sort)
	expected=$(printf '%s\n' "$@" | LC_ALL=C sort)
	[ "$listed" = "$expected" ] || return 1
	for name in "$@"; do
		[ -f "$inputs/$name" ] && [ ! -L "$inputs/$name" ] || return 1
	done
	(CDPATH= cd -- "$inputs" && sha256sum --check --strict --status -- "$sums")
}
# A prepared pair is reused only for the policy that made it, so a changed
# package list or snapshot is never silently kept.
if [ -f "$inputs/base.tar.zst" ] && [ -f "$inputs/builder.tar.zst" ]; then
	test "$(cat "$inputs/.roots-policy" 2>/dev/null)" = "$policy" ||
		fail 'the prepared roots belong to another lock; remove them first'
	if intact .roots-sums base.tar.zst base.packages.tsv builder.tar.zst builder.packages.tsv; then
		exit 0
	fi
	printf '%s\n' 'prepare-base.sh: the prepared roots do not match their recorded digests; building them again'
	rm -f "$inputs/.roots-policy" "$inputs/.roots-sums" "$inputs/builder.tar.zst" "$inputs/builder.packages.tsv"
fi
# The builder resolves names through the host's resolver and apt cannot, so a
# host without one stops here and not after the base root is built.
grep -q '^nameserver' "$resolver" 2>/dev/null || fail "the host resolver file has no nameserver: $resolver"
sudo -n rm -rf -- "$base" "$builder"

# The commands the image build and the guest's boot run inside this root. A
# package list that lacks one fails here and not when the image is sealed.
check_base_commands()
{
	missing=
	for command in agetty blkid e2fsck getent ldconfig ldd locale-gen mkfs.ext4 mount mountpoint \
		passwd pgrep python3 runuser sudo systemctl timeout udevadm useradd usermod; do
		found=
		for directory in usr/bin usr/sbin; do
			if sudo -n test -e "$base/$directory/$command"; then found=1; fi
		done
		[ -n "$found" ] || missing="$missing $command"
	done
	[ -z "$missing" ] || fail "the base root lacks:$missing"
}

# Check the files APT acquired before installing anything into either root.
# mmdebstrap passes only the root path to its hook. The sums directory is a
# basename in the same input cache and is interpolated into the hook.
case "$sums_directory" in
	''|.|..|*[!a-zA-Z0-9._-]*) fail 'invalid index sums directory' ;;
esac
verify_indexes='{
	index_error()
	{
		printf "%s\n" "prepare-base.sh: $*" >&2
		exit 1
	}
	sums="$1/../'"$sums_directory"'/debian-inrelease.sha256"
	[ -f "$sums" ] && [ ! -L "$sums" ] || index_error "unsafe APT checksum file: $sums"
	CDPATH= cd -- "$1/var/lib/apt/lists" || index_error "cannot open APT lists"
	listed=$(sed "s/^[0-9a-f]\{64\}  //" "$sums" | LC_ALL=C sort)
	newline="
"
	present=
	for name in *Release* .*Release*; do
		[ -e "$name" ] || [ -L "$name" ] || continue
		[ -f "$name" ] && [ ! -L "$name" ] || index_error "unsafe APT Release file: $name"
		case "$name" in
			*"$newline"*) index_error "APT Release filename contains a newline" ;;
		esac
		present="$present$name$newline"
	done
	present=$(printf "%s" "$present" | LC_ALL=C sort)
	[ -n "$listed" ] && [ "$listed" = "$present" ] ||
		index_error "APT Release files differ from their checksum list (expected: $listed, found: $present)"
	sha256sum --check --strict -- "$sums"
}'

# The base root is kept once built, for this policy, so a failure in the
# builder does not repeat the base's download and installation.
if [ "$(cat "$inputs/.base-policy" 2>/dev/null)" = "$policy" ] && intact .base-sums base.tar.zst base.packages.tsv; then
	printf '%s\n' 'prepare-base.sh: the base root of this lock is already built'
else
	rm -f "$inputs/.base-policy" "$inputs/.base-sums" "$inputs/base.tar.zst" "$inputs/base.packages.tsv"
	include=$(paste -sd, "$inputs/base.list")
	# The packages the base takes from trixie-backports, as packages/backports.txt names them.
	backports=$(paste -sd' ' "$inputs/backports.list")
	hooks=()
	if [ -n "$backports" ]; then
		hooks+=(--customize-hook="chroot \"\$1\" env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends -t trixie-backports $backports")
	fi
	sources=()
	while IFS= read -r line; do sources+=("$line"); done < "$inputs/debian-sources.list"
	# mmdebstrap installs the base set and Essential in one apt run; the backports
	# come after it, from source lines that carry the suite as not automatic.
	# Use mmdebstrap's APT configuration for the checked update in the setup hook.
	# Skipping its own update keeps package selection on those verified indexes.
	update_hook='CDPATH= cd -- "$1" && APT_CONFIG="${MMDEBSTRAP_APT_CONFIG:?}" apt-get update --error-on=any && '
	sudo -n mmdebstrap --mode=root --variant=minbase --architectures=amd64 \
		--skip=update --setup-hook="$update_hook$verify_indexes" \
		--include="$include" ${hooks[@]+"${hooks[@]}"} \
		trixie "$base" "${sources[@]}"
	test -z "$(sudo -n chroot "$base" dpkg --audit)"
	test -z "$(sudo -n chroot "$base" dpkg --print-foreign-architectures)"
	check_base_commands
	sudo -n chroot "$base" dpkg-query -W -f='${binary:Package}\t${Version}\n' | sort > "$inputs/base.packages.tsv"
	sudo -n tar --zstd -cf "$inputs/base.tar.zst.partial" -C "$base" .
	sudo -n chown "$(id -u):$(id -g)" "$inputs/base.tar.zst.partial"
	mv "$inputs/base.tar.zst.partial" "$inputs/base.tar.zst"
	(CDPATH= cd -- "$inputs" && sha256sum -- base.tar.zst base.packages.tsv > .base-sums)
	printf '%s\n' "$policy" > "$inputs/.base-policy"
fi

# The builder is the runtime closure plus its development packages. It never
# becomes part of the image.
sudo -n mkdir "$builder"
sudo -n tar --zstd -xf "$inputs/base.tar.zst" -C "$builder"
# The image's own resolv.conf is a link into /run that dangles outside a
# running system, and a copy never writes through such a link. It is set
# aside for the host's file and put back before the root is archived, so the
# host's resolver is never part of the builder root.
saved=
if [ -L "$builder/etc/resolv.conf" ] || [ -e "$builder/etc/resolv.conf" ]; then
	sudo -n mv -- "$builder/etc/resolv.conf" "$builder/etc/resolv.conf.image"
	saved=1
fi
sudo -n cp -L -- "$resolver" "$builder/etc/resolv.conf"
sudo -n tee "$builder/usr/sbin/policy-rc.d" >/dev/null <<'POLICY'
#!/bin/sh
exit 101
POLICY
sudo -n chmod +x "$builder/usr/sbin/policy-rc.d"
"$here/run-in-root.sh" "$builder" env DEBIAN_FRONTEND=noninteractive apt-get update --error-on=any
sudo -n sh -ec "$verify_indexes" sh "$builder"
"$here/run-in-root.sh" "$builder" env DEBIAN_FRONTEND=noninteractive \
	apt-get install -y --no-install-recommends $(cat "$inputs/builder.list")
sudo -n rm -f -- "$builder/etc/resolv.conf"
if [ -n "$saved" ]; then
	sudo -n mv -- "$builder/etc/resolv.conf.image" "$builder/etc/resolv.conf"
fi
test -z "$(sudo -n chroot "$builder" dpkg --audit)"
sudo -n chroot "$builder" dpkg-query -W -f='${binary:Package}\t${Version}\n' | sort > "$inputs/builder.packages.tsv"
sudo -n chroot "$builder" apt-get clean
sudo -n rm -f "$builder/usr/sbin/policy-rc.d"
sudo -n tar --zstd -cf "$inputs/builder.tar.zst.partial" -C "$builder" .
sudo -n chown "$(id -u):$(id -g)" "$inputs/builder.tar.zst.partial"
mv "$inputs/builder.tar.zst.partial" "$inputs/builder.tar.zst"
(CDPATH= cd -- "$inputs" && sha256sum -- base.tar.zst base.packages.tsv builder.tar.zst builder.packages.tsv > .roots-sums)
printf '%s\n' "$policy" > "$inputs/.roots-policy"
sudo -n rm -rf -- "$base" "$builder"
