// SPDX-License-Identifier: Apache-2.0
package android.kernarium.edges;

/**
 * What a body means for a display: whether the helper accepts it there, the cutout string the framework reads, the
 * values of the corner resources, and the bounds the display must show once the overlay is in force.
 *
 * <p>The framework parses the cutout string in system_server, so everything here is built to be one fixed template
 * filled with integers that were checked first. Every sum is taken with {@code Math.addExact} and friends, and an
 * overflow is a refusal like any other out-of-range value.
 */
final class EdgesShape {
    private EdgesShape() {
    }

    /** A smallest width of this many dp or more is a large screen: corners only. */
    static final int LARGE_SMALLEST_WIDTH_DP = 600;

    /** The display's current mode in physical pixels, its density, and its largest mode. */
    static final class Display {
        final int width;
        final int height;
        final int densityDpi;
        final int maxWidth;
        final int maxHeight;

        Display(int width, int height, int densityDpi, int maxWidth, int maxHeight) {
            this.width = width;
            this.height = height;
            this.densityDpi = densityDpi;
            this.maxWidth = maxWidth;
            this.maxHeight = maxHeight;
        }

        /** A display that lists one mode. */
        Display(int width, int height, int densityDpi) {
            this(width, height, densityDpi, width, height);
        }

        /** Whether the largest mode is the current one, so that the framework scales nothing. */
        boolean singleMode() {
            return width == maxWidth && height == maxHeight;
        }

        /** Whether the modes have one aspect ratio, which the helper can scale by. */
        boolean proportional() {
            return (long) maxWidth * height == (long) maxHeight * width && maxWidth >= width && maxHeight >= height;
        }

        /** Whether this is the same mode, density and largest mode: what a shape built for a display depends on. */
        boolean sameAs(Display other) {
            return other != null && width == other.width && height == other.height && densityDpi == other.densityDpi
                    && maxWidth == other.maxWidth && maxHeight == other.maxHeight;
        }

        /** A smallest width of 600 dp or more. */
        boolean largeScreen() {
            return (long) Math.min(width, height) * 160 >= (long) LARGE_SMALLEST_WIDTH_DP * densityDpi;
        }
    }

    /** What the display must show for a body: bounds at rotation 0 in the current mode, radii and padding. */
    static final class Shape {
        /** The string of both cutout resources, in the pixels of the largest mode; empty for no piece. */
        final String cutout;
        /** The values of the three dimension resources, in pixels. */
        final int radiusTop;
        final int radiusBottom;
        final int padding;
        /** The required bounds {left, top, right, bottom} in current pixels at rotation 0, or null. */
        final int[] top;
        final int[] bottom;
        /** What the body asks for, which the display must show as a safe inset, a radius and a padding. */
        final int bodyRadiusTop;
        final int bodyRadiusBottom;
        final int bodyPadding;
        /** The display's size at rotation 0 that these bounds are in. */
        final int width;
        final int height;

        Shape(String cutout, int radiusTop, int radiusBottom, int padding, int[] top, int[] bottom,
                int bodyRadiusTop, int bodyRadiusBottom, int bodyPadding, int width, int height) {
            this.cutout = cutout;
            this.radiusTop = radiusTop;
            this.radiusBottom = radiusBottom;
            this.padding = padding;
            this.top = top;
            this.bottom = bottom;
            this.bodyRadiusTop = bodyRadiusTop;
            this.bodyRadiusBottom = bodyRadiusBottom;
            this.bodyPadding = bodyPadding;
            this.width = width;
            this.height = height;
        }
    }

    /**
     * Whether the display takes the body: the design's rules of the range, the short edge, the large screen and the room
     * left for the system bars, whether the body has a top piece or not. A request is refused when this is false; the
     * rules are those of the golden fixture.
     */
    static boolean legal(EdgesRequest.Body body, Display display) {
        try {
            return legalChecked(body, display);
        } catch (ArithmeticException overflow) {
            return false;
        }
    }

