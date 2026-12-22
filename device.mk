# Hardware-independent pieces of the PC build. Drivers, HALs and init come in later steps.
PRODUCT_CHARACTERISTICS := desktop
PRODUCT_USE_DYNAMIC_PARTITION_SIZE := true

PRODUCT_SYSTEM_PROPERTIES += \
    ro.argon.edition=Galveston \
    ro.lineage.display.version=ArgonOS-Galveston

# Soong analysis reads every Android.bp in the tree; skipping other platforms' trees keeps it within
# a 32 GB machine. Nothing a PC build needs lives here.
PRODUCT_SOURCE_ROOT_DIRS += \
    -device/google_car \
    -device/qcom \
    -hardware/broadcom \
    -hardware/knowles \
    -hardware/nxp \
    -hardware/qcom \
    -hardware/qcom-caf \
    -hardware/samsung \
    -hardware/synaptics \
    -hardware/telink \
    -hardware/ti \
    -kernel/pc \
    -vendor/codeaurora \
    -vendor/qcom

# Graphics: Mesa GLES/Vulkan, minigbm gralloc on Mesa's GBM (any Mesa GPU), drm_hwcomposer.
PRODUCT_PACKAGES += \
    libEGL_mesa \
    libGLESv1_CM_mesa \
    libGLESv2_mesa \
    libgallium_dri \
    libgbm_mesa \
    dri_gbm \
    libgbm_mesa_wrapper \
    vulkan.radeon \
    vulkan.intel \
    vulkan.intel_hasvk \
    vulkan.nouveau \
    vulkan.virtio \
    iHD_drv_video \
    i965_drv_video \
    vainfo \
    pc_radeonsi_drv_video \
    pc_r600_drv_video \
    pc_nouveau_drv_video \
    pc_virtio_gpu_drv_video \
    amdgpu.ids \
    android.hardware.graphics.allocator-service.minigbm_gbm_mesa \
    mapper.minigbm_gbm_mesa \
    android.hardware.composer.hwc3-service.drm

PRODUCT_VENDOR_PROPERTIES += \
    ro.hardware.egl=mesa \
    ro.opengles.version=196610

# Without a 3D GPU every process that draws runs llvmpipe, which compiles shaders to code in memory and
# executes it (execmem). Apps and zygote may already; this lets system_server do it too, and
# sepolicy/private/surfaceflinger.te and bootanim.te let SurfaceFlinger and the boot animation (#358).
PRODUCT_REQUIRES_INSECURE_EXECMEM_FOR_SWIFTSHADER := true

# OpenGL on NVIDIA from Turing to Ada stays on nouveau's own driver: Mesa's loader would pick Zink on NVK
# there, which no NVIDIA card has run on Android yet. Blackwell gets Zink anyway (nouveau's OpenGL stops at
# Ada). Mesa reads NOUVEAU_USE_ZINK from debug.mesa.nouveau.use.zink, which apps can read; to try Zink:
# setprop debug.mesa.nouveau.use.zink true, then restart the framework (until the next boot).
PRODUCT_VENDOR_PROPERTIES += debug.mesa.nouveau.use.zink=false

# apexd waits 1 s for each APEX's device-mapper node, which ueventd creates. On a laptop with many devices
# (Dell Latitude 7420: Wi-Fi, LTE modem, Thunderbolt, webcam, sensors) ueventd is still loading modules one
# after another for over a second, the wait runs out, 27 APEXes stay inactive, the tethering one among them,
# and init restarts the PC with "netbpfload-missing" (#94, #118). 10 s only matters when the node is late.
PRODUCT_VENDOR_PROPERTIES += apexd.config.dm_create.timeout=10000

# Media codecs through the AIDL Codec2 HAL, the only one the media.swcodec APEX registers. The framework
# picks HIDL unless told otherwise, finds no store, and is left with the in-process AAC decoder: no video
# decoder at all (YouTube: "There was a problem while playing").
PRODUCT_VENDOR_PROPERTIES += media.c2.hal.selection=aidl
# Video on the GPU's video engine (codec2/): the service lists what the GPU's driver does, next to the
# software codecs.
PRODUCT_PACKAGES += android.hardware.media.c2-service.pc
# An encoder's input surface (screen recording, recording video) without OMX, as Cuttlefish has it: with no
# value the framework asks OMX for it, which is not here, and the recording app crashes.
PRODUCT_VENDOR_PROPERTIES += debug.stagefright.c2inputsurface=-1
# Syscalls Mesa makes when minigbm loads it into media.swcodec to allocate a decoder's surface buffers.
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/seccomp_policy/mediaswcodec.policy:$(TARGET_COPY_OUT_VENDOR)/etc/seccomp_policy/mediaswcodec.policy

# drm_hwcomposer: only the primary and cursor planes. "panel" (overlay planes on the PC's own panel) is
# off again: on an AMD DCN 3.5 panel with Panel Replay the planner offered more planes than the display
# core accepts and the machine hung or reset (#351, 20261215-1116). With overlay planes the taskbar of a
# second monitor (AMD Renoir) also vanished whenever the screen stood still. drm_hwcomposer now keeps to
# amdgpu's 4 planes per screen and backs off refused layouts; "panel" comes back only after tests on AMD
# DCN 2.1 and 3.5 (setprop vendor.hwc.drm.use_overlay_planes panel tries it without a new build).
PRODUCT_VENDOR_PROPERTIES += ro.vendor.hwc.use_overlay_planes=0

