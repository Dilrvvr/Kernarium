// SPDX-License-Identifier: Apache-2.0
package com.kernarium.media;

import java.io.FileDescriptor;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.PrintStream;

/** The entry point app_process starts (see the wrapper script {@code kernarium_media}). */
public final class Main {
    private Main() {}

    public static void main(String[] args) {
        int status;
        try {
            status = Serve.run(args, new FileInputStream(FileDescriptor.in), new FileOutputStream(FileDescriptor.out),
                    new PrintStream(new FileOutputStream(FileDescriptor.err), true, "UTF-8"), AndroidPlatform::new,
                    () -> android.os.SystemClock.uptimeMillis());
        } catch (Throwable problem) {
            System.err.println(Serve.NAME + ": " + problem);
            status = Serve.EXIT_FAILURE;
        }
        System.exit(status);
    }
}
