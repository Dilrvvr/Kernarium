// SPDX-License-Identifier: GPL-2.0-or-later
package com.kernarium.media;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.security.MessageDigest;

/** The picture's scaling, its alpha, its id and the bounds on its source. */
public final class ArtworkTest {
    private ArtworkTest() {}

    /** A picture from a function of the pixel; counts the rows read. */
    private interface Pixel {
        int at(int x, int y);
    }

    private static final class Grid implements PixelSource {
        final int width;
        final int height;
        final Pixel pixel;
        int rowsRead;
        int lastRow = -1;
        boolean ordered = true;

        Grid(int width, int height, Pixel pixel) {
            this.width = width;
            this.height = height;
            this.pixel = pixel;
        }

        @Override
        public int width() {
            return width;
        }

        @Override
        public int height() {
            return height;
        }

        @Override
        public void readRow(int y, int[] row) {
            rowsRead++;
            ordered &= y > lastRow;
            lastRow = y;
            Check.isTrue(row.length >= width, "the row buffer holds a row");
            for (int x = 0; x < width; x++) {
                row[x] = pixel.at(x, y);
            }
        }
    }

    private static int[] rgba(Artwork art, int x, int y) {
        int at = (y * art.width + x) * 4;
        return new int[] {art.rgba[at] & 0xFF, art.rgba[at + 1] & 0xFF, art.rgba[at + 2] & 0xFF, art.rgba[at + 3] & 0xFF};
    }

    private static void pixelIs(Artwork art, int x, int y, int r, int g, int b, int a, String what) {
        int[] got = rgba(art, x, y);
        Check.equal(java.util.Arrays.toString(new int[] {r, g, b, a}), java.util.Arrays.toString(got), what);
    }

