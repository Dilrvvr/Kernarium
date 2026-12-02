// SPDX-License-Identifier: GPL-2.0-or-later
package com.kernarium.media;

import java.io.ByteArrayInputStream;
import java.nio.charset.StandardCharsets;
import java.util.List;
import java.util.Map;
import java.util.Random;

/** The tool's frames against the golden file, and the tool's reading of the host's frames. */
public final class FrameCodecTest {
    private FrameCodecTest() {}

    public static void main(String[] args) throws Exception {
        List<Golden.Vector> vectors = Golden.read();
        int counted = 0;
        for (Golden.Vector vector : vectors) {
            String name = vector.name;
            if (name.equals("hello")) {
                Check.bytes(vector.bytes, Frames.hello(Integer.parseInt(vector.field("version"))), name);
                Check.equal(vector.fields, FrameDecoder.decode(vector.bytes, 1), name + " decodes");
            } else if (name.startsWith("now-")) {
                nowVector(vector);
            } else if (name.startsWith("artwork-")) {
                long id = Long.parseLong(vector.field("id"));
                int width = Integer.parseInt(vector.field("width"));
                int height = Integer.parseInt(vector.field("height"));
                byte[] pixels = java.util.Arrays.copyOfRange(vector.bytes, 16, vector.bytes.length);
                Check.bytes(vector.bytes, Frames.artwork(id, width, height, pixels), name);
                Check.equal(vector.fields, FrameDecoder.decode(vector.bytes, 1), name + " decodes");
            } else if (name.startsWith("prefix-artwork-")) {
                byte[] frame = Frames.artwork(4294967295L, 512, 512, new byte[512 * 512 * 4]);
                Check.equal(Integer.parseInt(vector.field("total")), frame.length, name + " total");
                Check.bytes(vector.bytes, java.util.Arrays.copyOf(frame, 16), name);
                Check.equal(Protocol.MAX_ARTWORK_PAYLOAD, frame.length - 8, name + " is the bound");
                Check.equal(vector.fields.size(), 1, name);
            } else if (name.startsWith("result-")) {
                Check.bytes(vector.bytes, Frames.result(Long.parseLong(vector.field("id")),
                        Integer.parseInt(vector.field("status"))), name);
                Check.equal(vector.fields, FrameDecoder.decode(vector.bytes, 1), name + " decodes");
            } else if (name.startsWith("command-")) {
                commandVector(vector);
            } else if (name.startsWith("cut-")) {
                String units = vector.field("units");
                StringBuilder text = new StringBuilder();
                if (!units.equals("-")) {
                    for (int i = 0; i < units.length(); i += 4) {
                        text.append((char) Integer.parseInt(units.substring(i, i + 4), 16));
                    }
                }
                Check.bytes(vector.bytes, Utf8.cut(text, Integer.parseInt(vector.field("max"))), name);
            } else if (name.startsWith("skip-")) {
                ByteArrayInputStream stream = new ByteArrayInputStream(vector.bytes);
                FrameReader.Frame frame = FrameReader.read(stream);
                Check.isTrue(frame != null && frame.type != Protocol.COMMAND, name + " is read and is no command");
                Check.isTrue(FrameReader.read(stream) == null, name + " is the whole stream");
            } else if (name.startsWith("refuse-tool-")) {
                try {
                    FrameReader.Frame frame = FrameReader.read(new ByteArrayInputStream(vector.bytes));
                    if (frame != null && frame.type == Protocol.COMMAND) {
                        FrameReader.parseCommand(frame.payload);
                    }
                    throw new AssertionError(name + ": the tool took the bytes");
                } catch (ProtocolException problem) {
                    counted++;
                    // A length over the bound is refused for that, before any payload is read or waited for.
                    boolean over = name.equals("refuse-tool-oversize") || name.equals("refuse-tool-oversize-unknown")
                            || name.equals("refuse-tool-huge-length");
                    Check.equal(over, problem.getMessage().startsWith("a payload of"), name + " is refused for the right reason: "
                            + problem.getMessage());
                    counted--;
                }
            } else if (name.startsWith("refuse-host-")) {
                Check.throwsA(ProtocolException.class, () -> FrameDecoder.decode(vector.bytes, 1), name);
            } else {
                throw new AssertionError("a vector of a kind that the test does not know: " + name);
            }
            counted++;
        }
        Check.isTrue(counted >= 60, "the golden file has its vectors: " + counted);
        roundTrips();
        Check.pass("FrameCodecTest");
    }

