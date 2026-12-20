// SPDX-License-Identifier: Apache-2.0
package org.example.andarium.biometricprobe;

import android.app.Activity;
import android.graphics.Insets;
import android.graphics.Typeface;
import android.hardware.biometrics.BiometricManager;
import android.hardware.biometrics.BiometricPrompt;
import android.os.CancellationSignal;
import android.os.SystemClock;
import android.security.keystore.KeyGenParameterSpec;
import android.security.keystore.KeyPermanentlyInvalidatedException;
import android.security.keystore.KeyProperties;
import android.util.TypedValue;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.security.GeneralSecurityException;
import java.security.Key;
import java.security.KeyStore;
import java.security.KeyStoreException;
import java.time.LocalTime;
import java.time.format.DateTimeFormatter;
import java.util.Locale;
import java.util.function.Function;

import javax.crypto.Cipher;
import javax.crypto.KeyGenerator;
import javax.crypto.SecretKey;

/**
 * The launcher screen of the probe: three large buttons that a person taps, and below them one result line that says,
 * in plain words and with the time, what Android answered. It is for trying the platform's biometric prompt by hand
 * (the fingerprint sensor of the guest, answered by a host's Face ID or Touch ID); the automated stages never use it
 * and the broadcast interface of {@link BiometricActivity} is untouched by it.
 *
 * <ul>
 * <li>"Strong prompt": a BIOMETRIC_STRONG prompt with a negative button, no key.
 * <li>"Strong prompt with a key": a prompt over a CryptoObject of an AES-256-GCM key in AndroidKeyStore that needs a
 *     strong biometric for every use. A success is reported only when that key then encrypted something, so it proves
 *     the key path and not only the prompt; the same key is tried once before the prompt and must refuse.
 * <li>"Is it available?": what BiometricManager.canAuthenticate answers, as text.
 * </ul>
 *
 * <p>The key is its own ({@link #KEY_ALIAS}); the stages' keys are never touched. Everything runs on the main thread.
 * Every line also goes to the activity's event record (kinds buttonStart and buttonResult, with the id "button:...").
 */
final class PromptButtons {
    /** Where an event goes: the activity's record, under an id. */
    interface Recorder {
        void event(String id, String kind, Object... pairs);
    }

    static final String KEY_ALIAS = "prompt-buttons-key";
    private static final String KEYSTORE = "AndroidKeyStore";
    private static final byte[] PLAINTEXT =
            "andarium-prompt-button-plaintext-v1".getBytes(StandardCharsets.UTF_8);
    private static final DateTimeFormatter CLOCK = DateTimeFormatter.ofPattern("HH:mm:ss", Locale.ROOT);
    private static final int MESSAGE_LIMIT = 160;
    /** How long the app waits for an answer after the prompt's window gave the focus back. */
    private static final long PROMPT_GONE_MILLISECONDS = 3000;

    /** One prompt that is up, with what it has seen so far. */
    private static final class Run {
        final String id;
        final String label;
        final long tapped = SystemClock.elapsedRealtime();
        final CancellationSignal signal = new CancellationSignal();
        int failedAttempts;
        /** The window of the prompt took the focus from the activity's. */
        boolean promptSeen;

        Run(String id, String label) {
            this.id = id;
            this.label = label;
        }
    }

    private final Activity activity;
    private final Recorder recorder;
    private TextView result;
    private Run run;

    PromptButtons(Activity activity, Recorder recorder) {
        this.activity = activity;
        this.recorder = recorder;
    }

