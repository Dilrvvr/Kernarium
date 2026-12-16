// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.speech;

import android.content.Context;
import android.content.Intent;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.Process;
import android.os.SystemProperties;
import android.system.Os;
import android.speech.tts.SynthesisCallback;
import android.speech.tts.SynthesisRequest;
import android.speech.tts.TextToSpeech;
import android.speech.tts.TextToSpeechService;
import android.view.accessibility.AccessibilityManager;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.nio.ByteBuffer;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.BlockingQueue;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.FutureTask;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;

final class SpeechServiceTest {
    private SpeechServiceTest() {}

    private static void check(boolean condition, String message) {
        if (!condition) {
            throw new AssertionError(message);
        }
    }

    private static <T> T take(BlockingQueue<T> queue, String message) throws InterruptedException {
        T entry = queue.poll(1, TimeUnit.SECONDS);
        check(entry != null, message);
        return entry;
    }

    private static FutureTask<Void> start(SpeechService service, SynthesisRequest request,
            SynthesisCallback callback) {
        var result = new FutureTask<Void>(() -> {
            service.onSynthesizeText(request, callback);
            if (callback.hasStarted() && !callback.hasFinished()) {
                callback.done();
            }
            return null;
        });
        var thread = new Thread(result, "speech framework synthesis");
        thread.setDaemon(true);
        thread.start();
        return result;
    }

    // The pinned callbacks have different done() paths when an error has been recorded.
    private static final class Callback implements TextToSpeechService.FrameworkCallback {
        final boolean file;
        final CountDownLatch wroteAudio = new CountDownLatch(1);
        final CountDownLatch finishReached = new CountDownLatch(1);
        final CountDownLatch allowFinish;
        int status = TextToSpeech.SUCCESS;
        int errors;
        int successes;
        int stops;
        boolean started;
        boolean done;

        Callback(boolean file) { this(file, false); }

        Callback(boolean file, boolean holdFinish) {
            this.file = file;
            allowFinish = new CountDownLatch(holdFinish ? 1 : 0);
        }

        @Override public synchronized int start(int rate, int encoding, int channels) {
            check(rate == 22050 && encoding == 2 && channels == 1, "unexpected format");
            if (status != TextToSpeech.SUCCESS) {
                return TextToSpeech.ERROR;
            }
            started = true;
            return TextToSpeech.SUCCESS;
        }

        @Override public synchronized int audioAvailable(byte[] pcm, int offset, int length) {
            if (!started || status != TextToSpeech.SUCCESS) {
                return TextToSpeech.ERROR;
            }
            wroteAudio.countDown();
            return TextToSpeech.SUCCESS;
        }

        @Override public int getMaxBufferSize() { return 8192; }
        @Override public synchronized boolean hasStarted() { return started; }
        @Override public synchronized boolean hasFinished() { return done; }

        @Override public synchronized boolean isStopped() { return status == TextToSpeech.STOPPED; }

        synchronized void frameworkStop() {
            if (!done && !isStopped()) {
                status = TextToSpeech.STOPPED;
                ++stops;
            }
        }

        @Override public int finishSynthesis(int result) {
            finishReached.countDown();
            try {
                check(allowFinish.await(2, TimeUnit.SECONDS), "terminal test barrier stuck");
            } catch (InterruptedException interrupted) {
                Thread.currentThread().interrupt();
                throw new AssertionError(interrupted);
            }
            synchronized (this) {
                if (isStopped()) {
                    return TextToSpeech.STOPPED;
                }
                if (result != TextToSpeech.SUCCESS) {
                    error(result);
                }
                int dispatch = done();
                done = true;
                return dispatch;
            }
        }

        @Override public synchronized void error(int code) {
            if (!done && !isStopped()) {
                status = code;
            }
        }

        @Override public synchronized int done() {
            if (done || status == TextToSpeech.STOPPED) {
                return TextToSpeech.ERROR;
            }
            if (status != TextToSpeech.SUCCESS) {
                ++errors;
                done = !file;
                // Playback returns SUCCESS once it dispatches to the started queue item.
                return !file && started ? TextToSpeech.SUCCESS : TextToSpeech.ERROR;
            }
            ++successes;
            done = true;
            return TextToSpeech.SUCCESS;
        }
    }

