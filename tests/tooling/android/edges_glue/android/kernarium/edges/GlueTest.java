// SPDX-License-Identifier: GPL-2.0-or-later
package android.kernarium.edges;

import android.app.job.JobParameters;
import android.app.job.JobScheduler;
import android.content.Context;
import android.content.Intent;
import android.content.om.OverlayInfo;
import android.content.om.OverlayManager;
import android.hardware.display.DisplayManager;
import android.os.SystemClock;
import android.os.SystemProperties;
import android.os.UserHandle;
import android.provider.Settings;
import android.view.Display;
import android.view.DisplayInfo;
import android.view.RoundedCorners;
import android.content.res.Resources;

import java.util.Arrays;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * The job and boot callbacks of the glue, run against stand-ins that record what they are asked: that the user guard
 * is at the callbacks themselves (review R11), that the successor watch is scheduled before the running job is released
 * and that a refusal is handled (R5), and that the boot receiver arms before it advertises readiness and reads the key
 * once afterwards (R5, review M2), and that work the engine owes is woken for by a timer job that takes the delay the
 * engine gives, is armed again while something is owed, and ends when nothing is. What the platform does with them is
 * the guest test's.
 */
public final class GlueTest {
    private static int checks;

    private static void check(boolean condition, String what) {
        checks++;
        if (!condition) {
            throw new AssertionError(what);
        }
    }

    private static void same(Object expected, Object actual, String what) {
        check(expected.equals(actual), what + ": expected <" + expected + "> but was <" + actual + ">");
    }

    private static final String BOOT_ANSWER = "answer v=1 n=boot g=- d=off s=off";
    private static StubScheduler scheduler;
    /** The files directories {@link #reset} made: {@link #main} removes them whatever the checks did. */
    private static final List<java.io.File> CREATED = new java.util.ArrayList<>();

    /**
     * Each scenario starts as a new process: the engine the glue keeps is dropped, and the helper's files directory
     * is a new, empty one.
     */
    private static void reset(int user) throws java.io.IOException {
        try {
            java.lang.reflect.Field engine = EdgesApplier.class.getDeclaredField("engine");
            engine.setAccessible(true);
            engine.set(null, null);
        } catch (ReflectiveOperationException e) {
            throw new AssertionError(e);
        }
        Recorder.EVENTS.clear();
        SystemProperties.values.clear();
        UserHandle.user = user;
        Settings.Global.request = null;
        Settings.Global.onRead = null;
        Resources.onRead = null;
        Display.afterRead = null;
        DisplayManager.onRegister = null;
        Settings.Global.boot = 1;
        SystemClock.now = 0;
        OverlayManager.infos.clear();
        scheduler = new StubScheduler();
        Context context = new Context();
        Context.application = context;
        Context.filesDir = java.nio.file.Files.createTempDirectory("uml-edges-glue-").toFile();
        CREATED.add(Context.filesDir);
        Context.services.clear();
        Context.services.put(JobScheduler.class, scheduler);
        Context.services.put(android.content.om.OverlayManager.class, new android.content.om.OverlayManager());
    }

    /** Runs what is queued on the helper's worker, then returns: the worker takes its work in order. */
    private static void drain() throws InterruptedException {
        CountDownLatch done = new CountDownLatch(1);
        EdgesApplier.execute(done::countDown);
        check(done.await(20, TimeUnit.SECONDS), "the worker finished");
    }

    /** What the glue did, without the timer jobs that recover a run: {@link #recovery} is the scenario that holds those. */
    private static List<String> events() {
        List<String> kept = new java.util.ArrayList<>();
        for (String event : Recorder.EVENTS) {
            if (!event.matches("(schedule|cancel) " + "(" + EdgesJobService.RECOVERY_ID_A + "|" + EdgesJobService.RECOVERY_ID_B + ")( after \\d+)?")) {
                kept.add(event);
            }
        }
        return kept;
    }

    private static List<String> rawEvents() {
        return Arrays.asList(Recorder.EVENTS.toArray(new String[0]));
    }

