#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Verify the Simulator prefix's CPU GL and Vulkan providers and Venus linkage.
set -eu

ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
VERIFIER="$ROOT_DIR/dependencies/cmake/VerifyAppleGpuPrefix.cmake"
TEST_ROOT=$(mktemp -d "${TMPDIR:-/tmp}/uml-apple-gpu-software-prefix.XXXXXX")
trap 'rm -rf -- "$TEST_ROOT"' EXIT HUP INT TERM
BASE_PREFIX="$TEST_ROOT/prefix"
CONTRACT=ios-simulator-gpu-software-arm64.tsv

TEST_NAME=test-verify-apple-gpu-software-prefix.sh
. "$(dirname -- "$0")/../support/expect.sh"

verify() {
	cmake -DPREFIX="$1" -DSOURCE_ROOT="$ROOT_DIR" \
		-DPLATFORM=ios-simulator -P "$VERIFIER"
}

copy_fixture() {
	cp -R "$BASE_PREFIX" "$1"
}

simulator_clang() {
	xcrun --sdk iphonesimulator clang -arch arm64 \
		-target arm64-apple-ios26.0-simulator "$@"
}

# make_framework PREFIX FRAMEWORK SOURCE [CLANG-ARGUMENT...]
make_framework() {
	prefix=$1
	framework=$2
	source=$3
	shift 3
	binary="$prefix/Frameworks/$framework.framework/$framework"
	mkdir -p "$(dirname -- "$binary")"
	simulator_clang -dynamiclib "$source" "$@" \
		-Wl,-install_name,"@rpath/$framework.framework/$framework" \
		-o "$binary"
	cat >"$(dirname -- "$binary")/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>$framework</string>
<key>CFBundleIdentifier</key><string>org.linux-um-darwin.fixture.$framework</string>
<key>CFBundlePackageType</key><string>FMWK</string>
<key>MinimumOSVersion</key><string>26.0</string>
</dict></plist>
EOF
}

command -v xcrun >/dev/null 2>&1 || fail "xcrun is required"
mkdir -p "$BASE_PREFIX/Frameworks" "$BASE_PREFIX/lib" \
	"$BASE_PREFIX/share/uml-dependencies" \
	"$BASE_PREFIX/include/EGL" "$BASE_PREFIX/include/GL" \
	"$BASE_PREFIX/include/KHR" "$BASE_PREFIX/include/epoxy" \
	"$BASE_PREFIX/include/virgl" "$BASE_PREFIX/include/vulkan" \
	"$BASE_PREFIX/include/vk_video"

cat >"$TEST_ROOT/fixture.c" <<'EOF'
int uml_apple_gpu_fixture(void) { return 0; }
EOF
cat >"$TEST_ROOT/gallium.c" <<'EOF'
void *llvmpipe_create_screen(void) { return 0; }
void *softpipe_create_screen(void) { return 0; }
void *uml_mesa_gallium_fixture(void)
{
    return softpipe_create_screen() ? softpipe_create_screen()
                                    : llvmpipe_create_screen();
}
EOF
cat >"$TEST_ROOT/egl.c" <<'EOF'
extern void *uml_mesa_gallium_fixture(void);
void *eglGetPlatformDisplay(unsigned platform, void *display, const long *attributes)
{
    (void)platform;
    (void)display;
    (void)attributes;
    return uml_mesa_gallium_fixture();
}
EOF
cat >"$TEST_ROOT/lavapipe.c" <<'EOF'
#ifdef EXTRA_EXPORT
void LLVMFixture(void) {}
#endif
#ifdef DYNAMIC_LOOKUP
extern void fixture_external(void);
#endif
#ifdef WEAK_IMPORT
extern unsigned long CFStringGetTypeID(void) __attribute__((weak_import));
#endif
#ifndef MISSING_LOADER_ENTRY
#ifdef WEAK_DEFINITION
__attribute__((weak))
#endif
void vkGetInstanceProcAddr(void)
{
#ifdef DYNAMIC_LOOKUP
    fixture_external();
#endif
#ifdef WEAK_IMPORT
    if (CFStringGetTypeID)
        (void)CFStringGetTypeID();
#endif
}
#endif
void vk_icdGetInstanceProcAddr(void) {}
void vk_icdGetPhysicalDeviceProcAddr(void) {}
void vk_icdNegotiateLoaderICDInterfaceVersion(void) {}
EOF
cat >"$TEST_ROOT/venus.c" <<'EOF'
extern void vkGetInstanceProcAddr(void);
#ifdef KK_HOOK
extern void kk_set_device_memory_pool(void);
#endif
void uml_venus_fixture(void)
{
    vkGetInstanceProcAddr();
#ifdef KK_HOOK
    kk_set_device_memory_pool();
#endif
}
EOF
simulator_clang -c "$TEST_ROOT/venus.c" -o "$TEST_ROOT/venus.o"
simulator_clang -c "$TEST_ROOT/fixture.c" -o "$TEST_ROOT/fixture.o"
xcrun ar rcs "$BASE_PREFIX/lib/libepoxy.a" "$TEST_ROOT/fixture.o"
xcrun ar rcs "$BASE_PREFIX/lib/libvirglrenderer.a" "$TEST_ROOT/venus.o"
make_framework "$BASE_PREFIX" Lavapipe "$TEST_ROOT/lavapipe.c"
make_framework "$BASE_PREFIX" MesaGallium "$TEST_ROOT/gallium.c"
make_framework "$BASE_PREFIX" MesaEGL "$TEST_ROOT/egl.c" \
	"$BASE_PREFIX/Frameworks/MesaGallium.framework/MesaGallium"