    private static void await(FutureTask<Void> task) throws Exception {
        try {
            task.get(1500, TimeUnit.MILLISECONDS);
        } catch (TimeoutException timeout) {
            throw new AssertionError("framework request did not return", timeout);
        }
    }

    private static void complete(TextToSpeech client, String id) {
        client.progress.onBeginSynthesis(id, 22050, 2, 1);
        client.progress.onAudioAvailable(id, new byte[4]);
        client.progress.onDone(id);
    }

    private static long counter(SpeechService service, String field) {
        var dump = new StringWriter();
        service.dump(null, new PrintWriter(dump), new String[0]);
        String prefix = field + "=";
        for (String value : dump.toString().split("\\s+")) {
            if (value.startsWith(prefix)) {
                return Long.parseLong(value.substring(prefix.length()));
            }
        }
        throw new AssertionError("missing service counter " + field);
    }

    private static void hostStartup() throws Exception {
        var accessibility = new AccessibilityManager();
        accessibility.enabled = true;
        Context.service = accessibility;
        SystemProperties.speech = 1;
        var service = new SpeechService();
        var sampled = SpeechService.class.getDeclaredField("touchExploring");
        sampled.setAccessible(true);
        var started = new CountDownLatch(1);
        HandlerThread.prepare = true;
        HandlerThread.onStart = () -> {
            try {
                check(accessibility.sampled && accessibility.listener != null && sampled.getBoolean(service),
                        "touch exploration was not registered and true before the reader started");
                started.countDown();
            } catch (IllegalAccessException denied) {
                throw new AssertionError(denied);
            }
        };
        try {
            service.onCreate();
            var inner = take(TextToSpeech.constructed, "host startup fixture did not connect to eSpeak");
            check(started.getCount() == 0, "the enabled speech profile started no reader");
            accessibility.listener.onTouchExplorationStateChanged(false);
            check(!sampled.getBoolean(service), "service ignored the touch exploration change");
            legacyLocaleSelection(service, inner);
            proveHostAdapter(service);
        } finally {
            service.onDestroy();
            for (int turn = 0; turn < 4 && !Handler.posts.isEmpty(); turn++) {
                Handler.posts.remove().run();
            }
            HandlerThread.prepare = false;
            HandlerThread.onStart = () -> {};
            Context.service = null;
            SystemProperties.speech = 0;
        }

        for (boolean secondary : new boolean[] {false, true}) {
            Process.user = secondary ? 10 : 0;
            SystemProperties.speech = secondary ? 1 : 0;
            var localOnly = new SpeechService();
            var unexpectedReader = new CountDownLatch(1);
            HandlerThread.onStart = unexpectedReader::countDown;
            try {
                localOnly.onCreate();
                var inner = take(TextToSpeech.constructed, "local-only startup did not connect to eSpeak");
                check(unexpectedReader.getCount() == 1, "an absent profile or secondary user started a host reader");
                legacyLocaleSelection(localOnly, inner);
            } finally {
                localOnly.onDestroy();
                HandlerThread.onStart = () -> {};
                Process.user = 0;
                SystemProperties.speech = 0;
            }
        }
    }

    private static void feedHost(SpeechWire.Kind kind, SpeechWire.Body body) {
        Os.speechInput = SpeechWire.encode(new SpeechWire.Frame(new SpeechWire.Header(kind, 1, 0, 0), body));
        Looper.myQueue().input();
    }

    private static void proveHostAdapter(SpeechService service) throws Exception {
        feedHost(SpeechWire.Kind.HELLO_H, new SpeechWire.HelloHost(1, 0, SpeechWire.SAMPLE_RATE, 1, 1, 0));
        feedHost(SpeechWire.Kind.VOICES, new SpeechWire.Tags(List.of("en-AU", "en-GB")));
        check(service.onGetVoices().stream().anyMatch(voice -> voice.getName().equals("en-GB-x-host"))
                && service.onGetDefaultVoiceNameFor("eng", "GBR", "oxendict").equals("en-GB-x-host"),
                "the paired adapter did not announce or select the listed host voice");
        service.onLoadLanguage("eng", "GBR", "oxendict");
        take(Handler.posts, "language load did not wake the host writer").run();
        var input = new SpeechWire.FrameInput();
        input.accept(ByteBuffer.wrap(Os.speechOutput), frame -> {
            var header = SpeechWire.readHeader(frame, false);
            check(header.kind() == SpeechWire.Kind.PREWARM
                    && SpeechWire.decodeBody(header, frame).body().equals(new SpeechWire.Tags(List.of("en-GB"))),
                    "language load did not send the reduced tag through the host writer");
        });
        var offered = SpeechVoiceDataTest.voices();
        check(offered.contains("eng-AUS") && offered.contains("eng-GBR"),
                "the voice data check does not list the voices the host offers: " + offered);
        check(SpeechVoiceDataTest.sample("eng", "AUS", "").status() == TextToSpeech.LANG_COUNTRY_VAR_AVAILABLE,
                "the sample text request does not answer for the host's voice");
        System.out.println("PASS speech adapter HELLO and VOICES through the local descriptor, then listed language PREWARM");
    }

