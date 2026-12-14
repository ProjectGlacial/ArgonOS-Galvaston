package org.lineageos.pcpreferredapps;

import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.provider.Settings;
import android.text.TextUtils;

/**
 * Sets the speech engine of the microG edition (eSpeak NG) as the default voice when none was chosen.
 * Its voice data (espeak-ng-data) is not unpacked here: no activity may start in the headless system user, and
 * the data lives in the engine's own storage, which only root reaches. The init script
 * a11y/pc-espeak-voices.sh copies it there for every person, user 0 included.
 * Nothing happens where eSpeak NG is not installed (the Google apps edition hides it).
 */
final class SpeechEngine {
    static final String PACKAGE = "com.reecedunn.espeak";
    private static final String PREFS = "speech_engine";
    private static final String KEY_SYNTH_SET = "default_synth_set";

    private SpeechEngine() {}

    static void prepare(Context context) {
        if (!isInstalled(context)) {
            return;
        }
        final SharedPreferences prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        setDefaultSynthOnce(context, prefs);
    }

    private static boolean isInstalled(Context context) {
        try {
            context.getPackageManager().getPackageInfo(PACKAGE, 0);
            return true;
        } catch (PackageManager.NameNotFoundException e) {
            return false;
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
}
