// SPDX-License-Identifier: Apache-2.0
package android.kernarium.speech;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.PatternMatcher;
import android.os.Process;
import android.os.SystemClock;
import android.os.SystemProperties;
import android.os.UserHandle;
import android.speech.tts.SynthesisCallback;
import android.speech.tts.SynthesisRequest;
import android.speech.tts.TextToSpeech;
import android.speech.tts.TextToSpeechService;
import android.speech.tts.UtteranceProgressListener;
import android.speech.tts.Voice;
import android.system.ErrnoException;
import android.system.Os;
import android.view.accessibility.AccessibilityManager;
import java.io.FileDescriptor;
import java.io.IOException;
import java.io.PrintWriter;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledThreadPoolExecutor;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.function.BooleanSupplier;
import java.util.function.Consumer;

public final class SpeechService extends TextToSpeechService {
    private static final int MFD_CLOEXEC = 1; // Linux memfd_create flag absent from OsConstants.
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private final ScheduledThreadPoolExecutor timers = new ScheduledThreadPoolExecutor(1);
    private final SpeechEngine.Clock clock = new SpeechEngine.Clock() {
        @Override
        public long millis() {
            return SystemClock.uptimeMillis();
        }

        @Override
        public void await(Object monitor, long millis) throws InterruptedException {
            monitor.wait(millis);
        }
    };
    private final SpeechEngine engine = new SpeechEngine(this::connect, worker, timers, clock);
    private Context storageContext;
    private AccessibilityManager accessibility;
    private volatile boolean touchExploring;
    private SpeechHost host;
    private final AccessibilityManager.TouchExplorationStateChangeListener touchExploration = enabled -> {
        touchExploring = enabled;
        SpeechHost current = host;
        if (current != null) {
            current.touchChanged();
        }
    };
    private final BroadcastReceiver packages = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            if (intent.getBooleanExtra(Intent.EXTRA_REPLACING, false)
                    && !Intent.ACTION_PACKAGE_REPLACED.equals(intent.getAction())) {
                return;
            }
            PackageManager pm = context.getPackageManager();
            Intent service = new Intent(TextToSpeech.Engine.INTENT_ACTION_TTS_SERVICE)
                    .setPackage(SpeechEngine.ESPEAK);
            int flags = PackageManager.MATCH_DIRECT_BOOT_AWARE | PackageManager.MATCH_DIRECT_BOOT_UNAWARE;
            engine.packageChanged(!pm.queryIntentServices(service, flags).isEmpty(),
                    Intent.ACTION_PACKAGE_REPLACED.equals(intent.getAction()));
        }
    };

    @Override
    public void onCreate() {
        super.onCreate();
        storageContext = createDeviceProtectedStorageContext();
        timers.setRemoveOnCancelPolicy(true);
        IntentFilter filter = new IntentFilter();
        filter.addAction(Intent.ACTION_PACKAGE_ADDED);
        filter.addAction(Intent.ACTION_PACKAGE_CHANGED);
        filter.addAction(Intent.ACTION_PACKAGE_REMOVED);
        filter.addAction(Intent.ACTION_PACKAGE_REPLACED);
        filter.addDataScheme("package");
        filter.addDataSchemeSpecificPart(SpeechEngine.ESPEAK, PatternMatcher.PATTERN_LITERAL);
        registerReceiver(packages, filter, Context.RECEIVER_NOT_EXPORTED);
        engine.start();
        if (UserHandle.myUserId() == UserHandle.USER_SYSTEM
                && SystemProperties.getInt("ro.kernarium.speech", 0) == 1) {
            accessibility = getSystemService(AccessibilityManager.class);
            if (accessibility != null) {
                accessibility.addTouchExplorationStateChangeListener(touchExploration);
                touchExploring = accessibility.isTouchExplorationEnabled();
            }
            var picker = new SpeechPickerNames(storageContext);
            host = new SpeechHost(clock, () -> touchExploring, SpeechAndroidText::systemLocale);
            engine.attachHost(host, picker::find, SpeechAndroidText::systemLocale);
        }
    }

    private SpeechEngine.Client connect(Consumer<Boolean> initialized, SpeechEngine.Events events) {
        return new InnerClient(initialized, events);
    }

    private final class InnerClient implements SpeechEngine.Client {
        private final AtomicBoolean abandoned = new AtomicBoolean();
        private final TextToSpeech tts;
        private Locale loadedLocale;

        InnerClient(Consumer<Boolean> initialized, SpeechEngine.Events events) {
            // This constructor is the only client entry point with fallback disabled.
            tts = new TextToSpeech(storageContext, result -> {
                if (abandoned.get()) {
                    // A pending SystemConnection may have had no session on the first shutdown.
                    // Run outside TextToSpeech's initialization callback and its lock.
                    new Handler(Looper.getMainLooper()).post(this::disconnect);
                } else {
                    initialized.accept(result == TextToSpeech.SUCCESS);
                }
            }, SpeechEngine.ESPEAK, null, false);
            tts.setOnUtteranceProgressListener(new UtteranceProgressListener() {
                @Override
                public void onStart(String id) {}

                @Override
                public void onBeginSynthesis(String id, int rate, int encoding, int channels) {
                    events.begin(id, new SpeechEngine.Format(rate, encoding, channels));
                }

                @Override
                public void onAudioAvailable(String id, byte[] bytes) {
                    events.audio(id, bytes);
                }

                @Override
                public void onRangeStart(String id, int start, int end, int frames) {
                    events.range(id, start, end, frames);
                }

                @Override
                public void onDone(String id) {
                    events.finished(id, true);
                }

                @Override
                @SuppressWarnings("deprecation")
                public void onError(String id) {
                    onError(id, TextToSpeech.ERROR);
                }

                @Override
                public void onError(String id, int code) {
                    events.finished(id, false);
                }

                @Override
                public void onStop(String id, boolean started) {
                    events.finished(id, false);
                }
            });
        }

        @Override
        public boolean submit(CharSequence text, Locale locale, int rate, int pitch, String id,
                BooleanSupplier submitted) {
            if (!SpeechEngine.ESPEAK.equals(tts.getCurrentEngine())) {
                return false;
            }
            if (!locale.equals(loadedLocale)) {
                if (tts.setLanguage(locale) < 0) {
                    return false;
                }
                loadedLocale = locale;
            }
            try {
                FileDescriptor fd = Os.memfd_create("kernarium-speech", MFD_CLOEXEC);
                try {
                    try (ParcelFileDescriptor file = ParcelFileDescriptor.dup(fd)) {
                        Bundle params = new Bundle();
                        // Preserve integer percentages without a float round-trip through the setters.
                        params.putInt(TextToSpeech.Engine.KEY_PARAM_RATE, rate);
                        params.putInt(TextToSpeech.Engine.KEY_PARAM_PITCH, pitch);
                        return submitted.getAsBoolean()
                                && tts.synthesizeToFile(text, params, file, id)
                                == TextToSpeech.SUCCESS;
                    }
                } finally {
                    Os.close(fd);
                }
            } catch (ErrnoException | IOException ignored) {
                return false;
            }
        }

        @Override
        public boolean stop() {
            return tts.stop() == TextToSpeech.SUCCESS;
        }

        @Override
        public void shutdown() {
            abandoned.set(true);
            disconnect();
        }

        private void disconnect() {
            tts.shutdown();
        }

        @Override
        public String engine() {
            return tts.getCurrentEngine();
        }
    }

    @Override
    public void onDestroy() {
        unregisterReceiver(packages);
        super.onDestroy();
        engine.close();
        if (accessibility != null) {
            accessibility.removeTouchExplorationStateChangeListener(touchExploration);
        }
        if (host != null) {
            host.close();
        }
        worker.shutdown();
        timers.shutdownNow();
    }

    @Override
    protected void onStop() {
        // The framework calls the request-scoped overload.
    }

    @Override
    protected void onStop(SynthesisRequest request) {
        engine.stop(request);
    }

    @Override
    protected void onSynthesizeText(SynthesisRequest request, SynthesisCallback callback) {
        Locale namedInner = SpeechVoices.byName(request.getVoiceName());
        Locale local = namedInner != null ? namedInner
                : SpeechVoices.match(request.getLanguage(), request.getCountry(), request.getVariant());
        if (local == null) {
            local = SpeechVoices.DEFAULT;
        }
        Locale locale = SpeechVoices.fromHostName(request.getVoiceName());
        if (locale == null) {
            locale = namedInner != null ? namedInner
                    : SpeechVoices.requested(request.getLanguage(), request.getCountry(), request.getVariant());
        }
        if (locale == null || locale.getLanguage().isEmpty()) {
            locale = local;
        }
        engine.synthesize(request, new SpeechEngine.Request(request.getCharSequenceText(), locale, local,
                        request.getSpeechRate(), Math.max(1, request.getPitch()),
                        request.getCallerUid() == Process.myUid()),
                new SpeechEngine.Output() {
                    @Override
                    public boolean start(SpeechEngine.Format format) {
                        return callback.start(format.sampleRate(), format.encoding(),
                                format.channels()) == TextToSpeech.SUCCESS;
                    }

                    @Override
                    public boolean audio(byte[] pcm, BooleanSupplier cancelled) {
                        int max = Math.min(SpeechChunks.BUFFER_SIZE, callback.getMaxBufferSize());
                        for (int offset = 0; offset < pcm.length; offset += max) {
                            int length = Math.min(max, pcm.length - offset);
                            if (cancelled.getAsBoolean()
                                    || callback.audioAvailable(pcm, offset, length) != TextToSpeech.SUCCESS) {
                                return false;
                            }
                        }
                        return true;
                    }

                    @Override
                    public boolean stopped() {
                        return isSynthesisStopped(callback);
                    }

                    @Override
                    public void range(int frames, int start, int end) {
                        callback.rangeStart(frames, start, end);
                    }

                    @Override
                    public SpeechEngine.Outcome finished(boolean success) {
                        int status = finishSynthesis(callback, success ? TextToSpeech.SUCCESS : TextToSpeech.ERROR_SERVICE);
                        return switch (status) {
                            case TextToSpeech.STOPPED -> SpeechEngine.Outcome.CANCELLED;
                            case TextToSpeech.SUCCESS -> success ? SpeechEngine.Outcome.COMPLETED : SpeechEngine.Outcome.FAILED;
                            default -> SpeechEngine.Outcome.FAILED;
                        };
                    }
                });
    }

    @Override
    protected String[] onGetLanguage() {
        return new String[] {"eng", "USA", ""};
    }

    @Override
    protected int onIsLanguageAvailable(String lang, String country, String variant) {
        Locale requested = SpeechVoices.requested(lang, country, variant);
        Locale offered = SpeechVoices.hostMatch(requested, hostVoices());
        int inner = SpeechVoices.availability(lang, country, variant);
        if (offered == null) {
            return inner;
        }
        int available = offered.equals(requested) ? TextToSpeech.LANG_COUNTRY_VAR_AVAILABLE
                : offered.getCountry().equals(requested.getCountry()) ? TextToSpeech.LANG_COUNTRY_AVAILABLE
                : TextToSpeech.LANG_AVAILABLE;
        return Math.max(inner, available);
    }

    @Override
    protected int onLoadLanguage(String lang, String country, String variant) {
        if (host != null) {
            host.prewarm(SpeechVoices.requested(lang, country, variant));
        }
        return onIsLanguageAvailable(lang, country, variant);
    }

    @Override
    public int onLoadVoice(String voiceName) {
        int status = onIsValidVoiceName(voiceName);
        Locale voice = SpeechVoices.fromHostName(voiceName);
        if (status == TextToSpeech.SUCCESS && voice != null && host != null) {
            host.prewarm(voice);
        }
        return status;
    }

    @Override
    public int onIsValidVoiceName(String voiceName) {
        Locale hostVoice = SpeechVoices.fromHostName(voiceName);
        return SpeechVoices.byName(voiceName) != null || (hostVoice != null && hostVoices().contains(hostVoice))
                ? TextToSpeech.SUCCESS : TextToSpeech.ERROR;
    }

    @Override
    public String onGetDefaultVoiceNameFor(String lang, String country, String variant) {
        Locale offered = SpeechVoices.hostMatch(SpeechVoices.requested(lang, country, variant), hostVoices());
        if (offered != null) {
            return SpeechVoices.hostName(offered);
        }
        Locale locale = SpeechVoices.match(lang, country, variant);
        return locale == null ? null : SpeechVoices.name(locale);
    }

    @Override
    public List<Voice> onGetVoices() {
        var inner = SpeechVoices.LOCALES.stream()
                .map(locale -> new Voice(SpeechVoices.name(locale), locale, Voice.QUALITY_NORMAL,
                        Voice.LATENCY_NORMAL, false, Set.of()));
        var fromHost = hostVoices().stream()
                .map(locale -> new Voice(SpeechVoices.hostName(locale), locale, Voice.QUALITY_HIGH,
                        Voice.LATENCY_NORMAL, false, Set.of()));
        return java.util.stream.Stream.concat(inner, fromHost).toList();
    }

    private List<Locale> hostVoices() {
        return host == null ? List.of() : host.voices();
    }

    @Override
    protected void dump(FileDescriptor fd, PrintWriter writer, String[] args) {
        engine.dump(writer);
        if (host != null) {
            host.dump(writer);
        }
    }
}