    private static void legacyLocaleSelection(SpeechService service, TextToSpeech inner) throws Exception {
        inner.initialize(TextToSpeech.SUCCESS);
        var request = new SynthesisRequest("a 中文", 100);
        request.language = "fra";
        request.country = "USA";
        var output = new Callback(false);
        var task = start(service, request, output);
        var spoken = take(inner.submissions, "legacy French request did not reach eSpeak");
        complete(inner, spoken.id());
        await(task);
        check(Locale.FRANCE.equals(take(inner.languages, "legacy French locale was not loaded")),
                "unpaired request did not use stage 2a's French default");
        check(spoken.text().toString().equals("a 中文") && inner.submissions.isEmpty()
                && output.successes == 1, "unpaired adapter changed or split the original text");
    }

    static void run() throws Exception {
        hostStartup();
        var service = new SpeechService();
        service.onCreate();
        TextToSpeech client = take(TextToSpeech.constructed, "inner connection did not start");
        try {
            client.initialize(TextToSpeech.SUCCESS);
            for (boolean file : new boolean[] {false, true}) {
                var callback = new Callback(file);
                var task = start(service, new SynthesisRequest("test", 5), callback);
                var submitted = take(client.submissions, "service failed to submit");
                check(submitted.params().getInt(TextToSpeech.Engine.KEY_PARAM_RATE) == 5, "adapter changed rate");
                complete(client, submitted.id());
                await(task);
                check(callback.successes == 1 && callback.errors == 0, "service did not finish synthesis once");
            }
            check(client.languages.size() == 1 && Locale.US.equals(client.languages.remove()), "language not cached");
        } finally {
            service.onDestroy();
        }
        take(client.shutdowns, "service did not shut down the ready client");

        service = new SpeechService();
        service.onCreate();
        TextToSpeech connecting = take(TextToSpeech.constructed, "late-init connection did not start");
        service.onDestroy();
        take(connecting.shutdowns, "service did not abandon connecting client");
        connecting.initialize(TextToSpeech.SUCCESS);
        take(Handler.posts, "late init did not schedule cleanup").run();
        take(connecting.shutdowns, "late connection was not shut down");
        for (boolean file : new boolean[] {false, true}) {
            stopBarriers(file);
        }
        adapterInputs();
        System.out.println("PASS speech service adapter: file and playback stop races, caller rate and late initialization");
    }

    private static void adapterInputs() throws Exception {
        var service = new SpeechService();
        service.onCreate();
        try {
            var initial = take(TextToSpeech.constructed, "package fixture did not connect");
            initial.initialize(TextToSpeech.SUCCESS);
            service.getPackageManager().engineAvailable = false;
            service.dispatchBroadcast(new Intent(Intent.ACTION_PACKAGE_REMOVED).replacing());
            check(counter(service, "ready") == 1, "replacement removal interrupted a ready client");
            service.getPackageManager().engineAvailable = true;
            service.dispatchBroadcast(new Intent(Intent.ACTION_PACKAGE_REPLACED).replacing());
            var replacement = take(TextToSpeech.constructed, "replacement broadcast did not connect");
            take(initial.shutdowns, "replacement broadcast kept the old client");
            replacement.initialize(TextToSpeech.SUCCESS);

            var output = new Callback(false);
            int caller = Process.myUid();
            var task = start(service, new SynthesisRequest("pitch", 100, 0, caller + 1), output);
            var submission = take(replacement.submissions, "pitch fixture did not submit");
            check(submission.params().getInt(TextToSpeech.Engine.KEY_PARAM_PITCH) == 1, "zero pitch was not clamped");
            complete(replacement, submission.id());
            await(task);
            check(output.successes == 1 && counter(service, "nested") == 0, "external caller did not finish");

            var nested = new Callback(false);
            await(start(service, new SynthesisRequest("nested", 100, 100, caller), nested));
            check(replacement.submissions.isEmpty() && nested.errors == 1 && counter(service, "nested") == 1,
                    "same-UID caller was not rejected as nested");
        } finally {
            service.onDestroy();
        }
        System.out.println("PASS speech adapter inputs: replacement broadcast, pitch floor and nested caller");
    }

