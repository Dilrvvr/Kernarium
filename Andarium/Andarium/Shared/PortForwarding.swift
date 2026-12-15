// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import Observation

/// Where port forwarding's runtime half comes from: the runtime's driver, and
/// the Simulator preview's and the tests' played source (`ScriptedPortForwarding`).
/// The runtime holds the forwards for the run and installs them while Android
/// runs; the app asks it for every change and saves exactly what it reports
/// applied (`AppModel.sendPortForward`).
@MainActor
protocol PortForwardingSource: AnyObject {
    /// Hands the runtime the guest's forwards and the switch for all as a run
    /// starts, before the boot, so they are installed with the network.
    func setPortForwards(_ forwards: [PortForward], on: Bool)
    /// What each forward is doing now. A forward missing from the answer is not
    /// served.
    func portForwardStates() -> [UUID: PortForwardState]
    /// One change to the forwards, settled within the runtime's own bound.
    func requestPortForward(_ request: PortForwardRequest) async -> PortForwardOutcome
    /// The check at a boot's end and at a return to the front: the runtime looks
    /// at every listener, UDP socket and accepted connection it holds, rebuilds
    /// a failed listener and ends a failed connection. Healthy ones are never
    /// touched. The list is brought to the saved forwards first: a forward of
    /// the runtime that no saved forward owns is removed, and one that is saved
    /// and missing is added. Whether the runtime's worker made its pass: a
    /// check that did not is no change to what the record holds.
    @discardableResult
    func checkPortForwards() async -> Bool
}

/// What the session knows of port forwarding. It lasts for one run.
@Observable
final class PortForwardingState {
    /// What each forward is doing, as the runtime last said.
    var states: [UUID: PortForwardState] = [:]
    /// This device's Wi-Fi address as last read; nil without one.
    var wifiAddress: String?
    /// A request is out: the checkmark, Back, the fields and the switches wait.
    var busy = false
    /// A forward's page holds a draft that is not applied. Settings cannot be
    /// swiped closed while it does.
    var draftPending = false
}

/// How a request ended, for the page that asked.
enum PortForwardResult: Equatable {
    /// The runtime applied it and the record holds it.
    case applied
    /// Not applied, with the reason to show and where.
    case refused(PortForwardProblem)
}

/// A reason a change was not applied, in words, and the place it shows.
struct PortForwardProblem: Equatable {
    enum Place: Equatable {
        case androidPort, devicePort
        /// The footer of "Other devices can connect".
        case otherDevices
    }

    let place: Place
    let text: String
}
