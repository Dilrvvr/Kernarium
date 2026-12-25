#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Network-free preparation of the Arch roots, called by prepare-inputs.py only.
# The base root is what the image ships; the builder root is that root's packages
# plus the build tools the VA-API backend, the controller relay and the guest
# graphics runtime need, installed without the base root's NoExtract.
# Usage: prepare-base.sh INPUTS POLICY SHA256:DEB...
# The environment names what the lock pins: ARCH_VERIFY_TIME (the epoch second
# at which every signature is judged) and ARCH_MASTER_KEYS (the five master key
# fingerprints); and ARCH_NOT_UNPACKED, what the base root leaves out
# (steam_inputs.NOT_UNPACKED). base.pkgs and builder.pkgs in INPUTS list the
# package files.
# Each SHA256:DEB names one Debian package of INPUTS/host by the digest the lock
# pins for it: prepare-inputs.py verified exactly those files, and nothing else
# in INPUTS/host is read.
# With ARCH_PACKAGES_ROOT set it makes, in the same way, only the root in which
# the image's own packages are built (INPUTS/own-packages/packages-root.tar.zst),
# from the lists packager.first.pkgs and packager.pkgs beside it. That root is
# never part of the image.
# With ARCH_REPLACE_ROOT set it only upgrades packages of that root to the files
# ARCH_REPLACE_LIST names, the image's own (unsigned: rebuilt_packages.py held
# them to the stage's receipt), working in ARCH_REPLACE_WORK.
set -euo pipefail
inputs=$1
policy=$2
shift 2
: "${ARCH_VERIFY_TIME:?}" "${ARCH_MASTER_KEYS:?}" "${ARCH_NOT_UNPACKED:?}"
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
base=$inputs/base-root
builder=$inputs/builder-root
work=$inputs/.pacman-work
packages_root=${ARCH_PACKAGES_ROOT:-}
own=$inputs/own-packages
[ -z "$packages_root" ] || work=$own/.pacman-work
replace_root=${ARCH_REPLACE_ROOT:-}
[ -z "$replace_root" ] || work=${ARCH_REPLACE_WORK:?}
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
# Whether $1 is exactly one SHA-256 (64 lowercase hexadecimal digits).
digest_only()
{
	[ "${#1}" = 64 ] && [ "${1#*[!0123456789abcdef]}" = "$1" ]
}
digest_only "$policy" || fail 'the policy is not a SHA-256'

# The Debian packages that run pacman: the digests and names given as arguments,
# each a plain file name of INPUTS/host.
[ "$#" -gt 0 ] || fail 'no host package is named'
host_names=()
for spec; do
	digest_only "${spec%%:*}" || fail "not a SHA-256 before the host package name: $spec"
	name=${spec#*:}
	case $name in
	*[!A-Za-z0-9._+~-]* | [!A-Za-z0-9]* | '') fail "not a plain host package name: $spec" ;;
	*.deb) ;;
	*) fail "not a host package name: $spec" ;;
	esac
	case " ${host_names[*]:-} " in
	*" $name "*) fail "the host package $name is named twice" ;;
	esac
	host_names+=("$name")
done

if [ -n "$replace_root" ]; then
	sudo -n rm -rf -- "$work"
elif [ -n "$packages_root" ]; then
	if [ "$(cat "$own/.policy" 2>/dev/null)" = "$policy" ] &&
		intact own-packages/.sums own-packages/packages-root.tar.zst own-packages/packages-root.packages.tsv; then
		exit 0
	fi
	rm -f "$own/.policy" "$own/.sums"
	sudo -n rm -rf -- "$own/root" "$work"
else
	# A prepared pair is reused only for the policy that made it, so a changed
	# package list or day is never silently kept. The pair is published archives
	# first and the policy last: archives without a complete policy are what a kill
	# in between leaves, and they are built again, not taken for another lock's.
	roots_policy=$(cat "$inputs/.roots-policy" 2>/dev/null || true)
	if [ -f "$inputs/base.tar.zst" ] && [ -f "$inputs/builder.tar.zst" ]; then
		if [ "$roots_policy" = "$policy" ]; then
			if intact .roots-sums base.tar.zst base.packages.tsv builder.tar.zst builder.packages.tsv; then
				exit 0
			fi
			printf '%s\n' 'prepare-base.sh: the prepared roots do not match their recorded digests; building them again'
		elif digest_only "$roots_policy"; then
			fail 'the prepared roots belong to another lock; remove them first'
		else
			printf '%s\n' 'prepare-base.sh: the prepared roots were not completely published; building them again'
		fi
		rm -f "$inputs/.roots-policy" "$inputs/.roots-sums" "$inputs/builder.tar.zst" "$inputs/builder.packages.tsv"
	fi
	# The roots are replaced from here on. Whatever marks the pair that was here as
	# published goes first, so that no kill leaves new archives under old markers.
	rm -f "$inputs/.roots-policy" "$inputs/.roots-sums"
	sudo -n rm -rf -- "$base" "$builder" "$work"
