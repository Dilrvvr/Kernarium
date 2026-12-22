#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Package the verified iOS framework slices used by the Kernarium and Andarium
# Xcode projects. All output is generated below .build by default.
#
# --sdk device (the default) and --sdk simulator select the slices; both may
# be named, and the XCFrameworks then carry both, so Xcode picks the slice for
# its destination. The device stack renders with Mesa Zink on KosmicKrisp,
# which requires Metal 4. The iOS Simulator exposes no Metal 4 device, so its
# GPU stack renders on the CPU, with Mesa's llvmpipe for GL and its lavapipe
# for Vulkan: KosmicKrisp.xcframework has a device slice alone and
# Lavapipe.xcframework a Simulator slice alone. Only the Simulator's slices
# may carry the software renderer; the device slices are checked for it. An
# iOS device build also runs on an Apple silicon Mac in Designed for iPad mode
# when no device is attached.
#
# --automation packages the automation Linux runtimes, which boot host
# payloads (Kernarium/README.md), in place of the release ones. The Linux
# runtime is checked: the release runtime must not read a payload, and the
# automation runtime must. --android-automation likewise packages the
# automation Android runtime, whose launch may turn ADB authorization off,
# and checks that the release Android runtime does not carry that setting.
# Every packaged runtime is checked for
# the Simulator's silent audio output setting: its Simulator slices carry it and
# no device slice does.
#
# --jit-measurement packages a phone measurement build (UML_JIT_MEASUREMENT=ON
# at configure): the JIT executor then carries its counters and their reporter,
# which every other package is checked not to hold.
#
# --runtimes android packages the Android runtime alone, for Andarium, whose
# builds need not build the Linux runtime (--automation, which packages it,
# conflicts with it). --runtimes x86_64 packages the x86-64 Linux runtime
# alone, KRuntime_X86_64_6_18_4K, with the graphics frameworks and nothing the
# arm64 runtimes carry (no HostBattery, HostVideoEncoder or AOT framework);
# --automation then names its automation build, which boots host payloads as
# the Linux one does, and --android-automation conflicts with it. Only that
# runtime carries the x86-64 gadget engine: every other framework is checked
# to carry none of it, and none but the device slice of that runtime carries
# FEXCore, which the x86-64 JIT embeds (the runtime's Simulator slice links
# FEX's numeric library alone). The output directory is shared: Kernarium needs
# the default full set, so package that again before building Kernarium.
#
# No packaged framework keeps the linker's debug map: it names the object files
# of the build host (N_OSO stabs, absolute paths of the checkout and the
# dependency trees) and would ship in the application. Each framework's dSYM,
# made from the unstripped binary, keeps the symbols, and `strip -S` keeps the
# binary's UUID that the two share.
#
# Every embedded framework carries a PrivacyInfo.xcprivacy
# (Kernarium/PrivacyManifests) in each slice, and the device slices are checked
# with scripts/check-privacy-manifests.py, which fails a binary that uses a
# required-reason API the manifest does not declare, and a framework
# Info.plist with an empty version or no MinimumOSVersion.
#
# UmlArm64Aot.xcframework carries the ahead-of-time code the Android runtime
# links (darwin/cpu/arm64/aot): a slice for each packaged SDK whose Android
# runtime links it and none for one whose runtime does not, so the framework
# is in the application exactly when its runtime needs it. Which runtime links
# it is the runtime tree's own configuration (UML_AOT_MODE, UML_AOT_ARTIFACT);
# the Linux runtime never does. An archive of Andarium's Release or AltStore
# configuration embeds it only while the accepted AOT descriptor allows it
# (scripts/check-embedded-artifacts.py --aot). Each of its slices is signed ad
# hoc after the strip, so a build that embeds without code signing carries a
# binary whose signature is intact.
#
# A package for the device (--sdk device) is built from the commit: the run
# resolves HEAD, clones it into a run folder of its own below .build and
# configures and builds the device runtimes there, so no build tree an earlier
# build left, and no edit made while packaging, reaches the package
# (scripts/package-from-commit.py). It refuses runtime inputs with uncommitted
# changes; --ignore-uncommitted packages the commit without them, into a
# package no application build takes.
# KERNARIUM_DEVICE_GPU_PREFIX names another GPU prefix than the preset's, and
# --configure-arg -DNAME=VALUE (repeatable) gives the device configure a value of
# the developer's own, such as a kernel bundle or a measurement input, which the
# record names and an archive refuses. A package for the Simulator takes the
# Simulator's build trees as they stand (configure and build them first).
#
# Every device framework also carries PackagedFrom.json: the identity of its
# executable, the commit and digests of what the build read
# (scripts/packaged_runtime.py, scripts/stamp-packaged-runtime.py). A device
# build of Andarium or Deckarium refuses frameworks built from other inputs than
# the ones it builds (scripts/check-packaged-runtime.py).
#
# KernariumTests also links HostBattery.xcframework: the Apple battery
# provider's archive, as the Android runtime links it, with its header. The
# application neither links nor embeds it, and the test bundle loads no second
# runtime to reach it. HostVideoEncoder.xcframework is the video encoder's
# archive, packaged the same way for the capability tests. Both have a slice
# for each packaged SDK, built with the runtime of that SDK.
set -eu

ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
OUTPUT=${KERNARIUM_XCFRAMEWORK_OUTPUT:-"$ROOT_DIR/.build/kernarium-xcframeworks"}

fail() {
	printf '%s\n' "Kernarium/scripts/package-ios-frameworks.sh: $*" >&2
	exit 1
}

AUTOMATION=0
ANDROID_AUTOMATION=0
JIT_MEASUREMENT=0
IGNORE_UNCOMMITTED=0
RUNTIMES=all
SDKS=
# Each --configure-arg on a line of its own, and the names they set.
CONFIGURE_ARGS=
CONFIGURE_NAMES=
find_tool() {
	variable=$1
	shift
	for candidate in "$@"; do
		tool_path=$(command -v "$candidate" 2>/dev/null || true)
		if [ -n "$tool_path" ]; then
			eval "$variable=\$tool_path"
			return
		fi
	done
	fail "required packaging tool is unavailable: $*"
}

USAGE="usage: package-ios-frameworks.sh [--sdk device|simulator]... [--automation] [--android-automation] [--jit-measurement] [--runtimes all|android|x86_64] [--ignore-uncommitted] [--configure-arg -DNAME=VALUE]..."
pending=
for argument in "$@"; do
	case "$pending" in
	--sdk)
		case "$argument" in
		device | simulator) ;;
		*) fail "--sdk takes device or simulator: $argument" ;;
		esac
		case " $SDKS " in
		*" $argument "*) fail "--sdk $argument is named twice" ;;
		esac
		SDKS="$SDKS $argument"
		pending=
		continue
		;;
	--runtimes)
		RUNTIMES=$argument
		pending=
		continue
		;;
	--configure-arg)
		case "$argument" in
		-D?*=*) ;;
		*) fail "--configure-arg takes -DNAME=VALUE: $argument" ;;
		esac
		configure_name=${argument#-D}
		configure_name=${configure_name%%=*}
		configure_name=${configure_name%%:*}
		case "$configure_name" in
		'' | *[!A-Za-z0-9_]*) fail "--configure-arg takes -DNAME=VALUE: $argument" ;;
		esac
		CONFIGURE_ARGS="$CONFIGURE_ARGS$argument