    private static void nowVector(Golden.Vector vector) throws Exception {
        String name = vector.name;
        long serial = Long.parseLong(vector.field("serial"));
        if (vector.field("present").equals("0")) {
            Check.bytes(vector.bytes, Frames.nowAbsent(serial), name);
        } else {
            Snapshot snapshot = new Snapshot(vector.field("package"), Integer.parseInt(vector.field("state")),
                    Long.parseLong(vector.field("position")), Float.parseFloat(vector.field("speed")),
                    Long.parseUnsignedLong(vector.field("actions")), Integer.parseInt(vector.field("usage")),
                    Integer.parseInt(vector.field("content")), Integer.parseInt(vector.field("type")),
                    vector.text("title"), vector.text("artist"), vector.text("album"),
                    Long.parseLong(vector.field("duration")), null, null);
            Check.bytes(vector.bytes, Frames.now(serial, snapshot, Long.parseLong(vector.field("artwork"))), name);
        }
        Map<String, String> decoded = FrameDecoder.decode(vector.bytes, 1);
        Check.equal(vector.fields.keySet(), decoded.keySet(), name + " fields");
        for (Map.Entry<String, String> entry : vector.fields.entrySet()) {
            if (entry.getKey().equals("speed")) {
                Check.equal(Float.parseFloat(entry.getValue()), Float.parseFloat(decoded.get("speed")), name + " speed");
            } else {
                Check.equal(entry.getValue(), decoded.get(entry.getKey()), name + " " + entry.getKey());
            }
        }
    }

    private static void commandVector(Golden.Vector vector) throws Exception {
        String name = vector.name;
        FrameReader.Frame frame = FrameReader.read(new ByteArrayInputStream(vector.bytes));
        Check.isTrue(frame != null && frame.type == Protocol.COMMAND, name + " is a COMMAND frame");
        Command command = FrameReader.parseCommand(frame.payload);
        Check.equal(Long.parseLong(vector.field("id")), command.id, name + " id");
        Check.equal(Integer.parseInt(vector.field("op")), command.op, name + " op");
        Check.equal(Long.parseLong(vector.field("arg")), command.argumentMs, name + " argument");
        Check.equal(vector.field("package"), command.packageName, name + " package");
        Check.equal(null, FrameReader.read(new ByteArrayInputStream(new byte[0])), "an empty stream has no frame");
    }

    /** Random snapshots go out in frames that the model of the host decodes to the same fields. */
    private static void roundTrips() throws Exception {
        Random random = new Random(20261125);
        String[] packages = {"a", "org.lineageos.twelve", "com.example.app_2.x9", "_p._q"};
        for (int i = 0; i < 400; i++) {
            StringBuilder title = new StringBuilder();
            int units = random.nextInt(40);
            for (int u = 0; u < units; u++) {
                title.append((char) (random.nextInt(8) == 0 ? 0xD800 + random.nextInt(0x800) : 32 + random.nextInt(0x3000)));
            }
            Snapshot snapshot = new Snapshot(packages[random.nextInt(packages.length)], random.nextInt(14) - 1,
                    random.nextInt(3) == 0 ? -1 : random.nextLong() >>> random.nextInt(63), random.nextFloat() * 40 - 20,
                    random.nextLong(), random.nextInt(70000) - 1, random.nextInt(70000) - 1, random.nextInt(5) - 1,
                    title, random.nextBoolean() ? title.reverse() : null, "", random.nextLong() >> random.nextInt(63),
                    null, null);
            byte[] frame = Frames.now(random.nextInt() & 0xFFFFFFFFL, snapshot, random.nextInt() & 0xFFFFFFFFL);
            Map<String, String> fields = FrameDecoder.decode(frame, 1);
            Check.equal(snapshot.packageName, fields.get("package"), "round trip package");
            Check.equal(String.valueOf(snapshot.state), fields.get("state"), "round trip state");
            Check.equal(String.valueOf(snapshot.durationMs), fields.get("duration"), "round trip duration");
            Check.equal(snapshot.title.length == 0 ? "-" : Check.fullHex(snapshot.title), fields.get("title"),
                    "round trip title");
            Check.isTrue(frame.length - 8 <= Protocol.MAX_PAYLOAD, "a NOW stays within the bound");
            new String(snapshot.title, StandardCharsets.UTF_8);
        }
    }
}