fi
mkdir -p "$work/host" "$work/keyring"

# pacman is Debian's, from the pinned snapshot, unpacked beside the build and
# installed nowhere. Nothing in it reads the host's own pacman state. Only the
# named files are unpacked, each after its digest is checked once more: a file
# of INPUTS/host that the lock does not pin (an earlier or later version of a
# package) is never extracted, and what is extracted is run as root.
for name in "${host_names[@]}"; do
	deb=$inputs/host/$name
	[ -f "$deb" ] && [ ! -L "$deb" ] || fail "the cache lacks the host package $name"
done
for spec; do
	actual=$(sha256sum -- "$inputs/host/${spec#*:}")
	[ "${actual%% *}" = "${spec%%:*}" ] || fail "the host package ${spec#*:} is not the one the lock pins"
done
for name in "${host_names[@]}"; do
	dpkg-deb -x "$inputs/host/$name" "$work/host"
done
library=$work/host/usr/lib/x86_64-linux-gnu
pacman_env=("LD_LIBRARY_PATH=$library" "PATH=$work/host/usr/bin:$PATH" "MAKEPKG_LIBRARY=$work/host/usr/share/makepkg")
as_root()
{
	sudo -n env "${pacman_env[@]}" "$@"
}
as_root pacman --version >/dev/null || fail 'the pinned pacman does not run on this host'

# Scriptlets and hooks run chrooted into the root: they get the mounts a booted system has, in private
# namespaces that end with the command.
in_namespaces()
{
	sudo -n env "${pacman_env[@]}" unshare --mount --pid --fork --mount-proc="$1/proc" -- bash -c '
		set -e
		root=$1; shift
		mount --rbind /dev "$root/dev" && mount --make-rslave "$root/dev"
		mount -t sysfs -o ro,nosuid,nodev,noexec sysfs "$root/sys"
		mount -t tmpfs -o mode=0755,nosuid,nodev tmpfs "$root/run"
		mount -t tmpfs -o mode=1777,nosuid,nodev tmpfs "$root/tmp"
		exec "$@"' bash "$@"
}

if [ -n "$replace_root" ]; then
	files=()
	while IFS= read -r name; do
		[ -f "$name" ] && [ ! -L "$name" ] || fail "no package file $name"
		files+=("$name")
	done < "${ARCH_REPLACE_LIST:?}"
	[ "${#files[@]}" -gt 0 ] || fail 'there is no package to install'
	mkdir -p "$work/cache"
	# The log and the cache stay outside the root.
	printf '%s\n' '[options]' "RootDir = $replace_root" "DBPath = $replace_root/var/lib/pacman/" \
		"CacheDir = $work/cache/" "LogFile = $work/replace.log" "GPGDir = $work/keyring/" \
		"HookDir = $replace_root/usr/share/libalpm/hooks/" "HookDir = $replace_root/etc/pacman.d/hooks/" \
		'Architecture = x86_64' 'SigLevel = Never' 'LocalFileSigLevel = Never' \
		"NoExtract = $ARCH_NOT_UNPACKED" > "$work/replace.conf"
	in_namespaces "$replace_root" pacman --config "$work/replace.conf" -U --noconfirm "${files[@]}"
	sudo -n rm -rf -- "$work"
	exit 0
fi

# The keyring package is the lock's, byte for byte (prepare-inputs.py checked its
# digest), and its master keys are the five the lock names.
set -- "$inputs"/arch/packages/archlinux-keyring-*.pkg.tar.zst
[ "$#" = 1 ] && [ -f "$1" ] || fail 'there is not exactly one archlinux-keyring package'
keyring=$1
zstd -dc -- "$keyring" | tar -x -C "$work/keyring" --no-same-owner
keyrings=$work/keyring/usr/share/pacman/keyrings
trusted=$(sed -n 's/^\([0-9A-F]\{40\}\):4:$/\1/p' "$keyrings/archlinux-trusted" | LC_ALL=C sort)
pinned=$(printf '%s\n' $ARCH_MASTER_KEYS | LC_ALL=C sort)
[ "$trusted" = "$pinned" ] || fail 'the keyring package does not carry exactly the pinned master keys'

