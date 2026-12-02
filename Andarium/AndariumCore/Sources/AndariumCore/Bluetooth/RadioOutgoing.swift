// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What the radio says to the bridge besides the reports of a connect or a discovery: its power, an advertisement it
/// heard, and what a link's attributes answer. The Live radio never calls the bridge from inside a delegate callback of
/// Core Bluetooth: it puts each of these in the attribution's outgoing queue (`RadioAttribution.post`) and says them
/// one at a time from a posted block of the radio's queue.
public enum RadioEvent: Equatable, Sendable {
    case power(RadioPower)
    case advertisement(Advertisement)
    case servicesChanged(PeerKey)
    case value(PeerKey, AttributeID, Result<[UInt8], RadioError>)
    case wrote(PeerKey, AttributeID, RadioError?)
    case notifyState(PeerKey, AttributeID, RadioError?)
    case readyToWrite(PeerKey)
    case rssi(PeerKey, Int8)

    /// The peer whose link the event is about, or nil for an event that is no link's (the power, an advertisement). An
    /// event of a link is withdrawn with the link: when the bridge ends it, or the power leaves `on`.
    public var linkPeer: PeerKey? {
        switch self {
        case .power, .advertisement:
            nil
        case .servicesChanged(let peer), .value(let peer, _, _), .wrote(let peer, _, _), .notifyState(let peer, _, _),
            .readyToWrite(let peer), .rssi(let peer, _):
            peer
        }
    }
}

/// One thing the radio has to say, in the order it came.
public enum RadioOutgoing: Equatable, Sendable {
    case report(RadioAttribution.Report)
    case event(RadioEvent)
}