    private static void guard() throws InterruptedException, java.io.IOException {
        reset(10);
        EdgesJobService service = new EdgesJobService();
        check(!service.onStartJob(new JobParameters(EdgesJobService.JOB_ID_A)), "a job that runs in another user starts nothing");
        drain();
        same(Arrays.asList(), events(), "and schedules nothing, finishes nothing, answers nothing");
        check(!EdgesJobService.schedule(Context.application, EdgesJobService.JOB_ID_A), "no job is armed there");
        check(!EdgesJobService.ensureArmed(Context.application), "nor at boot");
        check(!EdgesJobService.armWake(Context.application, EdgesApplier.engine(Context.application)), "nor a timer for work that is owed");
        Settings.Global.request = "v=1 n=0a0b0c0d g=1 m=c off";
        new BootReceiver().onReceive(Context.application, new Intent(Intent.ACTION_LOCKED_BOOT_COMPLETED));
        new BootReceiver().onReceive(Context.application, new Intent(Intent.ACTION_BOOT_COMPLETED));
        drain();
        same(Arrays.asList(), events(), "the boot receiver does nothing in another user");
        check(SystemProperties.values.isEmpty(), "and answers nothing");
    }

    private static void successor() throws InterruptedException, java.io.IOException {
        reset(0);
        EdgesJobService service = new EdgesJobService();
        check(service.onStartJob(new JobParameters(EdgesJobService.JOB_ID_A)), "a job in the system user runs");
        drain();
        same(Arrays.asList("schedule " + EdgesJobService.JOB_ID_B, "jobFinished " + EdgesJobService.JOB_ID_A + " false"), events(),
                "the next watch is scheduled before the running job is released");
        Recorder.EVENTS.clear();
        check(service.onStartJob(new JobParameters(EdgesJobService.JOB_ID_B)), "the next job runs");
        drain();
        same(Arrays.asList("schedule " + EdgesJobService.JOB_ID_A, "jobFinished " + EdgesJobService.JOB_ID_B + " false"), events(),
                "and hands the watch back to the first id");
        // A request in the key is answered between the two, after the watch was secured.
        Recorder.EVENTS.clear();
        Settings.Global.request = "v=1 n=0a0b0c0d g=1 m=c off";
        service.onStartJob(new JobParameters(EdgesJobService.JOB_ID_A));
        drain();
        same(Arrays.asList("schedule " + EdgesJobService.JOB_ID_B, "answer v=1 n=0a0b0c0d g=1 d=off s=pending",
                "answer v=1 n=0a0b0c0d g=1 d=off s=off", "jobFinished " + EdgesJobService.JOB_ID_A + " false"), events(),
                "the watch is secured first, then the request is answered, then the job is released");
    }

    private static void refusal() throws InterruptedException, java.io.IOException {
        reset(0);
        scheduler.refuse = true;
        EdgesJobService service = new EdgesJobService();
        check(service.onStartJob(new JobParameters(EdgesJobService.JOB_ID_A)), "the job runs");
        drain();
        List<String> events = events();
        same("jobFinished " + EdgesJobService.JOB_ID_A + " true", events.get(events.size() - 1),
                "a refused successor makes the job ask to be run again, which keeps the watch");
        same(3, events.size() - 1, "after three attempts");
        for (String event : events.subList(0, events.size() - 1)) {
            same("schedule " + EdgesJobService.JOB_ID_B, event, "each of them for the successor");
        }
    }

    /** Review R5 (second round): a job the platform stops before its successor is secured asks to run again. */
    private static void stop() throws InterruptedException, java.io.IOException {
        reset(0);
        scheduler.refuse = true;
        EdgesJobService service = new EdgesJobService();
        JobParameters params = new JobParameters(EdgesJobService.JOB_ID_A);
        boolean[] asked = new boolean[1];
        scheduler.onSchedule = () -> asked[0] = service.onStopJob(params);
        check(service.onStartJob(params), "the job runs");
        drain();
        check(asked[0], "stopped while its successor is being scheduled, the job asks to run again");
        // After a refusal that ends the retries the job is released with the same request, and is no longer tracked.
        check(!service.onStopJob(params), "a job that finished is not asked to run again");
        // The successor is secured: the run goes on to its end and a stop asks for nothing.
        reset(0);
        EdgesJobService other = new EdgesJobService();
        JobParameters running = new JobParameters(EdgesJobService.JOB_ID_B);
        boolean[] stopped = {true};
        Settings.Global.request = "v=1 n=0a0b0c0d g=1 m=c off";
        Settings.Global.onRead = () -> stopped[0] = other.onStopJob(running);
        check(other.onStartJob(running), "the next job runs");
        drain();
        check(!stopped[0], "stopped while it runs with its successor secured, the job asks for nothing");
        check(!other.onStopJob(new JobParameters(EdgesJobService.JOB_ID_A)), "a stop of a job that never started asks for nothing");
    }

