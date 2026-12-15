// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

import android.content.res.Resources;
import android.text.Spanned;
import android.text.style.LocaleSpan;
import android.text.style.TtsSpan;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.function.Function;

final class SpeechAndroidText {
    private SpeechAndroidText() {}

    static Locale systemLocale() {
        var locales = Resources.getSystem().getConfiguration().getLocales();
        return locales.isEmpty() ? Locale.getDefault() : locales.get(0);
    }

    static List<SpeechLanguages.Run> runs(CharSequence text, Locale request, Locale system,
            Function<String, Locale> pickerName) {
        var locales = new ArrayList<SpeechLanguages.Span>();
        if (text instanceof Spanned spanned) {
            for (LocaleSpan span : spanned.getSpans(0, text.length(), LocaleSpan.class)) {
                Locale locale = span.getLocale();
                if (locale != null) {
                    locales.add(new SpeechLanguages.Span(spanned.getSpanStart(span), spanned.getSpanEnd(span), locale));
                }
            }
        }
        return SpeechLanguages.split(text.toString(), request, system, locales, pickerName,
                SpeechVoices::likelyScript);
    }

    static SpeechText.Prepared prepare(CharSequence text) {
        var styles = new ArrayList<SpeechText.Span>();
        if (text instanceof Spanned spanned) {
            for (TtsSpan span : spanned.getSpans(0, text.length(), TtsSpan.class)) {
                String type = span.getType();
                if (type == null) {
                    continue;
                }
                SpeechText.Style style = switch (type) {
                    case TtsSpan.TYPE_VERBATIM -> SpeechText.Style.VERBATIM;
                    case TtsSpan.TYPE_DIGITS -> SpeechText.Style.DIGITS;
                    case TtsSpan.TYPE_TELEPHONE -> SpeechText.Style.TELEPHONE;
                    default -> null;
                };
                if (style != null) {
                    styles.add(new SpeechText.Span(spanned.getSpanStart(span), spanned.getSpanEnd(span), style));
                }
            }
        }
        return SpeechText.prepare(text.toString(), styles);
    }
}
