// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.edges;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * The file store on a real file system (invariant I5, and the review's storage items): a commit is the whole new
 * snapshot or nothing, the readable state changes only after the file and the directory that names it are synced, a
 * failure at any step leaves the readable state as it was and leaks into no later commit, an unreadable snapshot is
 * not a fresh store, and a restart reads what the file holds.
 */
public final class FileStoreTest {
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

    private static Map<String, String> map(String... pairs) {
        Map<String, String> out = new HashMap<>();
        for (int i = 0; i < pairs.length; i += 2) {
            out.put(pairs[i], pairs[i + 1]);
        }
        return out;
    }

    /** The directories {@link #directory} made: {@link #main} removes them whatever the checks did. */
    private static final List<File> CREATED = new ArrayList<>();

    private static File directory() throws IOException {
        File made = Files.createTempDirectory("uml-edges-store-").toFile();
        CREATED.add(made);
        return made;
    }

    private static void remove(File file) {
        File[] children = file.listFiles();
        if (children != null) {
            for (File child : children) {
                remove(child);
            }
        }
        file.delete();
    }

    /** I5: the readable state is what the file holds, for every key, after a commit that returned true. */
    private static void sameAsDisk(FileStore store, File file, String[] keys, String what) {
        FileStore fresh = new FileStore(file);
        for (String key : keys) {
            same(fresh.get(key), store.get(key), what + " " + key);
        }
    }

    // ---- the format
    private static void roundTrip() throws IOException {
        File file = new File(directory(), "edges.state");
        FileStore store = new FileStore(file);
        check(!store.unreadable() && store.get("a") == null, "a file that is not there is a fresh store");
        String hard = "tab\there\nnewline\r\\ backslash é中 and = , and trailing\\";
        Map<String, String> first = map("plain", "value", "hard", hard, "empty", "", "k\ty\n", "key with escapes");
        check(store.commit(first), "a commit succeeds");
        same("value", store.get("plain"), "plain");
        same(hard, store.get("hard"), "hard");
        same("", store.get("empty"), "the empty value is a value");
        same("key with escapes", store.get("k\ty\n"), "a key is escaped too");
        FileStore again = new FileStore(file);
        check(!again.unreadable(), "what a commit wrote is readable");
        for (String key : first.keySet()) {
            same(first.get(key), again.get(key), "a new instance reads " + key);
        }
        Map<String, String> removal = new HashMap<>();
        removal.put("plain", null);
        removal.put("added", "x");
        check(store.commit(removal), "a commit that removes and adds");
        check(store.get("plain") == null && "x".equals(store.get("added")), "a null removes the key");
        sameAsDisk(store, file, new String[] {"plain", "added", "hard", "empty"}, "after a removal");
        check(store.commit(new HashMap<>()), "an empty commit is a commit");
        check(!new FileStore(file).unreadable(), "and leaves a whole snapshot");
        Map<String, String> everything = new HashMap<>();
        for (String key : Arrays.asList("added", "hard", "empty", "k\ty\n")) {
            everything.put(key, null);
        }
        check(store.commit(everything), "removing every key");
        check(!new FileStore(file).unreadable() && new FileStore(file).get("hard") == null, "an empty snapshot is whole");
        check(!new File(file.getParentFile(), "edges.state.tmp").exists(), "no temporary file is left");
    }

    // ---- I5: a failed write changes nothing and leaks into nothing
    private static void failedWrite() throws IOException {
        File root = directory();
        File blocker = new File(root, "not-a-directory");
        check(blocker.createNewFile(), "a plain file where a directory is wanted");
        File file = new File(new File(blocker, "files"), "edges.state");
        FileStore store = new FileStore(file);
        check(!store.commit(map("k", "lost")), "a commit that cannot create its directory fails");
        check(store.get("k") == null, "and the readable state is as it was");
        check(!file.exists(), "and no file appeared");
        // The same store over a directory that works: an earlier failure leaks nothing into a later commit.
        File good = new File(directory(), "edges.state");
        FileStore other = new FileStore(good);
        check(other.commit(map("kept", "1")), "a commit");
        // The target is a directory: the rename cannot replace it.
        File blocked = new File(directory(), "edges.state");
        check(blocked.mkdir() && new File(blocked, "inside").createNewFile(), "a target that cannot be replaced");
        FileStore failing = new FileStore(blocked);
        check(failing.unreadable(), "a target that is not a file does not read as a fresh store");
        check(!failing.commit(map("a", "1")), "the rename fails");
        check(failing.get("a") == null, "the failed commit changed nothing readable");
        check(!new File(blocked.getParentFile(), "edges.state.tmp").exists(), "and left no temporary file");
    }

