#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Build the x86-64 engines' libraries for arm64 iOS. Both platforms get the
# gadget engine's two numeric libraries, Berkeley SoftFloat 3e and the 128-bit
# Cephes functions, both from FEX's External directory. The device also gets
# FEXCore, the x86-64 JIT's translator, with the fmt, xxHash and unordered_dense
# it is built with; the Simulator carries no FEXCore. The Simulator build needs
# the FEX source alone (product ios-x86) and the device build all four sources
# (product ios-x86-device). The script is offline: it accepts only the already
# verified dependency sources maintained by dependencies/prepare.sh.
set -eu

ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
SOURCE_ROOT=${UML_DEPENDENCY_SOURCE_ROOT:-"$ROOT_DIR/external/sources"}
PREFIX=${UML_IOS_X86_DEPENDENCY_PREFIX:-}
WORK_ROOT=${UML_IOS_X86_DEPENDENCY_BUILD_ROOT:-"$ROOT_DIR/.build/dependency-build/ios-x86"}
VERIFY_SCRIPT="$ROOT_DIR/dependencies/cmake/VerifyIosX86Prefix.cmake"
JOBS=${UML_IOS_X86_DEPENDENCY_JOBS:-8}
DEPLOYMENT_TARGET=26.0
PLATFORM=ios-simulator
VERIFY_ONLY=0

fail() {
	printf '%s\n' "dependencies/build-ios-x86.sh: $*" >&2
	exit 1
}

usage() {
	printf '%s\n' \
		"Usage: dependencies/build-ios-x86.sh [options]" \
		"" \
		"Options:" \
		"  --platform NAME    ios-simulator (default) or ios" \
		"  --source-root PATH  Verified dependency source trees" \
		"  --prefix PATH       Output prefix" \
		"  --work-root PATH    Temporary build parent" \
		"  --jobs NUMBER       Parallel build jobs (default: 8)" \
		"  --verify-only       Verify an existing prefix" \
		"  -h, --help          Show this help"
}

while [ "$#" -gt 0 ]; do
	case "$1" in
	--platform)
		[ "$#" -ge 2 ] || fail "--platform requires ios or ios-simulator"
		PLATFORM=$2
		shift 2
		;;
	--source-root)
		[ "$#" -ge 2 ] || fail "--source-root requires a path"
		SOURCE_ROOT=$2
		shift 2
		;;
	--prefix)
		[ "$#" -ge 2 ] || fail "--prefix requires a path"
		PREFIX=$2
		shift 2
		;;
	--work-root)
		[ "$#" -ge 2 ] || fail "--work-root requires a path"
		WORK_ROOT=$2
		shift 2
		;;
	--jobs)
		[ "$#" -ge 2 ] || fail "--jobs requires a positive integer"
		JOBS=$2
		shift 2
		;;
	--verify-only)
		VERIFY_ONLY=1
		shift
		;;
	-h | --help)
		usage
		exit 0
		;;
	*) fail "unknown option: $1" ;;
	esac
done

case "$JOBS" in
'' | *[!0-9]*) fail "jobs must be a positive integer" ;;
esac
[ "$JOBS" -gt 0 ] || fail "jobs must be a positive integer"
[ "$(uname -s)" = Darwin ] || fail "the x86 build requires macOS"
case "$(uname -m)" in
arm64 | aarch64) ;;
*) fail "the iOS x86 build requires an arm64 host" ;;
esac
case "$PLATFORM" in
ios-simulator)
	SDK_NAME=iphonesimulator
	CMAKE_SYSROOT=iphonesimulator
	WITH_FEXCORE=0
	PRODUCT=ios-x86
	RECEIPT_NAME=ios-simulator-x86-arm64.tsv
	DEFAULT_PREFIX="$ROOT_DIR/.build/dependencies/ios-simulator-arm64/x86"
	;;
ios)
	SDK_NAME=iphoneos
	CMAKE_SYSROOT=iphoneos
	WITH_FEXCORE=1
	PRODUCT=ios-x86-device
	RECEIPT_NAME=ios-device-x86-arm64.tsv
	DEFAULT_PREFIX="$ROOT_DIR/.build/dependencies/ios-device-arm64/x86"
	;;
