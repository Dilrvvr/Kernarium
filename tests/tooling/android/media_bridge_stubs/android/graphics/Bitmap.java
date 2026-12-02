// SPDX-License-Identifier: GPL-2.0-or-later
package android.graphics;

import java.util.function.IntBinaryOperator;

/**
 * Stand-in shaped after the platform's Bitmap, scripted by the glue test: a size, a colour for each pixel, a
 * generation, and counters for what the glue reads. Each Bitmap is a new object, as every Binder read of a session's
 * metadata gives one.
 */
public final class Bitmap {
    public enum Config { ALPHA_8, ARGB_8888, HARDWARE }

    public Config config = Config.ARGB_8888;
    public final int width;
    public final int height;
    /** Straight 0xAARRGGBB of pixel (x, y). */
    public IntBinaryOperator colour = (x, y) -> 0xFF000000;
    public int generation;
    public int rowReads;
    public int pixelReads;
    /** How many times this picture was compared with another. */
    public int comparisons;

    public Bitmap(int width, int height) {
        this.width = width;
        this.height = height;
    }

    public Config getConfig() {
        return config;
    }

    public int getWidth() {
        return width;
    }

    public int getHeight() {
        return height;
    }

    public int getGenerationId() {
        return generation;
    }

    public int getPixel(int x, int y) {
        pixelReads++;
        return colour.applyAsInt(x, y);
    }

    /**
     * The platform's own comparison: the same size, the same configuration and every pixel the same. It reads no row or
     * pixel through the calls the glue counts, as it is the platform that looks.
     */
    public boolean sameAs(Bitmap other) {
        comparisons++;
        other.comparisons++;
        if (other == this) {
            return true;
        }
        if (config != other.config || width != other.width || height != other.height) {
            return false;
        }
        for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++) {
                if (colour.applyAsInt(x, y) != other.colour.applyAsInt(x, y)) {
                    return false;
                }
            }
        }
        return true;
    }

    public void getPixels(int[] pixels, int offset, int stride, int x, int y, int w, int h) {
        rowReads++;
        for (int row = 0; row < h; row++) {
            for (int column = 0; column < w; column++) {
                pixels[offset + row * stride + column] = colour.applyAsInt(x + column, y + row);
            }
        }
    }
}
