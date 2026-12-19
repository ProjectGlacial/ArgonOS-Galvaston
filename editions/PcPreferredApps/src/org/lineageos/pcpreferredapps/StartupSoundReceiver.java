package org.lineageos.pcpreferredapps;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.os.UserHandle;

/**
 * The startup sound, at LOCKED_BOOT_COMPLETED of user 0: Android sends it once the boot animation is gone and the
 * login screen (user 0's home, PcLogin) is drawn. The people's users get the broadcast when they sign in and are
 * skipped, so signing in or out plays nothing.
 */
public final class StartupSoundReceiver extends BroadcastReceiver {
    @Override
    public void onReceive(Context context, Intent intent) {
        if (!Intent.ACTION_LOCKED_BOOT_COMPLETED.equals(intent.getAction())
                || UserHandle.myUserId() != UserHandle.USER_SYSTEM) {
            return;
        }
        final PendingResult result = goAsync();
        new Thread(() -> {
            try {
                StartupSound.playOncePerBoot(context);
            } finally {
                result.finish();
            }
        }, "PcStartupSound").start();
    }
}
