// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

import android.app.Activity;
import android.os.Bundle;
import android.os.UserHandle;
import android.text.SpannableString;
import android.text.Spanned;
import android.text.style.LocaleSpan;
import android.widget.TextView;

import java.util.Locale;

/** The page Android's speech settings open for this engine: its label and one paragraph. */
public final class SpeechAboutActivity extends Activity {
    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        setContentView(R.layout.speech_about);
        // SpeechService asks the host for voices in the system user alone.
        SpannableString text = new SpannableString(getText(UserHandle.myUserId() == UserHandle.USER_SYSTEM
                ? R.string.speech_about_description : R.string.speech_about_other_user));
        // Without it a screen reader reads the English default with the system language's voice.
        text.setSpan(new LocaleSpan(Locale.forLanguageTag(getString(R.string.speech_about_language))),
                0, text.length(), Spanned.SPAN_INCLUSIVE_EXCLUSIVE);
        this.<TextView>findViewById(R.id.speech_about_text).setText(text);
    }
}
