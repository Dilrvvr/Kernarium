// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// The fixed channels of an LE link: reassembly, the signaling channel's refusals and the refusal of pairing.
struct BluetoothL2capTests {
    private func pdu(_ channel: UInt16, _ payload: [UInt8]) -> [UInt8] { L2capChannel.frame(channel: channel, payload: payload) }

    // MARK: Reassembly

    @Test func aPDUInOneFragmentIsServedAtOnce() {
        var reassembler = L2capReassembler()
        let items = reassembler.feed(boundary: 2, data: pdu(L2capChannel.att, [0x0a, 3, 0]))
        #expect(items == [.pdu(channel: 4, payload: [0x0a, 3, 0])])
        #expect(reassembler.pendingByteCount == 0)
    }

    @Test func aPDUInFragmentsIsPutBackTogether() {
        var reassembler = L2capReassembler()
        let whole = pdu(L2capChannel.att, Array(1...40))
        #expect(reassembler.feed(boundary: 0, data: Array(whole[0..<10])).isEmpty)
        #expect(reassembler.pendingByteCount == 6)
        #expect(reassembler.feed(boundary: 1, data: Array(whole[10..<30])).isEmpty)
        #expect(reassembler.feed(boundary: 1, data: Array(whole[30...])) == [.pdu(channel: 4, payload: Array(1...40))])
        #expect(reassembler.pendingByteCount == 0)
    }

    @Test func aHeaderSplitAcrossFragmentsIsRead() {
        var reassembler = L2capReassembler()
        let whole = pdu(L2capChannel.smp, [1, 2, 3])
        #expect(reassembler.feed(boundary: 0, data: Array(whole[0..<2])).isEmpty)
        #expect(reassembler.feed(boundary: 1, data: Array(whole[2..<5])).isEmpty)
        #expect(reassembler.feed(boundary: 1, data: Array(whole[5...])) == [.pdu(channel: 6, payload: [1, 2, 3])])
    }

    @Test func aContinuationWithNoStartIsADrop() {
        var reassembler = L2capReassembler()
        #expect(reassembler.feed(boundary: 1, data: [1, 2, 3]) == [.dropped])
    }

    @Test func aStartThatCutsAnUnfinishedPDUShortDropsIt() {
        var reassembler = L2capReassembler()
        let first = pdu(L2capChannel.att, Array(1...20))
        _ = reassembler.feed(boundary: 0, data: Array(first[0..<8]))
        let items = reassembler.feed(boundary: 0, data: pdu(L2capChannel.att, [0x0a, 1, 0]))
        #expect(items == [.dropped, .pdu(channel: 4, payload: [0x0a, 1, 0])])
    }

    @Test func aPDUOverTheBoundOfItsChannelIsDroppedAndItsFragmentsAreSkippedNotKept() {
        for (channel, limit) in [(L2capChannel.att, 521), (L2capChannel.signaling, 64), (L2capChannel.smp, 65)] {
            var reassembler = L2capReassembler()
            // At the bound: served, in fragments of 27.
            let exact = pdu(channel, [UInt8](repeating: 1, count: limit))
            var items: [L2capReassembler.Item] = []
            for (index, start) in stride(from: 0, to: exact.count, by: 27).enumerated() {
                items += reassembler.feed(boundary: index == 0 ? 0 : 1, data: Array(exact[start..<min(start + 27, exact.count)]))
            }
            #expect(items == [.pdu(channel: channel, payload: [UInt8](repeating: 1, count: limit))])
            // One over: dropped once, and nothing is kept while the rest of it goes by.
            let over = pdu(channel, [UInt8](repeating: 1, count: limit + 1))
            items = []
            var kept = 0
            for (index, start) in stride(from: 0, to: over.count, by: 27).enumerated() {
                items += reassembler.feed(boundary: index == 0 ? 0 : 1, data: Array(over[start..<min(start + 27, over.count)]))
                kept = max(kept, reassembler.pendingByteCount)
            }
            #expect(items == [.dropped])
            #expect(kept == 0)
            // The next PDU is served.
            #expect(reassembler.feed(boundary: 0, data: pdu(channel, [9])) == [.pdu(channel: channel, payload: [9])])
        }
    }

    @Test func aHugeDeclaredLengthIsNotBuffered() {
        var reassembler = L2capReassembler()
        let header: [UInt8] = [0xff, 0xff, 4, 0]
        #expect(reassembler.feed(boundary: 0, data: header + [1, 2, 3]) == [.dropped])
        #expect(reassembler.pendingByteCount == 0)
        // 65535 bytes of it still to come, in a thousand fragments of 64: no further drop, nothing kept.
        var dropped = 0
        for _ in 0..<1000 { dropped += reassembler.feed(boundary: 1, data: [UInt8](repeating: 0, count: 64)).count }
        #expect(dropped == 0)
        #expect(reassembler.pendingByteCount == 0)
    }

    @Test func aChannelTheBridgeDoesNotServeIsDropped() {
        var reassembler = L2capReassembler()
        #expect(reassembler.feed(boundary: 0, data: pdu(0x0040, [1, 2])) == [.dropped])
        #expect(reassembler.feed(boundary: 0, data: pdu(0x0001, [1])) == [.dropped])
    }

