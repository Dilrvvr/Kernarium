# SPDX-License-Identifier: GPL-2.0-or-later
"""Android signatures used to compile the speech service's glue on a JVM."""

from pathlib import Path

STUBS = {
    "app/Activity": """
public class Activity extends android.content.Context {
    public static java.util.Map<Integer, String> resources;
    public final android.widget.TextView paragraph = new android.widget.TextView();
    public int layout;
    public android.content.Intent intent = new android.content.Intent();
    public int resultCode = Integer.MIN_VALUE;
    public android.content.Intent result;
    public boolean finished;
    protected void onCreate(android.os.Bundle saved) {}
    public android.content.Intent getIntent() { return intent; }
    public final void setResult(int resultCode, android.content.Intent data) {
        this.resultCode = resultCode;
        result = data;
    }
    public void finish() { finished = true; }
    public void setContentView(int layout) { this.layout = layout; }
    public final CharSequence getText(int id) { return resources.get(id); }
    public final String getString(int id) { return resources.get(id); }
    @SuppressWarnings("unchecked")
    public <T extends android.view.View> T findViewById(int id) {
        return id == android.kernarium.speech.R.id.speech_about_text ? (T) paragraph : null;
    }
}""",
    "kernarium/speech/R": """
public final class R {
    public static final class id { public static final int speech_about_text = 1; }
    public static final class layout { public static final int speech_about = 2; }
    public static final class string {
        public static final int speech_about_description = 3, speech_about_other_user = 4, speech_about_language = 5;
    }
}""",
    "view/View": """
public class View {}""",
    "widget/TextView": """
public class TextView extends android.view.View {
    private CharSequence text = "";
    public final void setText(CharSequence updated) { text = updated; }
    public CharSequence getText() { return text; }
}""",
    "text/SpannableString": """
public class SpannableString implements Spanned {
    private record Span(Object what, int start, int end) {}
    private final String text;
    private final java.util.List<Span> spans = new java.util.ArrayList<>();
    public SpannableString(CharSequence source) { text = source.toString(); }
    public void setSpan(Object what, int start, int end, int flags) { spans.add(new Span(what, start, end)); }
    @SuppressWarnings("unchecked")
    public <T> T[] getSpans(int start, int end, Class<T> kind) {
        return spans.stream().map(Span::what).filter(kind::isInstance)
                .toArray(count -> (T[]) java.lang.reflect.Array.newInstance(kind, count));
    }
    private Span find(Object what) { return spans.stream().filter(span -> span.what() == what).findFirst().orElseThrow(); }
    public int getSpanStart(Object what) { return find(what).start(); }
    public int getSpanEnd(Object what) { return find(what).end(); }
    public int length() { return text.length(); }
    public char charAt(int index) { return text.charAt(index); }
    public CharSequence subSequence(int start, int end) { return text.substring(start, end); }
    @Override public String toString() { return text; }
}""",
    "content/Context": """
public class Context {
    public static final int RECEIVER_NOT_EXPORTED = 4;
    private BroadcastReceiver registered;
    private final android.content.pm.PackageManager packages = new android.content.pm.PackageManager();
    public Context createDeviceProtectedStorageContext() { return this; }
    public String getPackageName() { return "android.kernarium.speech"; }
    public void registerReceiver(BroadcastReceiver receiver, IntentFilter filter, int flags) { registered = receiver; }
    public void unregisterReceiver(BroadcastReceiver receiver) { registered = null; }
    public void dispatchBroadcast(Intent intent) { registered.onReceive(this, intent); }
    public android.content.pm.PackageManager getPackageManager() { return packages; }
    public static Object service;
    public <T> T getSystemService(Class<T> type) { return type.isInstance(service) ? type.cast(service) : null; }
}""",
    "content/BroadcastReceiver": """
public abstract class BroadcastReceiver {
    public abstract void onReceive(Context context, Intent intent);
}""",
    "content/Intent": """
public class Intent {
    public static final String ACTION_PACKAGE_ADDED = "added";
    public static final String ACTION_PACKAGE_CHANGED = "changed";
    public static final String ACTION_PACKAGE_REMOVED = "removed";
    public static final String ACTION_PACKAGE_REPLACED = "replaced";
    public static final String EXTRA_REPLACING = "replacing";
    private final String action;
    private boolean replacing;
    private final java.util.Map<String, Object> extras = new java.util.HashMap<>();
    public Intent() { this(null); }
    public Intent(String action) { this.action = action; }
    public Intent putExtra(String name, String value) { extras.put(name, value); return this; }
    public Intent putStringArrayListExtra(String name, java.util.ArrayList<String> value) {
        extras.put(name, value);
        return this;
    }
    public String getStringExtra(String name) { return (String) extras.get(name); }
    @SuppressWarnings("unchecked")
    public java.util.ArrayList<String> getStringArrayListExtra(String name) {
        return (java.util.ArrayList<String>) extras.get(name);
    }
    public Intent replacing() { replacing = true; return this; }
    public Intent setPackage(String packageName) { return this; }
    public String getAction() { return action; }
    public boolean getBooleanExtra(String name, boolean fallback) { return EXTRA_REPLACING.equals(name) ? replacing : fallback; }
}""",
    "content/IntentFilter": """
public class IntentFilter {
    public void addAction(String action) {}
    public void addDataScheme(String scheme) {}
    public void addDataSchemeSpecificPart(String part, int type) {}
}""",
    "content/pm/PackageManager": """
public class PackageManager {
    public static final int MATCH_DIRECT_BOOT_AWARE = 1;
    public static final int MATCH_DIRECT_BOOT_UNAWARE = 2;
    public boolean engineAvailable = true;
    public java.util.List<Object> queryIntentServices(android.content.Intent intent, int flags) {
        return engineAvailable ? java.util.List.of(new Object()) : java.util.List.of();
    }
}""",
    "content/res/Resources": """
public class Resources {
    private static final Resources SYSTEM = new Resources();
    private final Configuration configuration = new Configuration();
    public static Resources getSystem() { return SYSTEM; }
    public Configuration getConfiguration() { return configuration; }
}""",
    "content/res/Configuration": """
public class Configuration {
    private android.os.LocaleList locales = new android.os.LocaleList(java.util.Locale.US);
    public android.os.LocaleList getLocales() { return locales; }
    public void setLocales(android.os.LocaleList updated) { locales = updated; }
}""",
    "icu/util/ULocale": """
public final class ULocale {
    private final java.util.Locale locale;
    private ULocale(java.util.Locale locale) { this.locale = locale; }
    public static ULocale forLocale(java.util.Locale locale) { return new ULocale(locale); }
    public static ULocale addLikelySubtags(ULocale locale) { return locale; }
    public String getScript() {
        if (!locale.getScript().isEmpty()) return locale.getScript();
        return switch (locale.getLanguage()) {
            case "zh", "cmn", "yue" -> switch (locale.getCountry()) {
                case "TW", "HK", "MO" -> "Hant";
                default -> locale.getLanguage().equals("yue") ? "Hant" : "Hans";
            };
            default -> "Latn";
        };
    }
}""",
    "net/LocalSocket": """
public class LocalSocket implements java.io.Closeable {
    public void connect(LocalSocketAddress address) throws java.io.IOException {}
    public java.io.FileDescriptor getFileDescriptor() { return new java.io.FileDescriptor(); }
    public void close() throws java.io.IOException {}
}""",
    "net/LocalSocketAddress": """
public class LocalSocketAddress {
    public enum Namespace { ABSTRACT, RESERVED, FILESYSTEM }
    public LocalSocketAddress(String name, Namespace namespace) {}
}""",
    "os/Bundle": """
public class Bundle {
    private final java.util.Map<String, Integer> values = new java.util.HashMap<>();
    public void putInt(String key, int value) { values.put(key, value); }
    public int getInt(String key) { return values.getOrDefault(key, 0); }
}""",
    "os/Handler": """
public class Handler {
    public static final java.util.concurrent.BlockingQueue<Runnable> posts =
            new java.util.concurrent.LinkedBlockingQueue<>();
    public Handler(Looper looper) {}
    public boolean post(Runnable callback) { return posts.add(callback); }
    public boolean postDelayed(Runnable callback, long delayMillis) { return posts.add(callback); }
    public void removeCallbacks(Runnable callback) { posts.remove(callback); }
} """,
    "os/HandlerThread": """
public class HandlerThread extends Thread {
    public HandlerThread(String name) { super(name); }
    protected void onLooperPrepared() {}
    public static Runnable onStart = () -> {};
    public static boolean prepare;
    @Override public void start() {
        onStart.run();
        if (prepare) onLooperPrepared();
    }
    public boolean quitSafely() { return true; }
}""",
    "os/Looper": """
public class Looper {
    public static Looper getMainLooper() { return new Looper(); }
    public static Looper myLooper() { return getMainLooper(); }
    private static final MessageQueue queue = new MessageQueue();
    public static MessageQueue myQueue() { return queue; }
} """,
    "os/MessageQueue": """
public class MessageQueue {
    public interface OnFileDescriptorEventListener {
        int EVENT_INPUT = 1, EVENT_OUTPUT = 2, EVENT_ERROR = 4;
        int onFileDescriptorEvents(java.io.FileDescriptor fd, int events);
    }
    private OnFileDescriptorEventListener listener;
    public void addOnFileDescriptorEventListener(java.io.FileDescriptor fd, int events,
            OnFileDescriptorEventListener callback) { listener = callback; }
    public void removeOnFileDescriptorEventListener(java.io.FileDescriptor fd) { listener = null; }
    public void input() { listener.onFileDescriptorEvents(null, OnFileDescriptorEventListener.EVENT_INPUT); }
}""",
    "os/LocaleList": """
public final class LocaleList {
    private final java.util.List<java.util.Locale> locales;
    public LocaleList(java.util.Locale... locales) { this.locales = java.util.List.of(locales); }
    public boolean isEmpty() { return locales.isEmpty(); }
    public java.util.Locale get(int index) { return index < locales.size() ? locales.get(index) : null; }
    public static boolean isPseudoLocale(java.util.Locale locale) {
        return java.util.Set.of("en-XA", "ar-XB").contains(locale.toLanguageTag());
    }
}""",
    "os/ParcelFileDescriptor": """
public class ParcelFileDescriptor implements AutoCloseable {
    public static ParcelFileDescriptor dup(java.io.FileDescriptor fd) throws java.io.IOException {
        return new ParcelFileDescriptor();
    }
    public void close() throws java.io.IOException {}
}""",
    "os/PatternMatcher": """
public class PatternMatcher { public static final int PATTERN_LITERAL = 0; }""",
    "os/Process": """
public class Process {
    public static int user;
    public static int myUid() { return 10001 + user * 100000; }
}""",
    "os/UserHandle": """
public final class UserHandle {
    public static final int USER_SYSTEM = 0;
    public static int myUserId() { return Process.user; }
}""",
    "os/SystemProperties": """
public final class SystemProperties {
    public static int speech;
    public static int getInt(String key, int fallback) {
        return key.equals("ro.kernarium.speech") && speech != 0 ? speech : fallback;
    }
}""",
    "os/SystemClock": """
public class SystemClock {
    public static long elapsedRealtime() { return java.util.concurrent.TimeUnit.NANOSECONDS.toMillis(System.nanoTime()); }
    public static long uptimeMillis() { return elapsedRealtime(); }
} """,
    "speech/tts/SynthesisCallback": """
public interface SynthesisCallback {
    int start(int sampleRate, int audioFormat, int channelCount);
    int audioAvailable(byte[] pcm, int offset, int length);
    int getMaxBufferSize();
    void error(int code);
    int done();
    boolean hasStarted();
    boolean hasFinished();
    default void rangeStart(int frame, int start, int end) {}
}""",
    "speech/tts/SynthesisRequest": """
public class SynthesisRequest {
    private final CharSequence text;
    private final int rate;
    private final int pitch;
    private final int callerUid;
    public String language = "eng", country = "USA";
    public SynthesisRequest(CharSequence text, int rate) {
        this(text, rate, 100, 10002);
    }
    public SynthesisRequest(CharSequence text, int rate, int pitch, int callerUid) {
        this.text = text;
        this.rate = rate;
        this.pitch = pitch;
        this.callerUid = callerUid;
    }
    public CharSequence getCharSequenceText() { return text; }
    public String getVoiceName() { return ""; }
    public String getLanguage() { return language; }
    public String getCountry() { return country; }
    public String getVariant() { return ""; }
    public int getSpeechRate() { return rate; }
    public int getPitch() { return pitch; }
    public int getCallerUid() { return callerUid; }
}""",
    "speech/tts/TextToSpeech": """
public final class TextToSpeech {
    public static final int SUCCESS = 0, ERROR = -1, STOPPED = -2, ERROR_SERVICE = -4;
    public static final int LANG_AVAILABLE = 0, LANG_COUNTRY_AVAILABLE = 1, LANG_COUNTRY_VAR_AVAILABLE = 2;
    public static class Engine {
        public static final String INTENT_ACTION_TTS_SERVICE = "tts";
        public static final int CHECK_VOICE_DATA_PASS = 1;
        public static final String EXTRA_AVAILABLE_VOICES = "availableVoices";
        public static final String EXTRA_UNAVAILABLE_VOICES = "unavailableVoices";
        public static final String KEY_PARAM_RATE = "rate", KEY_PARAM_PITCH = "pitch";
    }
    public interface OnInitListener { void onInit(int status); }
    public static final java.util.concurrent.BlockingQueue<TextToSpeech> constructed =
            new java.util.concurrent.LinkedBlockingQueue<>();
    public final java.util.concurrent.BlockingQueue<Submission> submissions =
            new java.util.concurrent.LinkedBlockingQueue<>();
    public final java.util.concurrent.BlockingQueue<Boolean> shutdowns =
            new java.util.concurrent.LinkedBlockingQueue<>();
    public final java.util.concurrent.BlockingQueue<Boolean> stops =
            new java.util.concurrent.LinkedBlockingQueue<>();
    public final java.util.concurrent.BlockingQueue<java.util.Locale> languages =
            new java.util.concurrent.LinkedBlockingQueue<>();
    public record Submission(CharSequence text, android.os.Bundle params, String id) {}
    public volatile UtteranceProgressListener progress;
    private final OnInitListener listener;
    private final String engine;
    public TextToSpeech(android.content.Context context, OnInitListener listener, String engine,
            String packageName, boolean useFallback) {
        if (useFallback) throw new AssertionError("fallback enabled");
        this.listener = listener;
        this.engine = engine;
        constructed.add(this);
    }
    public void initialize(int status) { listener.onInit(status); }
    public String getCurrentEngine() { return engine; }
    public int setLanguage(java.util.Locale locale) { languages.add(locale); return SUCCESS; }
    public int setOnUtteranceProgressListener(UtteranceProgressListener listener) {
        progress = listener;
        return SUCCESS;
    }
    public int synthesizeToFile(CharSequence text, android.os.Bundle params,
            android.os.ParcelFileDescriptor fd, String id) {
        submissions.add(new Submission(text, params, id));
        return SUCCESS;
    }
    public int stop() { stops.add(true); return SUCCESS; }
    public void shutdown() { shutdowns.add(true); }
}""",
    "speech/tts/TtsEngines": """
public class TtsEngines {
    /** What the person chose for the engine in Settings; null where nothing was chosen. */
    public static java.util.Locale preferred;
    /** The locale the framework falls back to where nothing was chosen. */
    public static java.util.Locale fallback = java.util.Locale.US;
    /** The framework cannot say. */
    public static boolean failing;
    public TtsEngines(android.content.Context context) {}
    public java.util.Locale getLocalePrefForEngine(String engine) {
        if (failing) throw new IllegalStateException("no settings");
        return preferred != null ? preferred : fallback;
    }
}""",
    "speech/tts/TextToSpeechService": """
public abstract class TextToSpeechService extends android.content.Context {
    public void onCreate() {}
    public void onDestroy() {}
    protected abstract void onStop();
    protected void onStop(SynthesisRequest request) { onStop(); }
    public interface FrameworkCallback extends SynthesisCallback {
        boolean isStopped();
        int finishSynthesis(int status);
    }
    protected final boolean isSynthesisStopped(SynthesisCallback callback) {
        return ((FrameworkCallback) callback).isStopped();
    }
    protected final int finishSynthesis(SynthesisCallback callback, int status) {
        return ((FrameworkCallback) callback).finishSynthesis(status);
    }
    protected abstract void onSynthesizeText(SynthesisRequest request, SynthesisCallback callback);
    protected abstract String[] onGetLanguage();
    protected abstract int onIsLanguageAvailable(String lang, String country, String variant);
    protected abstract int onLoadLanguage(String lang, String country, String variant);
    public int onLoadVoice(String voiceName) { return 0; }
    public int onIsValidVoiceName(String voiceName) { return 0; }
    public String onGetDefaultVoiceNameFor(String lang, String country, String variant) { return null; }
    public java.util.List<Voice> onGetVoices() { return null; }
    protected void dump(java.io.FileDescriptor fd, java.io.PrintWriter writer, String[] args) {}
}""",
    "speech/tts/UtteranceProgressListener": """
public abstract class UtteranceProgressListener {
    public abstract void onStart(String id);
    public void onBeginSynthesis(String id, int rate, int encoding, int channels) {}
    public void onAudioAvailable(String id, byte[] audio) {}
    public abstract void onDone(String id);
    @Deprecated public abstract void onError(String id);
    public void onError(String id, int code) { onError(id); }
    public void onStop(String id, boolean started) {}
    public void onRangeStart(String id, int start, int end, int frame) {}
}""",
    "speech/tts/Voice": """
public class Voice {
    public static final int QUALITY_NORMAL = 300, QUALITY_HIGH = 400, LATENCY_NORMAL = 300;
    private final String name;
    public Voice(String name, java.util.Locale locale, int quality, int latency, boolean network,
            java.util.Set<String> features) { this.name = name; }
    public String getName() { return name; }
}""",
    "system/Os": """
public class Os {
    public static java.io.FileDescriptor memfd_create(String name, int flags) throws ErrnoException {
        return new java.io.FileDescriptor();
    }
    public static void close(java.io.FileDescriptor fd) throws ErrnoException {}
    public static int fcntlInt(java.io.FileDescriptor fd, int command, int flags) throws ErrnoException { return 0; }
    public static byte[] speechInput, speechOutput;
    public static int read(java.io.FileDescriptor fd, java.nio.ByteBuffer bytes)
            throws ErrnoException, java.io.InterruptedIOException {
        if (speechInput == null) throw new ErrnoException("read", OsConstants.EAGAIN);
        byte[] data = speechInput;
        speechInput = null;
        bytes.put(data);
        return data.length;
    }
    public static int write(java.io.FileDescriptor fd, java.nio.ByteBuffer bytes)
            throws ErrnoException, java.io.InterruptedIOException {
        byte[] data = new byte[bytes.remaining()];
        bytes.get(data);
        speechOutput = data;
        return data.length;
    }
}""",
    "system/ErrnoException": """
public class ErrnoException extends Exception {
    private static final long serialVersionUID = 1;
    public final int errno;
    public ErrnoException(String function, int errno) { super(function); this.errno = errno; }
}""",
    "system/OsConstants": """
public final class OsConstants {
    public static final int F_GETFL = 3, F_SETFL = 4, O_NONBLOCK = 2048, EAGAIN = 11, EINTR = 4;
}""",
    "text/Spanned": """
public interface Spanned extends CharSequence {
    int SPAN_INCLUSIVE_EXCLUSIVE = 17;
    <T> T[] getSpans(int start, int end, Class<T> kind);
    int getSpanStart(Object span);
    int getSpanEnd(Object span);
}""",
    "text/style/LocaleSpan": """
public class LocaleSpan {
    private final java.util.Locale locale;
    public LocaleSpan(java.util.Locale locale) { this.locale = locale; }
    public java.util.Locale getLocale() { return locale; }
}""",
    "text/style/TtsSpan": """
public class TtsSpan {
    public static final String TYPE_VERBATIM = "android.type.verbatim";
    public static final String TYPE_DIGITS = "android.type.digits";
    public static final String TYPE_TELEPHONE = "android.type.telephone";
    private final String type;
    public TtsSpan(String type, android.os.PersistableBundle args) { this.type = type; }
    public String getType() { return type; }
}""",
    "os/PersistableBundle": """
public final class PersistableBundle {}""",
    "view/accessibility/AccessibilityManager": """
public class AccessibilityManager {
    public interface TouchExplorationStateChangeListener { void onTouchExplorationStateChanged(boolean enabled); }
    public boolean enabled;
    public boolean sampled;
    public TouchExplorationStateChangeListener listener;
    public boolean isTouchExplorationEnabled() { sampled = true; return enabled; }
    public boolean addTouchExplorationStateChangeListener(TouchExplorationStateChangeListener callback) {
        listener = callback;
        return true;
    }
    public boolean removeTouchExplorationStateChangeListener(TouchExplorationStateChangeListener callback) {
        if (listener != callback) throw new AssertionError("unexpected touch-exploration listener");
        listener = null;
        return true;
    }
}""",
    "com/android/internal/app/LocalePicker": """
public class LocalePicker {
    public static String[] getSystemAssetLocales() {
        return new String[] {"ja", "en", "fr", "zh-TW"};
    }
    public static String[] getSupportedLocales(android.content.Context context) {
        return new String[] {"ja-JP", "ja-JP-u-nu-latn", "en-CA", "fr-CA", "en-XA", "km-KH",
                "zh-Hant-TW", "zh-Hans-CN"};
    }
}""",
    "com/android/internal/app/LocaleHelper": """
public class LocaleHelper {
    public static String getDisplayName(java.util.Locale locale, java.util.Locale display, boolean sentenceCase) {
        return locale.getDisplayName(display);
    }
    public static String getDisplayCountry(java.util.Locale locale, java.util.Locale display) {
        return locale.getDisplayCountry(display);
    }
}""",
}


def write_stubs(root: Path) -> list[Path]:
    paths = []
    for name, body in STUBS.items():
        qualified = name if name.startswith("com/") else f"android/{name}"
        path = root / f"{qualified}.java"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(f"package {qualified.rsplit('/', 1)[0].replace('/', '.')};\n{body}\n")
        paths.append(path)
    return paths
