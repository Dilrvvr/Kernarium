#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build the guest Vulkan runtime inside the prepared builder root, for x86-64
# and beside it for i386, from the same fetched, pinned sources, and publish
# each with its receipt.
set -euo pipefail
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repository=$(CDPATH= cd -- "$here/../../.." && pwd)
fail()
{
	printf '%s\n' "tools/rootfs/steam-x86_64/build-graphics.sh: $*" >&2
	exit 1
}
usage()
{
	printf '%s\n' 'Usage: build-graphics.sh --inputs PATH --work ABSENT_PATH --output ABSENT_PATH'
}
. "$here/../producer.sh"
inputs= work_dir= output=
while [ "$#" -gt 0 ]; do
	case "$1" in
	--inputs) inputs=$2; shift 2 ;;
	--work) work_dir=$2; shift 2 ;;
	--output) output=$2; shift 2 ;;
	-h|--help) usage; exit 0 ;;
	*) usage >&2; exit 2 ;;
	esac
done
case "$inputs:$work_dir:$output" in /*:/*:/*) ;; *) usage >&2; exit 2 ;; esac
producer_require_host x86_64 unshare zstd
producer_require_absent "work path" "$work_dir"
producer_require_absent output "$output"
inputs=$(realpath "$inputs")
python3 -B "$here/prepare-inputs.py" --root "$inputs" --verify
mkdir -p "$work_dir" "$(dirname "$output")"
work_dir=$(realpath "$work_dir")
# The roots this runtime is built in, taken before either archive is extracted: the receipt names them, so a build
# whose toolchain is not the prepared one cannot pass as one that is (build.sh compares them before it imports).
python3 -B "$here/graphics_inputs.py" --inputs "$inputs" --write-identity "$work_dir/prepared-roots.json"
builder=$work_dir/builder
mkdir -p "$builder"
sudo -n tar --zstd --xattrs --xattrs-include='*' --numeric-owner -xf "$inputs/builder.tar.zst" -C "$builder"
# The closure root is a writable copy of the base root the image is made from.
sudo -n mkdir -p "$builder/graphics/closure" "$builder/graphics/in" "$builder/opt/uml"
sudo -n tar --zstd --xattrs --xattrs-include='*' --numeric-owner -xf "$inputs/base.tar.zst" -C "$builder/graphics/closure"
# Copy only the pinned sources and build-only archive that --verify checked.
sources=$(python3 -B "$here/prepare-inputs.py" --root "$inputs" --list-graphics-directories)
[ -n "$sources" ] || fail "the lock names no graphics source"
while IFS= read -r source; do
	[ -d "$inputs/graphics-sources/$source" ] && [ ! -L "$inputs/graphics-sources/$source" ] ||
		fail "the verified graphics source is missing: $source"
	sudo -n cp -a "$inputs/graphics-sources/$source" "$builder/graphics/in/$source"
done <<< "$sources"
archive=$(python3 -B "$here/prepare-inputs.py" --root "$inputs" --wayland-protocols-archive)
sudo -n cp -- "$inputs/$archive" "$builder/graphics/in/"
sudo -n chown -R 0:0 "$builder/graphics/in"
# The replay commits never reach the output; they carry the author and committer
# Git resolves for the user running this script, which build-runtime.py checks.
identity=()
for role in AUTHOR COMMITTER; do
	ident=$(git var "GIT_${role}_IDENT" 2>/dev/null) ||
		fail "Git resolves no ${role} identity here: configure a Git name and email for this user"
	name=${ident%% <*}
	email=${ident#*<}
	identity+=("GIT_${role}_NAME=$name" "GIT_${role}_EMAIL=${email%%>*}")
done
# The sealer's verifiers read the producer's own metadata and the series it
# is built against, so the builder holds a copy of exactly those paths.
(CDPATH= cd -- "$repository" && tar -cf - tools/rootfs/vulkan scripts/patch_series.py \
	tests/integration/gpu/opengl_cts_plan.py dependencies/patches/mesa \
	dependencies/patches/virglrenderer) | sudo -n tar -xf - -C "$builder/opt/uml"
# Both runtimes take their sources and series from the one metadata root. The i386
# one goes into its own work root, runtime and receipt; it builds no Vulkan loader
# (the image takes Arch's) and installs nothing outside usr/lib32.
build_runtime()
{
	"$here/run-in-root.sh" "$builder" env "${identity[@]}" python3 -B /opt/uml/tools/rootfs/vulkan/build-runtime.py \
		--architecture "$1" --layout arch --sources /graphics/in --work-root "/graphics/work$2" \
		--metadata-root /opt/uml/tools/rootfs/vulkan --outer-root /opt/uml \
		--closure-root /graphics/closure --runtime-root "/graphics/runtime$2" \
		--receipt "/graphics/runtime$2.receipt.json"
}
build_runtime amd64 ''
build_runtime i386 -i386
producer_stage "$(dirname "$output")" "$(basename "$output")"
stage=$staging_dir
sudo -n cp -a "$builder/graphics/runtime" "$stage/runtime"
sudo -n cp "$builder/graphics/runtime.receipt.json" "$stage/runtime.receipt.json"
sudo -n cp -a "$builder/graphics/runtime-i386" "$stage/runtime-i386"
sudo -n cp "$builder/graphics/runtime-i386.receipt.json" "$stage/runtime-i386.receipt.json"
sudo -n python3 -B "$here/licences.py" --measure-graphics "$stage/runtime.receipt.json" \
	"$builder/graphics/work/sources"
sudo -n python3 -B "$here/licences.py" --measure-graphics "$stage/runtime-i386.receipt.json" \
	"$builder/graphics/work-i386/sources"
sudo -n python3 -B "$here/graphics_inputs.py" --bind "$stage/runtime.receipt.json" \
	--identity "$work_dir/prepared-roots.json"
sudo -n python3 -B "$here/graphics_inputs.py" --bind "$stage/runtime-i386.receipt.json" \
	--identity "$work_dir/prepared-roots.json"
python3 -B "$here/licences.py" --verify-graphics "$stage/runtime.receipt.json" "$inputs/graphics-sources"
python3 -B "$here/licences.py" --verify-graphics "$stage/runtime-i386.receipt.json" "$inputs/graphics-sources"
sudo -n chown -R "$(id -u):$(id -g)" "$stage"
chmod -R u+rwX "$stage"
producer_publish "$stage" "$output"
producer_finish
sudo -n rm -rf -- "$builder"
printf '%s\n' "Built the x86-64 and i386 guest graphics runtimes: $output"
