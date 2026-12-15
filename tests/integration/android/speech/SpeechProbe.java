// SPDX-License-Identifier: Apache-2.0
package org.example.andarium.speechprobe;

import android.app.Activity;
import android.app.Instrumentation;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.content.pm.ServiceInfo;
import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioPlaybackCaptureConfiguration;
import android.media.AudioRecord;
import android.media.AudioTimestamp;
import android.media.MediaRecorder;
import android.media.projection.MediaProjection;
import android.media.projection.MediaProjectionConfig;
import android.media.projection.MediaProjectionManager;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Bundle;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.SystemClock;
import android.speech.tts.TextToSpeech;
import android.speech.tts.UtteranceProgressListener;
import android.speech.tts.Voice;
import android.system.Os;
import android.text.SpannableString;
import android.text.Spanned;
import android.text.style.LocaleSpan;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileDescriptor;
import java.io.FileOutputStream;
import java.io.IOException;
import java.math.BigInteger;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.TreeSet;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.FutureTask;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

public final class SpeechProbe extends Instrumentation {
    private static final String ENGINE = "android.kernarium.speech";
    private static final String ESPEAK = "com.reecedunn.espeak";
    private static final String SAMPLE = "The blue train stops at the next station.";
    private static final String SPEECH_CANARY = "SPEECHCANARY701874";
    private static final String HOST_SAMPLE = SPEECH_CANARY + " " + SAMPLE;
    private static final String INDEPENDENT_SAMPLE = SPEECH_CANARY + " The independent caller.";
    private static final String REPLACEMENT_SAMPLE = SPEECH_CANARY + " The replacement caller.";
    private static final String QUEUED =
            "This brief synthetic sentence waits behind an unrelated caller until the engine finishes its work.";
    private static final String LONG = "A blue train crosses the river before dawn. ".repeat(94);
    private static final String FIRST_CHUNK = "Across the broad valley the morning train follows the river "
            + "and carries its passengers toward a quiet village where they can walk through the open market "
            + "and buy a basket of fresh apples before following the narrow path through the woods to the "
            + "station beside the old stone bridge. ";
    // Keep more than five seconds of the first chunk left at the second chunk's deadline.
    private static final String LAST_CHUNK = "The last bell rings in the valley.";
    private static final String COMMAND = "org.example.andarium.speechprobe.COMMAND";
    private static final int FOUR_MIB = 4 * 1024 * 1024;
    // eSpeak's pitch flutter persists between requests, so separate streams can differ slightly.
    private static final int PCM_TOLERANCE_MS = 5;
    private static final ArrayBlockingQueue<ProjectionResult> PROJECTIONS = new ArrayBlockingQueue<>(1);
    private final ArrayBlockingQueue<Intent> commands = new ArrayBlockingQueue<>(1);
    private Client holder;
    private Client lossClient;
    private Result lost;
    private Client blocker;
    private long firstChunkMillis;
    private Recording microphone;
    private Recording playback;
    private Client hostCaller;
    private Client hostOther;
    private Result hostResult;
    private List<Locale> voiceRequests = List.of();

    @Override
    public void onCreate(Bundle args) {
        super.onCreate(args);
        start();
    }

    @Override
    public void onStart() {
        BroadcastReceiver receiver = new BroadcastReceiver() {
            @Override public void onReceive(Context context, Intent intent) {
                commands.offer(intent);
            }
        };
        Context context = getTargetContext();
        context.registerReceiver(receiver, new IntentFilter(COMMAND), Context.RECEIVER_EXPORTED);
        try {
            Bundle ready = new Bundle();
            ready.putString("verdict", "READY");
            sendStatus(0, ready);
            long deadline = SystemClock.uptimeMillis() + TimeUnit.MINUTES.toMillis(35);
            while (SystemClock.uptimeMillis() < deadline) {
                Intent command = commands.poll(7, TimeUnit.MINUTES);
                if (command == null || "close".equals(command.getStringExtra("mode"))) {
                    break;
                }
                Bundle reply = new Bundle();
                reply.putInt("token", command.getIntExtra("token", -1));
                try {
                    run(command.getStringExtra("mode"), reply);
                    reply.putString("verdict", "PASS");
                } catch (Exception | AssertionError problem) {
                    reply.putString("verdict", "FAIL");
                    reply.putString("diagnostic", problem.toString());
                }
                sendStatus(0, reply);
            }
        } catch (InterruptedException interrupted) {
            Thread.currentThread().interrupt();
        } finally {
            if (microphone != null) {
                microphone.capturing.set(false);
            }
            if (playback != null) {
                playback.capturing.set(false);
                context.stopService(new Intent(context, CaptureService.class));
            }
            if (holder != null) {
                holder.close();
            }
            if (lossClient != null) {
                lossClient.close();
            }
            if (blocker != null) {
                blocker.close();
            }
            if (hostCaller != null) {
                hostCaller.close();
            }
            if (hostOther != null) {
                hostOther.close();
            }
            context.unregisterReceiver(receiver);
            finish(Activity.RESULT_OK, new Bundle());
        }
    }