for header in EGL/egl.h epoxy/egl.h virgl/virglrenderer.h virgl/virgl_hw.h \
	vulkan/vulkan.h vulkan/vulkan_core.h vk_video/fixture.h; do
	printf '%s\n' fixture >"$BASE_PREFIX/include/$header"
done

cp "$ROOT_DIR/dependencies/manifest.tsv" \
	"$BASE_PREFIX/share/uml-dependencies/manifest.tsv"
cp "$ROOT_DIR/dependencies/platforms/$CONTRACT" \
	"$BASE_PREFIX/share/uml-dependencies/$CONTRACT"
cp "$ROOT_DIR/dependencies/llvm/archives.tsv" \
	"$BASE_PREFIX/share/uml-dependencies/llvm-archives.tsv"
series_tree() {
	awk -F '\t' '$1 == "tree" { print $2 }' "$1/series.tsv"
}
{
	printf 'source\ttree\n'
	for component in libepoxy virglrenderer mesa; do
		printf '%s\t%s\n' "$component" \
			"$(series_tree "$ROOT_DIR/dependencies/patches/$component")"
	done
	printf 'venus-protocol\t%s\n' \
		"$(series_tree "$ROOT_DIR/tools/rootfs/vulkan/patches/venus-protocol")"
} >"$BASE_PREFIX/share/uml-dependencies/source-trees.tsv"
cat >"$BASE_PREFIX/share/uml-dependencies/build-receipt.tsv" <<EOF
field	value
format	2
product	apple-gpu-vulkan-experiment
platform	ios-simulator
sdk_name	iphonesimulator
sdk_version	fixture
sdk_path	/fixture/iPhoneSimulator.sdk
compiler	fixture clang
built_at_utc	2026-11-03T00:00:00Z
venus_protocol_generated_sha256	0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef
EOF

verify "$BASE_PREFIX" >/dev/null ||
	fail "the Simulator prefix with Lavapipe and Venus was rejected"

# The same prefix is not a device or macOS prefix.
expect_failure "software prefix as the iOS device prefix" \
	cmake -DPREFIX="$BASE_PREFIX" -DSOURCE_ROOT="$ROOT_DIR" -DPLATFORM=ios \
	-P "$VERIFIER"
expect_failure "software prefix as the macOS prefix" \
	cmake -DPREFIX="$BASE_PREFIX" -DSOURCE_ROOT="$ROOT_DIR" -DPLATFORM=macos \
	-P "$VERIFIER"

# Each driver the contract lists must be defined: a Gallium library without
# one has nothing to render with, or silently falls back to the slow driver.
for missing in llvmpipe softpipe; do
	case $missing in
	llvmpipe) present=softpipe ;;
	softpipe) present=llvmpipe ;;
	esac
	CASE_PREFIX="$TEST_ROOT/no-$missing"
	copy_fixture "$CASE_PREFIX"
	cat >"$TEST_ROOT/gallium-$missing.c" <<EOF
