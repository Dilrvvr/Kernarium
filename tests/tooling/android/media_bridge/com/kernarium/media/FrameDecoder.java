// SPDX-License-Identifier: GPL-2.0-or-later
package com.kernarium.media;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;
import java.util.LinkedHashMap;
import java.util.Map;

/**
 * A model of the host's decoder, written from the golden file's header and not from the tool's
 * code: it takes one whole frame that the tool wrote and returns its fields in the golden
 * file's notation, or refuses it as the host must. The tests hold the tool's frames against it,
 * so that the tool cannot drift from the contract it states.
 */
final class FrameDecoder {
    private FrameDecoder() {}

    /** The fields of a frame; {@code type} is its type, and text is the hex of UTF-8 as in the golden file. */
    static Map<String, String> decode(byte[] frame, int askedVersion) throws ProtocolException {
        if (frame.length < 8 || frame[0] != 'K' || frame[1] != 'M' || frame[3] != 0) {
            throw new ProtocolException("header");
        }
        ByteBuffer header = ByteBuffer.wrap(frame, 4, 4).order(ByteOrder.LITTLE_ENDIAN);
        long length = header.getInt() & 0xFFFFFFFFL;
        int type = frame[2] & 0xFF;
        long bound = type == Protocol.ARTWORK ? 1_048_584L : 16_384L;
        if (length > bound || length != frame.length - 8) {
            throw new ProtocolException("length");
        }
        ByteBuffer p = ByteBuffer.wrap(frame, 8, frame.length - 8).order(ByteOrder.LITTLE_ENDIAN);
        Map<String, String> fields = new LinkedHashMap<>();
        try {
            switch (type) {
                case Protocol.HELLO:
                    need(p, 8);
                    fields.put("version", String.valueOf(p.getShort() & 0xFFFF));
                    fields.put("side", String.valueOf(p.getShort() & 0xFFFF));
                    fields.put("flags", String.valueOf(p.getInt() & 0xFFFFFFFFL));
                    if (!fields.get("version").equals(String.valueOf(askedVersion))) {
                        throw new ProtocolException("hello version");
                    }
                    break;
                case Protocol.NOW:
                    now(p, fields);
                    break;
                case Protocol.ARTWORK:
                    need(p, 8);
                    long id = p.getInt() & 0xFFFFFFFFL;
                    int width = p.getShort() & 0xFFFF;
                    int height = p.getShort() & 0xFFFF;
                    if (id == 0 || width < 1 || width > 512 || height < 1 || height > 512
                            || p.remaining() != width * height * 4) {
                        throw new ProtocolException("artwork");
                    }
                    fields.put("id", String.valueOf(id));
                    fields.put("width", String.valueOf(width));
                    fields.put("height", String.valueOf(height));
                    return fields;
                case Protocol.RESULT:
                    need(p, 5);
                    fields.put("id", String.valueOf(p.getInt() & 0xFFFFFFFFL));
                    int status = p.get() & 0xFF;
                    if (status > 3) {
                        throw new ProtocolException("status");
                    }
                    fields.put("status", String.valueOf(status));
                    break;
                default:
                    throw new ProtocolException("type");
            }
        } catch (java.nio.BufferUnderflowException problem) {
            throw new ProtocolException("short");
        }
        if (p.hasRemaining()) {
            throw new ProtocolException("trailing bytes");
        }
        return fields;
    }

    private static void need(ByteBuffer p, int bytes) throws ProtocolException {
        if (p.remaining() < bytes) {
            throw new ProtocolException("short");
        }
    }

    private static String string(ByteBuffer p, int limit, boolean asPackage) throws ProtocolException {
        need(p, 2);
        int length = p.getShort() & 0xFFFF;
        if (length > limit) {
            throw new ProtocolException("string bound");
        }
        need(p, length);
        byte[] bytes = new byte[length];
        p.get(bytes);
        String text;
        try {
            text = StandardCharsets.UTF_8.newDecoder().onMalformedInput(CodingErrorAction.REPORT)
                    .onUnmappableCharacter(CodingErrorAction.REPORT).decode(ByteBuffer.wrap(bytes)).toString();
        } catch (CharacterCodingException problem) {
            throw new ProtocolException("utf-8");
        }
        if (asPackage && !Protocol.isPackageName(text)) {
            throw new ProtocolException("package");
        }
        return length == 0 ? "-" : Check.fullHex(bytes);
    }

    private static void now(ByteBuffer p, Map<String, String> fields) throws ProtocolException {
        need(p, 5);
        fields.put("serial", String.valueOf(p.getInt() & 0xFFFFFFFFL));
        int present = p.get() & 0xFF;
        if (present > 1) {
            throw new ProtocolException("present");
        }
        fields.put("present", String.valueOf(present));
        if (present == 0) {
            return;
        }
        String packageHex = string(p, 255, true);
        fields.put("package", new String(Check.fromHex(packageHex), StandardCharsets.US_ASCII));
        need(p, 1 + 8 + 4 + 8 + 2 + 2 + 1);
        int state = p.get() & 0xFF;
        long position = p.getLong();
        float speed = p.getFloat();
        long actions = p.getLong();
        int usage = p.getShort() & 0xFFFF;
        int content = p.getShort() & 0xFFFF;
        int type = p.get() & 0xFF;
        if (state > 11 || type > 2 || position < -1 || position > 1_000_000_000_000L
                || Float.isNaN(speed) || Float.isInfinite(speed) || speed < -16f || speed > 16f) {
            throw new ProtocolException("field bound");
        }
        fields.put("state", String.valueOf(state));
        fields.put("position", String.valueOf(position));
        fields.put("speed", String.valueOf(speed));
        fields.put("actions", Long.toUnsignedString(actions));
        fields.put("usage", String.valueOf(usage));
        fields.put("content", String.valueOf(content));
        fields.put("type", String.valueOf(type));
        fields.put("title", string(p, 1024, false));
        fields.put("artist", string(p, 1024, false));
        fields.put("album", string(p, 1024, false));
        need(p, 12);
        long duration = p.getLong();
        if (duration != -1 && (duration < 1 || duration > 1_000_000_000_000L)) {
            throw new ProtocolException("duration");
        }
        fields.put("duration", String.valueOf(duration));
        fields.put("artwork", String.valueOf(p.getInt() & 0xFFFFFFFFL));
    }
}
