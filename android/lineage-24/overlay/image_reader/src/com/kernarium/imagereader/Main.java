/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Copyright 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

package com.kernarium.imagereader;

import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.ImageFormat;
import android.graphics.Paint;
import android.graphics.PixelFormat;
import android.hardware.HardwareBuffer;
import android.media.Image;
import android.media.ImageReader;
import android.media.ImageWriter;
import android.util.Half;
import android.view.Surface;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.zip.CRC32;

/**
 * Reads images on the CPU through ImageReader and Image.getPlanes(): RGBA half-float, and as controls 8-bit RGBA,
 * 10-bit RGBA and YUV 4:2:0. A row line gives each plane's pixel stride, row stride and length as the image reports
 * them, and the pixels are read through those numbers. The RGB images are drawn with a software canvas and the YUV
 * image is written through an ImageWriter, so no row depends on the GPU.
 *
 * One half-float image has an odd width, which the allocator gives rows longer than its pixels: its row requires
 * that, and also reads the last pixel, drawn in a colour that neither of its neighbours has. The YUV image is written
 * with a pattern that differs along both axes and between the planes, and its row gives the CRC-32 of the samples
 * read from each plane, for the caller to compare with the pattern's. That row checks the round trip and the layout,
 * as writer and reader share the framework's description of the planes: the native check's yuv420-read is the one
 * that proves the order of U and V.
 *
 * Usage: kernarium_image_reader [--without-wide], which leaves out the half-float and 10-bit rows.
 */
public final class Main {
    private static final int WIDTH = 720;
    private static final int HEIGHT = 400;
    private static final int PADDED_WIDTH = 721;
    private static final int PADDED_HEIGHT = 401;
    private static final long WAIT_MILLIS = 5000;
    private static final int[][] PATCHES = {
        {0, 128, 255}, {0, 128, 255}, {64, 128, 191}, {128, 128, 128}, {255, 128, 0}, {255, 128, 0},
    };
    private static final int[] CORNER = {0, 255, 0};

    private static int sRows;
    private static int sFailed;

    /** Why a row failed, found while its line was being written. */
    private static final class Problem extends Exception {
        private static final long serialVersionUID = 1L;

        Problem(String why) {
            super(why);
        }
    }

    private interface Row {
        void run(StringBuilder seen) throws Exception;
    }

    public static void main(String[] args) {
        boolean wide = true;
        for (String argument : args) {
            if (!argument.equals("--without-wide")) {
                System.err.println("usage: kernarium_image_reader [--without-wide]");
                System.exit(2);
            }
            wide = false;
        }
        if (wide) {
            row("java-rgba16f-read",
                    seen -> readRgb(HardwareBuffer.RGBA_FP16, PixelFormat.RGBA_F16, 8, WIDTH, HEIGHT, false, seen));
            row("java-rgba16f-padded-read", seen -> readRgb(HardwareBuffer.RGBA_FP16, PixelFormat.RGBA_F16, 8,
                    PADDED_WIDTH, PADDED_HEIGHT, true, seen));
        }
        row("java-rgba8888-read",
                seen -> readRgb(HardwareBuffer.RGBA_8888, PixelFormat.RGBA_8888, 4, WIDTH, HEIGHT, false, seen));
        if (wide) {
            row("java-rgba1010102-read", seen -> readRgb(HardwareBuffer.RGBA_1010102, PixelFormat.RGBA_1010102, 4,
                    WIDTH, HEIGHT, false, seen));
        }
        row("java-yuv420-read", Main::readYuv);
        System.out.println((sFailed == 0 ? "PASS" : "FAIL") + ": " + sRows + " rows, " + sFailed + " failed");
        System.out.flush();
        System.exit(sFailed == 0 ? 0 : 1);
    }

    private static void row(String name, Row row) {
        StringBuilder seen = new StringBuilder();
        String why = null;
        try {
            row.run(seen);
        } catch (Problem problem) {
            why = problem.getMessage();
        } catch (Exception thrown) {
            why = thrown.getClass().getName() + ": " + thrown.getMessage();
        }
        sRows++;
        if (why == null) {
            System.out.println("PASS " + name + ": " + seen);
        } else {
            sFailed++;
            System.out.println("FAIL " + name + ": " + (seen.length() == 0 ? why : seen + "; " + why));
        }
        System.out.flush();
    }

    private static Image acquire(ImageReader reader) throws Exception {
        for (long waited = 0; waited <= WAIT_MILLIS; waited += 10) {
            Image image = reader.acquireNextImage();
            if (image != null) {
                return image;
            }
            Thread.sleep(10);
        }
        throw new Problem("no image reached the reader");
    }

