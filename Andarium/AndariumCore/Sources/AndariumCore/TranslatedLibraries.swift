// SPDX-License-Identifier: GPL-2.0-or-later

/// What one start of Android does about the translated libraries: Android's own
/// libraries (and the compiled Java of its boot image) run from the machine
/// code translated from them ahead of time, which a build that carries the
/// translated-code framework has. They are always used there; only an
/// automation launch keeps them out of a run (`ANDARIUM_AOT=0`). The facts
/// that decide a start, and what the launch states and the session record
/// says. Both engines use them, the gadget engine and the JIT alike, so the
/// engine a start runs on is no part of it (`StartRecord.Engine`).
public struct TranslatedLibrariesStart: Equatable, Sendable {
    /// The build carries the translated-code framework (`Acknowledgements`
    /// reads the same fact).
    public var buildCarries: Bool
    /// An automation launch keeps the libraries out of this start.
    public var keptOut: Bool

    public init(buildCarries: Bool, keptOut: Bool) {
        self.buildCarries = buildCarries
        self.keptOut = keptOut
    }

    /// Whether the launch states the release it boots to the emulator, which
    /// is what lets the component run (the boot request's
    /// `android_aot_disabled` is the opposite). Only a build that has the
    /// framework and a launch that keeps the libraries out leave the release
    /// out: a build without the framework launches as it always did.
    public var statesRelease: Bool { !buildCarries || !keptOut }

    /// What the session record says of the start.
    public enum Word: String, Equatable, Sendable, CaseIterable {
        /// The libraries were on and the launch stated the release.
        case on
        /// An automation launch kept them out.
        case off
        /// The build has no translated libraries.
        case unavailable
        /// What the first layout of the start record said of a start on the
        /// JIT engine, which then did not use them. A start no longer writes
        /// it; the app still reads it, so that an older record in a report
        /// parses.
        case notUsedWithJit = "not-used-with-jit"
    }

    public var word: Word {
        if !buildCarries { return .unavailable }
        return keptOut ? .off : .on
    }
}