void *${present}_create_screen(void) { return 0; }
void *uml_mesa_gallium_fixture(void) { return ${present}_create_screen(); }
EOF
	make_framework "$CASE_PREFIX" MesaGallium "$TEST_ROOT/gallium-$missing.c"
	expect_cmake_diagnostic \
		"MesaGallium.framework carries no $missing Gallium screen" \
		verify "$CASE_PREFIX"
done

# A reference to a creator is not a definition.
CASE_PREFIX="$TEST_ROOT/referenced-screen"
copy_fixture "$CASE_PREFIX"
cat >"$TEST_ROOT/gallium-reference.c" <<'EOF'
extern void *llvmpipe_create_screen(void);
void *softpipe_create_screen(void) { return 0; }
void *uml_mesa_gallium_fixture(void)
{
    return softpipe_create_screen() ? softpipe_create_screen()
                                    : llvmpipe_create_screen();
}
EOF
make_framework "$CASE_PREFIX" MesaGallium "$TEST_ROOT/gallium-reference.c" \
	-Wl,-U,_llvmpipe_create_screen
expect_cmake_diagnostic \
	"MesaGallium.framework carries no llvmpipe Gallium screen" \
	verify "$CASE_PREFIX"

# The JIT's source identity travels with the prefix, unedited.
CASE_PREFIX="$TEST_ROOT/no-llvm-archives"
copy_fixture "$CASE_PREFIX"
rm "$CASE_PREFIX/share/uml-dependencies/llvm-archives.tsv"
expect_failure "software prefix without its LLVM archive manifest" \
	verify "$CASE_PREFIX"
CASE_PREFIX="$TEST_ROOT/edited-llvm-archives"
copy_fixture "$CASE_PREFIX"
sed 's/22\.1\.8/22.1.9/g' "$ROOT_DIR/dependencies/llvm/archives.tsv" \
	>"$CASE_PREFIX/share/uml-dependencies/llvm-archives.tsv"
expect_failure "edited LLVM archive manifest" verify "$CASE_PREFIX"
grep -q 'provenance does not match' "$TEST_ROOT/rejected-$FAILURE_NUMBER.err" ||
	fail "an edited LLVM archive manifest was not reported as a provenance mismatch"

# Lavapipe and its headers are required, and KosmicKrisp is refused.
CASE_PREFIX="$TEST_ROOT/with-kosmickrisp"
copy_fixture "$CASE_PREFIX"
make_framework "$CASE_PREFIX" KosmicKrisp "$TEST_ROOT/fixture.c"
expect_cmake_diagnostic "Unexpected Apple GPU frameworks: KosmicKrisp.framework" \
	verify "$CASE_PREFIX"

CASE_PREFIX="$TEST_ROOT/no-lavapipe"
copy_fixture "$CASE_PREFIX"
rm -r "$CASE_PREFIX/Frameworks/Lavapipe.framework"
expect_cmake_diagnostic "Unexpected Apple GPU frameworks" verify "$CASE_PREFIX"

CASE_PREFIX="$TEST_ROOT/no-vulkan-header"
copy_fixture "$CASE_PREFIX"
rm "$CASE_PREFIX/include/vulkan/vulkan_core.h"
expect_cmake_diagnostic "include/vulkan/vulkan_core.h" verify "$CASE_PREFIX"

CASE_PREFIX="$TEST_ROOT/missing-loader-entry"
copy_fixture "$CASE_PREFIX"
make_framework "$CASE_PREFIX" Lavapipe "$TEST_ROOT/lavapipe.c" -DMISSING_LOADER_ENTRY
expect_cmake_diagnostic "Lavapipe.framework exports differ from the loader interface" \
	verify "$CASE_PREFIX"

CASE_PREFIX="$TEST_ROOT/extra-export"
copy_fixture "$CASE_PREFIX"
make_framework "$CASE_PREFIX" Lavapipe "$TEST_ROOT/lavapipe.c" -DEXTRA_EXPORT
expect_cmake_diagnostic "Lavapipe.framework exports differ from the loader interface" \
	verify "$CASE_PREFIX"

CASE_PREFIX="$TEST_ROOT/dynamic-lookup"
copy_fixture "$CASE_PREFIX"
make_framework "$CASE_PREFIX" Lavapipe "$TEST_ROOT/lavapipe.c" \
	-DDYNAMIC_LOOKUP -Wl,-undefined,dynamic_lookup
