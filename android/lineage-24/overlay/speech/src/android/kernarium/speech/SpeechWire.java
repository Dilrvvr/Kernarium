// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.nio.BufferUnderflowException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.regex.Pattern;

/** Frame syntax only. The session owns generation, admission, credit and request ordering. */
final class SpeechWire {
    static final int HEADER = 24;
    static final int MAX_FRAME = 16384;
    static final int MAX_PCM = 8192;
    static final int WINDOW = 32768;
    static final int SAMPLE_RATE = 22050;
    static final int MAX_TEXT_BYTES = 4096;
    static final int MAX_TEXT_UNITS = 300;
    static final int MIN_RATE = 10;
    static final int MAX_RATE = 600;
    static final int MIN_PITCH = 25;
    static final int MAX_PITCH = 400;
    private static final int MAGIC = 0x4850534b;
    private static final int VERSION = 1;
    private static final Pattern TAG = Pattern.compile("[a-zA-Z]{2,3}(?:-[a-zA-Z]{4})?(?:-(?:[a-zA-Z]{2}|[0-9]{3}))?");

    enum Kind {
        HELLO_G(0x01), SPEAK(0x02), STOP(0x03), CREDIT(0x04), PREWARM(0x05), READER(0x06),
        HELLO_H(0x81), VOICES(0x82), AVAIL(0x83), ACK(0x84), PCM(0x85), RANGE(0x86), DONE(0x87);

        final int code;

        Kind(int code) {
            this.code = code;
        }

        static Kind fromCode(int code) {
            for (Kind kind : values()) {
                if (kind.code == code) {
                    return kind;
                }
            }
            return null;
        }
    }

    static final class InvalidFrame extends IOException {
        private static final long serialVersionUID = 1L;

        InvalidFrame(String reason) {
            super(reason);
        }
    }

    record Header(int code, long generation, long request, long chunk) {
        Header(Kind kind, long generation, long request, long chunk) {
            this(kind.code, generation, request, chunk);
        }

        Kind kind() {
            return Kind.fromCode(code);
        }
    }

    interface Body {
        int size();
        void write(ByteBuffer out);
    }

    record Frame(Header header, Body body) {}

    interface PacketReader {
        void frame(ByteBuffer frame) throws IOException;
    }

    /**
     * Delimits frames from nonblocking socket reads. It retains at most one
     * incomplete frame, with no state carried between transport connections.
     */
    static final class FrameInput {
        private final byte[] pending = new byte[MAX_FRAME];
        private int filled;
        private int wanted = 4;

        void accept(ByteBuffer data, PacketReader frames) throws IOException {
            while (data.hasRemaining()) {
                int added = Math.min(data.remaining(), wanted - filled);
                data.get(pending, filled, added);
                filled += added;
                if (filled != wanted) {
                    continue;
                }
                if (wanted == 4) {
                    wanted = frameLength(littleEndian(pending).getInt()) + 4;
                } else {
                    ByteBuffer packet = ByteBuffer.wrap(pending, 4, wanted - 4).slice().order(ByteOrder.LITTLE_ENDIAN);
                    filled = 0;
                    wanted = 4;
                    frames.frame(packet);
                }
            }
        }

        boolean partial() {
            return filled != 0;
        }
    }

    record HelloGuest(int major, int minor, long window) implements Body {
        public int size() { return 8; }
        public void write(ByteBuffer out) {
            out.putShort((short) major).putShort((short) minor).putInt((int) window);
        }
    }

    record ForeignHello(int major, int minor, byte[] rest) implements Body {
        public int size() { return 4 + rest.length; }
        public void write(ByteBuffer out) { out.putShort((short) major).putShort((short) minor).put(rest); }
    }

    // Keep text as wire bytes here. Invalid UTF-8 in a SPEAK is a host disposition,
    // not a reason for the framing reader to consume bytes of the next frame.
    record Speak(int rate, int pitch, byte[] tag, byte[] text) implements Body {
        public int size() { return 7 + tag.length + text.length; }
        public void write(ByteBuffer out) {
            out.putShort((short) rate).putShort((short) pitch);
            out.put((byte) tag.length).put(tag).putShort((short) text.length).put(text);
        }
    }

    record Stop() implements Body {
        public int size() { return 0; }
        public void write(ByteBuffer out) {}
    }

    record Credit(long bytes) implements Body {
        public int size() { return 8; }
        public void write(ByteBuffer out) { out.putLong(bytes); }
    }

    // PREWARM and VOICES have the same wire shape.
    record Tags(List<String> values) implements Body {
        public int size() {
            return 1 + values.stream().mapToInt(tag -> 1 + tag.length()).sum();
        }

        public void write(ByteBuffer out) {
            out.put((byte) values.size());
            for (String tag : values) {
                out.put((byte) tag.length()).put(tag.getBytes(StandardCharsets.US_ASCII));
            }
        }
    }

    record Reader(int on) implements Body {
        public int size() { return 1; }
        public void write(ByteBuffer out) { out.put((byte) on); }
    }

