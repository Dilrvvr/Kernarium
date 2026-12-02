// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Every bound the Bluetooth controller applies to what the guest drives, in
/// one place. The guest is hostile (root included): each length, count and
/// table it can grow has a bound here, and the controller's tests exceed each
/// one. What happens beyond a bound is stated beside it: a frame that cannot be
/// trusted again closes the stream (`BluetoothViolation`), anything else is
/// dropped and counted, or answered with the status the specification names.
public enum BluetoothLimits {
    // MARK: The stream

    /// The hello that opens each direction: "KBLE", a version and flags.
    public static let helloBytes = 8
    /// The guest's hello must arrive this long after the stream opens.
    public static let helloTimeout: UInt64 = 5 * nanosecondsPerSecond
    /// A command's parameters: the encoding's own bound (a `uint8` length).
    public static let commandParameters = 255
    /// The data of one ACL packet from the guest: the LE buffer size the
    /// controller reports. A longer one closes the stream.
    public static let aclData = 251
    /// What an ACL frame adds to its data on the stream: the type, the handle
    /// and flags, and the length.
    public static let aclFrameHeader = 5
    /// The body of a control frame. A longer one closes the stream.
    public static let controlBody = 32
    /// How much of a stream is looked at at once; the reader keeps nothing
    /// beyond a frame that has not all arrived.
    public static let streamReadBuffer = 4096
    /// The most a frame the guest sends can occupy: the type byte, the header
    /// (a command's three bytes, an ACL packet's four, a control frame's two)
    /// and the data of the largest.
    public static let largestGuestFrame = max(1 + 3 + commandParameters, 1 + 4 + aclData, 1 + 2 + controlBody)

    // MARK: Credits and links

    /// The LE ACL packets the controller can hold for the guest at once: its
    /// buffer count, so the most the guest can have sent and not had returned.
    public static let leCredits = 16
    /// Packets the controller cannot take (an unknown handle outside the grace
    /// of `endedHandleGrace`, broadcast flags, over the credits) in any
    /// `packetViolationWindow` of one stream; one more closes the stream.
    public static let packetViolationsBeforeClose = 64
    public static let packetViolationWindow: UInt64 = 60 * nanosecondsPerSecond
    /// A handle that ended is remembered this long, and this many of them: the
    /// guest's packets for it, in flight when it ended, are a race, not a violation.
    public static let endedHandleGrace: UInt64 = 2 * nanosecondsPerSecond
    public static let recentlyEndedHandles = 16
    /// A stream that passed its hello and stayed up this long was a good one: the
    /// reconnect delay starts over.
    public static let streamStable: UInt64 = 60 * nanosecondsPerSecond
    /// Live links.
    public static let links = 4
    /// The largest connection handle (the specification's 0x0EFF).
    public static let largestHandle: UInt16 = 0x0EFF
    /// Credits of one handle are returned in one event within this time.
    public static let creditBatch: UInt64 = 10 * nanosecondsPerMillisecond

    // MARK: Lists and tables

    /// The filter accept list.
    public static let acceptList = 16
    /// Radio connects pending at once for one create-connection procedure; the
    /// most recently seen peers are asked first.
    public static let pendingConnects = 8
    /// Entries of the duplicate filter of one scan; the oldest is forgotten.
    public static let duplicateFilter = 256
    /// Addresses remembered with when they were last heard (any address, not
    /// only the accept list's), the least recently heard going first.
    public static let heardAddresses = 256
    /// A candidate of a create-connection procedure whose radio connect failed
    /// is asked again after these delays, and its failure after the last of them
    /// ends the procedure (so `connectRetryDelays.count + 1` failures).
    public static let connectRetryDelays: [UInt64] = [1 * nanosecondsPerSecond, 2 * nanosecondsPerSecond]
    /// Peers the guest disconnected that are remembered, for the hold-off.
    public static let disconnectedPeers = 16

    // MARK: Output to the guest

