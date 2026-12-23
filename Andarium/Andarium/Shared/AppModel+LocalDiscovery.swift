// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// The switch for finding devices on the local network in the model. The
/// guest's record holds the choice; the runtime is handed the listed service
/// types while it is on and none otherwise. iOS's permission is watched only
/// while the switch is on and its row shows.
extension AppModel {
    /// Where the search goes: the runtime, or the source a preview or a test plays.
    var localDiscoverySource: (any LocalDiscoverySource)? {
        #if DEBUG || ANDARIUM_PREVIEW
        if let scriptedLocalDiscovery { return scriptedLocalDiscovery }
        #endif
        return driver?.localDiscovery
    }

    /// Settings offers the switch: a normal run, whose runtime carries the
    /// search. Recovery has no network for it.
    var offersLocalDiscovery: Bool {
        guard case .running(.normal) = phase else { return false }
        return localDiscoverySource != nil
    }

    var findsLocalDevices: Bool { guest?.localDiscovery ?? false }

    /// The switch. It applies at once, to the Android that runs too.
    func setLocalDiscovery(_ on: Bool) {
        guard guest != nil, localDiscoverySource != nil else { return }
        guest?.localDiscovery = on
        persistNow()
        handLocalDiscoveryToRuntime()
        watchLocalNetworkAccess()
    }

    /// Hands the runtime the guest's choice, as a run starts and at every
    /// change: the list even when it is empty, so that no run keeps an earlier
    /// guest's.
    func handLocalDiscoveryToRuntime() {
        guard let source = localDiscoverySource, guest != nil else { return }
        source.setLocalDiscovery(types: findsLocalDevices ? LocalDiscovery.serviceTypes : [])
    }

    func localDiscoveryRowAppeared() {
        localDiscoveryRowShown = true
        watchLocalNetworkAccess()
    }

    func localDiscoveryRowDisappeared() {
        localDiscoveryRowShown = false
        watchLocalNetworkAccess()
    }

    /// Andarium came back to the front, from iOS's Settings perhaps: a watch
    /// under way starts again.
    func localDiscoveryBecameActive() {
        watchLocalNetworkAccess()
    }

    /// Starts or ends the watch of iOS's permission, as the switch and its row
    /// stand. What iOS last said stays while the row is away and goes with the
    /// switch.
    private func watchLocalNetworkAccess() {
        guard let source = localDiscoverySource else { return }
        let state = session
        guard findsLocalDevices, localDiscoveryRowShown, let type = LocalDiscovery.serviceTypes.first else {
            source.stopWatchingLocalNetwork()
            if !findsLocalDevices { state.localNetworkRefused = false }
            return
        }
        source.watchLocalNetwork(type: type) { [weak self] refused in
            guard let self, self.session === state, self.findsLocalDevices else { return }
            state.localNetworkRefused = refused
        }
    }
}
