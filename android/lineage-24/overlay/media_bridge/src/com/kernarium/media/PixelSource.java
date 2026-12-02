// SPDX-License-Identifier: Apache-2.0
package com.kernarium.media;

/** A picture the tool reads one row at a time, so that it never holds more than the scaled result. */
interface PixelSource {
    int width();

    int height();

    /** Fills {@code argb[0 .. width)} with row {@code y}: straight (not premultiplied) 0xAARRGGBB. */
    void readRow(int y, int[] argb) throws Exception;

    /**
     * Whether every pixel of this picture is the pixel of {@code other} at the same place, which is a picture of the same
     * size: an answer of the platform, which looks at both in one call, and never a guess; false when it cannot tell.
     */
    default boolean sameAs(PixelSource other) throws Exception {
        return false;
    }
}
