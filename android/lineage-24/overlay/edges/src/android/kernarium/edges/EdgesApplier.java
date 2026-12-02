// SPDX-License-Identifier: Apache-2.0
package android.kernarium.edges;

import android.content.Context;
import android.content.om.FabricatedOverlay;
import android.content.om.OverlayIdentifier;
import android.content.om.OverlayInfo;
import android.content.om.OverlayManager;
import android.content.om.OverlayManagerTransaction;
import android.hardware.display.DisplayManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.os.SystemProperties;
import android.os.UserHandle;
import android.provider.Settings;
import android.util.Log;
import android.util.TypedValue;
import android.view.Display;
import android.view.DisplayCutout;
import android.view.DisplayInfo;
import android.view.RoundedCorner;
import android.view.RoundedCorners;

import java.io.File;
import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * The Android side of {@link EdgesPorts}: the overlay manager, the display, the setting that carries the request and the
 * property that carries the answer. It holds no decision; {@link EdgesEngine} makes them all.
 *
 * <p>The process has one engine, built on first use, whose state lives in device-protected storage so that it is there
 * before the first unlock.
 */
final class EdgesApplier implements EdgesPorts {
    static final String TAG = "KernariumEdges";
    /** The setting the host writes the request into. */
    static final String KEY = "kernarium_display_edges";
    /** The property the answer goes into; only this application's domain and init may set it. */
    static final String ANSWER_PROPERTY = "sys.kernarium.edges.state";
    static final String PACKAGE = "android.kernarium.edges";
    private static final String TARGET = "android";
    /** The helper's durable state, one file in device-protected storage. */
    private static final String STATE_FILE = "edges.state";
    /** The framework's corner padding resource, which it keeps out of its generated R. */
    private static final String PADDING_RESOURCE = "rounded_corner_content_padding";

    private static EdgesEngine engine;
    private static final ExecutorService WORKER = Executors.newSingleThreadExecutor(runnable -> {
        Thread thread = new Thread(runnable, "edges-worker");
        thread.setDaemon(true);
        return thread;
    });

    private final Context context;
    private final OverlayManager overlays;
    private final DisplayManager displays;
    private final Handler handler = new Handler(Looper.getMainLooper());

    private EdgesApplier(Context context) {
        this.context = context;
        this.overlays = context.getSystemService(OverlayManager.class);
        this.displays = context.getSystemService(DisplayManager.class);
    }

    /** The process's engine. */
    static synchronized EdgesEngine engine(Context context) {
        if (engine == null) {
            Context application = context.getApplicationContext() != null ? context.getApplicationContext() : context;
            Context storage = application.createDeviceProtectedStorageContext();
            engine = new EdgesEngine(new EdgesApplier(application),
                    new EdgesState(new FileStore(new File(storage.getFilesDir(), STATE_FILE))));
        }
        return engine;
    }

    /** Runs on the process's one worker thread, off the main thread that a verification's listener needs. */
    static void execute(Runnable work) {
        WORKER.execute(work);
    }

    @Override
    public String readRequest() {
        return Settings.Global.getString(context.getContentResolver(), KEY);
    }

    @Override
    public String readAnswer() {
        return SystemProperties.get(ANSWER_PROPERTY, "");
    }

    @Override
    public String bootValue() {
        return SystemProperties.get(EdgesBoot.PROPERTY, "");
    }

    @Override
    public String bootResult() {
        return SystemProperties.get(EdgesBoot.RESULT_PROPERTY, "");
    }

    @Override
    public void writeAnswer(String line) {
        Log.i(TAG, line);
        SystemProperties.set(ANSWER_PROPERTY, line);
    }

    @Override
    public void armRecovery(long millis) {
        if (!EdgesJobService.armRecovery(context, millis)) {
            Log.e(TAG, "the wake that recovers a run was not scheduled");
        }
    }

    @Override
    public void disarmRecovery() {
        EdgesJobService.disarmRecovery(context);
    }

    @Override
    public int userId() {
        return UserHandle.myUserId();
    }

    @Override
    public long elapsedRealtime() {
        return SystemClock.elapsedRealtime();
    }

