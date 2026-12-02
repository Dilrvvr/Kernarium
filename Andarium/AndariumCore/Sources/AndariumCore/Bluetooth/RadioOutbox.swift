// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What a radio says to the bridge, and when. The Live radio keeps its `RadioAttribution` here and puts everything it
/// has to say in it (the attribution's reports, and its own events through `RadioAttribution.post`); this type says it
/// from a block posted on the radio's queue, never from inside a call of the bridge or a callback of Core Bluetooth
/// (obligation O8 of `BluetoothRadio`), because what the bridge answers is a call at the radio, and a call at Core
/// Bluetooth from inside its own callback is not what the radio's rules were written for.
///
/// One block is posted for any number of items (`schedule` is coalesced). A pass says at most `itemsPerPass` items, one
/// at a time and taking the next only after the bridge has returned from the last, so what the bridge does with one item
/// (it ends an operation) withdraws the items of that operation that follow; if more remain, the pass posts the next.
/// After release nothing is said.
public final class RadioOutbox {
    /// The most items one pass says before the queue is let go.
    public static let itemsPerPass = 64

    /// The decisions and what waits to be said.
    public var attribution: RadioAttribution
    /// The bridge side (the gate). Held weakly: the bridge's layers hold the radio.
    public weak var events: (any BluetoothRadioEvents)?
    /// Called after every pass, for the owner's bookkeeping.
    public var activity: (() -> Void)?
    /// Posts a block on the radio's queue. The block must not run before the call returns.
    private let post: (@escaping () -> Void) -> Void
    private var scheduled = false
    public private(set) var released = false
    /// How many passes ran, and how many items they said (for the tests).
    public private(set) var passes = 0
    public private(set) var itemsSaid = 0

    public init(attribution: RadioAttribution, post: @escaping (@escaping () -> Void) -> Void) {
        self.attribution = attribution
        self.post = post
    }

    /// After release nothing is said: the items that wait are dropped, and so is the bridge.
    public func release() {
        released = true
        events = nil
        activity = nil
    }

    /// Posts a pass if something waits and none is posted.
    public func schedule() {
        guard !released, !scheduled, attribution.hasReports else { return }
        scheduled = true
        post { [weak self] in self?.pass() }
    }

    /// Posts a pass even when nothing waits, so that the owner's bookkeeping (`activity`) follows what a callback of
    /// Core Bluetooth changed, after the callback has returned.
    public func touch() {
        guard !released, !scheduled else { return }
        scheduled = true
        post { [weak self] in self?.pass() }
    }

    private func pass() {
        scheduled = false
        guard !released else { return }
        passes += 1
        var said = 0
        while said < Self.itemsPerPass, !released, let item = attribution.takeNext() {
            said += 1
            itemsSaid += 1
            deliver(item)
        }
        schedule()
        activity?()
    }

    private func deliver(_ item: RadioOutgoing) {
        guard let events else { return }
        switch item {
        case .report(.connected(let peer, let operation)): events.radioConnected(peer, operation)
        case .report(.connectFailed(let peer, let operation, let error)): events.radioConnectFailed(peer, operation, error)
        case .report(.disconnected(let peer, let operation, let error)): events.radioDisconnected(peer, operation, error)
        case .report(.discovered(let peer, let operation, let result)): events.radioDiscovered(peer, operation, result)
        case .event(.power(let power)): events.radioPower(power)
        case .event(.advertisement(let advertisement)): events.radioAdvertisement(advertisement)
        case .event(.servicesChanged(let peer)): events.radioServicesChanged(peer)
        case .event(.value(let peer, let attribute, let result)): events.radioValue(peer, attribute, result)
        case .event(.wrote(let peer, let attribute, let error)): events.radioWrote(peer, attribute, error)
        case .event(.notifyState(let peer, let attribute, let error)): events.radioNotifyState(peer, attribute, error)
        case .event(.readyToWrite(let peer)): events.radioReadyToWriteWithoutResponse(peer)
        case .event(.rssi(let peer, let rssi)): events.radioRSSI(peer, rssi)
        }
    }
}
