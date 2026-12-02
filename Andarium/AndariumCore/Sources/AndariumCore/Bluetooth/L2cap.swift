// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The fixed L2CAP channels of an LE link that the bridge serves: ATT, the LE
/// signaling channel and the security manager's. Every other channel is
/// dropped and counted.
public enum L2capChannel {
    public static let att: UInt16 = 0x0004
    public static let signaling: UInt16 = 0x0005
    public static let smp: UInt16 = 0x0006

    /// The largest payload accepted for a channel, or nil for one the bridge does not serve.
    static func payloadLimit(_ channel: UInt16) -> Int? {
        switch channel {
        case att: BluetoothLimits.l2capAttPayload
        case signaling: BluetoothLimits.l2capSignalingPayload
        case smp: BluetoothLimits.l2capSmpPayload
        default: nil
        }
    }

    /// A PDU as it goes to the controller, which fragments it: the basic header, then the payload.
    static func frame(channel: UInt16, payload: [UInt8]) -> [UInt8] {
        let length = UInt16(truncatingIfNeeded: payload.count)
        return [UInt8(length & 0xff), UInt8(length >> 8), UInt8(channel & 0xff), UInt8(channel >> 8)] + payload
    }
}

/// Puts the fragments of one link's ACL data back together. A PDU starts with
/// its basic header (a `uint16` length and a `uint16` channel) in a start
/// fragment (packet boundary 0 or 2) and goes on in continuation fragments (1).
///
/// It keeps at most one PDU, of at most the channel's bound plus its header, and
/// nothing of a PDU it dropped: a PDU whose length is over the bound, or whose
/// channel is not served, has the rest of its fragments skipped without being
/// kept. Every PDU it could not take, and every fragment that does not fit
/// (a continuation with no start, more data than the header said), is a drop.
struct L2capReassembler {
    enum Item: Equatable {
        case pdu(channel: UInt16, payload: [UInt8])
        case dropped
    }

    private enum State {
        case idle
        /// A start fragment shorter than the header: what arrived of it.
        case header([UInt8])
        case collecting(channel: UInt16, length: Int, payload: [UInt8])
        /// The PDU is not kept: this many more bytes of it will come.
        case skipping(remaining: Int)
    }

    private var state = State.idle

    var pendingByteCount: Int {
        switch state {
        case .idle, .skipping: 0
        case .header(let bytes): bytes.count
        case .collecting(_, _, let payload): payload.count
        }
    }

    mutating func reset() { state = .idle }

    /// One ACL fragment: the PDUs that it completes (at most one) and the
    /// drops it caused (at most two: an unfinished PDU it cut short, and itself).
    mutating func feed(boundary: UInt8, data: [UInt8]) -> [Item] {
        var items: [Item] = []
        let isStart = boundary != 1
        if isStart {
            switch state {
            case .header, .collecting: items.append(.dropped)  // the PDU before it never finished
            case .idle, .skipping: break
            }
            state = .idle
            start(data, into: &items)
        } else {
            continuation(data, into: &items)
        }
        return items
    }

    private mutating func start(_ data: [UInt8], into items: inout [Item]) {
        guard data.count >= 4 else {
            if data.isEmpty { items.append(.dropped) } else { state = .header(data) }
            return
        }
        begin(header: Array(data[0..<4]), rest: Array(data[4...]), into: &items)
    }

    private mutating func begin(header: [UInt8], rest: [UInt8], into items: inout [Item]) {
        let length = Int(header[0]) | Int(header[1]) << 8
        let channel = UInt16(header[2]) | UInt16(header[3]) << 8
        guard let limit = L2capChannel.payloadLimit(channel), length <= limit else {
            items.append(.dropped)
            state = rest.count < length ? .skipping(remaining: length - rest.count) : .idle
            return
        }
        guard rest.count <= length else {
            // More data than the header says: the PDU is wrong, and nothing of it is trusted.
            items.append(.dropped)
            state = .idle
            return
        }
        if rest.count == length {
            items.append(.pdu(channel: channel, payload: rest))
            state = .idle
        } else {
            state = .collecting(channel: channel, length: length, payload: rest)
        }
    }