    /// Bytes waiting for the guest to read, in all. A frame that must be
    /// delivered and does not fit means the guest is not reading: the stream is
    /// closed.
    public static let outbound = 256 * 1024
    /// The layer's ACL data is refused (not a violation) when the PDU, whole as
    /// it goes on the stream, would take what waits for the guest above this much,
    /// and the layer is told when it falls to `outboundRoom`. Mandatory events
    /// then always have the rest of the output, which is the same much.
    public static let outboundForLayer = 128 * 1024
    /// The output falls to this much after a refusal: the layer may offer again.
    public static let outboundRoom = 64 * 1024
    /// Calls from the layer made while a layer call was on the stack, that are
    /// kept to run once the controller's own work has returned; more than this
    /// in one drain (those kept while it runs included) is a seam fault.
    public static let deferredLayerCalls = 64
    /// Advertising reports are dropped (counted) while this much is waiting.
    public static let outboundForReports = 64 * 1024

    // MARK: Rates

    /// Advertising reports passed to the guest for each peer in any second
    /// (a trailing window; Reset and open do not renew it).
    public static let reportsPerPeerPerSecond = 10
    /// Advertising reports passed to the guest in any second, in all.
    public static let reportsPerSecond = 100
    /// The radio's scan is started at most this many times a second.
    public static let scanStartsPerSecond = 2
    /// A peer the guest disconnected is not connected again for this long.
    public static let reconnectHoldOff: UInt64 = nanosecondsPerSecond
    /// An inquiry (which finds nothing) lasts its length, but never longer.
    public static let inquiryLimit: UInt64 = 15 * nanosecondsPerSecond
    /// Unknown opcodes kept by number in the counters (the rest are counted).
    public static let unknownOpcodesKept = 64
    /// A read of a link's signal strength reaches the radio at most this often.
    public static let rssiRead: UInt64 = nanosecondsPerSecond

    // MARK: Closing the stream

    /// Violation closes in one run after which the stream is not opened again.
    public static let violationClosesPerRun = 3
    /// The delays before connecting again, in seconds; the last repeats.
    public static let reconnectDelays: [Double] = [0.5, 1, 2, 4, 8]

    /// How long to wait before the connection attempt after `failures`
    /// attempts in a row that did not last.
    public static func reconnectDelay(afterFailures failures: Int) -> Double {
        reconnectDelays[min(max(failures, 1), reconnectDelays.count) - 1]
    }

    // MARK: L2CAP, pairing and ATT (the bridge)

