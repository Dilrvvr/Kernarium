// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.speech;

import android.content.res.Resources;
import android.content.Context;
import android.os.LocaleList;
import android.os.PersistableBundle;
import android.text.Spanned;
import android.text.style.LocaleSpan;
import android.text.style.TtsSpan;
import java.lang.Character.UnicodeScript;
import java.lang.reflect.Array;
import java.util.List;
import java.util.Locale;
import java.util.Map;

final class SpeechLanguagesTest {
    private static final Locale EN = Locale.US;
    private static final Locale FR = Locale.FRANCE;
    private static final Locale KM = Locale.forLanguageTag("km");
    private static final Locale JA = Locale.JAPAN;
    private static final Map<String, Locale> NAMES = Map.of("日本語", JA, "ខ្មែរ", KM,
            "Cymraeg", Locale.forLanguageTag("cy"), "Gàidhlig", Locale.forLanguageTag("gd"));

    public static void main(String[] ignored) {
        han();
        runs();
        voices();
        styled();
        voiceRanking();
        androidSpans();
        System.out.println("PASS speech language runs, Han defaults and host voice groups");
    }

    private static void han() {
        Map.of("zh-TW", "zh-TW", "zh-HK", "zh-HK", "zh-MO", "zh-HK", "zh-Hant", "zh-TW",
                "ja-JP", "ja", "en-US", "zh-CN", "zh-Hans", "zh-CN")
                .forEach((system, expected) -> check(
                        SpeechLanguages.defaultFor(UnicodeScript.HAN, Locale.forLanguageTag(system))
                                .toLanguageTag().equals(expected), "Han default for " + system));
        check(split("中文", EN, Locale.TAIWAN, List.of()).get(0).locale().equals(Locale.TAIWAN),
                "Han missed the first system locale");
        check(split("中文", EN, Locale.CHINA, List.of()).get(0).locale().equals(Locale.CHINA),
                "Han missed the locale change");
    }

    private static void runs() {
        check(split("日本語、 ខ្មែរ", EN, Locale.CHINA, List.of()).equals(List.of(
                new SpeechLanguages.Run(0, 5, JA), new SpeechLanguages.Run(5, 10, KM))),
                "picker names or separators lost their language");
        check(split("日本語", JA, Locale.CHINA, List.of()).get(0).locale().equals(JA),
                "native name beat a suitable request locale");
        check(split("bonjour", EN, EN, List.of(new SpeechLanguages.Span(0, 7, FR))).equals(
                List.of(new SpeechLanguages.Run(0, 7, FR))), "explicit span lost to the request");
        check(split("bonjour! hello", EN, EN, List.of(new SpeechLanguages.Span(0, 7, FR))).equals(
                List.of(new SpeechLanguages.Run(0, 9, FR), new SpeechLanguages.Run(9, 14, EN))),
                "punctuation after a span did not join its run");
        check(split("a😀<speak>salut", EN, EN, List.of(new SpeechLanguages.Span(3, 15, FR))).equals(
                List.of(new SpeechLanguages.Run(0, 1, EN), new SpeechLanguages.Run(1, 15, FR))),
                "a language boundary exposed a markup prefix in plain text");
        check(split("안녕, hello", Locale.KOREA, EN, List.of()).equals(List.of(
                new SpeechLanguages.Run(0, 4, Locale.KOREA), new SpeechLanguages.Run(4, 9, EN))),
                "Hangul or embedded Latin chose the wrong locale");
        check(SpeechLanguages.normalizeName("  Ga\u0300idhlig  ").equals("Gàidhlig"), "picker NFC match");
        check(split("a😀漢", EN, Locale.TAIWAN, List.of(new SpeechLanguages.Span(2, 4, FR))).equals(List.of(
                new SpeechLanguages.Run(0, 3, EN), new SpeechLanguages.Run(3, 4, Locale.TAIWAN))),
                "unusable span split a supplementary code point");
    }

    private static void voices() {
        Locale hk = Locale.forLanguageTag("zh-HK");
        Locale yue = Locale.forLanguageTag("yue");
        check(!SpeechLanguages.availableFromHost(hk, List.of(Locale.TAIWAN, Locale.CHINA)),
                "Mandarin accepted for Cantonese");
        check(SpeechLanguages.availableFromHost(yue, List.of(hk)), "Cantonese host voice missed");
        check(SpeechLanguages.availableFromHost(Locale.CHINA, List.of(Locale.forLanguageTag("cmn"))),
                "Mandarin tag was matched literally");
        check(!SpeechLanguages.availableFromHost(yue, List.of(Locale.forLanguageTag("cmn"))),
                "Mandarin alias served Cantonese");
        check(SpeechLanguages.innerLocale(yue).equals(hk), "Cantonese eSpeak locale");
        check(SpeechLanguages.availableFromHost(FR, List.of(Locale.CANADA_FRENCH)),
                "host locale in another region missed");
        check(SpeechLanguages.nearest(Locale.forLanguageTag("gl")).getLanguage().equals("es"),
                "Galician nearest voice");
        check(SpeechLanguages.standIn("ខ្មែរ", KM, EN).equals(new SpeechLanguages.Replacement("Khmer", EN)),
                "run without a voice did not use its UI-language name");
        check(SpeechLanguages.standIn("😀", KM, FR).equals(new SpeechLanguages.Replacement("GRINNING FACE", EN)),
                "a supplementary character was not read by its Unicode name");
    }