"
		CONFIGURE_NAMES="$CONFIGURE_NAMES $configure_name"
		pending=
		continue
		;;
	esac
	case "$argument" in
	--sdk | --runtimes | --configure-arg) pending=$argument ;;
	--automation) AUTOMATION=1 ;;
	--android-automation) ANDROID_AUTOMATION=1 ;;
	--jit-measurement) JIT_MEASUREMENT=1 ;;
	--ignore-uncommitted) IGNORE_UNCOMMITTED=1 ;;
	*) fail "$USAGE" ;;
	esac
done
[ -z "$pending" ] || fail "$USAGE"
case "$RUNTIMES" in
all) ;;
android)
	[ "$AUTOMATION" -eq 0 ] ||
		fail "--automation packages the Linux runtime; it conflicts with --runtimes android"
	;;
x86_64)
	[ "$ANDROID_AUTOMATION" -eq 0 ] ||
		fail "--android-automation packages the Android runtime; it conflicts with --runtimes x86_64"
	;;
*) fail "--runtimes takes all, android or x86_64: $RUNTIMES" ;;
esac

[ -n "$SDKS" ] || SDKS=device
has_sdk() {
	case " $SDKS " in
	*" $1 "*) return 0 ;;
	esac
	return 1
}
# The script of the clone runs inside the run folder that package-from-commit.py
# made; anywhere else, a device package starts it.
INNER=0
LIVE_ROOT=$ROOT_DIR
if [ -n "${KERNARIUM_PACKAGE_RUN:-}" ] && [ "$ROOT_DIR" = "$KERNARIUM_PACKAGE_RUN/source" ]; then
	INNER=1
	LIVE_ROOT=$KERNARIUM_PACKAGE_LIVE_ROOT
fi
if has_sdk device; then
	if [ "$INNER" -eq 0 ]; then
		ignore=
		[ "$IGNORE_UNCOMMITTED" -eq 0 ] || ignore=--ignore-uncommitted
		find_tool PYTHON python3
		# shellcheck disable=SC2086 # one word or none
		exec "$PYTHON" -B "$ROOT_DIR/scripts/package-from-commit.py" \
			--root "$ROOT_DIR" --runtimes "$RUNTIMES" $ignore -- "$@"
	fi
elif [ -n "$CONFIGURE_ARGS" ] || [ "$IGNORE_UNCOMMITTED" -eq 1 ]; then
	fail "--configure-arg and --ignore-uncommitted apply to a device package"
fi
# This run's own arguments, as the record in each framework gives them for the
# command that packages again.
PACKAGE_ARGUMENTS="--runtimes $RUNTIMES"
for sdk in $SDKS; do
	PACKAGE_ARGUMENTS="$PACKAGE_ARGUMENTS --sdk $sdk"
done
[ "$AUTOMATION" -eq 0 ] || PACKAGE_ARGUMENTS="$PACKAGE_ARGUMENTS --automation"
[ "$ANDROID_AUTOMATION" -eq 0 ] ||
	PACKAGE_ARGUMENTS="$PACKAGE_ARGUMENTS --android-automation"
[ "$JIT_MEASUREMENT" -eq 0 ] || PACKAGE_ARGUMENTS="$PACKAGE_ARGUMENTS --jit-measurement"

find_tool XCODEBUILD xcodebuild
find_tool CMAKE cmake
find_tool OTOOL otool
find_tool NM nm
find_tool STRIP strip
find_tool PYTHON python3
find_tool DSYMUTIL dsymutil
find_tool CODESIGN codesign

# The package replaces the folder at OUTPUT as a whole. package-output.py
# refuses a folder that holds anything this script did not write, and one that
# is or lies above the checkout, the run folder or the home folder.
check_output() {
	run_folder=$ROOT_DIR
	[ "$INNER" -eq 0 ] || run_folder=$KERNARIUM_PACKAGE_RUN
	"$PYTHON" -B "$ROOT_DIR/scripts/package-output.py" check \
		--keep "$LIVE_ROOT" --keep "$run_folder" "$OUTPUT"
}
OUTPUT=$(check_output) || exit 1