    /** Reports the image and its planes, then requires the format, the size and the plane count. */
    private static Image.Plane[] planes(Image image, int format, int width, int height, int count, StringBuilder seen)
            throws Problem {
        seen.append("image format ").append(image.getFormat()).append(' ').append(image.getWidth()).append('x')
                .append(image.getHeight());
        Image.Plane[] planes = image.getPlanes();
        seen.append(", planes ").append(planes.length);
        for (int i = 0; i < planes.length; i++) {
            seen.append(", plane ").append(i).append(" pixel stride ").append(planes[i].getPixelStride())
                    .append(" row stride ").append(planes[i].getRowStride()).append(" length ")
                    .append(planes[i].getBuffer().capacity());
        }
        if (image.getFormat() != format || image.getWidth() != width || image.getHeight() != height
                || planes.length != count) {
            throw new Problem("the image is not format " + format + " " + width + "x" + height + " with " + count
                    + " planes");
        }
        return planes;
    }

    /** The plane holds rows of columns samples of sampleBytes bytes at the strides it reports. */
    private static void requireCover(Image.Plane plane, int columns, int rows, int sampleBytes) throws Problem {
        long pixel = plane.getPixelStride();
        long line = plane.getRowStride();
        long last = (rows - 1) * line + (columns - 1) * pixel + sampleBytes;
        if (pixel < sampleBytes || line < (columns - 1) * pixel + sampleBytes || plane.getBuffer().capacity() < last) {
            throw new Problem("a plane of " + columns + "x" + rows + " samples of " + sampleBytes
                    + " bytes does not fit pixel stride " + pixel + ", row stride " + line + ", length "
                    + plane.getBuffer().capacity());
        }
    }

    private static void readRgb(int hardwareFormat, int format, int bytesPerPixel, int width, int height,
            boolean padded, StringBuilder seen) throws Exception {
        // ImageReader.newInstance has no half-float case: its reader is built from the hardware buffer format.
        ImageReader reader = hardwareFormat == HardwareBuffer.RGBA_FP16
                ? new ImageReader.Builder(width, height).setDefaultHardwareBufferFormat(hardwareFormat)
                        .setUsage(HardwareBuffer.USAGE_CPU_READ_OFTEN).setMaxImages(2).build()
                : ImageReader.newInstance(width, height, format, 2);
        try {
            draw(reader.getSurface(), width, height, padded);
            try (Image image = acquire(reader)) {
                Image.Plane plane = planes(image, format, width, height, 1, seen)[0];
                if (plane.getPixelStride() != bytesPerPixel) {
                    throw new Problem("the pixel stride is not " + bytesPerPixel);
                }
                if (padded && plane.getRowStride() <= width * bytesPerPixel) {
                    throw new Problem("the rows are not longer than " + width
                            + " pixels: the allocator did not pad them, so this row proves nothing");
                }
                requireCover(plane, width, height, bytesPerPixel);
                judgePatches(plane, hardwareFormat, width, height, seen);
                if (padded) {
                    judgeLastPixel(plane, hardwareFormat, width, height, seen);
                }
            }
        } finally {
            reader.close();
        }
    }

    private static void draw(Surface surface, int width, int height, boolean corner) {
        Paint paint = new Paint();
        Canvas canvas = surface.lockCanvas(null);
        try {
            for (int i = 0; i < PATCHES.length; i++) {
                paint.setColor(Color.rgb(PATCHES[i][0], PATCHES[i][1], PATCHES[i][2]));
                canvas.drawRect(i * width / PATCHES.length, 0, (i + 1) * width / PATCHES.length, height, paint);
            }
            if (corner) {
                paint.setColor(Color.rgb(CORNER[0], CORNER[1], CORNER[2]));
                canvas.drawRect(width - 1, height - 1, width, height, paint);
            }
        } finally {
            surface.unlockCanvasAndPost(canvas);
        }
    }

    /** The 8-bit red, green and blue of the pixel that starts at the byte. */
    private static int[] colourAt(ByteBuffer pixels, int hardwareFormat, int at) {
        int[] got = new int[3];
        for (int channel = 0; channel < 3; channel++) {
            if (hardwareFormat == HardwareBuffer.RGBA_FP16) {
                float value = Half.toFloat(pixels.getShort(at + 2 * channel));
                got[channel] = Math.round(Math.max(0f, Math.min(1f, value)) * 255f);
            } else if (hardwareFormat == HardwareBuffer.RGBA_1010102) {
                int value = (pixels.getInt(at) >>> (10 * channel)) & 0x3ff;
                got[channel] = Math.round(value * 255f / 1023f);
            } else {
                got[channel] = pixels.get(at + channel) & 0xff;
            }
        }
        return got;
    }

    /** What is wrong with a colour that should be the wanted one, or null. */
    private static String wrongColour(String where, int[] got, int[] wanted) {
        for (int channel = 0; channel < 3; channel++) {
            if (Math.abs(got[channel] - wanted[channel]) > 1) {
                return where + " channel " + channel + " is " + got[channel] + ", not " + wanted[channel];
            }
        }
        return null;
    }

