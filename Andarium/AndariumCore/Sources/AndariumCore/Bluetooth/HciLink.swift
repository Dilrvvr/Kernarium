// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What an ACL packet of the guest became in the layer below the controller.
public enum HciACLDisposition: Sendable {
    /// The packet was taken (or dropped): its buffer is free, so the controller
    /// returns the credit.
    case consumed
    /// The packet waits for the radio. The credit is returned when the layer
    /// calls `HciLinkEvents.linkReleaseCredit`; the guest, out of credits,
    /// stops sending. That is the back-pressure of a write the radio cannot take.
    case held
}

/// One advertisement the radio heard, as the controller's report: the address
/// is the synthetic one the layer below derived, the data is what the layer
/// synthesised from the radio's advertisement (at most 31 bytes), and the scan
/// response is passed to an active scan only.
public struct HciAdvertisingReport: Equatable, Sendable {
    public var address: HciAddress
    public var connectable: Bool
    public var data: [UInt8]
    public var scanResponse: [UInt8]?
    /// 127 when the radio did not say.
    public var rssi: Int8

    public init(address: HciAddress, connectable: Bool, data: [UInt8], scanResponse: [UInt8]? = nil, rssi: Int8 = 127) {
        self.address = address
        self.connectable = connectable
        self.data = data
        self.scanResponse = scanResponse
        self.rssi = rssi
    }
}

/// One radio connect the controller asked of the layer below, as a number that
/// rises through the run, is never used twice (after 2^32 - 1 attempts the stream
/// is closed instead) and survives a Reset. The layer answers each attempt at
/// most once, by the attempt, and never after the controller cancelled it or reset
/// the layer; an answer for an attempt that is not live is inert.
public struct HciConnectAttempt: Hashable, Sendable {
    public let raw: UInt32

    public init(raw: UInt32) { self.raw = raw }
}

/// What the controller asks of the layer below it: the radio, behind the
/// layers that turn its peers into addresses and its attributes into L2CAP and
/// ATT (the bridge, which keeps the keys of the radio's peers; the controller
/// knows addresses and handles only).
///
/// The contract, both directions:
/// - Every call, in both directions, is on the controller's queue, and returns
///   at once.
/// - No `HciLinkEvents` call may be made while an `HciLinkLayer` call is on the
///   stack: the layer posts its results to the queue. The controller counts a
///   call made that way, asserts in a Debug build, and runs it in order once its
///   own work has returned: after the guest's frame that led to the layer call,
///   or when any other entry point returns. More than 64 calls kept in one drain
///   (those kept while it runs included) is a seam fault: the stream is closed.
///   A `linkConnected` made that way is answered nil and counts as a failed
///   attempt; a `linkACL` is answered false, counts toward no bound and nothing
///   of it is kept (the layer keeps the PDU and is told through `outputRoom`).
/// - `outputRoom` is told at most once for each entry point of the controller
///   (the guest's bytes, the owner's reading and timer, a call of the layer),
///   when its drain ends. An offer made from inside `outputRoom` is refused and
///   owed to the next entry point, so a layer that always offers again is told
///   once per entry point and never in a loop; the controller makes no entry
///   point and no wake of its own for it. An offer that is refused while the
///   controller resets the layer (when a stream opens or ends) is owed nothing:
///   a reset drops every link, so there is no handle left to offer for.
/// - The answer of `linkConnected` is the controller's last word on the link:
///   the handle is returned only if the stream is still open and the link is
///   live after the calls the layer made while it was answered, and the owner
///   hears of a close from the entry point's return, never from inside a layer
///   call.
/// - The controller holds the layer strongly; the layer holds the controller
///   weakly.
/// - Each radio connect the layer makes has its own operation number, and what
///   the radio says of an older connect to the same peer is inert at the layer
///   (the radio serializes connects to one peripheral, `Radio.swift`). A cancel
///   can come for an attempt that never failed: a retry that is due takes the
///   slot of the last candidate in line when every slot is taken.
public protocol HciLinkLayer: AnyObject {
    /// Scans, or stops scanning, as the guest's scan says. The controller
    /// starts a scan at most twice a second, however fast the guest toggles.
    func setScanning(_ on: Bool)
    /// The addresses an open create-connection procedure wants (the accept
    /// list, or the one peer), empty when it ends. The layer keeps their keys
    /// and, while one has no key, scans to learn it.
    func setWanted(_ addresses: [HciAddress])
    /// Connects to a peer. False when the layer does not know the peer (it has
    /// not heard it): the attempt is dead, no answer comes for it, and the
    /// controller asks again with a new attempt when the peer is next heard.
    func connect(_ address: HciAddress, attempt: HciConnectAttempt) -> Bool
    /// Ends an attempt. No answer for it follows.
    func cancelConnect(_ attempt: HciConnectAttempt)
    /// Ends a link the guest disconnected. No event is wanted for it.
    func disconnect(handle: UInt16)
    /// An ACL packet of the guest on a live link, with its packet boundary flag
    /// (0 or 2 first, 1 continuing). The layer reassembles. It may answer
    /// `held` and call `linkReleaseCredit` only after this call returned.
    func sendACL(handle: UInt16, boundary: UInt8, data: [UInt8]) -> HciACLDisposition
    /// Asks for the link's signal strength, answered by `linkRSSI`.
    func readRSSI(handle: UInt16)
    /// The output toward the guest fell to 64 KiB after `linkACL` refused data,
    /// or the drain of an entry point ended after a PDU offered from inside a
    /// layer call was refused (once for each entry point): the layer may offer
    /// what it kept (it posts, it does not call back from here).
    func outputRoom()
    /// Drops every link, attempt, wanted address and scan: the controller was
    /// reset or closed.
    func reset()
}

/// What the layer below tells the controller. Every call is on the
/// controller's queue, and none is made from inside a `HciLinkLayer` call.
public protocol HciLinkEvents: AnyObject {
    /// An advertisement was heard. The controller applies the guest's scan and
    /// filter settings, so the layer sends every one it hears, also when only
    /// a connect needs it.
    func linkAdvertisement(_ report: HciAdvertisingReport)
    /// The radio connected the attempt. The answer is the new link's handle, or
    /// nil when the controller wants no link (the attempt is not live: it was
    /// cancelled, or the procedure ended, or the call was made from inside a
    /// layer call): the layer then disconnects the radio link and never reports it.
    func linkConnected(_ attempt: HciConnectAttempt) -> UInt16?
    /// The radio failed the attempt. Ignored when the attempt is not live.
    func linkConnectFailed(_ attempt: HciConnectAttempt)
    /// A link ended, with the HCI reason (0x08 timeout, 0x13 remote user,
    /// 0x3e failed to be established, and so on).
    func linkDisconnected(handle: UInt16, reason: UInt8)
    /// An L2CAP PDU for the guest; the controller fragments it. False when the
    /// controller did not take it (not a violation): the output and the whole PDU,
    /// every ACL frame with its header, would be more than 128 KiB, or the call
    /// was made from inside a layer call. The layer keeps the PDU, in its order,
    /// and offers it again after `outputRoom`.
    func linkACL(handle: UInt16, pdu: [UInt8]) -> Bool
    /// The credit of a packet that `sendACL` answered `held`.
    func linkReleaseCredit(handle: UInt16)
    func linkRSSI(handle: UInt16, rssi: Int8)
}