    public static void main(String[] args) throws Exception {
        // The id that a picture goes by is its own, or another when the host holds that one; never 0.
        for (int count = 0; count < 300; count++) {
            int colour = 0xFF000000 | count * 0x010203;
            Artwork picture = Artwork.from(new Grid(1, 1, (x, y) -> colour));
            Check.equal(32, picture.digest.length, "the whole digest is kept");
            Check.equal(picture.id, picture.idAvoiding(0), "an id the host does not hold is the picture's own");
            long other = picture.idAvoiding(picture.id);
            Check.isTrue(other != picture.id && other != 0 && other <= 0xFFFFFFFFL, "else another, never 0: " + other);
            Check.equal(picture.id, picture.idAvoiding(other), "and the own id again when the other is the one held");
        }
        // One pixel, as it is: straight RGBA from ARGB.
        Artwork one = Artwork.from(new Grid(1, 1, (x, y) -> 0x80FF8040));
        Check.equal(1, one.width, "width");
        Check.equal(1, one.height, "height");
        pixelIs(one, 0, 0, 0xFF, 0x80, 0x40, 0x80, "an ARGB pixel becomes straight RGBA");
        Check.equal(8 + 4, one.payloadBytes(), "an ARTWORK payload is 8 bytes and the pixels");

        // A picture within the bound is not scaled, and is not enlarged.
        Grid small = new Grid(300, 200, (x, y) -> 0xFF000000 | ((x & 0xFF) << 8) | y);
        Artwork copy = Artwork.from(small);
        Check.equal(300, copy.width, "a picture within the bound keeps its width");
        Check.equal(200, copy.height, "and its height");
        pixelIs(copy, 299, 199, 0, 299 & 0xFF, 199, 255, "and its pixels");
        Check.equal(200, small.rowsRead, "every row is read once");
        Check.isTrue(small.ordered, "in order");
        Check.equal(512, Artwork.from(new Grid(512, 512, (x, y) -> 0xFF112233)).width, "512 by 512 passes whole");

        // Scaling: blocks of one colour keep it, and the longer side becomes 512.
        Grid wide = new Grid(1024, 512, (x, y) -> (x / 2 + y / 2) % 2 == 0 ? 0xFFFF0000 : 0xFF0000FF);
        Artwork half = Artwork.from(wide);
        Check.equal(512, half.width, "1024 by 512 is 512 wide");
        Check.equal(256, half.height, "and 256 high");
        pixelIs(half, 0, 0, 255, 0, 0, 255, "a block of one colour keeps it");
        pixelIs(half, 1, 0, 0, 0, 255, 255, "the next block");
        Check.equal(512, wide.rowsRead, "each source row is read once");
        Check.isTrue(wide.ordered, "in order");
        Artwork thin = Artwork.from(new Grid(1000, 1, (x, y) -> 0xFF00FF00));
        Check.equal(512, thin.width, "1000 by 1 is 512 wide");
        Check.equal(1, thin.height, "and never less than 1 high");
        Artwork tall = Artwork.from(new Grid(3, 4096, (x, y) -> 0xFF00FF00));
        Check.equal(1, tall.width, "3 by 4096 is 1 wide");
        Check.equal(512, tall.height, "and 512 high");
        Artwork big = Artwork.from(new Grid(2048, 2048, (x, y) -> 0xFF123456));
        Check.equal(512, big.width, "2048 by 2048 (the most pixels) is 512 wide");
        Check.equal(512, big.height, "and 512 high");
        pixelIs(big, 511, 511, 0x12, 0x34, 0x56, 255, "with its colour");
        Check.equal(8 + 512 * 512 * 4, big.payloadBytes(), "an ARTWORK payload is at most 1,048,584 bytes");

        // Alpha weighs a pixel: a transparent neighbour does not darken it.
        Artwork alpha = Artwork.from(new Grid(1024, 1, (x, y) -> x % 2 == 0 ? 0xFFFF0000 : 0x000000FF));
        pixelIs(alpha, 0, 0, 255, 0, 0, 128, "an opaque red and a transparent blue average to half transparent red");
        Artwork clear = Artwork.from(new Grid(1024, 1, (x, y) -> 0x00ABCDEF));
        pixelIs(clear, 0, 0, 0, 0, 0, 0, "wholly transparent pixels are 0, 0, 0, 0");
        Artwork half2 = Artwork.from(new Grid(1024, 1, (x, y) -> x % 2 == 0 ? 0x80FF0000 : 0x800000FF));
        pixelIs(half2, 0, 0, 128, 0, 128, 128, "two half transparent pixels mix by their alpha");

        // The sources the tool will not read.
        Check.equal(null, Artwork.from(new Grid(0, 5, (x, y) -> 0)), "no width");
        Check.equal(null, Artwork.from(new Grid(5, 0, (x, y) -> 0)), "no height");
        Check.equal(null, Artwork.from(new Grid(-1, 5, (x, y) -> 0)), "a negative width");
        Check.equal(null, Artwork.from(new Grid(4097, 1, (x, y) -> 0)), "a side over 4096");
        Check.equal(null, Artwork.from(new Grid(1, 4097, (x, y) -> 0)), "a side over 4096 (high)");
        Check.equal(null, Artwork.from(new Grid(2049, 2048, (x, y) -> 0)), "more than 4,194,304 pixels");
        Check.equal(null, Artwork.from(new Grid(Integer.MAX_VALUE, Integer.MAX_VALUE, (x, y) -> 0)), "sizes that overflow an int");
        Check.throwsA(IllegalStateException.class, () -> Artwork.from(new PixelSource() {
            @Override
            public int width() {
                return 4;
            }

            @Override
            public int height() {
                return 4;
            }

            @Override
            public void readRow(int y, int[] argb) {
                throw new IllegalStateException("the bitmap was recycled");
            }
        }), "a source that fails fails the call, which the bridge answers with no artwork");

        // The id is the first four bytes of SHA-256 over the size and the pixels, never 0.
        MessageDigest digest = MessageDigest.getInstance("SHA-256");
        digest.update(new byte[] {1, 0, 1, 0});
        digest.update(one.rgba);
        long expected = ByteBuffer.wrap(digest.digest()).order(ByteOrder.LITTLE_ENDIAN).getInt() & 0xFFFFFFFFL;
        Check.equal(expected, one.id, "the id is the hash's first four bytes, little endian");
        Check.equal(one.id, Artwork.from(new Grid(1, 1, (x, y) -> 0x80FF8040)).id, "the same picture, the same id");
        Check.isTrue(one.id != Artwork.from(new Grid(1, 1, (x, y) -> 0x80FF8041)).id, "another pixel, another id");
        Check.isTrue(Artwork.from(new Grid(2, 1, (x, y) -> 0xFF000000)).id != Artwork.from(new Grid(1, 2, (x, y) -> 0xFF000000)).id,
                "another shape of the same pixels, another id");
        Check.equal(1L, Artwork.idOfDigest(new byte[32]), "a digest that begins with four zero bytes gives 1, not 0");
        Check.equal(0xFFFFFFFFL, Artwork.idOfDigest(Check.fromHex("ffffffff" + "00".repeat(28))), "and the largest id is kept");
        Check.equal(0x04030201L, Artwork.idOfDigest(Check.fromHex("01020304" + "00".repeat(28))), "little endian");
        for (int i = 0; i < 2000; i++) {
            final int seed = i;
            Check.isTrue(Artwork.from(new Grid(1, 1, (x, y) -> 0xFF000000 | seed)).id != 0, "an id is never 0");
        }
        Check.pass("ArtworkTest");
    }
}
