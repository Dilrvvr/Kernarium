// SPDX-License-Identifier: GPL-2.0-or-later

/// The device's voices as Android's default speech engine in a guest this
/// application made (`InstanceFiles.speechDefaultMarker`), once. An unset
/// setting leaves the choice to Android; any value in it is someone's choice.
public enum SpeechDefaultWrite {
    public static let read = "settings --user 0 get secure tts_default_synth"
    /// The test and the write are one command, so that a choice made in
    /// Android's settings after the read is kept.
    public static let write =
        "[ \"$(\(read))\" != null ] || "
        + "settings --user 0 put secure tts_default_synth android.kernarium.speech"

    public static func shouldRead(offered: Bool, passed: Bool, pending: Bool) -> Bool {
        offered && passed && pending
    }

    public static func settingIsUnset(_ shellOutput: String) -> Bool {
        shellOutput.split(whereSeparator: \.isWhitespace) == ["null"]
    }
}