# Vulkan features. pc-drivers.sh lays pc-no-vulkan.xml over them without a Vulkan GPU.
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.vulkan.level-1.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.level.xml \
    frameworks/native/data/etc/android.hardware.vulkan.version-1_3.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.version.xml \
    frameworks/native/data/etc/android.software.opengles.deqp.level-latest.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.opengles.deqp.level.xml \
    device/pc/pc_x86_64/vulkan/pc-no-vulkan.xml:$(TARGET_COPY_OUT_VENDOR)/etc/pc-no-vulkan.xml

# Boot: androidboot.hardware=pc
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/rootdir/init.pc.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.pc.rc \
    device/pc/pc_x86_64/rootdir/pc-bootlog.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-bootlog.sh \
    device/pc/pc_x86_64/rootdir/device_state_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/devicestate/device_state_configuration.xml \
    device/pc/pc_x86_64/rootdir/fstab.pc:$(TARGET_COPY_OUT_VENDOR)/etc/fstab.pc \
    device/pc/pc_x86_64/rootdir/fstab.zram.auto:$(TARGET_COPY_OUT_VENDOR)/etc/fstab.zram.auto \
    device/pc/pc_x86_64/rootdir/fstab.zram.25:$(TARGET_COPY_OUT_VENDOR)/etc/fstab.zram.25 \
    device/pc/pc_x86_64/rootdir/fstab.zram.50:$(TARGET_COPY_OUT_VENDOR)/etc/fstab.zram.50 \
    device/pc/pc_x86_64/rootdir/init.pc.tuning.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/init.pc.tuning.rc \
    device/pc/pc_x86_64/rootdir/ueventd.rc:$(TARGET_COPY_OUT_VENDOR)/etc/ueventd.rc \
    device/pc/pc_x86_64/rootdir/pc-modprobe.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-modprobe.sh \
    device/pc/pc_x86_64/rootdir/pc-drivers.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-drivers.sh \
    device/pc/pc_x86_64/rootdir/pc-gpu-power.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-gpu-power.sh \
    device/pc/pc_x86_64/rootdir/pc-slow-modules.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-slow-modules.sh \
    device/pc/pc_x86_64/rootdir/pc-tablet.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-tablet.sh \
    device/pc/pc_x86_64/rootdir/pc-camera.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-camera.sh \
    device/pc/pc_x86_64/rootdir/pc-crypto.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-crypto.sh \
    device/pc/pc_x86_64/rootdir/pc-facetimehd.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-facetimehd.sh \
    device/pc/pc_x86_64/rootdir/pc-facetimehd-firmware.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-facetimehd-firmware.sh \
    device/pc/pc_x86_64/camera/facetimehd-firmware-README.txt:$(TARGET_COPY_OUT_VENDOR)/firmware/facetimehd/README.txt \
    device/pc/pc_x86_64/rootdir/pc-wakeup.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-wakeup.sh \
    device/pc/pc_x86_64/rootdir/pc-audio.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-audio.sh \
    device/pc/pc_x86_64/rootdir/pc-headless-apps.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-headless-apps.sh \
    device/pc/pc_x86_64/rootdir/pc-clock-data.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-clock-data.sh \
    device/pc/pc_x86_64/rootdir/excluded-input-devices.xml:$(TARGET_COPY_OUT_VENDOR)/etc/excluded-input-devices.xml

# Settings > System > KernelSU: init keeps /metadata/pc-ksu.off for pc-init (a system rc file, its commands run as init).
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/rootdir/pc-ksu.rc:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/init/pc-ksu.rc

# /vendor/etc/fstab.zram.custom -> /data/vendor/fstab.zram.custom, the size picked in Settings (#326,
# rootdir/Android.bp, init.pc.tuning.rc).
PRODUCT_PACKAGES += pc_fstab_zram_custom

# X11 for every Linux container (pc-containerd mounts it at /run/pc-x11): Xwayland, xwayland-satellite,
# xkbcomp and dbus-daemon with their own libraries, built by packages/apps/PcWayland/x11/build_bundle.sh.
PC_X11_BUNDLE ?= out/pc-x11
PC_X11_FILES := $(shell cd $(PC_X11_BUNDLE) 2>/dev/null && find . -type f -printf '%P\n' | grep -v '[: ]')
PRODUCT_COPY_FILES += \
    $(foreach f,$(PC_X11_FILES),$(PC_X11_BUNDLE)/$(f):$(TARGET_COPY_OUT_SYSTEM_EXT)/pc-x11/$(f))

# Firmware for GPUs, Wi-Fi, Bluetooth and the rest (the kernel loads the .xz/.zst files as they are).
# PC_FIRMWARE_DIR: a linux-firmware tree inside the source tree (kernel/stage_firmware.sh copies the host's).
# Its symlinks go in as symlinks, through the install_symlink modules stage_firmware.sh writes to the tree's
# Android.bp (pc_firmware_links). Copied, a link to a file was a second copy of it (437 MB of linux-firmware),
# and a link to a folder came out as an empty file: the GSP firmware of most NVIDIA GPUs from Turing on
# (nvidia/ga106/gsp -> ../ga102/gsp) and Intel's sof-ace-tplg were missing (#257). A tree without that
# Android.bp (staged before it existed) still gets its links to files as copies.
# The links to folders also need patches/build/make: build_image.py turned them into empty folders while
# copying the staging dir, so nvidia/ad103-ad107 and the ga10x/tu10x gsp links were still empty in system.img (#424).
PC_FIRMWARE_DIR ?= vendor/pc/firmware
PC_FIRMWARE_LINKS_BP := $(wildcard $(PC_FIRMWARE_DIR)/Android.bp)
PC_FIRMWARE_FILES := $(shell cd $(PC_FIRMWARE_DIR) 2>/dev/null && \
    find . $(if $(PC_FIRMWARE_LINKS_BP),-type f -not -path ./Android.bp,-xtype f) -printf '%P\n' | grep -v '[: ]')
