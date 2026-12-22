// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.speech;

import android.content.Intent;
import android.content.res.Resources;
import android.os.LocaleList;
import android.speech.tts.TextToSpeech;
import android.speech.tts.TtsEngines;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.Map;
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

    /** The answer with the person's language as the framework says it, before the host has offered a voice. */
    private static List<String> voicesAsked(Locale preferred, Locale fallback, boolean failing, Locale system) {
        TtsEngines.preferred = preferred;
        TtsEngines.fallback = fallback;
        TtsEngines.failing = failing;
        Resources.getSystem().getConfiguration().setLocales(new LocaleList(system));
        try {
            return voices();
        } finally {
            TtsEngines.preferred = null;
            TtsEngines.fallback = Locale.US;
            TtsEngines.failing = false;
            Resources.getSystem().getConfiguration().setLocales(new LocaleList(Locale.US));
        }
    }

    /**
     * Settings opens its page, binds the engine and asks this check in one turn, so on a cold engine the
     * host has offered nothing yet; it then looks for the language it asks about by its whole string, and
     * leaves Play greyed out where the string is not listed. The language is listed whenever the engine
     * serves it at all.
     */
    private static void askedLanguage() {
        for (var asked : List.of(
                Map.entry("zh-CN", "zho-CHN"), Map.entry("zh-TW", "zho-TWN"), Map.entry("ja-JP", "jpn-JPN"),
                Map.entry("es-ES", "spa-ESP"), Map.entry("de-DE", "deu-DEU"), Map.entry("fr-FR", "fra-FRA"),
                Map.entry("en-US", "eng-USA"), Map.entry("en-GB", "eng-GBR"))) {
            Locale locale = Locale.forLanguageTag(asked.getKey());
            List<String> available = voicesAsked(null, locale, false, Locale.US);
            check(available.contains(asked.getValue()),
                    asked.getKey() + " is asked about and not listed on a cold engine: " + available);
        }
        // The person's own choice for the engine is the one asked about, not the system's.
        List<String> chosen = voicesAsked(Locale.forLanguageTag("ja-JP"), Locale.US, false, Locale.forLanguageTag("zh-CN"));
        check(chosen.contains("jpn-JPN"), "the person's choice is not listed: " + chosen);
        // Where the framework cannot say, the system's language is.
        List<String> system = voicesAsked(null, Locale.US, true, Locale.forLanguageTag("es-ES"));
        check(system.contains("spa-ESP"), "the system's language is not listed: " + system);
        // A variant is part of the string Settings looks for.
        List<String> variant = voicesAsked(new Locale("en", "GB", "scotland"), Locale.US, false, Locale.US);
        check(variant.contains("eng-GBR-scotland"), "a variant is not listed as Settings spells it: " + variant);
        // A language that nothing serves is not listed, and nothing else is added to the list for it.
        List<String> none = voicesAsked(new Locale("tlh"), Locale.US, false, Locale.US);
        check(!none.contains("tlh"), "a language nothing serves is listed: " + none);
        check(none.equals(voicesAsked(null, Locale.US, false, Locale.US)), "an unserved language changes the list");
        // The list stays the sorted, unique ISO 3 names whatever is asked.
        check(voicesAsked(null, Locale.forLanguageTag("zh-CN"), false, Locale.US).equals(
                voicesAsked(null, Locale.forLanguageTag("zh-CN"), false, Locale.US).stream().sorted().distinct().toList()),
                "the list is not sorted and unique");
    }

    public static void main(String[] args) {
        List<String> available = voices();
        check(available.stream().allMatch(name -> ISO3.matcher(name).matches()),
                "a voice is not an ISO 3 language and country: " + available);
        check(available.equals(available.stream().sorted().distinct().toList()), "the voices are not sorted and unique");
        for (String name : List.of("eng-USA", "eng-GBR", "deu", "jpn", "spa", "zho-HKG")) {
            check(available.contains(name), "the engine does not list " + name + ": " + available);
        }
        check(!available.contains("eng-AUS"), "the engine lists a host voice before the host offers it");
        check(SpeechVoices.checkNames(List.of(Locale.forLanguageTag("en-AU"), Locale.forLanguageTag("zh-TW")), null)
                .containsAll(List.of("eng-AUS", "zho-TWN")), "the host's voices are not listed");
        askedLanguage();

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