*) fail "platform must be ios or ios-simulator" ;;
esac
RECEIPT="$ROOT_DIR/dependencies/platforms/$RECEIPT_NAME"
if [ -z "$PREFIX" ]; then
	PREFIX=$DEFAULT_PREFIX
fi
[ -r "$RECEIPT" ] || fail "platform receipt is unavailable: $RECEIPT"

PREFIX_PARENT=$(dirname -- "$PREFIX")
# Verification writes nothing, not even the parent of an absent prefix, and a
# build creates that parent only once its inputs have verified.
if [ -e "$PREFIX" ] || [ -L "$PREFIX" ]; then
	PREFIX_PARENT=$(CDPATH= cd -- "$PREFIX_PARENT" && pwd -P)
	PREFIX="$PREFIX_PARENT/$(basename -- "$PREFIX")"
elif [ "$VERIFY_ONLY" -eq 1 ]; then
	fail "prefix to verify does not exist: $PREFIX"
fi

verify_prefix() {
	cmake -DPREFIX="$1" -DSOURCE_ROOT="$ROOT_DIR" \
		-DPLATFORM="$PLATFORM" -P "$VERIFY_SCRIPT"
}

if [ "$VERIFY_ONLY" -eq 1 ]; then
	verify_prefix "$PREFIX"
	printf '%s\n' "verified iOS x86 dependency prefix: $PREFIX"
	exit 0
fi

if [ -e "$PREFIX" ] || [ -L "$PREFIX" ]; then
	verify_prefix "$PREFIX" ||
		fail "existing prefix is invalid and was left untouched: $PREFIX"
	printf '%s\n' "reusing verified iOS x86 dependency prefix: $PREFIX"
	exit 0
fi

"$ROOT_DIR/dependencies/prepare.sh" --product "$PRODUCT" \
	--root "$SOURCE_ROOT" --verify

. "$ROOT_DIR/dependencies/build-common.sh"

find_tool CMAKE cmake
find_tool NINJA ninja
find_tool XCRUN xcrun
find_tool PYTHON python3

SDK_ROOT=$($XCRUN --sdk "$SDK_NAME" --show-sdk-path)
[ -d "$SDK_ROOT" ] || fail "xcrun returned an invalid $PLATFORM SDK"
# The compiler is the SDK's own, found through xcrun, and the build runs in a
# private environment: nothing of the caller's CC, CXX, flags or search paths
# reaches the archives that the prefix then records as built for iOS.
CC=$($XCRUN --sdk "$SDK_NAME" --find clang)
CXX=$($XCRUN --sdk "$SDK_NAME" --find clang++)
AR=$($XCRUN --sdk "$SDK_NAME" --find ar)
RANLIB=$($XCRUN --sdk "$SDK_NAME" --find ranlib)

private_env() {
	env \
		CC="$CC" CXX="$CXX" \
		CPPFLAGS= CFLAGS= CXXFLAGS= LDFLAGS= \
		CMAKE_PREFIX_PATH= \
		CMAKE_INCLUDE_PATH= \
		CMAKE_LIBRARY_PATH= \
		CMAKE_FRAMEWORK_PATH= \
		CMAKE_APPBUNDLE_PATH= \
		CMAKE_TOOLCHAIN_FILE= \
		CMAKE_GENERATOR= CMAKE_BUILD_TYPE= CMAKE_OSX_ARCHITECTURES= \
		CPATH= C_INCLUDE_PATH= CPLUS_INCLUDE_PATH= OBJC_INCLUDE_PATH= \
		LIBRARY_PATH= \
		SDKROOT="$SDK_ROOT" \
		IPHONEOS_DEPLOYMENT_TARGET="$DEPLOYMENT_TARGET" \
		MACOSX_DEPLOYMENT_TARGET= \
		"$@"
}

mkdir -p -- "$WORK_ROOT" "$PREFIX_PARENT"
WORK_ROOT=$(CDPATH= cd -- "$WORK_ROOT" && pwd -P)
PREFIX_PARENT=$(CDPATH= cd -- "$PREFIX_PARENT" && pwd -P)
PREFIX="$PREFIX_PARENT/$(basename -- "$PREFIX")"
TEMP_ROOT=$(mktemp -d "$WORK_ROOT/source-build.XXXXXX")
STAGE=$(mktemp -d "$PREFIX_PARENT/.ios-x86-prefix.XXXXXX")
cleanup() {
	if [ -n "${TEMP_ROOT:-}" ] && [ -d "$TEMP_ROOT" ]; then
		rm -rf -- "$TEMP_ROOT"
	fi
	if [ -n "${STAGE:-}" ] && [ -d "$STAGE" ]; then
		rm -rf -- "$STAGE"
	fi
}
trap cleanup EXIT HUP INT TERM