    private static void boot() throws InterruptedException, java.io.IOException {
        reset(0);
        Settings.Global.request = "v=1 n=0a0b0c0d g=1 m=c off";
        new BootReceiver().onReceive(Context.application, new Intent(Intent.ACTION_LOCKED_BOOT_COMPLETED));
        drain();
        same(Arrays.asList("schedule " + EdgesJobService.JOB_ID_A, BOOT_ANSWER, "answer v=1 n=0a0b0c0d g=1 d=off s=pending",
                "answer v=1 n=0a0b0c0d g=1 d=off s=off", "receiver finished"), events(),
                "the watch is armed, then n=boot is answered, then the key is read once");
        // The same request is not taken again by the next boot broadcast: it was answered.
        Recorder.EVENTS.clear();
        new BootReceiver().onReceive(Context.application, new Intent(Intent.ACTION_BOOT_COMPLETED));
        drain();
        same(Arrays.asList("receiver finished"), events(), "a watch that is armed is left alone, and an answered request costs nothing");
        // Nothing is advertised when no watch could be armed, and the key is not read.
        reset(0);
        scheduler.refuse = true;
        Settings.Global.request = "v=1 n=0a0b0c0d g=1 m=c off";
        new BootReceiver().onReceive(Context.application, new Intent(Intent.ACTION_LOCKED_BOOT_COMPLETED));
        drain();
        check(!events().contains(BOOT_ANSWER) && SystemProperties.values.isEmpty(), "no readiness is advertised without a watch: " + events());
        same("receiver finished", events().get(events().size() - 1), "the receiver is released");
        // A watch that runs is not replaced.
        reset(0);
        scheduler.pending.add(EdgesJobService.JOB_ID_B);
        new BootReceiver().onReceive(Context.application, new Intent(Intent.ACTION_LOCKED_BOOT_COMPLETED));
        drain();
        check(!events().contains("schedule " + EdgesJobService.JOB_ID_A) && events().contains(BOOT_ANSWER),
                "a watch that is already scheduled or running is not scheduled over: " + events());
    }

    /**
     * A state that owes an off the ledger holds back: twelve changes at the clock's zero, boot "1", and a slot that is
     * enabled. The off may go when the oldest change leaves the window, ten minutes on.
     */
    private static void seedOwed() {
        EdgesState seeded = new EdgesState(new FileStore(new java.io.File(Context.filesDir, "edges.state")));
        EdgesState.Tx tx = seeded.tx().phase(EdgesState.Phase.NEEDS_OFF);
        for (int i = 0; i < EdgesEngine.CHURN_LIMIT; i++) {
            tx.begin(0, "1");
        }
        check(tx.done(0, "1").commit(), "the owed state is stored");
        OverlayManager.infos.add(new OverlayInfo(EdgesEngine.SLOT_A, true));
    }

    private static final String WINDOW_WAKE = "schedule " + EdgesJobService.WAKE_ID_A + " after " + EdgesState.CHURN_WINDOW_MILLIS;