# A private keyring: the five master keys, signed locally. Every signature is
# judged as of the end of the pinned day, so a key that has expired since is
# still the key that signed the package.
gnupg=$work/gnupg
cat > "$work/keys.conf" <<CONF
[options]
GPGDir = $gnupg/
SigLevel = Required DatabaseOptional
LocalFileSigLevel = Required
CONF
stop_agents()
{
	as_root gpgconf --homedir "$gnupg" --kill all >/dev/null 2>&1 || true
}
# Armed before the keyring exists: a failure to initialize, populate or trust it
# stops the agents it started as well.
trap stop_agents EXIT
as_root pacman-key --config "$work/keys.conf" --gpgdir "$gnupg" --init >/dev/null
as_root pacman-key --config "$work/keys.conf" --gpgdir "$gnupg" --populate-from "$keyrings" --populate archlinux >/dev/null
printf 'faked-system-time %s!\n' "$ARCH_VERIFY_TIME" | sudo -n tee -a "$gnupg/gpg.conf" >/dev/null
# The keys' trust is the one thing the signatures stand on: it is checked, not assumed.
# The listing is read whole before it is searched: grep -q ends a pipe at its first
# match, and under pipefail the writer's SIGPIPE would fail a key that is trusted.
ownertrust=$(as_root gpg --homedir "$gnupg" --export-ownertrust 2>/dev/null || true)
for key in $ARCH_MASTER_KEYS; do
	grep -qx "$key:4:" <<<"$ownertrust" ||
		fail "the master key $key is not trusted after populating the keyring"
done
# The ring came out of the keyring package, and the package's digest does not say who
# made it. Its detached signature must verify in that ring, at the pinned time, with
# a key the master keys make fully trusted: the packager keys the ring carries count
# only through the masters' certifications. Each signature the file holds must
# be good and so trusted, and a good one by an unknown, expired, revoked or
# merely marginally trusted key is not enough.
keyring_signature_trusted()
{
	local status
	[ -f "$keyring.sig" ] && [ ! -L "$keyring.sig" ] || return 1
	status=$(as_root gpg --homedir "$gnupg" --batch --status-fd 1 --verify "$keyring.sig" "$keyring") || return 1
	printf '%s\n' "$status" | awk '
		$1 != "[GNUPG:]" { next }
		$2 ~ /^(BADSIG|ERRSIG|EXPSIG|EXPKEYSIG|REVKEYSIG)$/ { bad = 1 }
		$2 == "VALIDSIG" { if (pending) bad = 1; pending = 1; signatures++ }
		$2 ~ /^TRUST_/ {
			if (pending && ($2 == "TRUST_FULLY" || $2 == "TRUST_ULTIMATE")) { pending = 0; trusted++ } else bad = 1
		}
		END { exit !(!bad && !pending && signatures > 0 && trusted == signatures) }'
}
keyring_signature_trusted ||
	fail 'the keyring package signature does not verify with the keys the pinned master keys trust'

# Install the package files of FIRST ($inputs/first.pkgs unless named) and then LIST (file names of $inputs/arch/packages) into ROOT, with
# the given NoExtract patterns. One transaction orders packages by their dependencies alone, so the first holds
# systemd and the shell tools that the scriptlets and hooks of the second call.
install_root()
{
	local root=$1 list=$2 extract=$3 first=${4:-$inputs/first.pkgs} files name step
	sudo -n mkdir -p "$root/var/lib/pacman" "$root/var/cache/pacman/pkg" "$root/var/log" "$root/etc/pacman.d/hooks" \
		"$root/dev" "$root/proc" "$root/sys" "$root/run" "$root/tmp"
	sudo -n chmod 1777 "$root/tmp"
	{
		printf '%s\n' '[options]' "RootDir = $root" "DBPath = $root/var/lib/pacman/" \
			"CacheDir = $root/var/cache/pacman/pkg/" "LogFile = $root/var/log/pacman.log" \
			"GPGDir = $gnupg/" "HookDir = $root/usr/share/libalpm/hooks/" "HookDir = $root/etc/pacman.d/hooks/" \
			'Architecture = x86_64' 'SigLevel = Required DatabaseOptional' 'LocalFileSigLevel = Required'
		[ -z "$extract" ] || printf 'NoExtract = %s\n' "$extract"
	} > "$work/$(basename "$root").conf"
	for step in "$first" "$list"; do
		files=()
		while IFS= read -r name; do
			[ -f "$inputs/arch/packages/$name" ] && [ -f "$inputs/arch/packages/$name.sig" ] ||
				fail "the cache lacks $name or its signature"
			files+=("$inputs/arch/packages/$name")
		done < "$step"
		[ "${#files[@]}" -gt 0 ] || fail "$step names no package"
		in_namespaces "$root" pacman --config "$work/$(basename "$root").conf" -U --noconfirm --needed "${files[@]}"
	done
}