BUILDS="$TEMP_ROOT/builds"
FEX_SOURCE="$TEMP_ROOT/fex"
LICENSES="$STAGE/share/uml-dependencies/licenses"
mkdir -p -- "$BUILDS" "$FEX_SOURCE" "$LICENSES/fex"
# The tree the patched FEX series records is the one verification accepted; it
# is staged from that committed tree, not from the working directory.
FEX_TREE=$(awk -F '\t' '$1 == "tree" { print $2 }' \
	"$ROOT_DIR/dependencies/patches/fex/series.tsv")
[ -n "$FEX_TREE" ] || fail "the FEX series records no tree"
stage_source_tree "$SOURCE_ROOT/fex" "$FEX_SOURCE" "$FEX_TREE"

# cmake_setup SOURCE BUILD INSTALL-PREFIX [ARGUMENT...]: configure a CMake
# project for the platform's iOS SDK. The compile checks build static
# libraries, since a program cannot be linked or run here.
cmake_setup() {
	setup_source=$1
	setup_build=$2
	setup_prefix=$3
	shift 3
	private_env "$CMAKE" -S "$setup_source" -B "$setup_build" \
		-G Ninja \
		-DCMAKE_MAKE_PROGRAM="$NINJA" \
		-DCMAKE_C_COMPILER="$CC" \
		-DCMAKE_CXX_COMPILER="$CXX" \
		-DCMAKE_AR="$AR" \
		-DCMAKE_RANLIB="$RANLIB" \
		-DCMAKE_BUILD_TYPE=Release \
		-DCMAKE_INSTALL_PREFIX="$setup_prefix" \
		-DCMAKE_INSTALL_LIBDIR=lib \
		-DCMAKE_SYSTEM_NAME=iOS \
		-DCMAKE_SYSTEM_PROCESSOR=arm64 \
		-DCMAKE_OSX_SYSROOT="$CMAKE_SYSROOT" \
		-DCMAKE_OSX_ARCHITECTURES=arm64 \
		-DCMAKE_OSX_DEPLOYMENT_TARGET="$DEPLOYMENT_TARGET" \
		-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
		-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF \
		-DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF \
		-DCMAKE_IGNORE_PREFIX_PATH='/opt/homebrew;/usr/local;/opt/local' \
		"$@"
}

printf '%s\n' "building Berkeley SoftFloat 3e and 128-bit Cephes for $PLATFORM"
cmake_setup "$ROOT_DIR/dependencies/softfloat" "$BUILDS/softfloat" "$STAGE" \
	-DUML_FEX_SOURCE_DIR="$FEX_SOURCE"
private_env "$CMAKE" --build "$BUILDS/softfloat" --parallel "$JOBS"
private_env "$CMAKE" --install "$BUILDS/softfloat"

cp "$FEX_SOURCE/LICENSE" "$LICENSES/fex/"
cp "$FEX_SOURCE/External/cephes/LICENSE" "$LICENSES/fex/cephes-LICENSE"

