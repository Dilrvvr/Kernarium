// SPDX-License-Identifier: Apache-2.0
package org.example.andarium.biometricprobe;

import android.app.Activity;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.graphics.Typeface;
import android.hardware.biometrics.BiometricManager;
import android.hardware.biometrics.BiometricPrompt;
import android.os.Bundle;
import android.os.CancellationSignal;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.security.keystore.KeyGenParameterSpec;
import android.security.keystore.KeyInfo;
import android.security.keystore.KeyProperties;
import android.view.WindowManager;
import android.widget.TextView;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.security.GeneralSecurityException;
import java.security.Key;
import java.security.KeyFactory;
import java.security.KeyPairGenerator;
import java.security.KeyStore;
import java.security.PrivateKey;
import java.security.Signature;
import java.security.cert.Certificate;
import java.security.spec.ECGenParameterSpec;
import java.util.ArrayList;
import java.util.Base64;
import java.util.Collections;
import java.util.List;

import javax.crypto.Cipher;
import javax.crypto.KeyGenerator;
import javax.crypto.SecretKey;
import javax.crypto.SecretKeyFactory;
import javax.crypto.spec.GCMParameterSpec;

/**
 * A foreground application that uses the platform's keystore and BiometricPrompt the way an application does and
 * records what Android answers, in order, with times. The harness drives it with broadcasts to ACTION and reads
 * files/state.json through run-as (see README.md). Nothing prints key material: a key is only ever named by its alias,
 * a result is a flag, a count or an exception class, and the only secret-adjacent files are the ciphertexts and IVs of
 * the known plaintext in files/vectors.json, which a harness reads to prove an old key still answers.
 *
 * <p>Everything runs on the main thread (the prompt's callbacks are given the main executor), so the state needs no
 * locks. Every command takes an optional string extra "id", which comes back on the events the command produced.
 *
 * <p>Commands (string extra "cmd"):
 * <ul>
 * <li>"reset": forget the events; "dump" (string "nonce"): write files/state.json, which carries the nonce.
 * <li>"availability": FingerprintManager (hardware detected, enrolled), BiometricManager.canAuthenticate for
 *     BIOMETRIC_STRONG, BIOMETRIC_STRONG|DEVICE_CREDENTIAL, BIOMETRIC_WEAK and DEVICE_CREDENTIAL, and the system
 *     features Settings checks (fingerprint, face, iris).
 * <li>"makekey" (strings "alias", "algo" of "aes" or "ec", "auth" of "none", "credential", "biometric" or "both",
 *     ints "seconds" (0: every use needs its own authentication), boolean "invalidate" (default false: the key
 *     survives a new enrolment)): create a key in AndroidKeyStore, never replacing one that exists. "aes" is
 *     AES-256-GCM, "ec" is a secp256r1 SHA-256 signing key. Examples: plain AES (auth none); PIN-bound timed AES and
 *     EC (credential, seconds 30); PIN-bound per-use AES (credential, seconds 0); scan-only per-use AES-GCM and
 *     EC (biometric, seconds 0); a timed scan-only key (biometric, seconds 30).
 * <li>"usekey" (strings "alias", "op" of "encrypt", "decrypt", "sign" or "verify", boolean "store"): use a key without
 *     a prompt and report where it failed ("init" or "final") and with which exception. "encrypt" and "sign" of the
 *     known plaintext keep their result with "store" true (files/vectors.json); "decrypt" and "verify" check the kept
 *     one and report whether it matches.
 * <li>"prompt" (strings "alias", "op" as above, "auth" of "biometric" (default), "credential" or "both", "title",
 *     "after" (aliases, comma separated, each encrypted with right after a success), boolean "nocrypto", "store",
 *     ints "delay_ms" (wait before using the crypto operation after the success), "cancel_ms" (cancel the prompt
 *     after this long)): BiometricPrompt.authenticate with a CryptoObject for the key (a per-use key), or without
 *     one (a timed key, or no alias). Every callback is an event; after a success the crypto operation's outcome
 *     is one too.
 * <li>"cancelprompt": cancel the prompt that is up.
 * <li>"listkeys" (string "aliases", comma separated, default every alias): which aliases are present and what each
 *     key requires (KeyInfo).
 * <li>"resolve" (string "action"): which activities an intent action resolves to.
 * <li>"callers": the shell-side caller probe's lookups and calls of the two sensor services, from this uid.
 * </ul>
 */
