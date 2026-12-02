// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The shape Android is told at boot: the text of the kernel argument
/// `androidboot.kernarium.edges` that the Kernarium runtime carries
/// (`kernarium_runtime_boot.android_display_edges`, runtime API 53), which the
/// guest's framework reads before anything draws. It is the request body
/// (`EdgesBody`) made safe for a command line,
///
///     1/<W>x<H>/<top>/<bottom>/<rt>/<rb>/<pad>
///
/// with `top` as `-` or `[anchor:]x,y,w,h` and `bottom` as `-` or `w,h`, in
/// the canonical text of the body: no space and no `=`, every number of one to
/// five digits and at most 70 bytes. `W` and `H` are the guest display's pixels
/// at rotation 0, exactly the size the launch gives it; the framework takes the
/// value only where they are its display's own. There is no `off` form: a start
/// that tells nothing passes no value. The host is the only producer; the
/// runtime, the framework and the helper each read the value with the grammar
/// that `tests/unit/andarium/fixtures/edges-golden.txt` holds the vectors of.
public enum EdgesBootValue {
    /// The grammar's version, the value's first field.
    public static let version = 1
    /// The longest value the host makes, which is the longest of the grammar.
    public static let maximumBytes = 70
    /// The largest guest display side the value states.
    public static let maximumDimension = 16384
    /// The largest number of a body the grammar's five digits hold.
    static let maximumNumber = 99999

    /// The value that tells Android `payload` on a guest display of `width` by
    /// `height` pixels at rotation 0. Nil where there is nothing to tell (`off`),
    /// where the size is not 1 through 16384 a side, or where a number of the
    /// body is outside the grammar (a body the host builds for a legal display
    /// never is).
    public static func value(for payload: EdgesPayload, width: Int, height: Int) -> String? {
        guard case .shape(let body) = payload,
            (1...maximumDimension).contains(width), (1...maximumDimension).contains(height)
        else { return nil }
        func fits(_ number: Int, signed: Bool = false) -> Bool {
            number <= maximumNumber && number >= (signed ? -maximumNumber : 0)
        }
        var top = "-"
        if let piece = body.top {
            guard fits(piece.x, signed: true), fits(piece.y), fits(piece.width), fits(piece.height) else { return nil }
            let anchor = piece.anchor == .centre ? "" : "\(piece.anchor.rawValue):"
            top = "\(anchor)\(piece.x),\(piece.y),\(piece.width),\(piece.height)"
        }
        var band = "-"
        if let strip = body.band {
            guard fits(strip.width), fits(strip.height) else { return nil }
            band = "\(strip.width),\(strip.height)"
        }
        guard fits(body.topRadius), fits(body.bottomRadius), fits(body.padding) else { return nil }
        let value = "\(version)/\(width)x\(height)/\(top)/\(band)/\(body.topRadius)/\(body.bottomRadius)/\(body.padding)"
        // Every number has at most five digits, so this cannot fail.
        return value.utf8.count <= maximumBytes ? value : nil
    }
}
