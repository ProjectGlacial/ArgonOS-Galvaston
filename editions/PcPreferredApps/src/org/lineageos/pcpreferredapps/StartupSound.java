package org.lineageos.pcpreferredapps;

import android.content.Context;
import android.content.SharedPreferences;
import android.media.AudioAttributes;
import android.media.AudioManager;
import android.media.MediaPlayer;
import android.provider.Settings;
import android.util.Log;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.Arrays;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * A short chime once the PC has started, so a person who cannot see the screen knows by ear that it is ready.
 * Settings.Global {@link #SETTING} decides: unset (or {@link #MODE_AUTO}) plays it when someone on this PC uses a
 * screen reader ({@link ScreenReaderUsers}), {@link #MODE_ON} always, {@link #MODE_OFF} never. Global, not Secure:
 * user 0 reads it at the login screen, and each person's Secure table is their own.
 * Plays once per kernel boot (boot_id), so a restart of system_server or of this app repeats nothing, and not at all
 * while the volume is muted or at zero.
 */
final class StartupSound {
    static final String SETTING = "pc_startup_sound";
    static final int MODE_AUTO = -1;
    static final int MODE_OFF = 0;
    static final int MODE_ON = 1;

    private static final String TAG = "PcStartupSound";
    // AOSP effect (frameworks/base/data/sounds, Apache 2.0) that AudioPackage14 already puts on the image; a PC has no
    // NFC, so it means nothing else here. One second, peak at 0 dB: half the stream's level is enough.
    private static final String SOUND = "/product/media/audio/ui/NFCSuccess.ogg";
    private static final float GAIN = 0.5f;
    private static final long MAX_PLAY_MS = 5000;
    private static final AudioAttributes ATTRIBUTES = new AudioAttributes.Builder()
            .setUsage(AudioAttributes.USAGE_ASSISTANCE_SONIFICATION)
            .setContentType(AudioAttributes.CONTENT_TYPE_SONIFICATION)
            .build();
    // The system stream is the media volume on the PC (config_single_volume); both are checked in case they part.
    private static final int[] VOLUME_STREAMS = {AudioManager.STREAM_SYSTEM, AudioManager.STREAM_MUSIC};
    private static final String BOOT_ID = "/proc/sys/kernel/random/boot_id";
    private static final String PREFS = "startup_sound";
    private static final String KEY_BOOT_ID = "played_boot_id";

    private StartupSound() {}

    static void playOncePerBoot(Context context) {
        final String bootId = readBootId();
        final SharedPreferences prefs = context.createDeviceProtectedStorageContext()
                .getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        if (!bootId.isEmpty() && bootId.equals(prefs.getString(KEY_BOOT_ID, null))) {
            return;
        }
        prefs.edit().putString(KEY_BOOT_ID, bootId).commit();
        if (!isWanted(context)) {
            Log.i(TAG, "Not wanted (" + SETTING + ", screen reader)");
            return;
        }
        if (isMuted(context)) {
            Log.i(TAG, "Volume muted");
            return;
        }
        if (!new File(SOUND).isFile()) {
            Log.w(TAG, SOUND + " is missing");
            return;
        }
        play();
    }

    private static boolean isWanted(Context context) {
        final int mode = Settings.Global.getInt(context.getContentResolver(), SETTING, MODE_AUTO);
        return mode == MODE_ON || (mode == MODE_AUTO && ScreenReaderUsers.isAnyOn(context));
    }

    private static boolean isMuted(Context context) {
        final AudioManager audio = context.getSystemService(AudioManager.class);
        return audio.isMasterMute() || Arrays.stream(VOLUME_STREAMS)
                .anyMatch(stream -> audio.isStreamMute(stream) || audio.getStreamVolume(stream) == 0);
    }

    // Blocks until the sound ends: the caller holds the broadcast open so the process lives that long. The player's
    // callbacks arrive on the main thread, which is free.
    private static void play() {
        final CountDownLatch done = new CountDownLatch(1);
        final MediaPlayer player = new MediaPlayer();
        try {
            player.setAudioAttributes(ATTRIBUTES);
            player.setDataSource(SOUND);
            player.setVolume(GAIN, GAIN);
            player.setOnCompletionListener(p -> done.countDown());
            player.setOnErrorListener((p, what, extra) -> {
                done.countDown();
                return true;
            });
            player.prepare();
            player.start();
            Log.i(TAG, "Playing");
            done.await(MAX_PLAY_MS, TimeUnit.MILLISECONDS);
        } catch (IOException | IllegalStateException e) {
            Log.w(TAG, "Cannot play " + SOUND, e);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        } finally {
            player.release();
        }
    }

    private static String readBootId() {
        try {
            return new String(Files.readAllBytes(Paths.get(BOOT_ID)), StandardCharsets.US_ASCII).trim();
        } catch (IOException e) {
            return "";
        }
    }
}