# What the image keeps of the package database: the installed state and the licences, not the cache.
seal_root()
{
	local root=$1 listing=$2
	sudo -n rm -rf -- "$root/var/lib/pacman/sync" "$root/var/cache/pacman/pkg" "$root/var/log/pacman.log" \
		"$root/etc/pacman.d/gnupg"
	sudo -n mkdir -p "$root/var/cache/pacman/pkg"
	sudo -n env "${pacman_env[@]}" pacman --config "$work/$(basename "$root").conf" -Q |
		LC_ALL=C sort | awk '{print $1 "\t" $2}' > "$listing"
}

# The commands the image build and the guest's boot run inside this root. A
# package list that lacks one fails here and not when the image is sealed.
check_base_commands()
{
	missing=
	for command in agetty blkid e2fsck gamescope getent ldconfig ldd locale-gen mkfs.ext4 mount mountpoint \
		passwd pgrep python3 runuser sudo systemctl timeout udevadm useradd usermod Xwayland xwininfo; do
		sudo -n test -e "$1/usr/bin/$command" || missing="$missing $command"
	done
	[ -z "$missing" ] || fail "the root lacks:$missing"
}

# The build-only root of the image's own packages is published as the pair above is.
if [ -n "$packages_root" ]; then
	install_root "$own/root" "$own/packager.pkgs" '' "$own/packager.first.pkgs"
	sudo -n test -x "$own/root/usr/bin/makepkg" || fail 'the build root lacks makepkg'
	seal_root "$own/root" "$own/packages-root.packages.tsv"
	sudo -n tar --zstd --xattrs --xattrs-include='*' --numeric-owner -cf "$own/packages-root.tar.zst.partial" -C "$own/root" .
	sudo -n chown "$(id -u):$(id -g)" "$own/packages-root.tar.zst.partial"
	mv "$own/packages-root.tar.zst.partial" "$own/packages-root.tar.zst"
	(CDPATH= cd -- "$inputs" && sha256sum -- own-packages/packages-root.tar.zst own-packages/packages-root.packages.tsv > own-packages/.sums)
	printf '%s\n' "$policy" > "$own/.policy"
	stop_agents
	sudo -n rm -rf -- "$own/root" "$work"
	exit 0
fi

# The base root is kept once built, for this policy, so a failure in the
# builder does not repeat the base's installation.
if [ "$(cat "$inputs/.base-policy" 2>/dev/null)" = "$policy" ] && intact .base-sums base.tar.zst base.packages.tsv; then
	printf '%s\n' 'prepare-base.sh: the base root of this lock is already built'
else
	rm -f "$inputs/.base-policy" "$inputs/.base-sums" "$inputs/base.tar.zst" "$inputs/base.packages.tsv"
	install_root "$base" "$inputs/base.pkgs" "$ARCH_NOT_UNPACKED"
	check_base_commands "$base"
	seal_root "$base" "$inputs/base.packages.tsv"
	sudo -n tar --zstd --xattrs --xattrs-include='*' --numeric-owner -cf "$inputs/base.tar.zst.partial" -C "$base" .
	sudo -n chown "$(id -u):$(id -g)" "$inputs/base.tar.zst.partial"
	mv "$inputs/base.tar.zst.partial" "$inputs/base.tar.zst"
	(CDPATH= cd -- "$inputs" && sha256sum -- base.tar.zst base.packages.tsv > .base-sums)
	printf '%s\n' "$policy" > "$inputs/.base-policy"
fi

# The builder is the runtime closure plus its development packages. It never
# becomes part of the image.
install_root "$builder" "$inputs/builder.pkgs" ''
check_base_commands "$builder"
seal_root "$builder" "$inputs/builder.packages.tsv"
sudo -n tar --zstd --xattrs --xattrs-include='*' --numeric-owner -cf "$inputs/builder.tar.zst.partial" -C "$builder" .
sudo -n chown "$(id -u):$(id -g)" "$inputs/builder.tar.zst.partial"
mv "$inputs/builder.tar.zst.partial" "$inputs/builder.tar.zst"
(CDPATH= cd -- "$inputs" && sha256sum -- base.tar.zst base.packages.tsv builder.tar.zst builder.packages.tsv > .roots-sums)
printf '%s\n' "$policy" > "$inputs/.roots-policy"
stop_agents
sudo -n rm -rf -- "$base" "$builder" "$work"
