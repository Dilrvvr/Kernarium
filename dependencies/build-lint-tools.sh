#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Build and verify an offline private prefix of pinned arm64 macOS
# formatting and linting tools from tracked archive and payload digests.
set -eu

ROOT_DIR=$(CDPATH= cd -- "$(/usr/bin/dirname -- "$0")/.." && pwd)
CACHE_ROOT=${UML_DEPENDENCY_CACHE:-"$ROOT_DIR/.build/dependency-cache"}
PREFIX=${UML_LINT_TOOLS_PREFIX:-"$ROOT_DIR/.build/dependencies/lint-tools-arm64"}
WORK_ROOT=${UML_LINT_TOOLS_BUILD_ROOT:-"$ROOT_DIR/.build/work/lint-tools"}
LINT_MANIFEST="$ROOT_DIR/dependencies/lint-tools/archives.tsv"
LLVM_MANIFEST="$ROOT_DIR/dependencies/llvm/archives.tsv"
TOOLS='clang-format ruff gersemi shfmt shellcheck swiftlint rumdl'
JOBS=8
DEPLOYMENT_TARGET=27.0
VERIFY_ONLY=0
CLANG_FORMAT=
LIPO=

fail() {
	printf '%s\n' "dependencies/build-lint-tools.sh: $*" >&2
	exit 1
}

usage() {
	/bin/cat <<'EOF'
Usage: dependencies/build-lint-tools.sh [options]

Options:
  --cache PATH         Archive cache (default: .build/dependency-cache)
  --prefix PATH        Output prefix (default: ${UML_LINT_TOOLS_PREFIX:-.build/dependencies/lint-tools-arm64})
  --work-root PATH     Temporary LLVM build parent (default: .build/work/lint-tools)
  --clang-format PATH  Use an enrolled clang-format build instead of compiling
  --jobs N             Parallel LLVM build jobs (default: 8)
  --verify-only        Verify an existing prefix without modifying anything
  -h, --help           Show this help

See dependencies/README.md for archive preparation and clang-format enrollment.
EOF
}

while [ "$#" -gt 0 ]; do
	case "$1" in
	--cache)
		[ "$#" -ge 2 ] || fail "--cache requires a path"
		CACHE_ROOT=$2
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
	--clang-format)
		[ "$#" -ge 2 ] && [ -n "$2" ] || fail "--clang-format requires a path"
		CLANG_FORMAT=$2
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
[ "$(/usr/bin/uname -s)" = Darwin ] || fail "lint-tools requires macOS"
case "$(/usr/bin/uname -m)" in
arm64 | aarch64) ;;
*) fail "lint-tools requires an arm64 host" ;;
esac

regular_member() {
	[ ! -L "$1" ] && [ -f "$1" ] &&
		[ "$(/usr/bin/stat -f %l -- "$1")" = 1 ] ||
		fail "missing, linked, or invalid file: $1"
}

sha256_file() {
	# Read stdin so the digest parser never has to interpret the pathname.
	sum=$(/usr/bin/env -i PATH=/usr/bin:/bin /usr/bin/shasum -a 256 <"$1") ||
		fail "could not hash $1"
	printf '%s\n' "${sum%% *}"
}