    /** The whole screen: the buttons, the result line and `log` (the event lines the activity keeps) below them. */
    View build(TextView log) {
        LinearLayout column = new LinearLayout(activity);
        column.setOrientation(LinearLayout.VERTICAL);
        int margin = dp(12);
        TextView title = new TextView(activity);
        title.setText("Biometric probe");
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 24);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        column.addView(title, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));
        column.addView(button("Strong prompt", this::strongPrompt), buttonParams(margin));
        column.addView(button("Strong prompt with a key", this::keyPrompt), buttonParams(margin));
        column.addView(button("Is it available?", this::availability), buttonParams(margin));
        result = new TextView(activity);
        result.setText("Nothing asked yet.");
        result.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
        result.setPadding(0, margin, 0, margin);
        column.addView(result, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));
        column.addView(log, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));
        // The window is edge to edge on the newer releases: keep the buttons clear of the bars and the cutout.
        column.setOnApplyWindowInsetsListener((view, insets) -> {
            Insets bars = insets.getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            view.setPadding(bars.left + margin, bars.top + margin, bars.right + margin, bars.bottom + margin);
            return WindowInsets.CONSUMED;
        });
        column.setPadding(margin, margin, margin, margin);
        ScrollView scroll = new ScrollView(activity);
        scroll.addView(column, new ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));
        return scroll;
    }

    /** The activity is going away: a prompt that is up is cancelled. */
    void cancel() {
        if (run != null) {
            run.signal.cancel();
            run = null;
        }
    }

    /**
     * The activity's window lost or got the focus. The prompt takes it while it is up; when it comes back with no
     * answer for the app, the prompt is gone for a reason the app was not told (after too many wrong tries Android
     * shows its lock screen instead), and the line says so rather than go on saying that the prompt is open.
     */
    void focus(boolean has) {
        Run mine = run;
        if (mine == null) {
            return;
        }
        if (!has) {
            mine.promptSeen = true;
        } else if (mine.promptSeen) {
            activity.getWindow().getDecorView().postDelayed(() -> {
                if (run == mine) {
                    recorder.event(mine.id, "promptGone");
                    say(mine.id, mine.label + ": the prompt went away and Android has told the app nothing (" + attempts(
                            mine.failedAttempts) + "; after too many wrong tries Android shows its lock screen: unlock it "
                            + "and tap the button again)", false);
                }
            }, PROMPT_GONE_MILLISECONDS);
        }
    }

    // ---- Layout.

    private int dp(int value) {
        return Math.round(value * activity.getResources().getDisplayMetrics().density);
    }

    private Button button(String text, Runnable action) {
        Button button = new Button(activity);
        button.setText(text);
        button.setAllCaps(false);
        button.setTextSize(TypedValue.COMPLEX_UNIT_SP, 20);
        button.setMinHeight(dp(88));
        button.setOnClickListener(view -> action.run());
        return button;
    }

    private LinearLayout.LayoutParams buttonParams(int margin) {
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        params.topMargin = margin;
        return params;
    }

    // ---- The result line.

    private void say(String id, String text, boolean last) {
        result.setText(LocalTime.now().format(CLOCK) + "  " + text);
        recorder.event(id, "buttonResult", "text", text, "last", last);
    }

    private static String message(Throwable problem) {
        String text = String.valueOf(problem.getMessage());
        return problem.getClass().getSimpleName() + ": "
                + (text.length() > MESSAGE_LIMIT ? text.substring(0, MESSAGE_LIMIT) : text);
    }

    private static String attempts(int count) {
        return count + (count == 1 ? " failed attempt" : " failed attempts");
    }

    private static String seconds(Run run) {
        return String.format(Locale.ROOT, "%.1f s after the tap", (SystemClock.elapsedRealtime() - run.tapped) / 1000.0);
    }

    /** The prompt ended: the result line says how, with the failed attempts and the time since the tap. */
    private void end(Run mine, String outcome) {
        if (run != mine) {
            return;
        }
        run = null;
        say(mine.id, mine.label + ": " + outcome + " (" + attempts(mine.failedAttempts) + ", " + seconds(mine) + ")",
                true);
    }

    // ---- The three buttons.

    private void strongPrompt() {
        begin("button:strong", "Strong prompt", "Strong prompt", null, success -> "succeeded");
    }

    private void keyPrompt() {
        String id = "button:key";
        String label = "Strong prompt with a key";
        Cipher cipher;
        String control;
        try {
            String remade = "";
            try {
                cipher = encryptor(key());
            } catch (KeyPermanentlyInvalidatedException gone) {
                // The lock screen was removed or changed since the key was made: make it again, once.
                deleteKey();
                cipher = encryptor(key());
                remade = "the old key was invalidated and is made again; ";
            }
            control = remade + controlWithoutPrompt(key());
        } catch (GeneralSecurityException | RuntimeException | IOException problem) {
            say(id, label + ": the key was not ready (" + message(problem) + ")", true);
            return;
        }
        begin(id, label, "Strong prompt with a key", new BiometricPrompt.CryptoObject(cipher), success -> {
            Cipher used = success.getCryptoObject() == null ? null : success.getCryptoObject().getCipher();
            if (used == null) {
                return "the prompt succeeded but gave back no key operation, so the key was not proven";
            }
            try {
                int sealed = used.doFinal(PLAINTEXT).length;
                return "succeeded, and the key then worked (AES-GCM encrypted " + PLAINTEXT.length + " bytes into "
                        + sealed + "); " + control;
            } catch (GeneralSecurityException | RuntimeException problem) {
                return "the prompt succeeded but the key refused (" + message(problem) + ")";
            }
        });
    }

    private void availability() {
        String id = "button:available";
        BiometricManager manager = activity.getSystemService(BiometricManager.class);
        if (manager == null) {
            say(id, "Is it available?: this system has no BiometricManager", true);
            return;
        }
        int strong = BiometricManager.Authenticators.BIOMETRIC_STRONG;
        int weak = BiometricManager.Authenticators.BIOMETRIC_WEAK;
        int credential = BiometricManager.Authenticators.DEVICE_CREDENTIAL;
        say(id, "Is it available? BiometricManager says: strong " + answer(manager.canAuthenticate(strong))
                + "; strong or screen lock " + answer(manager.canAuthenticate(strong | credential))
                + "; weak " + answer(manager.canAuthenticate(weak))
                + "; screen lock only " + answer(manager.canAuthenticate(credential)), true);
    }

    private static String answer(int code) {
        String name;
        switch (code) {
            case BiometricManager.BIOMETRIC_SUCCESS:
                name = "BIOMETRIC_SUCCESS";
                break;
            case BiometricManager.BIOMETRIC_ERROR_HW_UNAVAILABLE:
                name = "BIOMETRIC_ERROR_HW_UNAVAILABLE";
                break;
            case BiometricManager.BIOMETRIC_ERROR_NONE_ENROLLED:
                name = "BIOMETRIC_ERROR_NONE_ENROLLED";
                break;
            case BiometricManager.BIOMETRIC_ERROR_NO_HARDWARE:
                name = "BIOMETRIC_ERROR_NO_HARDWARE";
                break;
            case BiometricManager.BIOMETRIC_ERROR_SECURITY_UPDATE_REQUIRED:
                name = "BIOMETRIC_ERROR_SECURITY_UPDATE_REQUIRED";
                break;
            case BiometricManager.BIOMETRIC_ERROR_IDENTITY_CHECK_NOT_ACTIVE:
                name = "BIOMETRIC_ERROR_IDENTITY_CHECK_NOT_ACTIVE";
                break;
            case BiometricManager.BIOMETRIC_ERROR_NOT_ENABLED_FOR_APPS:
                name = "BIOMETRIC_ERROR_NOT_ENABLED_FOR_APPS";
                break;
            default:
                name = "an answer this probe has no name for";
                break;
        }
        return name + " (" + code + ")";
    }

    // ---- The key.

    /** The probe's own AES-256-GCM key that needs a strong biometric for every use, made once. */
    private SecretKey key() throws GeneralSecurityException, IOException {
        KeyStore store = KeyStore.getInstance(KEYSTORE);
        store.load(null);
        if (!store.containsAlias(KEY_ALIAS)) {
            KeyGenParameterSpec spec = new KeyGenParameterSpec.Builder(KEY_ALIAS,
                    KeyProperties.PURPOSE_ENCRYPT | KeyProperties.PURPOSE_DECRYPT)
                    .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                    .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
                    .setKeySize(256)
                    .setUserAuthenticationRequired(true)
                    .setUserAuthenticationParameters(0, KeyProperties.AUTH_BIOMETRIC_STRONG)
                    .setInvalidatedByBiometricEnrollment(false)
                    .build();
            KeyGenerator generator = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, KEYSTORE);
            generator.init(spec);
            generator.generateKey();
        }
        Key key = store.getKey(KEY_ALIAS, null);
        if (key == null) {
            throw new KeyStoreException("the key is missing after it was made");
        }
        return (SecretKey) key;
    }

    private static void deleteKey() throws GeneralSecurityException, IOException {
        KeyStore store = KeyStore.getInstance(KEYSTORE);
        store.load(null);
        store.deleteEntry(KEY_ALIAS);
    }

    /** An initialised cipher for one use of the key; per-use keys need the prompt before `doFinal`, not before this. */
    private static Cipher encryptor(SecretKey key) throws GeneralSecurityException {
        Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding");
        cipher.init(Cipher.ENCRYPT_MODE, key);
        return cipher;
    }

    /** The key used without the prompt must refuse: that is what makes the success of the prompt mean something. */
    private static String controlWithoutPrompt(SecretKey key) {
        try {
            encryptor(key).doFinal(PLAINTEXT);
            return "control: the key also worked WITHOUT the prompt, so it proves nothing";
        } catch (KeyPermanentlyInvalidatedException problem) {
            return "control: the key is invalidated (" + message(problem) + ")";
        } catch (GeneralSecurityException | RuntimeException problem) {
            return "control: without the prompt the same key refused (" + problem.getClass().getSimpleName() + ")";
        }
    }

    // ---- The prompt.

    /** One prompt with a negative button; `onSuccess` gives the words for a success (it may use the CryptoObject). */
    private void begin(String id, String label, String title, BiometricPrompt.CryptoObject crypto,
            Function<BiometricPrompt.AuthenticationResult, String> onSuccess) {
        if (run != null) {
            // A tap while a prompt is still up replaces it: the old one is cancelled and its callbacks are ignored.
            run.signal.cancel();
            end(run, "cancelled, a new tap replaced it");
        }
        Run mine = new Run(id, label);
        run = mine;
        BiometricPrompt.AuthenticationCallback callback = new BiometricPrompt.AuthenticationCallback() {
            @Override public void onAuthenticationError(int errorCode, CharSequence errString) {
                recorder.event(id, "onAuthenticationError", "code", errorCode, "message", String.valueOf(errString));
                end(mine, errorWords(errorCode, errString));
            }

            @Override public void onAuthenticationHelp(int helpCode, CharSequence helpString) {
                recorder.event(id, "onAuthenticationHelp", "code", helpCode, "message", String.valueOf(helpString));
            }

            @Override public void onAuthenticationFailed() {
                if (run != mine) {
                    return;
                }
                mine.failedAttempts++;
                recorder.event(id, "onAuthenticationFailed", "count", mine.failedAttempts);
                say(id, label + ": failed attempt " + mine.failedAttempts + ", the prompt is still open", false);
            }

            @Override public void onAuthenticationSucceeded(BiometricPrompt.AuthenticationResult success) {
                recorder.event(id, "onAuthenticationSucceeded", "cryptoObject", success.getCryptoObject() != null,
                        "authenticationType", success.getAuthenticationType());
                if (run == mine) {
                    end(mine, onSuccess.apply(success));
                }
            }
        };
        BiometricPrompt.Builder builder = new BiometricPrompt.Builder(activity).setTitle(title)
                .setConfirmationRequired(false)
                .setAllowedAuthenticators(BiometricManager.Authenticators.BIOMETRIC_STRONG)
                .setNegativeButton("Cancel", activity.getMainExecutor(), (dialog, which) -> {
                    recorder.event(id, "negativeButton");
                    end(mine, "cancelled, the Cancel button of the prompt was pressed");
                });
        recorder.event(id, "buttonStart", "label", label, "crypto", crypto != null);
        say(id, label + ": waiting for the prompt on the screen", false);
        try {
            if (crypto != null) {
                builder.build().authenticate(crypto, mine.signal, activity.getMainExecutor(), callback);
            } else {
                builder.build().authenticate(mine.signal, activity.getMainExecutor(), callback);
            }
        } catch (RuntimeException problem) {
            end(mine, "the prompt did not open (" + message(problem) + ")");
        }
    }

    /** The platform's own name and text of an error, and the word "cancelled" for the two that mean a cancel. */
    private static String errorWords(int code, CharSequence text) {
        String name;
        switch (code) {
            case BiometricPrompt.BIOMETRIC_ERROR_HW_UNAVAILABLE:
                name = "BIOMETRIC_ERROR_HW_UNAVAILABLE";
                break;
            case BiometricPrompt.BIOMETRIC_ERROR_UNABLE_TO_PROCESS:
                name = "BIOMETRIC_ERROR_UNABLE_TO_PROCESS";
                break;
            case BiometricPrompt.BIOMETRIC_ERROR_TIMEOUT:
                name = "BIOMETRIC_ERROR_TIMEOUT";
                break;
            case BiometricPrompt.BIOMETRIC_ERROR_NO_SPACE:
                name = "BIOMETRIC_ERROR_NO_SPACE";
                break;
            case BiometricPrompt.BIOMETRIC_ERROR_CANCELED:
                name = "BIOMETRIC_ERROR_CANCELED";
                break;
            case BiometricPrompt.BIOMETRIC_ERROR_LOCKOUT:
                name = "BIOMETRIC_ERROR_LOCKOUT";
                break;
            case BiometricPrompt.BIOMETRIC_ERROR_VENDOR:
                name = "BIOMETRIC_ERROR_VENDOR";
                break;
            case BiometricPrompt.BIOMETRIC_ERROR_LOCKOUT_PERMANENT:
                name = "BIOMETRIC_ERROR_LOCKOUT_PERMANENT";
                break;
            case BiometricPrompt.BIOMETRIC_ERROR_USER_CANCELED:
                name = "BIOMETRIC_ERROR_USER_CANCELED";
                break;
            case BiometricPrompt.BIOMETRIC_ERROR_NO_BIOMETRICS:
                name = "BIOMETRIC_ERROR_NO_BIOMETRICS";
                break;
            case BiometricPrompt.BIOMETRIC_ERROR_HW_NOT_PRESENT:
                name = "BIOMETRIC_ERROR_HW_NOT_PRESENT";
                break;
            case BiometricPrompt.BIOMETRIC_ERROR_NO_DEVICE_CREDENTIAL:
                name = "BIOMETRIC_ERROR_NO_DEVICE_CREDENTIAL";
                break;
            case BiometricPrompt.BIOMETRIC_ERROR_SECURITY_UPDATE_REQUIRED:
                name = "BIOMETRIC_ERROR_SECURITY_UPDATE_REQUIRED";
                break;
            case BiometricPrompt.BIOMETRIC_ERROR_IDENTITY_CHECK_NOT_ACTIVE:
                name = "BIOMETRIC_ERROR_IDENTITY_CHECK_NOT_ACTIVE";
                break;
            case BiometricPrompt.BIOMETRIC_ERROR_NOT_ENABLED_FOR_APPS:
                name = "BIOMETRIC_ERROR_NOT_ENABLED_FOR_APPS";
                break;
            default:
                name = "an error this probe has no name for";
                break;
        }
        boolean cancelled = code == BiometricPrompt.BIOMETRIC_ERROR_CANCELED
                || code == BiometricPrompt.BIOMETRIC_ERROR_USER_CANCELED;
        return (cancelled ? "cancelled, " : "") + "error " + code + " " + name + ": " + text;
    }
}