expect_cmake_diagnostic "imports bound to no library" verify "$CASE_PREFIX"

CASE_PREFIX="$TEST_ROOT/weak-definition"
copy_fixture "$CASE_PREFIX"
make_framework "$CASE_PREFIX" Lavapipe "$TEST_ROOT/lavapipe.c" -DWEAK_DEFINITION
expect_cmake_diagnostic "Lavapipe.framework has WEAK_DEFINES" verify "$CASE_PREFIX"

CASE_PREFIX="$TEST_ROOT/weak-import"
copy_fixture "$CASE_PREFIX"
make_framework "$CASE_PREFIX" Lavapipe "$TEST_ROOT/lavapipe.c" \
	-DWEAK_IMPORT -framework CoreFoundation
expect_cmake_diagnostic "Lavapipe.framework has a weak import outside libSystem" \
	verify "$CASE_PREFIX"

CASE_PREFIX="$TEST_ROOT/kk-hook"
copy_fixture "$CASE_PREFIX"
simulator_clang -DKK_HOOK -c "$TEST_ROOT/venus.c" -o "$TEST_ROOT/venus.o"
xcrun ar rcs "$CASE_PREFIX/lib/libvirglrenderer.a" "$TEST_ROOT/venus.o"
expect_cmake_diagnostic "references a KosmicKrisp hook" verify "$CASE_PREFIX"

# GL and Venus use separate providers.
CASE_PREFIX="$TEST_ROOT/gallium-vulkan"
copy_fixture "$CASE_PREFIX"
cat >"$TEST_ROOT/gallium-vulkan.c" <<'EOF'
extern void *vkGetInstanceProcAddr(void *, const char *);
void *llvmpipe_create_screen(void) { return 0; }
void *softpipe_create_screen(void)
{
    return vkGetInstanceProcAddr(0, "vkCreateInstance");
}
void *uml_mesa_gallium_fixture(void) { return softpipe_create_screen(); }
EOF
make_framework "$CASE_PREFIX" MesaGallium "$TEST_ROOT/gallium-vulkan.c" \
	-Wl,-U,_vkGetInstanceProcAddr
expect_cmake_diagnostic \
	"MesaGallium.framework contains a forbidden provider symbol" \
	verify "$CASE_PREFIX"

# Venus prefixes carry the generated protocol identity.
CASE_PREFIX="$TEST_ROOT/no-protocol-identity"
copy_fixture "$CASE_PREFIX"
sed '/^venus_protocol_generated_sha256/d' "$BASE_PREFIX/share/uml-dependencies/build-receipt.tsv" \
	>"$CASE_PREFIX/share/uml-dependencies/build-receipt.tsv"
expect_cmake_diagnostic "Apple GPU build receipt is incomplete" verify "$CASE_PREFIX"

# A device-platform binary is not a Simulator binary.
CASE_PREFIX="$TEST_ROOT/device-binary"
copy_fixture "$CASE_PREFIX"
xcrun --sdk iphoneos clang -arch arm64 -target arm64-apple-ios26.0 \
	-dynamiclib "$TEST_ROOT/gallium.c" \
	-Wl,-install_name,@rpath/MesaGallium.framework/MesaGallium \
	-o "$CASE_PREFIX/Frameworks/MesaGallium.framework/MesaGallium"
expect_failure "device-platform MesaGallium in the Simulator prefix" \
	verify "$CASE_PREFIX"

# A Simulator binary built at the macOS floor is a stale iOS binary.
CASE_PREFIX="$TEST_ROOT/macos-floor-binary"
copy_fixture "$CASE_PREFIX"
xcrun --sdk iphonesimulator clang -arch arm64 \
	-target arm64-apple-ios27.0-simulator \
	-dynamiclib "$TEST_ROOT/gallium.c" \
	-Wl,-install_name,@rpath/MesaGallium.framework/MesaGallium \
	-o "$CASE_PREFIX/Frameworks/MesaGallium.framework/MesaGallium"
expect_failure "Simulator MesaGallium built for iOS 27.0" \
	verify "$CASE_PREFIX"

printf '%s\n' "Apple GPU software prefix tests passed"