    /** Work that is owed is woken for by a timer job, not left until the next request. */
    private static void wake() throws InterruptedException, java.io.IOException {
        reset(0);
        seedOwed();
        EdgesJobService service = new EdgesJobService();
        check(service.onStartJob(new JobParameters(EdgesJobService.JOB_ID_A)), "a job in the system user runs");
        drain();
        same(Arrays.asList("schedule " + EdgesJobService.JOB_ID_B, WINDOW_WAKE, "jobFinished " + EdgesJobService.JOB_ID_A + " false"),
                events(), "the run finds the off owed and schedules a timer for when the oldest change leaves the window");
        check(OverlayManager.infos.get(0).enabled, "and changes nothing");
        // The timer fires early: the work is still owed, and the timer is armed again under the other id.
        Recorder.EVENTS.clear();
        SystemClock.now = 1000;
        check(service.onStartJob(new JobParameters(EdgesJobService.WAKE_ID_A)), "a wake-up job runs");
        drain();
        same(Arrays.asList("schedule " + EdgesJobService.WAKE_ID_B + " after " + (EdgesState.CHURN_WINDOW_MILLIS - 1000),
                "jobFinished " + EdgesJobService.WAKE_ID_A + " false"), events(),
                "still owed: the next timer takes what is left of the window, under the other id");
        // A wake-up is not asked for sooner than a second, however little of the window is left.
        Recorder.EVENTS.clear();
        SystemClock.now = EdgesState.CHURN_WINDOW_MILLIS - 100;
        check(service.onStartJob(new JobParameters(EdgesJobService.WAKE_ID_B)), "the next wake-up job runs");
        drain();
        same(Arrays.asList("schedule " + EdgesJobService.WAKE_ID_A + " after 1000", "jobFinished " + EdgesJobService.WAKE_ID_B + " false"),
                events(), "a delay under a second is a second");
        // The window has passed: the wake-up does the work, and nothing is armed after it.
        Recorder.EVENTS.clear();
        SystemClock.now = EdgesState.CHURN_WINDOW_MILLIS + 1;
        check(service.onStartJob(new JobParameters(EdgesJobService.WAKE_ID_A)), "the next wake-up job runs");
        drain();
        same(Arrays.asList("overlay commit", "jobFinished " + EdgesJobService.WAKE_ID_A + " false"), events(),
                "the off is done, and no timer is armed when nothing is owed");
        check(!OverlayManager.infos.get(0).enabled, "the slot is off");
        // A wake-up that is stopped is run again; one in another user does nothing.
        check(service.onStopJob(new JobParameters(EdgesJobService.WAKE_ID_A)), "a stopped wake-up asks to run again");
        reset(10);
        Recorder.EVENTS.clear();
        check(!new EdgesJobService().onStartJob(new JobParameters(EdgesJobService.WAKE_ID_A)), "a wake-up in another user starts nothing");
        drain();
        same(Arrays.asList(), events(), "and does nothing");
        // A timer the job scheduler refuses is asked for again by the job itself.
        reset(0);
        seedOwed();
        scheduler.refuse = true;
        check(new EdgesJobService().onStartJob(new JobParameters(EdgesJobService.WAKE_ID_A)), "a wake-up job runs");
        drain();
        List<String> events = events();
        same("jobFinished " + EdgesJobService.WAKE_ID_A + " true", events.get(events.size() - 1),
                "a timer that was refused makes the wake-up ask to run again");
        same(3, events.size() - 1, "after three attempts");
        // The boot receiver arms the timer for what the boot found owed, and releases the receiver after.
        reset(0);
        seedOwed();
        new BootReceiver().onReceive(Context.application, new Intent(Intent.ACTION_LOCKED_BOOT_COMPLETED));
        drain();
        events = events();
        int armed = events.indexOf(WINDOW_WAKE);
        check(armed >= 0 && armed == events.size() - 2 && events.get(events.size() - 1).equals("receiver finished"),
                "the boot receiver schedules the timer before it is released: " + events);
    }


    private static final String CORNERS = "top=- bottom=- rt=40 rb=40 pad=10";

    /** The panel's four corners of 40 px, or only its top pair (rotated by the quarter turns, which a half turn moves to the bottom). */
    private static DisplayInfo panel(int rotation, boolean fourCorners) {
        DisplayInfo info = new DisplayInfo();
        info.rotation = rotation;
        info.logicalWidth = 804;
        info.logicalHeight = 1748;
        info.logicalDensityDpi = 320;
        info.supportedModes = new Display.Mode[] {new Display.Mode(804, 1748)};
        RoundedCorners corners = new RoundedCorners();
        // Positions: 0 top left, 1 top right, 2 bottom right, 3 bottom left; centres a radius in from each edge.
        if (fourCorners) {
            corners.with(0, 40, 40, 40).with(1, 40, 764, 40).with(2, 40, 764, 1708).with(3, 40, 40, 1708);
        } else if (rotation == 0) {
            corners.with(0, 40, 40, 40).with(1, 40, 764, 40);
        } else {
            corners.with(2, 40, 764, 1708).with(3, 40, 40, 1708);
        }
        info.roundedCorners = corners;
        return info;
    }

    private static EdgesVerifier.Target cornersTarget() {
        EdgesRequest.Parsed parsed = EdgesRequest.parse("v=1 n=00000000 g=1 m=a " + CORNERS);
        EdgesShape.Display built = new EdgesShape.Display(804, 1748, 320);
        return new EdgesVerifier.Target(parsed.body, EdgesShape.build(parsed.body, built), built);
    }

