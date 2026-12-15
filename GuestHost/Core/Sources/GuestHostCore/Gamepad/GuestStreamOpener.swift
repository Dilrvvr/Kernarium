// SPDX-License-Identifier: GPL-2.0-or-later

/// Opens a stream to a guest service. The call blocks and returns a connected
/// `SOCK_STREAM` socket whose descriptor the caller owns.
public protocol GuestStreamOpener: Sendable {
    func openStream() throws -> Int32
}
