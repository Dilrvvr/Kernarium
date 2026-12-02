// SPDX-License-Identifier: GPL-2.0-or-later
package com.kernarium.media;

import java.util.Arrays;

/** The few assertions the media bridge's tests need, and the PASS line that the runner looks for. */
final class Check {
    private Check() {}

    /** A body that may throw. */
    interface Body {
        void run() throws Exception;
    }

    private static int checks;

    static void isTrue(boolean condition, String what) {
        checks++;
        if (!condition) {
            throw new AssertionError(what);
        }
    }

    static void equal(Object expected, Object actual, String what) {
        checks++;
        boolean same = expected == null ? actual == null : expected.equals(actual);
        if (!same) {
            throw new AssertionError(what + ": expected <" + expected + "> but was <" + actual + ">");
        }
    }

    static void bytes(byte[] expected, byte[] actual, String what) {
        checks++;
        if (!Arrays.equals(expected, actual)) {
            throw new AssertionError(what + ": expected " + hex(expected) + " but was " + hex(actual));
        }
    }

    /** Runs the body, which must throw exactly this type of exception (or a subclass of it). */
    static void throwsA(Class<? extends Throwable> type, Body body, String what) {
        checks++;
        try {
            body.run();
        } catch (Throwable problem) {
            if (type.isInstance(problem)) {
                return;
            }
            throw new AssertionError(what + ": expected " + type.getSimpleName() + " but got " + problem, problem);
        }
        throw new AssertionError(what + ": expected " + type.getSimpleName() + " but nothing was thrown");
    }

    static String hex(byte[] data) {
        StringBuilder text = new StringBuilder();
        for (byte b : data) {
            text.append(String.format("%02x", b & 0xFF));
            if (text.length() > 400) {
                return text.append("...").toString();
            }
        }
        return text.toString();
    }

    static String fullHex(byte[] data) {
        StringBuilder text = new StringBuilder();
        for (byte b : data) {
            text.append(String.format("%02x", b & 0xFF));
        }
        return text.toString();
    }

    static byte[] fromHex(String text) {
        if (text.equals("-")) {
            return new byte[0];
        }
        byte[] out = new byte[text.length() / 2];
        for (int i = 0; i < out.length; i++) {
            out[i] = (byte) Integer.parseInt(text.substring(2 * i, 2 * i + 2), 16);
        }
        return out;
    }

    /** Ends a test class's main: its name, how many checks held, then PASS. */
    static void pass(String name) {
        System.out.println(name + ": " + checks + " checks");
        System.out.println("PASS");
    }
}