    private void run(String mode, Bundle output) throws Exception {
        if (mode.startsWith("voice-selections:")) {
            String[] range = mode.split(":", -1);
            require(range.length == 3, "missing voice selection range");
            voiceSelections(Integer.parseInt(range[1]), Integer.parseInt(range[2]), output);
            return;
        }
        switch (mode) {
            case "fresh": defaults(ESPEAK); break;
            case "selected": defaults(ENGINE); break;
            case "hold":
                if (holder != null) {
                    holder.close();
                    holder = null;
                }
                holder = new Client(getTargetContext(), ENGINE);
                break;
            case "release":
                if (holder != null) {
                    holder.close();
                    holder = null;
                }
                break;
            case "latency": latency(output); break;
            case "memfd": files(output); break;
            case "slow": slow(output); break;
            case "markup": markup(output); break;
            case "markup-limit": markupLimit(); break;
            case "cold": sample(output); break;
            case "cold-controls": sampleControls(output); break;
            case "busy": busy(output); break;
            case "losing": losing(output); break;
            case "pipeline-start": pipelineStart(output); break;
            case "pipeline-end": pipelineEnd(output); break;
            case "check-lost":
                require(lost != null && lossClient != null, "no lost utterance to recheck");
                lost.assertServiceError();
                lossClient.close();
                lost = null;
                lossClient = null;
                break;
            case "unusable": unusable(output); break;
            case "flush": flush(); break;
            case "voices": voices(output); break;
            case "host-tone": hostTone(output, false); break;
            case "host-recovery-pcm": hostTone(output, true); break;
            case "direct-host-text-pcm": directHostText(output, HOST_SAMPLE); break;
            case "direct-host-suffix-pcm": directHostText(output, SAMPLE); break;
            case "host-fallback-unusable": hostFallbackUnusable(); break;
            case "host-start": hostStart(); break;
            case "host-flush": hostFlush(output); break;
            case "host-language": hostLanguage(output); break;
            case "host-han": hostHan(output); break;
            case "host-picker": hostPicker(output); break;
            case "host-character": hostCharacter(output); break;
            case "relay-denied": relayDenied(output); break;
            case "settings-page": settingsPage(output); break;
            case "capture-request":
                PROJECTIONS.clear();
                getTargetContext().startActivity(new Intent(getTargetContext(), CaptureActivity.class)
                        .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
                break;
            case "capture-start":
                require(playback == null, "playback capture already started");
                ProjectionResult grant = PROJECTIONS.poll(8, TimeUnit.SECONDS);
                require(grant != null && grant.projection() != null, "MediaProjection permission unavailable");
                playback = new Recording(getTargetContext().getFileStreamPath("speech-playback.pcm"), grant.projection());
                playback.start();
                break;
            case "capture-stop":
                require(playback != null, "playback capture not started");
                try {
                    CaptureSummary summary = playback.finish();
                    require(summary.samples() > 0 && summary.nanoTime() > 0, "playback timing was unavailable");
                    output.putInt("samples", summary.samples());
                    output.putInt("sample_rate", Recording.SAMPLE_RATE);
                    output.putLong("anchor_frame", summary.frame());
                    output.putLong("anchor_nanos", summary.nanoTime());
                } finally {
                    playback = null;
                    getTargetContext().stopService(new Intent(getTargetContext(), CaptureService.class));
                }
                break;
            case "record-start":
                require(microphone == null, "recording already started");
                Recording recording = new Recording(getTargetContext().getFileStreamPath("speech-microphone.pcm"), null);
                recording.start();
                microphone = recording;
                break;
            case "record-stop":
                require(microphone != null, "recording not started");
                Recording stopped = microphone;
                microphone = null;
                int samples = stopped.finish().samples();
                require(samples > 0, "microphone returned no samples");
                output.putInt("samples", samples);
                output.putInt("sample_rate", Recording.SAMPLE_RATE);
                break;
            default: throw new AssertionError("unknown speech probe mode");
        }
    }

    private static void require(boolean condition, String diagnostic) {
        if (!condition) {
            throw new AssertionError(diagnostic);
        }
    }

    private static void relayDenied(Bundle output) throws IOException {
        try (LocalSocket socket = new LocalSocket()) {
            try {
                socket.connect(new LocalSocketAddress("kernarium_speech", LocalSocketAddress.Namespace.RESERVED));
            } catch (IOException denied) {
                require("Permission denied".equals(denied.getMessage()), "speech relay failure was not EACCES");
                output.putString("socket", "EACCES");
                return;
            }
            throw new AssertionError("probe app connected to the speech relay");
        }
    }

    private static final class Recording {
        static final int SAMPLE_RATE = 48_000;
        private static final int MAX_SAMPLES = 3 * 60 * SAMPLE_RATE;
        final AtomicBoolean capturing = new AtomicBoolean(true);
        private final CountDownLatch started = new CountDownLatch(1);
        private final FutureTask<CaptureSummary> result;
        private final File file;
        private final MediaProjection projection;

        Recording(File file, MediaProjection projection) {
            this.file = file;
            this.projection = projection;
            result = new FutureTask<>(this::record);
        }

        void start() throws Exception {
            new Thread(() -> {
                result.run();
                started.countDown();
            }, "speech-probe-recording").start();
            if (!started.await(8, TimeUnit.SECONDS)) {
                capturing.set(false);
                throw new AssertionError("recording did not start");
            }
            if (result.isDone()) {
                result.get();
            }
        }

        CaptureSummary finish() throws Exception {
            capturing.set(false);
            return result.get(8, TimeUnit.SECONDS);
        }

        private CaptureSummary record() throws Exception {
            var format = new AudioFormat.Builder().setSampleRate(SAMPLE_RATE)
                    .setChannelMask(AudioFormat.CHANNEL_IN_MONO)
                    .setEncoding(AudioFormat.ENCODING_PCM_16BIT).build();
            var builder = new AudioRecord.Builder().setAudioFormat(format);
            if (projection == null) {
                builder.setAudioSource(MediaRecorder.AudioSource.MIC);
            } else {
                builder.setAudioPlaybackCaptureConfig(new AudioPlaybackCaptureConfiguration.Builder(projection)
                        .addMatchingUsage(AudioAttributes.USAGE_MEDIA).build());
            }
            var audio = builder.build();
            try (var output = new FileOutputStream(file)) {
                audio.startRecording();
                require(audio.getRecordingState() == AudioRecord.RECORDSTATE_RECORDING, "recording did not start");
                started.countDown();
                long deadline = SystemClock.uptimeMillis() + TimeUnit.MINUTES.toMillis(3);
                var buffer = new short[2048];
                var bytes = ByteBuffer.allocate(buffer.length * 2).order(ByteOrder.LITTLE_ENDIAN);
                int total = 0;
                while (capturing.get() && total < MAX_SAMPLES && SystemClock.uptimeMillis() < deadline) {
                    int collected = audio.read(buffer, 0, Math.min(buffer.length, MAX_SAMPLES - total),
                            AudioRecord.READ_NON_BLOCKING);
                    require(collected >= 0, "recording sample read failed");
                    if (collected == 0) {
                        Thread.sleep(10);
                        continue;
                    }
                    bytes.clear();
                    for (int index = 0; index < collected; index++) {
                        bytes.putShort(buffer[index]);
                    }
                    output.write(bytes.array(), 0, bytes.position());
                    total += collected;
                }
                var timestamp = new AudioTimestamp();
                if (projection != null) {
                    require(audio.getTimestamp(timestamp, AudioTimestamp.TIMEBASE_MONOTONIC) == 0,
                            "playback capture did not return a monotonic timestamp");
                }
                return new CaptureSummary(total, timestamp.framePosition, timestamp.nanoTime);
            } finally {
                audio.release();
            }
        }
    }

    private record CaptureSummary(int samples, long frame, long nanoTime) {}
    private record ProjectionResult(MediaProjection projection) {}

    public static final class CaptureActivity extends Activity {
        @Override @SuppressWarnings("deprecation")
        protected void onCreate(Bundle saved) {
            super.onCreate(saved);
            var manager = getSystemService(MediaProjectionManager.class);
            Intent request = Build.VERSION.SDK_INT >= 34
                    ? manager.createScreenCaptureIntent(MediaProjectionConfig.createConfigForDefaultDisplay())
                    : manager.createScreenCaptureIntent();
            startActivityForResult(request, 1);
        }

        @Override @SuppressWarnings("deprecation")
        protected void onActivityResult(int request, int result, Intent data) {
            super.onActivityResult(request, result, data);
            if (request == 1 && result == RESULT_OK && data != null) {
                startForegroundService(new Intent(this, CaptureService.class).putExtra("permission", data));
            } else {
                PROJECTIONS.offer(new ProjectionResult(null));
            }
            finish();
        }
    }

    public static final class CaptureService extends Service {
        private MediaProjection projection;

        @Override public IBinder onBind(Intent intent) { return null; }

        @Override public int onStartCommand(Intent intent, int flags, int id) {
            String channel = "speech-probe-capture";
            getSystemService(NotificationManager.class).createNotificationChannel(
                    new NotificationChannel(channel, "Speech proof", NotificationManager.IMPORTANCE_LOW));
            startForeground(1, new Notification.Builder(this, channel).setContentTitle("Speech proof playback capture")
                    .setSmallIcon(android.R.drawable.ic_btn_speak_now).build(),
                    ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION);
            Intent grant = intent.getParcelableExtra("permission", Intent.class);
            projection = getSystemService(MediaProjectionManager.class).getMediaProjection(Activity.RESULT_OK, grant);
            if (projection != null) {
                projection.registerCallback(new MediaProjection.Callback() {
                    @Override public void onStop() { stopSelf(); }
                }, new Handler(Looper.getMainLooper()));
            }
            PROJECTIONS.offer(new ProjectionResult(projection));
            return START_NOT_STICKY;
        }

        @Override public void onDestroy() {
            if (projection != null) {
                projection.stop();
            }
            super.onDestroy();
        }
    }

    private static MessageDigest sha256() {
        try {
            return MessageDigest.getInstance("SHA-256");
        } catch (NoSuchAlgorithmException unavailable) {
            throw new AssertionError("SHA-256 unavailable", unavailable);
        }
    }

    private void defaults(String expected) throws Exception {
        try (Client client = new Client(getTargetContext(), null)) {
            require(expected.equals(client.tts.getDefaultEngine()), "wrong default engine");
            Voice voice = client.tts.getVoice();
            require(voice != null && wrapperVoice(voice) == ENGINE.equals(expected),
                    "wrong engine bound for the default client");
            PackageManager pm = getTargetContext().getPackageManager();
            CharSequence label = pm.getApplicationLabel(pm.getApplicationInfo(ENGINE, 0));
            require("iOS voices".contentEquals(label), "unexpected engine label");
        }
    }

    private static boolean wrapperVoice(Voice voice) {
        return voice.getName().endsWith("-x-espeak") || voice.getName().endsWith("-x-host");
    }

    /** Opens the engine's settings page as Android's speech settings do, through their hidden helper. */
    private void settingsPage(Bundle output) throws ReflectiveOperationException {
        Class<?> engines = Class.forName("android.speech.tts.TtsEngines");
        Intent page = (Intent) engines.getMethod("getSettingsIntent", String.class)
                .invoke(engines.getConstructor(Context.class).newInstance(getTargetContext()), ENGINE);
        require(page != null && page.getComponent() != null, "the engine names no settings activity");
        output.putString("component", page.getComponent().flattenToString());
        getTargetContext().startActivity(page.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
    }

    private void hostTone(Bundle output, boolean record) throws Exception {
        try (Client delegated = new Client(getTargetContext(), ENGINE)) {
            delegated.configure(1f, Locale.US);
            Result result = delegated.speak(HOST_SAMPLE, TextToSpeech.QUEUE_ADD, record);
            hostSample(result, output);
            if (record) {
                writeHostPcm(result);
            }
        }
    }

    private void directHostText(Bundle output, String text) throws Exception {
        try (Client direct = new Client(getTargetContext(), ESPEAK)) {
            direct.configure(1f, Locale.US);
            Result result = direct.speak(text, TextToSpeech.QUEUE_ADD, true);
            hostSample(result, output);
            writeHostPcm(result);
        }
    }

    private void writeHostPcm(Result result) throws IOException {
        byte[] pcm = result.pcm();
        require(pcm.length == result.pcmFormat().bytes(), "recorded host PCM was truncated");
        try (var stream = getTargetContext().openFileOutput("speech-host.pcm", Context.MODE_PRIVATE)) {
            stream.write(pcm);
        }
    }

    private void hostFallbackUnusable() throws Exception {
        try (Client delegated = new Client(getTargetContext(), ENGINE)) {
            delegated.configure(1f, Locale.GERMANY);
            delegated.speak(SPEECH_CANARY + " Ein kurzer Satz.", TextToSpeech.QUEUE_ADD).expectServiceError(3);
        }
    }

    private static void hostSample(Result sample, Bundle output) throws InterruptedException {
        sample.success();
        Pcm format = sample.pcmFormat();
        output.putLong("bytes", format.bytes());
        output.putInt("sample_rate", format.sampleRate());
        output.putLong("first_non_silent_ms", sample.firstNonSilentMillis());
        output.putString("pcm_sha256", sample.pcmSha256());
        output.putString("ranges", sample.rangeOffsets());
    }

    private void hostStart() throws InterruptedException {
        require(hostCaller == null, "host storm caller still bound");
        hostCaller = new Client(getTargetContext(), ENGINE);
        hostCaller.configure(1f, Locale.US);
        hostCaller.capturable();
        hostOther = new Client(getTargetContext(), ENGINE);
        hostOther.configure(1f, Locale.US);
        hostOther.capturable();
        hostResult = hostCaller.speak(HOST_SAMPLE, TextToSpeech.QUEUE_ADD);
    }

    private void hostFlush(Bundle output) throws InterruptedException {
        require(hostCaller != null && hostOther != null && hostResult != null, "host storm callers not started");
        try (Client callerA = hostCaller; Client callerB = hostOther) {
            hostCaller = null;
            hostOther = null;
            Result independent = callerB.speak(INDEPENDENT_SAMPLE, TextToSpeech.QUEUE_ADD);
            Result replacement = callerA.speak(REPLACEMENT_SAMPLE, TextToSpeech.QUEUE_FLUSH);
            hostResult.await(10);
            independent.success();
            replacement.success();
            hostResult.checkStopped();
            output.putLong("stopped_at_ms", hostResult.terminalAt);
            output.putLong("independent_bytes", independent.bytes);
            output.putLong("replacement_bytes", replacement.bytes);
            output.putString("independent_pcm_sha256", independent.pcmSha256());
            output.putString("replacement_pcm_sha256", replacement.pcmSha256());
            output.putLong("replacement_at_ms", replacement.terminalAt);
        } finally {
            hostResult = null;
        }
    }

    private void hostLanguage(Bundle output) throws Exception {
        try (Client delegated = new Client(getTargetContext(), ENGINE)) {
            delegated.configure(1f, Locale.US);
            String english = SPEECH_CANARY + " Hello. ";
            var text = new SpannableString(english + "Bonjour.");
            text.setSpan(new LocaleSpan(Locale.FRANCE), english.length(), text.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
            hostSample(delegated.speak(text, TextToSpeech.QUEUE_ADD), output);
        }
    }

    private void hostHan(Bundle output) throws Exception {
        try (Client delegated = new Client(getTargetContext(), ENGINE)) {
            delegated.configure(1f, Locale.US);
            hostSample(delegated.speak(SPEECH_CANARY + " 中文", TextToSpeech.QUEUE_ADD), output);
            output.putString("system_locale", android.content.res.Resources.getSystem().getConfiguration()
                    .getLocales().get(0).toLanguageTag());
        }
    }

    private void hostCharacter(Bundle output) throws Exception {
        try (Client delegated = new Client(getTargetContext(), ENGINE)) {
            delegated.configure(1f, Locale.US);
            hostSample(delegated.speak(SPEECH_CANARY + ", ກ", TextToSpeech.QUEUE_ADD), output);
        }
    }

    private void hostPicker(Bundle output) throws Exception {
        try (Client delegated = new Client(getTargetContext(), ENGINE)) {
            delegated.configure(1f, Locale.US);
            hostSample(delegated.speak(SPEECH_CANARY + ", 日本語", TextToSpeech.QUEUE_ADD), output);
        }
    }

    private void latency(Bundle output) throws Exception {
        long[] directMs = new long[7];
        long[] delegatedMs = new long[7];
        var measured = new ArrayList<Result>();
        var comparisons = new ArrayList<String>();
        try (Client direct = new Client(getTargetContext(), ESPEAK);
             Client delegated = new Client(getTargetContext(), ENGINE)) {
            direct.configure(1f, Locale.US);
            delegated.configure(1f, Locale.US);
            for (int i = 0; i < directMs.length; i++) {
                Result first = i % 2 == 0 ? direct.speak(SAMPLE, TextToSpeech.QUEUE_ADD) : null;
                if (first != null) {
                    first.success();
                }
                Result wrapped = delegated.speak(SAMPLE, TextToSpeech.QUEUE_ADD);
                wrapped.success();
                if (first == null) {
                    first = direct.speak(SAMPLE, TextToSpeech.QUEUE_ADD);
                    first.success();
                }
                comparisons.add(comparePcm(first.pcmFormat(), wrapped.pcmFormat()));
                directMs[i] = first.timestampedStart() - first.submittedAt;
                delegatedMs[i] = wrapped.timestampedStart() - wrapped.submittedAt;
                measured.add(first);
                measured.add(wrapped);
            }
            SystemClock.sleep(150);
            for (Result result : measured) {
                result.checkSuccess();
            }
        }
        Arrays.sort(directMs);
        Arrays.sort(delegatedMs);
        int middle = directMs.length / 2;
        output.putLong("direct_ms", directMs[middle]);
        output.putLong("delegated_ms", delegatedMs[middle]);
        output.putString("pcm", String.join("; ", comparisons));
        require(delegatedMs[middle] <= directMs[middle] + 50, "speak start exceeds direct + 50 ms");
    }

    private void files(Bundle output) throws Exception {
        try (Client direct = new Client(getTargetContext(), ESPEAK);
             Client delegated = new Client(getTargetContext(), ENGINE)) {
            direct.configure(1f, Locale.US);
            delegated.configure(1f, Locale.US);
            output.putString("pcm", comparePcm(direct.file(SAMPLE, 15), delegated.file(SAMPLE, 15)));
        }
    }

    private void slow(Bundle output) throws Exception {
        try (Client delegated = new Client(getTargetContext(), ENGINE)) {
            delegated.configure(0.1f, Locale.US);
            output.putLong("bytes", delegated.file(LONG.substring(0, 4000), 300).bytes());
        }
    }

    private void markup(Bundle output) throws Exception {
        String sentence = ("Steady daylight crosses the quiet countryside before morning ".repeat(4)
                + "and slowly rises above the mountain beside a river. ");
        String text = "<speak><prosody rate=\"x-slow\">" + sentence.repeat(2) + "</prosody></speak>";
        try (Client direct = new Client(getTargetContext(), ESPEAK);
             Client delegated = new Client(getTargetContext(), ENGINE)) {
            direct.configure(1f, Locale.US);
            delegated.configure(1f, Locale.US);
            Pcm expected = direct.file(text, 25);
            Pcm actual = delegated.file(text, 25);
            output.putString("pcm", comparePcm(expected, actual));
        }
    }

    private void markupLimit() throws Exception {
        try (Client delegated = new Client(getTargetContext(), ENGINE)) {
            delegated.configure(1f, Locale.US);
            delegated.fileError("<speak>" + LONG.substring(0, 3000) + "</speak>", 25);
        }
    }

    private void sample(Bundle output) throws Exception {
        try (Client delegated = new Client(getTargetContext(), ENGINE)) {
            require(ENGINE.equals(delegated.tts.getDefaultEngine()), "speech engine is not selected");
            delegated.configure(1f, Locale.US);
            FileSample wrapped = delegated.sample();
            try (Client direct = new Client(getTargetContext(), ESPEAK)) {
                direct.configure(1f, Locale.US);
                FileSample plain = direct.sample();
                output.putString("direct", plain.summary());
                output.putString("delegated", wrapped.summary());
                output.putInt("first_differing_offset", Arrays.mismatch(plain.pcm(), wrapped.pcm()));
                output.putString("pcm", comparePcm(plain.format(), wrapped.format()));
            }
            output.putLong("bytes", wrapped.pcm().length);
        }
    }

    private void sampleControls(Bundle output) throws Exception {
        try (Client direct = new Client(getTargetContext(), ESPEAK)) {
            direct.configure(1f, Locale.US);
            FileSample directFirst = direct.sample();
            FileSample directSecond = direct.sample();
            output.putString("direct_first", directFirst.summary());
            output.putString("direct_second", directSecond.summary());
            output.putInt("direct_repeat_offset", Arrays.mismatch(directFirst.pcm(), directSecond.pcm()));
            output.putString("pcm", comparePcm(directFirst.format(), directSecond.format()));
        }
    }

    private static String comparePcm(Pcm direct, Pcm other) {
        long delta = other.bytes() - direct.bytes();
        String counts = "first=" + direct.bytes() + " bytes second=" + other.bytes() + " bytes delta="
                + delta + " bytes";
        require(direct.sampleRate() == other.sampleRate() && direct.encoding() == other.encoding()
                && direct.channels() == other.channels(), "PCM formats differ: " + counts);
        require(Math.abs(delta) * 1000 <= PCM_TOLERANCE_MS * direct.bytesPerSecond(),
                "PCM duration difference exceeds " + PCM_TOLERANCE_MS + " ms: " + counts);
        return counts;
    }

    private void busy(Bundle output) throws Exception {
        try (Client busy = new Client(getTargetContext(), ESPEAK);
             Client delegated = new Client(getTargetContext(), ENGINE)) {
            require(ENGINE.equals(delegated.tts.getDefaultEngine()), "speech engine is not selected");
            busy.configure(0.1f, Locale.FRANCE);
            delegated.configure(1f, Locale.US);
            // Several seconds of back-pressured playback without exhausting the next chunk's deadline.
            Result blocker = busy.speak(LONG.substring(0, 40), TextToSpeech.QUEUE_ADD);
            blocker.awaitStart();
            Result pending = delegated.speak(SAMPLE, TextToSpeech.QUEUE_ADD);
            blocker.success();
            pending.success();
            output.putLong("bytes", pending.bytes);
        }
    }

    private void losing(Bundle output) throws Exception {
        require(lossClient == null, "a lost utterance is still being observed");
        try (Client busy = new Client(getTargetContext(), ESPEAK)) {
            lossClient = new Client(getTargetContext(), ENGINE);
            busy.configure(0.1f, Locale.FRANCE);
            lossClient.configure(1f, Locale.US);
            // Continuous playback keeps the single eSpeak synthesis thread occupied.
            Result blocker = busy.speak(LONG.substring(0, 500), TextToSpeech.QUEUE_ADD);
            blocker.awaitStart();
            lost = lossClient.speak(QUEUED, TextToSpeech.QUEUE_ADD);
            lost.await(30);
            lost.assertServiceError();
            output.putLong("error_at_ms", lost.terminalAt);
            output.putLong("submitted_ms", lost.submittedAt);
            output.putInt("utf16_units", QUEUED.length());
        }
    }

    private void pipelineStart(Bundle output) throws Exception {
        require(lossClient == null && blocker == null, "a lost utterance is still being observed");
        blocker = new Client(getTargetContext(), ESPEAK);
        lossClient = new Client(getTargetContext(), ENGINE);
        blocker.configure(1f, Locale.US);
        lossClient.configure(1f, Locale.US);
        firstChunkMillis = blocker.file(FIRST_CHUNK, 15).millis();
        Result shortBlocker = blocker.speak(SAMPLE, TextToSpeech.QUEUE_ADD);
        shortBlocker.awaitStart();
        lost = lossClient.speak(FIRST_CHUNK + LAST_CHUNK, TextToSpeech.QUEUE_ADD);
        output.putInt("utf16_units", LAST_CHUNK.length());
        output.putLong("first_chunk_ms", firstChunkMillis);
    }

    private void pipelineEnd(Bundle output) throws Exception {
        require(lost != null && blocker != null, "no pipelined request pending");
        try (Client busy = blocker) {
            blocker = null;
            busy.configure(0.1f, Locale.US);
            busy.speak(LONG.substring(0, 500), TextToSpeech.QUEUE_ADD);
            lost.await(30);
            lost.assertServiceError();
            output.putLong("started_ms", lost.timestampedStart());
            output.putLong("error_at_ms", lost.terminalAt);
        }
    }

    private void unusable(Bundle output) throws Exception {
        try (Client client = new Client(getTargetContext(), ENGINE)) {
            require(ENGINE.equals(client.tts.getDefaultEngine()), "unexpected fallback on init");
            for (int iteration = 0; iteration < 3; iteration++) {
                Result result = client.speak(SAMPLE, TextToSpeech.QUEUE_ADD);
                result.expectServiceError(3);
                require(result.terminalAt - result.submittedAt <= 2000, "unusable request took over 2 seconds");
            }
        }
        output.putInt("errors", 3);
    }

    private void flush() throws Exception {
        try (Client first = new Client(getTargetContext(), ENGINE);
             Client second = new Client(getTargetContext(), ENGINE)) {
            first.configure(1f, Locale.US);
            second.configure(1f, Locale.US);
            Result playback = second.speak(LONG.substring(0, 200), TextToSpeech.QUEUE_ADD);
            playback.awaitStart();
            Result removed = first.speak(SAMPLE, TextToSpeech.QUEUE_ADD);
            Result replacement = first.speak(SAMPLE, TextToSpeech.QUEUE_FLUSH);
            removed.await(15);
            require(removed.stops == 1 && removed.errors == 0 && removed.dones == 0,
                    "flush did not stop the first caller's previous utterance exactly once");
            playback.success();
            replacement.success();
        }
    }

    private void voices(Bundle output) throws Exception {
        try (Client direct = new Client(getTargetContext(), ESPEAK);
             Client delegated = new Client(getTargetContext(), ENGINE)) {
            Set<String> want = localeTags(direct.tts, false);
            Set<String> got = localeTags(delegated.tts, true);
            require(!want.isEmpty() && want.equals(got),
                    "locale mismatch: direct-only " + difference(want, got) + ", delegated-only "
                            + difference(got, want));
            Set<Locale> requests = new LinkedHashSet<>();
            for (Voice voice : direct.tts.getVoices()) {
                requests.add(Locale.forLanguageTag(voice.getLocale().getLanguage()));
            }
            for (String tag : new String[] {"en-AU", "en-CA", "en-IN", "fr-CA", "pt-AO"}) {
                requests.add(Locale.forLanguageTag(tag));
            }
            voiceRequests = List.copyOf(requests);
            output.putInt("voices", got.size());
            output.putInt("selections", voiceRequests.size());
        }
    }

    private void voiceSelections(int start, int count, Bundle output) throws Exception {
        require(start >= 0 && count > 0 && start <= voiceRequests.size() - count,
                "invalid voice selection range");
        try (Client direct = new Client(getTargetContext(), ESPEAK);
             Client delegated = new Client(getTargetContext(), ENGINE)) {
            for (Locale locale : voiceRequests.subList(start, start + count)) {
                direct.configure(1f, locale);
                delegated.configure(1f, locale);
                require(direct.tts.getVoice().getLocale().equals(delegated.tts.getVoice().getLocale()),
                        "different default voice locale for " + locale.toLanguageTag());
            }
            output.putInt("selections", count);
        }
    }

    private static Set<String> difference(Set<String> left, Set<String> right) {
        Set<String> missing = new TreeSet<>(left);
        missing.removeAll(right);
        return missing;
    }

    private static Set<String> localeTags(TextToSpeech client, boolean wrapper) {
        Set<String> locales = new TreeSet<>();
        Set<Voice> voices = client.getVoices();
        require(voices != null, "engine provided no voice list");
        for (Voice voice : voices) {
            String tag = voice.getLocale().toLanguageTag();
            require(wrapper ? voice.getName().equals(tag + "-x-espeak") : !voice.getName().endsWith("-x-espeak"),
                    "voice list belongs to the wrong engine");
            locales.add(tag);
        }
        return locales;
    }

    private static final class Result {
        private final CountDownLatch started = new CountDownLatch(1);
        private final CountDownLatch terminal = new CountDownLatch(1);
        private final MessageDigest pcm = sha256();
        private final ArrayList<Integer> rangeOffsets = new ArrayList<>();
        private final List<String> callbackSequence;
        private final ByteArrayOutputStream recordedPcm;
        private final long submittedAt = SystemClock.uptimeMillis();
        private long startedAt;
        private long terminalAt;
        private long firstNonSilentAt = -1;
        private long bytes;
        private int sampleRate;
        private int channels;
        private int encoding;
        private int begins;
        private int starts;
        private int errors;
        private int dones;
        private int stops;
        private int errorCode;
        private int lateEvents;

        Result(boolean recordPcm) {
            callbackSequence = recordPcm ? new ArrayList<>() : null;
            recordedPcm = recordPcm ? new ByteArrayOutputStream() : null;
        }

        private void record(String event) {
            if (callbackSequence != null) {
                callbackSequence.add(event);
            }
        }

        synchronized void start() {
            record("start");
            countLateEvent();
            if (++starts == 1) {
                startedAt = SystemClock.uptimeMillis();
            }
            started.countDown();
        }

        synchronized void begin(int rate, int format, int channelCount) {
            record("begin=" + rate + "/" + format + "/" + channelCount);
            countLateEvent();
            ++begins;
            sampleRate = rate;
            channels = channelCount;
            encoding = format;
        }

        synchronized void audio(byte[] data) {
            if (recordedPcm != null) {
                record("pcm=" + data.length);
                if (recordedPcm.size() + data.length < FOUR_MIB) {
                    recordedPcm.writeBytes(data);
                }
            }
            countLateEvent();
            if (firstNonSilentAt < 0) {
                for (byte value : data) {
                    if (value != 0) {
                        firstNonSilentAt = SystemClock.uptimeMillis();
                        break;
                    }
                }
            }
            bytes += data.length;
            pcm.update(data);
        }

        synchronized void range(int start) {
            countLateEvent();
            if (rangeOffsets.size() < 32) {
                rangeOffsets.add(start);
            }
        }

        synchronized String rangeOffsets() {
            return rangeOffsets.toString();
        }

        private void countLateEvent() {
            if (terminal.getCount() == 0) {
                ++lateEvents;
            }
        }

        synchronized void done() {
            record("done");
            ++dones;
            ended();
        }

        synchronized void error(int code) {
            record("error=" + code);
            ++errors;
            errorCode = code;
            ended();
        }

        synchronized void stopped() {
            record("stop");
            ++stops;
            ended();
        }

        void ended() {
            terminalAt = SystemClock.uptimeMillis();
            terminal.countDown();
        }

        void await(long seconds) throws InterruptedException {
            require(terminal.await(seconds, TimeUnit.SECONDS), "utterance did not report a terminal event");
        }

        void awaitStart() throws InterruptedException {
            require(started.await(10, TimeUnit.SECONDS), "utterance did not start");
        }

        void success() throws InterruptedException {
            await(20);
            checkSuccess();
        }

        synchronized void checkSuccess() {
            timestampedStart();
            require(dones == 1 && errors == 0 && stops == 0 && begins == 1 && bytes > 0 && lateEvents == 0,
                    "utterance was not synthesized exactly once");
        }

        synchronized void checkStopped() {
            require(stops == 1 && errors == 0 && dones == 0 && lateEvents == 0, "wrong stopped callback sequence");
        }

        synchronized long timestampedStart() {
            require(starts == 1 && startedAt >= submittedAt && startedAt <= terminalAt,
                    "utterance lacked exactly one timestamped start");
            return startedAt;
        }

        synchronized long firstNonSilentMillis() {
            require(firstNonSilentAt >= submittedAt && firstNonSilentAt <= terminalAt,
                    "utterance did not report non-silent PCM before its terminal");
            return firstNonSilentAt - submittedAt;
        }

        synchronized String pcmSha256() {
            return String.format(Locale.ROOT, "%064x", new BigInteger(1, pcm.digest()));
        }

        void expectServiceError(int seconds) throws InterruptedException {
            await(seconds);
            SystemClock.sleep(150); // Give any duplicate terminal or stale PCM callback time to arrive.
            assertServiceError();
        }

        synchronized void assertServiceError() {
            require(errors == 1 && dones == 0 && stops == 0 && lateEvents == 0
                    && errorCode == TextToSpeech.ERROR_SERVICE, "wrong service error sequence");
        }

        synchronized Pcm pcmFormat() {
            require(bytes > 0 && sampleRate > 0 && encoding == AudioFormat.ENCODING_PCM_16BIT && channels == 1,
                    "unexpected PCM format");
            return new Pcm(bytes, sampleRate, encoding, channels);
        }

        synchronized Pcm compareFile(FileDescriptor fd) throws Exception {
            checkSuccess();
            Pcm format = pcmFormat();
            byte[] header = new byte[44]; // Android's FileSynthesisCallback writes a canonical PCM WAV.
            require(Os.pread(fd, header, 0, header.length, 0) == header.length, "missing WAV header");
            require(header[0] == 'R' && header[1] == 'I' && header[2] == 'F' && header[3] == 'F'
                    && header[36] == 'd' && header[37] == 'a' && header[38] == 't' && header[39] == 'a',
                    "unexpected WAV chunks");
            ByteBuffer wave = ByteBuffer.wrap(header).order(ByteOrder.LITTLE_ENDIAN);
            require(wave.getShort(20) == 1 && wave.getShort(22) == channels
                    && wave.getInt(24) == sampleRate && wave.getShort(34) == 16,
                    "WAV format differs from callback format");
            require(bytes == Os.fstat(fd).st_size - header.length, "WAV length differs from callback bytes");
            MessageDigest file = sha256();
            byte[] block = new byte[8192];
            long offset = header.length;
            while (offset < bytes + header.length) {
                int count = Os.pread(fd, block, 0, block.length, offset);
                require(count > 0, "premature end of WAV");
                file.update(block, 0, count);
                offset += count;
            }
            byte[] digest = file.digest();
            require(MessageDigest.isEqual(pcm.digest(), digest), "WAV PCM differs from callback PCM");
            return format;
        }

        synchronized byte[] pcm() {
            require(recordedPcm != null && recordedPcm.size() == bytes, "incomplete PCM capture");
            return recordedPcm.toByteArray();
        }

        synchronized FileSample fileSample(Pcm checked) {
            require(bytes == checked.bytes(), "incomplete PCM diagnostic");
            return new FileSample(pcm(), checked,
                    String.join(",", callbackSequence));
        }
    }

    private record Pcm(long bytes, int sampleRate, int encoding, int channels) {
        long bytesPerSecond() {
            return sampleRate * 2L * channels;
        }

        long millis() {
            return bytes * 1000 / bytesPerSecond();
        }
    }

    private record FileSample(byte[] pcm, Pcm format, String callbacks) {
        String summary() {
            return pcm.length + " bytes " + format.sampleRate() + " Hz " + format.millis()
                    + " ms [" + callbacks + "]";
        }
    }

    private static final class Client implements AutoCloseable {
        private final TextToSpeech tts;
        private final Map<String, Result> results = new HashMap<>();
        private int sequence;

        Client(Context context, String engine) throws InterruptedException {
            CountDownLatch initialized = new CountDownLatch(1);
            AtomicInteger status = new AtomicInteger();
            tts = new TextToSpeech(context, result -> {
                status.set(result);
                initialized.countDown();
            }, engine);
            try {
                require(initialized.await(10, TimeUnit.SECONDS) && status.get() == TextToSpeech.SUCCESS,
                        "engine did not initialize");
                if (engine != null) {
                    Voice voice = tts.getVoice();
                    require(voice != null && wrapperVoice(voice) == ENGINE.equals(engine),
                            "named client did not bind to the requested engine");
                }
                tts.setOnUtteranceProgressListener(new UtteranceProgressListener() {
                    @Override public void onStart(String id) { result(id).start(); }
                    @Override public void onDone(String id) { result(id).done(); }
                    @SuppressWarnings("deprecation")
                    @Override public void onError(String id) { result(id).error(TextToSpeech.ERROR); }
                    @Override public void onError(String id, int code) { result(id).error(code); }
                    @Override public void onStop(String id, boolean started) { result(id).stopped(); }
                    @Override public void onBeginSynthesis(String id, int rate, int encoding, int channels) {
                        result(id).begin(rate, encoding, channels);
                    }
                    @Override public void onAudioAvailable(String id, byte[] data) { result(id).audio(data); }
                    @Override public void onRangeStart(String id, int start, int end, int frame) { result(id).range(start); }
                });
            } catch (InterruptedException | AssertionError failure) {
                close();
                throw failure;
            }
        }

        void configure(float rate, Locale locale) {
            require(tts.setSpeechRate(rate) == TextToSpeech.SUCCESS && tts.setLanguage(locale) >= 0,
                    "voice configuration failed");
            require(tts.getVoice() != null && tts.getVoice().getLocale().getLanguage().equals(locale.getLanguage()),
                    "unexpected voice language");
        }

        void capturable() {
            require(tts.setAudioAttributes(new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA)
                    .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH).build()) == TextToSpeech.SUCCESS,
                    "could not select capturable playback usage");
        }

        synchronized Result result(String id) {
            Result result = results.get(id);
            require(result != null, "callback had an unexpected utterance ID");
            return result;
        }

        synchronized String addResult(boolean recordPcm) {
            String id = Integer.toString(++sequence);
            results.put(id, new Result(recordPcm));
            return id;
        }

        Result speak(CharSequence text, int queue) {
            return speak(text, queue, false);
        }

        Result speak(CharSequence text, int queue, boolean recordPcm) {
            String id = addResult(recordPcm);
            require(tts.speak(text, queue, new Bundle(), id) == TextToSpeech.SUCCESS, "speak enqueue failed");
            return result(id);
        }

        Pcm file(String text, int seconds) throws Exception {
            return file(text, seconds, false, null);
        }

        void fileError(String text, int seconds) throws Exception {
            file(text, seconds, true, null);
        }

        FileSample sample() throws Exception {
            var sample = new ArrayList<FileSample>(1);
            file(SAMPLE, 15, false, sample);
            return sample.get(0);
        }

        private Pcm file(String text, int seconds, boolean expectError, List<FileSample> sample) throws Exception {
            String id = addResult(sample != null);
            FileDescriptor memfd = Os.memfd_create("speech-probe", 1); // MFD_CLOEXEC
            try {
                try (ParcelFileDescriptor owned = ParcelFileDescriptor.dup(memfd)) {
                    require(tts.synthesizeToFile(text, new Bundle(), owned, id) == TextToSpeech.SUCCESS,
                            "file synthesis enqueue failed");
                }
                Result result = result(id);
                if (expectError) {
                    result.expectServiceError(seconds);
                    return null;
                }
                result.await(seconds);
                SystemClock.sleep(150); // Give duplicate terminal or stale PCM callbacks time to arrive.
                require(result.bytes < FOUR_MIB || text.length() == 4000, "short file exceeded 4 MiB");
                Pcm checked = result.compareFile(memfd);
                if (sample != null) {
                    sample.add(result.fileSample(checked));
                }
                return checked;
            } finally {
                Os.close(memfd);
            }
        }

        @Override public void close() {
            tts.stop();
            tts.shutdown();
        }
    }
}