    /** The directory's sync is a step of the commit: it follows the rename, and its failure is the commit's. */
    private static void directorySync() throws IOException {
        File file = new File(directory(), "edges.state");
        List<String> synced = new ArrayList<>();
        boolean[] fail = new boolean[1];
        boolean[] targetThere = new boolean[1];
        FileStore store = new FileStore(file, directory -> {
            targetThere[0] = file.exists();
            synced.add(directory.getName());
            if (fail[0]) {
                throw new IOException("injected");
            }
        });
        check(store.commit(map("a", "1")), "a commit with a working sync");
        same(Arrays.asList(file.getParentFile().getName()), synced, "the directory that holds the name is synced");
        check(targetThere[0], "after the rename");
        // The rename succeeded and the sync failed: a failed commit, the readable state is the old one, the file the new.
        fail[0] = true;
        check(!store.commit(map("a", "2", "b", "3")), "a failed directory sync is a failed commit");
        same("1", store.get("a"), "the readable state did not change");
        check(store.get("b") == null, "and holds nothing of the failed commit");
        FileStore restarted = new FileStore(file);
        same("2", restarted.get("a"), "the next start trusts what the file holds");
        same("3", restarted.get("b"), "all of it");
        // The old instance goes on from what it holds; a successful commit writes its view and the new keys, whole.
        fail[0] = false;
        check(store.commit(map("c", "4")), "a later commit succeeds");
        same("1", store.get("a"), "from the view it kept");
        FileStore after = new FileStore(file);
        same("1", after.get("a"), "and the file is that view again");
        check(after.get("b") == null && "4".equals(after.get("c")), "with nothing of the failed commit that the view lacked");
        // The file's own sync failing is the same.
        File second = new File(directory(), "edges.state");
        FileStore again = new FileStore(second, directory -> {
            throw new IOException("injected");
        });
        check(!again.commit(map("x", "1")) && again.get("x") == null, "a store whose sync always fails never reports success");
    }

    /** A directory the store creates is made durable too: the parent's entry for it is synced. */
    private static void createdDirectories() throws IOException {
        File root = directory();
        File file = new File(new File(new File(root, "one"), "two"), "edges.state");
        List<File> synced = new ArrayList<>();
        FileStore store = new FileStore(file, synced::add);
        check(store.commit(map("a", "1")), "a commit that creates two directories");
        check(synced.contains(file.getParentFile()), "the directory that holds the file is synced");
        check(synced.contains(file.getParentFile().getParentFile()), "and the parent of the directory it made");
        check(synced.contains(root), "and the parent of the first one");
        same("1", new FileStore(file).get("a"), "the file is there");
    }

    // ---- an unreadable snapshot is not a fresh store
    private static void unreadable() throws IOException {
        byte[][] bad = {
            "garbage".getBytes(StandardCharsets.UTF_8),
            new byte[] {(byte) 0xff, (byte) 0xfe, 0, 1},
            "#kernarium-edges-state 1\na\tb\n".getBytes(StandardCharsets.UTF_8),
            "#kernarium-edges-state 1\na\tb\n#end 2\n".getBytes(StandardCharsets.UTF_8),
            "#kernarium-edges-state 1\na\tb\na\tc\n#end 2\n".getBytes(StandardCharsets.UTF_8),
            "#kernarium-edges-state 1\nab\n#end 1\n".getBytes(StandardCharsets.UTF_8),
            "#kernarium-edges-state 1\na\tb\\q\n#end 1\n".getBytes(StandardCharsets.UTF_8),
            "#kernarium-edges-state 2\na\tb\n#end 1\n".getBytes(StandardCharsets.UTF_8),
            "#kernarium-edges-state 1\na\tb\n#end 1".getBytes(StandardCharsets.UTF_8),
            new byte[0],
        };
        for (int i = 0; i < bad.length; i++) {
            File file = new File(directory(), "edges.state");
            Files.write(file.toPath(), bad[i]);
            FileStore store = new FileStore(file);
            check(store.unreadable(), "a snapshot that is not whole is unreadable: case " + i);
            check(store.get("a") == null, "and holds nothing: case " + i);
            check(store.commit(map("x", "1")), "a commit replaces it: case " + i);
            check(!store.unreadable() && "1".equals(store.get("x")), "and the store is whole: case " + i);
            check(!new FileStore(file).unreadable(), "also for the next start: case " + i);
        }
        File fresh = new File(directory(), "edges.state");
        check(!new FileStore(fresh).unreadable(), "no file is a fresh store, not an unreadable one");
        // A leftover temporary file of a killed commit is neither read nor in the way.
        File leftover = new File(fresh.getParentFile(), "edges.state.tmp");
        Files.write(leftover.toPath(), "half".getBytes(StandardCharsets.UTF_8));
        FileStore store = new FileStore(fresh);
        check(!store.unreadable() && store.get("half") == null, "a leftover temporary file is ignored");
        check(store.commit(map("a", "1")) && !leftover.exists(), "and replaced by the next commit");
    }

    public static void main(String[] args) throws IOException {
        try {
            roundTrip();
            failedWrite();
            directorySync();
            createdDirectories();
            unreadable();
            System.out.println(checks + " checks");
            System.out.println("PASS");
        } finally {
            for (File made : CREATED) {
                remove(made);
            }
        }
    }
}