    @Test func moreDataThanTheHeaderSaysIsDropped() {
        var reassembler = L2capReassembler()
        #expect(reassembler.feed(boundary: 0, data: pdu(L2capChannel.att, [1, 2]) + [3]) == [.dropped])
        let whole = pdu(L2capChannel.att, [1, 2, 3, 4])
        _ = reassembler.feed(boundary: 0, data: Array(whole[0..<6]))
        #expect(reassembler.feed(boundary: 1, data: [9, 9, 9]) == [.dropped])
        #expect(reassembler.feed(boundary: 0, data: []) == [.dropped])
    }

    // MARK: Signaling

    @Test func aConnectionParameterUpdateRequestIsRejected() {
        let request: [UInt8] = [0x12, 7, 8, 0, 6, 0, 12, 0, 0, 0, 100, 0]
        #expect(L2capSignaling.answer(request) == [0x13, 7, 2, 0, 0x01, 0x00])
    }

    @Test func aCreditBasedConnectionRequestIsAnsweredPSMNotSupported() {
        let request: [UInt8] = [0x14, 3, 10, 0, 0x25, 0, 0x40, 0, 23, 0, 23, 0, 1, 0]
        #expect(L2capSignaling.answer(request) == [0x15, 3, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02, 0x00])
    }

    @Test func anEnhancedCreditBasedConnectionRequestIsAnsweredPSMNotSupportedForEachChannel() {
        let request: [UInt8] = [0x17, 5, 12, 0, 0x27, 0, 64, 0, 64, 0, 4, 0, 0x40, 0, 0x41, 0]
        #expect(L2capSignaling.answer(request) == [0x18, 5, 12, 0, 0, 0, 0, 0, 0, 0, 0x02, 0x00, 0, 0, 0, 0])
        // Five channels at most.
        let six: [UInt8] = [0x17, 5, 20, 0] + [UInt8](repeating: 0, count: 8) + [UInt8](repeating: 1, count: 12)
        #expect(L2capSignaling.answer(six) == [0x01, 5, 2, 0, 0, 0])
    }

    @Test func aDisconnectionRequestForAnUnknownChannelIsRejectedInvalidChannel() {
        let request: [UInt8] = [0x06, 9, 4, 0, 0x40, 0, 0x41, 0]
        #expect(L2capSignaling.answer(request) == [0x01, 9, 6, 0, 0x02, 0x00, 0x40, 0, 0x41, 0])
    }

    @Test func anythingElseIsRejectedNotUnderstood() {
        #expect(L2capSignaling.answer([0x08, 2, 0, 0]) == [0x01, 2, 2, 0, 0, 0])  // echo request
        #expect(L2capSignaling.answer([0x16, 2, 4, 0, 0x40, 0, 1, 0]) == [0x01, 2, 2, 0, 0, 0])  // credits for no channel
        #expect(L2capSignaling.answer([0x03, 2, 0, 0]) == [0x01, 2, 2, 0, 0, 0])
    }

    @Test func aMalformedCommandIsRejectedAndOneThatCannotBeAnsweredIsIgnored() {
        // Length field and data disagree.
        #expect(L2capSignaling.answer([0x12, 4, 8, 0, 1, 2]) == [0x01, 4, 2, 0, 0, 0])
        // A parameter update request with the wrong length.
        #expect(L2capSignaling.answer([0x12, 4, 2, 0, 1, 2]) == [0x01, 4, 2, 0, 0, 0])
        // Too short for a header, with an identifier, and with none.
        #expect(L2capSignaling.answer([0x12, 4, 8]) == [0x01, 4, 2, 0, 0, 0])
        #expect(L2capSignaling.answer([0x12]) == nil)
        #expect(L2capSignaling.answer([]) == nil)
        // Identifier zero is invalid, and a command reject is not answered.
        #expect(L2capSignaling.answer([0x12, 0, 8, 0, 6, 0, 12, 0, 0, 0, 100, 0]) == nil)
        #expect(L2capSignaling.answer([0x01, 4, 2, 0, 0, 0]) == nil)
    }

    // MARK: Pairing

    @Test func everyPairingPDUButPairingFailedIsAnsweredPairingNotSupported() {
        var refusal = SmpRefusal()
        // Pairing Request, Security Request, Pairing Public Key, and a code that does not exist.
        for (index, code) in [UInt8(0x01), 0x0b, 0x0c, 0x7f].enumerated() {
            let now = UInt64(index + 1) * 200 * BluetoothLimits.nanosecondsPerMillisecond
            #expect(refusal.answer([code, 1, 2], now: now) == .refused([0x05, 0x05]))
        }
        #expect(refusal.answer([0x05, 0x05], now: 10 * BluetoothLimits.nanosecondsPerSecond) == .ignored)
        #expect(refusal.answer([], now: 10 * BluetoothLimits.nanosecondsPerSecond) == .ignored)
    }

    @Test func theRefusalIsSentAtMostOnceIn100Milliseconds() {
        var refusal = SmpRefusal()
        let start = 5 * BluetoothLimits.nanosecondsPerSecond
        #expect(refusal.answer([0x01], now: start) == .refused([0x05, 0x05]))
        #expect(refusal.answer([0x01], now: start + 99 * BluetoothLimits.nanosecondsPerMillisecond) == .suppressed)
        #expect(refusal.answer([0x01], now: start + 100 * BluetoothLimits.nanosecondsPerMillisecond) == .refused([0x05, 0x05]))
        // A clock that went back is not "less than 100 ms".
        #expect(refusal.answer([0x01], now: start) == .refused([0x05, 0x05]))
    }
}