    private static EdgesApplier applier() throws ReflectiveOperationException, java.io.IOException {
        reset(0);
        Context.services.put(DisplayManager.class, new DisplayManager());
        Resources.padding = 10;
        java.lang.reflect.Constructor<EdgesApplier> constructor = EdgesApplier.class.getDeclaredConstructor(Context.class);
        constructor.setAccessible(true);
        return constructor.newInstance(Context.application);
    }

    /**
     * Review M1: a reading of the display is one display state. The shape that was recorded has four corners of 40 px; the display
     * shows only its top pair, and turns by a half turn between the second and the third corner read, so that the pair is at the top
     * for the first two reads and at the bottom for the last two. A reading made of per-call reads would show four corners. The
     * helper takes the geometry from a copy of the display's information, one call for all of it, so no turn can fall inside a
     * copy, for a check, for the poll of a verification and for the boot read, which are all that reader.
     */
    private static void readsOneDisplayState() throws ReflectiveOperationException, java.io.IOException {
        SystemClock.runReal();
        try {
            readsOneDisplayStateTimed();
        } finally {
            SystemClock.stopReal();
        }
    }

    private static void readsOneDisplayStateTimed() throws ReflectiveOperationException, java.io.IOException {
        for (String path : new String[] {"check", "verification"}) {
            for (String scenario : new String[] {"a half turn between the second and the third corner read", "a half turn after the second read of any kind"}) {
                EdgesApplier applier = applier();
                Display.reads = 0;
                Display.cornerReads = 0;
                Display.live = panel(0, false);
                final boolean perCorner = scenario.contains("corner");
                Display.afterRead = read -> {
                    if (perCorner ? Display.cornerReads == 2 : read == 2) {
                        Display.live = panel(2, false);
                    }
                };
                EdgesVerifier.Result result;
                if (path.equals("check")) {
                    result = applier.check(cornersTarget(), 600);
                } else {
                    EdgesPorts.Verification verification = applier.beginVerification();
                    try {
                        result = verification.await(cornersTarget(), 600);
                    } finally {
                        verification.close();
                    }
                }
                check(!result.shown(), path + ", " + scenario + ": two corners at the top, then two at the bottom, are not four corners: " + result.text);
            }
        }
        // The same reader on a display that does show four corners in one state is still the shape.
        EdgesApplier shown = applier();
        Display.reads = 0;
        Display.live = panel(0, true);
        Display.afterRead = null;
        EdgesVerifier.Result four = shown.check(cornersTarget(), 600);
        check(four.shown(), "four corners in one state are the shape: " + four.text);
        same(2, Display.reads, "read as two copies around the padding: two reads of the display");
        // And the display as the helper's port reports its mode is one copy as well.
        Display.reads = 0;
        EdgesShape.Display mode = shown.display();
        same(804, mode.width, "the mode's width");
        same(1748, mode.height, "the mode's height");
        same(1, Display.reads, "and the mode is one read");
    }

    /**
     * Codex review 5, M1: a reading is the geometry and the resolved padding of one display state. The padding comes from the
     * helper's own resources, which are a read of their own: the target is four 40 px corners and a padding of 10, the display
     * shows four corners and a padding of 0, and a change lands as the padding is read, so that the geometry is the state before it
     * and the padding the state after it. A reading made of the two shows the target of a display that never showed it. The
     * helper reads the geometry again after the padding and takes the reading only when the two copies are the same display; one
     * that is not is read again within the time, and one that never settles is no verdict on the body.
     */
    private static void readsGeometryAndPaddingOfOneState() throws ReflectiveOperationException, java.io.IOException {
        SystemClock.runReal();
        try {
            // The reviewer's order: four corners and padding 0, then (as the padding is read) the top pair and padding 10.
            for (String path : new String[] {"check", "verification"}) {
                EdgesApplier applier = applier();
                Display.live = panel(0, true);
                Resources.padding = 0;
                Resources.onRead = () -> {
                    Display.live = panel(0, false);
                    Resources.padding = 10;
                };
                EdgesVerifier.Result result = verify(applier, path, cornersTarget(), 600);
                check(!result.shown(), path + ": four corners with a padding that only the next state had is not the shape: " + result.text);
            }
            // The tear that ends in the shape: the geometry before it is not the shape, the state after it is. The first reading is
            // dropped as one that spans two states and the display is read again, in the same poll.
            EdgesApplier torn = applier();
            Display.live = panel(0, false);
            Resources.padding = 0;
            Display.reads = 0;
            Resources.onRead = () -> {
                Display.live = panel(0, true);
                Resources.padding = 10;
            };
            EdgesVerifier.Result settled = torn.check(cornersTarget(), 600);
            check(settled.shown(), "the state after the change is the shape: " + settled.text);
            same(4, Display.reads, "the reading that spanned the change was read again at once: two copies for each reading");
            // A display that changes at every read never gives a reading of one state: no verdict on the body, and not the shape.
            EdgesApplier restless = applier();
            Display.reads = 0;
            Display.live = panel(0, true);
            Display.afterRead = read -> Display.live = panel(0, read % 2 == 0);
            EdgesVerifier.Result never = restless.check(cornersTarget(), 600);
            check(never.inconclusive(), "a display that never stands still is no verdict: " + never.text);
            Display.afterRead = null;
            // A display that stands still is read as before: the shape is the shape, and the reading is two copies and a padding.
            EdgesApplier still = applier();
            Display.live = panel(0, true);
            Display.reads = 0;
            check(still.check(cornersTarget(), 600).shown(), "four corners and padding 10 in one state are the shape");
            same(2, Display.reads, "a reading is two copies of the display's information around the padding");
        } finally {
            SystemClock.stopReal();
        }
    }

