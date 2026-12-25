#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu

ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
VERIFIER="$ROOT_DIR/dependencies/cmake/VerifyIosX86Prefix.cmake"
TEST_ROOT=$(mktemp -d "${TMPDIR:-/tmp}/uml-ios-x86-prefix.XXXXXX")
trap 'rm -rf -- "$TEST_ROOT"' EXIT HUP INT TERM

TEST_NAME=test-verify-ios-x86-prefix.sh
. "$(dirname -- "$0")/../support/expect.sh"

# --shard INDEX/COUNT runs every COUNTth check from INDEX: the shards together
# run each check once. Each shard builds the fixtures its own checks use.
# --list prints, without running compilers or cmake, the indices of the checks
# each --shard selects, one "INDEX/COUNT check:N" line each; with it --shard
# may repeat, so that one run lists every shard.
SHARDS=
LIST_ONLY=0
while [ $# -gt 0 ]; do
	case "$1" in
	--shard)
		SHARDS="$SHARDS $2"
		shift 2
		;;
	--list)
		LIST_ONLY=1
		shift
		;;
	*)
		fail "unexpected argument: $1"
		;;
	esac
done
SHARDS=${SHARDS:- 0/1}
# shellcheck disable=SC2086
set -- $SHARDS
[ $# -eq 1 ] || [ "$LIST_ONLY" -eq 1 ] || fail "--shard repeats only with --list"
SHARD_INDEX=${1%/*}
SHARD_COUNT=${1#*/}
CHECKS=0
CHECKS_RUN=0
mine() {
	CHECKS=$((CHECKS + 1))
	if [ "$LIST_ONLY" -eq 1 ]; then
		for spec in $SHARDS; do
			if [ $(((CHECKS - 1) % ${spec#*/})) -eq "${spec%/*}" ]; then
				CHECKS_RUN=$((CHECKS_RUN + 1))
				printf '%s check:%s\n' "$spec" "$CHECKS"
			fi
		done
		return 1
	fi
	if [ $(((CHECKS - 1) % SHARD_COUNT)) -eq "$SHARD_INDEX" ]; then
		CHECKS_RUN=$((CHECKS_RUN + 1))
		return 0
	fi
	return 1
}
if [ "$LIST_ONLY" -eq 1 ]; then
	xcrun() {
		while [ $# -gt 0 ]; do
			case "$1" in
			-o)
				: >"$2"
				shift 2
				;;
			rcs)
				: >"$2"
				shift 2
				;;
			*)
				shift
				;;
			esac
		done
	}
fi
check_diagnostic() {
	if mine; then expect_cmake_diagnostic "$@"; fi
}

# Both platforms carry the first set; the device carries the second as well.
ARCHIVES="libsoftfloat_3e.a libcephes_128bit.a"
HEADERS="include/SoftFloat-3e/opts-GCC.h include/SoftFloat-3e/platform.h
include/SoftFloat-3e/primitiveTypes.h include/SoftFloat-3e/softfloat.h
include/SoftFloat-3e/softfloat_types.h include/cephes_128bit.h"
LICENSES="fex/LICENSE fex/cephes-LICENSE"
FEXCORE_ARCHIVES="libFEXCore.a libFEXCore_Base.a libJemallocDummy.a libfmt.a
libxxhash.a"
FEXCORE_HEADERS="include/FEXCore/Core/Context.h
include/FEXCore/Utils/AllocatorHooks.h include/FEXCore/Config/ConfigValues.inl
include/FEXCore/IR/IRDefines.inc include/fmt/format.h include/xxhash.h
include/ankerl/unordered_dense.h"
# Headers the verifier does not name: the receipt alone binds them.
UNNAMED_HEADERS="include/FEXCore/Utils/Allocator.h include/FEXCore/fextl/string.h"
FEXCORE_LICENSES="fex/vixl-LICENSE fmt/LICENSE xxhash/LICENSE
unordered-dense/LICENSE"
JIT_WRITE_NAMES="pthread_jit_write_protect_np pthread_jit_write_with_callback_np
pthread_jit_write_freeze_callbacks_np"

# FIXTURE_ROOT is a source root whose platform receipts are the checked-in ones
# with the digests of the fixture's own headers and licences, which
# bind-ios-x86-digests.sh writes. The manifest and the series are the
# checked-in ones.
FIXTURE_ROOT="$TEST_ROOT/source"
mkdir -p "$FIXTURE_ROOT/dependencies/platforms" \
	"$FIXTURE_ROOT/dependencies/patches/fex"
cp "$ROOT_DIR/dependencies/manifest.tsv" "$FIXTURE_ROOT/dependencies/"
cp "$ROOT_DIR/dependencies/patches/fex/series.tsv" \
	"$FIXTURE_ROOT/dependencies/patches/fex/"

verify() {
	cmake -DPREFIX="$1" -DSOURCE_ROOT="${3:-$FIXTURE_ROOT}" -DPLATFORM="$2" \
		-P "$VERIFIER"
}

series_tree() {
	awk -F '\t' '$1 == "tree" { print $2 }' \
		"$ROOT_DIR/dependencies/patches/$1/series.tsv"
}

# sentinels NAME: the symbols the checked-in device receipt binds to NAME.
sentinels() {
	awk -F '\t' -v name="defines:$1" '$1 == name { print $2 }' \
		"$ROOT_DIR/dependencies/platforms/ios-device-x86-arm64.tsv" |
		tr , ' '
}

# archive OUTPUT SDK TARGET [OBJECT...]: a static archive for TARGET holding a
# member that defines the symbols the checked-in receipt binds to OUTPUT's name
# and a placeholder, and each OBJECT.
archive() {
	output=$1
	sdk=$2
	target=$3
	shift 3
	name=$(basename -- "$output")
	member="$TEST_ROOT/member-$name"
	{
		printf '\t.text\n'
		for symbol in $(sentinels "$name") _uml_ios_x86_fixture; do
			printf '\t.globl %s\n%s:\n\t.long 0\n' "$symbol" "$symbol"
		done
	} >"$member.s"
	xcrun --sdk "$sdk" clang -target "$target" -c "$member.s" -o "$member.o"
	rm -f -- "$output"
	xcrun ar rcs "$output" "$member.o" "$@"
}

# make_prefix PREFIX PLATFORM: a prefix that passes verification.
make_prefix() {
	prefix=$1
	archives=$ARCHIVES
	headers=$HEADERS
	licenses=$LICENSES
	case "$2" in
	ios)
		sdk=iphoneos target=arm64-apple-ios26.0
		receipt=ios-device-x86-arm64.tsv
		archives="$ARCHIVES $FEXCORE_ARCHIVES"
		headers="$HEADERS $FEXCORE_HEADERS $UNNAMED_HEADERS"
		licenses="$LICENSES $FEXCORE_LICENSES"
		;;
	ios-simulator)
		sdk=iphonesimulator target=arm64-apple-ios26.0-simulator
		receipt=ios-simulator-x86-arm64.tsv
		;;
	esac
	mkdir -p "$prefix/lib" "$prefix/share/uml-dependencies"
	for name in $archives; do
		archive "$prefix/lib/$name" "$sdk" "$target"
	done
	for header in $headers; do
		mkdir -p "$prefix/$(dirname -- "$header")"
		printf '%s\n' fixture >"$prefix/$header"
	done
	for license in $licenses; do
		mkdir -p "$prefix/share/uml-dependencies/licenses/$(dirname -- "$license")"
		printf '%s\n' fixture \
			>"$prefix/share/uml-dependencies/licenses/$license"
	done
	cp "$ROOT_DIR/dependencies/platforms/$receipt" \
		"$FIXTURE_ROOT/dependencies/platforms/$receipt"
	if [ "$LIST_ONLY" -eq 0 ]; then
		"$ROOT_DIR/dependencies/bind-ios-x86-digests.sh" "$prefix" \
			"$FIXTURE_ROOT/dependencies/platforms/$receipt"
	fi
	cp "$ROOT_DIR/dependencies/manifest.tsv" \
		"$prefix/share/uml-dependencies/manifest.tsv"
	cp "$FIXTURE_ROOT/dependencies/platforms/$receipt" \
		"$prefix/share/uml-dependencies/$receipt"
	{
		printf 'source\ttree\n'
		printf '%s\t%s\n' fex "$(series_tree fex)"
	} >"$prefix/share/uml-dependencies/source-trees.tsv"
}

copy_fixture() {
	cp -R "$DEVICE" "$1"
}

command -v xcrun >/dev/null 2>&1 || fail "xcrun is required"
command -v python3 >/dev/null 2>&1 || fail "python3 is required"
printf '%s\n' 'int uml_ios_x86_fixture(void) { return 0; }' \
	>"$TEST_ROOT/fixture.c"
DEVICE="$TEST_ROOT/device"
SIMULATOR="$TEST_ROOT/simulator"
make_prefix "$DEVICE" ios
make_prefix "$SIMULATOR" ios-simulator
TREES="$DEVICE/share/uml-dependencies/source-trees.tsv"

if mine; then
	verify "$DEVICE" ios >/dev/null || fail "a valid device prefix was rejected"
fi
if mine; then
	verify "$SIMULATOR" ios-simulator >/dev/null ||
		fail "a valid Simulator prefix was rejected"
fi

# A relative prefix and source root name the same files as absolute ones,
# whichever directory the script runs in.
if mine; then
	(CDPATH= cd -- "$TEST_ROOT" && cmake -DPREFIX=device -DSOURCE_ROOT=source \
		-DPLATFORM=ios -P "$VERIFIER") >/dev/null ||
		fail "a valid device prefix was rejected under a relative path"
fi
if mine; then
	(CDPATH= cd -- "$TEST_ROOT" && cmake -DPREFIX=simulator -DSOURCE_ROOT=./source \
		-DPLATFORM=ios-simulator -P "$VERIFIER") >/dev/null ||
		fail "a valid Simulator prefix was rejected under a relative path"
fi
CASE="$TEST_ROOT/relative-extra-archive"
copy_fixture "$CASE"
archive "$CASE/lib/libz.a" iphoneos arm64-apple-ios26.0
relative_verify() {
	(CDPATH= cd -- "$TEST_ROOT" && cmake -DPREFIX=relative-extra-archive \
		-DSOURCE_ROOT=source -DPLATFORM=ios -P "$VERIFIER")
}
check_diagnostic "relative-extra-archive/lib holds" relative_verify

check_diagnostic "Unsupported iOS x86 platform" \
	verify "$DEVICE" macos
# The Simulator prefix has no FEXCore, which the device prefix must carry.
check_diagnostic "lib/libFEXCore.a" verify "$SIMULATOR" ios

# Every archive is an arm64 archive for the platform at iOS 26.0.
CASE="$TEST_ROOT/simulator-as-device"
copy_fixture "$CASE"
for name in $ARCHIVES $FEXCORE_ARCHIVES; do
	archive "$CASE/lib/$name" iphonesimulator arm64-apple-ios26.0-simulator
done
check_diagnostic "lib/libsoftfloat_3e.a" verify "$CASE" ios
CASE="$TEST_ROOT/device-as-simulator"
cp -R "$SIMULATOR" "$CASE"
for name in $ARCHIVES; do
	archive "$CASE/lib/$name" iphoneos arm64-apple-ios26.0
done
check_diagnostic "lib/libsoftfloat_3e.a" verify "$CASE" ios-simulator

CASE="$TEST_ROOT/simulator-member"
copy_fixture "$CASE"
archive "$CASE/lib/libcephes_128bit.a" iphonesimulator \
	arm64-apple-ios26.0-simulator
check_diagnostic "lib/libcephes_128bit.a" verify "$CASE" ios

CASE="$TEST_ROOT/old-deployment-target"
copy_fixture "$CASE"
archive "$CASE/lib/libsoftfloat_3e.a" iphoneos arm64-apple-ios18.0
check_diagnostic "lib/libsoftfloat_3e.a" verify "$CASE" ios

# A prefix built at the macOS floor is a stale iOS prefix.
CASE="$TEST_ROOT/macos-floor-deployment-target"
copy_fixture "$CASE"
archive "$CASE/lib/libsoftfloat_3e.a" iphoneos arm64-apple-ios27.0
check_diagnostic "lib/libsoftfloat_3e.a: minos 27.0" verify "$CASE" ios

CASE="$TEST_ROOT/intel-archive"
copy_fixture "$CASE"
archive "$CASE/lib/libcephes_128bit.a" iphonesimulator \
	x86_64-apple-ios26.0-simulator
check_diagnostic "lib/libcephes_128bit.a" verify "$CASE" ios

# Each library is a static archive: a dynamic library under an archive's name
# is arm64 and built for the platform at iOS 26.0, and a consumer would load it
# at run time.
CASE="$TEST_ROOT/dylib-as-archive"
copy_fixture "$CASE"
printf '%s\n' 'int uml_ios_x86_dylib(void) { return 0; }' \
	>"$TEST_ROOT/dylib.c"
xcrun --sdk iphoneos clang -target arm64-apple-ios26.0 -dynamiclib \
	"$TEST_ROOT/dylib.c" -o "$TEST_ROOT/libdynamic.dylib"
rm -f -- "$CASE/lib/libcephes_128bit.a"
cp "$TEST_ROOT/libdynamic.dylib" "$CASE/lib/libcephes_128bit.a"
check_diagnostic "lib/libcephes_128bit.a is not a static archive" \
	verify "$CASE" ios

# FEXCore, fmt and xxHash are archives for the device at iOS 26.0 too.
for name in $FEXCORE_ARCHIVES; do
	CASE="$TEST_ROOT/simulator-$name"
	copy_fixture "$CASE"
	archive "$CASE/lib/$name" iphonesimulator arm64-apple-ios26.0-simulator
	check_diagnostic "lib/$name" verify "$CASE" ios
	CASE="$TEST_ROOT/missing-$name"
	copy_fixture "$CASE"
	rm "$CASE/lib/$name"
	check_diagnostic "lib/$name" verify "$CASE" ios
done
CASE="$TEST_ROOT/old-fexcore-deployment-target"
copy_fixture "$CASE"
archive "$CASE/lib/libFEXCore.a" iphoneos arm64-apple-ios18.0
check_diagnostic "lib/libFEXCore.a" verify "$CASE" ios
CASE="$TEST_ROOT/fexcore-dylib-as-archive"
copy_fixture "$CASE"
rm -f -- "$CASE/lib/libfmt.a"
cp "$TEST_ROOT/libdynamic.dylib" "$CASE/lib/libfmt.a"
check_diagnostic "lib/libfmt.a is not a static archive" \
	verify "$CASE" ios

# FEXCore reaches executable memory through its embedder's hooks: no archive of
# the device prefix may call any of the three entry points that let a thread
# write JIT memory, whichever library the archive is.
for name in $JIT_WRITE_NAMES; do
	printf 'void %s(void);\nvoid uml_ios_x86_jit(void) { %s(); }\n' \
		"$name" "$name" >"$TEST_ROOT/jit-$name.c"
	xcrun --sdk iphoneos clang -target arm64-apple-ios26.0 -c \
		"$TEST_ROOT/jit-$name.c" -o "$TEST_ROOT/jit-$name.o"
done
for name in $ARCHIVES $FEXCORE_ARCHIVES; do
	CASE="$TEST_ROOT/jit-write-protect-$name"
	copy_fixture "$CASE"
	archive "$CASE/lib/$name" iphoneos arm64-apple-ios26.0 \
		"$TEST_ROOT/jit-pthread_jit_write_protect_np.o"
	check_diagnostic \
		"lib/$name imports _pthread_jit_write_protect_np, which writes JIT memory outside the executable-memory owner" \
		verify "$CASE" ios
done
for name in libFEXCore.a libfmt.a; do
	CASE="$TEST_ROOT/jit-write-callback-$name"
	copy_fixture "$CASE"
	archive "$CASE/lib/$name" iphoneos arm64-apple-ios26.0 \
		"$TEST_ROOT/jit-pthread_jit_write_with_callback_np.o"
	check_diagnostic \
		"lib/$name imports _pthread_jit_write_with_callback_np" \
		verify "$CASE" ios
	CASE="$TEST_ROOT/jit-write-freeze-$name"
	copy_fixture "$CASE"
	archive "$CASE/lib/$name" iphoneos arm64-apple-ios26.0 \
		"$TEST_ROOT/jit-pthread_jit_write_freeze_callbacks_np.o"
	check_diagnostic \
		"lib/$name imports _pthread_jit_write_freeze_callbacks_np" \
		verify "$CASE" ios
done

# The receipt binds each archive to symbols it defines, so another library
# under an archive's name fails: a swapped archive, a library without its
# sentinels, and a receipt that binds nothing to an archive.
CASE="$TEST_ROOT/swapped-archive"
copy_fixture "$CASE"
cp "$CASE/lib/libxxhash.a" "$CASE/lib/libfmt.a"
check_diagnostic "lib/libfmt.a does not define __ZN3fmt3v12" \
	verify "$CASE" ios
CASE="$TEST_ROOT/swapped-fexcore-archive"
copy_fixture "$CASE"
cp "$CASE/lib/libFEXCore_Base.a" "$CASE/lib/libFEXCore.a"
check_diagnostic "lib/libFEXCore.a does not define" verify "$CASE" ios
CASE="$TEST_ROOT/swapped-simulator-archive"
cp -R "$SIMULATOR" "$CASE"
cp "$CASE/lib/libcephes_128bit.a" "$CASE/lib/libsoftfloat_3e.a"
check_diagnostic "lib/libsoftfloat_3e.a does not define _extF80_add" \
	verify "$CASE" ios-simulator
CASE="$TEST_ROOT/sentinel-without-symbols"
copy_fixture "$CASE"
printf '\t.text\n' >"$TEST_ROOT/empty.s"
xcrun --sdk iphoneos clang -target arm64-apple-ios26.0 -c \
	"$TEST_ROOT/empty.s" -o "$TEST_ROOT/empty.o"
rm -f -- "$CASE/lib/libxxhash.a"
xcrun ar rcs "$CASE/lib/libxxhash.a" "$TEST_ROOT/empty.o"
check_diagnostic "lib/libxxhash.a does not define" verify "$CASE" ios
UNBOUND="$TEST_ROOT/unbound-archive-source"
cp -R "$FIXTURE_ROOT" "$UNBOUND"
grep -v '^defines:libfmt.a' \
	"$FIXTURE_ROOT/dependencies/platforms/ios-device-x86-arm64.tsv" \
	>"$UNBOUND/dependencies/platforms/ios-device-x86-arm64.tsv"
CASE="$TEST_ROOT/unbound-archive"
copy_fixture "$CASE"
cp "$UNBOUND/dependencies/platforms/ios-device-x86-arm64.tsv" \
	"$CASE/share/uml-dependencies/"
check_diagnostic "binds no symbols to libfmt.a" \
	verify "$CASE" ios "$UNBOUND"
UNBOUND="$TEST_ROOT/foreign-archive-source"
cp -R "$FIXTURE_ROOT" "$UNBOUND"
printf 'defines:libFEXCore.a\t_uml_ios_x86_fixture\n' |
	cat "$FIXTURE_ROOT/dependencies/platforms/ios-simulator-x86-arm64.tsv" - \
		>"$UNBOUND/dependencies/platforms/ios-simulator-x86-arm64.tsv"
CASE="$TEST_ROOT/foreign-archive"
cp -R "$SIMULATOR" "$CASE"
cp "$UNBOUND/dependencies/platforms/ios-simulator-x86-arm64.tsv" \
	"$CASE/share/uml-dependencies/"
check_diagnostic "binds symbols to libFEXCore.a, which ios-simulator does not carry" \
	verify "$CASE" ios-simulator "$UNBOUND"

# The prefix holds its platform's archives and no other payload: the Simulator
# carries no FEXCore, and a library nothing declares is refused.
CASE="$TEST_ROOT/simulator-with-fexcore-archive"
cp -R "$SIMULATOR" "$CASE"
archive "$CASE/lib/libFEXCore.a" iphonesimulator \
	arm64-apple-ios26.0-simulator
check_diagnostic "lib holds libFEXCore.a" verify "$CASE" ios-simulator
CASE="$TEST_ROOT/simulator-with-fexcore-headers"
cp -R "$SIMULATOR" "$CASE"
mkdir -p "$CASE/include/FEXCore/Core"
printf '%s\n' fixture >"$CASE/include/FEXCore/Core/Context.h"
check_diagnostic "the iOS Simulator prefix carries FEXCore" \
	verify "$CASE" ios-simulator
CASE="$TEST_ROOT/simulator-with-xxhash-header"
cp -R "$SIMULATOR" "$CASE"
printf '%s\n' fixture >"$CASE/include/xxhash.h"
check_diagnostic "the iOS Simulator prefix carries FEXCore" \
	verify "$CASE" ios-simulator
CASE="$TEST_ROOT/undeclared-device-archive"
copy_fixture "$CASE"
archive "$CASE/lib/libz.a" iphoneos arm64-apple-ios26.0
check_diagnostic "lib holds" verify "$CASE" ios
CASE="$TEST_ROOT/undeclared-simulator-file"
cp -R "$SIMULATOR" "$CASE"
printf '%s\n' fixture >"$CASE/lib/libextra.dylib"
check_diagnostic "lib holds" verify "$CASE" ios-simulator

# Each staged library carries its licence.
for license in $LICENSES $FEXCORE_LICENSES; do
	CASE="$TEST_ROOT/missing-licence-$(printf '%s' "$license" | tr / -)"
	copy_fixture "$CASE"
	rm "$CASE/share/uml-dependencies/licenses/$license"
	check_diagnostic "licenses/$license" verify "$CASE" ios
done
CASE="$TEST_ROOT/simulator-missing-licence"
cp -R "$SIMULATOR" "$CASE"
rm "$CASE/share/uml-dependencies/licenses/fex/cephes-LICENSE"
check_diagnostic "licenses/fex/cephes-LICENSE" \
	verify "$CASE" ios-simulator

# The receipt binds each licence file by digest: an empty or edited licence
# fails, and so does one the receipt does not list.
for license in $LICENSES $FEXCORE_LICENSES; do
	CASE="$TEST_ROOT/empty-licence-$(printf '%s' "$license" | tr / -)"
	copy_fixture "$CASE"
	: >"$CASE/share/uml-dependencies/licenses/$license"
	check_diagnostic "licenses/$license has sha256" verify "$CASE" ios
	CASE="$TEST_ROOT/edited-licence-$(printf '%s' "$license" | tr / -)"
	copy_fixture "$CASE"
	printf '%s\n' changed \
		>"$CASE/share/uml-dependencies/licenses/$license"
	check_diagnostic "licenses/$license has sha256" verify "$CASE" ios
done
CASE="$TEST_ROOT/simulator-empty-licence"
cp -R "$SIMULATOR" "$CASE"
: >"$CASE/share/uml-dependencies/licenses/fex/LICENSE"
check_diagnostic "licenses/fex/LICENSE has sha256" \
	verify "$CASE" ios-simulator
CASE="$TEST_ROOT/extra-licence"
copy_fixture "$CASE"
mkdir -p "$CASE/share/uml-dependencies/licenses/softfloat"
printf '%s\n' fixture >"$CASE/share/uml-dependencies/licenses/softfloat/LICENSE"
check_diagnostic "licenses/softfloat/LICENSE is installed, and ios-device-x86-arm64.tsv binds no digest for it" \
	verify "$CASE" ios
UNBOUND="$TEST_ROOT/unbound-licence-source"
cp -R "$FIXTURE_ROOT" "$UNBOUND"
grep -v 'sha256:share/uml-dependencies/licenses/fex/vixl-LICENSE' \
	"$FIXTURE_ROOT/dependencies/platforms/ios-device-x86-arm64.tsv" \
	>"$UNBOUND/dependencies/platforms/ios-device-x86-arm64.tsv"
CASE="$TEST_ROOT/unbound-licence"
copy_fixture "$CASE"
cp "$UNBOUND/dependencies/platforms/ios-device-x86-arm64.tsv" \
	"$CASE/share/uml-dependencies/"
check_diagnostic "binds no digest for share/uml-dependencies/licenses/fex/vixl-LICENSE" \
	verify "$CASE" ios "$UNBOUND"

# The receipt binds each header by digest.
CASE="$TEST_ROOT/edited-header"
copy_fixture "$CASE"
printf '%s\n' 'changed' >"$CASE/include/cephes_128bit.h"
check_diagnostic "include/cephes_128bit.h has sha256" \
	verify "$CASE" ios
CASE="$TEST_ROOT/edited-opts-header"
copy_fixture "$CASE"
printf '%s\n' 'changed' >"$CASE/include/SoftFloat-3e/opts-GCC.h"
check_diagnostic "include/SoftFloat-3e/opts-GCC.h has sha256" \
	verify "$CASE" ios
for header in $FEXCORE_HEADERS; do
	CASE="$TEST_ROOT/edited-$(printf '%s' "$header" | tr / -)"
	copy_fixture "$CASE"
	printf '%s\n' 'changed' >"$CASE/$header"
	check_diagnostic "$header has sha256" verify "$CASE" ios
done
UNBOUND="$TEST_ROOT/unbound-source"
cp -R "$FIXTURE_ROOT" "$UNBOUND"
grep -v 'sha256:include/cephes_128bit.h' \
	"$FIXTURE_ROOT/dependencies/platforms/ios-device-x86-arm64.tsv" \
	>"$UNBOUND/dependencies/platforms/ios-device-x86-arm64.tsv"
CASE="$TEST_ROOT/unbound-header"
copy_fixture "$CASE"
cp "$UNBOUND/dependencies/platforms/ios-device-x86-arm64.tsv" \
	"$CASE/share/uml-dependencies/"
check_diagnostic "binds no digest for include/cephes_128bit.h" \
	verify "$CASE" ios "$UNBOUND"

# The prefix holds the headers its receipt binds and no other: a header the
# verifier does not name is bound all the same, and a header the receipt does
# not list, or lists and the prefix lacks, fails on either platform.
for header in $UNNAMED_HEADERS; do
	CASE="$TEST_ROOT/edited-unnamed-$(printf '%s' "$header" | tr / -)"
	copy_fixture "$CASE"
	printf '%s\n' changed >"$CASE/$header"
	check_diagnostic "$header has sha256" verify "$CASE" ios
	CASE="$TEST_ROOT/removed-unnamed-$(printf '%s' "$header" | tr / -)"
	copy_fixture "$CASE"
	rm "$CASE/$header"
	check_diagnostic "$header" verify "$CASE" ios
done
CASE="$TEST_ROOT/extra-device-header"
copy_fixture "$CASE"
printf '%s\n' fixture >"$CASE/include/FEXCore/Utils/Extra.h"
check_diagnostic "include/FEXCore/Utils/Extra.h is installed, and ios-device-x86-arm64.tsv binds no digest for it" \
	verify "$CASE" ios
CASE="$TEST_ROOT/extra-device-header-outside-fexcore"
copy_fixture "$CASE"
printf '%s\n' fixture >"$CASE/include/extra.h"
check_diagnostic "include/extra.h is installed" verify "$CASE" ios
CASE="$TEST_ROOT/extra-simulator-header"
cp -R "$SIMULATOR" "$CASE"
printf '%s\n' fixture >"$CASE/include/SoftFloat-3e/extra.h"
check_diagnostic "include/SoftFloat-3e/extra.h is installed, and ios-simulator-x86-arm64.tsv binds no digest for it" \
	verify "$CASE" ios-simulator
for header in $HEADERS; do
	CASE="$TEST_ROOT/simulator-edited-$(printf '%s' "$header" | tr / -)"
	cp -R "$SIMULATOR" "$CASE"
	printf '%s\n' changed >"$CASE/$header"
	check_diagnostic "$header has sha256" \
		verify "$CASE" ios-simulator
	CASE="$TEST_ROOT/simulator-removed-$(printf '%s' "$header" | tr / -)"
	cp -R "$SIMULATOR" "$CASE"
	rm "$CASE/$header"
	check_diagnostic "$header" verify "$CASE" ios-simulator
done
# A row the prefix has no file for, one that is neither a header nor a
# licence, and a directory link that hides installed files all fail.
UNBOUND="$TEST_ROOT/phantom-row-source"
cp -R "$FIXTURE_ROOT" "$UNBOUND"
printf 'sha256:include/FEXCore/Phantom.h\t%s\n' \
	"$(printf '%s\n' fixture | shasum -a 256 | awk '{ print $1 }')" |
	cat "$FIXTURE_ROOT/dependencies/platforms/ios-device-x86-arm64.tsv" - \
		>"$UNBOUND/dependencies/platforms/ios-device-x86-arm64.tsv"
CASE="$TEST_ROOT/phantom-row"
copy_fixture "$CASE"
cp "$UNBOUND/dependencies/platforms/ios-device-x86-arm64.tsv" \
	"$CASE/share/uml-dependencies/"
check_diagnostic "include/FEXCore/Phantom.h" verify "$CASE" ios "$UNBOUND"
UNBOUND="$TEST_ROOT/stray-row-source"
cp -R "$FIXTURE_ROOT" "$UNBOUND"
printf 'sha256:lib/libfmt.a\t%s\n' \
	"$(shasum -a 256 <"$DEVICE/lib/libfmt.a" | awk '{ print $1 }')" |
	cat "$FIXTURE_ROOT/dependencies/platforms/ios-device-x86-arm64.tsv" - \
		>"$UNBOUND/dependencies/platforms/ios-device-x86-arm64.tsv"
CASE="$TEST_ROOT/stray-row"
copy_fixture "$CASE"
cp "$UNBOUND/dependencies/platforms/ios-device-x86-arm64.tsv" \
	"$CASE/share/uml-dependencies/"
check_diagnostic "binds lib/libfmt.a, which is neither a header nor a licence" \
	verify "$CASE" ios "$UNBOUND"
CASE="$TEST_ROOT/linked-header-directory"
copy_fixture "$CASE"
mkdir -p "$TEST_ROOT/elsewhere"
printf '%s\n' fixture >"$TEST_ROOT/elsewhere/hidden.h"
ln -s "$TEST_ROOT/elsewhere" "$CASE/include/hidden"
check_diagnostic "holds a symbolic link" verify "$CASE" ios

# Required payload is present and not a symlink.
CASE="$TEST_ROOT/missing-archive"
copy_fixture "$CASE"
rm "$CASE/lib/libsoftfloat_3e.a"
check_diagnostic "lib/libsoftfloat_3e.a" verify "$CASE" ios

CASE="$TEST_ROOT/linked-header"
copy_fixture "$CASE"
rm "$CASE/include/cephes_128bit.h"
ln -s "$DEVICE/include/cephes_128bit.h" "$CASE/include/cephes_128bit.h"
check_diagnostic "include/cephes_128bit.h" verify "$CASE" ios

# The installed platform receipt is the checked-in one, byte for byte.
CASE="$TEST_ROOT/edited-receipt"
copy_fixture "$CASE"
sed 's/^format\t2$/format\t3/' \
	"$DEVICE/share/uml-dependencies/ios-device-x86-arm64.tsv" \
	>"$CASE/share/uml-dependencies/ios-device-x86-arm64.tsv"
cmp -s "$DEVICE/share/uml-dependencies/ios-device-x86-arm64.tsv" \
	"$CASE/share/uml-dependencies/ios-device-x86-arm64.tsv" &&
	fail "the receipt fixture edit changed nothing"
check_diagnostic "provenance does not match" verify "$CASE" ios

CASE="$TEST_ROOT/missing-receipt"
copy_fixture "$CASE"
rm "$CASE/share/uml-dependencies/ios-device-x86-arm64.tsv"
check_diagnostic "share/uml-dependencies/ios-device-x86-arm64.tsv" \
	verify "$CASE" ios

# The prefix was built from the product's manifest rows, and only from them:
# a row of another product changes nothing.
CASE="$TEST_ROOT/changed-manifest-row"
copy_fixture "$CASE"
awk -F '\t' -v OFS='\t' '$1 == "fex" { $5 = "0000000" } { print }' \
	"$ROOT_DIR/dependencies/manifest.tsv" \
	>"$CASE/share/uml-dependencies/manifest.tsv"
check_diagnostic "manifest rows do not match" verify "$CASE" ios
CASE="$TEST_ROOT/other-product-row"
if mine; then
	copy_fixture "$CASE"
	awk -F '\t' -v OFS='\t' '$1 == "libslirp" { $5 = "0000000" } { print }' \
		"$ROOT_DIR/dependencies/manifest.tsv" \
		>"$CASE/share/uml-dependencies/manifest.tsv"
	verify "$CASE" ios >/dev/null ||
		fail "a changed row of another product invalidated the prefix"
fi

# The Simulator prefix builds from the FEX source alone: a changed pin of fmt,
# xxHash or unordered_dense leaves it current, and the device prefix, which is
# built with all three, stale. A changed FEX pin stales both.
for source in fmt xxhash unordered-dense; do
	PINNED="$TEST_ROOT/changed-$source-pin"
	cp -R "$FIXTURE_ROOT" "$PINNED"
	awk -F '\t' -v OFS='\t' -v name="$source" \
		'$1 == name { $5 = "0000000" } { print }' \
		"$ROOT_DIR/dependencies/manifest.tsv" \
		>"$PINNED/dependencies/manifest.tsv"
	cmp -s "$ROOT_DIR/dependencies/manifest.tsv" \
		"$PINNED/dependencies/manifest.tsv" &&
		fail "the $source pin edit changed nothing"
	if mine; then
		verify "$SIMULATOR" ios-simulator "$PINNED" >/dev/null ||
			fail "a changed $source pin invalidated the Simulator prefix"
	fi
	check_diagnostic "manifest rows do not match" \
		verify "$DEVICE" ios "$PINNED"
done
PINNED="$TEST_ROOT/changed-fex-pin"
cp -R "$FIXTURE_ROOT" "$PINNED"
awk -F '\t' -v OFS='\t' '$1 == "fex" { $5 = "0000000" } { print }' \
	"$ROOT_DIR/dependencies/manifest.tsv" >"$PINNED/dependencies/manifest.tsv"
check_diagnostic "manifest rows do not match" \
	verify "$SIMULATOR" ios-simulator "$PINNED"

# The patched FEX source records the tree its series records.
CASE="$TEST_ROOT/stale-fex"
copy_fixture "$CASE"
awk -F '\t' -v OFS='\t' \
	'$1 == "fex" { $2 = "0000000000000000000000000000000000000000" }
	{ print }' "$TREES" >"$CASE/share/uml-dependencies/source-trees.tsv"
check_diagnostic "fex was built from tree" verify "$CASE" ios

CASE="$TEST_ROOT/missing-fex-tree"
copy_fixture "$CASE"
grep -v '^fex	' "$TREES" >"$CASE/share/uml-dependencies/source-trees.tsv"
check_diagnostic "fex was built from tree ''" verify "$CASE" ios

CASE="$TEST_ROOT/extra-source-tree"
copy_fixture "$CASE"
printf 'glib\t%s\n' 0000000000000000000000000000000000000000 \
	>>"$CASE/share/uml-dependencies/source-trees.tsv"
check_diagnostic "source trees list" verify "$CASE" ios

CASE="$TEST_ROOT/missing-source-trees"
copy_fixture "$CASE"
rm "$CASE/share/uml-dependencies/source-trees.tsv"
check_diagnostic "source trees are missing" verify "$CASE" ios

# bind-ios-x86-digests.sh rewrites a receipt's digest rows from a prefix and
# keeps its other rows: a second run changes nothing, and a prefix without a
# header directory is refused.
if mine; then
	BOUND="$TEST_ROOT/bound-receipt.tsv"
	cp "$ROOT_DIR/dependencies/platforms/ios-device-x86-arm64.tsv" "$BOUND"
	"$ROOT_DIR/dependencies/bind-ios-x86-digests.sh" "$DEVICE" "$BOUND"
	cp "$BOUND" "$BOUND.again"
	"$ROOT_DIR/dependencies/bind-ios-x86-digests.sh" "$DEVICE" "$BOUND.again"
	cmp -s "$BOUND" "$BOUND.again" ||
		fail "binding the digests twice changed the receipt"
	cmp -s "$BOUND" "$DEVICE/share/uml-dependencies/ios-device-x86-arm64.tsv" ||
		fail "the digest rows differ from the ones the fixture receipt binds"
	grep -v '^sha256:' "$BOUND" >"$BOUND.rows"
	grep -v '^sha256:' "$ROOT_DIR/dependencies/platforms/ios-device-x86-arm64.tsv" \
		>"$BOUND.checked-in"
	cmp -s "$BOUND.rows" "$BOUND.checked-in" ||
		fail "binding the digests changed a row that is not a digest"
	expect_diagnostic "no include directory" \
		"$ROOT_DIR/dependencies/bind-ios-x86-digests.sh" "$TEST_ROOT/lib-only" \
		"$BOUND"
fi

[ "$CHECKS_RUN" -gt 0 ] ||
	fail "shard $SHARD_INDEX/$SHARD_COUNT selects none of the $CHECKS checks"
if [ "$LIST_ONLY" -eq 1 ]; then
	exit 0
fi
if [ "$SHARD_COUNT" -eq 1 ]; then
	printf '%s\n' "iOS x86 prefix verifier tests passed"
else
	printf '%s\n' "iOS x86 prefix verifier tests passed (shard $SHARD_INDEX/$SHARD_COUNT ran $CHECKS_RUN of $CHECKS checks)"
fi
