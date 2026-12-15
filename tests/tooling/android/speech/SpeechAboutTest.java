// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.speech;

import android.app.Activity;
import android.os.Process;
import android.text.Spanned;
import android.text.style.LocaleSpan;
import java.util.Map;

/** The engine page's paragraph for each Android user, and the language it declares. */
final class SpeechAboutTest {
    private SpeechAboutTest() {}

    private static void check(boolean condition, String message) {
        if (!condition) {
            throw new AssertionError(message);
        }
    }

    private static void page(int user, String expected) {
        Process.user = user;
        var page = new SpeechAboutActivity();
        page.onCreate(null);
        check(page.layout == R.layout.speech_about, "the page has another layout");
        CharSequence text = page.paragraph.getText();
        check(text.toString().equals(expected), "user " + user + " reads the wrong paragraph: " + text);
        check(text instanceof Spanned, "the paragraph carries no spans");
        Spanned spanned = (Spanned) text;
        LocaleSpan[] languages = spanned.getSpans(0, text.length(), LocaleSpan.class);
        check(languages.length == 1 && languages[0].getLocale().toLanguageTag().equals("zh-TW")
                && spanned.getSpanStart(languages[0]) == 0 && spanned.getSpanEnd(languages[0]) == text.length(),
                "the whole paragraph does not declare its resources' language");
    }

    public static void main(String[] args) {
        Activity.resources = Map.of(R.string.speech_about_description, "The device's voices.",
                R.string.speech_about_other_user, "eSpeak NG alone.",
                R.string.speech_about_language, "zh-TW");
        page(0, "The device's voices.");
        page(10, "eSpeak NG alone.");
        System.out.println("PASS speech page paragraph by Android user, with its language");
    }
}
