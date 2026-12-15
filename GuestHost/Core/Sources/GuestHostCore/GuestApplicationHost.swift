// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What runs the application, as both applications state it: an iPhone, an
/// iPad, or the iPad app on a Mac or on an Apple Vision Pro, which has the
/// iPad's interface idiom and none of its hardware.
public enum GuestApplicationHost {
    /// The hardware name of an Apple Vision Pro starts with this, whatever the
    /// application running on it is.
    public static let visionMachinePrefix = "RealityDevice"

    /// Whether this is the iPad app on a Vision Pro. `answer` is what the
    /// system says (`ProcessInfo.isiOSAppOnVision`, from iOS 26.1); nil is a
    /// system that does not answer, which the hardware's name settles.
    public static func isiOSAppOnVision(answer: Bool?, machine: String) -> Bool {
        answer ?? machine.hasPrefix(visionMachinePrefix)
    }

    /// What the system says of this process: whether it is the iPad app on a
    /// Vision Pro (from iOS 26.1; nil below it, which the hardware's name
    /// settles, `isiOSAppOnVision(answer:machine:)`).
    public nonisolated static var systemVisionAnswer: Bool? {
        if #available(iOS 26.1, macOS 26.1, *) { return ProcessInfo.processInfo.isiOSAppOnVision }
        return nil
    }

    /// The hardware's own name: `uname`'s machine, which an iPad app on a
    /// Vision Pro reads as the Vision Pro's.
    public nonisolated static func hardwareMachine() -> String {
        var name = utsname()
        guard uname(&name) == 0 else { return "" }
        return withUnsafeBytes(of: &name.machine) { raw in
            String(decoding: raw.prefix { $0 != 0 }, as: UTF8.self)
        }
    }

    /// Whether the guest has a stylus from boot: an iPad can have an Apple
    /// Pencil. An iPhone cannot, and the iPad app on a Mac or a Vision Pro has
    /// the iPad's idiom and no Pencil. The guest is byte-identical to one
    /// without a stylus everywhere else.
    public static func hasStylusDevice(isPad: Bool, isiOSAppOnMac: Bool, isiOSAppOnVision: Bool) -> Bool {
        isPad && !isiOSAppOnMac && !isiOSAppOnVision
    }
}
