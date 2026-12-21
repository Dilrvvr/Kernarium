// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI
import UIKit

/// What Display says of the resolution. The written resolution has no-break
/// spaces and is the same in every language; VoiceOver reads "×" as
/// "multiplied by", so its words are "by".
enum ResolutionWords {
    static let title = String(localized: "Resolution")
    static let native = String(localized: "Native")
    static let fastest = String(localized: "Fastest")

    /// "1206 × 2334", never broken across lines.
    static func pixels(_ layout: GuestDisplayLayout) -> String {
        "\(layout.width)\u{00A0}\u{00D7}\u{00A0}\(layout.height)"
    }

    /// "1206 by 2334". The numbers go in as text, so the language's digit
    /// grouping does not turn 1206 into 1,206.
    static func spokenPixels(_ layout: GuestDisplayLayout) -> String {
        String(localized: "\(String(layout.width)) by \(String(layout.height))")
    }

    /// "480 dpi".
    static func dpi(_ layout: GuestDisplayLayout) -> String { dpi(layout.dotsPerInch) }
    static func dpi(_ dotsPerInch: Int) -> String { String(localized: "\(dotsPerInch) dpi") }

    /// The name of an end of the list: "Native" or "Fastest".
    static func name(of end: ResolutionChoices.End) -> String {
        switch end {
        case .native: native
        case .fastest: fastest
        }
    }

    /// Words joined by a no-break space and a middle dot, so a line breaks
    /// after the dot and not before it.
    static func joined(_ parts: [String]) -> String {
        MixedDirectionText.line(parts, separator: "\u{00A0}\u{00B7} ")
    }

    /// A choice's line in the sheet: the density, then the end's name where
    /// it is an end ("480 dpi · Native", "160 dpi · Fastest").
    static func caption(dotsPerInch: Int, end: ResolutionChoices.End?) -> String {
        joined([dpi(dotsPerInch)] + [end.map(name(of:))].compactMap { $0 })
    }

    /// What VoiceOver reads for a choice.
    static func spokenChoice(layout: GuestDisplayLayout?, dotsPerInch: Int, end: ResolutionChoices.End?) -> String {
        ([layout.map(spokenPixels), dpi(dotsPerInch), end.map(name(of:))].compactMap { $0 }).joined(separator: ", ")
    }
}

/// Reads the display the next start gives the guest, so Home can state its
/// resolution. It is the size the guest's display has in `GuestLayer`, in the
/// same place with the same corner offset for an iPad window's controls
/// (`cornerEdges`, which a scene that covers its screen has none of), and the
/// window's safe area
/// gives the part the status bar takes, which the session hides
/// (`SessionDisplayArea`). The screen's native scale is read from the window's
/// screen. It follows the window's size as it changes. On a display that folds
/// the size is the session plan's guest (`SessionPlan`).
struct DisplayAreaProbe: View {
    @Environment(AppModel.self) private var model
    let cornerEdges: Edge.Set
    @State private var size = CGSize.zero
    @State private var window: WindowReading?

    var body: some View {
        Color.clear
            .containerCornerOffset(cornerEdges, sizeToFit: true)
            .onGeometryChange(for: CGSize.self, of: \.size) {
                size = $0
                publish()
            }
            .background {
                WindowReader {
                    window = $0
                    model.screenDidChange(
                        nativeScale: $0.nativeScale, maximumFramesPerSecond: $0.maximumFramesPerSecond,
                        displayGamutIsP3: $0.displayGamutIsP3)
                    publish()
                }
            }
            .onChange(of: model.statedGuestSize) { publish() }
            .onChange(of: model.keyBarGivesRoom) { publish() }
            .allowsHitTesting(false)
            .accessibilityHidden(true)
    }

    private func publish() {
        // Until the window has said what its safe area is, the size is not the
        // session's.
        guard size.width > 0, size.height > 0, let window else { return }
        // A folding display has a layout of its own (`SessionPlan`), which
        // knows the session's safe area whichever screen this is, and where
        // the device stands the upper half; with the display edges helper,
        // every display that offers the whole screen states that
        // (`AppModel.statedGuestSize`).
        if let size = model.statedGuestSize {
            model.displayPointsDidChange(size)
            return
        }
        model.displayPointsDidChange(
            model.sizeLessKeyBar(
                SessionDisplayArea.size(
                    home: size, topInset: window.topInset, bottomInset: window.bottomInset, isPhone: window.isPhone)))
    }
}

/// What the window says of itself that the display's size depends on.
struct WindowReading: Equatable {
    var nativeScale = 1.0
    /// The most frames a second the window's screen shows.
    var maximumFramesPerSecond = 60
    /// The window's screen has a Display P3 gamut.
    var displayGamutIsP3 = false
    var topInset: CGFloat = 0
    var bottomInset: CGFloat = 0
    var isPhone = false

    /// Whether a screen of this gamut shows Display P3: the P3 gamut and no other; a screen that does not say is
    /// a standard one. Every read of a screen's gamut goes through it.
    static func showsDisplayP3(_ gamut: UIDisplayGamut) -> Bool { gamut == .P3 }
}

private struct WindowReader: UIViewRepresentable {
    let report: @MainActor (WindowReading) -> Void

    func makeUIView(context: Context) -> WindowReadingView {
        let view = WindowReadingView()
        view.isUserInteractionEnabled = false
        view.report = report
        return view
    }

    func updateUIView(_ view: WindowReadingView, context: Context) {
        view.report = report
    }
}

private final class WindowReadingView: UIView {
    var report: (@MainActor (WindowReading) -> Void)?
    private var reported: WindowReading?

    override init(frame: CGRect) {
        super.init(frame: frame)
        // A screen's gamut can change under the window (the display's colour mode, an external display's
        // profile) without the window moving: the reading follows the trait, so that the offer of wide
        // color and the choice a start asks with are the screen's now.
        registerForTraitChanges([UITraitDisplayGamut.self]) { (view: WindowReadingView, _) in
            view.update()
        }
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) is not used")
    }

    override func didMoveToWindow() {
        super.didMoveToWindow()
        update()
    }

    override func layoutSubviews() {
        super.layoutSubviews()
        update()
    }

    override func safeAreaInsetsDidChange() {
        super.safeAreaInsetsDidChange()
        update()
    }

    private func update() {
        guard let window, let scene = window.windowScene else { return }
        let reading = WindowReading(
            nativeScale: Double(scene.screen.nativeScale),
            maximumFramesPerSecond: scene.screen.maximumFramesPerSecond,
            displayGamutIsP3: WindowReading.showsDisplayP3(scene.screen.traitCollection.displayGamut),
            topInset: window.safeAreaInsets.top, bottomInset: window.safeAreaInsets.bottom,
            isPhone: UIDevice.current.userInterfaceIdiom == .phone)
        guard reading != reported else { return }
        reported = reading
        // SwiftUI state is not written from inside its own layout pass.
        DispatchQueue.main.async { [weak self] in
            self?.report?(reading)
        }
    }
}