    @Override
    public void sleep(long millis) {
        try {
            Thread.sleep(millis);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    @Override
    public String bootToken() {
        return Integer.toString(Settings.Global.getInt(context.getContentResolver(), Settings.Global.BOOT_COUNT, -1));
    }

    @Override
    public String fingerprint() {
        return Build.FINGERPRINT;
    }

    @Override
    public EdgesShape.Display display() {
        return mode(snapshot());
    }

    /**
     * One copy of the display's information: its size, rotation, density, modes, cutout and rounded corners are the display
     * manager's at one moment. Every accessor of {@link Display} refreshes the information it reads from, so a reading made of
     * several calls can span a change (a half turn between two corner reads shows the same two corners at the top and then at
     * the bottom, which is four corners that the display never had); the copy cannot.
     */
    private DisplayInfo snapshot() {
        DisplayInfo info = new DisplayInfo();
        displays.getDisplay(Display.DEFAULT_DISPLAY).getDisplayInfo(info);
        return info;
    }

    /** The display's current mode and largest mode in physical pixels, which do not turn with the rotation. */
    private static EdgesShape.Display mode(DisplayInfo info) {
        Display.Mode current = info.getMode();
        // The framework reads the string in the pixels of the first mode of the greatest width, as it does for the
        // display adapter (DisplayUtils.getMaximumResolutionDisplayMode).
        Display.Mode largest = null;
        int greatest = 0;
        Display.Mode[] modes = info.supportedModes;
        if (modes != null) {
            for (Display.Mode mode : modes) {
                if (mode.getPhysicalWidth() > greatest) {
                    greatest = mode.getPhysicalWidth();
                    largest = mode;
                }
            }
        }
        int maxWidth = largest == null ? current.getPhysicalWidth() : largest.getPhysicalWidth();
        int maxHeight = largest == null ? current.getPhysicalHeight() : largest.getPhysicalHeight();
        return new EdgesShape.Display(current.getPhysicalWidth(), current.getPhysicalHeight(), info.logicalDensityDpi,
                maxWidth, maxHeight);
    }

    private static OverlayIdentifier identifier(String slot) {
        return new OverlayIdentifier(PACKAGE, slot);
    }

    @Override
    public Slots slots() {
        // The system user's own overlays: a query about one's own user needs no cross-user permission.
        List<OverlayInfo> infos = overlays.getOverlayInfosForTarget(TARGET, UserHandle.SYSTEM);
        boolean existsA = false;
        boolean enabledA = false;
        boolean existsB = false;
        boolean enabledB = false;
        for (OverlayInfo info : infos) {
            if (!info.isFabricated() || !PACKAGE.equals(info.getPackageName())) {
                continue;
            }
            if (EdgesEngine.SLOT_A.equals(info.getOverlayName())) {
                existsA = true;
                enabledA = info.isEnabled();
            } else if (EdgesEngine.SLOT_B.equals(info.getOverlayName())) {
                existsB = true;
                enabledB = info.isEnabled();
            }
        }
        return new Slots(existsA, enabledA, existsB, enabledB);
    }

    @Override
    public void unregister(String slot) throws EdgesException {
        OverlayManagerTransaction.Builder builder = new OverlayManagerTransaction.Builder();
        builder.unregisterFabricatedOverlay(identifier(slot));
        commitTransaction(builder, "unregister " + slot);
    }

    @Override
    public void register(String slot, EdgesShape.Shape shape) throws EdgesException {
        FabricatedOverlay overlay;
        try {
            overlay = new FabricatedOverlay(slot, TARGET);
            overlay.setOwningPackage(PACKAGE);
            overlay.setResourceValue("android:string/config_mainBuiltInDisplayCutout", TypedValue.TYPE_STRING,
                    shape.cutout, null);
            overlay.setResourceValue("android:string/config_mainBuiltInDisplayCutoutRectApproximation",
                    TypedValue.TYPE_STRING, shape.cutout, null);
            overlay.setResourceValue("android:dimen/rounded_corner_radius_top", (float) shape.radiusTop,
                    TypedValue.COMPLEX_UNIT_PX, null);
            overlay.setResourceValue("android:dimen/rounded_corner_radius_bottom", (float) shape.radiusBottom,
                    TypedValue.COMPLEX_UNIT_PX, null);
            overlay.setResourceValue("android:dimen/rounded_corner_content_padding", (float) shape.padding,
                    TypedValue.COMPLEX_UNIT_PX, null);
        } catch (RuntimeException e) {
            throw new EdgesException("build " + slot, e);
        }
        OverlayManagerTransaction.Builder builder = new OverlayManagerTransaction.Builder();
        builder.registerFabricatedOverlay(overlay);
        commitTransaction(builder, "register " + slot);
    }

    @Override
    public void commit(String enable, String disableFirst, String disableSecond) throws EdgesException {
        OverlayManagerTransaction.Builder builder = new OverlayManagerTransaction.Builder();
        if (enable != null) {
            builder.setEnabled(identifier(enable), true, UserHandle.USER_SYSTEM);
        }
        if (disableFirst != null) {
            builder.setEnabled(identifier(disableFirst), false, UserHandle.USER_SYSTEM);
        }
        if (disableSecond != null) {
            builder.setEnabled(identifier(disableSecond), false, UserHandle.USER_SYSTEM);
        }
        commitTransaction(builder, "enable " + enable + " disable " + disableFirst + " " + disableSecond);
    }

    private void commitTransaction(OverlayManagerTransaction.Builder builder, String what) throws EdgesException {
        try {
            overlays.commit(builder.build());
        } catch (RuntimeException e) {
            Log.w(TAG, "commit failed: " + what + ": " + e);
            throw new EdgesException(what, e);
        }
    }

    @Override
    public Verification beginVerification() {
        return new DisplayVerification();
    }

    @Override
    public EdgesVerifier.Result check(EdgesVerifier.Target target, long timeoutMillis) {
        // The time runs from the call: registering the listener is a call to the display service and is spent from it.
        final long deadline = SystemClock.elapsedRealtime() + timeoutMillis;
        DisplayVerification verification = new DisplayVerification();
        try {
            // Someone waits for a check: a read that matches after its time is no answer.
            return verification.pollUntil(target, deadline, true);
        } finally {
            verification.close();
        }
    }

    /**
     * What the display shows now, in its own rotation: its geometry from one copy of the display's information
     * ({@link #snapshot}) and the corner padding that its resources resolve. The padding is a read of its own, so a change of the
     * display can fall between the two, and a reading of the geometry before it with the padding after it is the state of no
     * display. The geometry is read again after the padding: when the two copies differ the reading is marked
     * {@link EdgesVerifier.Observed#changed} and says nothing.
     */
    private EdgesVerifier.Observed observe() {
        EdgesVerifier.Observed out = geometry(snapshot());
        out.padding = cornerPadding();
        out.changed = !out.sameDisplay(geometry(snapshot()));
        return out;
    }

    /** The geometry of a copy of the display's information: its size, rotation, mode, cutout and rounded corners. */
    private static EdgesVerifier.Observed geometry(DisplayInfo info) {
        EdgesVerifier.Observed out = new EdgesVerifier.Observed();
        out.width = info.logicalWidth;
        out.height = info.logicalHeight;
        out.rotation = info.rotation;
        EdgesShape.Display mode = mode(info);
        out.densityDpi = mode.densityDpi;
        out.maxWidth = mode.maxWidth;
        out.maxHeight = mode.maxHeight;
        DisplayCutout cutout = info.displayCutout;
        if (cutout != null) {
            out.bounds[EdgesVerifier.LEFT] = bounds(cutout.getBoundingRectLeft());
            out.bounds[EdgesVerifier.TOP] = bounds(cutout.getBoundingRectTop());
            out.bounds[EdgesVerifier.RIGHT] = bounds(cutout.getBoundingRectRight());
            out.bounds[EdgesVerifier.BOTTOM] = bounds(cutout.getBoundingRectBottom());
            out.insets = new int[] {cutout.getSafeInsetLeft(), cutout.getSafeInsetTop(), cutout.getSafeInsetRight(),
                    cutout.getSafeInsetBottom()};
        }
        RoundedCorners corners = info.roundedCorners;
        for (int corner = 0; corner < 4; corner++) {
            RoundedCorner rounded = corners == null ? null : corners.getRoundedCorner(corner);
            if (rounded != null && !rounded.isEmpty()) {
                out.radius[corner] = rounded.getRadius();
                out.center[corner] = new int[] {rounded.getCenter().x, rounded.getCenter().y};
            }
        }
        return out;
    }

    /**
     * The framework's corner padding as the helper's own resources show it, which follow an overlay of the framework a
     * moment after the display does. The resource is private to the framework (no symbol of its generated R), so it is
     * found by name; a resource that is not found reads as -1, which no shape accepts.
     */
    private int cornerPadding() {
        android.content.res.Resources resources = context.getResources();
        int id = resources.getIdentifier(PADDING_RESOURCE, "dimen", TARGET);
        return id == 0 ? -1 : resources.getDimensionPixelSize(id);
    }

    private static int[] bounds(android.graphics.Rect rect) {
        return rect == null || rect.isEmpty() ? null : new int[] {rect.left, rect.top, rect.right, rect.bottom};
    }

    /**
     * A verification: its listener is registered when it is made, before the commit, so that a change in between is
     * counted; {@link #await} reads at once and then at each display change or poll, until the display shows the shape or
     * the time is out.
     */
    private final class DisplayVerification implements Verification, DisplayManager.DisplayListener {
        private final Object lock = new Object();
        private boolean changed;
        private boolean closed;

        DisplayVerification() {
            displays.registerDisplayListener(this, handler);
        }

        @Override
        public void onDisplayAdded(int displayId) {
        }

        @Override
        public void onDisplayRemoved(int displayId) {
        }

        @Override
        public void onDisplayChanged(int displayId) {
            synchronized (lock) {
                changed = true;
                lock.notifyAll();
            }
        }

        @Override
        public EdgesVerifier.Result await(EdgesVerifier.Target target, long timeoutMillis) {
            return pollUntil(target, SystemClock.elapsedRealtime() + timeoutMillis, false);
        }

        /** The loop of {@link EdgesVerifier#pollUntil}, with the display's own reads and the wait that a display change ends. */
        EdgesVerifier.Result pollUntil(EdgesVerifier.Target target, long deadline, boolean strict) {
            EdgesVerifier.Result result = EdgesVerifier.pollUntil(target, () -> observe(), SystemClock::elapsedRealtime, this::pause,
                    deadline, strict);
            if (!result.shown()) {
                Log.w(TAG, "verification ended: " + result.text);
            }
            return result;
        }

        /** Waits for a display change or the time, whichever is first; false when interrupted. */
        private boolean pause(long millis) {
            synchronized (lock) {
                if (!changed) {
                    try {
                        lock.wait(millis);
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                        return false;
                    }
                }
                changed = false;
            }
            return true;
        }

        @Override
        public void close() {
            synchronized (lock) {
                if (closed) {
                    return;
                }
                closed = true;
            }
            displays.unregisterDisplayListener(this);
        }
    }
}