    private static boolean legalChecked(EdgesRequest.Body body, Display display) {
        final int w = display.width;
        final int h = display.height;
        if (w <= 0 || h <= 0 || display.densityDpi <= 0) {
            return false;
        }
        if ((body.top != null || body.band != null) && (!(h > w) || display.largeScreen())) {
            return false;
        }
        int shortSide = Math.min(w, h);
        if (Math.multiplyExact(2, body.rt) > shortSide || Math.multiplyExact(2, body.rb) > shortSide) {
            return false;
        }
        if (body.pad > Math.max(body.rt, body.rb)) {
            return false;
        }
        int topBottom = 0;
        if (body.top == null) {
            // No piece: the status bar is one stretch between the two corner paddings, and it keeps half the width. The
            // display turns, and the bar is then as wide as the short side, so that is the width that counts.
            if (Math.multiplyExact(2, Math.subtractExact(shortSide, Math.multiplyExact(2, body.pad))) < shortSide) {
                return false;
            }
        } else {
            EdgesRequest.Top t = body.top;
            if (t.h < 1 || t.w < t.h || Math.multiplyExact(4, Math.addExact(t.y, t.h)) > h) {
                return false;
            }
            int left2;
            int right2;
            if (t.anchor == 'c') {
                if (Math.addExact(Math.multiplyExact(2, Math.abs(t.x)), t.w) > w) {
                    return false;
                }
                left2 = Math.addExact(Math.subtractExact(w, t.w), Math.multiplyExact(2, t.x));
                right2 = Math.addExact(left2, Math.multiplyExact(2, t.w));
            } else {
                if (t.x < 0 || Math.addExact(t.x, t.w) > w) {
                    return false;
                }
                if (t.anchor == 'l') {
                    left2 = Math.multiplyExact(2, t.x);
                    right2 = Math.addExact(left2, Math.multiplyExact(2, t.w));
                } else {
                    right2 = Math.subtractExact(Math.multiplyExact(2, w), Math.multiplyExact(2, t.x));
                    left2 = Math.subtractExact(right2, Math.multiplyExact(2, t.w));
                }
            }
            boolean touchesLeft = left2 <= 0;
            boolean touchesRight = right2 >= Math.multiplyExact(2, w);
            // The status bar's room on each side of the piece, after the corner padding, doubled.
            int leftRoom2 = Math.subtractExact(left2, Math.multiplyExact(2, body.pad));
            int rightRoom2 = Math.subtractExact(Math.subtractExact(Math.multiplyExact(2, w), right2),
                    Math.multiplyExact(2, body.pad));
            if (touchesLeft && touchesRight) {
                return false;
            }
            if (touchesLeft) {
                if (rightRoom2 < w) {
                    return false;
                }
            } else if (touchesRight) {
                if (leftRoom2 < w) {
                    return false;
                }
            } else if (Math.multiplyExact(4, leftRoom2) < w || Math.multiplyExact(4, rightRoom2) < w) {
                return false;
            }
            topBottom = t.y + t.h;
        }
        int bandHeight = 0;
        if (body.band != null) {
            EdgesRequest.Band b = body.band;
            if (b.w < 1 || b.w > w || b.h < 1 || Math.multiplyExact(16, b.h) > h) {
                return false;
            }
            bandHeight = b.h;
        }
        // The area between the piece and the band keeps three quarters of the height for the navigation bar.
        return Math.multiplyExact(4, Math.subtractExact(Math.subtractExact(h, topBottom), bandHeight))
                >= Math.multiplyExact(3, h);
    }

