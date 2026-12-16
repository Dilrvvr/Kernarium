// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

import android.icu.util.ULocale;

import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.MissingResourceException;
import java.util.Set;
import java.util.TreeSet;

final class SpeechVoices {
    static final Locale DEFAULT = Locale.US;
    private static final String SUFFIX = "-x-espeak";
    private static final String HOST_SUFFIX = "-x-host";
    private static final Map<String, String> LANGUAGE_CODES = codes(Locale.getISOLanguages(), true);
    private static final Map<String, String> COUNTRY_CODES = codes(Locale.getISOCountries(), false);

    // Primary languages in the pinned eSpeak NG Android voice data. eSpeak exposes
    // only the locales with both ISO3 codes and applies these Android locale fixes.
    private static final String LANGUAGES = """
            ab af am an ar as az ba be bg bn bpy bs ca ca-ba ca-nw ca-va chr-US-Qaaa-x-west cmn
            cmn-latn-pinyin crh cs cv cy da de el en-029 en-gb en-gb-scotland en-gb-x-gbclan
            en-gb-x-gbcwmd en-gb-x-rp en-shaw en-us en-us-nyc eo es es-419 et eu fa fa-latn fi fo
            fr-be fr-ch fr-fr ga gd gn grc gu hak haw he hi hr ht hu hy hyw ia id io is it ja jbo ka
            kaa kk kl kn ko kok ku ky la lb lfn lij lt ltg lv mi mk ml mn mr ms mt mto my nb nci ne nl
            nog om or pa pap piqd pl ps ps-x-northwest ps-x-southeast ps-x-yusufzai pt pt-br py qdb qu
            quc qya ro ru ru-cl ru-lv rup sd shn si sjn sk sl smj sq sr sv sw ta te th ti tk tn tr tt
            ug uk ur uz vi vi-vn-x-central vi-vn-x-south xex yue
            """;

    // eSpeak's native list sorts by primary language name. Its Android service inserts the
    // supported names into a HashMap and uses that iteration order for partial matches.
    static final List<Locale> LOCALES;

    static {
        var voices = new HashMap<String, Locale>();
        for (String language : LANGUAGES.strip().split("\\s+")) {
            Locale locale = espeakLocale(language);
            if (hasIsoCodes(locale)) {
                voices.put(language, locale);
            }
        }
        LOCALES = voices.values().stream().distinct().toList();
    }

    @SuppressWarnings("deprecation") // Android TTS uses the legacy language/country/variant triple.
    private static Locale espeakLocale(String language) {
        return switch (language) {
            case "cmn" -> Locale.CHINESE;
            case "en-029" -> new Locale("en", "JM");
            case "es-419" -> new Locale("es", "MX");
            case "yue" -> Locale.forLanguageTag("zh-HK");
            default -> {
                String[] parts = language.split("-");
                yield switch (parts.length) {
                    case 1 -> new Locale(parts[0]);
                    case 2 -> new Locale(parts[0], parts[1]);
                    case 3 -> new Locale(parts[0], parts[1], parts[2]);
                    case 4 -> new Locale(parts[0], parts[1], parts[3]);
                    default -> null;
                };
            }
        };
    }

    private static boolean hasIsoCodes(Locale locale) {
        if (locale == null) {
            return false;
        }
        try {
            return !locale.getISO3Language().isEmpty()
                    && (locale.getCountry().isEmpty() || !locale.getISO3Country().isEmpty());
        } catch (MissingResourceException ignored) {
            return false;
        }
    }

    static String name(Locale locale) {
        return locale.toLanguageTag() + SUFFIX;
    }

    static String hostName(Locale locale) {
        return SpeechWire.languageTag(locale) + HOST_SUFFIX;
    }

    static Locale fromHostName(String name) {
        if (name == null || !name.endsWith(HOST_SUFFIX)) {
            return null;
        }
        String tag = name.substring(0, name.length() - HOST_SUFFIX.length());
        return SpeechWire.validTag(tag.getBytes(java.nio.charset.StandardCharsets.US_ASCII))
                ? Locale.forLanguageTag(tag) : null;
    }

    private static Map<String, String> codes(String[] codes, boolean language) {
        var result = new HashMap<String, String>();
        for (String code : codes) {
            Locale locale = Locale.forLanguageTag(language ? code : "und-" + code);
            try {
                String key = language ? locale.getISO3Language() : locale.getISO3Country();
                result.put(key, code);
            } catch (MissingResourceException ignored) {
                // A two-letter code can lack a corresponding ISO3 code in the platform data.
            }
        }
        return Map.copyOf(result);
    }

    @SuppressWarnings("deprecation") // The Android TTS triple also permits legacy variants.
    static Locale requested(String language, String country, String variant) {
        String lang = language == null ? "" : language.toLowerCase(Locale.ROOT);
        String region = country == null ? "" : country.toUpperCase(Locale.ROOT);
        return new Locale(LANGUAGE_CODES.getOrDefault(lang, lang), COUNTRY_CODES.getOrDefault(region, region),
                variant == null ? "" : variant);
    }

