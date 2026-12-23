// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Network
import dnssd

/// The device search on the real runtime and the real iOS: the service types go
/// to the runtime, and iOS's permission for the local network is watched by a
/// Bonjour browser of one of them, which iOS also asks the first time about.
@MainActor
final class LiveLocalDiscovery: LocalDiscoverySource {
    /// The runtime's call (runtime API 73), with the types separated by commas.
    private let hand: (String) -> Int32
    /// The list last handed over, for a runtime that is loaded after it.
    private var wanted: String?
    private var browser: NWBrowser?

    init(hand: @escaping (String) -> Int32 = { kernarium_runtime_loader_set_local_discovery($0) }) {
        self.hand = hand
    }

    func setLocalDiscovery(types: [String]) {
        wanted = types.joined(separator: ",")
        apply()
    }

    /// The runtime is loaded: what was handed over before it was goes in.
    func runtimeLoaded() {
        apply()
    }

    private func apply() {
        guard let wanted else { return }
        let result = hand(wanted)
        if result != 0, result != -ENODEV { print("Andarium: the device search was not set (\(result))") }
    }

    func watchLocalNetwork(type: String, refused: @escaping @MainActor (Bool) -> Void) {
        stopWatchingLocalNetwork()
        let browser = NWBrowser(for: .bonjour(type: type, domain: nil), using: .tcp)
        browser.stateUpdateHandler = { state in
            guard let answer = Self.refusal(state) else { return }
            Task { @MainActor in refused(answer) }
        }
        self.browser = browser
        browser.start(queue: .global(qos: .userInitiated))
    }

    func stopWatchingLocalNetwork() {
        browser?.cancel()
        browser = nil
    }

    /// Whether a browser's state says that iOS refuses the local network; nil
    /// when it says neither.
    nonisolated static func refusal(_ state: NWBrowser.State) -> Bool? {
        switch state {
        case .ready: false
        case .waiting(let error), .failed(let error):
            if case .dns(let code) = error, code == DNSServiceErrorType(kDNSServiceErr_PolicyDenied) { true } else { nil }
        default: nil
        }
    }
}