    /// The largest L2CAP payload (the length field of the basic header) the
    /// bridge reassembles for each fixed channel it serves; a longer PDU is
    /// dropped, counted, and its fragments skipped without being kept.
    public static let l2capAttPayload = 521
    public static let l2capSignalingPayload = 64
    public static let l2capSmpPayload = 65
    /// L2CAP drops (a bad length, a continuation without a start, a channel
    /// the bridge does not serve, a PDU it cannot answer) in any
    /// `l2capDropWindow` of one link; the last one ends the link.
    public static let l2capDropsBeforeDisconnect = 32
    public static let l2capDropWindow: UInt64 = 60 * nanosecondsPerSecond
    /// Signaling and pairing answers a link holds for the guest while the
    /// output is full. A PDU that would add another is dropped, as an L2CAP drop.
    public static let controlResponsesQueued = 8
    /// The refusal of pairing is sent at most this often for one link.
    public static let smpRefusalInterval: UInt64 = 100 * nanosecondsPerMillisecond
    /// The ATT MTU: at least the default, at most what the design offers.
    public static let attMinimumMTU = 23
    public static let attMaximumMTU = 517
    /// An attribute value, read or written: a longer one is cut (a read, a
    /// notification) or refused (a write).
    public static let attributeValue = 512
    /// Handles of a link's attribute table (the synthetic services included),
    /// the services of the peer the table takes, and the descriptors it keeps
    /// for each characteristic. What does not fit is left out and counted.
    public static let attributeHandles = 1024
    public static let tableServices = 64
    public static let descriptorsPerCharacteristic = 8
    /// The name the table gives the Device Name characteristic.
    public static let deviceNameBytes = 248
    /// Guest requests that wait behind the one being served, and the requests
    /// dropped (counted) in any `attQueueDropWindow` of one link, the last of
    /// which ends the link.
    public static let queuedAttRequests = 4
    public static let attQueueDropsBeforeDisconnect = 16
    public static let attQueueDropWindow: UInt64 = 60 * nanosecondsPerSecond
    /// The values of the last reads of a link, kept for blob reads (the
    /// least recently read is forgotten first).
    public static let readCacheBytes = 64 * 1024
    /// Prepared writes of a link: more is "prepare queue full" (0x09).
    public static let prepareQueueEntries = 64
    public static let prepareQueueBytes = 8 * 1024
    /// Writes without response that wait for the radio, for a link; the guest's
    /// credit of each is held until it is handed on, so the guest stops sending.
    public static let writeWithoutResponseEntries = 64
    public static let writeWithoutResponseBytes = 32 * 1024
    /// Notifications waiting for the guest, for a link: the oldest is dropped.
    public static let notificationEntries = 64
    public static let notificationBytes = 32 * 1024
    /// Indications waiting behind the one outstanding: the newest is dropped.
    public static let queuedIndications = 32
    /// Radio operations a link has out at a time across the peer's database changes: the subscriptions the bridge
    /// restores and ends, the guest's request that a change retired (it holds its place until the radio answers), and
    /// the discovery. What would be the next waits for an answer.
    public static let radioOperationsPerLink = 32
    /// Of those, the subscriptions and the retired requests: one place is kept for the discovery that a database
    /// change starts, so that a link never has more than `radioOperationsPerLink` operations out at the radio.
    public static let notifyOperationsPerLink = radioOperationsPerLink - 1
    /// The guest confirms an indication within this time, or its link ends.
    public static let indicationConfirmation: UInt64 = 30 * nanosecondsPerSecond
    /// The radio discovers a peer's attributes within this time, else the
    /// request held for it is answered 0x0e; the second failure ends the link.
    public static let discoveryTimeout: UInt64 = 20 * nanosecondsPerSecond
    public static let discoveryFailuresBeforeDisconnect = 2
    /// The radio answers a read, a write or a notify change within this time
    /// (ATT's own transaction timeout), else the link ends.
    public static let attTransaction: UInt64 = 30 * nanosecondsPerSecond
    /// The peers whose keys the bridge keeps (the least recently heard goes
    /// first, never a linked or wanted one).
    public static let peerKeys = 256
    /// What the bridge admits of a radio that talks without being asked, per call it is inside and
    /// while its posted work has not run: events of the kinds that are not state (advertisements and values)
    /// beyond these are dropped and counted. State (a connect result, a disconnect, a power change, readiness, a
    /// discovery result, a change of services, an RSSI, the answer to the write or the subscription a link waits for)
    /// is never dropped: it is kept as its latest, one for each peer, operation and kind, and only while the bridge
    /// waits for it.
    public static let deferredRadioEvents = 1024
    public static let queuedAdvertisementReports = 256
    /// Entries the bridge reads of a list the radio gives (the services of a
    /// tree, the UUIDs of an advertisement, the service data of one).
    public static let advertisementListEntries = 64
    /// What an advertisement can hold: a legacy advertising PDU's data.
    public static let advertisingData = 31

    // MARK: The radio and the session (the application's side of the seam)

