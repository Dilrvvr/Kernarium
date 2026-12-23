#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Build only a test archive of FEXCore: the store observer's, or the code
# pool checker's. Headers and other libraries still come from the separately
# verified production prefix.
set -eu
[ "$#" -eq 4 ] || {
	printf '%s\n' "Usage: $0 SOURCE_ROOT BUILD_ROOT macos|ios observer|reference|pool-check" >&2
	exit 2
}
sources=$1 output=$2 platform=$3 variant=$4
# shellcheck disable=SC1007 # Match the repository's CDPATH audit.
ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
case "$platform:$variant" in
macos:reference) sdk=macosx system=Darwin deployment=27.0 ;;
macos:observer) sdk=macosx system=Darwin deployment=27.0 ;;
macos:pool-check) sdk=macosx system=Darwin deployment=27.0 ;;
ios:observer) sdk=iphoneos system=iOS deployment=26.0 ;;
*) exit 2 ;;
esac
case "$variant" in
observer) flags=-DFEX_TRANSLATED_CODE_OBSERVER=1 check=OFF ;;
reference) flags="-DFEX_TRANSLATED_CODE_OBSERVER=1 -DFEX_TRANSLATED_CODE_REFERENCE=1" check=OFF ;;
pool-check) flags="" check=ON ;;
esac
"$ROOT_DIR/dependencies/prepare.sh" --product ios-x86-device --root "$sources" --verify
# shellcheck source=dependencies/build-common.sh
. "$ROOT_DIR/dependencies/build-common.sh"
tree=$(python3 -B "$ROOT_DIR/scripts/patch_series.py" recorded-tree --series-dir "$ROOT_DIR/dependencies/patches/fex")
source="$output/source"
mkdir -p "$source"
stage_source_tree "$sources/fex" "$source" "$tree"
for submodule in fmt:fmt xxhash:xxhash unordered-dense:unordered_dense; do
	name=${submodule%%:*}
	pin=$(awk -F '\t' -v name="$name" '$1 == name { print $5 }' "$ROOT_DIR/dependencies/manifest.tsv")
	destination="$source/External/${submodule#*:}"
	mkdir -p "$destination"
	stage_source_tree "$sources/$name" "$destination" "$(git -C "$sources/$name" rev-parse "$pin^{tree}")"
done
cc=$(xcrun --sdk "$sdk" --find clang)
cxx=$(xcrun --sdk "$sdk" --find clang++)
sysroot=$(xcrun --sdk "$sdk" --show-sdk-path)
env CMAKE_PREFIX_PATH= CPATH= CPLUS_INCLUDE_PATH= LIBRARY_PATH= \
	cmake -S "$source" -B "$output/build" -G Ninja \
	-DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx" \
	-DCMAKE_C_FLAGS= -DCMAKE_CXX_FLAGS="$flags" -DCMAKE_SYSTEM_NAME="$system" \
	-DCMAKE_SYSTEM_PROCESSOR=arm64 -DCMAKE_OSX_ARCHITECTURES=arm64 \
	-DCMAKE_OSX_SYSROOT="$sysroot" -DCMAKE_OSX_DEPLOYMENT_TARGET="$deployment" \
	-DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
	-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF \
	-DCMAKE_IGNORE_PREFIX_PATH='/opt/homebrew;/usr/local;/opt/local' \
	-DFEXCORE_EMBEDDED=ON -DOVERRIDE_VERSION=FEX-2611.1 \
	-DFEXCORE_CODE_POOL_CHECK="$check" \
	-DOVERRIDE_HASH="$(awk -F '\t' '$1 == "fex" {print $5}' "$ROOT_DIR/dependencies/manifest.tsv")" \
	-DTUNE_CPU=none -DTUNE_ARCH=generic -DHAS_CLANG_PRESERVE_ALL=OFF \
	-DENABLE_LTO=OFF -DENABLE_CCACHE=OFF -DENABLE_FEX_ALLOCATOR=OFF \
	-DENABLE_JEMALLOC_GLIBC_ALLOC=OFF -DENABLE_OFFLINE_TELEMETRY=OFF \
	-DENABLE_GDB_SYMBOLS=OFF -DBUILD_TESTING=OFF -DBUILD_FEXCONFIG=OFF -DBUILD_THUNKS=OFF \
	-DCMAKE_DISABLE_FIND_PACKAGE_fmt=ON -DCMAKE_DISABLE_FIND_PACKAGE_xxhash=ON \
	-DCMAKE_DISABLE_FIND_PACKAGE_unordered_dense=ON
cmake --build "$output/build" --parallel 8 --target FEXCore
archive="$output/build/FEXCore/Source/libFEXCore.a"
nm -g "$archive" >"$output/symbols.txt"
case "$variant" in
pool-check) grep -q 'CodePool9CheckTurn' "$output/symbols.txt" ;;
*) grep -q 'FEXTranslatedCodePublication' "$output/symbols.txt" ;;
esac
if [ "$variant" = reference ]; then
	grep -q 'FEXTranslatedCodeReferenceResult' "$output/symbols.txt"
elif grep -q 'FEXTranslatedCodeReference' "$output/symbols.txt"; then
	exit 1
fi
printf '%s\n' "$tree" >"$archive.tree"
printf 'built %s %s archive %s\n' "$platform" "$variant" "$archive"
