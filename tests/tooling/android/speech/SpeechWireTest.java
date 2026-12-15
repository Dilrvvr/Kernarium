// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.speech;

import java.io.ByteArrayInputStream;
import java.io.EOFException;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HexFormat;
import java.util.List;
import java.util.Locale;
import java.util.Map;

final class SpeechWireTest {
    private static final HexFormat HEX = HexFormat.of();
    private record Vector(byte[] bytes, boolean fromHost) {}

    private static void legacyLanguageCodes() {
        for (String[] pair : List.of(new String[] {"iw", "he"}, new String[] {"in", "id"},
                new String[] {"ji", "yi"})) {
            check(SpeechWire.canonicalLanguage(pair[0]).equals(pair[1]), "legacy language code survived");
            check(SpeechWire.languageTag(java.util.Locale.forLanguageTag(pair[0] + "-US")).equals(pair[1] + "-US"),
                    "legacy locale was not reduced to the modern wire tag");
        }
    }

    public static void main(String[] args) throws Exception {
        legacyLanguageCodes();
        var frames = new HashMap<String, byte[]>();
        var kinds = new HashMap<String, Integer>();
        var streams = new HashMap<String, Vector>();
        int positives = 0;
        int rejects = 0;
        int refusals = 0;
        int streamCount = 0;
        for (String line : Files.readAllLines(Path.of(args[0]))) {
            if (line.startsWith("kind ")) {
                String[] fields = line.split(" ");
                kinds.put(fields[1], Integer.decode(fields[2]));
            } else if (line.startsWith("frame ")) {
                String[] fields = line.substring(6).split(": ", 2);
                check(frames.put(fields[0], HEX.parseHex(fields[1])) == null, "duplicate frame");
            } else if (line.startsWith("expect ")) {
                String[] fields = line.substring(7).split(": ", 2);
                byte[] wire = frames.remove(fields[0]);
                check(wire != null, "expect without a frame");
                positive(fields[0], wire, fields[1], kinds);
                positives++;
            } else if (line.startsWith("reject ")) {
                String[] parts = line.split(": ", 2);
                String[] fields = parts[0].split(" ");
                reject(fields[1], HEX.parseHex(parts[1]), fields[2].equals("by=guest"),
                        fields[3].substring("reason=".length()));
                rejects++;
            } else if (line.startsWith("refuse ")) {
                String[] parts = line.split(": ", 2);
                String[] fields = parts[0].split(" ");
                var frame = SpeechWire.read(new ByteArrayInputStream(HEX.parseHex(parts[1])), false);
                check(fields[2].equals("reason=bounds") && frame.body() instanceof SpeechWire.Speak speak
                        && !SpeechWire.validSpeak(speak), "not refused for bounds: " + fields[1]);
                refusals++;
            } else if (line.startsWith("stream ")) {
                String[] parts = line.split(": ", 2);
                String[] fields = parts[0].split(" ");
                check(streams.put(fields[1], new Vector(HEX.parseHex(parts[1]), fields[2].equals("by=guest"))) == null,
                        "duplicate stream");
            } else if (line.startsWith("expect-stream ")) {
                String[] parts = line.substring("expect-stream ".length()).split(": ", 2);
                Vector stream = streams.remove(parts[0]);
                check(stream != null, "expectation without stream");
                var input = new ByteArrayInputStream(stream.bytes());
                for (String expected : parts[1].split(" \\| ")) {
                    int start = stream.bytes().length - input.available();
                    var frame = SpeechWire.read(input, stream.fromHost());
                    byte[] packet = Arrays.copyOfRange(stream.bytes(), start, stream.bytes().length - input.available());
                    checkFrame(parts[0], packet, expected, kinds, frame);
                }
                check(input.available() == 0, "unread bytes in " + parts[0]);
                streamCount++;
            }
        }
        check(kinds.size() == SpeechWire.Kind.values().length && frames.isEmpty() && streams.isEmpty()
                && positives >= 84 && rejects >= 57 && refusals >= 18 && streamCount >= 2, "incomplete golden fixture");
        prefixErrors();
        fragmentedStream();
        tags();
        System.out.println("PASS speech wire: " + positives + " frames, " + rejects + " rejects, " + refusals
                + " refusals, " + streamCount + " streams and framing bounds");
    }