if [ "$WITH_FEXCORE" -eq 1 ]; then
	# FEXCore holds the emitter, whose source requires the VIXL licence to
	# travel with a binary.
	stage_vixl_notice "$FEX_SOURCE" "$LICENSES/fex/vixl-LICENSE"
	# FEX builds fmt, xxHash and unordered_dense as its own submodules. Each
	# unpatched source is staged from the tree of the commit its manifest row
	# pins, which verification checked out.
	for submodule in fmt:fmt xxhash:xxhash \
		unordered-dense:unordered_dense; do
		source_name=${submodule%%:*}
		source_commit=$(awk -F '\t' -v name="$source_name" \
			'$1 == name { print $5 }' "$ROOT_DIR/dependencies/manifest.tsv")
		[ -n "$source_commit" ] || fail "the manifest pins no $source_name"
		source_tree=$(git --no-replace-objects -C "$SOURCE_ROOT/$source_name" \
			rev-parse "$source_commit^{tree}") ||
			fail "cannot read the pinned tree of $source_name"
		mkdir -p -- "$FEX_SOURCE/External/${submodule#*:}"
		stage_source_tree "$SOURCE_ROOT/$source_name" \
			"$FEX_SOURCE/External/${submodule#*:}" "$source_tree"
		mkdir -p -- "$LICENSES/$source_name"
		cp "$FEX_SOURCE/External/${submodule#*:}/LICENSE" \
			"$LICENSES/$source_name/"
	done

	printf '%s\n' "building FEXCore FEX-2611.1 with fmt, xxHash and unordered_dense for $PLATFORM"
	# Only FEXCore and those libraries are built: the shared library,
	# frontends and install rules stay out of the prefix. FEXCore takes the
	# default directories of its thunks from CMAKE_INSTALL_PREFIX, which
	# nothing installs here, so it is the neutral prefix. FEXCore calls the
	# prefix's SoftFloat, which has no preserve_all ABI. The recipe is the
	# macOS prefix's (dependencies/build.sh) for the iOS SDK.
	FEX_COMMIT=$(awk -F '\t' '$1 == "fex" { print $5 }' \
		"$ROOT_DIR/dependencies/manifest.tsv")
	cmake_setup "$FEX_SOURCE" "$BUILDS/fex" "$NO_HOST_PREFIX" \
		-DFEXCORE_EMBEDDED=ON \
		-DOVERRIDE_VERSION=FEX-2611.1 \
		-DOVERRIDE_HASH="$FEX_COMMIT" \
		-DPython_EXECUTABLE="$PYTHON" \
		-DTUNE_CPU=none -DTUNE_ARCH=generic \
		-DHAS_CLANG_PRESERVE_ALL=OFF \
		-DENABLE_LTO=OFF -DENABLE_CCACHE=OFF \
		-DENABLE_FEX_ALLOCATOR=OFF -DENABLE_JEMALLOC_GLIBC_ALLOC=OFF \
		-DENABLE_OFFLINE_TELEMETRY=OFF -DENABLE_GDB_SYMBOLS=OFF \
		-DBUILD_TESTING=OFF -DBUILD_FEXCONFIG=OFF -DBUILD_THUNKS=OFF \
		-DCMAKE_DISABLE_FIND_PACKAGE_fmt=ON \
		-DCMAKE_DISABLE_FIND_PACKAGE_xxhash=ON \
		-DCMAKE_DISABLE_FIND_PACKAGE_unordered_dense=ON
	private_env "$CMAKE" --build "$BUILDS/fex" --parallel "$JOBS" \
		--target FEXCore FEXCore_Base JemallocDummy fmt xxhash
	for archive in FEXCore/Source/libFEXCore.a \
		FEXCore/Source/libFEXCore_Base.a \
		FEXCore/Source/libJemallocDummy.a External/fmt/libfmt.a \
		External/xxhash/cmake_unofficial/libxxhash.a; do
		cp "$BUILDS/fex/$archive" "$STAGE/lib/"
	done
	# The public headers are FEX's own install set, the generated IR and
	# configuration tables included, and the headers they include.
	mkdir -p -- "$STAGE/include/FEXCore" "$STAGE/include/fmt" \
		"$STAGE/include/ankerl"
	cp -R "$FEX_SOURCE/FEXCore/include/FEXCore/." "$STAGE/include/FEXCore/"
	cp -R "$BUILDS/fex/include/FEXCore/." "$STAGE/include/FEXCore/"
	cp -R "$FEX_SOURCE/External/fmt/include/fmt/." "$STAGE/include/fmt/"
	cp -R "$FEX_SOURCE/External/unordered_dense/include/ankerl/." \
		"$STAGE/include/ankerl/"
	cp "$FEX_SOURCE/External/xxhash/xxhash.h" "$STAGE/include/"
fi

cp "$ROOT_DIR/dependencies/manifest.tsv" \
	"$STAGE/share/uml-dependencies/manifest.tsv"
cp "$RECEIPT" \
	"$STAGE/share/uml-dependencies/$RECEIPT_NAME"
printf 'source\ttree\nfex\t%s\n' "$FEX_TREE" \
	>"$STAGE/share/uml-dependencies/source-trees.tsv"
publish_verified "$STAGE" "$PREFIX" verify_prefix \
	"iOS x86 dependency prefix"
