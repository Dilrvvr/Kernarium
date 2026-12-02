// SPDX-License-Identifier: Apache-2.0
package com.kernarium.media;

import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.PrintStream;

/**
 * {@code kernarium_media serve VERSION}: the whole tool but the platform. It writes frames to the
 * given output and reads the host's frames from the given input, for as long as the input lasts,
 * and holds no file, no socket and no state outside this call. Exit status: 0 when the host ended
 * the stream, 1 when the platform or the output failed, 2 for a version this tool does not speak
 * or bytes that the protocol does not allow, 64 for a usage error.
 */
final class Serve {
    private Serve() {}

    static final String NAME = "kernarium_media";
    static final int EXIT_OK = 0;
    static final int EXIT_FAILURE = 1;
    static final int EXIT_REFUSED = 2;
    static final int EXIT_USAGE = 64;

    /** Builds the platform once the tool knows how to be woken. */
    interface PlatformFactory {
        Bridge.Platform create(Wake wake) throws Exception;
    }

    static int run(String[] args, InputStream in, OutputStream out, PrintStream err, PlatformFactory factory,
            Runner.Clock clock) {
        if (args.length != 2 || !args[0].equals("serve")) {
            err.println("usage: " + NAME + " serve VERSION");
            return EXIT_USAGE;
        }
        if (!args[1].matches("[1-9]")) {
            err.println(NAME + ": VERSION is a protocol version from 1 to 9");
            return EXIT_USAGE;
        }
        if (Integer.parseInt(args[1]) != Protocol.VERSION) {
            err.println(NAME + ": speaks protocol version " + Protocol.VERSION + ", not " + args[1]);
            return EXIT_REFUSED;
        }
        Wake wake = new Wake();
        Bridge.Platform platform;
        try {
            platform = factory.create(wake);
        } catch (Exception problem) {
            err.println(NAME + ": " + problem);
            return EXIT_FAILURE;
        }
        Halt halt = new Halt();
        Bridge bridge = new Bridge(platform, halt.guard(frame -> {
            out.write(frame);
            out.flush();
        }), Protocol.VERSION, clock);
        Runner runner = new Runner(bridge, clock, halt);
        wake.attach(runner::poke);
        Thread reader = new Thread(() -> readCommands(in, runner, halt, err), NAME + "-stdin");
        reader.setDaemon(true);
        reader.start();
        return runner.run();
    }

    private static void readCommands(InputStream in, Runner runner, Halt halt, PrintStream err) {
        try {
            while (true) {
                FrameReader.Frame frame = FrameReader.read(in);
                if (frame == null) {
                    runner.end(EXIT_OK);
                    return;
                }
                if (frame.type == Protocol.COMMAND) {
                    runner.submit(FrameReader.parseCommand(frame.payload));
                }
                // Any other type is skipped: a later version of the host may send more.
            }
        } catch (ProtocolException problem) {
            halt.refuse();
            err.println(NAME + ": " + problem.getMessage());
            runner.end(EXIT_REFUSED);
        } catch (IOException problem) {
            runner.end(EXIT_OK);
        } catch (InterruptedException problem) {
            Thread.currentThread().interrupt();
            runner.end(EXIT_FAILURE);
        }
    }
}
