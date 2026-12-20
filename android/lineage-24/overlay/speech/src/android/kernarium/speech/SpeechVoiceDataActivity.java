// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.speech.tts.TextToSpeech;
import android.speech.tts.TtsEngines;

import java.util.ArrayList;
import java.util.Locale;

/**
 * Android's check of an engine's voice data. Settings' Text-to-speech page asks it before it offers
 * the engine's languages and the sample to play; without an answer both stay empty. The engine has
 * no data to install: every language it serves is available. The answer comes as the page opens,
 * before the host has offered its voices, so the language the page will ask about is listed as well.
 */
public final class SpeechVoiceDataActivity extends Activity {
    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        setResult(TextToSpeech.Engine.CHECK_VOICE_DATA_PASS, new Intent()
                .putStringArrayListExtra(TextToSpeech.Engine.EXTRA_AVAILABLE_VOICES,
                        new ArrayList<>(SpeechVoices.checkNames(SpeechService.offeredHostVoices(), askedLanguage())))
                .putStringArrayListExtra(TextToSpeech.Engine.EXTRA_UNAVAILABLE_VOICES, new ArrayList<>()));
        finish();
    }

    /**
     * The language Settings asks the engine about once it has the list: the person's choice for this
     * engine, else the system's.
     */
    private Locale askedLanguage() {
        try {
            Locale chosen = new TtsEngines(this).getLocalePrefForEngine(getPackageName());
            if (chosen != null) {
                return chosen;
            }
        } catch (RuntimeException unavailable) {
            // The system's language below.
        }
        return SpeechAndroidText.systemLocale();
    }
}