    static Locale hostMatch(Locale requested, List<Locale> offered) {
        String language = SpeechLanguages.hostLanguage(requested);
        String script = likelyScript(requested);
        Locale match = null;
        int best = -1;
        for (Locale locale : offered) {
            if (!SpeechLanguages.hostLanguage(locale).equals(language)) {
                continue;
            }
            if (locale.equals(requested)) {
                return locale;
            }
            int score = 0;
            if (likelyScript(locale).equals(script)) {
                score = locale.getCountry().equalsIgnoreCase(requested.getCountry()) ? 2 : 1;
            }
            if (score > best) {
                best = score;
                match = locale;
            }
        }
        return match;
    }

    static String likelyScript(Locale locale) {
        return ULocale.addLikelySubtags(ULocale.forLocale(locale)).getScript();
    }

    static Locale byName(String name) {
        for (Locale locale : LOCALES) {
            if (name(locale).equals(name)) {
                return locale;
            }
        }
        return null;
    }

    static Locale match(String language, String country, String variant) {
        Match match = find(language, country, variant);
        if (match.availability() == 0) {
            String fallback = "";
            if (language.equalsIgnoreCase("fr") || language.equalsIgnoreCase("fra")) {
                fallback = "FRA";
            } else if (language.equalsIgnoreCase("pt") || language.equalsIgnoreCase("por")) {
                fallback = "PRT";
            }
            return find(language, fallback, "").locale();
        }
        if (match.availability() == 1) {
            boolean vietnamese = (language.equalsIgnoreCase("vi") || language.equalsIgnoreCase("vie"))
                    && ("VN".equalsIgnoreCase(country) || "VNM".equalsIgnoreCase(country));
            return find(language, country, vietnamese ? "hue" : "").locale();
        }
        return match.locale();
    }

    static int availability(String language, String country, String variant) {
        return find(language, country, variant).availability();
    }

    /**
     * What the engine answers to Android's question whether it serves a language: eSpeak NG's own
     * answer, widened by the voices the host offers.
     */
    static int availability(String language, String country, String variant, List<Locale> host) {
        Locale requested = requested(language, country, variant);
        Locale offered = hostMatch(requested, host);
        int inner = availability(language, country, variant);
        if (offered == null) {
            return inner;
        }
        int available = offered.equals(requested) ? 2 // LANG_COUNTRY_VAR_AVAILABLE
                : offered.getCountry().equals(requested.getCountry()) ? 1 // LANG_COUNTRY_AVAILABLE
                : 0; // LANG_AVAILABLE
        return Math.max(inner, available);
    }

    /**
     * The languages the engine serves, as Android's voice data check lists them: the ISO 3 language
     * and, where the voice has one, the ISO 3 country. Settings looks for the language it asks the
     * engine about (`asked`: the person's choice for this engine, else the system's) by the whole
     * string, with its variant, and plays no sample where it is not listed. The engine serves the
     * language from eSpeak NG at least, whether or not the host has offered its voices yet, so it is
     * listed whenever the engine serves it at all.
     */
    static List<String> checkNames(List<Locale> host, Locale asked) {
        var names = new TreeSet<String>();
        for (Locale locale : LOCALES) {
            checkName(locale, names);
        }
        for (Locale locale : host) {
            checkName(locale, names);
        }
        if (asked != null
                && availability(asked.getLanguage(), asked.getCountry(), asked.getVariant(), host)
                        != -2) { // LANG_NOT_SUPPORTED
            askedName(asked, names);
        }
        return List.copyOf(names);
    }

    private static void checkName(Locale locale, Set<String> names) {
        try {
            String language = locale.getISO3Language();
            if (language.isEmpty()) {
                return;
            }
            names.add(locale.getCountry().isEmpty() ? language : language + "-" + locale.getISO3Country());
        } catch (MissingResourceException unknown) {
            // A tag Android has no codes for is not offered.
        }
    }

    /** The string Settings builds from the language it asks about: language, country and variant. */
    private static void askedName(Locale asked, Set<String> names) {
        try {
            String name = asked.getISO3Language();
            if (name.isEmpty()) {
                return;
            }
            if (!asked.getCountry().isEmpty()) {
                name += "-" + asked.getISO3Country();
            }
            if (!asked.getVariant().isEmpty()) {
                name += "-" + asked.getVariant();
            }
            names.add(name);
        } catch (MissingResourceException unknown) {
            // Settings has nothing to look for where Android has no codes for the language.
        }
    }

    private record Match(Locale locale, int availability) {}

    private static Match find(String language, String country, String variant) {
        Locale sameLanguage = null;
        Locale sameCountry = null;
        String requestedCountry = country == null ? "" : country;
        String requestedVariant = variant == null ? "" : variant;
        for (Locale locale : LOCALES) {
            if (!locale.getISO3Language().equalsIgnoreCase(language)
                    && !locale.getLanguage().equalsIgnoreCase(language)) {
                continue;
            }
            sameLanguage = locale;
            if (locale.getISO3Country().equalsIgnoreCase(requestedCountry)
                    || locale.getCountry().equalsIgnoreCase(requestedCountry)) {
                if (locale.getVariant().equalsIgnoreCase(requestedVariant)) {
                    return new Match(locale, 2); // LANG_COUNTRY_VAR_AVAILABLE
                }
                sameCountry = locale;
            }
        }
        if (sameLanguage == null) {
            return new Match(null, -2); // LANG_NOT_SUPPORTED
        }
        return sameCountry == null ? new Match(sameLanguage, 0) : new Match(sameCountry, 1);
    }
}
