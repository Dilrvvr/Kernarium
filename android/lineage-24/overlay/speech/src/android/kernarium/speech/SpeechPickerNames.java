// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

import android.content.Context;
import android.os.LocaleList;
import com.android.internal.app.LocaleHelper;
import com.android.internal.app.LocalePicker;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Locale;
import java.util.Map;
import java.util.Set;

final class SpeechPickerNames {
    private final Context context;
    private Map<String, Locale> names;

    SpeechPickerNames(Context context) {
        this.context = context;
    }

    synchronized Locale find(String name) {
        if (names == null) {
            names = load(context);
        }
        return names.get(name);
    }

    static Map<String, Locale> load(Context context) {
        // Use the picker's locale resources and native labels without loading SIM suggestions.
        var translated = new HashSet<String>();
        for (String tag : LocalePicker.getSystemAssetLocales()) {
            translated.add(languageScript(Locale.forLanguageTag(tag)));
        }
        var names = new HashMap<String, Locale>();
        var ambiguous = new HashSet<String>();
        for (String tag : LocalePicker.getSupportedLocales(context)) {
            Locale locale = Locale.forLanguageTag(tag).stripExtensions();
            if (locale.getLanguage().isEmpty() || LocaleList.isPseudoLocale(locale)
                    || !translated.contains(languageScript(locale))) {
                continue;
            }
            Locale language = new Locale.Builder().setLocale(locale).setRegion("").build();
            add(names, ambiguous, LocaleHelper.getDisplayName(language, language, true), language);
            if (!locale.getCountry().isEmpty()) {
                add(names, ambiguous, LocaleHelper.getDisplayCountry(locale, locale), locale);
            }
        }
        ambiguous.forEach(names::remove);
        return Map.copyOf(names);
    }

    private static String languageScript(Locale locale) {
        return locale.getLanguage() + "-" + SpeechVoices.likelyScript(locale);
    }

    private static void add(Map<String, Locale> names, Set<String> ambiguous, String label, Locale locale) {
        String key = SpeechLanguages.normalizeName(label);
        if (!key.isEmpty()) {
            Locale previous = names.putIfAbsent(key, locale);
            if (previous != null && !previous.equals(locale)) {
                ambiguous.add(key);
            }
        }
    }
}
