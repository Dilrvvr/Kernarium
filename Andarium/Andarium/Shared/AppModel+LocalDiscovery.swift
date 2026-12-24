// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// The switch for finding devices on the local network in the model. The
/// guest's record holds the choice; the runtime is handed the listed service
/// types while it is on and none otherwise. iOS's permission is watched only
/// while the switch is on and its row on Home shows, and never in the
/// background.
extension AppModel {
    /// Where the search goes: the runtime, or the source a preview or a test plays.
    var localDiscoverySource: (any LocalDiscoverySource)? {
        #if DEBUG || ANDARIUM_PREVIEW
        if let scriptedLocalDiscovery { return scriptedLocalDiscovery }
        #endif
        return driver?.localDiscovery
    }

    var findsLocalDevices: Bool { guest?.localDiscovery ?? false }

    /// The switch as Home shows it: the guest's choice is on and iOS has not
    /// refused the local network.
    var localDiscoveryShownOn: Bool { findsLocalDevices && !session.localNetworkRefused }

    /// The switch. Turning it on is where iOS asks for the local network. Once
    /// iOS has refused it there is nothing to ask: the person is offered
    /// Andarium's page in Settings, and the choice stays for when it is allowed.
    func setLocalDiscovery(_ on: Bool) {
        guard guest != nil, localDiscoverySource != nil else { return }
        if on, session.localNetworkRefused {
            permissionPrompt = .localNetwork
            return
        }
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

    /// Andarium left for the background. A loss of focus alone ends nothing:
    /// iOS's own question takes the focus.
    func localDiscoveryEnteredBackground() {
        localDiscoveryInBackground = true
        watchLocalNetworkAccess()
    }

    /// Andarium came back to the front, from iOS's Settings perhaps: a watch
    /// under way starts again.
    func localDiscoveryBecameActive() {
        localDiscoveryInBackground = false
        watchLocalNetworkAccess()
    }

    /// Starts or ends the watch of iOS's permission, as the switch, its row and
    /// the application stand. What iOS last said stays while the row is away
    /// and goes with the switch.
    private func watchLocalNetworkAccess() {
        guard let source = localDiscoverySource else { return }
        let state = session
        guard findsLocalDevices, localDiscoveryRowShown, !localDiscoveryInBackground,
            let type = LocalDiscovery.serviceTypes.first
        else {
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