STAGE=
STAGE_MADE=
# The stage of this run, or what publishing moved to its name.
cleanup() {
	if [ -n "${STAGE:-}" ]; then
		"$PYTHON" -B "$ROOT_DIR/scripts/package-output.py" discard \
			--made "$STAGE_MADE" "$STAGE" ||
			printf '%s\n' "warning: could not remove $STAGE" >&2
	fi
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

RUNTIME_4K="KRuntime_6_18_4K"

# The x86-64 Linux runtime carries its own accepted x86_64 kernel artifact.
RUNTIME_X86_64_4K="KRuntime_X86_64_6_18_4K"

# The Android runtime carries an independently accepted Android kernel
# artifact. Rootfs release updates do not rename this framework and kernel-only
# updates do not invalidate an existing guest bundle.
RUNTIME_ANDROID_4K="KRuntime_Android_6_18_4K"

RUNTIME_TREE=kernarium-runtime-ios-device
[ "$AUTOMATION" -eq 0 ] || RUNTIME_TREE=kernarium-runtime-ios-device-automation
ANDROID_TREE=kernarium-runtime-ios-device-android-4k
[ "$ANDROID_AUTOMATION" -eq 0 ] ||
	ANDROID_TREE=kernarium-runtime-ios-device-android-4k-automation
DEVICE_RUNTIME_4K="$ROOT_DIR/.build/$RUNTIME_TREE/Kernarium/Runtime/$RUNTIME_4K.framework"
DEVICE_RUNTIME_ANDROID="$ROOT_DIR/.build/$ANDROID_TREE/Kernarium/Runtime/$RUNTIME_ANDROID_4K.framework"
# The Simulator's runtimes are the same presets for its SDK, and its GPU prefix
# is the software variant.
SIMULATOR_RUNTIME_TREE=kernarium-runtime-ios-simulator
[ "$AUTOMATION" -eq 0 ] ||
	SIMULATOR_RUNTIME_TREE=kernarium-runtime-ios-simulator-automation
SIMULATOR_ANDROID_TREE=kernarium-runtime-ios-simulator-android-4k
[ "$ANDROID_AUTOMATION" -eq 0 ] ||
	SIMULATOR_ANDROID_TREE=kernarium-runtime-ios-simulator-android-4k-automation
SIMULATOR_RUNTIME_4K="$LIVE_ROOT/.build/$SIMULATOR_RUNTIME_TREE/Kernarium/Runtime/$RUNTIME_4K.framework"
# The x86-64 runtime trees: --automation selects the automation build.
X86_64_TREE=kernarium-runtime-ios-device-x86_64-4k
SIMULATOR_X86_64_TREE=kernarium-runtime-ios-simulator-x86_64-4k
if [ "$AUTOMATION" -eq 1 ]; then
	X86_64_TREE=$X86_64_TREE-automation
	SIMULATOR_X86_64_TREE=$SIMULATOR_X86_64_TREE-automation
fi
if [ "$RUNTIMES" = x86_64 ] && [ "$JIT_MEASUREMENT" -eq 1 ]; then
	[ "$SDKS" = " device" ] || [ "$SDKS" = device ] ||
		fail "x86 translated-code measurements require a device-only package"
	[ "$AUTOMATION" -eq 1 ] || fail "x86 translated-code measurements require --automation"
	X86_64_TREE=kernarium-runtime-ios-device-x86_64-4k-measurement
fi
# The presets that make the device trees.
RUNTIME_PRESET=kernarium-ios-device
[ "$AUTOMATION" -eq 0 ] || RUNTIME_PRESET=$RUNTIME_PRESET-automation
ANDROID_PRESET=kernarium-ios-device-android
[ "$ANDROID_AUTOMATION" -eq 0 ] || ANDROID_PRESET=$ANDROID_PRESET-automation
X86_64_PRESET=kernarium-ios-device-x86_64
[ "$AUTOMATION" -eq 0 ] || X86_64_PRESET=$X86_64_PRESET-automation
[ "$X86_64_TREE" != kernarium-runtime-ios-device-x86_64-4k-measurement ] ||
	X86_64_PRESET=kernarium-ios-device-x86_64-measurement
DEVICE_RUNTIME_X86_64="$ROOT_DIR/.build/$X86_64_TREE/Kernarium/Runtime/$RUNTIME_X86_64_4K.framework"
SIMULATOR_RUNTIME_X86_64="$LIVE_ROOT/.build/$SIMULATOR_X86_64_TREE/Kernarium/Runtime/$RUNTIME_X86_64_4K.framework"
SIMULATOR_RUNTIME_ANDROID="$LIVE_ROOT/.build/$SIMULATOR_ANDROID_TREE/Kernarium/Runtime/$RUNTIME_ANDROID_4K.framework"
HOST_BATTERY="$ROOT_DIR/.build/$ANDROID_TREE/darwin/platform/libuml_host_battery.a"
HOST_BATTERY_HEADER="$ROOT_DIR/darwin/platform/host_battery.hpp"
ANDROID_RUNTIME_TREE="$ROOT_DIR/.build/$ANDROID_TREE"
HOST_VIDEO_ENCODER="$ANDROID_RUNTIME_TREE/darwin/platform/libuml_video_encoder.a"
HOST_VIDEO_ENCODER_HEADERS="$ROOT_DIR/darwin/platform/video_encoder.hpp $ROOT_DIR/darwin/platform/video_decoder.hpp"
SIMULATOR_HOST_BATTERY="$LIVE_ROOT/.build/$SIMULATOR_ANDROID_TREE/darwin/platform/libuml_host_battery.a"
SIMULATOR_ANDROID_RUNTIME_TREE="$LIVE_ROOT/.build/$SIMULATOR_ANDROID_TREE"
SIMULATOR_HOST_VIDEO_ENCODER="$SIMULATOR_ANDROID_RUNTIME_TREE/darwin/platform/libuml_video_encoder.a"
# The ahead-of-time framework of each Android runtime tree.
AOT_FRAMEWORK=UmlArm64Aot
DEVICE_AOT="$ANDROID_RUNTIME_TREE/lib/$AOT_FRAMEWORK.framework"
SIMULATOR_AOT="$SIMULATOR_ANDROID_RUNTIME_TREE/lib/$AOT_FRAMEWORK.framework"

# Mesa supplies the host GL provider as MesaEGL and MesaGallium. The device
# stack also has the Vulkan driver they render on, KosmicKrisp; the
# Simulator's Vulkan driver is Lavapipe, which renders on the CPU.
GL_FRAMEWORKS="MesaEGL MesaGallium"
GPU_FRAMEWORKS="$GL_FRAMEWORKS KosmicKrisp"
SIMULATOR_GPU_FRAMEWORKS="$GL_FRAMEWORKS Lavapipe"

# The GPU prefix of an SDK is the one its runtime trees were configured with
# (UML_APPLE_GPU_DEPENDENCY_PREFIX, which defaults to the checkout's own): the
# runtime links that prefix's libraries, and the frameworks packaged beside it
# must come from the same one. KERNARIUM_DEVICE_GPU_PREFIX and
# KERNARIUM_SIMULATOR_GPU_PREFIX may only repeat it, and trees configured with
# different prefixes fail, rather than package a mix of two builds. A tree's
# configuration says what its next link uses, not what a runtime linked: each
# packaged runtime must also carry the record its build made of the prefix it
# linked (Kernarium/Runtime/GpuPrefixRecord.cmake), and a runtime linked with
# another prefix, or with none recorded, fails.
tree_directory() {
	case "$1" in
	*ios-simulator*) printf '%s' "$LIVE_ROOT/.build/$1" ;;
	*) printf '%s' "$ROOT_DIR/.build/$1" ;;
	esac
}
gpu_canonical() {
	# shellcheck disable=SC1007 # Match the repository's CDPATH audit.
	(CDPATH= cd -- "$1" 2>/dev/null && pwd -P) || printf '%s\n' "${1%/}"
}
# gpu_prefix VARIABLE ENVIRONMENT_NAME DEFAULT TREE...
gpu_prefix() {
	gpu_variable=$1
	gpu_environment=$2
	gpu_default=$3
	shift 3
	gpu_configured=
	gpu_first=
	for gpu_tree in "$@"; do
		gpu_cache="$(tree_directory "$gpu_tree")/CMakeCache.txt"
		[ -f "$gpu_cache" ] || continue
		gpu_value=$(sed -n 's/^UML_APPLE_GPU_DEPENDENCY_PREFIX:[A-Z]*=//p' "$gpu_cache")
		[ -n "$gpu_value" ] || continue
		if [ -z "$gpu_configured" ]; then
			gpu_configured=$gpu_value
			gpu_first=$gpu_tree
		elif [ "$(gpu_canonical "$gpu_value")" != "$(gpu_canonical "$gpu_configured")" ]; then
			fail "$gpu_first was configured with the GPU prefix $gpu_configured but $gpu_tree with $gpu_value"
		fi
	done
	eval "gpu_requested=\${$gpu_environment:-}"
	if [ -z "$gpu_configured" ]; then
		gpu_configured=${gpu_requested:-$gpu_default}
	elif [ -n "$gpu_requested" ] &&
		[ "$(gpu_canonical "$gpu_requested")" != "$(gpu_canonical "$gpu_configured")" ]; then
		fail "$gpu_environment is $gpu_requested but $gpu_first was configured with the GPU prefix $gpu_configured (UML_APPLE_GPU_DEPENDENCY_PREFIX)"
	fi
	eval "$gpu_variable=\$gpu_configured"
}
# gpu_linked_with PREFIX TREE FRAMEWORK
gpu_linked_with() {
	gpu_record="$(tree_directory "$2")/Kernarium/Runtime/$3.framework.gpu-prefix"
	gpu_linked=
	[ ! -f "$gpu_record" ] || gpu_linked=$(sed -n 1p "$gpu_record")
	[ -n "$gpu_linked" ] ||
		fail "$3 in $2 has no record of the GPU prefix it was linked with; rebuild it: cmake --build .build/$2"
	[ "$(gpu_canonical "$gpu_linked")" = "$(gpu_canonical "$1")" ] ||
		fail "$3 in $2 was linked with the GPU prefix $gpu_linked, not $1; rebuild it: cmake --build .build/$2"
}
# The trees of an SDK that is not packaged are not read.
DEVICE_GPU_TREES=
SIMULATOR_GPU_TREES=
case "$RUNTIMES" in
all)
	has_sdk device && DEVICE_GPU_TREES="$RUNTIME_TREE $ANDROID_TREE"
	has_sdk simulator &&
		SIMULATOR_GPU_TREES="$SIMULATOR_RUNTIME_TREE $SIMULATOR_ANDROID_TREE"
	;;
android)
	has_sdk device && DEVICE_GPU_TREES=$ANDROID_TREE
	has_sdk simulator && SIMULATOR_GPU_TREES=$SIMULATOR_ANDROID_TREE
	;;
x86_64)
	has_sdk device && DEVICE_GPU_TREES=$X86_64_TREE
	has_sdk simulator && SIMULATOR_GPU_TREES=$SIMULATOR_X86_64_TREE
	;;