# Firmware linux-firmware does not have, kept in this repo, named after the one board it is for (#294):
# - brcm/brcmfmac43455-sdio.mobiledemand-flex10a.txt: the NVRAM of the Flex10A's BCM43455 SDIO Wi-Fi (the NVRAM
#   of the Minix Neo Z83-4, Atom Z8350, Ampak AP6255, 37.4 MHz crystal, with no fixed MAC address). Without
#   one brcmfmac stops with "HT Avail timeout". kernel/patches/0040 gives the board that name.
# - brcm/BCM4345C0.mobiledemand-flex10a.hcd: the Bluetooth patch of its BCM4345C0. kernel/patches/0041 gives btbcm
#   the same name from the DMI.
PRODUCT_COPY_FILES += \
    $(foreach f,$(PC_FIRMWARE_FILES),$(PC_FIRMWARE_DIR)/$(f):$(TARGET_COPY_OUT_VENDOR)/firmware/$(f)) \
    device/pc/pc_x86_64/wifi/firmware/brcmfmac43455-sdio.mobiledemand-flex10a.txt:$(TARGET_COPY_OUT_VENDOR)/firmware/brcm/brcmfmac43455-sdio.mobiledemand-flex10a.txt \
    device/pc/pc_x86_64/bluetooth/firmware/BCM4345C0.mobiledemand-flex10a.hcd:$(TARGET_COPY_OUT_VENDOR)/firmware/brcm/BCM4345C0.mobiledemand-flex10a.hcd \
    device/pc/pc_x86_64/bluetooth/firmware/LICENCE.cypress:$(TARGET_COPY_OUT_VENDOR)/etc/licenses/cypress-bt/LICENCE.cypress
PRODUCT_PACKAGES += $(if $(PC_FIRMWARE_LINKS_BP),pc_firmware_links)

# Bluetooth patches that are not ours to ship (Broadcom's WIDCOMM license forbids redistribution): pc-bt-firmware.sh
# downloads them on the PC and binds each over an empty placeholder here, where the kernel looks. One placeholder per
# line of the script's table (#322: BCM4356A2, USB 0a5c:6420).
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/rootdir/pc-bt-firmware.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-bt-firmware.sh \
    device/pc/pc_x86_64/bluetooth/firmware/placeholder/BCM4356A2-0a5c-6420.hcd:$(TARGET_COPY_OUT_VENDOR)/firmware/brcm/BCM4356A2-0a5c-6420.hcd

# The Mobile Demand Flex10A's touchscreen firmware (#294) is made from the maker's own driver package, so it is not shipped:
# pc-touch-firmware.sh downloads and converts it on that PC and binds it over this empty placeholder.
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/rootdir/pc-touch-firmware.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-touch-firmware.sh \
    device/pc/pc_x86_64/touch/firmware/placeholder/gsl3680-mobiledemand-flex10a.fw:$(TARGET_COPY_OUT_VENDOR)/firmware/silead/gsl3680-mobiledemand-flex10a.fw

# The firmware of a ChromeOS laptop's Integrated Sensor Hub (#448) comes with ChromeOS: pc-ish-firmware.sh downloads the file
# the ISH asks for (intel/<board>_ish.bin) and binds it over an empty placeholder here, one per line of the script's table.
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/rootdir/pc-ish-firmware.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-ish-firmware.sh \
    device/pc/pc_x86_64/ish/firmware/placeholder/drallion_ish.bin:$(TARGET_COPY_OUT_VENDOR)/firmware/intel/drallion_ish.bin

# Firmware for Broadcom Wi-Fi cards b43 drives (#367) is not ours to ship either: pc-b43-firmware.sh downloads Broadcom's
# driver on a PC with such a card, cuts the firmware out of it as b43-fwcutter does and binds it over
# /vendor/firmware/b43 (the folder kernel/stage_firmware.sh fills with the open OpenFWWF files).
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/rootdir/pc-b43-firmware.sh:$(TARGET_COPY_OUT_VENDOR)/bin/pc-b43-firmware.sh

