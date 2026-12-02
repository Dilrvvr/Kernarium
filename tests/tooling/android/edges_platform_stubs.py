#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Stand-ins for the platform classes the display edges helper's glue names.

The image build compiles the glue (EdgesApplier, EdgesJobService, BootReceiver) against the
platform; nothing on the host has the platform. The table below shapes each class the glue reaches after the
platform's own declarations (the signatures it calls, at the source revision of the image), so that javac can
reject a call to a method that does not exist, a wrong argument or an unhandled exception in the glue. A stand-in
proves the glue's names and types, not its behaviour: behaviour is the guest test's. Every method returns a
neutral value.

A stand-in names only what the platform declares. A class of the framework's own generated R is not one of them: its
symbols are the ones its symbols.xml and public.xml list, which a stand-in cannot know, and an invented one (the corner
padding once was) lets javac accept a name the real framework lacks. The glue names no com.android.internal class
(test_edges_helper.py checks it) and reads a private framework resource by name.

BEHAVIOUR replaces the few classes whose behaviour the glue test (edges_glue/GlueTest) drives: the job and boot
callbacks run against a job scheduler that records what it is asked, a user that the test sets, a request setting and a
property that are plain fields. They are stand-ins for the callbacks' ordering and user guard, nothing more.
"""

from __future__ import annotations
__import__("sys").dont_write_bytecode = True

import pathlib

STUBS = {
    'android/app/job/JobInfo.java':
        'package android.app.job; public class JobInfo { public int getId(){return 0;} public static class TriggerContentUri { public TriggerContentUri(android.net.Uri u, int f){} } public static class Builder { public Builder(int id, android.content.ComponentName c){} public Builder addTriggerContentUri(TriggerContentUri u){return this;} public Builder setTriggerContentUpdateDelay(long d){return this;} public Builder setTriggerContentMaxDelay(long d){return this;} public Builder setMinimumLatency(long d){return this;} public Builder setOverrideDeadline(long d){return this;} public Builder setPersisted(boolean p){return this;} public JobInfo build(){return null;} } }',
    'android/app/job/JobParameters.java':
        'package android.app.job; public class JobParameters { public int getJobId(){return 0;} }',
    'android/app/job/JobScheduler.java':
        'package android.app.job; public abstract class JobScheduler { public static final int RESULT_SUCCESS=1; public abstract int schedule(JobInfo j); public abstract JobInfo getPendingJob(int id); public abstract void cancel(int id); }',
    'android/app/job/JobService.java':
        'package android.app.job; public abstract class JobService extends android.content.Context { public final void jobFinished(JobParameters p, boolean r){} public abstract boolean onStartJob(JobParameters p); public abstract boolean onStopJob(JobParameters p); }',
    'android/content/BroadcastReceiver.java':
        'package android.content; public abstract class BroadcastReceiver { public static class PendingResult { public final void finish() {} } public final PendingResult goAsync(){return null;} public abstract void onReceive(Context c, Intent i); }',
    'android/content/ComponentName.java':
        'package android.content; public class ComponentName { public ComponentName(Context c, Class<?> k) {} }',
    'android/content/ContentResolver.java':
        'package android.content; public abstract class ContentResolver {}',
    'android/content/Context.java':
        'package android.content;\npublic class Context {\n  public static final int MODE_PRIVATE = 0;\n  public <T> T getSystemService(Class<T> c) { return null; }\n  public Context getApplicationContext() { return null; }\n  public Context createDeviceProtectedStorageContext() { return null; }\n  public java.io.File getFilesDir() { return null; }\n  public android.content.ContentResolver getContentResolver() { return null; }\n  public android.content.res.Resources getResources() { return null; }\n}',
    'android/content/Intent.java':
        'package android.content; public class Intent { public static final String ACTION_LOCKED_BOOT_COMPLETED="a"; public static final String ACTION_BOOT_COMPLETED="b"; public String getAction(){return null;} }',
    'android/content/om/FabricatedOverlay.java':
        'package android.content.om; public class FabricatedOverlay {\n public FabricatedOverlay(String a, String b) {} public void setOwningPackage(String p) {}\n public void setResourceValue(String n, int t, String v, String c) {}\n public void setResourceValue(String n, float v, int u, String c) {} }',
    'android/content/om/OverlayIdentifier.java':
        'package android.content.om; public class OverlayIdentifier { public OverlayIdentifier(String a, String b) {} }',
    'android/content/om/OverlayInfo.java':
        'package android.content.om; public class OverlayInfo { public boolean isFabricated(){return true;} public String getPackageName(){return null;} public String getOverlayName(){return null;} public boolean isEnabled(){return false;} }',
    'android/content/om/OverlayManager.java':
        'package android.content.om; public class OverlayManager { public java.util.List<OverlayInfo> getOverlayInfosForTarget(String t, android.os.UserHandle u){return null;} public void commit(OverlayManagerTransaction t){} }',
    'android/content/om/OverlayManagerTransaction.java':
        'package android.content.om; public class OverlayManagerTransaction { public static class Builder { public Builder registerFabricatedOverlay(FabricatedOverlay o){return this;} public Builder unregisterFabricatedOverlay(OverlayIdentifier i){return this;} public Builder setEnabled(OverlayIdentifier i, boolean e, int u){return this;} public OverlayManagerTransaction build(){return null;} } }',
    'android/content/res/Resources.java':
        'package android.content.res; public class Resources { public int getIdentifier(String n, String t, String p){return 0;} public int getDimensionPixelSize(int id){return 0;} }',
    'android/graphics/Point.java':
        'package android.graphics; public class Point { public int x, y; }',
    'android/graphics/Rect.java':
        'package android.graphics; public class Rect { public int left, top, right, bottom; public boolean isEmpty(){return false;} }',
    'android/hardware/display/DisplayManager.java':
        'package android.hardware.display; public class DisplayManager { public interface DisplayListener { void onDisplayAdded(int i); void onDisplayRemoved(int i); void onDisplayChanged(int i);} public android.view.Display getDisplay(int i){return null;} public void registerDisplayListener(DisplayListener l, android.os.Handler h){} public void unregisterDisplayListener(DisplayListener l){} }',
    'android/net/Uri.java':
        'package android.net; public class Uri {}',
    'android/os/Build.java':
        'package android.os; public class Build { public static final String FINGERPRINT="f"; }',
    'android/os/Handler.java':
        'package android.os; public class Handler { public Handler(Looper l){} }',
    'android/os/Looper.java':
        'package android.os; public class Looper { public static Looper getMainLooper(){return null;} }',
    'android/os/SystemClock.java':
        'package android.os; public class SystemClock { public static long elapsedRealtime(){return 0;} }',
    'android/os/SystemProperties.java':
        'package android.os; public class SystemProperties { public static String get(String k, String d){return d;} public static void set(String k, String v){} }',
    'android/os/UserHandle.java':
        'package android.os; public class UserHandle { public static final UserHandle SYSTEM=null; public static final int USER_SYSTEM=0; public static int myUserId(){return 0;} }',
    'android/provider/Settings.java':
        'package android.provider; public class Settings { public static class Global { public static final String BOOT_COUNT="boot_count"; public static String getString(android.content.ContentResolver r, String k){return null;} public static int getInt(android.content.ContentResolver r, String k, int d){return d;} public static android.net.Uri getUriFor(String k){return null;} } }',
    'android/util/DisplayMetrics.java':
        'package android.util; public class DisplayMetrics { public int widthPixels; public int heightPixels; public int densityDpi; }',
    'android/util/Log.java':
        'package android.util; public class Log { public static int i(String t, String m){return 0;} public static int w(String t, String m){return 0;} public static int e(String t, String m){return 0;} public static int e(String t, String m, Throwable e){return 0;} }',
    'android/util/TypedValue.java':
        'package android.util; public class TypedValue { public static final int TYPE_STRING=3; public static final int COMPLEX_UNIT_PX=0; }',
    'android/view/Display.java':
        'package android.view; public class Display { public static final int DEFAULT_DISPLAY=0; public static class Mode { public int getPhysicalWidth(){return 0;} public int getPhysicalHeight(){return 0;} }\n public Mode getMode(){return null;} public Mode[] getSupportedModes(){return null;} public void getRealMetrics(android.util.DisplayMetrics m){} public int getRotation(){return 0;} public DisplayCutout getCutout(){return null;} public RoundedCorner getRoundedCorner(int p){return null;} public boolean getDisplayInfo(DisplayInfo out){return false;} }',
    'android/view/DisplayInfo.java':
        'package android.view; public class DisplayInfo { public int rotation; public int logicalWidth; public int logicalHeight; public int logicalDensityDpi; public DisplayCutout displayCutout; public RoundedCorners roundedCorners; public Display.Mode[] supportedModes = new Display.Mode[0]; public Display.Mode getMode(){return null;} }',
    'android/view/RoundedCorners.java':
        'package android.view; public class RoundedCorners { public RoundedCorner getRoundedCorner(int p){return null;} }',
    'android/view/DisplayCutout.java':
        'package android.view; import android.graphics.Rect; public class DisplayCutout { public Rect getBoundingRectLeft(){return null;} public Rect getBoundingRectTop(){return null;} public Rect getBoundingRectRight(){return null;} public Rect getBoundingRectBottom(){return null;} public int getSafeInsetLeft(){return 0;} public int getSafeInsetTop(){return 0;} public int getSafeInsetRight(){return 0;} public int getSafeInsetBottom(){return 0;} }',
    'android/view/RoundedCorner.java':
        'package android.view; public class RoundedCorner { public boolean isEmpty(){return false;} public int getRadius(){return 0;} public android.graphics.Point getCenter(){return null;} }',
}


RECORDER = "android.kernarium.edges.Recorder"
BEHAVIOUR = {
    'android/app/job/JobInfo.java':
        'package android.app.job; public class JobInfo { public final int id; private final long minLatency; private final long deadline; JobInfo(int id, long minLatency, long deadline) { this.id = id; this.minLatency = minLatency; this.deadline = deadline; } public int getId() { return id; } public long getMinLatencyMillis() { return minLatency; } public long getMaxExecutionDelayMillis() { return deadline; } public static class TriggerContentUri { public TriggerContentUri(android.net.Uri u, int f){} } public static class Builder { private final int id; private long minLatency; private long deadline; public Builder(int id, android.content.ComponentName c){ this.id = id; } public Builder addTriggerContentUri(TriggerContentUri u){return this;} public Builder setTriggerContentUpdateDelay(long d){return this;} public Builder setTriggerContentMaxDelay(long d){return this;} public Builder setMinimumLatency(long d){ minLatency = d; return this;} public Builder setOverrideDeadline(long d){ deadline = d; return this;} public Builder setPersisted(boolean p){return this;} public JobInfo build(){return new JobInfo(id, minLatency, deadline);} } }',
    'android/app/job/JobParameters.java':
        'package android.app.job; public class JobParameters { private final int id; public JobParameters(int id) { this.id = id; } public int getJobId(){return id;} }',
    'android/app/job/JobService.java':
        f'package android.app.job; public abstract class JobService extends android.content.Context {{ public final void jobFinished(JobParameters p, boolean r){{ {RECORDER}.add("jobFinished " + p.getJobId() + " " + r); }} public abstract boolean onStartJob(JobParameters p); public abstract boolean onStopJob(JobParameters p); }}',
    'android/content/BroadcastReceiver.java':
        f'package android.content; public abstract class BroadcastReceiver {{ public static class PendingResult {{ public final void finish() {{ {RECORDER}.add("receiver finished"); }} }} public final PendingResult goAsync(){{return new PendingResult();}} public abstract void onReceive(Context c, Intent i); }}',
    'android/content/Context.java':
        'package android.content;\npublic class Context {\n  public static final int MODE_PRIVATE = 0;\n  public static Context application;\n  public static java.io.File filesDir;\n  public static final java.util.Map<Class<?>, Object> services = new java.util.HashMap<>();\n  @SuppressWarnings("unchecked") public <T> T getSystemService(Class<T> c) { return (T) services.get(c); }\n  public Context getApplicationContext() { return application; }\n  public Context createDeviceProtectedStorageContext() { return this; }\n  public java.io.File getFilesDir() { return filesDir; }\n  public android.content.ContentResolver getContentResolver() { return null; }\n  public static android.content.res.Resources resources = new android.content.res.Resources();\n  public android.content.res.Resources getResources() { return resources; }\n}',
    'android/content/Intent.java':
        'package android.content; public class Intent { public static final String ACTION_LOCKED_BOOT_COMPLETED="a"; public static final String ACTION_BOOT_COMPLETED="b"; private final String action; public Intent(String action) { this.action = action; } public String getAction(){return action;} }',
    'android/content/om/OverlayManager.java':
        f'package android.content.om; public class OverlayManager {{ public static final java.util.List<OverlayInfo> infos = new java.util.ArrayList<>(); public java.util.List<OverlayInfo> getOverlayInfosForTarget(String t, android.os.UserHandle u){{return new java.util.ArrayList<>(infos);}} public void commit(OverlayManagerTransaction t){{ {RECORDER}.add("overlay commit"); for (OverlayInfo i : infos) {{ i.enabled = false; }} }} }}',
    'android/os/SystemClock.java':
        'package android.os; public class SystemClock { public static long now; private static boolean real; private static long since; public static void runReal() { real = true; since = System.nanoTime(); } public static void stopReal() { real = false; } public static long elapsedRealtime(){ return real ? now + (System.nanoTime() - since) / 1000000 : now; } }',
    'android/content/om/OverlayInfo.java':
        'package android.content.om; public class OverlayInfo { public final String name; public boolean enabled; public OverlayInfo(String name, boolean enabled) { this.name = name; this.enabled = enabled; } public boolean isFabricated(){return true;} public String getPackageName(){return "android.kernarium.edges";} public String getOverlayName(){return name;} public boolean isEnabled(){return enabled;} }',
    'android/os/SystemProperties.java':
        f'package android.os; public class SystemProperties {{ public static final java.util.Map<String, String> values = new java.util.HashMap<>(); public static String get(String k, String d){{ String v = values.get(k); return v == null ? d : v; }} public static void set(String k, String v){{ values.put(k, v); {RECORDER}.add("answer " + v); }} }}',
    'android/os/UserHandle.java':
        'package android.os; public class UserHandle { public static final UserHandle SYSTEM=null; public static final int USER_SYSTEM=0; public static int user = 0; public static int myUserId(){return user;} }',
    # A display that a test scripts: `live` is what the display manager holds now; each call that reads the display (the per-call
    # accessors one by one, or getDisplayInfo as one copy) counts a read, may be followed by a change of `live` (`afterRead`), and
    # advances nothing: a test that needs the clock to move starts SystemClock.runReal().
    'android/view/Display.java': """package android.view;
