// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.speech.tts.TextToSpeech;

import java.util.ArrayList;

/**
 * Android's check of an engine's voice data. Settings' Text-to-speech page asks it before it offers
 * the engine's languages and the sample to play; without an answer both stay empty. The engine has
 * no data to install: every language it serves is available.
 */
public final class SpeechVoiceDataActivity extends Activity {
    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        setResult(TextToSpeech.Engine.CHECK_VOICE_DATA_PASS, new Intent()
                .putStringArrayListExtra(TextToSpeech.Engine.EXTRA_AVAILABLE_VOICES,
                        new ArrayList<>(SpeechVoices.checkNames(SpeechService.offeredHostVoices())))
                .putStringArrayListExtra(TextToSpeech.Engine.EXTRA_UNAVAILABLE_VOICES, new ArrayList<>()));
        finish();
    }
}
