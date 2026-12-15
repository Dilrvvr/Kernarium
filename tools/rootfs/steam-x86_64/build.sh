#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Seal the Deckarium image from prepared inputs in each compression variant.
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
	printf '%s\n' 'Usage: build.sh --inputs PATH --graphics PATH --work ABSENT_PATH --output-dir ABSENT_PATH' \
		'                [--variants "NAME ..."]'
	printf '%s\n' 'Variants: zstd3-1m zstd15-64k zstd15-16k (default: zstd15-64k)'
}
. "$here/../producer.sh"
inputs= graphics= work_dir= output_dir= variants=zstd15-64k
while [ "$#" -gt 0 ]; do
	case "$1" in
	--inputs) inputs=$2; shift 2 ;;
	--graphics) graphics=$2; shift 2 ;;
	--work) work_dir=$2; shift 2 ;;
	--output-dir) output_dir=$2; shift 2 ;;
	--variants) variants=$2; shift 2 ;;
	-h|--help) usage; exit 0 ;;
	*) usage >&2; exit 2 ;;
	esac
done
case "$inputs:$graphics:$work_dir:$output_dir" in /*:/*:/*:/*) ;; *) usage >&2; exit 2 ;; esac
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
[ -d "$graphics/runtime" ] && [ -f "$graphics/runtime.receipt.json" ] || fail "no guest graphics runtime in $graphics"
producer_require_absent "work path" "$work_dir"
producer_require_absent "output directory" "$output_dir"
inputs=$(realpath "$inputs")
graphics=$(realpath "$graphics")
python3 -B "$here/prepare-inputs.py" --root "$inputs" --verify
mkdir -p "$work_dir" "$(dirname "$output_dir")"
work_dir=$(realpath "$work_dir")
# The build inputs as they are before any is copied; provenance.py refuses a record if one changed since.
python3 -B "$here/provenance.py" --sample-inputs "$work_dir/build-inputs.json"
root=$work_dir/root
mkdir -p "$root"
sudo -n tar --zstd -xf "$inputs/base.tar.zst" -C "$root"
# The overlay belongs to root in the image whoever owns the checkout.
sudo -n cp -a --no-preserve=ownership "$here/overlay/." "$root/"
sudo -n install -D -m 0644 "$repository/LICENSE" "$root/usr/share/doc/deckarium-image/copyright"
login_user=deck
login_home="/home/$login_user"
sudo -n chroot "$root" useradd -m -d "$login_home" -s /bin/bash -u 1000 -U "$login_user"
sudo -n chroot "$root" groupadd --system uhid
sudo -n chroot "$root" useradd --system --gid uhid --no-create-home --home-dir /nonexistent \
	--shell /usr/sbin/nologin kernarium-gamepad
sudo -n chroot "$root" passwd -d "$login_user"
for group in sudo video audio input render; do
	if sudo -n chroot "$root" getent group "$group" >/dev/null; then
		sudo -n chroot "$root" usermod -a -G "$group" "$login_user"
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
for name in log cache tmp spool lib/systemd lib/private lib/dbus lib/polkit-1; do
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
write_root_file "$root/etc/systemd/network/20-wired.network" 0644 <<'NETWORK'
[Match]
Name=eth* en*
[Network]
DHCP=yes
IPv6AcceptRA=yes
NETWORK
write_root_file "$root/etc/systemd/system/serial-getty@ttyS0.service.d/autologin.conf" 0644 <<GETTY
[Service]
ExecStart=
ExecStart=-/sbin/agetty --autologin $login_user --noclear %I \$TERM
GETTY
write_root_file "$root/etc/locale.gen" 0644 <<'LOCALE'
en_US.UTF-8 UTF-8
LOCALE
write_root_file "$root/etc/default/locale" 0644 <<'LOCALE'
LANG=en_US.UTF-8
LOCALE
sudo -n chroot "$root" locale-gen en_US.UTF-8
units=$(grep -v '^#' "$here/enabled-units.txt" | grep -v '^$' | tr '\n' ' ')
# shellcheck disable=SC2086
sudo -n systemctl --root="$root" enable $units
sudo -n systemctl --root="$root" set-default graphical.target
sudo -n ln -sfn /run/systemd/resolve/stub-resolv.conf "$root/etc/resolv.conf"
sudo -n rm -f "$root/etc/machine-id" "$root/var/lib/dbus/machine-id"
sudo -n ln -s /var/lib/dbus/machine-id "$root/etc/machine-id"
sudo -n systemctl --root="$root" mask getty@tty1.service

# First-party guest programs are compiled offline in the
# prepared builder root, whose libraries are exactly the ones this image ships.
builder=$work_dir/builder
mkdir -p "$builder"
sudo -n tar --zstd -xf "$inputs/builder.tar.zst" -C "$builder"
sudo -n cp -a "$here/splash" "$builder/splash"
sudo -n cp -a "$here/relay" "$builder/relay"
sudo -n cp -a "$repository/tools/video/va-v4l2" "$builder/va-v4l2"
sudo -n rm -rf "$builder/va-v4l2/build"
"$here/run-in-root.sh" "$builder" env CCACHE_DISABLE=1 sh -eu -c \
	'cd /splash; cmake --preset steam-sdk -B /splash-build; cmake --build /splash-build'
sudo -n install -m 0755 "$builder/splash-build/kernarium-screen" "$root/usr/local/libexec/kernarium-screen"
sudo -n chroot "$root" ldd /usr/local/libexec/kernarium-screen > "$work_dir/kernarium-screen.ldd"
if grep -q 'not found' "$work_dir/kernarium-screen.ldd"; then
	fail "the splash renderer needs libraries the image lacks: $(grep 'not found' "$work_dir/kernarium-screen.ldd" | tr -d '\t' | tr '\n' ' ')"
fi
"$here/run-in-root.sh" "$builder" env CCACHE_DISABLE=1 sh -eu -c \
	'cd /va-v4l2; cmake --preset guest -B /va-v4l2-build; cmake --build /va-v4l2-build;
	 /va-v4l2-build/uml_va_v4l2_tests'
sudo -n install -D -m 0644 "$builder/va-v4l2-build/uml_drv_video.so" \
	"$root/usr/lib/x86_64-linux-gnu/dri/uml_drv_video.so"
sudo -n chroot "$root" ldd /usr/lib/x86_64-linux-gnu/dri/uml_drv_video.so > "$work_dir/uml_drv_video.ldd"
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
sudo -n rm -rf "$builder"

# The maintained Vulkan guest owns its own architecture-aware importer.
python3 -B "$here/licences.py" --verify-graphics "$graphics/runtime.receipt.json" "$inputs/graphics-sources"
sudo -n python3 -B "$repository/tools/rootfs/vulkan/install-runtime.py" \
	--architecture amd64 --source "$graphics/runtime" \
	--receipt "$graphics/runtime.receipt.json" --root "$root"

test -z "$(sudo -n chroot "$root" dpkg --audit)"
test -z "$(sudo -n chroot "$root" dpkg --print-foreign-architectures)"
sudo -n find "$root/var/log" -type f -exec truncate -s 0 '{}' +

# Every artifact is written into a directory this user owns beside the output
# and is complete before it is published.
producer_stage "$(dirname "$output_dir")" "$(basename "$output_dir")"
stage=$staging_dir
mkdir -p "$stage/common" "$stage/variants"
# The tree is audited before it is sealed (a failure costs no sealing) and again,
# below, as extracted from each sealed file.
sudo -n python3 -B "$here/verify-image.py" --root "$root" --output "$stage/common/binaries.tsv"
{
	printf 'package\tversion\tarchitecture\n'
	sudo -n chroot "$root" dpkg-query -W -f='${Package}\t${Version}\t${Architecture}\t${db:Status-Status}\n' |
		awk -F '\t' '$4 == "installed" {print $1 "\t" $2 "\t" $3}' | LC_ALL=C sort
} > "$stage/common/packages.tsv"
python3 -B "$here/licences.py" --root "$root" --packages "$stage/common/packages.tsv" \
	--output "$stage/common/licences.tsv" --copyrights "$stage/common/copyrights.tar.gz" \
	--candidate-manifest "$stage/common/candidate-manifest.json"
python3 -B - "$stage/common/builder.json" <<'BUILDER'
import json, platform, re, subprocess, sys
first = lambda command: (lambda r: (r.stdout + r.stderr).strip().splitlines()[0])(
    subprocess.run(command, capture_output=True, text=True))
os_name = re.search(r'^PRETTY_NAME="?([^"\n]+)"?$', open("/etc/os-release").read(), re.M)[1]
record = {"os": os_name, "architecture": platform.machine(),
          "mkfs_erofs": first(["mkfs.erofs", "--version"]), "mmdebstrap": first(["mmdebstrap", "--version"])}
open(sys.argv[1], "w").write(json.dumps(record, indent=2) + "\n")
BUILDER
python3 -B "$here/provenance.py" --inputs "$inputs" --root "$root" --inputs-sample "$work_dir/build-inputs.json" \
	--graphics-receipt "$graphics/runtime.receipt.json" --output "$stage/common/provenance.json"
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
	sudo -n python3 -B "$here/verify-image.py" --root "$extraction" --output "$work_dir/sealed-binaries.tsv" \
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