esac

# The device trees of this run and the preset of each, in the order they are
# configured.
DEVICE_BUILDS=
if [ "$INNER" -eq 1 ]; then
	case "$RUNTIMES" in
	all) DEVICE_BUILDS="$RUNTIME_PRESET:$RUNTIME_TREE $ANDROID_PRESET:$ANDROID_TREE" ;;
	android) DEVICE_BUILDS="$ANDROID_PRESET:$ANDROID_TREE" ;;
	x86_64) DEVICE_BUILDS="$X86_64_PRESET:$X86_64_TREE" ;;
	esac
fi
# configure_device PRESET: a fresh configuration in a folder this run makes.
configure_device() {
	configured_preset=$1
	set -- --preset "$configured_preset"
	[ -z "${KERNARIUM_DEVICE_GPU_PREFIX:-}" ] ||
		set -- "$@" "-DUML_APPLE_GPU_DEPENDENCY_PREFIX=$KERNARIUM_DEVICE_GPU_PREFIX"
	# The commit says whether its device runtime carries the ahead-of-time code;
	# a configuration that cannot take the accepted artifact then fails.
	case "$configured_preset" in
	*android*)
		if LC_ALL=C grep -q "^LINEAGE24_ACCEPTED_AOT_ARCHIVES='yes'" \
			"$ROOT_DIR/android/lineage-24/metadata/accepted-aot.env" 2>/dev/null; then
			set -- "$@" -DUML_AOT_MODE=ON
		fi
		;;
	esac
	# The arm64 JIT executor's measurement build; the x86-64 one is a preset.
	case "$JIT_MEASUREMENT:$RUNTIMES" in
	1:x86_64 | 0:*) ;;
	*) set -- "$@" -DUML_JIT_MEASUREMENT=ON ;;
	esac
	old_ifs=$IFS
	IFS='
'
	set -f
	# shellcheck disable=SC2086 # one argument per line
	for extra in $CONFIGURE_ARGS; do
		set -- "$@" "$extra"
	done
	set +f
	IFS=$old_ifs
	# shellcheck disable=SC1007 # Match the repository's CDPATH audit.
	(CDPATH= cd -- "$ROOT_DIR" && "$CMAKE" "$@") ||
		fail "could not configure the runtime of the commit: preset $configured_preset"
}
# build_device_trees: every device tree at once, each line naming its preset.
build_device_trees() {
	build_pids=
	for build in $DEVICE_BUILDS; do
		built_preset=${build%%:*}
		(
			built=0
			# shellcheck disable=SC1007 # Match the repository's CDPATH audit.
			(CDPATH= cd -- "$ROOT_DIR" && "$CMAKE" --build --preset "$built_preset") 2>&1 ||
				built=$?
			printf '%s\n' "$built" >"$KERNARIUM_PACKAGE_RUN/$built_preset.status"
		) | sed -l "s/^/[$built_preset] /" &
		build_pids="$build_pids $!"
	done
	for build_pid in $build_pids; do
		wait "$build_pid"
	done
	for build in $DEVICE_BUILDS; do
		built_preset=${build%%:*}
		[ "$(sed -n 1p "$KERNARIUM_PACKAGE_RUN/$built_preset.status" 2>/dev/null)" = 0 ] ||
			fail "could not build the runtime of the commit: preset $built_preset"
	done
}
for build in $DEVICE_BUILDS; do
	configure_device "${build%%:*}"
done
# shellcheck disable=SC2086 # tree names hold no whitespace
gpu_prefix DEVICE_GPU_PREFIX KERNARIUM_DEVICE_GPU_PREFIX \
	"$ROOT_DIR/.build/dependencies/apple-gpu-vulkan-experiment/ios-device-arm64" \
	$DEVICE_GPU_TREES
DEVICE_GPU="$DEVICE_GPU_PREFIX/Frameworks"
# shellcheck disable=SC2086
gpu_prefix SIMULATOR_GPU_PREFIX KERNARIUM_SIMULATOR_GPU_PREFIX \
	"$ROOT_DIR/.build/dependencies/apple-gpu-vulkan-experiment/ios-simulator-arm64" \
	$SIMULATOR_GPU_TREES
SIMULATOR_GPU="$SIMULATOR_GPU_PREFIX/Frameworks"

# Packaging is an independent trust boundary: revalidate the complete source,
# contract, provenance, binary-platform, and provider-negative policy before
# consuming a GPU prefix.
if has_sdk device; then
	"$ROOT_DIR/dependencies/build-apple-gpu.sh" --platform ios \
		--prefix "$DEVICE_GPU_PREFIX" --verify-only
fi
if has_sdk simulator; then
	"$ROOT_DIR/dependencies/build-apple-gpu.sh" --platform ios-simulator \
		--prefix "$SIMULATOR_GPU_PREFIX" --verify-only
fi
[ -z "$DEVICE_BUILDS" ] || build_device_trees

if has_sdk device; then
	if [ "$RUNTIMES" = x86_64 ]; then
		[ -d "$DEVICE_RUNTIME_X86_64" ] ||
			fail "missing framework slice: $DEVICE_RUNTIME_X86_64"
		gpu_linked_with "$DEVICE_GPU_PREFIX" "$X86_64_TREE" "$RUNTIME_X86_64_4K"
	else
		[ -d "$DEVICE_RUNTIME_ANDROID" ] ||
			fail "missing framework slice: $DEVICE_RUNTIME_ANDROID"
		[ "$RUNTIMES" = android ] || [ -d "$DEVICE_RUNTIME_4K" ] ||
			fail "missing framework slice: $DEVICE_RUNTIME_4K"
		gpu_linked_with "$DEVICE_GPU_PREFIX" "$ANDROID_TREE" "$RUNTIME_ANDROID_4K"
		[ "$RUNTIMES" = android ] ||
			gpu_linked_with "$DEVICE_GPU_PREFIX" "$RUNTIME_TREE" "$RUNTIME_4K"
		[ -f "$HOST_BATTERY" ] || fail "missing host battery archive: $HOST_BATTERY"
		# The encoder archive is a static library of the runtime tree; it is
		# built here when the runtime itself has not linked it yet.
		"$CMAKE" --build "$ANDROID_RUNTIME_TREE" --target uml_video_encoder ||
			fail "could not build the host video encoder archive"
		[ -f "$HOST_VIDEO_ENCODER" ] || fail "missing host video encoder archive: $HOST_VIDEO_ENCODER"
	fi
	for framework in $GPU_FRAMEWORKS; do
		[ -d "$DEVICE_GPU/$framework.framework" ] ||
			fail "missing framework slice: $DEVICE_GPU/$framework.framework"
	done