    record HelloHost(int major, int minor, long rate, int channels, int encoding, int reserved) implements Body {
        public int size() { return 12; }
        public void write(ByteBuffer out) {
            out.putShort((short) major).putShort((short) minor).putInt((int) rate);
            out.put((byte) channels).put((byte) encoding).putShort((short) reserved);
        }
    }

    record Availability(int state, int reason) implements Body {
        public int size() { return 2; }
        public void write(ByteBuffer out) { out.put((byte) state).put((byte) reason); }
    }

    record Ack(int result, int detail) implements Body {
        public int size() { return 2; }
        public void write(ByteBuffer out) { out.put((byte) result).put((byte) detail); }
    }

    // Unknown kinds keep their opaque bytes so a reader can skip a complete frame.
    record Samples(byte[] bytes) implements Body {
        public int size() { return bytes.length; }
        public void write(ByteBuffer out) { out.put(bytes); }
    }

    record Range(long start, long end, long sample) implements Body {
        public int size() { return 12; }
        public void write(ByteBuffer out) { out.putInt((int) start).putInt((int) end).putInt((int) sample); }
    }

    record Done(int outcome, long samples) implements Body {
        public int size() { return 5; }
        public void write(ByteBuffer out) { out.put((byte) outcome).putInt((int) samples); }
    }

    private SpeechWire() {}

    private static ByteBuffer littleEndian(byte[] bytes) {
        return ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
    }

    static byte[] encode(Frame frame) {
        Header header = frame.header();
        int size = HEADER + frame.body().size();
        if (size > MAX_FRAME) {
            throw new IllegalArgumentException("length");
        }
        ByteBuffer out = littleEndian(new byte[size]);
        out.putInt(size - 4).putInt(MAGIC).put((byte) VERSION).put((byte) header.code()).putShort((short) 0);
        out.putInt((int) header.generation()).putInt((int) header.request()).putInt((int) header.chunk());
        frame.body().write(out);
        return out.array();
    }

    /**
     * Reads exactly one frame. EOF outside a frame ends the connection. A partial
     * frame is kept distinct from a complete frame with malformed body fields.
     */
    static Frame read(InputStream input, boolean fromHost) throws IOException {
        byte[] prefix = input.readNBytes(4);
        if (prefix.length == 0) {
            return null;
        }
        if (prefix.length != 4) {
            throw new EOFException("frame prefix");
        }
        int length = frameLength(littleEndian(prefix).getInt());
        byte[] bytes = input.readNBytes(length);
        if (bytes.length != length) {
            throw new EOFException("frame payload");
        }
        return decode(littleEndian(bytes), fromHost);
    }

    static Frame decode(ByteBuffer in, boolean fromHost) throws InvalidFrame {
        Header header = readHeader(in, fromHost);
        return decodeBody(header, in);
    }

    static Header readHeader(ByteBuffer in, boolean fromHost) throws InvalidFrame {
        require(in.getInt() == MAGIC, "magic");
        require(u8(in) == VERSION, "version");
        int code = u8(in);
        require(u16(in) == 0, "flags");
        require(code != 0 && code != 0x80 && (code > 0x80) == fromHost, "direction");
        return new Header(code, u32(in), u32(in), u32(in));
    }

    static Frame decodeBody(Header header, ByteBuffer in) throws InvalidFrame {
        Kind kind = header.kind();
        Body body = readBody(kind, in);
        if (kind != null) {
            require((kind == Kind.HELLO_G) == (header.generation() == 0), "generation");
            boolean ids = switch (kind) {
                case SPEAK, ACK, PCM, RANGE, DONE -> header.request() != 0 && header.chunk() != 0;
                case STOP -> header.request() != 0;
                default -> header.request() == 0 && header.chunk() == 0;
            };
            require(ids, "id");
        }
        return new Frame(header, body);
    }

    private static int frameLength(int length) throws InvalidFrame {
        require(length >= HEADER - 4 && length <= MAX_FRAME - 4, "length");
        return length;
    }

    private static Body readBody(Kind kind, ByteBuffer in) throws InvalidFrame {
        if (kind == null) {
            return new Samples(take(in, in.remaining()));
        }
        try {
            Body body = switch (kind) {
                case HELLO_G, HELLO_H -> readHello(kind, in);
                case SPEAK -> new Speak(u16(in), u16(in), take(in, u8(in)), take(in, u16(in)));
                case STOP -> new Stop();
                case CREDIT -> readCredit(in);
                case PREWARM, VOICES -> readTags(kind, in);
                case READER -> readReader(in);
                case AVAIL -> readAvailability(in);
                case ACK -> readAck(in);
                case PCM -> readSamples(in);
                case RANGE -> readRange(in);
                case DONE -> readDone(in);
            };
            require(!in.hasRemaining(), "body");
            return body;
        } catch (BufferUnderflowException incomplete) {
            throw new InvalidFrame("body");
        }
    }

    private static Credit readCredit(ByteBuffer in) throws InvalidFrame {
        long consumed = in.getLong();
        require((consumed & 1) == 0, "value");
        return new Credit(consumed);
    }