    /**
     * The shape of a body the display takes, or null when the helper cannot tell it in this display's modes (the
     * display has more than one mode and they are not proportional). The caller has checked {@link #legal}.
     */
    static Shape build(EdgesRequest.Body body, Display display) {
        if (!display.proportional()) {
            return null;
        }
        final int w = display.width;
        final int h = display.height;
        int[] top = null;
        EdgesRequest.Top piece = body.top;
        if (piece != null) {
            int width = piece.anchor == 'c' && ((w - piece.w) & 1) != 0 ? piece.w + 1 : piece.w;
            int left;
            if (piece.anchor == 'c') {
                left = (w - width) / 2 + piece.x;
            } else if (piece.anchor == 'l') {
                left = piece.x;
            } else {
                left = w - piece.x - width;
            }
            top = new int[] {left, piece.y, left + width, piece.y + piece.h};
        }
        int[] bottom = null;
        if (body.band != null) {
            int width = ((w - body.band.w) & 1) != 0 ? body.band.w + 1 : body.band.w;
            int left = (w - width) / 2;
            bottom = new int[] {left, h - body.band.h, left + width, h};
        }
        // The framework reads the string in the pixels of the largest mode and scales it down; every edge is rounded
        // outward in those pixels, which is exact when there is one mode.
        final long maxW = display.maxWidth;
        final long maxH = display.maxHeight;
        int[] topMax = top == null ? null : new int[] {
            floorDiv(top[0] * maxW, w), floorDiv(top[1] * maxH, h), ceilDiv(top[2] * maxW, w), ceilDiv(top[3] * maxH, h)};
        int[] bottomMax = bottom == null ? null : new int[] {
            floorDiv(bottom[0] * maxW, w), floorDiv(bottom[1] * maxH, h), ceilDiv(bottom[2] * maxW, w), (int) maxH};
        StringBuilder out = new StringBuilder(160);
        if (topMax != null) {
            appendTop(out, topMax, piece.anchor, display.maxWidth);
        }
        if (bottomMax != null) {
            if (out.length() > 0) {
                out.append(' ');
            }
            appendBand(out, bottomMax, display.maxWidth, display.maxHeight);
        }
        int radiusTop = ceilDiv(body.rt * maxW, w);
        int radiusBottom = ceilDiv(body.rb * maxW, w);
        return new Shape(out.toString(), radiusTop, radiusBottom, body.pad, top, bottom, body.rt, body.rb, body.pad, w, h);
    }

    private static int floorDiv(long value, long by) {
        return (int) Math.floorDiv(value, by);
    }

    private static int ceilDiv(long value, long by) {
        return (int) -Math.floorDiv(-value, by);
    }

    /** The top piece's path, with the marker of its anchor after it when it is not centred. */
    private static void appendTop(StringBuilder out, int[] edges, char anchor, int displayWidth) {
        final int left = edges[0];
        final int top = edges[1];
        final int right = edges[2];
        final int bottom = edges[3];
        // Coordinates are doubled so that a half pixel is exact: relative to the centre, the left edge or the right edge.
        final int origin2 = anchor == 'c' ? displayWidth : anchor == 'l' ? 0 : 2 * displayWidth;
        final int height = bottom - top;
        if (top == 0) {
            // A notch: a rectangle at the top edge.
            out.append("M ").append(number(2 * left - origin2)).append(",0 H ").append(number(2 * right - origin2))
                    .append(" V ").append(height).append(" H ").append(number(2 * left - origin2)).append(" Z");
        } else {
            // An island: a capsule, with a radius of half its height.
            String a = number(2 * left - origin2 + height);
            String b = number(2 * right - origin2 - height);
            String radius = number(height);
            out.append("M ").append(a).append(',').append(top).append(" H ").append(b).append(" A ").append(radius)
                    .append(',').append(radius).append(" 0 0 1 ").append(b).append(',').append(bottom).append(" H ")
                    .append(a).append(" A ").append(radius).append(',').append(radius).append(" 0 0 1 ").append(a)
                    .append(',').append(top).append(" Z");
        }
        if (anchor == 'l') {
            out.append(" @left");
        } else if (anchor == 'r') {
            out.append(" @right");
        }
    }

    /** The band: after {@code @bottom}, whose origin is the bottom edge's centre, so y is negative. */
    private static void appendBand(StringBuilder out, int[] edges, int displayWidth, int displayHeight) {
        String left = number(2 * edges[0] - displayWidth);
        String right = number(2 * edges[2] - displayWidth);
        out.append("@bottom M ").append(left).append(',').append(edges[1] - displayHeight).append(" H ").append(right)
                .append(" V 0 H ").append(left).append(" Z");
    }

    /** A number given doubled: whole, or ending in .5. */
    static String number(int doubled) {
        int magnitude = Math.abs(doubled);
        return (doubled < 0 ? "-" : "") + (magnitude / 2) + ((magnitude & 1) != 0 ? ".5" : "");
    }
}
