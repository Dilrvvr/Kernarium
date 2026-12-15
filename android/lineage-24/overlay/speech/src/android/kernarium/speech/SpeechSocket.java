// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import java.io.FileDescriptor;
import java.io.IOException;
import java.nio.ByteBuffer;

/** The socket thread owns this descriptor, including connect and close. */
final class SpeechSocket implements AutoCloseable {
    private final LocalSocket socket;
    final FileDescriptor fd;

    private SpeechSocket(LocalSocket socket, FileDescriptor fd) {
        this.socket = socket;
        this.fd = fd;
    }

    static SpeechSocket connect() throws IOException, ErrnoException {
        var socket = new LocalSocket();
        try {
            socket.connect(new LocalSocketAddress("kernarium_speech", LocalSocketAddress.Namespace.RESERVED));
            FileDescriptor fd = socket.getFileDescriptor();
            if (fd == null) {
                throw new IOException("no speech socket descriptor");
            }
            int flags = Os.fcntlInt(fd, OsConstants.F_GETFL, 0);
            Os.fcntlInt(fd, OsConstants.F_SETFL, flags | OsConstants.O_NONBLOCK);
            return new SpeechSocket(socket, fd);
        } catch (IOException | ErrnoException failed) {
            try {
                socket.close();
            } catch (IOException closeFailed) {
                failed.addSuppressed(closeFailed);
            }
            throw failed;
        }
    }

    int read(ByteBuffer bytes) throws IOException, ErrnoException {
        return transfer(bytes, false);
    }

    int write(ByteBuffer bytes) throws IOException, ErrnoException {
        return transfer(bytes, true);
    }

    // A read returns -1 for EOF and 0 when the descriptor made no progress.
    private int transfer(ByteBuffer bytes, boolean write) throws IOException, ErrnoException {
        try {
            if (write) {
                return Os.write(fd, bytes);
            }
            int count = Os.read(fd, bytes);
            return count == 0 ? -1 : count;
        } catch (ErrnoException failed) {
            if (failed.errno == OsConstants.EAGAIN || failed.errno == OsConstants.EINTR) {
                return 0;
            }
            throw failed;
        }
    }

    @Override
    public void close() throws IOException {
        socket.close();
    }
}
