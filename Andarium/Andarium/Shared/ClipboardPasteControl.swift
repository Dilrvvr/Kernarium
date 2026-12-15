// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI
import UIKit
import UniformTypeIdentifiers
import os

/// What the Paste control needs of the run's clipboard (`ClipboardSync`).
@MainActor
protocol ClipboardPasting: AnyObject {
    /// The control was tapped: a tap number for its load, or nil when the tap
    /// has none (the failure is already reported).
    func pasteControlActivated() -> Int?
    /// Registers how to cancel the load of the tap that is loading.
    func pasteControlLoading(cancel: @escaping () -> Void)
    /// The providers of `tapNo` finished loading: `body` is nil when they hold no text.
    func pasteControlLoaded(tapNo: Int, body: ClipboardFrame.Body?)
}

/// The load of one tap of the Paste control: the plain text of the first
/// provider that has text, and its HTML where it has that too; a copy with no
/// text in any item has nothing to paste. This is the one
/// place the device's pasteboard content is read for the control, and iOS
/// shows no prompt for it because the person tapped the system's control.
/// `done` is called once, on the main actor, unless the load was cancelled,
/// which ends it silently.
@MainActor
final class ClipboardPasteLoad {
    private var progresses: [Progress] = []
    private var provider: NSItemProvider?
    /// The text, held only while its HTML loads: the load ending takes it along, and no completion keeps it.
    private(set) var heldText: String?
    private var cancelled = false
    private var finished = false

    func start(providers: [NSItemProvider], done: @escaping @MainActor (ClipboardFrame.Body?) -> Void) {
        guard let provider = providers.first(where: { $0.canLoadObject(ofClass: NSString.self) }) else {
            finish(nil, done)
            return
        }
        self.provider = provider
        let plain = provider.loadObject(ofClass: NSString.self) { [weak self] object, _ in
            let text = (object as? NSString).map { String($0) }
            DispatchQueue.main.async {
                MainActor.assumeIsolated { self?.plainLoaded(text, done: done) }
            }
        }
        progresses.append(plain)
    }

    /// Ends the load without an answer: what it was loading is dropped.
    func cancel() {
        cancelled = true
        for progress in progresses { progress.cancel() }
        progresses = []
        provider = nil
        heldText = nil
    }

    private func plainLoaded(_ text: String?, done: @escaping @MainActor (ClipboardFrame.Body?) -> Void) {
        guard !cancelled else { return }
        guard let text else { return finish(nil, done) }
        let html = UTType.html.identifier
        // Markup of an item with no text is dropped: the host's rows for an empty copy take it from there.
        guard !text.isEmpty, let provider, provider.hasItemConformingToTypeIdentifier(html) else {
            return finish(ClipboardFrame.Body(plain: text), done)
        }
        heldText = text
        let loading = provider.loadDataRepresentation(forTypeIdentifier: html) { [weak self] data, _ in
            let markup = data.flatMap { String(data: $0, encoding: .utf8) }
            DispatchQueue.main.async {
                MainActor.assumeIsolated {
                    guard let self, !self.cancelled, let text = self.heldText else { return }
                    // HTML that cannot be read leaves the plain text, which is what the tap is for.
                    self.finish(ClipboardFrame.Body(plain: text, html: markup), done)
                }
            }
        }
        progresses.append(loading)
    }

    private func finish(_ body: ClipboardFrame.Body?, _ done: @MainActor (ClipboardFrame.Body?) -> Void) {
        guard !finished, !cancelled else { return }
        finished = true
        progresses = []
        provider = nil
        heldText = nil
        done(body)
    }
}

/// The system's Paste control, which reads the pasteboard on the person's tap
/// without a prompt, wired to the run's clipboard. Its label is the system's;
/// `hint` is the one thing said beside it to VoiceOver.
struct ClipboardPasteControl: UIViewRepresentable {
    let paste: any ClipboardPasting
    var hint: String?
    /// iOS reported no size for the control, so it would draw no button: what holds it takes it away.
    var unavailable: () -> Void = {}

    func makeUIView(context: Context) -> ClipboardPasteTarget {
        ClipboardPasteTarget(paste: paste, hint: hint, unavailable: unavailable)
    }

    func updateUIView(_ view: ClipboardPasteTarget, context: Context) { view.paste = paste }

    func sizeThatFits(_ proposal: ProposedViewSize, uiView view: ClipboardPasteTarget, context: Context) -> CGSize? {
        view.intrinsicContentSize
    }
}

