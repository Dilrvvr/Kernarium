// SPDX-License-Identifier: GPL-2.0-or-later

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

/* The iOS Simulator's host graphics checks that need the Vulkan and OpenGL
 * headers. Each returns nil when it passed, and otherwise what failed. They
 * are defined for the Simulator alone, whose Vulkan driver is lavapipe; every
 * Vulkan call goes through the vkGetInstanceProcAddr the runtime links. */

/* One physical device, a virtual GPU named after lavapipe, with the linear
 * DRM format modifier and without ray tracing. */
FOUNDATION_EXPORT NSString *_Nullable KernariumSimulatorVulkanDevice(void);

/* What a guest's explicit image layout may be. Each row is one layout, on
 * R8G8B8A8_UNORM with the linear modifier unless it says otherwise. */
typedef NS_ENUM(NSInteger, KernariumLinearImageRow) {
    /* 64x64, row pitch 512, offset 4096: its memory requirement covers the
     * last row, it binds to exactly that much, and a clear lands at the
     * offset and pitch. */
    KernariumLinearImageRowOffsetAndPitch,
    /* The same image does not bind to memory that ends before its last row. */
    KernariumLinearImageRowShortMemory,
    /* Another modifier is refused at creation and by the format query. */
    KernariumLinearImageRowOtherModifier,
    /* Two plane layouts for a format of one plane are refused. */
    KernariumLinearImageRowPlaneCount,
    /* A row pitch below the row's bytes, and an offset whose sum with the
     * image wraps, are refused. */
    KernariumLinearImageRowPitchAndOffset,
    /* 64x1025, row pitch 256: the requirement reaches the end of the last
     * four-row block, the image does not bind to memory that ends at row
     * 1025, and a draw into it stays inside the requirement. */
    KernariumLinearImageRowPaddedRows,
    /* A width past the device's 2D limit, and one whose row bytes wrap in 32
     * bits, are refused. */
    KernariumLinearImageRowWidthLimit,
    /* 64x64 in a two-plane 4:2:0 format, the planes at offsets 0 and 4096,
     * both with row pitch 64: the layout the driver reports for each memory
     * plane is the one the guest gave that plane. */
    KernariumLinearImageRowPlaneLayouts,
};
FOUNDATION_EXPORT NSString *_Nullable KernariumSimulatorVulkanLinearImage(
    KernariumLinearImageRow row);

/* A pipeline built from SPIR-V draws into an image, and the result is read
 * back. */
FOUNDATION_EXPORT NSString *_Nullable KernariumSimulatorVulkanDraw(void);

/* The OpenGL context current on this thread compiles a program that writes
 * the given colour, draws with it into a texture and reads it back. */
FOUNDATION_EXPORT NSString *_Nullable KernariumSimulatorOpenGLDraw(
    uint8_t red, uint8_t green, uint8_t blue);

NS_ASSUME_NONNULL_END