fi
if has_sdk simulator; then
	if [ "$RUNTIMES" = x86_64 ]; then
		[ -d "$SIMULATOR_RUNTIME_X86_64" ] ||
			fail "missing framework slice: $SIMULATOR_RUNTIME_X86_64"
		gpu_linked_with "$SIMULATOR_GPU_PREFIX" "$SIMULATOR_X86_64_TREE" "$RUNTIME_X86_64_4K"
	else
		[ -d "$SIMULATOR_RUNTIME_ANDROID" ] ||
			fail "missing framework slice: $SIMULATOR_RUNTIME_ANDROID"
		[ "$RUNTIMES" = android ] || [ -d "$SIMULATOR_RUNTIME_4K" ] ||
			fail "missing framework slice: $SIMULATOR_RUNTIME_4K"
		gpu_linked_with "$SIMULATOR_GPU_PREFIX" "$SIMULATOR_ANDROID_TREE" "$RUNTIME_ANDROID_4K"
		[ "$RUNTIMES" = android ] ||
			gpu_linked_with "$SIMULATOR_GPU_PREFIX" "$SIMULATOR_RUNTIME_TREE" "$RUNTIME_4K"
	fi
	for framework in $SIMULATOR_GPU_FRAMEWORKS; do
		[ -d "$SIMULATOR_GPU/$framework.framework" ] ||
			fail "missing framework slice: $SIMULATOR_GPU/$framework.framework"
	done
	if [ "$RUNTIMES" != x86_64 ]; then
		[ -f "$SIMULATOR_HOST_BATTERY" ] ||
			fail "missing host battery archive: $SIMULATOR_HOST_BATTERY"
		"$CMAKE" --build "$SIMULATOR_ANDROID_RUNTIME_TREE" --target uml_video_encoder ||
			fail "could not build the host video encoder archive"
		[ -f "$SIMULATOR_HOST_VIDEO_ENCODER" ] ||
			fail "missing host video encoder archive: $SIMULATOR_HOST_VIDEO_ENCODER"
	fi
fi

# Every runtime selected is compiled for the API version of the header: the
# application's loader refuses any other at launch, for the flavour that is
# selected. A tree that was not built again since the header moved is refused
# here, and named, rather than staged beside the others.
set --
if has_sdk device; then
	case "$RUNTIMES" in
	x86_64) set -- "$@" "$DEVICE_RUNTIME_X86_64" ;;
	android) set -- "$@" "$DEVICE_RUNTIME_ANDROID" ;;
	*) set -- "$@" "$DEVICE_RUNTIME_4K" "$DEVICE_RUNTIME_ANDROID" ;;
	esac
fi
if has_sdk simulator; then
	case "$RUNTIMES" in
	x86_64) set -- "$@" "$SIMULATOR_RUNTIME_X86_64" ;;
	android) set -- "$@" "$SIMULATOR_RUNTIME_ANDROID" ;;
	*) set -- "$@" "$SIMULATOR_RUNTIME_4K" "$SIMULATOR_RUNTIME_ANDROID" ;;
	esac
fi
"$PYTHON" -B "$ROOT_DIR/scripts/check-runtime-api-version.py" "$@" ||
	fail "a runtime is not compiled for the runtime API version of KernariumRuntime.h"
# Each runtime records the release of its kernel in its Info.plist, which the
# applications name (Kernarium/README.md). CMake writes the record when it
# configures and the kernel when it links, the encoder archive's build above
# among the things that only configure, so a runtime whose two differ is refused.
"$PYTHON" -B "$ROOT_DIR/scripts/check-runtime-kernel-release.py" "$@" ||
	fail "a runtime does not record the release of the kernel it embeds"

# links_aot BINARY: whether a runtime binary loads the ahead-of-time framework.
links_aot() {
	"$OTOOL" -L "$1" | LC_ALL=C grep -q "@rpath/$AOT_FRAMEWORK.framework/$AOT_FRAMEWORK"
}
AOT_DEVICE=0
AOT_SIMULATOR=0
if has_sdk device; then
	if [ "$RUNTIMES" = x86_64 ]; then
		if links_aot "$DEVICE_RUNTIME_X86_64/$RUNTIME_X86_64_4K"; then
			fail "$RUNTIME_X86_64_4K links the ahead-of-time framework, which only the Android runtime may"
		fi
	elif links_aot "$DEVICE_RUNTIME_ANDROID/$RUNTIME_ANDROID_4K"; then
		AOT_DEVICE=1
		[ -d "$DEVICE_AOT" ] || fail "missing framework slice: $DEVICE_AOT"
	fi
	if [ "$RUNTIMES" = all ] && links_aot "$DEVICE_RUNTIME_4K/$RUNTIME_4K"; then
		fail "$RUNTIME_4K links the ahead-of-time framework, which only the Android runtime may"
	fi
fi
if has_sdk simulator; then
	if [ "$RUNTIMES" = x86_64 ]; then
		if links_aot "$SIMULATOR_RUNTIME_X86_64/$RUNTIME_X86_64_4K"; then
			fail "$RUNTIME_X86_64_4K links the ahead-of-time framework, which only the Android runtime may"
		fi
	elif links_aot "$SIMULATOR_RUNTIME_ANDROID/$RUNTIME_ANDROID_4K"; then
		AOT_SIMULATOR=1
		[ -d "$SIMULATOR_AOT" ] || fail "missing framework slice: $SIMULATOR_AOT"
	fi
	if [ "$RUNTIMES" = all ] && links_aot "$SIMULATOR_RUNTIME_4K/$RUNTIME_4K"; then
		fail "$RUNTIME_4K links the ahead-of-time framework, which only the Android runtime may"
	fi
fi
AOT_FRAMEWORKS=
if [ "$AOT_DEVICE" -eq 1 ] || [ "$AOT_SIMULATOR" -eq 1 ]; then
	AOT_FRAMEWORKS=$AOT_FRAMEWORK
fi

OUTPUT_PARENT=$(dirname -- "$OUTPUT")
mkdir -p -- "$OUTPUT_PARENT"
STAGE=$(mktemp -d "$OUTPUT_PARENT/.kernarium-xcframeworks.XXXXXX")
STAGE_MADE=$(/usr/bin/stat -f '%d:%i' "$STAGE")

# create_xcframework NAME DEVICE-FRAMEWORK SIMULATOR-FRAMEWORK DEVICE-DSYM SIMULATOR-DSYM:
# each selected slice carries its original dSYM so Xcode copies it into an
# archive. An empty framework leaves its SDK out.
create_xcframework() {
	name=$1
	device_framework=$2
	simulator_framework=$3
	device_symbols=$4
	simulator_symbols=$5
	set -- -create-xcframework
	if [ -n "$device_framework" ]; then
		[ -d "$device_symbols" ] ||
			fail "missing debug symbols: $device_symbols; rebuild the framework"
		set -- "$@" -framework "$device_framework" -debug-symbols "$device_symbols"
	fi
	if [ -n "$simulator_framework" ]; then
		[ -d "$simulator_symbols" ] ||
			fail "missing debug symbols: $simulator_symbols; rebuild the framework"
		set -- "$@" -framework "$simulator_framework" -debug-symbols "$simulator_symbols"
	fi
	"$XCODEBUILD" "$@" \
		-output "$STAGE/$name.xcframework"
	[ -f "$STAGE/$name.xcframework/Info.plist" ] ||
		fail "$name XCFramework was not created"
}

# A framework's slice of an SDK, empty for an SDK that is not packaged.
device_slice() {
	if has_sdk device; then printf '%s' "$1"; fi
}
simulator_slice() {
	if has_sdk simulator; then printf '%s' "$1"; fi
}

# Every slice of every packaged SDK: the framework slices of the runtimes and
# the GPU stack, each built for its own platform (Mach-O platform 2 for the
# device, 7 for the Simulator).
PACKAGED_SLICES=
has_sdk device && PACKAGED_SLICES="$PACKAGED_SLICES ios-arm64:2"
has_sdk simulator && PACKAGED_SLICES="$PACKAGED_SLICES ios-arm64-simulator:7"
RUNTIME_FRAMEWORKS="$RUNTIME_ANDROID_4K"
if [ "$RUNTIMES" = x86_64 ]; then
	RUNTIME_FRAMEWORKS="$RUNTIME_X86_64_4K"
	create_xcframework "$RUNTIME_X86_64_4K" \
		"$(device_slice "$DEVICE_RUNTIME_X86_64")" \
		"$(simulator_slice "$SIMULATOR_RUNTIME_X86_64")" \
		"$DEVICE_RUNTIME_X86_64.dSYM" "$SIMULATOR_RUNTIME_X86_64.dSYM"
