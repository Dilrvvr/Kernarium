// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.speech;

import android.content.Intent;
import android.speech.tts.TextToSpeech;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.regex.Pattern;

/**
 * What Settings' Text-to-speech page is told when it asks the engine whether its voices are there
 * and for a sample to play: without either answer its language list and Play button stay empty.
 */
final class SpeechVoiceDataTest {
    private static final Pattern ISO3 = Pattern.compile("[a-z]{3}(-[A-Z]{3})?");

    private SpeechVoiceDataTest() {}

    private static void check(boolean condition, String message) {
        if (!condition) {
            throw new AssertionError(message);
        }
    }

    /** The answer to the voice data check, as the activity sends it. */
    static ArrayList<String> voices() {
        var check = new SpeechVoiceDataActivity();
        check.onCreate(null);
        check(check.finished, "the voice data check did not finish");
        check(check.resultCode == TextToSpeech.Engine.CHECK_VOICE_DATA_PASS, "the voice data check did not pass");
        ArrayList<String> unavailable =
                check.result.getStringArrayListExtra(TextToSpeech.Engine.EXTRA_UNAVAILABLE_VOICES);
        check(unavailable != null && unavailable.isEmpty(), "the engine reports voices it lacks");
        ArrayList<String> available = check.result.getStringArrayListExtra(TextToSpeech.Engine.EXTRA_AVAILABLE_VOICES);
        check(available != null, "the voice data check lists no voices");
        return available;
    }

    /** The answer to the request for a sample text, as the activity sends it. */
    static Sample sample(String language, String country, String variant) {
        var request = new Intent("android.speech.tts.engine.GET_SAMPLE_TEXT");
        if (language != null) {
            request.putExtra("language", language);
        }
        if (country != null) {
            request.putExtra("country", country);
        }
        if (variant != null) {
            request.putExtra("variant", variant);
        }
        var sample = new SpeechSampleTextActivity();
        sample.intent = request;
        sample.onCreate(null);
        check(sample.finished, "the sample text request did not finish");
        check(sample.result != null, "the sample text request carries no result");
        return new Sample(sample.resultCode, sample.result.getStringExtra("sampleText"));
    }

    record Sample(int status, String text) {}

    public static void main(String[] args) {
        List<String> available = voices();
        check(available.stream().allMatch(name -> ISO3.matcher(name).matches()),
                "a voice is not an ISO 3 language and country: " + available);
        check(available.equals(available.stream().sorted().distinct().toList()), "the voices are not sorted and unique");
        for (String name : List.of("eng-USA", "eng-GBR", "deu", "jpn", "spa", "zho-HKG")) {
            check(available.contains(name), "the engine does not list " + name + ": " + available);
        }
        check(!available.contains("eng-AUS"), "the engine lists a host voice before the host offers it");
        check(SpeechVoices.checkNames(List.of(Locale.forLanguageTag("en-AU"), Locale.forLanguageTag("zh-TW")))
                .containsAll(List.of("eng-AUS", "zho-TWN")), "the host's voices are not listed");

        // The engine has no sample of its own: it says whether it serves the language, and Settings
        // plays the sample it has for the language.
        for (Sample answer : List.of(sample("eng", "USA", ""), sample("jpn", "", ""), sample("deu", null, null))) {
            check(answer.text() == null, "the engine sends a sample text of its own");
        }
        check(sample("eng", "USA", "").status() == TextToSpeech.LANG_COUNTRY_VAR_AVAILABLE, "en-US is not served");
        check(sample("eng", "AUS", "").status() == TextToSpeech.LANG_AVAILABLE, "en-AU is not served by language");
        check(sample("jpn", "", "").status() == TextToSpeech.LANG_COUNTRY_VAR_AVAILABLE, "Japanese is not served");
        check(sample("xxx", "", "").status() == -2, "a language that nothing serves is said to be served");
        check(sample(null, null, null).status() == -2, "a request that names no language is said to be served");
        System.out.println("PASS speech voice data check and sample text request");
    }
}