public class Display {
    public static final int DEFAULT_DISPLAY = 0;
    public static class Mode {
        private final int width, height;
        public Mode(int width, int height) { this.width = width; this.height = height; }
        public int getPhysicalWidth() { return width; }
        public int getPhysicalHeight() { return height; }
    }
    public static DisplayInfo live;
    public static int reads;
    public static int cornerReads;
    public static java.util.function.IntConsumer afterRead;
    private static DisplayInfo read() {
        reads++;
        DisplayInfo seen = live;
        if (afterRead != null) { afterRead.accept(reads); }
        return seen;
    }
    public boolean getDisplayInfo(DisplayInfo out) {
        DisplayInfo seen = read();
        out.rotation = seen.rotation; out.logicalWidth = seen.logicalWidth; out.logicalHeight = seen.logicalHeight;
        out.logicalDensityDpi = seen.logicalDensityDpi; out.displayCutout = seen.displayCutout; out.roundedCorners = seen.roundedCorners;
        out.supportedModes = seen.supportedModes;
        return true;
    }
    public Mode getMode() { DisplayInfo seen = read(); return seen.supportedModes[0]; }
    public Mode[] getSupportedModes() { return read().supportedModes; }
    public void getRealMetrics(android.util.DisplayMetrics m) { DisplayInfo seen = read(); m.widthPixels = seen.logicalWidth; m.heightPixels = seen.logicalHeight; m.densityDpi = seen.logicalDensityDpi; }
    public int getRotation() { return read().rotation; }
    public DisplayCutout getCutout() { return read().displayCutout; }
    public RoundedCorner getRoundedCorner(int position) {
        cornerReads++;
        DisplayInfo seen = read();
        return seen.roundedCorners == null ? null : seen.roundedCorners.getRoundedCorner(position);
    }
}""",
    'android/view/DisplayInfo.java': """package android.view;