    private static void positive(String name, byte[] wire, String expectation, Map<String, Integer> kinds)
            throws Exception {
        boolean fromHost = (wire[9] & 0x80) != 0;
        try (var input = new ByteArrayInputStream(wire)) {
            SpeechWire.Frame actual = SpeechWire.read(input, fromHost);
            check(SpeechWire.read(input, fromHost) == null, name + " left bytes in the stream");
            checkFrame(name, wire, expectation, kinds, actual);
        } catch (IOException invalid) {
            throw new AssertionError(name + " did not decode", invalid);
        }
    }

    private static void checkFrame(String name, byte[] wire, String expectation, Map<String, Integer> kinds,
            SpeechWire.Frame actual) {
        check(actual != null, name + " yielded no frame");
        if (expectation.equals("skip")) {
            check(actual.header().kind() == null, name + " was treated as a known kind");
            return;
        }
        String[] fields = expectation.split(" ");
        var expected = new HashMap<String, String>();
        for (int index = 1; index < fields.length; index++) {
            String[] field = fields[index].split("=", 2);
            expected.put(field[0], field[1]);
        }
        var header = new SpeechWire.Header(kinds.get(fields[0]), number(expected, "generation"),
                number(expected, "request"), number(expected, "chunk"));
        SpeechWire.Body body = expectedBody(fields[0], expected);
        check(expected.isEmpty(), name + " has unchecked fields");
        var frame = new SpeechWire.Frame(header, body);
        check(Arrays.equals(wire, SpeechWire.encode(frame)), name + " expected fields do not encode to the vector");
        check(actual.header().equals(header) && actual.body().getClass() == body.getClass(),
                name + " decoded the wrong header or kind");
        check(Arrays.equals(SpeechWire.encode(actual), wire), name + " did not round-trip");
        if (actual.body() instanceof SpeechWire.Speak speak && !name.endsWith("_rate9")) {
            check(SpeechWire.validSpeak(speak), name + " unexpectedly breaks SPEAK bounds");
        }
    }

    private static SpeechWire.Body expectedBody(String kind, Map<String, String> fields) {
        return switch (kind) {
            case "HELLO_G", "HELLO_H" -> {
                int major = integer(fields, "major");
                int minor = integer(fields, "minor");
                if (major != 1) {
                    yield new SpeechWire.ForeignHello(major, minor, HEX.parseHex(fields.remove("rest")));
                }
                if (kind.equals("HELLO_G")) {
                    yield new SpeechWire.HelloGuest(major, minor, number(fields, "window"));
                }
                yield new SpeechWire.HelloHost(major, minor, number(fields, "sample-rate"),
                        integer(fields, "channels"), integer(fields, "encoding"), 0);
            }
            case "SPEAK" -> new SpeechWire.Speak(integer(fields, "rate"), integer(fields, "pitch"),
                    fields.remove("tag").getBytes(StandardCharsets.US_ASCII), HEX.parseHex(fields.remove("text")));
            case "STOP" -> new SpeechWire.Stop();
            case "CREDIT" -> new SpeechWire.Credit(Long.parseUnsignedLong(fields.remove("consumed")));
            case "PREWARM", "VOICES" -> {
                String tags = fields.remove("tags");
                yield new SpeechWire.Tags(tags.equals("-") ? List.of() : List.of(tags.split(",")));
            }
            case "READER" -> new SpeechWire.Reader(integer(fields, "on"));
            case "AVAIL" -> new SpeechWire.Availability(
                    choice(fields, "state", "off", "on"), choice(fields, "reason", "none", "memory", "recording", "version"));
            case "ACK" -> {
                int result = choice(fields, "result", "accepted", "refused");
                int detail = result == 0
                        ? choice(fields, "class", "warm", "cold", "after-stop", "cold-after-stop")
                        : choice(fields, "reason", "", "novoice", "busy", "limit", "bounds", "unavailable");
                yield new SpeechWire.Ack(result, detail);
            }
            case "PCM" -> new SpeechWire.Samples(HEX.parseHex(fields.remove("samples")));
            case "RANGE" -> new SpeechWire.Range(number(fields, "text-start"), number(fields, "text-end"),
                    number(fields, "start-sample"));
            case "DONE" -> new SpeechWire.Done(
                    choice(fields, "outcome", "complete", "stopped", "truncated", "failed"),
                    number(fields, "sent-samples"));
            default -> throw new AssertionError("unsupported golden kind " + kind);
        };
    }

