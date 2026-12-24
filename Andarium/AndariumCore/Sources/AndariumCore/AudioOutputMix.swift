// SPDX-License-Identifier: GPL-2.0-or-later

/// What the runtime is told of the guest's playback and other apps' audio
/// (`KERNARIUM_RUNTIME_AUDIO_MIX_*`).
public enum AudioOutputMix: Int, Equatable, Sendable {
    /// Playback stops mixing when the output next takes the audio session.
    case off = 0
    /// Playback mixes.
    case on = 1
    /// Playback stops mixing at once.
    case offNow = 2

    /// Playback mixes while VoiceOver runs, Android's screen reader is on or
    /// being turned on, and Android plays no media.
    public static func outputMixes(voiceOver: Bool, reader: Bool, handingOver: Bool, mediaPlays: Bool) -> Bool {
        voiceOver && (reader || handingOver) && !mediaPlays
    }

    /// The mixing ends at once for Android's media and without VoiceOver. With
    /// VoiceOver on it otherwise ends as the output next takes the session: a
    /// category changed while the session plays is heard as a new start.
    public init(voiceOver: Bool, reader: Bool, handingOver: Bool, mediaPlays: Bool) {
        if Self.outputMixes(voiceOver: voiceOver, reader: reader, handingOver: handingOver, mediaPlays: mediaPlays) {
            self = .on
        } else {
            self = mediaPlays || !voiceOver ? .offNow : .off
        }
    }
}
