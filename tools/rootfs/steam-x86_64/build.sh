#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Seal the Deckarium image from prepared inputs in each compression variant. --packages names the output of
# build-packages.sh, whose packages replace Arch's in the root.
# The sealed file is extracted and audited, and its receipt names its digest.
set -euo pipefail
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repository=$(CDPATH= cd -- "$here/../../.." && pwd)
fail()
{
	printf '%s\n' "tools/rootfs/steam-x86_64/build.sh: $*" >&2
	exit 1
}
usage()
{
	printf '%s\n' 'Usage: build.sh --inputs PATH --graphics PATH --packages PATH --work ABSENT_PATH' \
		'                --output-dir ABSENT_PATH [--variants "NAME ..."]'
	printf '%s\n' 'Variants: zstd3-1m zstd15-64k zstd15-16k (default: zstd15-64k)'
}
. "$here/../producer.sh"
inputs='' graphics='' packages='' work_dir='' output_dir='' variants=zstd15-64k
while [ "$#" -gt 0 ]; do
	case "$1" in
	--inputs) inputs=$2; shift 2 ;;
	--graphics) graphics=$2; shift 2 ;;
	--packages) packages=$2; shift 2 ;;
	--work) work_dir=$2; shift 2 ;;
	--output-dir) output_dir=$2; shift 2 ;;
	--variants) variants=$2; shift 2 ;;
	-h|--help) usage; exit 0 ;;
	*) usage >&2; exit 2 ;;
	esac
