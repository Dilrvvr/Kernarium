// SPDX-License-Identifier: Apache-2.0
package com.kernarium.media;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;

/**
 * The frames the tool writes: guest to host. Each method returns the whole frame, header
 * included, so that one write puts one frame on the stream.
 */
final class Frames {
    private Frames() {}

    private static ByteBuffer frame(int type, int payloadBytes) {
        ByteBuffer buffer = ByteBuffer.allocate(Protocol.HEADER_BYTES + payloadBytes).order(ByteOrder.LITTLE_ENDIAN);
        buffer.put((byte) Protocol.MAGIC_0).put((byte) Protocol.MAGIC_1).put((byte) type).put((byte) 0);
        buffer.putInt(payloadBytes);
        return buffer;
    }

    private static void putString(ByteBuffer buffer, byte[] utf8) {
        buffer.putShort((short) utf8.length).put(utf8);
    }

    /** HELLO: the version the host asked for, the longest artwork side, and no flags. */
    static byte[] hello(int version) {
        ByteBuffer buffer = frame(Protocol.HELLO, 8);
        buffer.putShort((short) version).putShort((short) Protocol.MAX_ARTWORK_SIDE).putInt(0);
        return buffer.array();
    }

    /** NOW with no qualifying session. */
    static byte[] nowAbsent(long serial) {
        ByteBuffer buffer = frame(Protocol.NOW, 5);
        buffer.putInt((int) serial).put((byte) 0);
        return buffer.array();
    }

    /** NOW with the whole state of the session; {@code artworkId} is 0 for none. */
    static byte[] now(long serial, Snapshot s, long artworkId) {
        byte[] packageBytes = s.packageName.getBytes(StandardCharsets.US_ASCII);
        int size = 4 + 1 + (2 + packageBytes.length) + 1 + 8 + 4 + 8 + 2 + 2 + 1
                + (2 + s.title.length) + (2 + s.artist.length) + (2 + s.album.length) + 8 + 4;
        ByteBuffer buffer = frame(Protocol.NOW, size);
        buffer.putInt((int) serial).put((byte) 1);
        putString(buffer, packageBytes);
        buffer.put((byte) s.state).putLong(s.positionMs).putFloat(s.speed).putLong(s.actions);
        buffer.putShort((short) s.usage).putShort((short) s.contentType).put((byte) s.playbackType);
        putString(buffer, s.title);
        putString(buffer, s.artist);
        putString(buffer, s.album);
        buffer.putLong(s.durationMs).putInt((int) artworkId);
        return buffer.array();
    }

    /** ARTWORK: straight RGBA, {@code width * height * 4} bytes. */
    static byte[] artwork(long id, int width, int height, byte[] rgba) {
        ByteBuffer buffer = frame(Protocol.ARTWORK, 8 + rgba.length);
        buffer.putInt((int) id).putShort((short) width).putShort((short) height).put(rgba);
        return buffer.array();
    }

    /** RESULT of the command with this id. */
    static byte[] result(long commandId, int status) {
        ByteBuffer buffer = frame(Protocol.RESULT, 5);
        buffer.putInt((int) commandId).put((byte) status);
        return buffer.array();
    }
}