    /**
     * Codex review 5, M2: the time of a check runs from the call, so the registration of its listener (a call to the display service)
     * is spent from it. A registration that takes the whole time leaves nothing to read with: the display is not read at all, and a
     * registration that takes part of it leaves the rest.
     */
    private static void checkTimeIncludesSetUp() throws ReflectiveOperationException, java.io.IOException {
        SystemClock.runReal();
        try {
            EdgesApplier spent = applier();
            Display.live = panel(0, false);
            Display.reads = 0;
            DisplayManager.onRegister = () -> sleepMillis(700);
            long before = System.nanoTime();
            EdgesVerifier.Result none = spent.check(cornersTarget(), 600);
            long took = (System.nanoTime() - before) / 1000000;
            same(0, Display.reads, "a listener that took the whole time leaves no read of the display");
            check(none.inconclusive() && !none.shown(), "and no verdict on the body: " + none.text);
            check(took < 1000, "the check ended with its set-up, " + took + " ms");
            EdgesApplier part = applier();
            Display.live = panel(0, false);
            DisplayManager.onRegister = () -> sleepMillis(500);
            before = System.nanoTime();
            EdgesVerifier.Result mismatch = part.check(cornersTarget(), 600);
            took = (System.nanoTime() - before) / 1000000;
            check(!mismatch.shown(), "a display that shows the top pair is not the four corners: " + mismatch.text);
            check(took < 900, "a check of 600 ms with 500 ms of set-up ended at " + took + " ms, not after 1.1 s");
        } finally {
            SystemClock.stopReal();
        }
    }

    private static void sleepMillis(long millis) {
        try {
            Thread.sleep(millis);
        } catch (InterruptedException e) {
            throw new AssertionError(e);
        }
    }

    private static EdgesVerifier.Result verify(EdgesApplier applier, String path, EdgesVerifier.Target target, long millis) {
        if (path.equals("check")) {
            return applier.check(target, millis);
        }
        EdgesPorts.Verification verification = applier.beginVerification();
        try {
            return verification.await(target, millis);
        } finally {
            verification.close();
        }
    }

    private static final String ARM_A = "schedule " + EdgesJobService.RECOVERY_ID_A + " after " + EdgesEngine.RECOVERY_MILLIS;
    private static final String ARM_B = "schedule " + EdgesJobService.RECOVERY_ID_B + " after " + EdgesEngine.RECOVERY_MILLIS;

