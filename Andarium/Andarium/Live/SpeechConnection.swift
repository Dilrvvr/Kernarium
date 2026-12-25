// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// Owns connection attempts and separates the transport lifetime from the
/// guest's wire generation. Each consumer gets the same epoch on every frame.
@MainActor
final class SpeechConnection {
    enum Event {
        case attemptFailed
        case opened(UInt64)
        case frame(UInt64, Data)
        /// The guest's end of an open connection ended it, or the transport failed; `closed` follows at once.
        /// A close the app makes is only `closed`.
        case lost(UInt64)
        case closed(UInt64)
    }

    private let opener: any GuestStreamOpener
    private let sleep: @Sendable (Duration) async throws -> Void
    private let deliver: (Event) -> Void
    private var running = false
    private var askable = false
    private var nextDelay = 1
    private var retry: Task<Void, Never>?
    private var stream: SpeechStream?
    private var nextEpoch: UInt64 = 0
    private(set) var epoch: UInt64?

    init(opener: any GuestStreamOpener = SpeechConnector(),
         sleep: @escaping @Sendable (Duration) async throws -> Void = { try await Task.sleep(for: $0) },
         deliver: @escaping (Event) -> Void) {
        self.opener = opener
        self.sleep = sleep
        self.deliver = deliver
    }

    isolated deinit {
        retry?.cancel()
        stream?.close()
    }

    func setAskable(_ askable: Bool) {
        guard askable != self.askable else { return }
        self.askable = askable
        if askable { connect() }
        else { close() }
    }

    func guestWillStart() {
        running = true
        nextDelay = 1
        connect()
    }

    func guestDidStop() {
        running = false
        close()
    }

    func send(_ bytes: Data, epoch: UInt64) {
        guard self.epoch == epoch else { return }
        stream?.send(bytes)
    }

    func setReadingPaused(_ paused: Bool) { stream?.setReadingPaused(paused) }

    func didPair(epoch: UInt64) {
        if self.epoch == epoch { nextDelay = 1 }
    }

    func drop(epoch: UInt64) {
        guard self.epoch == epoch else { return }
        close()
        backOff()
    }

    private func connect() {
        guard running, askable, retry == nil, stream == nil else { return }
        nextEpoch += 1
        let connecting = nextEpoch
        let stream = SpeechStream(opener: opener) { [weak self] event in
            self?.streamEvent(event, epoch: connecting)
        }
        self.stream = stream
        stream.open()
    }

    private func streamEvent(_ event: SpeechStream.Event, epoch: UInt64) {
        guard running, askable, epoch == nextEpoch, stream != nil else { return }
        switch event {
        case .opened:
            self.epoch = epoch
            deliver(.opened(epoch))
        case .frame(let bytes):
            guard self.epoch == epoch else { return }
            deliver(.frame(epoch, bytes))
        case .attemptFailed:
            deliver(.attemptFailed)
            close()
            backOff()
        case .lost:
            deliver(.lost(epoch))
            close()
            backOff()
        }
    }

    private func close() {
        retry?.cancel()
        retry = nil
        stream?.close()
        stream = nil
        if let closed = epoch {
            epoch = nil
            deliver(.closed(closed))
        }
    }

    private func backOff() {
        guard running, askable, stream == nil, retry == nil else { return }
        let delay = nextDelay
        nextDelay = min(delay * 2, 30)
        retry = Task { [weak self, sleep] in
            do { try await sleep(.seconds(delay)) } catch { return }
            guard !Task.isCancelled, let self else { return }
            self.retry = nil
            self.connect()
        }
    }
}