/// The control and the object it pastes to: a view that takes plain text and
/// starts one load for each tap.
final class ClipboardPasteTarget: UIView {
    /// What the row gets while the system reports no size for the control: room for its words, and no less than the
    /// control's own height, below which iOS draws it blank and ignores taps.
    static let fallbackSize = CGSize(width: 100, height: 35)
    /// How often, and how many times, the control is asked for its size after it is in a window: the system reports
    /// it a moment later and lays nothing out when it does. The control stays hidden until it is laid out at that
    /// size, so it is never tappable anywhere else; after the last check it shows where it is. A control the system
    /// still reports no size for stays hidden and is `unavailable`: iOS has then drawn it blank and dead.
    static let sizeCheckInterval = DispatchTimeInterval.milliseconds(50)
    static let sizeChecks = 40

    private static let logger = Logger(subsystem: Bundle.main.bundleIdentifier ?? "Andarium", category: "clipboard")

    var paste: any ClipboardPasting
    let unavailable: () -> Void
    private let control: UIPasteControl
    private let controlSize: () -> CGSize
    /// The size the layout was last asked for.
    private(set) var measured = CGSize.zero
    private var load: ClipboardPasteLoad?

    /// `controlSize` is how the control's own size is read: the control's, unless a test gives another.
    init(
        paste: any ClipboardPasting, hint: String? = nil, controlSize: (() -> CGSize)? = nil,
        unavailable: @escaping () -> Void = {}
    ) {
        self.paste = paste
        self.unavailable = unavailable
        let configuration = UIPasteControl.Configuration()
        // As near the notices' bordered Dismiss as the system draws this control: their words on their fill, in
        // the same capsule. It is taller than theirs: below 34 points iOS draws it blank and ignores taps.
        configuration.displayMode = .labelOnly
        configuration.cornerStyle = .capsule
        configuration.baseBackgroundColor = NoticeBacking.borderedFill
        configuration.baseForegroundColor = NoticeBacking.buttonWords
        let system = UIPasteControl(configuration: configuration)
        control = system
        self.controlSize = controlSize ?? { system.intrinsicContentSize }
        super.init(frame: .zero)
        pasteConfiguration = UIPasteConfiguration(acceptableTypeIdentifiers: [UTType.plainText.identifier])
        control.target = self
        control.accessibilityHint = hint
        control.translatesAutoresizingMaskIntoConstraints = false
        addSubview(control)
        NSLayoutConstraint.activate([
            control.leadingAnchor.constraint(equalTo: leadingAnchor),
            control.trailingAnchor.constraint(equalTo: trailingAnchor),
            control.topAnchor.constraint(equalTo: topAnchor),
            control.bottomAnchor.constraint(equalTo: bottomAnchor),
        ])
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

    /// The control's own size, or the fallback while the system reports none.
    override var intrinsicContentSize: CGSize {
        let size = controlSize()
        return Self.isReported(size) ? size : Self.fallbackSize
    }

    private static func isReported(_ size: CGSize) -> Bool { size.width > 0 && size.height > 0 }

    override func didMoveToWindow() {
        super.didMoveToWindow()
        guard window != nil else { return }
        control.isHidden = true
        awaitSize(checksLeft: Self.sizeChecks)
    }

    private func awaitSize(checksLeft: Int) {
        guard window != nil else { return }
        remeasure()
        let size = controlSize()
        let placed = Self.isReported(size) && abs(bounds.width - size.width) < 1 && abs(bounds.height - size.height) < 1
        guard !placed, checksLeft > 0 else {
            if Self.isReported(size) {
                control.isHidden = false
            } else {
                Self.logger.error("iOS reported no size for the Paste control; the offer ends")
                unavailable()
            }
            return
        }
        // After minutes suspended, iOS can leave a new control blank until its target is set again.
        if !Self.isReported(size), checksLeft.isMultiple(of: 10) {
            control.target = nil
            control.target = self
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + Self.sizeCheckInterval) { [weak self] in
            self?.awaitSize(checksLeft: checksLeft - 1)
        }
    }

    override func layoutSubviews() {
        super.layoutSubviews()
        remeasure()
    }

    /// Asks the layout for the size again when the control's has changed; true when it asked.
    @discardableResult
    func remeasure() -> Bool {
        let size = intrinsicContentSize
        guard size != measured else { return false }
        measured = size
        invalidateIntrinsicContentSize()
        return true
    }

    override func paste(itemProviders: [NSItemProvider]) { tapped(itemProviders) }

    func tapped(_ providers: [NSItemProvider]) {
        let paste = paste
        guard let tapNo = paste.pasteControlActivated() else { return }
        let load = ClipboardPasteLoad()
        self.load = load
        // The tap ends the Paste card, which takes this view with it, so the load belongs to the tap and not to the
        // view: the run's clipboard holds it (and can cancel it) until it ends, and the answer goes to the
        // clipboard this tap was made on.
        paste.pasteControlLoading(cancel: { load.cancel() })
        load.start(providers: providers) { body in
            paste.pasteControlLoaded(tapNo: tapNo, body: body)
        }
    }
}
