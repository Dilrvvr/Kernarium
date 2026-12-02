// SPDX-License-Identifier: Apache-2.0
package com.kernarium.media;

/** One COMMAND frame from the host, decoded. */
final class Command {
    /** The host's number for it, echoed in the RESULT; an unsigned 32-bit value. */
    final long id;
    final int op;
    /** The target of a seek in milliseconds; ignored by every other operation. */
    final long argumentMs;
    /** The session the command is for: it must still be the one that the host shows. */
    final String packageName;

    Command(long id, int op, long argumentMs, String packageName) {
        this.id = id;
        this.op = op;
        this.argumentMs = argumentMs;
        this.packageName = packageName;
    }
}
