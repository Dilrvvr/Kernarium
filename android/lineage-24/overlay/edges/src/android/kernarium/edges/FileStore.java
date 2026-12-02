// SPDX-License-Identifier: Apache-2.0
package android.kernarium.edges;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.TreeMap;

/**
 * {@link EdgesState.Store} over one file, whose every commit replaces the whole snapshot or nothing.
 *
 * <p>A commit writes the new snapshot to a file beside the target, syncs it, renames it over the target and syncs the
 * directory that holds the name (and the parent of a directory it had to create), and only then does the readable
 * state change and the commit report success. A commit that fails at any step leaves the readable state as it was and
 * reports failure, so a failed write never reaches a later read or a later commit. One case is not decided by the
 * failure: when the rename succeeded and the directory sync failed, the file may already hold the new snapshot. The
 * commit still reports failure, the readable state is still the old one, and the next process start reads the file
 * and trusts what it holds.
 *
 * <p>A file that is not there is a fresh store. A file that is there and cannot be read, or does not parse as a
 * whole, is not: {@link #unreadable} says so, so that nothing mistakes the loss of a record for the lack of one. The
 * next successful commit replaces it.
 */
final class FileStore implements EdgesState.Store {
    /** What the file system offers beyond java.io, as a seam: a directory's names made durable. */
    interface Directories {
        void sync(File directory) throws IOException;
    }

    private static final String HEADER = "#kernarium-edges-state 1";
    private static final String TRAILER = "#end ";

    private final File target;
    private final File temporary;
    private final Directories directories;
    private Map<String, String> committed;
    private boolean unreadable;

    FileStore(File target) {
        this(target, FileStore::syncDirectory);
    }

    FileStore(File target, Directories directories) {
        this.target = target;
        this.temporary = new File(target.getParentFile(), target.getName() + ".tmp");
        this.directories = directories;
        this.committed = new HashMap<>();
        load();
    }

    @Override
    public String get(String key) {
        return committed.get(key);
    }

    @Override
    public boolean unreadable() {
        return unreadable;
    }

    @Override
    public boolean commit(Map<String, String> updates) {
        Map<String, String> next = new HashMap<>(committed);
        for (Map.Entry<String, String> update : updates.entrySet()) {
            if (update.getValue() == null) {
                next.remove(update.getKey());
            } else {
                next.put(update.getKey(), update.getValue());
            }
        }
        byte[] bytes = encode(next);
        try {
            File directory = target.getParentFile();
            List<File> created = new ArrayList<>();
            ensureDirectory(directory, created);
            try (FileOutputStream out = new FileOutputStream(temporary)) {
                out.write(bytes);
                out.flush();
                out.getFD().sync();
            }
            Files.move(temporary.toPath(), target.toPath(), StandardCopyOption.ATOMIC_MOVE);
            directories.sync(directory);
            for (File made : created) {
                directories.sync(made.getParentFile());
            }
        } catch (IOException | RuntimeException e) {
            temporary.delete();
            return false;
        }
        committed = next;
        unreadable = false;
        return true;
    }

    /** Makes the directory when it is missing, noting each one made, so that its parent's entry is synced too. */
    private static void ensureDirectory(File directory, List<File> created) throws IOException {
        if (directory.isDirectory()) {
            return;
        }
        File parent = directory.getParentFile();
        if (parent != null) {
            ensureDirectory(parent, created);
        }
        if (!directory.mkdir() && !directory.isDirectory()) {
            throw new IOException("cannot create " + directory);
        }
        created.add(directory);
    }

    private static void syncDirectory(File directory) throws IOException {
        try (FileChannel channel = FileChannel.open(directory.toPath(), StandardOpenOption.READ)) {
            channel.force(true);
        }
    }

    private void load() {
        if (!target.exists()) {
            return;
        }
        try {
            Map<String, String> parsed = decode(Files.readAllBytes(target.toPath()));
            if (parsed == null) {
                unreadable = true;
            } else {
                committed = parsed;
            }
        } catch (IOException | RuntimeException e) {
            unreadable = true;
        }
    }

    private static byte[] encode(Map<String, String> map) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        append(out, HEADER + "\n");
        for (Map.Entry<String, String> entry : new TreeMap<>(map).entrySet()) {
            append(out, escape(entry.getKey()) + "\t" + escape(entry.getValue()) + "\n");
        }
        append(out, TRAILER + map.size() + "\n");
        return out.toByteArray();
    }

    private static void append(ByteArrayOutputStream out, String text) {
        byte[] bytes = text.getBytes(StandardCharsets.UTF_8);
        out.write(bytes, 0, bytes.length);
    }

    /** The snapshot a file holds, or null when it is not a whole snapshot of this format. */
    static Map<String, String> decode(byte[] bytes) {
        String text;
        try {
            text = StandardCharsets.UTF_8.newDecoder().onMalformedInput(CodingErrorAction.REPORT)
                    .onUnmappableCharacter(CodingErrorAction.REPORT).decode(ByteBuffer.wrap(bytes)).toString();
        } catch (CharacterCodingException e) {
            return null;
        }
        if (!text.endsWith("\n")) {
            return null;
        }
        String[] lines = text.substring(0, text.length() - 1).split("\n", -1);
        if (lines.length < 2 || !HEADER.equals(lines[0])) {
            return null;
        }
        String last = lines[lines.length - 1];
        if (!last.startsWith(TRAILER)) {
            return null;
        }
        Map<String, String> map = new HashMap<>();
        for (int i = 1; i < lines.length - 1; i++) {
            int tab = lines[i].indexOf('\t');
            if (tab <= 0 || lines[i].indexOf('\t', tab + 1) >= 0) {
                return null;
            }
            String key = unescape(lines[i].substring(0, tab));
            String value = unescape(lines[i].substring(tab + 1));
            if (key == null || value == null || map.put(key, value) != null) {
                return null;
            }
        }
        try {
            if (Integer.parseInt(last.substring(TRAILER.length())) != map.size()) {
                return null;
            }
        } catch (NumberFormatException e) {
            return null;
        }
        return map;
    }

    private static String escape(String text) {
        StringBuilder out = new StringBuilder(text.length());
        for (int i = 0; i < text.length(); i++) {
            char c = text.charAt(i);
            switch (c) {
                case '\\':
                    out.append("\\\\");
                    break;
                case '\t':
                    out.append("\\t");
                    break;
                case '\n':
                    out.append("\\n");
                    break;
                case '\r':
                    out.append("\\r");
                    break;
                default:
                    out.append(c);
            }
        }
        return out.toString();
    }

    /** The text with its escapes undone, or null for an escape this format does not write. */
    private static String unescape(String text) {
        StringBuilder out = new StringBuilder(text.length());
        for (int i = 0; i < text.length(); i++) {
            char c = text.charAt(i);
            if (c != '\\') {
                out.append(c);
                continue;
            }
            if (++i >= text.length()) {
                return null;
            }
            switch (text.charAt(i)) {
                case '\\':
                    out.append('\\');
                    break;
                case 't':
                    out.append('\t');
                    break;
                case 'n':
                    out.append('\n');
                    break;
                case 'r':
                    out.append('\r');
                    break;
                default:
                    return null;
            }
        }
        return out.toString();
    }
}