public class DisplayInfo {
    public int rotation; public int logicalWidth; public int logicalHeight; public int logicalDensityDpi;
    public DisplayCutout displayCutout; public RoundedCorners roundedCorners;
    public Display.Mode[] supportedModes = new Display.Mode[0];
    public Display.Mode getMode() { return supportedModes[0]; }
}""",
    'android/view/RoundedCorners.java': """package android.view;
public class RoundedCorners {
    private final RoundedCorner[] corners = new RoundedCorner[4];
    public RoundedCorners with(int position, int radius, int x, int y) { corners[position] = new RoundedCorner(radius, x, y); return this; }
    public RoundedCorner getRoundedCorner(int position) { return corners[position]; }
}""",
    'android/view/RoundedCorner.java': """package android.view;
public class RoundedCorner {
    private final int radius; private final android.graphics.Point center = new android.graphics.Point();
    public RoundedCorner(int radius, int x, int y) { this.radius = radius; center.x = x; center.y = y; }
    public boolean isEmpty() { return radius <= 0; }
    public int getRadius() { return radius; }
    public android.graphics.Point getCenter() { return center; }
}""",
    'android/hardware/display/DisplayManager.java': """package android.hardware.display;
public class DisplayManager {
    public interface DisplayListener { void onDisplayAdded(int i); void onDisplayRemoved(int i); void onDisplayChanged(int i); }
    public android.view.Display getDisplay(int i) { return new android.view.Display(); }
    /** Runs as a listener is registered: a call to the display service that takes time. */
    public static Runnable onRegister;
    public void registerDisplayListener(DisplayListener l, android.os.Handler h) { if (onRegister != null) { onRegister.run(); } }
    public void unregisterDisplayListener(DisplayListener l) { }
}""",
    'android/content/res/Resources.java': """package android.content.res;
public class Resources {
    public static int padding;
    /** Runs once, as the next padding read starts: a change of the display that lands during a reading. */
    public static Runnable onRead;
    public int getIdentifier(String n, String t, String p) { return 7; }
    public int getDimensionPixelSize(int id) {
        if (onRead != null) { Runnable once = onRead; onRead = null; once.run(); }
        return padding;
    }
}""",
    'android/provider/Settings.java':
        'package android.provider; public class Settings { public static class Global { public static final String BOOT_COUNT="boot_count"; public static String request; public static int boot = 1; public static Runnable onRead; public static String getString(android.content.ContentResolver r, String k){ if (onRead != null) { Runnable once = onRead; onRead = null; once.run(); } return request;} public static int getInt(android.content.ContentResolver r, String k, int d){return boot;} public static android.net.Uri getUriFor(String k){return null;} } }',
}


def write_stubs(directory: pathlib.Path, behaviour: bool = False) -> list[pathlib.Path]:
    """Writes every stand-in below the directory and returns the paths of the sources."""
    paths = []
    table = dict(STUBS)
    if behaviour:
        table.update(BEHAVIOUR)
    for name, source in sorted(table.items()):
        path = directory / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(source + "\n", encoding="utf-8")
        paths.append(path)
    return paths
