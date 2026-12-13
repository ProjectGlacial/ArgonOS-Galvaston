package org.lineageos.pcpreferredapps;

import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.provider.Settings;
import android.text.TextUtils;

/**
 * Makes the speech engine of the microG edition (eSpeak NG) speak from the first start, with nobody looking at
 * the screen. eSpeak NG keeps its voice data (espeak-ng-data) in its own storage and only unpacks it from its
 * APK when its install screen (DownloadVoiceData) runs; until then it stays mute, and when its service asks for
 * that screen from the background Android refuses. This starts the screen once per person and per version of the
 * app (it unpacks by itself and closes), and sets the engine as the default voice when none was chosen.
 * Nothing happens where eSpeak NG is not installed (the Google apps edition hides it).
 */
final class SpeechEngine {
    static final String PACKAGE = "com.reecedunn.espeak";
    private static final String INSTALL_SCREEN = "com.reecedunn.espeak.DownloadVoiceData";
    private static final String PREFS = "speech_engine";
    private static final String KEY_DATA_STAMP = "voice_data_stamp";
    private static final String KEY_SYNTH_SET = "default_synth_set";

    private SpeechEngine() {}

    static void prepare(Context context) {
        final long installedAt = readInstallTime(context);
        if (installedAt < 0) {
            return;
        }
        final SharedPreferences prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        setDefaultSynthOnce(context, prefs);
        unpackVoiceDataOnce(context, prefs, installedAt);
    }

    private static long readInstallTime(Context context) {
        try {
            return context.getPackageManager().getPackageInfo(PACKAGE, 0).lastUpdateTime;
        } catch (PackageManager.NameNotFoundException e) {
            return -1;
        }
    }

    private static void setDefaultSynthOnce(Context context, SharedPreferences prefs) {
        if (prefs.getBoolean(KEY_SYNTH_SET, false)) {
            return;
        }
        final String current = Settings.Secure.getString(context.getContentResolver(), Settings.Secure.TTS_DEFAULT_SYNTH);
        if (TextUtils.isEmpty(current)) {
            Settings.Secure.putString(context.getContentResolver(), Settings.Secure.TTS_DEFAULT_SYNTH, PACKAGE);
        }
        prefs.edit().putBoolean(KEY_SYNTH_SET, true).commit();
    }

    private static void unpackVoiceDataOnce(Context context, SharedPreferences prefs, long installedAt) {
        if (prefs.getLong(KEY_DATA_STAMP, -1) == installedAt) {
            return;
        }
        final Intent screen = new Intent()
                .setComponent(new ComponentName(PACKAGE, INSTALL_SCREEN))
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        try {
            context.startActivity(screen);
        } catch (RuntimeException e) {
            // Tried again at the next start.
            return;
        }
        prefs.edit().putLong(KEY_DATA_STAMP, installedAt).commit();
    }
}
