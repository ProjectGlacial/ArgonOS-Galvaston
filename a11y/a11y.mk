# The microG edition's screen reader (BackTalk) and speech engine (eSpeak NG). Inherited by device.mk.
# The APKs are upstream's, never in git: a11y/fetch_a11y.sh puts them, with their Android.bp, in the local
# vendor/pc-a11y-local. Without that folder the build has neither app (and no shortcut target to match).
# The Google apps edition hides both (addons/make_addon.py GAPPS_HIDDEN) and keeps TalkBack and Google's
# voice; its overlay-config.xml leaves PcBackTalkFrameworkOverlay off.
#
# eSpeak NG: its manifest asks Android to unpack the JNI library (extractNativeLibs=true) and android_app_import
# never does, so fetch_a11y.sh pulls libttsespeak.so out of the APK and it is copied to where a system app's
# libraries live. Its voice data (espeak-ng-data) goes to every person's storage from init, as root, by
# pc-espeak-voices.sh (no activity: none may start in the headless system user); fetch_a11y.sh makes the tar and the
# version it copies from. PcPreferredApps (editions/PcPreferredApps, SpeechEngine) sets tts_default_synth when
# nothing was chosen. Without the data or the library the engine is mute.
# Without that setting Android would pick the highest ranked engine of the system image anyway, and in the
# microG edition eSpeak NG is the only one.

PC_A11Y_DIR := vendor/pc-a11y-local

ifneq ($(wildcard $(PC_A11Y_DIR)/Android.bp),)
PRODUCT_PACKAGES += \
    PcBackTalk \
    PcEspeak

PRODUCT_COPY_FILES += \
    $(PC_A11Y_DIR)/libttsespeak-x86_64.so:$(TARGET_COPY_OUT_PRODUCT)/app/PcEspeak/lib/x86_64/libttsespeak.so

ifneq ($(wildcard $(PC_A11Y_DIR)/espeak-ng-data.tar),)
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/a11y/pc-espeak-voices.sh:$(TARGET_COPY_OUT_PRODUCT)/bin/pc-espeak-voices.sh \
    device/pc/pc_x86_64/a11y/pc-espeak-voices.rc:$(TARGET_COPY_OUT_PRODUCT)/etc/init/pc-espeak-voices.rc \
    $(PC_A11Y_DIR)/espeak-ng-data.tar:$(TARGET_COPY_OUT_PRODUCT)/etc/pc-espeak/espeak-ng-data.tar \
    $(PC_A11Y_DIR)/espeak-ng-data.version:$(TARGET_COPY_OUT_PRODUCT)/etc/pc-espeak/espeak-ng-data.version
endif
endif

# Always built: editions/overlay-config.xml names it, and every overlay it names must be in /system/overlay.
PRODUCT_PACKAGES += PcBackTalkFrameworkOverlay
