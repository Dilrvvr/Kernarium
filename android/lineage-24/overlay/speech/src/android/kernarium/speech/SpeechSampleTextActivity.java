// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;

/**
 * Android's request for the sample text an engine plays for a language. Without an answer the
 * Play button stays silent. The engine has no sample of its own, so it answers whether it serves
 * the language and no text; Settings then plays its own sample for that language.
 */
public final class SpeechSampleTextActivity extends Activity {
    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        Intent request = getIntent();
        setResult(SpeechVoices.availability(request.getStringExtra("language"),
                request.getStringExtra("country"), request.getStringExtra("variant"),
                SpeechService.offeredHostVoices()), new Intent());
        finish();
    }
}