public class BiometricActivity extends Activity {
    static final String ACTION = "org.example.andarium.biometricprobe.COMMAND";
    private static final String KEYSTORE = "AndroidKeyStore";
    private static final byte[] KNOWN_PLAINTEXT =
            "andarium-biometric-known-plaintext-v1".getBytes(StandardCharsets.UTF_8);
    private static final byte[] KNOWN_MESSAGE =
            "andarium-biometric-known-message-v1".getBytes(StandardCharsets.UTF_8);
    private static final int MAXIMUM_EVENTS = 5000;
    private static final int SCREEN_LINES = 14;
    private static final int GCM_TAG_BITS = 128;
    private static final int MESSAGE_LIMIT = 160;

    private final Handler handler = new Handler(Looper.getMainLooper());
    private final List<JSONObject> events = new ArrayList<>();
    private final List<String> screenLines = new ArrayList<>();
    private TextView screen;
    private String failure = "";
    private CancellationSignal activeCancel;
    private String activeId = "";

    private final BroadcastReceiver commandReceiver = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            try {
                command(intent);
            } catch (RuntimeException | JSONException | IOException | GeneralSecurityException problem) {
                failure = String.valueOf(problem);
                showLine("command failed: " + problem);
            }
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setShowWhenLocked(true);
        setTurnScreenOn(true);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        screen = new TextView(this);
        screen.setTypeface(Typeface.MONOSPACE);
        screen.setTextSize(11);
        screen.setPadding(16, 48, 16, 16);
        setContentView(screen);
        registerReceiver(commandReceiver, new IntentFilter(ACTION), Context.RECEIVER_EXPORTED);
        showLine("ready");
    }

    @Override
    protected void onDestroy() {
        unregisterReceiver(commandReceiver);
        super.onDestroy();
    }

    // ---- Recording.

    private static long now() {
        return SystemClock.elapsedRealtime();
    }

    private static String hex(byte[] value) {
        StringBuilder text = new StringBuilder(value.length * 2);
        for (byte item : value) {
            text.append(String.format("%02x", item & 0xff));
        }
        return text.toString();
    }

    private static byte[] unhex(String text) {
        byte[] value = new byte[text.length() / 2];
        for (int i = 0; i < value.length; i++) {
            value[i] = (byte) Integer.parseInt(text.substring(2 * i, 2 * i + 2), 16);
        }
        return value;
    }

    /** An event of kind `kind` with the given name and value pairs, the command's id and the time since boot. */
    private JSONObject record(String kind, Object... pairs) {
        JSONObject entry = new JSONObject();
        try {
            entry.put("k", kind);
            entry.put("t", now());
            entry.put("id", activeId);
            for (int i = 0; i + 1 < pairs.length; i += 2) {
                entry.put((String) pairs[i], pairs[i + 1]);
            }
        } catch (JSONException problem) {
            throw new IllegalStateException(problem);
        }
        if (events.size() < MAXIMUM_EVENTS) {
            events.add(entry);
        }
        showLine(kind + (pairs.length >= 2 ? " " + pairs[0] + "=" + pairs[1] : ""));
        return entry;
    }

    private void showLine(String line) {
        screenLines.add(line);
        while (screenLines.size() > SCREEN_LINES) {
            screenLines.remove(0);
        }
        if (screen != null) {
            screen.setText(String.join("\n", screenLines));
        }
    }

    /** What went wrong, as a class and a short message: never anything of a key. */
    private static void describe(JSONObject out, Throwable problem) throws JSONException {
        out.put("exception", problem.getClass().getSimpleName());
        out.put("exceptionClass", problem.getClass().getName());
        String message = String.valueOf(problem.getMessage());
        out.put("message", message.length() > MESSAGE_LIMIT ? message.substring(0, MESSAGE_LIMIT) : message);
        Throwable cause = problem.getCause();
        if (cause != null) {
            out.put("cause", cause.getClass().getName());
        }
    }

    // ---- Commands.

    private void command(Intent intent) throws JSONException, IOException, GeneralSecurityException {
        String cmd = intent.getStringExtra("cmd");
        if (cmd == null) {
            return;
        }
        activeId = intent.hasExtra("id") ? intent.getStringExtra("id") : "";
        switch (cmd) {
            case "reset":
                events.clear();
                failure = "";
                break;
            case "dump":
                writeState(intent.getStringExtra("nonce"));
                break;
            case "availability":
                availability();
                break;
            case "makekey":
                makeKey(intent);
                break;
            case "usekey":
                record("usekey", "result", useKey(intent.getStringExtra("alias"), intent.getStringExtra("op"),
                        intent.getBooleanExtra("store", false)));
                break;
            case "prompt":
                prompt(intent);
                break;
            case "cancelprompt":
                if (activeCancel != null) {
                    activeCancel.cancel();
                }
                record("cancelprompt", "active", activeCancel != null);
                break;
            case "listkeys":
                listKeys(intent.getStringExtra("aliases"));
                break;
            case "resolve":
                resolve(intent.getStringExtra("action"));
                break;
            case "callers":
                record("callers", "result", CallerProbe.run());
                break;
            default:
                record("unknownCommand", "cmd", cmd);
                break;
        }
    }

    // ---- What the platform offers.

    private void availability() throws JSONException {
        PackageManager packages = getPackageManager();
        JSONObject out = new JSONObject();
        out.put("featureFingerprint", packages.hasSystemFeature(PackageManager.FEATURE_FINGERPRINT));
        out.put("featureFace", packages.hasSystemFeature(PackageManager.FEATURE_FACE));
        out.put("featureIris", packages.hasSystemFeature(PackageManager.FEATURE_IRIS));
        // FingerprintManager is no longer in the public SDK: the service is asked for by name and its two public
        // methods are called by reflection, which an image whose hidden API policy refuses reports as such.
        Object fingerprints = getSystemService("fingerprint");
        out.put("fingerprintManager", fingerprints != null);
        if (fingerprints != null) {
            for (String method : new String[] {"isHardwareDetected", "hasEnrolledFingerprints"}) {
                try {
                    out.put(method, fingerprints.getClass().getMethod(method).invoke(fingerprints));
                } catch (ReflectiveOperationException | RuntimeException problem) {
                    out.put(method, "api-unreachable:" + problem.getClass().getSimpleName());
                }
            }
        }
        BiometricManager manager = getSystemService(BiometricManager.class);
        out.put("biometricManager", manager != null);
        if (manager != null) {
            int strong = BiometricManager.Authenticators.BIOMETRIC_STRONG;
            int credential = BiometricManager.Authenticators.DEVICE_CREDENTIAL;
            out.put("canStrong", manager.canAuthenticate(strong));
            out.put("canStrongOrCredential", manager.canAuthenticate(strong | credential));
            out.put("canWeak", manager.canAuthenticate(BiometricManager.Authenticators.BIOMETRIC_WEAK));
            out.put("canCredential", manager.canAuthenticate(credential));
        }
        record("availability", "result", out);
    }

    private void resolve(String action) throws JSONException {
        JSONArray found = new JSONArray();
        List<ResolveInfo> infos = getPackageManager().queryIntentActivities(new Intent(action),
                PackageManager.ResolveInfoFlags.of(0));
        for (ResolveInfo info : infos) {
            found.put(info.activityInfo.packageName + "/" + info.activityInfo.name);
        }
        record("resolve", "action", action, "components", found);
    }

    // ---- Keys.

    private KeyStore keystore() throws GeneralSecurityException, IOException {
        KeyStore store = KeyStore.getInstance(KEYSTORE);
        store.load(null);
        return store;
    }

    private static int authType(String auth) {
        switch (auth) {
            case "credential":
                return KeyProperties.AUTH_DEVICE_CREDENTIAL;
            case "biometric":
                return KeyProperties.AUTH_BIOMETRIC_STRONG;
            case "both":
                return KeyProperties.AUTH_DEVICE_CREDENTIAL | KeyProperties.AUTH_BIOMETRIC_STRONG;
            default:
                return 0;
        }
    }

    private void makeKey(Intent intent) throws JSONException {
        String alias = intent.getStringExtra("alias");
        String algo = intent.hasExtra("algo") ? intent.getStringExtra("algo") : "aes";
        String auth = intent.hasExtra("auth") ? intent.getStringExtra("auth") : "none";
        int seconds = intent.getIntExtra("seconds", 0);
        boolean invalidate = intent.getBooleanExtra("invalidate", false);
        JSONObject out = new JSONObject();
        out.put("alias", alias).put("algo", algo).put("auth", auth).put("seconds", seconds);
        try {
            if (keystore().containsAlias(alias)) {
                out.put("outcome", "exists");
                record("makekey", "result", out);
                return;
            }
            boolean ec = algo.equals("ec");
            KeyGenParameterSpec.Builder spec = new KeyGenParameterSpec.Builder(alias,
                    ec ? KeyProperties.PURPOSE_SIGN | KeyProperties.PURPOSE_VERIFY
                            : KeyProperties.PURPOSE_ENCRYPT | KeyProperties.PURPOSE_DECRYPT);
            if (ec) {
                spec.setAlgorithmParameterSpec(new ECGenParameterSpec("secp256r1"));
                spec.setDigests(KeyProperties.DIGEST_SHA256);
            } else {
                spec.setBlockModes(KeyProperties.BLOCK_MODE_GCM);
                spec.setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE);
                spec.setKeySize(256);
            }
            int type = authType(auth);
            if (type != 0) {
                spec.setUserAuthenticationRequired(true);
                spec.setUserAuthenticationParameters(seconds, type);
                if ((type & KeyProperties.AUTH_BIOMETRIC_STRONG) != 0) {
                    spec.setInvalidatedByBiometricEnrollment(invalidate);
                }
            }
            if (ec) {
                KeyPairGenerator generator = KeyPairGenerator.getInstance(KeyProperties.KEY_ALGORITHM_EC, KEYSTORE);
                generator.initialize(spec.build());
                generator.generateKeyPair();
            } else {
                KeyGenerator generator = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, KEYSTORE);
                generator.init(spec.build());
                generator.generateKey();
            }
            out.put("outcome", "created");
        } catch (GeneralSecurityException | IOException | RuntimeException problem) {
            out.put("outcome", "failed");
            describe(out, problem);
        }
        record("makekey", "result", out);
    }

    private void listKeys(String aliases) throws JSONException {
        JSONArray list = new JSONArray();
        try {
            KeyStore store = keystore();
            List<String> names = aliases == null || aliases.isEmpty()
                    ? Collections.list(store.aliases()) : List.of(aliases.split(","));
            for (String alias : names) {
                JSONObject item = new JSONObject();
                item.put("alias", alias);
                item.put("present", store.containsAlias(alias));
                if (store.containsAlias(alias)) {
                    keyInfo(store, alias, item);
                }
                list.put(item);
            }
        } catch (GeneralSecurityException | IOException | RuntimeException problem) {
            JSONObject item = new JSONObject();
            describe(item, problem);
            list.put(item);
        }
        record("listkeys", "keys", list);
    }

    /** What a key requires, as KeyInfo says: nothing of the key itself. */
    private static void keyInfo(KeyStore store, String alias, JSONObject item) throws JSONException {
        try {
            Key key = store.getKey(alias, null);
            KeyInfo info;
            if (key instanceof SecretKey) {
                SecretKeyFactory factory = SecretKeyFactory.getInstance(key.getAlgorithm(), KEYSTORE);
                info = (KeyInfo) factory.getKeySpec((SecretKey) key, KeyInfo.class);
            } else if (key instanceof PrivateKey) {
                info = KeyFactory.getInstance(key.getAlgorithm(), KEYSTORE).getKeySpec(key, KeyInfo.class);
            } else {
                item.put("entry", "other");
                return;
            }
            item.put("entry", key instanceof SecretKey ? "secret" : "private");
            item.put("authRequired", info.isUserAuthenticationRequired());
            item.put("validitySeconds", info.getUserAuthenticationValidityDurationSeconds());
            item.put("authType", info.getUserAuthenticationType());
            item.put("invalidatedByEnrolment", info.isInvalidatedByBiometricEnrollment());
            item.put("securityLevel", info.getSecurityLevel());
        } catch (GeneralSecurityException | RuntimeException problem) {
            describe(item, problem);
        }
    }

    // ---- The known answers.

    private File vectorsFile() {
        return new File(getFilesDir(), "vectors.json");
    }

    private JSONObject vectors() throws JSONException, IOException {
        File file = vectorsFile();
        if (!file.exists()) {
            return new JSONObject();
        }
        return new JSONObject(new String(java.nio.file.Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8));
    }

    private void keepVector(String alias, String name, byte[]... parts) throws JSONException, IOException {
        JSONObject all = vectors();
        JSONObject one = all.optJSONObject(alias);
        if (one == null) {
            one = new JSONObject();
            all.put(alias, one);
        }
        for (int i = 0; i < parts.length; i++) {
            one.put(i == 0 ? name : name + i, Base64.getEncoder().encodeToString(parts[i]));
        }
        File temporary = new File(getFilesDir(), "vectors.tmp");
        try (FileOutputStream out = new FileOutputStream(temporary)) {
            out.write(all.toString().getBytes(StandardCharsets.UTF_8));
        }
        if (!temporary.renameTo(vectorsFile())) {
            throw new IOException("vectors.json was not replaced");
        }
    }

    private byte[] vector(String alias, String name) throws JSONException, IOException {
        JSONObject one = vectors().optJSONObject(alias);
        String value = one == null ? null : one.optString(name, null);
        return value == null ? null : Base64.getDecoder().decode(value);
    }

    /**
     * One use of a key without a prompt. The result says where it stopped (`stage`: load, init, final) and why; a
     * key that needs a per-use authentication gets as far as `final`.
     */
    private JSONObject useKey(String alias, String op, boolean store) throws JSONException {
        JSONObject out = new JSONObject();
        out.put("alias", alias).put("op", op);
        String stage = "load";
        try {
            Key key = keystore().getKey(alias, null);
            if (key == null) {
                out.put("outcome", "missing");
                return out;
            }
            switch (op) {
                case "encrypt": {
                    Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding");
                    stage = "init";
                    cipher.init(Cipher.ENCRYPT_MODE, (SecretKey) key);
                    stage = "final";
                    finishEncrypt(alias, cipher, store, out);
                    break;
                }
                case "decrypt": {
                    byte[] iv = vector(alias, "iv");
                    byte[] sealed = vector(alias, "ct");
                    if (iv == null || sealed == null) {
                        out.put("outcome", "no-vector");
                        return out;
                    }
                    Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding");
                    stage = "init";
                    cipher.init(Cipher.DECRYPT_MODE, (SecretKey) key, new GCMParameterSpec(GCM_TAG_BITS, iv));
                    stage = "final";
                    finishDecrypt(cipher, sealed, out);
                    break;
                }
                case "sign": {
                    Signature signature = Signature.getInstance("SHA256withECDSA");
                    stage = "init";
                    signature.initSign((PrivateKey) key);
                    stage = "final";
                    finishSign(alias, signature, store, out);
                    break;
                }
                case "verify": {
                    byte[] signed = vector(alias, "sig");
                    if (signed == null) {
                        out.put("outcome", "no-vector");
                        return out;
                    }
                    stage = "final";
                    out.put("verified", verify(alias, signed));
                    break;
                }
                default:
                    out.put("outcome", "unknown-op");
                    return out;
            }
            out.put("outcome", "ok");
        } catch (GeneralSecurityException | IOException | RuntimeException problem) {
            out.put("outcome", "failed");
            out.put("stage", stage);
            describe(out, problem);
        }
        return out;
    }

    private void finishEncrypt(String alias, Cipher cipher, boolean store, JSONObject out)
            throws GeneralSecurityException, JSONException, IOException {
        byte[] sealed = cipher.doFinal(KNOWN_PLAINTEXT);
        if (store) {
            keepVector(alias, "iv", cipher.getIV());
            keepVector(alias, "ct", sealed);
        }
        out.put("ivLength", cipher.getIV().length).put("ctLength", sealed.length).put("stored", store);
    }

    private void finishDecrypt(Cipher cipher, byte[] sealed, JSONObject out)
            throws GeneralSecurityException, JSONException {
        byte[] plain = cipher.doFinal(sealed);
        out.put("matches", java.util.Arrays.equals(plain, KNOWN_PLAINTEXT));
    }

    private void finishSign(String alias, Signature signature, boolean store, JSONObject out)
            throws GeneralSecurityException, JSONException, IOException {
        signature.update(KNOWN_MESSAGE);
        byte[] signed = signature.sign();
        if (store) {
            keepVector(alias, "sig", signed);
        }
        out.put("sigLength", signed.length).put("stored", store).put("verified", verify(alias, signed));
    }

    private boolean verify(String alias, byte[] signed) throws GeneralSecurityException, IOException {
        Certificate certificate = keystore().getCertificate(alias);
        Signature signature = Signature.getInstance("SHA256withECDSA");
        signature.initVerify(certificate.getPublicKey());
        signature.update(KNOWN_MESSAGE);
        return signature.verify(signed);
    }

    // ---- BiometricPrompt.

    private static int authenticators(String auth) {
        int strong = BiometricManager.Authenticators.BIOMETRIC_STRONG;
        int credential = BiometricManager.Authenticators.DEVICE_CREDENTIAL;
        switch (auth) {
            case "credential":
                return credential;
            case "both":
                return strong | credential;
            default:
                return strong;
        }
    }

    /** The CryptoObject for one per-use operation: the cipher or signature, initialised, before the prompt. */
    private BiometricPrompt.CryptoObject cryptoFor(String alias, String op)
            throws GeneralSecurityException, JSONException, IOException {
        Key key = keystore().getKey(alias, null);
        if (key == null) {
            throw new IllegalStateException("no such key");
        }
        if (op.equals("sign")) {
            Signature signature = Signature.getInstance("SHA256withECDSA");
            signature.initSign((PrivateKey) key);
            return new BiometricPrompt.CryptoObject(signature);
        }
        Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding");
        if (op.equals("decrypt")) {
            byte[] iv = vector(alias, "iv");
            if (iv == null) {
                throw new IllegalStateException("no stored vector");
            }
            cipher.init(Cipher.DECRYPT_MODE, (SecretKey) key, new GCMParameterSpec(GCM_TAG_BITS, iv));
        } else {
            cipher.init(Cipher.ENCRYPT_MODE, (SecretKey) key);
        }
        return new BiometricPrompt.CryptoObject(cipher);
    }

    private void prompt(Intent intent) throws JSONException {
        String id = activeId;
        if (activeCancel != null) {
            record("promptBusy");
            return;
        }
        String alias = intent.getStringExtra("alias");
        String op = intent.hasExtra("op") ? intent.getStringExtra("op") : "decrypt";
        String auth = intent.hasExtra("auth") ? intent.getStringExtra("auth") : "biometric";
        String title = intent.hasExtra("title") ? intent.getStringExtra("title") : "Biometric probe";
        boolean store = intent.getBooleanExtra("store", false);
        int delay = intent.getIntExtra("delay_ms", 0);
        int cancelAfter = intent.getIntExtra("cancel_ms", 0);
        String after = intent.getStringExtra("after");
        boolean withCrypto = alias != null && !intent.getBooleanExtra("nocrypto", false);
        BiometricPrompt.CryptoObject crypto = null;
        if (withCrypto) {
            try {
                crypto = cryptoFor(alias, op);
            } catch (GeneralSecurityException | IOException | RuntimeException problem) {
                JSONObject out = new JSONObject();
                out.put("stage", "init");
                describe(out, problem);
                record("promptNotStarted", "alias", alias, "op", op, "result", out);
                return;
            }
        }
        int allowed = authenticators(auth);
        BiometricPrompt.Builder builder = new BiometricPrompt.Builder(this).setTitle(title)
                .setConfirmationRequired(false).setAllowedAuthenticators(allowed);
        if ((allowed & BiometricManager.Authenticators.DEVICE_CREDENTIAL) == 0) {
            builder.setNegativeButton("Cancel", getMainExecutor(), (dialog, which) -> record("negativeButton"));
        }
        CancellationSignal signal = new CancellationSignal();
        activeCancel = signal;
        BiometricPrompt.AuthenticationCallback callback = new BiometricPrompt.AuthenticationCallback() {
            @Override public void onAuthenticationError(int errorCode, CharSequence errString) {
                finishPrompt(id, "error");
                record("onAuthenticationError", "code", errorCode, "message", String.valueOf(errString));
            }

            @Override public void onAuthenticationHelp(int helpCode, CharSequence helpString) {
                record("onAuthenticationHelp", "code", helpCode, "message", String.valueOf(helpString));
            }

            @Override public void onAuthenticationFailed() {
                record("onAuthenticationFailed");
            }

            @Override public void onAuthenticationSucceeded(BiometricPrompt.AuthenticationResult result) {
                finishPrompt(id, "succeeded");
                record("onAuthenticationSucceeded", "cryptoObject", result.getCryptoObject() != null,
                        "authenticationType", result.getAuthenticationType());
                onSucceeded(id, alias, op, result.getCryptoObject(), store, delay, after);
            }
        };
        record("promptStart", "alias", alias == null ? "" : alias, "op", op, "crypto", crypto != null,
                "auth", auth, "title", title);
        if (crypto != null) {
            builder.build().authenticate(crypto, signal, getMainExecutor(), callback);
        } else {
            builder.build().authenticate(signal, getMainExecutor(), callback);
        }
        if (cancelAfter > 0) {
            handler.postDelayed(() -> {
                if (activeCancel == signal) {
                    signal.cancel();
                    record("promptCancelled", "afterMs", cancelAfter);
                }
            }, cancelAfter);
        }
    }

    private void finishPrompt(String id, String outcome) {
        activeCancel = null;
        String saved = activeId;
        activeId = id;
        record("promptDone", "outcome", outcome);
        activeId = saved;
    }

    /** What follows a successful prompt: the crypto operation (after the delay) and the timed keys named in `after`. */
    private void onSucceeded(String id, String alias, String op, BiometricPrompt.CryptoObject crypto, boolean store,
            int delay, String after) {
        Runnable work = () -> {
            String saved = activeId;
            activeId = id;
            try {
                if (crypto != null) {
                    cryptoResult(alias, op, crypto, store);
                }
                if (after != null) {
                    for (String other : after.split(",")) {
                        record("usekey", "result", useKey(other, "encrypt", false));
                    }
                }
            } catch (JSONException problem) {
                failure = String.valueOf(problem);
            } finally {
                activeId = saved;
            }
        };
        if (delay > 0) {
            handler.postDelayed(work, delay);
        } else {
            work.run();
        }
    }

    private void cryptoResult(String alias, String op, BiometricPrompt.CryptoObject crypto, boolean store)
            throws JSONException {
        JSONObject out = new JSONObject();
        out.put("alias", alias).put("op", op);
        try {
            if (crypto.getCipher() != null && op.equals("decrypt")) {
                byte[] sealed = vector(alias, "ct");
                finishDecrypt(crypto.getCipher(), sealed, out);
            } else if (crypto.getCipher() != null) {
                finishEncrypt(alias, crypto.getCipher(), store, out);
            } else if (crypto.getSignature() != null) {
                finishSign(alias, crypto.getSignature(), store, out);
            }
            out.put("outcome", "ok");
        } catch (GeneralSecurityException | IOException | RuntimeException problem) {
            out.put("outcome", "failed");
            out.put("stage", "final");
            describe(out, problem);
        }
        record("cryptoResult", "result", out);
    }

    // ---- The state file.

    private void writeState(String nonce) throws JSONException, IOException {
        JSONObject state = new JSONObject();
        state.put("nonce", nonce);
        state.put("now", now());
        state.put("failure", failure);
        state.put("promptActive", activeCancel != null);
        state.put("events", new JSONArray(events));
        // A reader never sees half a file: the state is written under another name and renamed.
        File temporary = new File(getFilesDir(), "state.tmp");
        try (FileOutputStream out = new FileOutputStream(temporary)) {
            out.write(state.toString().getBytes(StandardCharsets.UTF_8));
        }
        if (!temporary.renameTo(new File(getFilesDir(), "state.json"))) {
            throw new IOException("state.json was not replaced");
        }
    }
}
