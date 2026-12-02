// SPDX-License-Identifier: Apache-2.0
package com.kernarium.media;

import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;

/**
 * The frames the host writes to the tool's standard input. The host is trusted to follow the
 * protocol, not to be perfect: the tool checks every length before it allocates and ends the
 * stream (a {@link ProtocolException}) on the first byte that the protocol does not allow.
 */
final class FrameReader {
    private FrameReader() {}

    /** One frame: its type and its payload. */
    static final class Frame {
        final int type;
        final byte[] payload;

        Frame(int type, byte[] payload) {
            this.type = type;
            this.payload = payload;
        }
    }

    /**
     * The next frame of a stream, or null at its end between two frames. A frame that is cut short
     * is a {@link ProtocolException}, as are a bad magic, a reserved byte that is not zero and a
     * payload longer than {@link Protocol#MAX_PAYLOAD}.
     */
    static Frame read(InputStream in) throws IOException {
        byte[] header = new byte[Protocol.HEADER_BYTES];
        int got = readUpTo(in, header, 0, header.length);
        if (got == 0) {
            return null;
        }
        if (got < header.length) {
            throw new ProtocolException("the stream ends inside a frame header");
        }
        if ((header[0] & 0xFF) != Protocol.MAGIC_0 || (header[1] & 0xFF) != Protocol.MAGIC_1) {
            throw new ProtocolException("bad magic");
        }
        if (header[3] != 0) {
            throw new ProtocolException("the reserved byte is not zero");
        }
        long length = ByteBuffer.wrap(header, 4, 4).order(ByteOrder.LITTLE_ENDIAN).getInt() & 0xFFFFFFFFL;
        if (length > Protocol.MAX_PAYLOAD) {
            throw new ProtocolException("a payload of " + length + " bytes is over the bound");
        }
        byte[] payload = new byte[(int) length];
        if (readUpTo(in, payload, 0, payload.length) < payload.length) {
            throw new ProtocolException("the stream ends inside a frame");
        }
        return new Frame(header[2] & 0xFF, payload);
    }

    /** Reads until {@code length} bytes are in or the stream ends; returns how many came. */
    private static int readUpTo(InputStream in, byte[] into, int offset, int length) throws IOException {
        int total = 0;
        while (total < length) {
            int n = in.read(into, offset + total, length - total);
            if (n < 0) {
                break;
            }
            total += n;
        }
        return total;
    }

    /**
     * The command in a COMMAND payload: the id, the operation, the argument and the package. The
     * payload is exactly that, with a package of at most {@link Protocol#MAX_PACKAGE_BYTES}
     * bytes of valid UTF-8. Whether the package names a session, and whether the operation is
     * one the tool knows, is for the command's own answer.
     */
    static Command parseCommand(byte[] payload) throws ProtocolException {
        if (payload.length < 15) {
            throw new ProtocolException("a command is shorter than its fixed fields");
        }
        ByteBuffer buffer = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN);
        long id = buffer.getInt() & 0xFFFFFFFFL;
        int op = buffer.get() & 0xFF;
        long argument = buffer.getLong();
        int length = buffer.getShort() & 0xFFFF;
        if (length > Protocol.MAX_PACKAGE_BYTES || buffer.remaining() != length) {
            throw new ProtocolException("a command's package is over the bound or does not fill the payload");
        }
        try {
            String packageName = StandardCharsets.UTF_8.newDecoder()
                    .onMalformedInput(CodingErrorAction.REPORT)
                    .onUnmappableCharacter(CodingErrorAction.REPORT)
                    .decode(ByteBuffer.wrap(payload, 15, length)).toString();
            return new Command(id, op, argument, packageName);
        } catch (CharacterCodingException problem) {
            throw new ProtocolException("a command's package is not valid UTF-8");
        }
    }
}
