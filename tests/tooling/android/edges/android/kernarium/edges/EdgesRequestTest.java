// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.edges;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * The helper's request grammar, ranges and builder against the golden fixture the host's protocol tests read too,
 * and the cases the fixture cannot hold: a tab, a newline, a non-ASCII digit, the length cap's edge, an overflow,
 * the room rules at an 800 px display, the scaling of a display with more than one mode.
 */
public final class EdgesRequestTest {
    private static int checks;

    private static void check(boolean condition, String what) {
        checks++;
        if (!condition) {
            throw new AssertionError(what);
        }
    }

    private static void same(Object expected, Object actual, String what) {
        check(expected == null ? actual == null : expected.equals(actual), what + ": expected <" + expected + "> but was <" + actual + ">");
    }

    private static String line(String body) {
        return "v=1 n=00000000 g=1 m=a " + body;
    }

    private static boolean isCommand(String token) {
        return token.length() == 1 && "MHVAZ".indexOf(token.charAt(0)) >= 0;
    }

    /**
     * The bounds the framework's parser finds in a string: the top piece and the band, rounded as RectF.round does. As
     * the Android 17 parser does, it reads a command with no numbers (a letter at the end of a piece or before the next
     * letter) as an empty command, and a piece that encloses no area has no bounds, so it is no piece.
     */
    static Map<String, int[]> readBack(String text, int width, int height) {
        Map<String, int[]> result = new HashMap<>();
        if (text.isEmpty()) {
            return result;
        }
        String anchor = "c";
        boolean bottom = false;
        java.util.ArrayList<String> current = new java.util.ArrayList<>();
        java.util.ArrayList<Object[]> segments = new java.util.ArrayList<>();
        for (String token : text.split(" ")) {
            if (token.equals("@left") || token.equals("@right")) {
                anchor = token.substring(1, 2);
            } else if (token.equals("@bottom")) {
                if (!current.isEmpty()) {
                    segments.add(new Object[] {new java.util.ArrayList<>(current), anchor, Boolean.FALSE});
                }
                current.clear();
                anchor = "c";
                bottom = true;
            } else {
                current.add(token);
            }
        }
        if (!current.isEmpty()) {
            segments.add(new Object[] {current, anchor, bottom});
        }
        for (Object[] segment : segments) {
            @SuppressWarnings("unchecked")
            List<String> tokens = (List<String>) segment[0];
            double minX = Double.MAX_VALUE;
            double maxX = -Double.MAX_VALUE;
            double minY = Double.MAX_VALUE;
            double maxY = -Double.MAX_VALUE;
            double x = 0;
            double y = 0;
            int i = 0;
            while (i < tokens.size()) {
                String command = tokens.get(i++);
                if (!command.equals("Z") && (i >= tokens.size() || isCommand(tokens.get(i)))) {
                    continue;
                }
                if (command.equals("M")) {
                    String[] p = tokens.get(i++).split(",");
                    x = Double.parseDouble(p[0]);
                    y = Double.parseDouble(p[1]);
                    minX = Math.min(minX, x);
                    maxX = Math.max(maxX, x);
                    minY = Math.min(minY, y);
                    maxY = Math.max(maxY, y);
                } else if (command.equals("H")) {
                    x = Double.parseDouble(tokens.get(i++));
                    minX = Math.min(minX, x);
                    maxX = Math.max(maxX, x);
                } else if (command.equals("V")) {
                    y = Double.parseDouble(tokens.get(i++));
                    minY = Math.min(minY, y);
                    maxY = Math.max(maxY, y);
                } else if (command.equals("A")) {
                    double radius = Double.parseDouble(tokens.get(i).split(",")[0]);
                    i += 4;
                    String[] p = tokens.get(i++).split(",");
                    double ey = Double.parseDouble(p[1]);
                    double extreme = ey > y ? x + radius : x - radius;
                    x = Double.parseDouble(p[0]);
                    y = ey;
                    minX = Math.min(minX, extreme);
                    maxX = Math.max(maxX, extreme);
                    minY = Math.min(minY, y);
                    maxY = Math.max(maxY, y);
                } else if (!command.equals("Z")) {
                    throw new AssertionError("path command " + command);
                }
            }
            boolean isBottom = (Boolean) segment[2];
            String where = (String) segment[1];
            double originX = isBottom || where.equals("c") ? width / 2.0 : where.equals("l") ? 0 : width;
            double originY = isBottom ? height : 0;
            int[] rect = {(int) Math.floor(originX + minX + 0.5), (int) Math.floor(originY + minY + 0.5),
                (int) Math.floor(originX + maxX + 0.5), (int) Math.floor(originY + maxY + 0.5)};
            if (minX <= maxX && minY <= maxY && rect[2] > rect[0] && rect[3] > rect[1]) {
                result.put(isBottom ? "bottom" : "top", rect);
            }
        }
        return result;
    }

