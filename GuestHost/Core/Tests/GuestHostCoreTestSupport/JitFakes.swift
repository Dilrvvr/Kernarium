// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCore

/// The runtime's side as a test plays it.
@MainActor
public final class FakeDriver: JitDriver {
    public var attached = false
    public var fits = true
    public var answer = JitAnswer.ready
    /// The preparation does not answer until `letGo`.
    public var holds = false
    /// Runs when a held request can be released.
    public var didHold: (() -> Void)?
    /// A runtime that answers that no debugger is attached has none; a test
    /// may keep it attached to see what a start asks again.
    public var detaches = true
    public private(set) var asked: [(wanted: Bool, shape: JitShape)] = []
    /// How often the attachment was read.
    public private(set) var reads = 0
    private var held: CheckedContinuation<Void, Never>?

    public init() {}

    public func jitDebuggerAttached() -> Bool {
        reads += 1
        return attached
    }
    public func jitMemoryFits(_ shape: JitShape) -> Bool { fits }

    public func prepareJit(wanted: Bool, shape: JitShape) async -> JitAnswer {
        asked.append((wanted, shape))
        if holds {
            await withCheckedContinuation {
                held = $0
                didHold?()
            }
        }
        if answer == .noDebugger, detaches { attached = false }
        return answer
    }

    public func letGo() {
        holds = false
        held?.resume()
        held = nil
    }
}

/// The wait's clock: each sleep moves it on, so seconds take no time.
@MainActor
public final class StepClock {
    public var now: TimeInterval = 100
    public var step: TimeInterval = 1

    public init() {}
}

/// Every sentence the coordinator says.
@MainActor
public final class RecordedLines {
    public var all: [String] = []
    public var console: [String] = []

    public init() {}
}

/// A StikDebug that records what it was asked to open.
@MainActor
public final class FakeLink {
    public var installed = true
    public var opens = true
    public private(set) var opened: [URL] = []

    private let bundleIdentifier: String

    public init(bundleIdentifier: String) {
        self.bundleIdentifier = bundleIdentifier
    }

    public var link: StikDebugLink {
        StikDebugLink(
            canOpen: { [self] in installed },
            open: { [self] url in
                opened.append(url)
                return opens
            },
            bundleIdentifier: { [self] in bundleIdentifier },
            processIdentifier: { 4242 })
    }
}
