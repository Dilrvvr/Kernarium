// SPDX-License-Identifier: GPL-2.0-or-later

/// The device's voices as Android's default speech engine, once, in a guest this
/// application set up (`InstanceFiles.speechDefaultMarker`).
public enum SpeechDefaultWrite {
    /// One guest command, sent once. It puts the engine only where the read
    /// succeeds and answers that nothing is set, so a choice made in Android's
    /// settings is kept. One confirmed between the read and the put is lost:
    /// Android has no conditional write for the setting.
    public static let command =
        "v=$(settings --user 0 get secure tts_default_synth) && [ \"$v\" = null ] && "
        + "settings --user 0 put secure tts_default_synth android.kernarium.speech"
    public static func shouldSend(offered: Bool, passed: Bool, pending: Bool) -> Bool { offered && passed && pending }
}