    /**
     * One boot row: the boot form of a shape, the kernel argument that tells Android the shape at boot, and what the
     * library {@code kernarium-edges-shape} says of it, which the overlay manager and the helper both use. A row with no
     * display is judged by the grammar, the size and the range of W and H alone ({@link EdgesBoot#parse}); a row that
     * names a display is judged as the overlay manager judges it ({@link EdgesBoot#decide}) with no guard. Fields: name,
     * display or {@code -}, value ({@code -} for an empty one), W, H, canonical body, digest, verdict.
     */
    private static void bootRow(String[] f, Map<String, EdgesShape.Display> displays) {
        final String name = f[1];
        final String value = f[3].equals("-") ? "" : f[3];
        final String verdict = f[8];
        final boolean accepted = verdict.equals("made") || verdict.equals("accepted");
        check(accepted || verdict.startsWith("refused:"), name + " has a known verdict");
        if (f[2].equals("-")) {
            EdgesBoot.Parsed parsed = EdgesBoot.parse(value);
            if (!accepted) {
                same(verdict, "refused:" + parsed.refused, name + " verdict");
                return;
            }
            same(null, parsed.refused, name + " is accepted");
            same(f[4], Integer.toString(parsed.width), name + " width");
            same(f[5], Integer.toString(parsed.height), name + " height");
            same(f[6], parsed.body.canonical(), name + " canonical");
            same(f[7], EdgesRequest.digest(parsed.body.canonical()), name + " digest");
            same(f[6], EdgesBoot.canonical(value), name + " canonical for the helper");
            if (verdict.equals("made")) {
                // Exactly what the host makes from the canonical body and the size.
                StringBuilder made = new StringBuilder("1/").append(parsed.width).append('x').append(parsed.height);
                for (String field : f[6].split(" ")) {
                    made.append('/').append(field.substring(field.indexOf('=') + 1));
                }
                same(value, made.toString(), name + " is the host's text");
                check(value.length() <= 70, name + " within 70 bytes");
            }
            return;
        }
        EdgesShape.Display d = displays.get(f[2]);
        check(d != null, name + " names a display");
        EdgesBoot.Decision decision = EdgesBoot.decide(value, d.width, d.height, d.densityDpi, d.maxWidth, d.maxHeight, null);
        if (!accepted) {
            same(EdgesBoot.INVALID + verdict.substring("refused:".length()), decision.state, name + " verdict at " + f[2]);
            check(!decision.applies(), name + " applies nothing");
            return;
        }
        same(EdgesBoot.APPLIED + f[7], decision.state, name + " state at " + f[2]);
        same(f[6], decision.canonical, name + " canonical at " + f[2]);
        same(f[7], decision.digest, name + " digest at " + f[2]);
        check(decision.applies(), name + " applies");
        // What the overlay manager registers is what the helper's request for the same body registers.
        EdgesRequest.Parsed request = EdgesRequest.parse(line(f[6]));
        EdgesShape.Shape shape = EdgesShape.build(request.body, d);
        same(shape.cutout, decision.cutout, name + " cutout");
        same(shape.radiusTop + "," + shape.radiusBottom + "," + shape.padding,
                decision.radiusTop + "," + decision.radiusBottom + "," + decision.padding, name + " values");
    }