    /// A connect is held while the previous connect or connection of its peripheral is being ended, at most this long
    /// from the cancel (Core Bluetooth may say nothing at all).
    public static let radioEndWait: UInt64 = 2 * nanosecondsPerSecond
    /// A discovery chain that has not ended by then is abandoned and answered failed.
    public static let radioChainTimeout: UInt64 = discoveryTimeout
    /// A connect for a peripheral is made no sooner than this after its previous connect or cancel, and the radio
    /// makes at most `radioConnectsPerSecond` of them in any second, in all peripherals together.
    public static let radioConnectSpacing: UInt64 = nanosecondsPerSecond
    public static let radioConnectsPerSecond = 8
    /// Away from the front this long ends every link, measured on the monotonic clock.
    public static let awayLimit: UInt64 = 180 * nanosecondsPerSecond
    /// The session's attempts to reach the guest's HAL: one every `connectAttemptInterval`, each bounded by
    /// `connectAttemptBound` milliseconds, until `connectGiveUp` after the boot completed.
    public static let connectAttemptInterval: UInt64 = 250 * nanosecondsPerMillisecond
    public static let connectAttemptBoundMilliseconds = 1000
    public static let connectGiveUp: UInt64 = 60 * nanosecondsPerSecond

    // MARK: Memory

    /// What the controller's own accounting may reach with every bound full.
    public static let memoryCeiling = 2 * 1024 * 1024

    public static let nanosecondsPerSecond: UInt64 = 1_000_000_000
    public static let nanosecondsPerMillisecond: UInt64 = 1_000_000
}

/// Why the controller ended a stream. Every close is one of these, recorded in
/// the counters; the reconnect that follows is the owner's.
public enum BluetoothViolation: String, CaseIterable, Sendable {
    /// The hello was not "KBLE", version 1, flags 0.
    case badHello
    /// No hello within `BluetoothLimits.helloTimeout`.
    case helloTimeout
    /// A frame type the guest does not send.
    case unknownFrameType
    /// A control kind the guest does not send.
    case unknownControl
    /// An ACL packet of more than `BluetoothLimits.aclData` bytes.
    case oversizedACL
    /// A control body of more than `BluetoothLimits.controlBody` bytes.
    case oversizedControl
    /// A command before the controller was ready (or after it was closed).
    case commandBeforeReady
    /// An ACL packet before the controller was ready.
    case aclBeforeReady
    /// More than `BluetoothLimits.packetViolationsBeforeClose` packets that
    /// the controller could not take.
    case packetFlood
    /// The guest is not reading what the controller must deliver.
    case outboundOverflow
    /// The layer below broke its contract (more than
    /// `BluetoothLimits.deferredLayerCalls` calls made from inside its own
    /// calls in one drain), or the run used every number an attempt can have.
    case seamFault
}

/// What happened in a run, as numbers and classes only: never an address, a
/// name, a key or a value (the bug report prints these).
public struct BluetoothCounters: Equatable, Sendable {
    public var streamOpens = 0
    /// Streams the owner closed (or lost), by violation, and those without one.
    public var violationCloses: [BluetoothViolation: Int] = [:]
    public var otherCloses = 0
    public var linksOpened = 0
    /// Links that ended because the guest disconnected them, the radio ended
    /// them, or the controller was reset or closed.
    public var linksEndedByGuest = 0
    public var linksEndedByRadio = 0
    public var linksEndedByReset = 0
    public var commandsAnswered = 0
    /// Commands shorter than their fixed parameters.
    public var commandsTooShort = 0
    /// Commands the controller does not handle, and the first of their opcodes
    /// (`BluetoothLimits.unknownOpcodesKept`), each once, in order of arrival.
    public var unknownCommands = 0
    public var unknownOpcodes: [UInt16] = []
    public var aclUnknownHandle = 0
    /// Packets with broadcast flags, or the reserved packet boundary.
    public var aclBadFlags = 0
    public var aclOverCredit = 0
    public var reportsDroppedByRate = 0
    public var reportsDroppedByOutput = 0
    public var framesDroppedByOutput = 0
    /// Calls of the layer below made from inside a call to it (the contract
    /// forbids it), and the data it offered that the controller refused.
    public var layerReentries = 0
    public var aclRefused = 0

    public var totalViolationCloses: Int { violationCloses.values.reduce(0, +) }

    public init() {}
}