tool_pin() {
	tool=$1
	manifest=$LINT_MANIFEST
	lead="$tool-"
	case "$tool" in
	clang-format)
		manifest=$LLVM_MANIFEST
		lead=llvm-project-
		suffix=.src.tar.xz
		;;
	ruff) suffix=-aarch64-apple-darwin.tar.gz ;;
	gersemi) suffix=-macos-arm ;;
	shfmt) suffix=-darwin-arm64 ;;
	shellcheck) suffix=.darwin.aarch64.tar.xz ;;
	swiftlint) suffix=-macos.zip ;;
	rumdl) suffix=-aarch64-apple-darwin.tar.gz ;;
	esac
	row=$(/usr/bin/awk -F '\t' -v lead="$lead" -v suffix="$suffix" '
		index($1, lead) == 1 && length($1) > length(lead) + length(suffix) &&
		substr($1, length($1) - length(suffix) + 1) == suffix {
			name = $1; digest = $3; count++
		}
		END {
			if (count != 1 || name !~ /^[A-Za-z0-9._-]+$/ ||
			    length(digest) != 64 || digest !~ /^[0-9a-f]+$/) exit 1
			print name "\t" digest
		}
	' "$manifest") || fail "missing or invalid archive pin for $tool"
	archive_name=${row%%	*}
	archive_sha=${row#*	}
	version=${archive_name#"$lead"}
	version=${version%"$suffix"}
	case "$tool" in
	clang-format) version_line="clang-format version $version" ;;
	ruff) version_line="ruff $version" ;;
	gersemi) version_line="gersemi $version (frozen)" ;;
	shfmt | swiftlint) version_line=$version ;;
	shellcheck) version_line="version: ${version#v}" ;;
	rumdl) version_line="rumdl ${version#v}" ;;
	esac
	case "$tool" in
	gersemi | shfmt) payload_sha=$archive_sha ;;
	*)
		payload_sha=$(/usr/bin/awk -v digest="$archive_sha" '
			$1 == "#" && $2 == "payload-sha256" && $3 == digest {
				if (NF != 4 || length($4) != 64 || $4 !~ /^[0-9a-f]+$/) bad = 1
				found++; pin = $4
			}
			END {
				if (bad || found > 1) exit 1
				if (found) print pin
			}
		' "$LINT_MANIFEST") || fail "invalid payload pin for $tool"
		;;
	esac
}

verify_payload() {
	payload=$1
	regular_member "$payload"
	[ -x "$payload" ] || fail "tool is not executable: $payload"
	[ -n "$payload_sha" ] || fail "missing tracked payload pin for $tool"
	[ "$(sha256_file "$payload")" = "$payload_sha" ] ||
		fail "SHA-256 mismatch against tracked payload pin for $tool"
	if [ -z "${LIPO:-}" ]; then
		LIPO=$(/usr/bin/xcrun --find lipo) || fail "xcrun could not find lipo"
	fi
	archs=$("$LIPO" -archs "$payload") || fail "cannot inspect architecture for $tool"
	case " $archs " in
	*" arm64 "*) ;;
	*) fail "tool does not include arm64 architecture: $tool" ;;
	esac
}

check_inventory() {
	directory=$1
	[ ! -L "$directory" ] && [ -d "$directory" ] ||
		fail "missing, linked, or invalid directory: $directory"

	# A glob cannot distinguish an empty directory from one it cannot read.
	case "$directory" in
	/*) ;;
	*) directory="./$directory" ;;
	esac
	allowed=$2
	set -- "$directory" -mindepth 1 -maxdepth 1
	for allowed_name in $allowed; do
		set -- "$@" ! -name "$allowed_name"
	done
	unexpected=$(/usr/bin/find -P "$@" -print -quit) ||
		fail "could not enumerate prefix directory: $directory"
	[ -z "$unexpected" ] || fail "unexpected prefix member: $unexpected"
}

receipt_text() {
	lint_digest=$(sha256_file "$LINT_MANIFEST") || return 1
	llvm_digest=$(sha256_file "$LLVM_MANIFEST") || return 1
	printf 'LINT_TOOLS_RECEIPT_SCHEMA=1\n'
	printf 'LINT_TOOLS_MANIFEST_SHA256=%s\n' "$lint_digest"
	printf 'LLVM_MANIFEST_SHA256=%s\n' "$llvm_digest"
	for name in $TOOLS; do
		tool_pin "$name"
		[ -n "$payload_sha" ] || fail "missing tracked payload pin for $tool"
		key=$(printf '%s' "$tool" | /usr/bin/tr 'a-z-' 'A-Z_')
		printf 'TOOL_%s_SHA256=%s\n' "$key" "$payload_sha"
		printf "TOOL_%s_VERSION='%s'\n" "$key" "$version_line"
	done
}

verify_prefix() (
	PATH=/usr/bin:/bin:/usr/sbin:/sbin
	export PATH
	check_inventory "$1" 'bin receipt.env'
	check_inventory "$1/bin" "$TOOLS"
	regular_member "$1/receipt.env"
	for name in $TOOLS; do
		tool_pin "$name"
		verify_payload "$1/bin/$name"
	done
	expected_receipt=$(receipt_text) || fail "could not recreate the expected receipt"
	printf '%s\n' "$expected_receipt" | /usr/bin/cmp -s "$1/receipt.env" - ||
		fail "receipt differs from tracked lint-tools identities: $1/receipt.env"
)

regular_member "$LINT_MANIFEST"
regular_member "$LLVM_MANIFEST"
while [ "${PREFIX%/}" != "$PREFIX" ]; do PREFIX=${PREFIX%/}; done
case "$PREFIX" in
'' | . | .. | */. | */..) fail "prefix must name a directory directly" ;;
esac