    private static void fixture(String path) throws IOException {
        Map<String, EdgesShape.Display> displays = new HashMap<>();
        Map<String, Integer> kinds = new HashMap<>();
        for (String text : Files.readAllLines(Paths.get(path), StandardCharsets.UTF_8)) {
            if (text.isEmpty() || text.startsWith("#")) {
                continue;
            }
            String[] f = text.split("\t", -1);
            kinds.merge(f[0], 1, Integer::sum);
            String name = f[1];
            switch (f[0]) {
                case "display":
                    displays.put(name, new EdgesShape.Display(Integer.parseInt(f[2]), Integer.parseInt(f[3]), Integer.parseInt(f[4])));
                    break;
                case "canon": {
                    EdgesRequest.Parsed p = EdgesRequest.parse(line(f[2]));
                    check(p.error == null, name + " parses");
                    same(f[3], p.canonical(), name + " canonical");
                    same(f[4], p.digest(), name + " digest");
                    same(f[3].equals("off"), p.isOff(), name + " off");
                    break;
                }
                case "shape":
                case "range": {
                    EdgesRequest.Parsed p = EdgesRequest.parse(line(f[3]));
                    check(p.error == null, name + " parses");
                    same(f[4], p.canonical(), name + " canonical");
                    same(f[5], p.digest(), name + " digest");
                    EdgesShape.Display d = displays.get(f[2]);
                    check(d != null, name + " names a display");
                    if (f[0].equals("range")) {
                        same("refused:range", f[6], name + " fixture state");
                        check(!EdgesShape.legal(p.body, d), name + " is refused on " + f[2]);
                        break;
                    }
                    if (p.body == null) {
                        same("-", f[6], name + " has no string");
                        same("-", f[7], name + " has no values");
                        break;
                    }
                    check(EdgesShape.legal(p.body, d), name + " is accepted on " + f[2]);
                    EdgesShape.Shape shape = EdgesShape.build(p.body, d);
                    check(shape != null, name + " builds");
                    same(f[6].equals("-") ? "" : f[6], shape.cutout, name + " string");
                    same(f[7], shape.radiusTop + "," + shape.radiusBottom + "," + shape.padding, name + " values");
                    // The string, read back as the framework reads it, gives exactly the bounds the verifier requires.
                    Map<String, int[]> bounds = readBack(shape.cutout, d.width, d.height);
                    same(shape.top == null ? null : Arrays.toString(shape.top), bounds.get("top") == null ? null : Arrays.toString(bounds.get("top")), name + " top bounds");
                    same(shape.bottom == null ? null : Arrays.toString(shape.bottom), bounds.get("bottom") == null ? null : Arrays.toString(bounds.get("bottom")), name + " bottom bounds");
                    break;
                }
                case "syntax": {
                    EdgesRequest.Parsed p = EdgesRequest.parse(f[2]);
                    check(p.error != null, name + " is refused");
                    same(f[3], EdgesRequest.answer(p.id, p.generation, null, p.error), name + " answer");
                    break;
                }
                case "request": {
                    EdgesRequest.Parsed p = EdgesRequest.parse(f[2]);
                    check(p.error == null, name + " parses");
                    same(f[3], p.id, name + " id");
                    same(f[4], Integer.toString(p.generation), name + " generation");
                    same(f[5], Character.toString(p.mode), name + " mode");
                    same(f[6], p.canonical(), name + " canonical");
                    same(f[7], p.digest(), name + " digest");
                    // The host encodes exactly this line from the fields.
                    same(f[2], "v=1 n=" + p.id + " g=" + p.generation + " m=" + p.mode + " " + p.canonical(), name + " encoding");
                    check(f[2].getBytes(StandardCharsets.US_ASCII).length <= EdgesRequest.MAXIMUM_LINE, name + " within the cap");
                    break;
                }
                case "answer": {
                    String id = f[2].equals("-") ? null : f[2];
                    int generation = f[3].equals("-") ? -1 : Integer.parseInt(f[3]);
                    String digest = f[4].equals("-") ? null : f[4];
                    same(f[6], EdgesRequest.answer(id, generation, digest, f[5]), name + " line");
                    check(f[6].length() <= 64, name + " within 64 bytes");
                    break;
                }
                case "boot":
                    bootRow(f, displays);
                    break;
                default:
                    throw new AssertionError("unknown kind " + f[0]);
            }
        }
        for (String kind : new String[] {"display", "canon", "shape", "range", "syntax", "request", "answer", "boot"}) {
            check(kinds.getOrDefault(kind, 0) > 0, "the fixture has " + kind + " vectors");
        }
        System.out.println("fixture: " + kinds);
    }

