// SPDX-License-Identifier: GPL-2.0-or-later
package com.android.server.clipboard;

import static com.android.server.clipboard.KernariumClipboardWire.*;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.HashMap;
import java.util.HexFormat;
import java.util.Map;

public final class ClipboardWireTest {
    private static final long EPOCH = 0x1122334455667788L;
    private static final long SESSION = 0x0102030405060708L;
    private static final HexFormat HEX = HexFormat.of();
    private static final Map<String, Integer> KINDS = Map.of(
            "HELLO_H", HELLO_H, "SET", SET, "MARK", MARK, "HELLO_G", HELLO_G,
            "STATE", STATE, "CLIP", CLIP, "NOTICE", NOTICE, "ACK", ACK, "MARK_ECHO", MARK_ECHO);
    private static final Map<String, Integer> FLAGS = Map.of(
            "sensitive", SENSITIVE, "has-html", HTML, "applied", APPLIED, "reconcile", RECONCILE,
            "based", BASED, "deferred", DEFERRED, "release", RELEASE);

    private static void check(boolean ok, String message) {
        if (!ok) {
            throw new AssertionError(message);
        }
    }

    private static Frame decode(byte[] encoded) throws IOException {
        Frame frame = decodeHostHeader(Arrays.copyOf(encoded, HEADER), EPOCH);
        int size = frame.body == null ? 0 : frame.body.length;
        if (size != encoded.length - HEADER) {
            throw new IOException("fixture length");
        }
        if (frame.body != null) {
            System.arraycopy(encoded, HEADER, frame.body, 0, size);
        }
        return frame;
    }

    private static byte[] bytes(Frame frame) {
        byte[] header = frame.header();
        if (frame.body == null) {
            return header;
        }
        return ByteBuffer.allocate(header.length + frame.body.length)
                .put(header).put(frame.body).array();
    }

    private static byte[] body(String plain, String html) {
        return encodeBody(plain, html, utf8Bytes(plain), html == null ? 0 : utf8Bytes(html));
    }

    private static String text(String hex) {
        return hex.equals("-") ? null : new String(HEX.parseHex(hex), StandardCharsets.UTF_8);
    }

    private static void fixture(Path path) throws Exception {
        Map<String, byte[]> frames = new HashMap<>();
        int checked = 0;
        int rejected = 0;
        for (String line : Files.readAllLines(path)) {
            if (line.startsWith("frame ")) {
                String[] parts = line.split(": ", 2);
                frames.put(parts[0].substring(6), HEX.parseHex(parts[1].replace(" ", "")));
            } else if (line.startsWith("expect ")) {
                String[] parts = line.split(": ", 2);
                String name = parts[0].substring(7);
                byte[] encoded = frames.remove(name);
                String[] fields = parts[1].split(" ");
                Map<String, String> values = new HashMap<>();
                for (int index = 1; index < fields.length; ++index) {
                    String[] pair = fields[index].split("=", 2);
                    values.put(pair[0], pair[1]);
                }
                int kind = KINDS.get(fields[0]);
                int flags = 0;
                for (String flag : values.get("flags").split(",")) {
                    flags |= FLAGS.getOrDefault(flag, 0);
                }
                String plain = values.containsKey("plain") ? text(values.get("plain")) : null;
                String html = values.containsKey("html") ? text(values.get("html")) : null;
                Frame frame = new Frame(kind, flags, unsigned(values, "epoch"), unsigned(values, "session"),
                        unsigned(values, "id"), unsigned(values, "ref"), (int) unsigned(values, "elig"),
                        (int) unsigned(values, "clip"), (int) unsigned(values, "reason"),
                        plain == null ? null : body(plain, html));
                check(Arrays.equals(encoded, bytes(frame)), "encode " + name);
                if (kind == HELLO_H || kind == MARK || kind == SET) {
                    Frame decoded = decode(encoded);
                    check(Arrays.equals(encoded, bytes(decoded)), "round-trip " + name);
                    if (kind == SET) {
                        Text content = decodeSet(decoded);
                        check(!content.tooLarge() && content.plain().equals(plain)
                                && java.util.Objects.equals(content.html(), html), "decode " + name);
                    }
                }
                ++checked;
            } else if (line.startsWith("reject ") && line.contains(" by=guest ")) {
                String[] parts = line.split(": ", 2);
                reject(HEX.parseHex(parts[1].replace(" ", "")), parts[0]);
                ++rejected;
            }
        }
        check(frames.isEmpty() && checked > 20 && rejected > 10, "fixture coverage");
        System.out.printf("PASS golden clipboard fixture: %d frames, %d guest rejections%n", checked, rejected);
    }

