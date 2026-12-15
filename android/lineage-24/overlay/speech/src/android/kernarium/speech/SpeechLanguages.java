// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

import java.lang.Character.UnicodeScript;
import java.text.Normalizer;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.TreeSet;
import java.util.function.Function;

final class SpeechLanguages {
    record Span(int start, int end, Locale locale) {}
    record Run(int start, int end, Locale locale) {}
    record Replacement(String text, Locale locale) {}

    private static final Map<UnicodeScript, String> DEFAULT_TAGS = Map.ofEntries(
            Map.entry(UnicodeScript.ARABIC, "ar"), Map.entry(UnicodeScript.ARMENIAN, "hy"),
            Map.entry(UnicodeScript.BENGALI, "bn"), Map.entry(UnicodeScript.BOPOMOFO, "zh-TW"),
            Map.entry(UnicodeScript.CYRILLIC, "ru"), Map.entry(UnicodeScript.DEVANAGARI, "hi"),
            Map.entry(UnicodeScript.ETHIOPIC, "am"), Map.entry(UnicodeScript.GEORGIAN, "ka"),
            Map.entry(UnicodeScript.GREEK, "el"), Map.entry(UnicodeScript.GUJARATI, "gu"),
            Map.entry(UnicodeScript.GURMUKHI, "pa"), Map.entry(UnicodeScript.HANGUL, "ko"),
            Map.entry(UnicodeScript.HEBREW, "he"), Map.entry(UnicodeScript.HIRAGANA, "ja"),
            Map.entry(UnicodeScript.KANNADA, "kn"), Map.entry(UnicodeScript.KATAKANA, "ja"),
            Map.entry(UnicodeScript.KHMER, "km"), Map.entry(UnicodeScript.LAO, "lo"),
            Map.entry(UnicodeScript.LATIN, "en-US"), Map.entry(UnicodeScript.MALAYALAM, "ml"),
            Map.entry(UnicodeScript.MYANMAR, "my"), Map.entry(UnicodeScript.ORIYA, "or"),
            Map.entry(UnicodeScript.SINHALA, "si"), Map.entry(UnicodeScript.TAMIL, "ta"),
            Map.entry(UnicodeScript.TELUGU, "te"), Map.entry(UnicodeScript.THAANA, "dv"),
            Map.entry(UnicodeScript.THAI, "th"), Map.entry(UnicodeScript.TIBETAN, "bo"));
    private static final Map<String, String> NEAREST =
            Map.of("ast", "es", "fur", "it", "fil", "es", "zu", "en", "gl", "es");

    private SpeechLanguages() {}

    static List<Run> split(String text, Locale request, Locale system, List<Span> spans,
            Map<String, Locale> nativeNames, Function<Locale, String> likelyScript) {
        return split(text, request, system, spans, nativeNames::get, likelyScript);
    }

    static List<Run> split(String text, Locale request, Locale system, List<Span> spans,
            Function<String, Locale> nativeName, Function<Locale, String> likelyScript) {
        var cuts = new TreeSet<Integer>();
        cuts.add(0);
        cuts.add(text.length());
        List<Span> usable = spans.stream().filter(span -> span.start() >= 0
                && span.end() <= text.length() && span.start() < span.end()
                && boundary(text, span.start()) && boundary(text, span.end())).toList();
        for (Span span : usable) {
            cuts.add(span.start());
            cuts.add(span.end());
        }
        UnicodeScript script = scriptOf(likelyScript.apply(request));
        var runs = new ArrayList<Run>();
        int start = 0;
        for (int end : cuts.tailSet(0, false)) {
            Locale explicit = null;
            for (Span span : usable) {
                if (span.start() <= start && span.end() >= end) {
                    explicit = span.locale();
                    break;
                }
            }
            if (explicit != null) {
                append(runs, start, end, explicit);
            } else {
                splitPlain(runs, text, start, end, request, system, nativeName, script);
            }
            start = end;
        }
        for (int index = runs.size() - 1; index > 0; index--) {
            Run run = runs.get(index);
            int boundary = SpeechChunks.plainStart(text, run.start());
            if (boundary != run.start()) {
                Run before = runs.get(index - 1);
                runs.set(index, new Run(boundary, run.end(), run.locale()));
                if (before.start() == boundary) {
                    runs.remove(index - 1);
                } else {
                    runs.set(index - 1, new Run(before.start(), boundary, before.locale()));
                }
            }
        }
        return List.copyOf(runs);
    }

    private static boolean boundary(String text, int index) {
        return index == 0 || index == text.length()
                || !Character.isHighSurrogate(text.charAt(index - 1)) || !Character.isLowSurrogate(text.charAt(index));
    }

    private static void splitPlain(List<Run> runs, String text, int start, int end, Locale request,
            Locale system, Function<String, Locale> nativeName, UnicodeScript script) {
        int begin = start;
        // A picker can concatenate exact native names using these separators.
        // Keep each separator with its preceding text.
        for (int index = start; index < end; index++) {
            if (",;、\n".indexOf(text.charAt(index)) < 0) {
                continue;
            }
            int tail = index + 1;
            while (tail < end) {
                int point = text.codePointAt(tail);
                if (strong(UnicodeScript.of(point))) {
                    break;
                }
                tail += Character.charCount(point);
            }
            splitPart(runs, text, begin, tail, index, request, system, nativeName, script);
            begin = tail;
            index = tail - 1;
        }
        if (begin < end) {
            splitPart(runs, text, begin, end, end, request, system, nativeName, script);
        }
    }