    private static void grammar() {
        // What a tab-separated ASCII fixture cannot hold.
        for (String bad : new String[] {"", " ", "v=1 n=3f9a01c2 g=1 m=a off ", " v=1 n=3f9a01c2 g=1 m=a off",
                "v=1\tn=3f9a01c2 g=1 m=a off", "v=1 n=3f9a01c2 g=1 m=a off\n", "v=1 n=3f9a01c2 g=1 m=a off\r",
                "v=1 n=3f9a01c2 g=1 m=a top=\u0660,28,189,73 bottom=- rt=1 rb=1 pad=1",
                "v=1 n=3f9a01c2 g=1 m=a top=- bottom=- rt=\u0661 rb=1 pad=1",
                "v=1 n=3f9a01c2 g=\u0661 m=a off", "v=1 n=3f9a01c2 g=1 m=a top=- bottom=- rt=1 rb=1 pad=1\u00e9",
                "v=1 n=3f9a01c2 g=1 m=a top=- bottom=- rt=1 rb=1 pad=1\u0000", "v=1 n=3f9a01c2 g=1 m=a "}) {
            EdgesRequest.Parsed p = EdgesRequest.parse(bad);
            check(EdgesRequest.REFUSED_SYNTAX.equals(p.error), "refused as syntax: " + bad.replace("\n", "\\n").replace("\t", "\\t"));
        }
        same(EdgesRequest.REFUSED_SYNTAX, EdgesRequest.parse(null).error, "null");
        // A bad character after a valid id and generation still answers with them, except a non-ASCII byte, which
        // makes the whole line untrusted: nothing is echoed.
        EdgesRequest.Parsed trailing = EdgesRequest.parse("v=1 n=3f9a01c2 g=1 m=a off ");
        same("3f9a01c2", trailing.id, "trailing space echoes the id");
        same(1, trailing.generation, "trailing space echoes the generation");
        EdgesRequest.Parsed nonAscii = EdgesRequest.parse("v=1 n=3f9a01c2 g=1 m=a top=\u0660,28,189,73 bottom=- rt=1 rb=1 pad=1");
        check(nonAscii.id == null && nonAscii.generation < 0, "a non-ASCII character echoes nothing");
        // The length cap: no line of the grammar is longer than 104 bytes, so the cap only stops a line that is not one;
        // an unknown version is read before the cap.
        String longest = "v=1 n=ffffffff g=99999 m=a top=r:-99999,99999,99999,99999 bottom=99999,99999 rt=99999 rb=99999 pad=99999";
        check(longest.length() == 104 && EdgesRequest.parse(longest).error == null, "the longest line of the grammar is 104 bytes");
        String long117 = "v=1 n=3f9a01c2 g=1 m=a off" + " ".repeat(117 - 26);
        same(117, long117.length(), "a line of 117 bytes");
        check(EdgesRequest.REFUSED_SYNTAX.equals(EdgesRequest.parse(long117).error), "117 bytes are refused");
        check(EdgesRequest.parse(long117).id == null, "a line over the cap echoes nothing");
        same(EdgesRequest.REFUSED_VERSION, EdgesRequest.parse("v=2 " + "x".repeat(300)).error, "an unknown version is refused before the cap");
        // The numbers: five digits, a sign only on x.
        check(EdgesRequest.parse(line("top=-99999,0,1,1 bottom=- rt=99999 rb=0 pad=0")).error == null, "five digits");
        check(EdgesRequest.parse(line("top=-100000,0,1,1 bottom=- rt=0 rb=0 pad=0")).error != null, "six digits");
        // Overflow is refused as range, never thrown.
        EdgesRequest.Parsed big = EdgesRequest.parse(line("top=99999,99999,99999,99999 bottom=99999,99999 rt=99999 rb=99999 pad=99999"));
        check(big.error == null, "the largest numbers parse");
        check(!EdgesShape.legal(big.body, new EdgesShape.Display(Integer.MAX_VALUE, Integer.MAX_VALUE, 320)),
                "the largest numbers on the largest display are refused, not thrown");
        check(!EdgesShape.legal(big.body, new EdgesShape.Display(Integer.MAX_VALUE, Integer.MAX_VALUE - 1, 1)),
                "an overflow on a tall display is refused");
        // Checklist 9: the order of the fields is fixed.
        check(EdgesRequest.parse("v=1 n=3f9a01c2 m=a g=1 off").error != null, "fields out of order");
    }

