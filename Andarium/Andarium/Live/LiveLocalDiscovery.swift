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
    private let hand: @Sendable (String) -> Int32
    /// Where the calls are made, one after another: switching the search off
    /// waits for it to end.
    private let calls: DispatchQueue
    /// The list last handed over, for a runtime that is loaded after it.
    private var wanted: String?
    /// Starts looking for a type and returns what ends the search. The states
    /// are the browser's, reported on the main queue.
    typealias Browse = (_ type: String, _ state: @escaping @Sendable (NWBrowser.State) -> Void) -> () -> Void
    private let browse: Browse
    private var endSearch: (() -> Void)?
    /// The number of the search in force: what an ended one still had to say is
    /// dropped.
    private var search = 0

    init(
        hand: @escaping @Sendable (String) -> Int32 = { kernarium_runtime_loader_set_local_discovery($0) },
        calls: DispatchQueue = DispatchQueue(label: "com.imxieyi.andarium.local-discovery", qos: .userInitiated),
        browse: @escaping Browse = { type, state in
            let browser = NWBrowser(for: .bonjour(type: type, domain: nil), using: .tcp)
            browser.stateUpdateHandler = state
            browser.start(queue: .main)
            return { browser.cancel() }
        }
    ) {
        self.hand = hand
        self.calls = calls
        self.browse = browse
    }

    func setLocalDiscovery(types: [String]) {
        let list = types.joined(separator: ",")
        wanted = list
        calls.async { [hand] in Self.apply(list, hand) }
    }

    /// The runtime is loaded: what was handed over before it was goes in, and is
    /// in when this returns, before the network is made.
    func runtimeLoaded() {
        guard let wanted else { return }
        calls.sync { [hand] in Self.apply(wanted, hand) }
    }

    private nonisolated static func apply(_ list: String, _ hand: (String) -> Int32) {
        let result = hand(list)
        if result != 0, result != -ENODEV { print("Andarium: the device search was not set (\(result))") }
    }

    func watchLocalNetwork(type: String, refused: @escaping @MainActor (Bool) -> Void) {
        stopWatchingLocalNetwork()
        let current = search
        endSearch = browse(type) { [weak self] state in
            MainActor.assumeIsolated {
                guard let self, self.search == current, let answer = Self.refusal(state) else { return }
                refused(answer)
            }
        }
    }

    func stopWatchingLocalNetwork() {
        search += 1
        endSearch?()
        endSearch = nil
    }

    isolated deinit {
        endSearch?()
    }

    /// Whether a browser's state says that iOS refuses the local network; nil
    /// when it says neither.
    nonisolated static func refusal(_ state: NWBrowser.State) -> Bool? {
        switch state {
        case .ready: false
        case .waiting(let error), .failed(let error):
            if case .dns(let code) = error, code == DNSServiceErrorType(kDNSServiceErr_PolicyDenied) {
                true
            } else {
                nil
            }
        default: nil
        }
    }
}
