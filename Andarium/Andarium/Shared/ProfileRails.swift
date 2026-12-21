// SPDX-License-Identifier: GPL-2.0-or-later

import SwiftUI

/// What one row of a tree draws of its lines: the root with a line down to its
/// snapshots, and each child on a tick off that line.
struct RailSpec: Equatable {
    enum Dot: Equatable {
        case root(inUse: Bool)
        case snapshot
        /// The snapshot just taken.
        case fresh
        /// Where the next snapshot will hang.
        case next
        /// A profile that is being deleted.
        case leaving
        case none
    }

    var dot: Dot
    /// The dot sits on the tick, one step right of the line.
    var isChild = false
    /// The line comes in at the top edge.
    var above = false
    /// The line goes out at the bottom edge.
    var below = false
    /// What the row holds under the line its dot is on: the dot sits half of it
    /// above the middle of the row.
    var beneath: CGFloat = 0

    static func root(inUse: Bool, hasChildren: Bool) -> RailSpec {
        RailSpec(dot: .root(inUse: inUse), below: hasChildren)
    }

    static func child(_ dot: Dot, last: Bool, beneath: CGFloat = 0) -> RailSpec {
        RailSpec(dot: dot, isChild: true, above: true, below: !last, beneath: beneath)
    }
}

/// The lines and dots of one row, drawn over its full height. VoiceOver reads
/// none of it: the rows say what they are.
struct RailCanvas: View {
    let spec: RailSpec
    private let x0: CGFloat = 26
    private let step: CGFloat = 16

    var body: some View {
        Canvas { context, size in
            let y = (size.height - spec.beneath) / 2
            let center = CGPoint(x: spec.isChild ? x0 + step : x0, y: y)
            var path = Path()
            if spec.above {
                path.move(to: CGPoint(x: x0, y: 0))
                path.addLine(to: CGPoint(x: x0, y: y))
            }
            if spec.below {
                path.move(to: CGPoint(x: x0, y: y))
                path.addLine(to: CGPoint(x: x0, y: size.height))
            }
            if spec.isChild {
                path.move(to: CGPoint(x: x0, y: y))
                path.addLine(to: center)
            }
            context.stroke(
                path, with: .color(.secondary.opacity(0.55)), style: StrokeStyle(lineWidth: 2, lineCap: .round))
            func circle(_ radius: CGFloat) -> Path {
                Path(ellipseIn: CGRect(x: center.x - radius, y: center.y - radius, width: 2 * radius, height: 2 * radius))
            }
            let ground = Color(.secondarySystemGroupedBackground)
            switch spec.dot {
            case .root(let inUse):
                if inUse {
                    context.fill(circle(8), with: .color(.accentColor))
                    context.fill(circle(3.2), with: .color(.white))
                } else {
                    context.fill(circle(8), with: .color(ground))
                    context.stroke(circle(7), with: .color(.accentColor), lineWidth: 2.5)
                }
            case .snapshot:
                context.fill(circle(5), with: .color(Color(.systemGray)))
            case .fresh:
                context.fill(circle(5.5), with: .color(.accentColor))
            case .next:
                context.fill(circle(6), with: .color(ground))
                context.stroke(circle(5.5), with: .color(.accentColor), style: StrokeStyle(lineWidth: 2, dash: [3, 2.4]))
            case .leaving:
                context.fill(circle(5), with: .color(ground))
                context.stroke(circle(4.5), with: .color(Color(.systemGray)), lineWidth: 1.6)
            case .none:
                break
            }
        }
        // The canvas draws from the left edge; the row's content, padded on its leading side, is on the right in a
        // language read from the right, so the rail goes there.
        .flipsForRightToLeftLayoutDirection(true)
        .accessibilityHidden(true)
    }
}

extension View {
    /// A row of a tree: its content `leading` points in, over its rail.
    func treeRow(_ spec: RailSpec, leading: CGFloat, highlighted: Bool = false) -> some View {
        padding(.leading, leading)
            .listRowBackground(
                ZStack {
                    Color(.secondarySystemGroupedBackground)
                    if highlighted { Color.accentColor.opacity(0.16) }
                    RailCanvas(spec: spec)
                }
            )
            .alignmentGuide(.listRowSeparatorLeading) { _ in leading }
    }
}