    private static void rooms() {
        EdgesShape.Display phone = new EdgesShape.Display(800, 1600, 320);
        // Review R3: a full-width piece, and 400 px of padding on each side of a small piece.
        check(!EdgesShape.legal(EdgesRequest.parse(line("top=0,0,800,10 bottom=- rt=0 rb=0 pad=0")).body, phone), "a full-width piece");
        check(!EdgesShape.legal(EdgesRequest.parse(line("top=0,0,100,10 bottom=- rt=400 rb=400 pad=400")).body, phone),
                "400 px of padding on each side of a small piece");
        check(EdgesShape.legal(EdgesRequest.parse(line("top=0,0,100,10 bottom=- rt=400 rb=400 pad=0")).body, phone), "the same radii with no padding");
        // A piece on one edge keeps half the width on the other side, after the padding.
        check(EdgesShape.legal(EdgesRequest.parse(line("top=r:0,0,300,10 bottom=- rt=0 rb=0 pad=0")).body, phone), "400 px open beside an edge piece");
        check(!EdgesShape.legal(EdgesRequest.parse(line("top=r:0,0,401,10 bottom=- rt=0 rb=0 pad=0")).body, phone), "399 px open beside an edge piece");
        check(EdgesShape.legal(EdgesRequest.parse(line("top=r:0,0,300,10 bottom=- rt=100 rb=100 pad=100")).body, phone), "padding of 100 beside an edge piece");
        check(!EdgesShape.legal(EdgesRequest.parse(line("top=r:0,0,300,10 bottom=- rt=101 rb=101 pad=101")).body, phone), "padding counts beside an edge piece");
        // Review R1: with no piece the status bar keeps half the width between the corner paddings, with a band too.
        check(!EdgesShape.legal(EdgesRequest.parse(line("top=- bottom=- rt=400 rb=400 pad=400")).body, phone), "padding that fills the bar, no piece");
        check(!EdgesShape.legal(EdgesRequest.parse(line("top=- bottom=322,68 rt=400 rb=400 pad=400")).body, phone), "padding that fills the bar, a band only");
        check(!EdgesShape.legal(EdgesRequest.parse(line("top=- bottom=- rt=400 rb=400 pad=201")).body, phone), "a padding of 201 leaves 398");
        check(EdgesShape.legal(EdgesRequest.parse(line("top=- bottom=- rt=400 rb=400 pad=200")).body, phone), "a padding of 200 leaves half");
        check(EdgesShape.legal(EdgesRequest.parse(line("top=- bottom=322,68 rt=400 rb=400 pad=200")).body, phone), "and with a band");
        check(EdgesShape.legal(EdgesRequest.parse(line("top=- bottom=- rt=0 rb=0 pad=0")).body, phone), "no radius, no padding");
        // The navigation bar keeps three quarters of the height.
        check(EdgesShape.legal(EdgesRequest.parse(line("top=0,0,300,300 bottom=100,100 rt=0 rb=0 pad=0")).body, phone), "the piece and the band take a quarter of the height");
        check(!EdgesShape.legal(EdgesRequest.parse(line("top=0,0,301,301 bottom=100,100 rt=0 rb=0 pad=0")).body, phone), "a little more than a quarter");
    }