    private static String triple(int[] colour) {
        return " (" + colour[0] + "," + colour[1] + "," + colour[2] + ")";
    }

    /** The colour of each patch, read at its centre of the middle row and of the last row. */
    private static void judgePatches(Image.Plane plane, int hardwareFormat, int width, int height, StringBuilder seen)
            throws Problem {
        ByteBuffer pixels = plane.getBuffer().duplicate().order(ByteOrder.nativeOrder());
        seen.append(", patches");
        String wrong = null;
        for (int line : new int[] {height / 2, height - 1}) {
            for (int i = 0; i < PATCHES.length; i++) {
                int x = i * width / PATCHES.length + width / (2 * PATCHES.length);
                int[] got = colourAt(pixels, hardwareFormat, line * plane.getRowStride() + x * plane.getPixelStride());
                if (wrong == null) {
                    wrong = wrongColour("patch " + i + " of line " + line, got, PATCHES[i]);
                }
                if (line == height / 2) {
                    seen.append(triple(got));
                }
            }
        }
        if (wrong != null) {
            throw new Problem(wrong);
        }
    }

    /** The last pixel of the last row, which is the corner's. */
    private static void judgeLastPixel(Image.Plane plane, int hardwareFormat, int width, int height,
            StringBuilder seen) throws Problem {
        ByteBuffer pixels = plane.getBuffer().duplicate().order(ByteOrder.nativeOrder());
        int[] got = colourAt(pixels, hardwareFormat,
                (height - 1) * plane.getRowStride() + (width - 1) * plane.getPixelStride());
        seen.append(", last pixel").append(triple(got));
        String wrong = wrongColour("the last pixel", got, CORNER);
        if (wrong != null) {
            throw new Problem(wrong);
        }
    }

    /** The pattern of the YUV image: each plane differs along both axes, and from the other two. */
    private static int sample(int plane, int x, int y) {
        switch (plane) {
            case 0:
                return (7 * x + 13 * y + 16) & 0xff;
            case 1:
                return (3 * x + 11 * y + 64) & 0xff;
            default:
                return (5 * x + 17 * y + 160) & 0xff;
        }
    }

    private static void readYuv(StringBuilder seen) throws Exception {
        ImageReader reader = ImageReader.newInstance(WIDTH, HEIGHT, ImageFormat.YUV_420_888, 2);
        try (ImageWriter writer = ImageWriter.newInstance(reader.getSurface(), 2)) {
            Image input = writer.dequeueInputImage();
            Image.Plane[] written = input.getPlanes();
            for (int plane = 0; plane < 3; plane++) {
                ByteBuffer pixels = written[plane].getBuffer();
                int columns = plane == 0 ? WIDTH : WIDTH / 2;
                int rows = plane == 0 ? HEIGHT : HEIGHT / 2;
                for (int y = 0; y < rows; y++) {
                    for (int x = 0; x < columns; x++) {
                        pixels.put(y * written[plane].getRowStride() + x * written[plane].getPixelStride(),
                                (byte) sample(plane, x, y));
                    }
                }
            }
            writer.queueInputImage(input);
            try (Image image = acquire(reader)) {
                judgeYuv(planes(image, ImageFormat.YUV_420_888, WIDTH, HEIGHT, 3, seen), seen);
            }
        } finally {
            reader.close();
        }
    }

    private static void judgeYuv(Image.Plane[] read, StringBuilder seen) throws Problem {
        requireCover(read[0], WIDTH, HEIGHT, 1);
        requireCover(read[1], WIDTH / 2, HEIGHT / 2, 1);
        requireCover(read[2], WIDTH / 2, HEIGHT / 2, 1);
        String wrong = null;
        seen.append(", crc32 of the planes");
        for (int plane = 0; plane < 3; plane++) {
            ByteBuffer pixels = read[plane].getBuffer();
            int columns = plane == 0 ? WIDTH : WIDTH / 2;
            int rows = plane == 0 ? HEIGHT : HEIGHT / 2;
            CRC32 crc = new CRC32();
            for (int y = 0; y < rows; y++) {
                for (int x = 0; x < columns; x++) {
                    int got = pixels.get(y * read[plane].getRowStride() + x * read[plane].getPixelStride()) & 0xff;
                    crc.update(got);
                    if (wrong == null && got != sample(plane, x, y)) {
                        wrong = "sample " + x + "," + y + " of plane " + plane + " is " + got + ", not "
                                + sample(plane, x, y);
                    }
                }
            }
            seen.append(String.format(" %08x", crc.getValue()));
        }
        if (wrong != null) {
            throw new Problem(wrong);
        }
        seen.append(", every sample as written");
    }

    private Main() {}
}