else
	if [ "$RUNTIMES" = all ]; then
		RUNTIME_FRAMEWORKS="$RUNTIME_4K $RUNTIME_ANDROID_4K"
		create_xcframework "$RUNTIME_4K" \
			"$(device_slice "$DEVICE_RUNTIME_4K")" \
			"$(simulator_slice "$SIMULATOR_RUNTIME_4K")" \
			"$DEVICE_RUNTIME_4K.dSYM" "$SIMULATOR_RUNTIME_4K.dSYM"
	fi
	create_xcframework "$RUNTIME_ANDROID_4K" \
		"$(device_slice "$DEVICE_RUNTIME_ANDROID")" \
		"$(simulator_slice "$SIMULATOR_RUNTIME_ANDROID")" \
		"$DEVICE_RUNTIME_ANDROID.dSYM" "$SIMULATOR_RUNTIME_ANDROID.dSYM"
fi
if [ -n "$AOT_FRAMEWORKS" ]; then
	# The framework holds no debug information, so its dSYM is the binary's
	# identity alone, which an archive's symbol collection expects.
	aot_device=
	aot_simulator=
	if [ "$AOT_DEVICE" -eq 1 ]; then
		aot_device=$DEVICE_AOT
		"$DSYMUTIL" "$DEVICE_AOT/$AOT_FRAMEWORK" -o "$DEVICE_AOT.dSYM" 2>/dev/null ||
			fail "could not make the dSYM of $DEVICE_AOT"
	fi
	if [ "$AOT_SIMULATOR" -eq 1 ]; then
		aot_simulator=$SIMULATOR_AOT
		"$DSYMUTIL" "$SIMULATOR_AOT/$AOT_FRAMEWORK" -o "$SIMULATOR_AOT.dSYM" 2>/dev/null ||
			fail "could not make the dSYM of $SIMULATOR_AOT"
	fi
	create_xcframework "$AOT_FRAMEWORK" "$aot_device" "$aot_simulator" \
		"$DEVICE_AOT.dSYM" "$SIMULATOR_AOT.dSYM"
fi
for framework in $GL_FRAMEWORKS; do
	create_xcframework "$framework" \
		"$(device_slice "$DEVICE_GPU/$framework.framework")" \
		"$(simulator_slice "$SIMULATOR_GPU/$framework.framework")" \
		"$DEVICE_GPU_PREFIX/dSYMs/$framework.framework.dSYM" \
		"$SIMULATOR_GPU_PREFIX/dSYMs/$framework.framework.dSYM"
done
# KosmicKrisp needs Metal 4, so it has a device slice alone.
if has_sdk device; then
	create_xcframework KosmicKrisp "$DEVICE_GPU/KosmicKrisp.framework" "" \
		"$DEVICE_GPU_PREFIX/dSYMs/KosmicKrisp.framework.dSYM" ""
fi
# Lavapipe is the Simulator's Vulkan driver, so it has a Simulator slice alone.
if has_sdk simulator; then
	create_xcframework Lavapipe "" "$SIMULATOR_GPU/Lavapipe.framework" \
		"" "$SIMULATOR_GPU_PREFIX/dSYMs/Lavapipe.framework.dSYM"
fi
# install_privacy_manifest FRAMEWORK MANIFEST: the manifest goes into every
# slice of the framework's XCFramework.
PRIVACY_MANIFESTS="$ROOT_DIR/Kernarium/PrivacyManifests"
install_privacy_manifest() {
	for slice_framework in "$STAGE/$1.xcframework"/*/"$1.framework"; do
		[ -d "$slice_framework" ] || fail "$1 XCFramework has no framework slice"
		cp -- "$PRIVACY_MANIFESTS/$2.xcprivacy" \
			"$slice_framework/PrivacyInfo.xcprivacy" ||
			fail "could not install the privacy manifest of $1"
	done
}
# strip_debug_maps FRAMEWORK...: removes the debug stabs from every slice of
# each XCFramework, once its dSYM has been taken into the XCFramework.
strip_debug_maps() {
	for stripped_framework in "$@"; do
		for slice_framework in "$STAGE/$stripped_framework.xcframework"/*/"$stripped_framework.framework"; do
			[ -f "$slice_framework/$stripped_framework" ] ||
				fail "$stripped_framework XCFramework has no framework binary in $slice_framework"
			"$STRIP" -S "$slice_framework/$stripped_framework" ||
				fail "could not strip the debug map of $slice_framework"
		done
	done
}
strip_debug_maps $RUNTIME_FRAMEWORKS $GL_FRAMEWORKS $AOT_FRAMEWORKS
if has_sdk device; then
	strip_debug_maps KosmicKrisp
fi
if has_sdk simulator; then
	strip_debug_maps Lavapipe
fi
# A runtime's dSYM names the kernel's functions at their place in the carrier
# section (scripts/kernel-dsym-symbols.py), which is how a crash report
# symbolizes a panic's frames; its binary never does.
for slice_platform in $PACKAGED_SLICES; do
	slice=${slice_platform%%:*}
	for framework in $RUNTIME_FRAMEWORKS; do
		binary="$STAGE/$framework.xcframework/$slice/$framework.framework/$framework"
		symbols="$STAGE/$framework.xcframework/$slice/dSYMs/$framework.framework.dSYM/Contents/Resources/DWARF/$framework"
		[ -f "$symbols" ] || fail "missing debug symbols: $symbols"
		"$NM" -a "$symbols" | LC_ALL=C grep -q ' ___uml_kernel_symbols$' ||
			fail "the dSYM of $framework does not name the kernel's functions; rebuild the framework"
		if "$NM" -a "$binary" | LC_ALL=C grep -q ' ___uml_kernel_symbols$'; then
			fail "the binary of $framework carries the kernel's function symbols"
		fi
	done
done
# Lavapipe has no device slice, whatever SDKs this run packages.
[ ! -e "$STAGE/Lavapipe.xcframework/ios-arm64" ] ||
	fail "Lavapipe has a device slice"
# The record of what this run built goes into every device slice, before the one
# signature below that seals the bundle.
if [ "$INNER" -eq 1 ]; then
	set -- --repository "$ROOT_DIR" --stage "$STAGE" --arguments "$PACKAGE_ARGUMENTS"
	[ "$IGNORE_UNCOMMITTED" -eq 0 ] || set -- "$@" --ignore-uncommitted
	for name in $CONFIGURE_NAMES; do
		set -- "$@" --configure "$name"
	done
	for build in $DEVICE_BUILDS; do
		built_tree=${build#*:}
		case "$built_tree" in
		"$RUNTIME_TREE") built_family=linux ;;
		"$ANDROID_TREE") built_family=android ;;
		*) built_family=x86_64 ;;
		esac
		set -- "$@" --tree "$built_family=$ROOT_DIR/.build/$built_tree"
	done
	"$PYTHON" -B "$ROOT_DIR/scripts/stamp-packaged-runtime.py" "$@" ||
		fail "the frameworks cannot be recorded as built from the commit"
fi
for framework in $RUNTIME_FRAMEWORKS; do
	install_privacy_manifest "$framework" KRuntime