    private static void voiceRanking() {
        preferred("zh-TW", "zh-Hant-TW", "zh-Hans-CN", "zh-Hant-TW");
        preferred("zh-HK", "yue-Hant-HK", "zh-Hans-CN", "yue-Hans-HK", "yue-Hant-MO", "yue-Hant-HK");
        preferred("zh-Hant-TW", "zh-Hant", "zh-Hans-TW", "zh-Hant");
        preferred("en-GB-oxendict", "en-GB", "en-AU", "en-GB", "en-US");
        preferred("pt-PT", "pt-PT", "pt-BR", "pt-PT");
        preferred("en-GB", "en-GB", "en-Latn-GB", "en-GB");
        preferred("es-MX", "es-ES", "en-US", "es-ES");
        preferred("es-Latn-MX", "es-Cyrl", "en-US", "es-Cyrl");
        check(SpeechVoices.hostMatch(Locale.forLanguageTag("zh-HK"), List.of(Locale.CHINA)) == null,
                "host selection crossed from Cantonese to Mandarin");
    }

    private static void preferred(String request, String expected, String... tags) {
        List<Locale> offered = java.util.Arrays.stream(tags).map(Locale::forLanguageTag).toList();
        check(Locale.forLanguageTag(expected).equals(SpeechVoices.hostMatch(Locale.forLanguageTag(request), offered)),
                "host voice preference for " + request);
    }

    private static void styled() {
        check(!SpeechText.canRouteToHost(""), "empty text can reach the host");
        check(!SpeechText.canRouteToHost("<?xml version=\"1.0\"?> <speak>plain</speak>"),
                "markup can reach the host");
        check(SpeechText.canRouteToHost("plain"), "plain text stays off the host");
        String original = "A😀B 12 (345) 67";
        var prepared = SpeechText.prepare(original, List.of(
                new SpeechText.Span(0, 4, SpeechText.Style.VERBATIM),
                new SpeechText.Span(5, 13, SpeechText.Style.TELEPHONE),
                new SpeechText.Span(14, 16, SpeechText.Style.DIGITS)));
        check(prepared.text().equals("A 😀 B 12 345 6 7"), "styled text expansion");
        check(prepared.sourceOffset(2) == 1, "verbatim mapping split the supplementary code point");
        check(prepared.sourceOffset(prepared.text().indexOf("345")) == original.indexOf("345"),
                "telephone group did not map to the request");
        check(prepared.sourceOffset(prepared.text().length()) == original.length(), "end mapping");
    }

    private static List<SpeechLanguages.Run> split(String text, Locale request, Locale system,
            List<SpeechLanguages.Span> spans) {
        return SpeechLanguages.split(text, request, system, spans, NAMES,
                locale -> locale.getLanguage().equals("fr") || locale.getLanguage().equals("en") ? "Latn" : "");
    }

    private static void androidSpans() {
        var configuration = Resources.getSystem().getConfiguration();
        var original = configuration.getLocales();
        try {
            configuration.setLocales(new LocaleList(Locale.TAIWAN, EN));
            check(SpeechAndroidText.systemLocale().equals(Locale.TAIWAN), "first Android system locale");
            configuration.setLocales(new LocaleList(Locale.CHINA, EN));
            check(SpeechAndroidText.systemLocale().equals(Locale.CHINA), "Android system locale change");
        } finally {
            configuration.setLocales(original);
        }
        var text = new SpannedText("bonjour!", new LocaleSpan(FR), 0, 7);
        check(SpeechAndroidText.runs(text, EN, EN, NAMES::get).equals(List.of(new SpeechLanguages.Run(0, 8, FR))),
                "Android LocaleSpan was not applied");
        var digits = new SpannedText("room 123", new TtsSpan(TtsSpan.TYPE_DIGITS, new PersistableBundle()), 5, 8);
        check(SpeechAndroidText.prepare(digits).text().equals("room 1 2 3"), "Android TtsSpan was not applied");
        var names = SpeechPickerNames.load(new Context());
        check(Locale.JAPANESE.equals(names.get("日本語")) && Locale.JAPAN.equals(names.get("日本")),
                "picker did not share both the language and region labels");
        check(!names.containsKey("Canada"), "country label shared by two languages was accepted");
        check(!names.containsValue(Locale.forLanguageTag("en-XA")), "picker accepted a pseudo locale");
        check(!names.containsValue(Locale.forLanguageTag("km-KH")), "picker accepted an untranslated locale");
        check(names.containsValue(Locale.forLanguageTag("zh-Hant-TW"))
                        && !names.containsValue(Locale.forLanguageTag("zh-Hans-CN")),
                "picker used assets for a different script");
        System.out.println("PASS native picker names from locale resources, including script and ambiguity checks");
    }

    record SpannedText(String text, Object span, int start, int end) implements Spanned {
        @Override public int length() { return text.length(); }
        @Override public char charAt(int index) { return text.charAt(index); }
        @Override public CharSequence subSequence(int from, int to) {
            String substring = text.substring(from, to);
            return from < end && to > start
                    ? new SpannedText(substring, span, Math.max(0, start - from), Math.min(to, end) - from)
                    : substring;
        }
        @Override public String toString() { return text; }
        @Override public int getSpanStart(Object value) { return value == span ? start : -1; }
        @Override public int getSpanEnd(Object value) { return value == span ? end : -1; }
        @Override @SuppressWarnings("unchecked")
        public <T> T[] getSpans(int from, int to, Class<T> kind) {
            boolean matches = kind.isInstance(span) && from < end && to > start;
            T[] result = (T[]) Array.newInstance(kind, matches ? 1 : 0);
            if (matches) {
                result[0] = kind.cast(span);
            }
            return result;
        }
    }

    private static void check(boolean condition, String diagnostic) {
        if (!condition) {
            throw new AssertionError(diagnostic);
        }
    }
}