    private static void stopBarriers(boolean file) throws Exception {
        var service = new SpeechService();
        service.onCreate();
        var client = take(TextToSpeech.constructed, "inner connection did not start");
        client.initialize(TextToSpeech.SUCCESS);
        try {
            for (String text : List.of("stopped before entry", "<speak>stopped before entry</speak>")) {
                var first = new SynthesisRequest(text, 100);
                var stopped = new Callback(file);
                stopped.frameworkStop();
                service.onStop(first);
                await(start(service, first, stopped));
                check(client.submissions.isEmpty() && stopped.stops == 1 && stopped.errors == 0 && stopped.successes == 0,
                        "stop after callback publication was lost");
            }

            var prior = new SynthesisRequest("caller A", 100);
            var priorOutput = new Callback(file);
            var priorTask = start(service, prior, priorOutput);
            var submitted = take(client.submissions, "caller A did not submit");
            priorOutput.frameworkStop();
            complete(client, submitted.id());
            await(priorTask);
            check(priorOutput.stops == 1 && priorOutput.successes == 0 && priorOutput.errors == 0,
                    "caller A received another terminal after its stop");

            var next = new SynthesisRequest("caller B", 100);
            var nextOutput = new Callback(file);
            var nextTask = start(service, next, nextOutput);
            submitted = take(client.submissions, "caller B did not submit");
            service.onStop(prior);
            complete(client, submitted.id());
            await(nextTask);
            check(nextOutput.successes == 1 && nextOutput.stops == 0 && nextOutput.errors == 0,
                    "caller A stopped caller B");
            check(counter(service, "completed") == 1 && counter(service, "failed") == 0,
                    "successful terminal was not counted as completed");

            var blocked = new SynthesisRequest("terminal boundary", 100);
            var blockedOutput = new Callback(file, true);
            var blockedTask = start(service, blocked, blockedOutput);
            submitted = take(client.submissions, "terminal boundary fixture did not submit");
            client.progress.onError(submitted.id(), TextToSpeech.ERROR_SERVICE);
            check(blockedOutput.finishReached.await(1, TimeUnit.SECONDS), "engine did not reach terminal boundary");
            blockedOutput.frameworkStop();
            service.onStop(blocked);
            blockedOutput.allowFinish.countDown();
            await(blockedTask);
            check(blockedOutput.errors == 0 && blockedOutput.successes == 0 && blockedOutput.stops == 1,
                    "error overwrote the framework stop");
            check(counter(service, "completed") == 1 && counter(service, "failed") == 0
                    && counter(service, "cancelled") == 4, "framework stop was not counted as cancelled");

            var failed = new SynthesisRequest("inner error after format", 100);
            var failedOutput = new Callback(file);
            var failedTask = start(service, failed, failedOutput);
            var replacement = take(TextToSpeech.constructed, "suspect client did not rebuild");
            replacement.initialize(TextToSpeech.SUCCESS);
            submitted = take(replacement.submissions, "inner error fixture did not submit");
            replacement.progress.onBeginSynthesis(submitted.id(), 22050, 2, 1);
            replacement.progress.onAudioAvailable(submitted.id(), new byte[4]);
            check(failedOutput.wroteAudio.await(1, TimeUnit.SECONDS), "inner error fixture did not deliver audio");
            replacement.progress.onError(submitted.id(), TextToSpeech.ERROR_SERVICE);
            await(failedTask);
            failedOutput.frameworkStop();
            check(failedOutput.errors == 1 && failedOutput.status == TextToSpeech.ERROR_SERVICE
                    && failedOutput.successes == 0 && failedOutput.stops == 0,
                    "started failure did not have exactly one terminal");
            check(counter(service, "completed") == 1 && counter(service, "failed") == 1,
                    "started failure was not counted as failed");
            System.out.println("PASS started " + (file ? "file" : "playback") + " failure: one client error, failed +1");
        } finally {
            service.onDestroy();
        }
    }
}