done
for framework in $AOT_FRAMEWORKS; do
	install_privacy_manifest "$framework" "$framework"
	# Its build signs the bundle (darwin/cpu/arm64/aot), and strip renews only
	# a linker's signature: sign each stripped slice again, with the manifest
	# in the seal, or a build without code signing embeds a binary whose pages
	# dyld refuses. Xcode signs it again for a device build or an archive.
	for slice_framework in "$STAGE/$framework.xcframework"/*/"$framework.framework"; do
		"$CODESIGN" --force --sign - "$slice_framework" ||
			fail "could not sign the stripped $slice_framework"
	done
done
for framework in $GPU_FRAMEWORKS; do
	[ ! -d "$STAGE/$framework.xcframework" ] ||
		install_privacy_manifest "$framework" "$framework"
done
if has_sdk simulator; then
	install_privacy_manifest Lavapipe Lavapipe
fi
# The two archives serve KernariumTests: each slice is the archive of the
# runtime tree of its SDK, and an SDK that is not packaged leaves its slice out.
# create_archive_xcframework NAME HEADER... -- DEVICE-ARCHIVE SIMULATOR-ARCHIVE
create_archive_xcframework() {
	name=$1
	shift
	headers="$STAGE/$name-headers"
	mkdir -p -- "$headers"
	while [ "$1" != -- ]; do
		cp -- "$1" "$headers/"
		shift
	done
	shift
	device_archive=$1
	simulator_archive=$2
	set --
	for archive in "$device_archive" "$simulator_archive"; do
		[ -z "$archive" ] ||
			set -- "$@" -library "$archive" -headers "$headers"
	done
	"$XCODEBUILD" -create-xcframework "$@" \
		-output "$STAGE/$name.xcframework"
	"$CMAKE" -E remove_directory "$headers"
	[ -f "$STAGE/$name.xcframework/Info.plist" ] ||
		fail "$name XCFramework was not created"
}
# The x86-64 runtime serves no KernariumTests, so it packages neither.
HOST_ARCHIVES="HostBattery:libuml_host_battery HostVideoEncoder:libuml_video_encoder"
if [ "$RUNTIMES" = x86_64 ]; then
	HOST_ARCHIVES=
else
	create_archive_xcframework HostBattery "$HOST_BATTERY_HEADER" -- \
		"$(device_slice "$HOST_BATTERY")" \
		"$(simulator_slice "$SIMULATOR_HOST_BATTERY")"
	# shellcheck disable=SC2086
	create_archive_xcframework HostVideoEncoder $HOST_VIDEO_ENCODER_HEADERS -- \
		"$(device_slice "$HOST_VIDEO_ENCODER")" \
		"$(simulator_slice "$SIMULATOR_HOST_VIDEO_ENCODER")"
fi

packaged_frameworks() {
	slice=$1
	case "$slice" in
	ios-arm64)
		printf '%s ' $RUNTIME_FRAMEWORKS $GPU_FRAMEWORKS
		[ "$AOT_DEVICE" -eq 0 ] || printf '%s ' "$AOT_FRAMEWORK"
		;;
	*)
		printf '%s ' $RUNTIME_FRAMEWORKS $SIMULATOR_GPU_FRAMEWORKS
		[ "$AOT_SIMULATOR" -eq 0 ] || printf '%s ' "$AOT_FRAMEWORK"
		;;
	esac
}
for slice_platform in $PACKAGED_SLICES; do
	slice=${slice_platform%%:*}
	platform=${slice_platform##*:}
	for framework in $(packaged_frameworks "$slice"); do
		binary="$STAGE/$framework.xcframework/$slice/$framework.framework/$framework"
		[ -f "$binary" ] || fail "missing packaged framework binary: $binary"
		binary_platform=$("$OTOOL" -l "$binary" | awk '
			$1 == "cmd" { command = $2; next }
			command == "LC_BUILD_VERSION" && $1 == "platform" {
				print $2
				exit
			}
		')
		[ "$binary_platform" = "$platform" ] ||
			fail "$framework is built for platform $binary_platform, not the $slice slice's $platform"
	done
	# Each archive's objects are built for the slice's own platform.
	for archive in $HOST_ARCHIVES; do
		library="$STAGE/${archive%%:*}.xcframework/$slice/${archive##*:}.a"
		[ -f "$library" ] || fail "missing packaged host archive: $library"
		archive_platforms=$("$OTOOL" -l "$library" | awk '
			$1 == "cmd" { command = $2; next }
			command == "LC_BUILD_VERSION" && $1 == "platform" { print $2 }
		' | sort -u)
		[ "$archive_platforms" = "$platform" ] ||
			fail "${archive##*:}.a is built for platform $archive_platforms, not the $slice slice's $platform"
	done
	for framework in $RUNTIME_FRAMEWORKS; do
		binary="$STAGE/$framework.xcframework/$slice/$framework.framework/$framework"
		rpaths=$("$OTOOL" -l "$binary" | awk '
			$1 == "cmd" { command = $2; next }
			command == "LC_RPATH" && $1 == "path" {
				print $2
				command = ""
			}
		')
		[ "$rpaths" = '@loader_path/..' ] ||
			fail "$framework has an invalid runtime search path: $rpaths"
	done
done
# KosmicKrisp has no Simulator slice, so an SDK set holds none for it.
if has_sdk simulator; then
	[ ! -e "$STAGE/KosmicKrisp.xcframework/ios-arm64-simulator" ] ||
		fail "KosmicKrisp has a Simulator slice, which needs Metal 4"
	# Each Simulator runtime loads the Simulator's Vulkan driver and no other.
	for framework in $RUNTIME_FRAMEWORKS; do
		binary="$STAGE/$framework.xcframework/ios-arm64-simulator/$framework.framework/$framework"
		loads=$("$OTOOL" -L "$binary") ||
			fail "could not read the load commands of $binary"
		printf '%s\n' "$loads" |
			LC_ALL=C grep -q '@rpath/Lavapipe.framework/Lavapipe' ||
			fail "the Simulator slice of $framework does not load Lavapipe"
		if printf '%s\n' "$loads" | LC_ALL=C grep -q 'KosmicKrisp.framework'; then
			fail "the Simulator slice of $framework loads KosmicKrisp, which needs Metal 4"
		fi
	done
fi
# The software renderer is the Simulator's alone: no device slice carries it,
# and the Simulator's GL provider does.
if has_sdk device; then
	for framework in $RUNTIME_FRAMEWORKS $GPU_FRAMEWORKS; do
		"$PYTHON" -B "$ROOT_DIR/scripts/check-software-renderer.py" --absent \
			"$STAGE/$framework.xcframework/ios-arm64" ||
			fail "a device slice of $framework carries the software renderer"
	done
fi
if has_sdk simulator; then
	"$PYTHON" -B "$ROOT_DIR/scripts/check-software-renderer.py" --present \
		"$STAGE/MesaGallium.xcframework/ios-arm64-simulator" ||
		fail "the Simulator's MesaGallium does not carry the software renderer"
fi
# Each packaged slice's runtimes are the release or the automation build the
# options name.
for slice_platform in $PACKAGED_SLICES; do
	slice=${slice_platform%%:*}
	case "$slice" in
	ios-arm64) preset=kernarium-ios-device ;;
	*) preset=kernarium-ios-simulator ;;
	esac
	# The Linux runtime, or the x86-64 one, which boots a host payload as the
	# Linux one does.
	linux_runtime=
	linux_preset=$preset
	[ "$RUNTIMES" != all ] || linux_runtime=$RUNTIME_4K
	if [ "$RUNTIMES" = x86_64 ]; then
		linux_runtime=$RUNTIME_X86_64_4K
		linux_preset=$preset-x86_64
	fi
	if [ -n "$linux_runtime" ]; then
		binary="$STAGE/$linux_runtime.xcframework/$slice/$linux_runtime.framework/$linux_runtime"
		if LC_ALL=C grep -a -q KERNARIUM_BOOT_PAYLOAD "$binary"; then
			[ "$AUTOMATION" -eq 1 ] ||
				fail "$linux_runtime is an automation runtime; package it with --automation"
		else
			[ "$AUTOMATION" -eq 0 ] ||
				fail "$linux_runtime is a release runtime; build the $linux_preset-automation preset"
		fi
	fi

	[ "$RUNTIMES" != x86_64 ] || continue
	binary="$STAGE/$RUNTIME_ANDROID_4K.xcframework/$slice/$RUNTIME_ANDROID_4K.framework/$RUNTIME_ANDROID_4K"
	if LC_ALL=C grep -a -q KERNARIUM_ANDROID_ADB_AUTH "$binary"; then
		[ "$ANDROID_AUTOMATION" -eq 1 ] ||
			fail "$RUNTIME_ANDROID_4K is an automation runtime; package it with --android-automation"
	else
		[ "$ANDROID_AUTOMATION" -eq 0 ] ||
			fail "$RUNTIME_ANDROID_4K is a release runtime; build the $preset-android-automation preset"
	fi
done

# The null audio output, which a test run asks for so that it makes no sound on
# the Mac, is the Simulator runtimes' alone (Kernarium/README.md): no device
# runtime, release or automation, carries the name of its setting in its host
# code, and every Simulator runtime does, so that a package that lost it is
# caught before a test run is heard. The guest's own sections are not host code,
# and a binary that cannot be read fails the check.
for slice_platform in $PACKAGED_SLICES; do
	slice=${slice_platform%%:*}
	mode=--absent
	[ "$slice" != ios-arm64-simulator ] || mode=--present
	for framework in $RUNTIME_FRAMEWORKS; do
		binary="$STAGE/$framework.xcframework/$slice/$framework.framework/$framework"
		"$PYTHON" -B "$ROOT_DIR/scripts/check-host-name.py" "$mode" KERNARIUM_AUDIO_OUTPUT "$binary" ||
			fail "the $slice slice of $framework fails the silent audio output setting check; only a Simulator runtime may carry it, and each must"
	done
done

# The device slices are what an upload carries: each must declare the
# required-reason APIs its binary uses and carry a complete Info.plist.
if has_sdk device; then
	for framework in $RUNTIME_FRAMEWORKS $GPU_FRAMEWORKS $([ "$AOT_DEVICE" -eq 0 ] || printf '%s' "$AOT_FRAMEWORK"); do
		"$PYTHON" -B "$ROOT_DIR/scripts/check-privacy-manifests.py" \
			"$STAGE/$framework.xcframework/ios-arm64/$framework.framework" ||
			fail "the device slice of $framework fails the privacy manifest check"
	done
fi

# The x86-64 JIT embeds FEXCore, and the device slice of the x86_64 runtime
# alone carries it: that XCFramework's runtime executable and its dSYM are held
# to the JIT in the device slice and to FEX's numeric library, the one part of
# FEXCore the gadget engine links, in the Simulator slice. Every other binary
# of it, and every other framework on every slice, is held to no FEXCore at
# all. The x86_64 runtime also alone carries the gadget engine, which every
# other framework is checked to lack and the runtime executable of each of its
# slices (and its dSYM) to have: a helper beside it is held to the absence.
for packaged in "$STAGE"/*.xcframework; do
	packaged_name=${packaged##*/}
	packaged_name=${packaged_name%.xcframework}
	if [ "$packaged_name" = "$RUNTIME_X86_64_4K" ]; then
		"$PYTHON" -B "$ROOT_DIR/scripts/check-no-fexcore.py" \
			--x86-64-runtime "$packaged" ||
			fail "$packaged_name does not carry FEXCore in its device slice alone"
		"$PYTHON" -B "$ROOT_DIR/scripts/check-no-x86-engine.py" \
			--x86-64-runtime "$packaged" ||
			fail "$packaged_name carries no x86-64 engine in its runtime executable"
	else
		"$PYTHON" -B "$ROOT_DIR/scripts/check-no-fexcore.py" "$packaged" ||
			fail "$packaged_name carries FEXCore"
		"$PYTHON" -B "$ROOT_DIR/scripts/check-no-x86-engine.py" "$packaged" ||
			fail "$packaged_name carries the x86-64 engine"
	fi
