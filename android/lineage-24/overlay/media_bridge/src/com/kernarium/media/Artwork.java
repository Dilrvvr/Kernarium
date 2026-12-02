// SPDX-License-Identifier: Apache-2.0
package com.kernarium.media;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Arrays;

/**
 * A picture ready for an ARTWORK frame: scaled so that its longer side is at most
 * {@link Protocol#MAX_ARTWORK_SIDE} (never enlarged), straight RGBA8888, with an id that names
 * its content. No image decoder runs here and none runs on the host: the platform has already
 * given the pixels, and the host builds an image from exactly {@code width * height * 4} bytes.
 */
final class Artwork {
    final int width;
    final int height;
    final byte[] rgba;
    /** The SHA-256 of the size and the pixels: what two pictures have in common when they are the same. */
    final byte[] digest;
    /** From the first four bytes of the digest; never 0. Two pictures can have one id: the digest tells them apart. */
    final long id;

    private Artwork(int width, int height, byte[] rgba) {
        this.width = width;
        this.height = height;
        this.rgba = rgba;
        this.digest = digestOf(width, height, rgba);
        this.id = idOfDigest(digest);
    }

    /**
     * An id for this picture that is not {@code held}, the id of the picture the host has: the first four bytes
     * of the digest, else the next four, and so on, else the id after {@code held}. The id that goes on the wire
     * names a picture only among the pictures the host has had, so a picture whose id is the one the host holds
     * must go by another, or the host would take its NOW for the picture it holds.
     */
    long idAvoiding(long held) {
        for (int at = 0; at + 4 <= digest.length; at += 4) {
            long candidate = idAt(digest, at);
            if (candidate != held) {
                return candidate;
            }
        }
        return held == 0xFFFFFFFFL ? 1 : held + 1;
    }

    /** The ARTWORK payload's length. */
    int payloadBytes() {
        return 8 + rgba.length;
    }

    /** Whether a picture of this size is one the tool will read: judged from its size alone, before any pixel is touched. */
    static boolean accepts(int width, int height) {
        return width > 0 && height > 0 && width <= Protocol.MAX_SOURCE_SIDE && height <= Protocol.MAX_SOURCE_SIDE
                && (long) width * height <= Protocol.MAX_SOURCE_PIXELS;
    }

    /**
     * Scales and converts a picture, or returns null when it is not one the tool will read: no
     * pixels, or more than {@link Protocol#MAX_SOURCE_PIXELS}. The scaling is a box filter that
     * weights each pixel by its alpha, so a transparent edge does not darken its neighbours; a
     * pixel that is wholly transparent comes out as 0, 0, 0, 0.
     */
    static Artwork from(PixelSource source) throws Exception {
        int sw = source.width();
        int sh = source.height();
        if (!accepts(sw, sh)) {
            return null;
        }
        int longest = Math.max(sw, sh);
        int ow = sw;
        int oh = sh;
        if (longest > Protocol.MAX_ARTWORK_SIDE) {
            ow = Math.max(1, (int) (((long) sw * Protocol.MAX_ARTWORK_SIDE + longest / 2) / longest));
            oh = Math.max(1, (int) (((long) sh * Protocol.MAX_ARTWORK_SIDE + longest / 2) / longest));
        }
        byte[] out = new byte[ow * oh * 4];
        int[] row = new int[sw];
        long[] sums = new long[4 * ow];
        for (int oy = 0; oy < oh; oy++) {
            int y0 = (int) ((long) oy * sh / oh);
            int y1 = Math.max(y0 + 1, (int) ((long) (oy + 1) * sh / oh));
            Arrays.fill(sums, 0);
            for (int y = y0; y < y1; y++) {
                source.readRow(y, row);
                for (int ox = 0; ox < ow; ox++) {
                    int x0 = (int) ((long) ox * sw / ow);
                    int x1 = Math.max(x0 + 1, (int) ((long) (ox + 1) * sw / ow));
                    for (int x = x0; x < x1; x++) {
                        int argb = row[x];
                        long a = (argb >>> 24) & 0xFF;
                        sums[4 * ox] += ((argb >> 16) & 0xFF) * a;
                        sums[4 * ox + 1] += ((argb >> 8) & 0xFF) * a;
                        sums[4 * ox + 2] += (argb & 0xFF) * a;
                        sums[4 * ox + 3] += a;
                    }
                }
            }
            for (int ox = 0; ox < ow; ox++) {
                int x0 = (int) ((long) ox * sw / ow);
                int x1 = Math.max(x0 + 1, (int) ((long) (ox + 1) * sw / ow));
                long count = (long) (x1 - x0) * (y1 - y0);
                long alpha = sums[4 * ox + 3];
                int at = (oy * ow + ox) * 4;
                if (alpha > 0) {
                    out[at] = (byte) ((sums[4 * ox] + alpha / 2) / alpha);
                    out[at + 1] = (byte) ((sums[4 * ox + 1] + alpha / 2) / alpha);
                    out[at + 2] = (byte) ((sums[4 * ox + 2] + alpha / 2) / alpha);
                    out[at + 3] = (byte) ((alpha + count / 2) / count);
                }
            }
        }
        return new Artwork(ow, oh, out);
    }

    private static byte[] digestOf(int width, int height, byte[] rgba) {
        try {
            MessageDigest digest = MessageDigest.getInstance("SHA-256");
            digest.update(ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN)
                    .putShort((short) width).putShort((short) height).array());
            digest.update(rgba);
            return digest.digest();
        } catch (NoSuchAlgorithmException problem) {
            throw new IllegalStateException(problem);
        }
    }

    /** The first four bytes of the digest, little endian; 1 where they are 0, because 0 means no picture. */
    static long idOfDigest(byte[] digest) {
        return idAt(digest, 0);
    }

    private static long idAt(byte[] digest, int at) {
        long id = ByteBuffer.wrap(digest, at, 4).order(ByteOrder.LITTLE_ENDIAN).getInt() & 0xFFFFFFFFL;
        return id == 0 ? 1 : id;
    }
}
