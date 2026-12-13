package org.lineageos.pcpreferredapps;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.util.Log;

import java.util.stream.Stream;

/** Each person's start: their default apps and accessibility shortcut default and speech engine, off the main thread. */
public final class BootReceiver extends BroadcastReceiver {
    private static final String TAG = "PcPreferredApps";

    @Override
    public void onReceive(Context context, Intent intent) {
        if (!Intent.ACTION_BOOT_COMPLETED.equals(intent.getAction())) {
            return;
        }
        final PendingResult result = goAsync();
        new Thread(() -> {
            try {
                // One step failing must not skip the others; the speech engine waits for its voice data, so it is last.
                Stream.<Runnable>of(
                        () -> PreferredApps.applyIfChanged(context),
                        () -> ShortcutTarget.restoreDefaultIfEmpty(context),
                        () -> SpeechEngine.prepare(context))
                        .forEach(BootReceiver::runIsolated);
            } finally {
                result.finish();
            }
        }, "PcPreferredApps").start();
    }

    private static void runIsolated(Runnable step) {
        try {
            step.run();
        } catch (RuntimeException e) {
            Log.w(TAG, "Start step failed", e);
        }
    }
}
