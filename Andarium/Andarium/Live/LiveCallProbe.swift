// SPDX-License-Identifier: GPL-2.0-or-later

#if !NO_BACKGROUND_MODES

import CallKit
import Foundation

/// Whether a call is connected now, as the system says it. The audio session
/// tells an application that a call began, and that it ended, only while the
/// application runs through it: one suspended behind the screen hears the
/// beginning and never the end, and a call that does not take the audio
/// session is not heard at all. The policy asks at every input
/// (`MediaBackground.callActive`), is told when the list changes
/// (`onChange`), and keeps a guest running only while the answer is no.
@MainActor
final class LiveCallProbe: NSObject, CXCallObserverDelegate {
    private let observer = CXCallObserver()
    /// Told when a call begins or ends, on the main queue.
    var onChange: (@MainActor () -> Void)?

    override init() {
        super.init()
        // The observer keeps its list of calls current for a delegate.
        observer.setDelegate(self, queue: .main)
    }

    nonisolated func callObserver(_ callObserver: CXCallObserver, callChanged call: CXCall) {
        MainActor.assumeIsolated { onChange?() }
    }

    /// Whether any call has begun and not ended; nil where the system has no
    /// calls to ask about (an iPad application on a Mac).
    var isCallConnected: Bool? {
        guard !ProcessInfo.processInfo.isiOSAppOnMac else { return nil }
        return observer.calls.contains { !$0.hasEnded }
    }
}

#else

// A build without background modes (`NO_BACKGROUND_MODES`) keeps no guest
// running behind the screen, so there is no call for one to give way to: this
// file declares nothing and the build does not load CallKit.

#endif