    private mutating func continuation(_ data: [UInt8], into items: inout [Item]) {
        switch state {
        case .idle:
            items.append(.dropped)  // a continuation with no start
        case .header(let bytes):
            let combined = bytes + data
            if combined.count < 4 {
                state = .header(combined)
            } else {
                state = .idle
                begin(header: Array(combined[0..<4]), rest: Array(combined[4...]), into: &items)
            }
        case .collecting(let channel, let length, var payload):
            guard payload.count + data.count <= length else {
                state = .idle
                items.append(.dropped)
                return
            }
            payload.append(contentsOf: data)
            if payload.count == length {
                state = .idle
                items.append(.pdu(channel: channel, payload: payload))
            } else {
                state = .collecting(channel: channel, length: length, payload: payload)
            }
        case .skipping(let remaining):
            // What the dropped PDU still had to come; more than that is not its own.
            state = data.count < remaining ? .skipping(remaining: remaining - data.count) : .idle
            if data.count > remaining { items.append(.dropped) }
        }
    }
}

/// The LE signaling channel as the bridge serves it: the guest can open no
/// channel (no connection-oriented channel, no enhanced credit based channel),
/// and nothing it asks changes the link.
enum L2capSignaling {
    static let commandReject: UInt8 = 0x01
    static let disconnectionRequest: UInt8 = 0x06
    static let connectionParameterUpdateRequest: UInt8 = 0x12
    static let leCreditBasedConnectionRequest: UInt8 = 0x14
    static let enhancedCreditBasedConnectionRequest: UInt8 = 0x17

    /// What the channel answers to one command (one command to a PDU on LE), or
    /// nil for nothing: a command with no usable identifier (zero) is ignored,
    /// and a command reject is never answered.
    static func answer(_ payload: [UInt8]) -> [UInt8]? {
        guard payload.count >= 4 else {
            // No whole header: nothing to answer, unless there is an identifier to answer to.
            guard payload.count >= 2, payload[1] != 0 else { return nil }
            return reject(identifier: payload[1], reason: 0x0000)
        }
        let code = payload[0], identifier = payload[1]
        let length = Int(payload[2]) | Int(payload[3]) << 8
        guard identifier != 0, code != commandReject else { return nil }
        let data = Array(payload[4...])
        guard length == data.count else { return reject(identifier: identifier, reason: 0x0000) }
        switch code {
        case connectionParameterUpdateRequest:
            // Only a peripheral sends one: rejected.
            guard data.count == 8 else { break }
            return response(code: 0x13, identifier: identifier, data: [0x01, 0x00])
        case leCreditBasedConnectionRequest:
            // No channel: destination 0, MTU 0, MPS 0, credits 0 and "PSM not supported".
            guard data.count == 10 else { break }
            return response(code: 0x15, identifier: identifier, data: [UInt8](repeating: 0, count: 8) + [0x02, 0x00])
        case enhancedCreditBasedConnectionRequest:
            // SPSM, MTU, MPS and credits, then one to five source channels.
            guard data.count >= 10, data.count <= 18, data.count % 2 == 0 else { break }
            let channels = (data.count - 8) / 2
            return response(
                code: 0x18, identifier: identifier,
                data: [UInt8](repeating: 0, count: 6) + [0x02, 0x00] + [UInt8](repeating: 0, count: 2 * channels))
        case disconnectionRequest:
            // The bridge has no channel but the fixed ones: whatever it names is unknown.
            guard data.count == 4 else { break }
            return reject(identifier: identifier, reason: 0x0002, data: data)
        default:
            break
        }
        return reject(identifier: identifier, reason: 0x0000)
    }

    private static func response(code: UInt8, identifier: UInt8, data: [UInt8]) -> [UInt8] {
        [code, identifier, UInt8(data.count & 0xff), UInt8(data.count >> 8)] + data
    }

    private static func reject(identifier: UInt8, reason: UInt16, data: [UInt8] = []) -> [UInt8] {
        response(code: commandReject, identifier: identifier, data: [UInt8(reason & 0xff), UInt8(reason >> 8)] + data)
    }
}
