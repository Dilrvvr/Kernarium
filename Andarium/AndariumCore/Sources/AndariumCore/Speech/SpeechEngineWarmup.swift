// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Loads the speech engine while the guest boots. The first render of a launch takes over a second; the guest's
/// first pre-warm and sentence then meet a loaded engine. The render is hidden and ends the moment a session
/// opens, so it never delays speech.
@MainActor
public final class SpeechEngineWarmup {
    public static let timeout: TimeInterval = 4
    private let work: SpeechHostResources
    private let renderer: any SpeechRendering
    private let now: @MainActor () -> TimeInterval
    private var queue: [String] = []
    private var active: (token: UInt64, deadline: TimeInterval)?
    private var begun = false
    public var onChange: (@MainActor () -> Void)?

    public init(work: SpeechHostResources, renderer: any SpeechRendering, now: @escaping @MainActor () -> TimeInterval)
    {
        self.work = work
        self.renderer = renderer
        self.now = now
    }

    public var deadline: TimeInterval? { active?.deadline }

    /// Renders one short phrase per tag, in order, once in a run. Nothing happens when a render has already
    /// loaded the engine in this launch, or while the host is unavailable.
    public func begin(tags: [String]) {
        guard !begun, !work.engineLoaded, work.unavailable == nil, !tags.isEmpty else { return }
        begun = true
        queue = tags
        next()
    }

    public func poll() {
        if let active, now() >= active.deadline { cancel() }
    }

    /// Ends the render at once, as the guest's own use of the renderer comes first.
    public func cancel() {
        queue.removeAll()
        guard let warming = active else { return }
        active = nil
        renderer.cancelPrewarm(token: warming.token)
        onChange?()
    }

    private func next() {
        while active == nil, !queue.isEmpty {
            guard let voice = work.select(queue.removeFirst()) else { continue }
            let token = work.nextToken()
            guard renderer.prepare(voice: voice, token: token, prewarm: true) != nil else { continue }
            active = (token, now() + Self.timeout)
            renderer.render(
                "1.", rate: SpeechRate(rate: 100, pitch: 100), token: token, room: nil,
                submitted: { [weak self] in
                    guard let self else { return }
                    self.work.retention.rendered(at: self.now())
                }, receive: { [weak self] token, event in self?.rendered(token, event) })
        }
    }

    private func rendered(_ token: UInt64, _ event: SpeechRenderEvent) {
        guard active?.token == token else { return }
        switch event {
        case .finished:
            work.engineLoaded = true
            active = nil
            next()
        case .failed, .truncated:
            active = nil
            queue.removeAll()
        default: return
        }
        onChange?()
    }
}