if [ "$VERIFY_ONLY" -eq 1 ]; then
	verify_prefix "$PREFIX"
	printf '%s\n' "verified lint tools prefix: $PREFIX"
	exit 0
fi

[ ! -e "$PREFIX" ] && [ ! -L "$PREFIX" ] ||
	fail "the output prefix already exists: $PREFIX"

. "$ROOT_DIR/dependencies/build-common.sh"

find_tool CMAKE cmake
find_tool NINJA ninja
find_tool PYTHON python3

for manifest in "$LINT_MANIFEST" "$LLVM_MANIFEST"; do
	"$ROOT_DIR/dependencies/prepare.sh" --validate-manifest-only \
		--archive-manifest "$manifest" >/dev/null
done

[ -d "$CACHE_ROOT/archives" ] ||
	fail "archive cache is absent: $CACHE_ROOT/archives; see dependencies/README.md"

TEMP_ROOT=
STAGE=
cleanup() {
	if [ -n "$TEMP_ROOT" ]; then
		"$CMAKE" -E rm -rf "$TEMP_ROOT" ||
			printf '%s\n' "could not clean build directory: $TEMP_ROOT" >&2
	fi
	if [ -n "$STAGE" ]; then
		"$CMAKE" -E rm -rf "$STAGE" ||
			printf '%s\n' "could not clean prefix stage: $STAGE" >&2
	fi
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

PREFIX_PARENT=$(dirname -- "$PREFIX")
mkdir -p -- "$WORK_ROOT" "$PREFIX_PARENT"
WORK_ROOT=$(CDPATH= cd -- "$WORK_ROOT" && pwd -P)
PREFIX_PARENT=$(CDPATH= cd -- "$PREFIX_PARENT" && pwd -P)
PREFIX="$PREFIX_PARENT/$(basename -- "$PREFIX")"
TEMP_ROOT=$(mktemp -d "$WORK_ROOT/source-build.XXXXXX")
STAGE=$(mktemp -d "$PREFIX_PARENT/.lint-tools.XXXXXX")
LOG_DIR=$(mktemp -d "$WORK_ROOT/logs.XXXXXX")
mkdir -p -- "$STAGE/bin" "$TEMP_ROOT/archives" "$TEMP_ROOT/home" "$TEMP_ROOT/tmp"

stage_archive() {
	tool_pin "$1"
	cache_archive="$CACHE_ROOT/archives/$archive_sha-$archive_name"
	staged_archive="$TEMP_ROOT/archives/$archive_name"
	regular_member "$cache_archive"
	# Verify the private copy, since cache repair can replace the source.
	/bin/cp -P -- "$cache_archive" "$staged_archive"
	regular_member "$staged_archive"
	[ "$(sha256_file "$staged_archive")" = "$archive_sha" ] ||
		fail "archive SHA-256 mismatch for $archive_name; see dependencies/README.md"
}

for name in $TOOLS; do
	if [ "$name" != clang-format ] || [ -z "$CLANG_FORMAT" ]; then
		stage_archive "$name"
	fi
done

llvm_cmake() {
	llvm_log="$LOG_DIR/llvm-$LLVM_STEP.log"
	if ! /usr/bin/env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin \
		HOME="$TEMP_ROOT/home" TMPDIR="$TEMP_ROOT/tmp" \
		"$CMAKE" "$@" >"$llvm_log" 2>&1; then
		tail -n 40 "$llvm_log" >&2
		fail "LLVM $LLVM_STEP failed; the full log is $llvm_log"
	fi
}

tool_pin clang-format
if [ -z "$CLANG_FORMAT" ]; then
	LLVM_SOURCE="$TEMP_ROOT/llvm-source"
	LLVM_BUILD="$TEMP_ROOT/llvm-build"
	mkdir -p -- "$LLVM_SOURCE"
	TOP=${archive_name%.tar.xz}
	/usr/bin/tar -xJf "$TEMP_ROOT/archives/$archive_name" -C "$LLVM_SOURCE" \
		--strip-components=1 "$TOP/llvm" "$TOP/cmake" "$TOP/third-party" "$TOP/clang"

	NATIVE_SDK=$(/usr/bin/xcrun --sdk macosx --show-sdk-path)
	[ -d "$NATIVE_SDK" ] || fail "xcrun returned an invalid macOS SDK"
	CC=$(/usr/bin/xcrun --sdk macosx --find clang)
	CXX=$(/usr/bin/xcrun --sdk macosx --find clang++)
	LLVM_PYTHON=$(/usr/bin/xcrun --sdk macosx --find python3)
	[ -x "$LLVM_PYTHON" ] || fail "xcrun returned an invalid macOS Python interpreter"

	LLVM_STEP=configure
	llvm_cmake -S "$LLVM_SOURCE/llvm" -B "$LLVM_BUILD" \
		-G Ninja -DCMAKE_BUILD_TYPE=Release \
		-DCMAKE_MAKE_PROGRAM="$NINJA" -DCMAKE_ASM_COMPILER="$CC" \
		-DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" \
		-DPython3_EXECUTABLE="$LLVM_PYTHON" \
		-DCMAKE_FIND_ROOT_PATH="$NATIVE_SDK" \
		-DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
		-DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY \
		-DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY \
		-DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY \
		-DCMAKE_FIND_USE_CMAKE_SYSTEM_PATH=OFF \
		"-DCMAKE_PROGRAM_PATH=/usr/bin;/bin;/usr/sbin;/sbin" \
		-DCMAKE_FIND_USE_SYSTEM_ENVIRONMENT_PATH=OFF \
		-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF \
		-DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF \
		-DCMAKE_DISABLE_FIND_PACKAGE_PkgConfig=TRUE \
		-DCMAKE_DISABLE_FIND_PACKAGE_LibXml2=TRUE \
		-DCMAKE_OSX_ARCHITECTURES=arm64 \
		-DCMAKE_OSX_DEPLOYMENT_TARGET="$DEPLOYMENT_TARGET" \
		-DCMAKE_OSX_SYSROOT="$NATIVE_SDK" \
		-DLLVM_TARGETS_TO_BUILD= \
		-DLLVM_ENABLE_PROJECTS=clang -DLLVM_ENABLE_RUNTIMES= \
		-DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF \
		-DLLVM_ENABLE_LIBEDIT=OFF -DLLVM_ENABLE_LIBPFM=OFF -DLLVM_ENABLE_FFI=OFF \
		-DLLVM_ENABLE_CURL=OFF -DLLVM_ENABLE_HTTPLIB=OFF \
		-DLLVM_ENABLE_BINDINGS=OFF -DLLVM_ENABLE_OCAMLDOC=OFF \
		-DLLVM_ENABLE_Z3_SOLVER=OFF \
		-DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF \
		-DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_DOCS=OFF \
		-DBUILD_SHARED_LIBS=OFF

	# Preserve discovery results if configure or enrollment needs inspection.
	/bin/cp "$LLVM_BUILD/CMakeCache.txt" "$LOG_DIR/CMakeCache.txt"
	LLVM_STEP=build
	llvm_cmake --build "$LLVM_BUILD" -j "$JOBS" --target clang-format

	CLANG_FORMAT="$LLVM_BUILD/bin/clang-format"
	regular_member "$CLANG_FORMAT"
	built_sha=$(sha256_file "$CLANG_FORMAT")
	if [ "$built_sha" != "$payload_sha" ]; then
		/bin/cp "$CLANG_FORMAT" "$LOG_DIR/clang-format"
		printf '# payload-sha256 %s %s\n' "$archive_sha" "$built_sha" >&2
		fail "clang-format build needs enrollment; candidate: $LOG_DIR/clang-format"
	fi
fi
regular_member "$CLANG_FORMAT"
/bin/cp -P -- "$CLANG_FORMAT" "$STAGE/bin/clang-format"
verify_payload "$STAGE/bin/clang-format"

extract_member() {
	"$PYTHON" -I -B - "$@" <<'PY'
from pathlib import PurePosixPath
import shutil
import stat
import sys
import tarfile
import zipfile

source, expected, destination = sys.argv[1:]

def select(members, name):
    found = []
    for member in members:
        value = name(member)
        path = PurePosixPath(value)
        if path.is_absolute() or ".." in path.parts or "\\" in value:
            raise ValueError(f"unsafe archive member path: {value}")
        if path.name == PurePosixPath(expected).name:
            found.append(member)
    if len(found) != 1 or name(found[0]) != expected:
        raise ValueError(f"expected exactly one archive member {expected}")
    return found[0]

try:
    if source.endswith(".zip"):
        with zipfile.ZipFile(source) as archive:
            member = select(archive.infolist(), lambda item: item.filename)
            if not stat.S_ISREG(member.external_attr >> 16):
                raise ValueError(f"archive member is not a regular file: {expected}")
            with archive.open(member) as data, open(destination, "xb") as output:
                shutil.copyfileobj(data, output)
    else:
        with tarfile.open(source) as archive:
            member = select(archive, lambda item: item.name)
            if not member.isfile():
                raise ValueError(f"archive member is not a regular file: {expected}")
            with archive.extractfile(member) as data, open(destination, "xb") as output:
                shutil.copyfileobj(data, output)
except (OSError, ValueError, tarfile.TarError, zipfile.BadZipFile) as error:
    sys.exit(f"{source}: {error}")
PY
}

probe_version() (
	bin=$1
	case "$tool" in
	swiftlint) flag=version ;;
	*) flag=--version ;;
	esac
	cd /
	output=$(/usr/bin/env -i PATH=/usr/bin:/bin LC_ALL=C \
		HOME="$TEMP_ROOT/home" XDG_CONFIG_HOME="$TEMP_ROOT/home" \
		TMPDIR="$TEMP_ROOT/tmp" "$bin" "$flag" </dev/null) ||
		fail "version probe failed for $tool"
	printf '%s\n' "$output" | /usr/bin/grep -Fxq -- "$version_line" ||
		fail "version probe for $tool did not report the pinned line: $version_line"
)

for name in $TOOLS; do
	tool_pin "$name"
	archive="$TEMP_ROOT/archives/$archive_name"
	bin="$STAGE/bin/$name"
	case "$name" in
	clang-format) ;;
	gersemi | shfmt) /bin/cp "$archive" "$bin" ;;
	ruff) extract_member "$archive" ruff-aarch64-apple-darwin/ruff "$bin" ;;
	shellcheck) extract_member "$archive" "shellcheck-$version/shellcheck" "$bin" ;;
	swiftlint | rumdl) extract_member "$archive" "$name" "$bin" ;;
	esac
	/bin/chmod 0755 "$bin"
	verify_payload "$bin"
done

for name in $TOOLS; do
	tool_pin "$name"
	probe_version "$STAGE/bin/$name"
done
receipt_text >"$STAGE/receipt.env"
publish_verified "$STAGE" "$PREFIX" verify_prefix "lint tools prefix"
"$CMAKE" -E rm -rf "$LOG_DIR"