# Broadcom's wl (kernel/build_wl.sh) comes with a license that has to accompany every copy of it.
PC_KERNEL_OUT ?= out/kernel-pc
PC_WL_LICENSE := $(firstword $(wildcard $(PC_KERNEL_OUT)/modules-install/lib/modules/*/extra/wl-LICENSE.txt))
PRODUCT_COPY_FILES += $(if $(PC_WL_LICENSE),$(PC_WL_LICENSE):$(TARGET_COPY_OUT_VENDOR)/etc/licenses/broadcom-wl/LICENSE.txt)

# A PC: device type, a touchscreen with multi-touch, Ethernet, USB host, freeform windows. The touchscreen
# is declared on every PC, with one or not: games that require multi-touch (Brawl Stars, #119) are
# "not supported" in the Play Store without it, and the key mapper plays their touches from the keyboard
# and mouse. The file also declares faketouch, the pointer standing in for touch.
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/pc_core_hardware.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/pc_core_hardware.xml \
    frameworks/native/data/etc/android.hardware.touchscreen.multitouch.jazzhand.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.touchscreen.multitouch.jazzhand.xml \
    frameworks/native/data/etc/android.hardware.ethernet.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.ethernet.xml \
    frameworks/native/data/etc/android.hardware.usb.host.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.usb.host.xml \
    frameworks/native/data/etc/android.software.freeform_window_management.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.freeform_window_management.xml

# The feature Google's desktop apps require, as a Googlebook declares it (Chrome for desktop has
# uses-feature com.google.desktop.gms): the Play Store, or the Aurora Store on microG, then offers and
# updates the desktop Chrome instead of the phone one.
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/rootdir/pc-desktop-gms.xml:$(TARGET_COPY_OUT_PRODUCT)/etc/permissions/pc-desktop-gms.xml

# Boot log: the live log as a terminal instead of the boot animation (bootlog/, pc-bootlog.rc).
PRODUCT_PACKAGES += pc-bootlog pc-prepare

# Base HALs (software implementations from AOSP, as on the x86 emulators).
PRODUCT_PACKAGES += \
    hwservicemanager \
    android.hidl.allocator@1.0-service \
    sh_vendor \
    toybox_vendor \
    com.android.hardware.gatekeeper.nonsecure \
    android.hardware.security.keymint-service \
    com.android.hardware.authsecret \
    android.hardware.health-service.pc \
    android.hardware.health.storage-service.default \
    com.android.hardware.thermal \
    android.hardware.drm-service-lazy.clearkey \
    vulkan.pc \
    pc-vulkan-probe

# curl: pc-facetimehd-firmware.sh downloads the FaceTime HD camera's firmware from Apple with range requests,
# pc-bt-firmware.sh the Bluetooth patches and pc-b43-firmware.sh Broadcom's driver for b43.
PRODUCT_PACKAGES += curl
# xz for pc-facetimehd-firmware.sh (toybox has none): xzcat/
PRODUCT_PACKAGES += pc-xzcat

# SurfaceFlinger's client target in BGRA_8888 (DRM ARGB8888): every KMS driver scans it out, while
# virtio-gpu (QEMU/KVM) refuses RGBA_8888 framebuffers and the screen stays black.
PRODUCT_VENDOR_PROPERTIES += ro.surface_flinger.default_composition_pixel_format=5

# Background blur (#248): SurfaceFlinger blurs behind translucent windows and WindowManager turns on
# window blurs, so the PC's shade panels, taskbar, app library and Overview get frosted backgrounds.
# Settings > System > Taskbar > Transparency and blur (pc_ui_blur) turns them off; Allow window-level
# blurs, Reduce transparency and battery saver do too.
PRODUCT_VENDOR_PROPERTIES += ro.surface_flinger.supports_background_blur=1

# Java heap: without dalvik.vm.heap* every process, system_server too, is capped at 16 MB. PC values:
# 384 MB for an app, 512 MB for one that asks for a large heap. No more: ART's compacting GC reserves
# twice the heap size, and the 32-bit zygote cannot map 2 GB.
PRODUCT_VENDOR_PROPERTIES += \
    dalvik.vm.heapstartsize=16m \
    dalvik.vm.heapgrowthlimit=384m \
    dalvik.vm.heapsize=512m \
    dalvik.vm.heaptargetutilization=0.75 \
    dalvik.vm.heapminfree=2m \
    dalvik.vm.heapmaxfree=16m

# Shared memory through memfd: the kernel has no ashmem driver (gone from mainline Linux), and
# Android only picks memfd by itself for vendor API 202604+ and apps targeting SDK 37+. Without it
# older apps crash sharing a bitmap (the browser, F-Droid).
PRODUCT_VENDOR_PROPERTIES += sys.use_memfd=true

# Brightness: the display's backlight (lights/).
PRODUCT_PACKAGES += android.hardware.lights-service.pc
# Sensors from the kernel's IIO devices (sensors/): the accelerometer turns the screen with
# Auto-rotate on tablets and convertibles, the light sensor feeds adaptive brightness. A PC without
# them lists no sensors, as before.
PRODUCT_PACKAGES += android.hardware.sensors-service.pc

# Mobile data and GPS of a laptop's built-in WWAN modem (modem/): pc-modemd owns the modem (MBIM data session,
# GNSS engine), the GNSS HAL turns its NMEA into locations, PcModem gives Android the network on wwan0.
# The GPS feature is declared for every PC: the HAL answers with no fix when there is no modem.
PRODUCT_PACKAGES += \
    pc-modemd \
    android.hardware.gnss-service.pc \
    PcModem
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.location.gps.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.location.gps.xml

# Power (power/): profiles, device power saving on battery and the charge limit, our IPower. It
# replaces AOSP's example APEX (com.android.hardware.power), whose IPower did nothing and whose
# IPowerStats only reported made-up rails (a modem, a GPU); a PC has no power rails to read.
PRODUCT_PACKAGES += android.hardware.power-service.pc

# Audio: AOSP's AIDL audio HAL over ALSA (HDA and USB), effects and policy.
PRODUCT_PACKAGES += \
    com.android.hardware.audio \
    android.hardware.audio.parameter_parser.example_service \
    pc-mixer
PRODUCT_SYSTEM_EXT_PROPERTIES += ro.audio.ihaladaptervendorextension_enabled=true
# Each direction keeps its own USB audio device (UsbAlsaManager's multi-device mode): a USB DAC stays the
# output when an input-only device (a USB microphone, a TV remote's voice search) is plugged in after it. In
# the default mode the last USB audio device plugged in was the only one, both ways, and the DAC was gone
# from the outputs (#335).
PRODUCT_VENDOR_PROPERTIES += ro.audio.multi_usb_mode=true

# WebView: 64-bit renderers for 64-bit apps. The prebuilt WebView asks for a 32-bit primary ABI
# (use32bitAbi), and on x86 Chromium's 32-bit renderer sandbox kills the renderer on bionic's direct
# shutdown syscall: Jelly crashed when a YouTube video started (frameworks/base pc, PackageAbiHelperImpl).
PRODUCT_SYSTEM_EXT_PROPERTIES += ro.pm.ignore_32bit_abi_preference=true

# Two screens: the internal display (where the desktop is) paces SurfaceFlinger, not the external one;
# with screens out of phase only the pacesetter's frames reach the screen on time.
PRODUCT_SYSTEM_EXT_PROPERTIES += ro.surface_flinger.pacesetter_prefers_internal=true

# No touch boost. SurfaceFlinger's touch timer (200 ms by default) forces the highest refresh rate on every
# touch event; a 24 fps video that had put the panel at 47.97 Hz switched back to 59.96 Hz on each touch and
# the screen blacked out for a moment during the mode change (#174). A mouse sends no touch hint.
PRODUCT_SYSTEM_EXT_PROPERTIES += ro.surface_flinger.set_touch_timer_ms=0

# Same as frameworks/av's audio_policy_config_vendor_1.mk, minus its USB policy file: audio/ carries our own
# (the AOSP one plus a bit-perfect mix port for USB DACs, #317) and both install the same vendor/etc file.
$(call soong_config_set_bool,frameworks_av,use_aosp_audio_effects_config,true)
$(call soong_config_set_bool,frameworks_av,use_aosp_audio_policy_volumes,true)
$(call soong_config_set_bool,frameworks_av,use_aosp_default_volume_tables,true)
$(call soong_config_set_bool,frameworks_av,use_aosp_r_submix_audio_policy_configuration,true)
$(call soong_config_set_bool,frameworks_av,use_aosp_surround_sound_configuration_5_0,true)
PRODUCT_PACKAGES += \
    aosp_audio_effects.xml \
    aosp_audio_policy_volumes.xml \
    aosp_default_volume_tables.xml \
    aosp_r_submix_audio_policy_configuration.xml \
    aosp_surround_sound_configuration_5_0.xml
$(call inherit-product, hardware/interfaces/audio/aidl/default/audio_effects.mk)
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/audio/audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_configuration.xml \
    device/pc/pc_x86_64/audio/primary_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/primary_audio_policy_configuration.xml \
    device/pc/pc_x86_64/audio/usb_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/usb_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/bluetooth_with_le_audio_policy_configuration_7_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/bluetooth_with_le_audio_policy_configuration_7_0.xml

# Wi-Fi (nl80211, no vendor HAL) and Bluetooth (HCI user channel on any controller).
PRODUCT_PACKAGES += \
    wpa_supplicant \
    hostapd \
    pc-radios.sh \
    pc-radio-keys \
    pc-usb-modeswitch \
    pc-oled.sh \
    android.hardware.bluetooth-service.default
# Brightness of the Samsung Galaxy Book 12's OLED panel (lights/pc-oled.sh): the tool is our fork of Teetoow's
# (external/SamsungGalaxyBook12, patches/apply.sh adds its Android.bp), built when that project is in the tree.
ifneq ($(wildcard external/SamsungGalaxyBook12/Android.bp),)
PRODUCT_PACKAGES += pc-oled-brightness
endif
PRODUCT_VENDOR_PROPERTIES += \
    wifi.interface=wlan0 \
    wifi.direct.interface=p2p-dev-wlan0
# Qualcomm Rome controllers (QCA6174/QCA9377) answer the Android vendor capabilities query as if they did
# APCF scan filtering; the stack then sends 0xfd57, gets an answer with another opcode and aborts, so
# Bluetooth crashed in a loop (#146). A PC has no use for the phone-only vendor commands: the stack skips them.
# Bluetooth starts only the profiles a device turns on: with none set it ran GATT and hearing aids
# only, so headphones paired but never played (no A2DP or HFP) and keyboards and mice never connected
# (no HID host). A PC's profiles; LE Audio stays off, as no controller here does it reliably. Class of
# device: a laptop computer with networking, capturing, object transfer and audio.
PRODUCT_VENDOR_PROPERTIES += \
    bluetooth.device.class_of_device=58,1,12 \
    bluetooth.core.le.vendor_capabilities.enabled=false \
    bluetooth.profile.a2dp.source.enabled=true \
    bluetooth.profile.avrcp.target.enabled=true \
    bluetooth.profile.hfp.ag.enabled=true \
    bluetooth.profile.hid.host.enabled=true \
    bluetooth.profile.gatt.enabled=true \
    bluetooth.profile.opp.enabled=true \
    bluetooth.profile.pan.panu.enabled=true \
    bluetooth.profile.pan.nap.enabled=true \
    bluetooth.profile.bap.broadcast.assist.enabled=false \
    bluetooth.profile.bap.unicast.client.enabled=false \
    bluetooth.profile.bas.client.enabled=false \
    bluetooth.profile.ccp.server.enabled=false \
    bluetooth.profile.csip.set_coordinator.enabled=false \
    bluetooth.profile.hap.client.enabled=false \
    bluetooth.profile.vcp.controller.enabled=false
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/wifi/wpa_supplicant.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant.conf \
    device/pc/pc_x86_64/wifi/wpa_supplicant_overlay.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant_overlay.conf \
    frameworks/native/data/etc/android.hardware.wifi.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.xml \
    frameworks/native/data/etc/android.hardware.bluetooth.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth.xml \
    frameworks/native/data/etc/android.hardware.bluetooth_le.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth_le.xml

# Touch input configuration (touch/idc): libgestures reads gestureProp.* from the device's IDC file,
# and QEMU's absolute pointing devices (usb-tablet, virtio-tablet-pci) become touch screens through
# touch.emulateTouch (patches/frameworks/native). Install the QEMU file under every name Android can
# see: the current and old USB product names, the virtio name, and the virtio vendor/product ID
# (Vendor/Product alone cannot name the USB tablet: QEMU's mouse, tablet and keyboard share
# 0627:0001).
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/touch/idc/Vendor_04f3_Product_009a.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Vendor_04f3_Product_009a.idc \
    device/pc/pc_x86_64/touch/idc/Vendor_04f3_Product_0094.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Vendor_04f3_Product_0094.idc \
    device/pc/pc_x86_64/touch/idc/ALPS_semi_MT.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Vendor_0002_Product_0008_Version_0300.idc \
    device/pc/pc_x86_64/touch/idc/ALPS_semi_MT.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Vendor_0002_Product_0008_Version_0310.idc \
    device/pc/pc_x86_64/touch/idc/ALPS_semi_MT.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Vendor_0002_Product_0008_Version_0400.idc \
    device/pc/pc_x86_64/touch/idc/ALPS_semi_MT.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Vendor_0002_Product_0008_Version_0500.idc \
    device/pc/pc_x86_64/touch/idc/Vendor_3175_Product_a001.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Vendor_3175_Product_a001.idc \
    device/pc/pc_x86_64/touch/idc/Vendor_0a5c_Product_4502.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Vendor_0a5c_Product_4502.idc \
    device/pc/pc_x86_64/touch/idc/QEMU_Tablet.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/QEMU_USB_Tablet.idc \
    device/pc/pc_x86_64/touch/idc/QEMU_Tablet.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/QEMU_QEMU_USB_Tablet.idc \
    device/pc/pc_x86_64/touch/idc/QEMU_Tablet.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/QEMU_Virtio_Tablet.idc \
    device/pc/pc_x86_64/touch/idc/QEMU_Tablet.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Vendor_0627_Product_0003.idc

# Built-in laptop keyboard (i8042): arrow keys do not turn with the display (keyboard/).
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/keyboard/Vendor_0001_Product_0001.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Vendor_0001_Product_0001.idc \
    device/pc/pc_x86_64/keyboard/Vendor_0001_Product_0001_Version_ab83.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Vendor_0001_Product_0001_Version_ab83.idc
# Its laptop keys (brightness, microphone mute) named from systemd's keyboard hwdb at boot (keyboard/pc-keymap.c).
PRODUCT_PACKAGES += pc-keymap
# Built-in controller of the Lenovo Legion Go 2 (xpad, 17ef:61eb): triggers and right stick on the axes
# Android expects (gamepad/).
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/gamepad/Vendor_17ef_Product_61eb_Version_0100.kl:$(TARGET_COPY_OUT_VENDOR)/usr/keylayout/Vendor_17ef_Product_61eb_Version_0100.kl
# Keyboard backlight of MacBooks with applesmc (touch/idc/apple-kbd-backlight.idc): the internal USB keyboards
# of the 2007-2015 models are the product ids 0223-0264 of Apple (ANSI, ISO and JIS of each generation).
APPLE_KBD_PRODUCTS := 0223 0224 0225 0230 0231 0232 0236 0237 0238 023f 0240 0241 0242 0243 0244 \
    0245 0246 0247 0249 024a 024b 024c 024d 024e 0252 0253 0254 0258 0259 025a 0262 0263 0264 \
    0272 0273 0274 0290 0291 0292
PRODUCT_COPY_FILES += $(foreach id,$(APPLE_KBD_PRODUCTS),\
    device/pc/pc_x86_64/touch/idc/apple-kbd-backlight.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Vendor_05ac_Product_$(id).idc)

# Touch screens and pens of Surface devices with Intel IPTS: iptsd (external/iptsd, our fork of
# linux-surface's) turns the raw data of the kernel's IPTS and ITHC drivers into touches through uinput.
# pc-iptsd.sh finds the touch screen's hidraw node at boot (touch/); other PCs skip it.
PRODUCT_PACKAGES += \
    pc-iptsd.sh \
    pc-iptsd.rc \
    iptsd \
    iptsd-check-device \
    iptsd.conf \
    iptsd-presets

# The Surface Go 2's Type Cover touchpad back in touchpad mode when it is left as a mouse (touch/pc-typecover.sh,
# #238); other PCs skip it.
PRODUCT_PACKAGES += \
    pc-typecover.sh \
    pc-typecover.rc

# Cameras: USB webcams through the external camera HAL.
PRODUCT_PACKAGES += android.hardware.camera.provider-V1-external-service
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/camera/external_camera_config.xml:$(TARGET_COPY_OUT_VENDOR)/etc/external_camera_config.xml \
    device/pc/pc_x86_64/camera/external_camera_config_portrait_panel.xml:$(TARGET_COPY_OUT_VENDOR)/etc/external_camera_config_portrait_panel.xml \
    device/pc/pc_x86_64/camera/media_profiles_V1_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_V1_0.xml \
    frameworks/native/data/etc/android.hardware.camera.external.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.external.xml

# Cameras behind an Intel IPU6 (#130) or IPU3 (#426): libcamera's camera HAL (BoardConfig.mk builds it with aospext)
# behind LineageOS' AIDL provider for camera HAL modules (ICameraProvider/internal/0), which loads
# camera.<ro.hardware.camera>.so. The IPU3's IPA has no tuning for our sensors and takes uncalibrated.yaml.
# libcamera-cam is libcamera's cam tool, for testing from a root shell with the provider stopped.
ifneq ($(wildcard external/libcamera-upstream/meson.build),)
PRODUCT_PACKAGES += \
    android.hardware.camera.provider-service.lineage \
    camera.libcamera \
    libcamera \
    libcamera-base \
    libcamera-cam \
    ipa_softisp.so \
    ipa_softisp.so.sign \
    softisp_ipa_proxy \
    ipa_ipu3.so \
    ipa_ipu3.so.sign \
    ipu3_ipa_proxy
PRODUCT_VENDOR_PROPERTIES += ro.hardware.camera=libcamera
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/camera/libcamera/configuration.yaml:$(TARGET_COPY_OUT_VENDOR)/etc/libcamera/configuration.yaml \
    device/pc/pc_x86_64/camera/libcamera/ipa/softisp/ov5693.yaml:$(TARGET_COPY_OUT_VENDOR)/etc/libcamera/ipa/softisp/ov5693.yaml \
    device/pc/pc_x86_64/camera/libcamera/ipa/softisp/ov13858.yaml:$(TARGET_COPY_OUT_VENDOR)/etc/libcamera/ipa/softisp/ov13858.yaml \
    external/libcamera-upstream/src/ipa/softisp/data/uncalibrated.yaml:$(TARGET_COPY_OUT_VENDOR)/etc/libcamera/ipa/softisp/uncalibrated.yaml \
    external/libcamera-upstream/src/ipa/ipu3/data/uncalibrated.yaml:$(TARGET_COPY_OUT_VENDOR)/etc/libcamera/ipa/ipu3/uncalibrated.yaml
endif

# Installer, run from the live ISO: the PcInstaller app and its root service (packages/apps/PcInstaller).
PRODUCT_PACKAGES += \
    PcInstaller \
    pc-installd

# Linux terminal: AVF (com.android.virt with crosvm, virtmgr and VmTerminalApp) running non-protected VMs
# on KVM; there is no pKVM on a PC, so no protected VMs and no remote attestation (it needs them).
# pc-hypervisor.sh sets ro.boot.hypervisor.vm.supported when KVM works (init.pc.rc). The terminal is
# turned on in Developer options > Linux development environment.
$(call inherit-product, packages/modules/Virtualization/build/apex/product_packages.mk)
PRODUCT_AVF_REMOTE_ATTESTATION_DISABLED := true
PRODUCT_PACKAGES += \
    pc-hypervisor.sh \
    pc-terminal-default-permissions.xml

# Linux containers, distrobox-like: the Terminal app and its root service pc-containerd
# (packages/apps/PcTerminal). Containers live in /data/linux and share the person's storage.
PRODUCT_PACKAGES += \
    PcTerminal \
    pc-containerd

# Linux apps (packages/apps/PcWayland): the Wayland compositor. Each Linux window is its own Activity and
# each Wayland surface its own SurfaceControl; the launcher entry "Linux apps" holds the containers' apps.
PRODUCT_PACKAGES += \
    PcWayland

# Desktop apps: task manager, diagnostics (also Settings > About hardware rows), key mapper (keyboard and
# mouse as touches in games), text editor, viewer,
# Files (the file manager; DocumentsUI stays the system file picker), the clipboard history behind
# the status bar's clipboard button, Printers & scanners (driverless printing and eSCL scanning; its
# print service replaces AOSP's built-in one) and Disks (partitions, mounting, formatting, health,
# with its root service pc-disksd), and Remote desktop (an RDP server, off until switched on in Settings >
# System).
PRODUCT_PACKAGES += \
    PcClipboard \
    PcTaskManager \
    PcDiagnostics \
    PcKeyMapper \
    PcTextEditor \
    PcViewer \
    PcFiles \
    PcPrint \
    PcDisks \
    PcRemote

# Games (packages/apps/PcGames): the game hub for the controller, with the Android and Linux games, and the
# instant replay (off until switched on in the hub; needs the GPU's H.264 encoder).
PRODUCT_PACKAGES += \
    PcGames

# LineageOS's Recorder (voice notes), from our fork (local_manifest.xml): it comes with LineageOS's phone
# configuration (vendor/lineage/config/common_mobile_full.mk), which this product does not inherit.
PRODUCT_PACKAGES += Recorder

# What differs between the editions in one system image (editions/): the image editor and the file manager's
# quick viewer are PcViewer on microG and Google's Viewer on the Google apps edition, through two pairs of
# overlays in /system/overlay switched by its config.xml (the Google apps edition puts
# overlay-config-google.xml there, addons/make_addon.py). pc-google-apps.xml adds the defaults
# Googlebook's own preferred-apps file leaves to a choice; it sets nothing where Google's apps are missing.
# PcPreferredApps applies the preferred-apps files to people set up before an update brought them, where
# Android would otherwise ask which app to use.
PRODUCT_PACKAGES += \
    PcViewerFrameworkOverlay \
    PcViewerDocumentsUIOverlay \
    PcGoogleViewerFrameworkOverlay \
    PcGoogleViewerDocumentsUIOverlay \
    PcTalkBackFrameworkOverlay \
    PcPreferredApps

PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/editions/overlay-config.xml:$(TARGET_COPY_OUT_SYSTEM_EXT)/overlay/config/config.xml \
    device/pc/pc_x86_64/editions/preferred-apps-pc-google.xml:$(TARGET_COPY_OUT_PRODUCT)/etc/preferred-apps/pc-google-apps.xml

# Ad blocking (packages/apps/PcAdBlock: block lists the person adds, hosts file bound over /system/etc/hosts)
# and root access (packages/apps/PcRoot: the root manager, pc-rootd and su; off until switched on in
# Settings > System > Root access). Their interface is in Settings.
PRODUCT_PACKAGES += \
    PcAdBlock \
    PcRoot
# Network manager (packages/apps/PcNetwork): per-app blocks, bandwidth limits and the connection monitor, in
# Settings > Network & internet and each app's info page.
PRODUCT_PACKAGES += \
    PcNetwork

# CapivaConnect (packages/apps/CapivaConnect): the phone link with the CapivaConnect phone app (KDE Connect
# protocol), and the phone panel of the status bar. On by default for the person's user; switched off in Settings > Connected devices.
PRODUCT_PACKAGES += \
    CapivaConnect

# Mobile mode (frameworks/base docs/pc-mobile-mode.md): the device profiles chosen in Settings > System > Device for
# Play Store, in /product/etc/pc-device-profiles, and the enforce file the marked apps read.
PRODUCT_PACKAGES += \
    pc-device-profile-galaxy_s25 \
    pc-device-profile-googlebook_acer_14 \
    pc-device-profile-googlebook_asus_14 \
    pc-device-profile-googlebook_lenovo_15 \
    pc-device-profile-hw_mate20 \
    pc-device-profile-mi_a1 \
    pc-device-profile-nk_drx \
    pc-device-profile-nothing_p1 \
    pc-device-profile-op_8_pro \
    pc-device-profile-oppo_r17 \
    pc-device-profile-pixel_9a \
    pc-device-profile-pixel_tablet \
    pc-device-profile-poco_f1 \
    pc-device-profile-px_9_fold \
    pc-device-profile-rm_5i \
    pc-device-profile-rm_5_pro \
    pc-device-profile-rm_7 \
    pc-device-profile-rm_note_12_4g \
    pc-device-profile-sm_a13_5g \
    pc-device-profile-sm_f34_5g \
    pc-device-profile-sm_j5_prime \
    pc-device-profile-sm_s20_plus \
    pc-device-profile-sm_s25u \
    pc-device-profile-xm_11a \
    pc-device-profile-xp_5_dual \
    pc-mobile-mode-selinux-enforce

# Settings > Display > Font offers the system's own families (Roboto, Google Sans Flex, Roboto Flex, Source Sans
# Pro, Noto Serif) and these two, OFL, from LineageOS' external/google-fonts. They are in no font family of the
# system: Settings installs the chosen one through FontManager, like a font the person adds.
$(call inherit-product, external/google-fonts/lato/fonts.mk)
$(call inherit-product, external/google-fonts/rubik/fonts.mk)
# Comfortaa (SIL OFL, fonts/Comfortaa-OFL.txt), a variable font: copied, not a Soong module.
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/fonts/Comfortaa-VariableFont_wght.ttf:$(TARGET_COPY_OUT_PRODUCT)/fonts/Comfortaa-VariableFont_wght.ttf

# ARM apps: arm64 through Google's libndk_translation, 32-bit ARM through Intel Houdini (its houdini/ folder,
# which ndk_translation.mk requires). Proprietary, so they live in the local vendor/pc-ndk-local (never pushed):
# builds without it simply have no ARM translation.
$(call inherit-product-if-exists, vendor/pc-ndk-local/ndk_translation.mk)
# The translators' /proc/cpuinfo lists written again at boot with every CPU of the PC (rootdir/pc-arm-cpuinfo.sh,
# #402): with 2 or 4 CPUs there while sysfs shows them all, the cpuinfo library of TensorFlow Lite crashed apps.
ifneq ($(wildcard vendor/pc-ndk-local/ndk_translation.mk),)
PRODUCT_COPY_FILES += \
    device/pc/pc_x86_64/rootdir/pc-arm-cpuinfo.sh:$(TARGET_COPY_OUT_SYSTEM_EXT)/bin/pc-arm-cpuinfo.sh \
    device/pc/pc_x86_64/rootdir/pc-arm-cpuinfo.rc:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/init/pc-arm-cpuinfo.rc
endif

# CapivaRDP, the RDP client (br.com.capivapp.rdpclient), in both editions. Gradle and NDK build, so it comes as
# the owner's signed APK in the local vendor/capivapp (never pushed): builds without it simply lack the app.
$(call inherit-product-if-exists, vendor/capivapp/capivapp.mk)

# Chromium "Android Desktop" as the default browser instead of Jelly. Google's APK is fetched into the local
# vendor/pc-chromium-local by browser/fetch_chromium.sh (never pushed); without it, or without our signing key
# (PC_CHROMIUM_CERT), the build keeps Jelly.
$(call inherit-product, device/pc/pc_x86_64/browser/chromium.mk)

# BackTalk (screen reader, the Ctrl+Alt+Z target) and eSpeak NG (speech engine) in the microG edition; the
# Google apps edition hides them and keeps TalkBack and Google's voice. Upstream APKs fetched by
# a11y/fetch_a11y.sh into the local vendor/pc-a11y-local (never pushed); without it the build has neither.
$(call inherit-product, device/pc/pc_x86_64/a11y/a11y.mk)
