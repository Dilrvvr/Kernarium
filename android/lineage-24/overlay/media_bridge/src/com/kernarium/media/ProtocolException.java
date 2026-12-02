// SPDX-License-Identifier: Apache-2.0
package com.kernarium.media;

import java.io.IOException;

/** The host sent bytes the protocol does not allow; the tool ends the stream (exit status 2). */
final class ProtocolException extends IOException {
    private static final long serialVersionUID = 1L;

    ProtocolException(String message) {
        super(message);
    }
}