    private static Body readHello(Kind kind, ByteBuffer in) throws InvalidFrame {
        int major = u16(in);
        int minor = u16(in);
        if (major != 1) {
            return new ForeignHello(major, minor, take(in, in.remaining()));
        }
        if (kind == Kind.HELLO_G) {
            long window = u32(in);
            require(window >= MAX_PCM && window <= WINDOW && (window & 1) == 0, "window");
            return new HelloGuest(major, minor, window);
        }
        var hello = new HelloHost(major, minor, u32(in), u8(in), u8(in), u16(in));
        require(hello.rate() == SAMPLE_RATE && hello.channels() == 1 && hello.encoding() == 1
                && hello.reserved() == 0, "format");
        return hello;
    }

    private static Tags readTags(Kind kind, ByteBuffer in) throws InvalidFrame {
        int count = u8(in);
        if (kind == Kind.PREWARM) {
            require(count >= 1 && count <= 8, "count");
        }
        var values = new ArrayList<String>(count);
        var unique = new HashSet<String>(count);
        String previous = "";
        for (int index = 0; index < count; index++) {
            byte[] bytes = take(in, u8(in));
            require(validTag(bytes), "tag");
            String tag = new String(bytes, StandardCharsets.US_ASCII);
            if (kind == Kind.VOICES) {
                require(previous.compareTo(tag) < 0 && unique.add(tag.toLowerCase(Locale.ROOT)), "tag");
                previous = tag;
            }
            values.add(tag);
        }
        return new Tags(List.copyOf(values));
    }

    static boolean validTag(byte[] bytes) {
        return bytes.length <= 12 && TAG.matcher(new String(bytes, StandardCharsets.US_ASCII)).matches();
    }

    static String canonicalLanguage(String language) {
        return switch (language) {
            case "iw" -> "he";
            case "in" -> "id";
            case "ji" -> "yi";
            default -> language;
        };
    }

    static String languageTag(Locale locale) {
        var parts = new StringBuilder(canonicalLanguage(locale.getLanguage()));
        if (!locale.getScript().isEmpty()) {
            parts.append('-').append(locale.getScript());
        }
        if (!locale.getCountry().isEmpty()) {
            parts.append('-').append(locale.getCountry());
        }
        String tag = parts.toString();
        return TAG.matcher(tag).matches() ? tag : null;
    }

    static boolean validSpeak(Speak speak) {
        if (speak.rate() < MIN_RATE || speak.rate() > MAX_RATE || speak.pitch() < MIN_PITCH
                || speak.pitch() > MAX_PITCH || !validTag(speak.tag()) || speak.text().length == 0
                || speak.text().length > MAX_TEXT_BYTES) {
            return false;
        }
        try {
            return StandardCharsets.UTF_8.newDecoder().decode(ByteBuffer.wrap(speak.text())).length() <= MAX_TEXT_UNITS;
        } catch (CharacterCodingException invalidText) {
            return false;
        }
    }

    private static Reader readReader(ByteBuffer in) throws InvalidFrame {
        int state = u8(in);
        require(state <= 1, "value");
        return new Reader(state);
    }

    private static Availability readAvailability(ByteBuffer in) throws InvalidFrame {
        var value = new Availability(u8(in), u8(in));
        require(value.state() <= 1, "state");
        require(value.state() == 1 ? value.reason() == 0
                : value.state() == 0 && value.reason() >= 1 && value.reason() <= 3, "reason");
        return value;
    }

    private static Ack readAck(ByteBuffer in) throws InvalidFrame {
        var value = new Ack(u8(in), u8(in));
        require(value.result() == 0 ? value.detail() <= 3
                : value.result() == 1 && value.detail() >= 1 && value.detail() <= 5, "detail");
        return value;
    }

    private static Samples readSamples(ByteBuffer in) throws InvalidFrame {
        int count = in.remaining();
        require(count >= 2 && count <= MAX_PCM && (count & 1) == 0, "body");
        return new Samples(take(in, count));
    }

    private static Range readRange(ByteBuffer in) throws InvalidFrame {
        var value = new Range(u32(in), u32(in), u32(in));
        require(value.start() < value.end(), "range");
        return value;
    }

    private static Done readDone(ByteBuffer in) throws InvalidFrame {
        var value = new Done(u8(in), u32(in));
        require(value.outcome() <= 3, "outcome");
        return value;
    }

    private static void require(boolean condition, String reason) throws InvalidFrame {
        if (!condition) {
            throw new InvalidFrame(reason);
        }
    }

    private static int u8(ByteBuffer in) { return Byte.toUnsignedInt(in.get()); }
    private static int u16(ByteBuffer in) { return Short.toUnsignedInt(in.getShort()); }
    private static long u32(ByteBuffer in) { return Integer.toUnsignedLong(in.getInt()); }

    private static byte[] take(ByteBuffer in, int count) {
        if (count > in.remaining()) {
            throw new BufferUnderflowException();
        }
        byte[] data = new byte[count];
        in.get(data);
        return data;
    }
}