    private static long unsigned(Map<String, String> values, String key) {
        return Long.parseUnsignedLong(values.get(key));
    }

    private static void reject(byte[] encoded, String name) throws Exception {
        try {
            Frame frame = decode(encoded);
            if (frame.kind == SET) {
                decodeSet(frame);
            }
        } catch (IOException rejected) {
            return;
        }
        throw new AssertionError("accepted " + name);
    }

    private static void guard(String name) {
        switch (name) {
            case "stamp" -> check(KernariumClipboardEligibility.stamp(ELIGIBLE, LOCKED) == LOCKED,
                    "G4 stamped eligible during delayed lock callback");
            case "set" -> check(KernariumClipboardEligibility.setRefusal(
                    ELIGIBLE, LOCKED, false, false, 0, 0, EMPTY) == 4,
                    "G8 applied a SET during delayed lock callback");
            case "unlock" -> {
                check(KernariumClipboardEligibility.stamp(LOCKED, ELIGIBLE) == LOCKED
                        && KernariumClipboardEligibility.setRefusal(
                                LOCKED, ELIGIBLE, false, false, 0, 0, EMPTY) == 4,
                        "live unlock bypassed G14");
                check(KernariumClipboardEligibility.setRefusal(
                        ELIGIBLE, ELIGIBLE, false, false, 0, 0, EMPTY) == 0,
                        "SET remained blocked after G14");
            }
            case "set-order" -> {
                check(KernariumClipboardEligibility.setRefusal(
                        ELIGIBLE, ELIGIBLE, false, true, 2, 3, TEXT) == NEWER, "stale based SET");
                check(KernariumClipboardEligibility.setRefusal(
                        ELIGIBLE, ELIGIBLE, false, true, 2, 3, EMPTY) == 0, "based SET to empty clip");
                check(KernariumClipboardEligibility.setRefusal(
                        ELIGIBLE, ELIGIBLE, true, false, 0, 0, EMPTY) == TOO_LARGE, "SET over cap");
            }
            default -> throw new AssertionError(name);
        }
        System.out.println("PASS clipboard eligibility " + name);
    }

    private static void bounds() throws Exception {
        Frame edge = new Frame(SET, 0, EPOCH, SESSION, 1, 0, 0, 0, 0,
                body("€".repeat(MAX_UNITS), null));
        byte[] encoded = bytes(edge);
        check(encoded.length == 393_264, "exact maximum frame length");
        check(!decodeSet(decode(encoded)).tooLarge(), "maximum SET rejected");
        byte[] over = Arrays.copyOf(encoded, encoded.length + 1);
        ByteBuffer.wrap(over).order(ByteOrder.LITTLE_ENDIAN).putInt(over.length - 4);
        reject(over, "length above cap");
        Frame oversized = new Frame(SET, 0, EPOCH, SESSION, 1, 0, 0, 0, 0,
                body("a".repeat(MAX_UNITS + 1), null));
        check(decodeSet(decode(bytes(oversized))).tooLarge(), "oversized SET must reach G9");
        check(utf8Bytes("\ud800") == -1 && utf8Bytes("\udc00") == -1,
                "unpaired UTF-16 must never be substituted into an outbound CLIP");
        System.out.println("PASS clipboard SET wire and UTF-16 caps");
    }

    public static void main(String[] args) throws Exception {
        if (args.length == 2 && args[0].equals("--guard")) {
            guard(args[1]);
            return;
        }
        for (String name : new String[]{"stamp", "set", "unlock", "set-order"}) {
            guard(name);
        }
        bounds();
        if (args.length == 1) {
            fixture(Path.of(args[0]));
        }
    }
}