    private static void splitPart(List<Run> runs, String text, int start, int end, int nameEnd, Locale request,
            Locale system, Function<String, Locale> nativeName, UnicodeScript script) {
        Locale named = suitable(text, start, nameEnd, request, script)
                ? null : nativeName.apply(normalizeName(text.substring(start, nameEnd)));
        if (!runs.isEmpty()) {
            int leadingEnd = start;
            while (leadingEnd < end) {
                int point = text.codePointAt(leadingEnd);
                if (strong(UnicodeScript.of(point))) {
                    break;
                }
                leadingEnd += Character.charCount(point);
            }
            if (leadingEnd > start) {
                append(runs, start, leadingEnd, runs.get(runs.size() - 1).locale());
                start = leadingEnd;
            }
        }
        if (start == end) {
            return;
        }
        if (named != null) {
            append(runs, start, end, named);
            return;
        }
        Locale current = null;
        int runStart = start;
        for (int index = start; index < end;) {
            int point = text.codePointAt(index);
            UnicodeScript actual = UnicodeScript.of(point);
            if (strong(actual)) {
                Locale locale = matches(request, script, actual) ? request : defaultFor(actual, system);
                if (current != null && !current.equals(locale)) {
                    append(runs, runStart, index, current);
                    runStart = index;
                }
                current = locale;
            }
            index += Character.charCount(point);
        }
        append(runs, runStart, end, current == null ? request : current);
    }

    private static boolean suitable(String text, int start, int end, Locale locale, UnicodeScript script) {
        for (int index = start; index < end;) {
            int point = text.codePointAt(index);
            UnicodeScript actual = UnicodeScript.of(point);
            if (strong(actual) && !matches(locale, script, actual)) {
                return false;
            }
            index += Character.charCount(point);
        }
        return true;
    }

    private static boolean strong(UnicodeScript script) {
        return script != UnicodeScript.COMMON && script != UnicodeScript.INHERITED && script != UnicodeScript.UNKNOWN;
    }

    private static boolean matches(Locale locale, UnicodeScript script, UnicodeScript actual) {
        if (locale.getLanguage().equals("ja")) {
            return actual == UnicodeScript.HAN || actual == UnicodeScript.HIRAGANA || actual == UnicodeScript.KATAKANA;
        }
        if (locale.getLanguage().equals("ko")) {
            return actual == UnicodeScript.HANGUL || actual == UnicodeScript.HAN;
        }
        if (actual == UnicodeScript.HAN) {
            return switch (locale.getLanguage()) {
                case "zh", "yue", "cmn" -> true;
                default -> false;
            };
        }
        return actual == script;
    }

    private static UnicodeScript scriptOf(String name) {
        try {
            return UnicodeScript.forName(name);
        } catch (IllegalArgumentException unknownScript) {
            return UnicodeScript.UNKNOWN;
        }
    }

    static Locale defaultFor(UnicodeScript actual, Locale system) {
        if (actual != UnicodeScript.HAN) {
            return Locale.forLanguageTag(DEFAULT_TAGS.getOrDefault(actual, "en-US"));
        }
        return Locale.forLanguageTag(switch (system.getCountry()) {
            case "TW" -> "zh-TW";
            case "HK", "MO" -> "zh-HK";
            case "" -> system.getScript().equals("Hant") ? "zh-TW"
                    : system.getLanguage().equals("ja") ? "ja" : "zh-CN";
            default -> system.getLanguage().equals("ja") ? "ja" : "zh-CN";
        });
    }

    static String normalizeName(String name) {
        return Normalizer.normalize(name.strip(), Normalizer.Form.NFC);
    }

    static boolean availableFromHost(Locale requested, List<Locale> offered) {
        String language = hostLanguage(requested);
        return offered.stream().anyMatch(voice -> hostLanguage(voice).equals(language));
    }

    static String hostLanguage(Locale locale) {
        String language = SpeechWire.canonicalLanguage(locale.getLanguage());
        return switch (language) {
            case "zh" -> locale.getCountry().equals("HK") || locale.getCountry().equals("MO") ? "yue" : "zh";
            case "cmn" -> "zh";
            default -> language;
        };
    }

    static Locale innerLocale(Locale requested) {
        // The inner Android service exposes eSpeak's yue voice as zh-HK.
        return switch (hostLanguage(requested)) {
            case "yue" -> Locale.forLanguageTag("zh-HK");
            case "zh" -> Locale.CHINESE;
            default -> requested;
        };
    }

    static Locale hostLocale(Locale requested, Locale system) {
        return switch (hostLanguage(requested)) {
            case "yue" -> Locale.forLanguageTag("zh-HK");
            case "zh" -> {
                boolean traditional = requested.getCountry().equals("TW") || requested.getScript().equals("Hant")
                        || (requested.getCountry().isEmpty() && requested.getScript().isEmpty()
                            && defaultFor(UnicodeScript.HAN, system).equals(Locale.TAIWAN));
                yield traditional ? Locale.TAIWAN : Locale.CHINA;
            }
            default -> requested;
        };
    }

    static Locale nearest(Locale requested) {
        String tag = NEAREST.get(requested.getLanguage());
        return tag == null ? null : Locale.forLanguageTag(tag);
    }

    static Replacement standIn(String text, Locale language, Locale ui) {
        if (text.codePointCount(0, text.length()) == 1) {
            int point = text.codePointAt(0);
            String name = Character.getName(point);
            if (name == null) {
                name = String.format(Locale.ROOT, "U+%04X", point);
            }
            return new Replacement(name, Locale.US);
        }
        return new Replacement(language.getDisplayLanguage(ui), ui);
    }

    private static void append(List<Run> runs, int start, int end, Locale locale) {
        if (!runs.isEmpty()) {
            Run previous = runs.get(runs.size() - 1);
            if (previous.locale().equals(locale) && previous.end() == start) {
                runs.set(runs.size() - 1, new Run(previous.start(), end, locale));
                return;
            }
        }
        runs.add(new Run(start, end, locale));
    }
}