    private static void scaling() {
        // A display that lists a second, larger mode of the same shape: the string is in the larger mode's pixels, and
        // the framework scales it down. Every edge is rounded outward, so the scaled bounds contain the required ones.
        EdgesShape.Display scaled = new EdgesShape.Display(400, 872, 320, 600, 1308);
        check(scaled.proportional() && !scaled.singleMode(), "a proportional display of two modes");
        EdgesRequest.Parsed p = EdgesRequest.parse(line("top=0,14,95,37 bottom=157,34 rt=62 rb=62 pad=19"));
        check(EdgesShape.legal(p.body, scaled), "legal on the scaled display");
        EdgesShape.Shape shape = EdgesShape.build(p.body, scaled);
        check(shape != null, "builds on the scaled display");
        Map<String, int[]> big = readBack(shape.cutout, scaled.maxWidth, scaled.maxHeight);
        for (String piece : new String[] {"top", "bottom"}) {
            int[] need = "top".equals(piece) ? shape.top : shape.bottom;
            int[] max = big.get(piece);
            double ratio = (double) scaled.width / scaled.maxWidth;
            for (int side = 0; side < 4; side++) {
                double scaledEdge = max[side] * ratio;
                boolean low = side < 2;
                check(low ? scaledEdge <= need[side] + 1e-9 : scaledEdge >= need[side] - 1e-9,
                        piece + " side " + side + " scaled " + scaledEdge + " contains " + need[side]);
                check(Math.abs(scaledEdge - need[side]) < 1.0 + 1e-9, piece + " side " + side + " is within a pixel of what is required");
            }
        }
        same(93, shape.radiusTop, "the radius is divided by the ratio: 62 / (2/3)");
        same(19, shape.padding, "the padding is not scaled");
        same(62, shape.bodyRadiusTop, "the body's radius is what the display must show");
        // Modes that are not of one shape cannot be told: no string.
        EdgesShape.Display crooked = new EdgesShape.Display(400, 872, 320, 600, 1400);
        check(!crooked.proportional() && EdgesShape.build(p.body, crooked) == null, "no string for modes of two shapes");
        // A mode larger than the largest is not proportional either.
        check(!new EdgesShape.Display(900, 1800, 320, 800, 1600).proportional(), "a mode above the largest");
    }

    private static void widening() {
        // A centred piece or band that differs from the display by an odd number of pixels is one pixel wider, so that
        // every edge is a whole pixel; an anchored piece is exact.
        EdgesShape.Display odd = new EdgesShape.Display(393, 852, 160);
        EdgesShape.Shape widened = EdgesShape.build(EdgesRequest.parse(line("top=0,14,96,37 bottom=158,34 rt=0 rb=0 pad=0")).body, odd);
        same("[148, 14, 245, 51]", Arrays.toString(widened.top), "an even width on an odd display is widened to 97");
        same(159, widened.bottom[2] - widened.bottom[0], "the band is widened to 159");
        EdgesShape.Shape exact = EdgesShape.build(EdgesRequest.parse(line("top=r:3,0,96,37 bottom=- rt=0 rb=0 pad=0")).body, odd);
        same(96, exact.top[2] - exact.top[0], "an anchored piece is exact");
        same(393 - 3, exact.top[2], "its right edge is 3 from the display's");
    }

    private static void bareCommands() {
        // What an Android 17 guest answered for these strings (the parser probe's rows of the guest run): a command
        // letter with no numbers is an empty command, so the complete top piece stays and the band is a point. The
        // helper never writes one: every command of its one template carries its numbers, Z apart.
        String half = "M -10,0 H 10 V 30 H -10 Z @bottom M 1,1 H";
        Map<String, int[]> read = readBack(half, 804, 1748);
        same("[392, 0, 412, 30]", Arrays.toString(read.get("top")), "the complete piece before a bare letter stays");
        check(!read.containsKey("bottom"), "a piece that is one point has no bounds");
        same(Arrays.toString(read.get("top")), Arrays.toString(readBack("M -10,0 H 10 V 30 H -10 Z @bottom M 1,1", 804, 1748).get("top")),
                "the string reads as it does without the letter");
        Map<String, int[]> left = readBack("M -10,0 H 10 V 30 H -10 Z @left @bottom M 4,4 V", 804, 1748);
        check(left.containsKey("top") && !left.containsKey("bottom"), "a bare V after the band's point changes nothing");
        check(readBack("M 0,0 H 10 V", 804, 1748).isEmpty(), "a piece with no area is no piece");
        check(readBack("Q", 804, 1748).isEmpty(), "a lone letter is no piece and no failure");
    }

    public static void main(String[] args) throws IOException {
        fixture(System.getProperty("edges.golden"));
        bareCommands();
        grammar();
        rooms();
        scaling();
        widening();
        System.out.println(checks + " checks");
        System.out.println("PASS");
    }
}
