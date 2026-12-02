// SPDX-License-Identifier: Apache-2.0
package android.kernarium.edges;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.os.UserHandle;
import android.util.Log;

/**
 * At each boot: arms the job first, then restores from a trial that a crash left and answers {@code n=boot}, then reads
 * the key once for a request the host wrote before the job was armed. The helper advertises readiness only when the job
 * is armed. A request that was answered before the boot is not taken again, and work the boot found owed is woken for
 * by a timer. Outside the system user it does nothing, and so does the engine.
 */
public final class BootReceiver extends BroadcastReceiver {
    @Override
    public void onReceive(Context context, Intent intent) {
        if (UserHandle.myUserId() != UserHandle.USER_SYSTEM || intent == null) {
            return;
        }
        final String action = intent.getAction();
        final Context application = context.getApplicationContext() != null ? context.getApplicationContext() : context;
        final PendingResult result = goAsync();
        EdgesApplier.execute(() -> {
            try {
                boolean armed = EdgesJobService.ensureArmed(application);
                if (!armed) {
                    Log.e(EdgesApplier.TAG, "no watch is armed: nothing is advertised");
                }
                EdgesEngine engine = EdgesApplier.engine(application);
                if (Intent.ACTION_LOCKED_BOOT_COMPLETED.equals(action)) {
                    engine.onBoot(armed);
                } else if (Intent.ACTION_BOOT_COMPLETED.equals(action)) {
                    engine.onBootCompleted(armed);
                }
                if (armed) {
                    engine.run();
                }
                // What the boot found owed is woken for, whether or not the key is watched.
                if (!EdgesJobService.armWake(application, engine)) {
                    Log.e(EdgesApplier.TAG, "the wake-up for what is owed was not scheduled");
                }
            } catch (RuntimeException e) {
                Log.e(EdgesApplier.TAG, "boot handling failed", e);
            } finally {
                result.finish();
            }
        });
    }
}