    private static void prefixErrors() throws Exception {
        var frame = new SpeechWire.Frame(new SpeechWire.Header(SpeechWire.Kind.PCM, 7, 1, 1),
                new SpeechWire.Samples(new byte[2]));
        byte[] valid = SpeechWire.encode(frame);
        for (int end : new int[] {1, 4, valid.length - 1}) {
            try {
                SpeechWire.read(new ByteArrayInputStream(valid, 0, end), true);
                throw new AssertionError("partial frame was accepted");
            } catch (EOFException expected) {
                // A truncated stream is not a valid complete frame.
            }
        }
        invalid(new byte[] {-1, -1, -1, -1}, "length");
        invalid(new byte[] {19, 0, 0, 0}, "length");
        byte[] flagged = valid.clone();
        flagged[10] = 1;
        invalid(flagged, "flags");
    }

    private static void fragmentedStream() throws Exception {
        byte[] opaque = SpeechWire.encode(new SpeechWire.Frame(new SpeechWire.Header(0xff, 7, 0, 0),
                new SpeechWire.Samples(new byte[3])));
        byte[] done = SpeechWire.encode(new SpeechWire.Frame(new SpeechWire.Header(SpeechWire.Kind.DONE, 7, 2, 1),
                new SpeechWire.Done(0, 32)));
        byte[] both = ByteBuffer.allocate(opaque.length + done.length).put(opaque).put(done).array();
        for (int cut = 0; cut <= both.length; cut++) {
            var input = new SpeechWire.FrameInput();
            var received = new ArrayList<SpeechWire.Frame>();
            input.accept(ByteBuffer.wrap(both, 0, cut), bytes -> received.add(SpeechWire.decode(bytes, true)));
            check(input.partial() == (cut != 0 && cut != opaque.length && cut != both.length),
                    "wrong partial frame state");
            input.accept(ByteBuffer.wrap(both, cut, both.length - cut), bytes -> received.add(SpeechWire.decode(bytes, true)));
            check(!input.partial() && received.size() == 2 && received.get(0).header().kind() == null,
                    "unknown frame lost stream alignment");
            check(Arrays.equals(SpeechWire.encode(received.get(1)), done), "wrong frame after an unknown kind");
        }
    }

    private static void tags() {
        check("en-GB".equals(SpeechWire.languageTag(Locale.forLanguageTag("en-GB-u-sd-gbsct"))),
                "a locale extension reached the wire");
        check("sr-Latn-RS".equals(SpeechWire.languageTag(Locale.forLanguageTag("sr-Latn-RS"))),
                "script or region lost from the wire tag");
        check("ar-001".equals(SpeechWire.languageTag(Locale.forLanguageTag("ar-001"))),
                "numeric region lost from the wire tag");
        check(SpeechWire.languageTag(Locale.ROOT) == null, "missing language accepted");
    }

    private static void invalid(byte[] wire, String reason) throws Exception {
        reject("framing bound", wire, true, reason);
    }

    private static void reject(String name, byte[] wire, boolean fromHost, String reason) throws Exception {
        try {
            SpeechWire.read(new ByteArrayInputStream(wire), fromHost);
            throw new AssertionError(name + " invalid frame accepted");
        } catch (SpeechWire.InvalidFrame expected) {
            check(expected.getMessage().equals(reason), name + " wrong framing error: " + expected.getMessage());
        } catch (EOFException incomplete) {
            check(reason.equals("deadline"), name + " has incomplete framing");
        }
    }

    private static long number(Map<String, String> fields, String key) {
        return Long.parseLong(fields.remove(key));
    }

    private static int integer(Map<String, String> fields, String key) {
        return Math.toIntExact(number(fields, key));
    }

    private static int choice(Map<String, String> fields, String key, String... names) {
        int index = List.of(names).indexOf(fields.remove(key));
        check(index >= 0, "unrecognized " + key);
        return index;
    }

    private static void check(boolean condition, String message) {
        if (!condition) {
            throw new AssertionError(message);
        }
    }
}