done
case "$inputs:$graphics:$packages:$work_dir:$output_dir" in /*:/*:/*:/*:/*) ;; *) usage >&2; exit 2 ;; esac
# One mkfs.erofs option string per variant: the compressor and its level, and the
# size of a physical cluster, which a guest page fault decompresses whole.
variant_options()
{
	case "$1" in
	zstd3-1m) printf '%s\n' '-zzstd,level=3 -C1048576' ;;
	zstd15-64k) printf '%s\n' '-zzstd,level=15 -C65536' ;;
	zstd15-16k) printf '%s\n' '-zzstd,level=15 -C16384' ;;
	*) fail "unknown variant: $1" ;;
	esac
}
for variant in $variants; do variant_options "$variant" >/dev/null; done
producer_require_host x86_64 mkfs.erofs fsck.erofs unshare zstd
# The x86-64 runtime and, beside it, the i386 one, each with its receipt.
for runtime in runtime runtime-i386; do
	[ -d "$graphics/$runtime" ] && [ -f "$graphics/$runtime.receipt.json" ] ||
		fail "no guest graphics runtime in $graphics: $runtime"
done
producer_require_absent "work path" "$work_dir"
producer_require_absent "output directory" "$output_dir"
inputs=$(realpath "$inputs")
graphics=$(realpath "$graphics")
packages=$(realpath "$packages")
python3 -B "$here/prepare-inputs.py" --root "$inputs" --verify
# The package stage's output holds for the table, the pinned day and its own receipt before anything is made.
python3 -B "$here/rebuilt_packages.py" --inputs "$inputs" --packages "$packages"
# A graphics runtime is imported only if it was built in these prepared roots: its sources being the pinned ones
# says nothing of the toolchain and the base libraries it was built with.
python3 -B "$here/graphics_inputs.py" --inputs "$inputs" --verify "$graphics/runtime.receipt.json"
python3 -B "$here/graphics_inputs.py" --inputs "$inputs" --verify "$graphics/runtime-i386.receipt.json"
mkdir -p "$work_dir" "$(dirname "$output_dir")"
work_dir=$(realpath "$work_dir")
# The build inputs as they are before any is copied; provenance.py refuses a record if one changed since.
python3 -B "$here/provenance.py" --sample-inputs "$work_dir/build-inputs.json"
root=$work_dir/root
mkdir -p "$root"
sudo -n tar --zstd --xattrs --xattrs-include='*' --numeric-owner -xf "$inputs/base.tar.zst" -C "$root"
# Our own packages replace Arch's of the same version, with pkgrel .1.
python3 -B "$here/rebuilt_packages.py" --inputs "$inputs" --packages "$packages" --install "$root" \
	--work "$work_dir/packages"
# What the image leaves out (metadata/omitted.tsv) goes before anything reads the root, so the package
# database, the licence inventory and the audits all see the root without it.
sudo -n python3 -B "$here/omitted.py" --root "$root" --apply --inputs "$inputs" --packages "$packages"
# The overlay belongs to root in the image whoever owns the checkout.
sudo -n cp -a --no-preserve=ownership "$here/overlay/." "$root/"
sudo -n install -D -m 0644 "$repository/LICENSE" "$root/usr/share/doc/deckarium-image/copyright"
login_user=deck
login_home="/home/$login_user"
# The account tools run with /proc and /dev: without /proc, shadow's useradd reports
# EBADF for the skeleton files, copies none of them and still exits 0.
in_root()
{
	"$here/run-in-root.sh" "$root" "$@"
}
in_root useradd -m -d "$login_home" -s /bin/bash -u 1000 -U "$login_user"
in_root groupadd --system uhid
in_root useradd --system --gid uhid --no-create-home --home-dir /nonexistent \
	--shell /usr/bin/nologin kernarium-gamepad
# The battery service's own account: it owns UPower's name on the system bus.
in_root useradd --system --user-group --no-create-home --home-dir /nonexistent \
	--shell /usr/bin/nologin kernarium-battery
in_root passwd -d "$login_user"
for group in wheel video audio input render; do
	if in_root getent group "$group" >/dev/null; then
		in_root usermod -a -G "$group" "$login_user"
	fi
done
# What a new home holds besides Steam: the links Valve's client publishes its
# redistributable SDK through. The init copies this skeleton once.
sudo -n mkdir -p "$root$login_home/.steam" "$root$login_home/.local/share"
for name in steam root; do
	sudo -n ln -s ../.local/share/Steam "$root$login_home/.steam/$name"
done
sudo -n ln -s ../.local/share/Steam/linux32 "$root$login_home/.steam/sdk32"
sudo -n ln -s ../.local/share/Steam/linux64 "$root$login_home/.steam/sdk64"
sudo -n chown -R 1000:1000 "$root$login_home"
sudo -n install -d "$root/usr/share/uml-steam/home-skel" "$root/userdata"
sudo -n mv "$root$login_home" "$root/usr/share/uml-steam/home-skel/$login_user"
sudo -n install -d -m 0755 -o 1000 -g 1000 "$root$login_home"
python3 -B -c 'import json,sys; print(json.load(open(sys.argv[1]))["data_layout"])' \
	"$here/metadata/disk-policy.json" | write_root_file "$root/usr/share/uml-steam/data-layout" 0644
# The directories the init binds from the data disk exist in the image.
for name in log cache tmp spool lib/systemd lib/private lib/dbus lib/polkit-1 lib/NetworkManager lib/flatpak; do
	sudo -n install -d "$root/var/$name"
done
sudo -n chmod 1777 "$root/var/tmp"
sudo -n chmod 0700 "$root/var/lib/private"

write_root_file "$root/etc/hostname" 0644 <<'HOSTS'
uml-steam-x86
HOSTS
write_root_file "$root/etc/hosts" 0644 <<'HOSTS'
127.0.0.1 localhost
127.0.1.1 uml-steam-x86
::1 localhost ip6-localhost ip6-loopback
HOSTS
# The init mounts the data disk and its binds before systemd runs.
write_root_file "$root/etc/fstab" 0644 <<'FSTAB'
/dev/ubda / erofs ro 0 0
none /tmp tmpfs mode=1777,nosuid,nodev 0 0
FSTAB
printf '%s ALL=(ALL:ALL) NOPASSWD: ALL\n' "$login_user" |
	write_root_file "$root/etc/sudoers.d/$login_user" 0440
# The guest has one wired link, ready when the app starts it. NetworkManager brings it up for the client,
# whose Network page reads NetworkManager, and hands the addresses' names to systemd-resolved.
write_root_file "$root/etc/NetworkManager/conf.d/20-deckarium.conf" 0644 <<'NETWORK'
[main]
dns=systemd-resolved
no-auto-default=*
NETWORK
write_root_file "$root/etc/NetworkManager/system-connections/wired.nmconnection" 0600 <<'NETWORK'
[connection]
id=Wired
uuid=63346376-cebb-43c8-8b28-5065e7bae09a
type=ethernet
autoconnect=true

[ethernet]

[ipv4]
method=auto

[ipv6]
method=auto
may-fail=true
NETWORK
# The guest does not sleep: its suspend freezes every process until an input event arrives, which
# nothing in the app asks for. The power key keeps logind's own answer, a clean power-off.
write_root_file "$root/etc/systemd/sleep.conf.d/10-deckarium.conf" 0644 <<'SLEEP'
[Sleep]
AllowSuspend=no
AllowHibernation=no
AllowSuspendThenHibernate=no
AllowHybridSleep=no
SLEEP
write_root_file "$root/etc/systemd/logind.conf.d/10-deckarium.conf" 0644 <<'LOGIND'
[Login]
HandleSuspendKey=ignore
HandleHibernateKey=ignore
HandleLidSwitch=ignore
LOGIND
write_root_file "$root/etc/systemd/system/serial-getty@ttyS0.service.d/autologin.conf" 0644 <<GETTY
[Service]
ExecStart=
ExecStart=-/usr/bin/agetty --autologin $login_user --noclear %I \$TERM
GETTY
# A locale for every language Steam's first-start page offers (kernarium_system.py names them), so the
# person's choice is always one the system has.
python3 -B -c 'import sys; sys.path.insert(0, sys.argv[1]); import kernarium_system as s
print("\n".join(f"{locale} UTF-8" for locale in sorted(s.LOCALES)))' "$here/overlay/usr/local/libexec" |
	write_root_file "$root/etc/locale.gen" 0644
in_root locale-gen
# The root is read-only: the storage stage makes both targets in /run/kernarium before systemd starts,
# from the choices kept on the data disk (kernarium_system.py).
sudo -n ln -sfn /run/kernarium/localtime "$root/etc/localtime"
sudo -n ln -sfn /run/kernarium/locale.conf "$root/etc/locale.conf"
units=$(grep -v '^#' "$here/enabled-units.txt" | grep -v '^$' | tr '\n' ' ')
# shellcheck disable=SC2086
sudo -n systemctl --root="$root" enable $units
sudo -n systemctl --root="$root" set-default graphical.target
sudo -n ln -sfn /run/systemd/resolve/stub-resolv.conf "$root/etc/resolv.conf"
sudo -n rm -f "$root/etc/machine-id" "$root/var/lib/dbus/machine-id"
sudo -n ln -s /var/lib/dbus/machine-id "$root/etc/machine-id"
sudo -n systemctl --root="$root" mask getty@tty1.service
# Nothing here keeps users in a database of its own: every name is in /etc/passwd and /etc/group. The
# user database daemon is otherwise started by the first name lookup of nsswitch's `systemd` entry, and
# then answers every later one through helper processes, a second of an emulated guest's start-up.
sudo -n systemctl --root="$root" mask systemd-userdbd.socket systemd-userdbd.service

# First-party guest programs are compiled offline in the
# prepared builder root, whose libraries are exactly the ones this image ships.
builder=$work_dir/builder
mkdir -p "$builder"
sudo -n tar --zstd --xattrs --xattrs-include='*' --numeric-owner -xf "$inputs/builder.tar.zst" -C "$builder"
sudo -n cp -a "$here/relay" "$builder/relay"
sudo -n cp -a "$repository/tools/video/va-v4l2" "$builder/va-v4l2"
sudo -n rm -rf "$builder/va-v4l2/build"
"$here/run-in-root.sh" "$builder" env CCACHE_DISABLE=1 sh -eu -c \
	'cd /va-v4l2; cmake --preset guest -B /va-v4l2-build; cmake --build /va-v4l2-build;
	 /va-v4l2-build/uml_va_v4l2_tests'
sudo -n install -D -m 0644 "$builder/va-v4l2-build/uml_drv_video.so" \
	"$root/usr/lib/dri/uml_drv_video.so"
sudo -n chroot "$root" ldd /usr/lib/dri/uml_drv_video.so > "$work_dir/uml_drv_video.ldd"
if grep -q 'not found' "$work_dir/uml_drv_video.ldd"; then
	fail "the VA-API backend needs libraries the image lacks: $(grep 'not found' "$work_dir/uml_drv_video.ldd" | tr -d '\t' | tr '\n' ' ')"
fi
# Bind the shared source read-only in the builder's private mount namespace.
"$here/relay/run-in-builder.sh" "$builder" "$repository/android/lineage-24/overlay/gamepad" \
	env CCACHE_DISABLE=1 sh -eu -c '
		cd /relay
		cmake --preset steam-sdk -B /relay-build
		cmake --build /relay-build
	'
sudo -n install -m 0755 "$builder/relay-build/kernarium-gamepad" "$root/usr/local/libexec/kernarium-gamepad"
sudo -n install -D -m 0644 "$repository/LICENSES/Apache-2.0.txt" \
	"$root/usr/share/doc/kernarium-gamepad/copyright"
sudo -n chroot "$root" ldd /usr/local/libexec/kernarium-gamepad > "$work_dir/kernarium-gamepad.ldd"
if grep -q 'not found' "$work_dir/kernarium-gamepad.ldd"; then
	fail "the controller relay needs libraries the image lacks: $(grep 'not found' "$work_dir/kernarium-gamepad.ldd" | tr -d '\t' | tr -d '\n')"
fi
sudo -n cp -a "$here/battery" "$builder/battery"
sudo -n rm -rf "$builder/battery/build"
"$here/run-in-root.sh" "$builder" env CCACHE_DISABLE=1 sh -eu -c \
	'cd /battery; cmake --preset steam-sdk -B /battery-build; cmake --build /battery-build'
sudo -n install -m 0755 "$builder/battery-build/kernarium-battery" "$root/usr/local/libexec/kernarium-battery"
sudo -n chroot "$root" ldd /usr/local/libexec/kernarium-battery > "$work_dir/kernarium-battery.ldd"
if grep -q 'not found' "$work_dir/kernarium-battery.ldd"; then
	fail "the battery service needs libraries the image lacks: $(grep 'not found' "$work_dir/kernarium-battery.ldd" | tr -d '\t' | tr -d '\n')"
fi
sudo -n cp -a "$here/text" "$builder/text"
sudo -n rm -rf "$builder/text/build"
"$here/run-in-root.sh" "$builder" env CCACHE_DISABLE=1 sh -eu -c \
	'cd /text; cmake --preset steam-sdk -B /text-build; cmake --build /text-build'
sudo -n install -m 0755 "$builder/text-build/kernarium-text" "$root/usr/local/libexec/kernarium-text"
sudo -n chroot "$root" ldd /usr/local/libexec/kernarium-text > "$work_dir/kernarium-text.ldd"
if grep -q 'not found' "$work_dir/kernarium-text.ldd"; then
	fail "the text service needs libraries the image lacks: $(grep 'not found' "$work_dir/kernarium-text.ldd" | tr -d '\t' | tr -d '\n')"
fi
sudo -n rm -rf "$builder"

# The maintained Vulkan guest owns its own architecture-aware importer.
python3 -B "$here/licences.py" --verify-graphics "$graphics/runtime.receipt.json" "$inputs/graphics-sources"
python3 -B "$here/licences.py" --verify-graphics "$graphics/runtime-i386.receipt.json" "$inputs/graphics-sources"
sudo -n python3 -B "$repository/tools/rootfs/vulkan/install-runtime.py" \
	--architecture amd64 --layout arch --source "$graphics/runtime" \
	--receipt "$graphics/runtime.receipt.json" --root "$root"
# The i386 one uses files of the x86-64 one, which therefore comes first.
sudo -n python3 -B "$repository/tools/rootfs/vulkan/install-runtime.py" \
	--architecture i386 --layout arch --source "$graphics/runtime-i386" \
	--receipt "$graphics/runtime-i386.receipt.json" --root "$root"

sudo -n find "$root/var/log" -type f -exec truncate -s 0 '{}' +

# Every artifact is written into a directory this user owns beside the output
# and is complete before it is published.
producer_stage "$(dirname "$output_dir")" "$(basename "$output_dir")"
stage=$staging_dir
mkdir -p "$stage/common" "$stage/variants"
# The tree is audited before it is sealed (a failure costs no sealing) and again,
# below, as extracted from each sealed file.
sudo -n python3 -B "$here/verify-image.py" --root "$root" --inputs "$inputs" --packages "$packages" \
	--output "$stage/common/binaries.tsv"
python3 -B "$here/licences.py" --root "$root" --write-packages "$stage/common/packages.tsv"
python3 -B "$here/licences.py" --root "$root" --packages "$stage/common/packages.tsv" \
	--output "$stage/common/licences.tsv" --copyrights "$stage/common/copyrights.tar.gz" \
	--candidate-manifest "$stage/common/candidate-manifest.json"
python3 -B - "$stage/common/builder.json" "$here/sources.json" <<'BUILDER'
import json, platform, re, subprocess, sys
first = lambda command: (lambda r: (r.stdout + r.stderr).strip().splitlines()[0])(
    subprocess.run(command, capture_output=True, text=True))
os_name = re.search(r'^PRETTY_NAME="?([^"\n]+)"?$', open("/etc/os-release").read(), re.M)[1]
# The pacman that installed the roots is the lock's Debian package, not the host's.
pacman = next(f"{p['name']} {p['version']}" for p in json.load(open(sys.argv[2]))["host_packages"]
              if p["name"] == "pacman-package-manager")
record = {"os": os_name, "architecture": platform.machine(),
          "mkfs_erofs": first(["mkfs.erofs", "--version"]), "pacman": pacman}
open(sys.argv[1], "w").write(json.dumps(record, indent=2) + "\n")
BUILDER
python3 -B "$here/provenance.py" --inputs "$inputs" --root "$root" --inputs-sample "$work_dir/build-inputs.json" \
	--graphics-receipt "$graphics/runtime.receipt.json" \
	--i386-graphics-receipt "$graphics/runtime-i386.receipt.json" --packages "$packages" \
	--output "$stage/common/provenance.json"
# Audit the sealed file itself: extract exactly those bytes and run the audit on the
# extraction. The receipt names the digest the file had before and after the audit.
audit_sealed_image()
{
	image=$1 receipt=$2
	extraction=$work_dir/extracted
	before=$(sha256sum "$image" | cut -d' ' -f1)
	extractor=$(fsck.erofs --version 2>&1 | head -n 1)
	sudo -n rm -rf -- "$extraction"
	sudo -n mkdir -p "$extraction"
	sudo -n fsck.erofs --extract="$extraction" --preserve "$image" >"$work_dir/extract.log" 2>&1 || {
		tail -n 5 "$work_dir/extract.log" >&2
		fail "the sealed image could not be extracted: $image"
	}
	sudo -n python3 -B "$here/verify-image.py" --root "$extraction" --inputs "$inputs" --packages "$packages" \
		--output "$work_dir/sealed-binaries.tsv" \
		--sealed-image "$image" --sealed-image-sha256 "$before" --extractor "$extractor" --receipt "$receipt"
	cmp -s "$work_dir/sealed-binaries.tsv" "$stage/common/binaries.tsv" ||
		fail "the sealed image's binary inventory differs from the tree's: $image"
	sudo -n rm -rf -- "$extraction"
}
printf 'variant\tsystem_bytes\tseconds\n' > "$stage/variants.tsv"
for variant in $variants; do
	options=$(variant_options "$variant")
	mkdir "$stage/variants/$variant"
	started=$(date +%s)
	# shellcheck disable=SC2086
	sudo -n mkfs.erofs --quiet -L uml-steam-x86 $options "$stage/variants/$variant/system.erofs" "$root"
	finished=$(date +%s)
	sudo -n chown -R "$(id -u):$(id -g)" "$stage/variants/$variant"
	audit_sealed_image "$stage/variants/$variant/system.erofs" "$stage/variants/$variant/audit.json"
	printf '%s\t%s\t%s\n' "$variant" "$(stat -c %s "$stage/variants/$variant/system.erofs")" \
		"$((finished - started))" >> "$stage/variants.tsv"
done
sudo -n chown -R "$(id -u):$(id -g)" "$stage"
(CDPATH= cd -- "$stage" && find . -type f ! -name SHA256SUMS | sort | xargs sha256sum > SHA256SUMS)
producer_publish "$stage" "$output_dir"
producer_finish
printf '%s\n' "Built the Deckarium image: $output_dir"