    /**
     * A run asks the job scheduler for a timer job before it takes anything, and takes it back when it ended, so that a process
     * that dies in the run leaves the job: the next process is not left to the scheduler's restart of the content job. The
     * timer takes turns between two ids, so that the one that runs is never stopped by the next run's.
     */
    private static void recovery() throws InterruptedException, java.io.IOException {
        reset(0);
        EdgesJobService service = new EdgesJobService();
        service.onStartJob(new JobParameters(EdgesJobService.JOB_ID_A));
        drain();
        same(Arrays.asList("schedule " + EdgesJobService.JOB_ID_B, ARM_A, "cancel " + EdgesJobService.RECOVERY_ID_A,
                "jobFinished " + EdgesJobService.JOB_ID_A + " false"), rawEvents(),
                "a run asks for the recovery timer after the watch is secured and takes it back before it is released");
        // A request in the key: the timer is armed before `pending` and taken back after the final answer.
        Recorder.EVENTS.clear();
        Settings.Global.request = "v=1 n=0a0b0c0d g=1 m=c off";
        service.onStartJob(new JobParameters(EdgesJobService.JOB_ID_B));
        drain();
        same(Arrays.asList("schedule " + EdgesJobService.JOB_ID_A, ARM_A, "answer v=1 n=0a0b0c0d g=1 d=off s=pending",
                "answer v=1 n=0a0b0c0d g=1 d=off s=off", "cancel " + EdgesJobService.RECOVERY_ID_A,
                "jobFinished " + EdgesJobService.JOB_ID_B + " false"), rawEvents(), "armed before `pending`, taken back after the answer");
        check(!scheduler.pending.contains(EdgesJobService.RECOVERY_ID_A), "and nothing is left with the scheduler");
        // A run that fails leaves the timer, which settles what is left.
        reset(0);
        Settings.Global.onRead = () -> {
            throw new IllegalStateException("the setting is gone");
        };
        new EdgesJobService().onStartJob(new JobParameters(EdgesJobService.JOB_ID_A));
        drain();
        check(scheduler.pending.contains(EdgesJobService.RECOVERY_ID_A), "a run that failed leaves its timer: " + rawEvents());
        // The timer fires: the helper is started for it, takes the request the key holds, and arms the other id for itself.
        reset(0);
        Settings.Global.request = "v=1 n=0a0b0c0d g=1 m=c off";
        scheduler.pending.add(EdgesJobService.RECOVERY_ID_A);
        check(new EdgesJobService().onStartJob(new JobParameters(EdgesJobService.RECOVERY_ID_A)), "the recovery job runs");
        drain();
        same(Arrays.asList(ARM_B, "answer v=1 n=0a0b0c0d g=1 d=off s=pending", "answer v=1 n=0a0b0c0d g=1 d=off s=off",
                "cancel " + EdgesJobService.RECOVERY_ID_B, "jobFinished " + EdgesJobService.RECOVERY_ID_A + " false"), rawEvents(),
                "the recovery job takes the request, never stops itself, and finishes");
        check(scheduler.pending.contains(EdgesJobService.RECOVERY_ID_A), "it did not cancel the job that runs");
        check(new EdgesJobService().onStopJob(new JobParameters(EdgesJobService.RECOVERY_ID_B)), "a stopped recovery job runs again");
        // In another user nothing is armed or run; a refused timer is not an error that stops the run.
        reset(10);
        check(!EdgesJobService.armRecovery(Context.application, EdgesEngine.RECOVERY_MILLIS), "no timer in another user");
        check(!new EdgesJobService().onStartJob(new JobParameters(EdgesJobService.RECOVERY_ID_A)), "nor a recovery job that runs there");
        drain();
        same(Arrays.asList(), rawEvents(), "and nothing is asked of the scheduler");
        reset(0);
        scheduler.refuse = true;
        Settings.Global.request = "v=1 n=0a0b0c0d g=1 m=c off";
        EdgesApplier.engine(Context.application).run();
        check(SystemProperties.values.get(EdgesApplier.ANSWER_PROPERTY) != null
                && SystemProperties.values.get(EdgesApplier.ANSWER_PROPERTY).endsWith("s=off"),
                "a request is answered though the scheduler refuses the timer: " + SystemProperties.values);
    }

    private static void remove(java.io.File file) {
        java.io.File[] children = file.listFiles();
        if (children != null) {
            for (java.io.File child : children) {
                remove(child);
            }
        }
        file.delete();
    }

    public static void main(String[] args) throws InterruptedException, java.io.IOException, ReflectiveOperationException {
        try {
            guard();
            successor();
            refusal();
            stop();
            boot();
            wake();
            recovery();
            readsOneDisplayState();
            readsGeometryAndPaddingOfOneState();
            checkTimeIncludesSetUp();
            System.out.println(checks + " checks");
            System.out.println("PASS");
        } finally {
            for (java.io.File made : CREATED) {
                remove(made);
            }
        }
    }
}