done

# The AOT runtime's diagnostics build is for tests only, and the JIT
# executor's measurement build for a package that names it.
if [ "$JIT_MEASUREMENT" -eq 1 ]; then
	if [ "$RUNTIMES" = x86_64 ]; then
		"$PYTHON" -B "$ROOT_DIR/scripts/check-no-aot-diagnostics.py" --require-x86-store-measurement \
			"$STAGE/$RUNTIME_X86_64_4K.xcframework/ios-arm64/$RUNTIME_X86_64_4K.framework/$RUNTIME_X86_64_4K" ||
			fail "the selected x86 runtime lacks its measurement observer or carries the reference compiler"
	fi
	"$PYTHON" -B "$ROOT_DIR/scripts/check-no-aot-diagnostics.py" \
		--allow-jit-measurement "$STAGE" ||
		fail "a packaged iOS framework carries the AOT diagnostics build"
else
	"$PYTHON" -B "$ROOT_DIR/scripts/check-no-aot-diagnostics.py" "$STAGE" ||
		fail "a packaged iOS framework carries the AOT diagnostics build or the JIT measurement build (--jit-measurement packages the latter)"
fi

# Publish with one atomic rename, so the XCFrameworks are never absent and a
# concurrent run is never moved below another's tree: the first publish is an
# exclusive rename, and a later one swaps the new tree in, which leaves the
# tree it replaced at the stage path for cleanup to remove.
# The destination is judged again: it may have changed during the build.
check_output >/dev/null || exit 1
# The run that handed over passes its signals on. One killed outright cannot:
# this shell then has another parent, and nothing is published.
[ "$INNER" -eq 0 ] || [ "$(ps -o ppid= -p "$$" | tr -d ' ')" = "$KERNARIUM_PACKAGE_FRONT" ] ||
	fail "the packaging run that started this one is gone; nothing is published"
publish=0
"$PYTHON" "$ROOT_DIR/dependencies/publish-prefix.py" "$STAGE" "$OUTPUT" ||
	publish=$?
case $publish in
0) STAGE= ;;
1)
	publish=0
	"$PYTHON" "$ROOT_DIR/dependencies/publish-prefix.py" \
		--swap "$STAGE" "$OUTPUT" || publish=$?
	[ "$publish" -eq 0 ] ||
		fail "could not replace the published XCFrameworks: $OUTPUT"
	;;
*) fail "could not publish the XCFrameworks: $OUTPUT" ;;
esac
if [ "$RUNTIMES" = android ]; then
	printf '%s\n' "published Android runtime XCFrameworks: $OUTPUT"
elif [ "$RUNTIMES" = x86_64 ]; then
	printf '%s\n' "published x86-64 runtime XCFrameworks: $OUTPUT"
elif [ "$AUTOMATION" -eq 1 ] || [ "$ANDROID_AUTOMATION" -eq 1 ]; then
	printf '%s\n' "published Kernarium automation XCFrameworks: $OUTPUT"
else
	printf '%s\n' "published Kernarium XCFrameworks: $OUTPUT"
fi
