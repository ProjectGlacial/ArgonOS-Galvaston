package org.lineageos.pcpreferredapps;

import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.provider.Settings;
import android.speech.tts.TextToSpeech;
import android.text.TextUtils;

import java.util.Locale;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Makes the speech engine of the microG edition (eSpeak NG) speak from the first start, with nobody looking at
 * the screen. eSpeak NG keeps its voice data (espeak-ng-data) in its own storage and only unpacks it from its
 * APK when its install screen (DownloadVoiceData) runs; until then it stays mute, and when its service asks for
 * that screen from the background Android refuses. This starts the screen once per person and per version of the
 * app (it unpacks by itself and closes), and sets the engine as the default voice when none was chosen.
 * The person counts as done only when the engine itself says it has a voice for them (the answer BackTalk
 * gets), never because the screen was asked for: the system user (user 0, the login screen) starts before
 * anyone is looking at it, Android can drop the request without an error, and a person marked done that way
 * heard nothing at the login screen forever. Not done means the next start tries again.
 * Nothing happens where eSpeak NG is not installed (the Google apps edition hides it).
 */
final class SpeechEngine {
    static final String PACKAGE = "com.reecedunn.espeak";
    private static final String INSTALL_SCREEN = "com.reecedunn.espeak.DownloadVoiceData";
    private static final String PREFS = "speech_engine";
    // A new key: the old "voice_data_stamp" was written as soon as the install screen opened, even when no voice
    // got unpacked (user 0 behind the login screen), and it would keep blocking the retry after an update.
    private static final String KEY_DATA_STAMP = "voice_ready_stamp";
    private static final String KEY_SYNTH_SET = "default_synth_set";
    private static final int BIND_SECONDS = 10;
    private static final int UNPACK_SECONDS = 40;
    private static final long POLL_MILLIS = 2000;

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
        final Context app = context.getApplicationContext();
        if (!hasVoice(app) && !(openInstallScreen(context) && isVoiceReadySoon(app))) {
            // Tried again at the next start of this person.
            return;
        }
        prefs.edit().putLong(KEY_DATA_STAMP, installedAt).commit();
    }

    private static boolean openInstallScreen(Context context) {
        final Intent screen = new Intent()
                .setComponent(new ComponentName(PACKAGE, INSTALL_SCREEN))
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        try {
            context.startActivity(screen);
            return true;
        } catch (RuntimeException e) {
            return false;
        }
    }

    private static boolean isVoiceReadySoon(Context app) {
        final long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(UNPACK_SECONDS);
        while (System.nanoTime() < deadline) {
            if (!sleep(POLL_MILLIS)) {
                return false;
            }
            if (hasVoice(app)) {
                return true;
            }
        }
        return false;
    }

    private static boolean sleep(long millis) {
        try {
            Thread.sleep(millis);
            return true;
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
    }

    /** Asks the engine, as any screen reader would, whether it can speak: without its voice data it cannot. */
    private static boolean hasVoice(Context app) {
        final AtomicInteger status = new AtomicInteger(TextToSpeech.ERROR);
        final CountDownLatch bound = new CountDownLatch(1);
        final TextToSpeech engine = new TextToSpeech(app, result -> {
            status.set(result);
            bound.countDown();
        }, PACKAGE);
        try {
            return bound.await(BIND_SECONDS, TimeUnit.SECONDS)
                    && status.get() == TextToSpeech.SUCCESS
                    && engine.isLanguageAvailable(Locale.ENGLISH) >= TextToSpeech.LANG_AVAILABLE;
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        } finally {
            engine.shutdown();
        }
    }
}
