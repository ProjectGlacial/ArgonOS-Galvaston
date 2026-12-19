TARGET_CPU_ABI := x86_64
TARGET_ARCH := x86_64
TARGET_ARCH_VARIANT := x86_64
TARGET_2ND_CPU_ABI := x86
TARGET_2ND_ARCH := x86
TARGET_2ND_ARCH_VARIANT := x86_64

TARGET_BOARD_PLATFORM := pc
TARGET_NO_BOOTLOADER := true
# The kernel and initrd live in the install folder next to the system, loaded by GRUB.
TARGET_NO_KERNEL := true
TARGET_NO_RECOVERY := true

# One image: the install folder holds system.img, or its files extracted into system/.
TARGET_COPY_OUT_VENDOR := system/vendor
TARGET_COPY_OUT_PRODUCT := system/product
TARGET_COPY_OUT_SYSTEM_EXT := system/system_ext
TARGET_USERIMAGES_USE_EXT4 := true
# pc-init loop-mounts system.img as is, so it must be raw ext4, not Android's sparse format.
TARGET_USERIMAGES_SPARSE_EXT_DISABLED := true
BOARD_SYSTEMIMAGE_FILE_SYSTEM_TYPE := ext4
# Free room in system.img: a file changed in place (debugfs, a hand fix on an installed PC) needs blocks
# to land in, and an image made exactly full has none.
BOARD_SYSTEMIMAGE_PARTITION_RESERVED_SIZE := 67108864
BOARD_USERDATAIMAGE_PARTITION_SIZE := 4294967296
# Only for the /metadata mount point in the root: pc-init mounts the install's metadata/ folder there
# (RAM on the live ISO); apexd keeps its sessions and init the boot reasons in it.
BOARD_USES_METADATA_PARTITION := true
# Base device manifest (/vendor/etc/vintf/manifest.xml); the HALs add their own fragments to it.
DEVICE_MANIFEST_FILE := device/pc/pc_x86_64/manifest.xml
DEVICE_FRAMEWORK_COMPATIBILITY_MATRIX_FILE := device/pc/pc_x86_64/framework_compatibility_matrix.xml
BOARD_FLASH_BLOCK_SIZE := 512

# Graphics: Mesa built from external/mesa3d by GloDroid's aospext (glodroid/aospext). radeonsi and RADV
# compile every shader with ACO (LLVM serves only llvmpipe and Mesa's draw module); the Intel drivers
# precompile their OpenCL shaders with the host's mesa_clc/vtn_bindgen2 (prebuilts/mesa-build-deps, see README).
BOARD_BUILD_AOSPEXT_MESA3D := true
BOARD_MESA3D_SRC_DIR := external/mesa3d
# svga: VMware's and VirtualBox's SVGA (vmwgfx), with the VM's 3D acceleration on.
# zink: OpenGL on Vulkan. Mesa's loader picks it on NVIDIA from Turing on; device.mk keeps nouveau's OpenGL
# up to Ada (Lovelace), and Blackwell, which nouveau's OpenGL does not run, gets it on NVK.
# llvmpipe: the software renderer of a PC or VM without a 3D GPU (README, "Software graphics"). It compiles
# shaders to native code with LLVM and draws on every CPU core; Mesa takes it before softpipe, which stays as
# the fallback (setprop debug.mesa.gallium.driver softpipe, then restart the framework, picks it by name).
BOARD_MESA3D_GALLIUM_DRIVERS := radeonsi r600 iris crocus nouveau virgl svga llvmpipe softpipe zink
# LLVM for llvmpipe: the LLVM 16 that AOSP's SwiftShader builds for the device, linked into libgallium_dri.so.
BOARD_MESA3D_LLVM_STATIC_LIBRARY := libLLVM16_swiftshader
BOARD_MESA3D_LLVM_VERSION := 16.0.0
# nouveau: NVK, for NVIDIA from Turing (RTX 20, GTX 16) on (vulkan/driver_map.h). Its compiler (NAK) and
# image layout library (NIL) are Rust: the build host needs rustc 1.82+ with the x86_64-linux-android and
# i686-linux-android targets, bindgen 0.71.1+ and cbindgen 0.25+ (README, "Mesa host tools").
BOARD_MESA3D_VULKAN_DRIVERS := amd intel intel_hasvk nouveau virtio
BOARD_MESA3D_BUILD_LIBGBM := true
BOARD_MESA3D_AMD_USE_LLVM := false
# VA-API for hardware video (radeonsi on AMD; Intel uses iHD_drv_video from intel-media-driver for Broadwell and
# newer and i965_drv_video from intel-vaapi-driver for older GPUs, libva tries iHD first). The Mesa drivers
# are in libgallium_dri.so; aospext links <driver>_drv_video.so to it in vendor/lib64, where libva looks.
BOARD_MESA3D_GALLIUM_VA := enabled
BOARD_MESA3D_VIDEO_CODECS := all
BOARD_LIBVA_DIR := external/libva
# android-strict=false: with it (Mesa's default) RADV and hasvk report Vulkan 1.1, anv 1.3 and the drivers hide every
# extension outside Android's CTS list. Off, they report what they run (1.3 and up) and the version feature says 1.3 (#378).
BOARD_MESA3D_MESON_ARGS := \
    -Dandroid-strict=false \
    -Damd-use-llvm=false \
    -Dmesa-clc=system \
    -Dprecomp-compiler=system \
    -Dintel-rt=disabled \
    -Dallow-kcmp=enabled

# Cameras behind an Intel IPU6 (Surface Pro 9: OV5693, OV13858, VD55G0): upstream libcamera (external/libcamera-upstream,
# v0.8.0) with its simple pipeline, software ISP and Android camera HAL, built by aospext. Cameras behind an Intel IPU3
# (Surface Go 1 to 3 and other Skylake to Amber Lake PCs: CIO2 receiver and ImgU ISP, #426) go through its ipu3
# pipeline and IPA: the simple pipeline does not know the CIO2. USB webcams use the external camera HAL, not libcamera.
# Our changes are the patches in camera/libcamera/patches, applied to aospext's copy of the source. Left out while the
# project is not synced.
# Host tools: python3 with jinja2, ply and yaml (code generators), openssl (signs the IPA module).
ifneq ($(wildcard external/libcamera-upstream/meson.build),)
BOARD_BUILD_AOSPEXT_LIBCAMERA := true
BOARD_LIBCAMERA_SRC_DIR := external/libcamera-upstream
BOARD_LIBCAMERA_PATCHES_DIRS := device/pc/pc_x86_64/camera/libcamera/patches
BOARD_LIBCAMERA_PIPELINES := simple ipu3
BOARD_LIBCAMERA_IPAS := softisp ipu3
BOARD_LIBCAMERA_SHARED_LIBRARIES := libc libc++ libdl liblog libcutils libutils libhardware libui libcamera_metadata \
    libexif libjpeg libyuv libevent libcrypto
BOARD_LIBCAMERA_STATIC_LIBRARIES := libyaml
BOARD_LIBCAMERA_PKGCONFIGS := dl libexif libjpeg libyuv libevent_pthreads libcrypto yaml-0.1 libhardware libui \
    libcamera_metadata
# android_platform=aosp: buffers through libui's gralloc allocator and mapper (camera/libcamera/patches/0004).
BOARD_LIBCAMERA_EXTRA_MESON_ARGS := \
    -Dandroid=enabled \
    -Dandroid_platform=aosp \
    -Dudev=disabled \
    -Dtracing=disabled \
    -Dv4l2=disabled \
    -Dgstreamer=disabled \
    -Dqcam=disabled \
    -Dpycamera=disabled \
    -Ddocumentation=disabled \
    -Dsoftisp-gpu=disabled \
    -Dlibdw=disabled \
    -Dlibunwind=disabled \
    -Dcam-output-kms=disabled \
    -Dcam-output-sdl2=disabled \
    -Dapps-output-dng=disabled \
    -Drpi-awb-nn=disabled
# The HAL and the IPAs link to the sonames (libcamera.so.0.8). The IPA modules and their signatures go in as they are
# (libetc): stripping a module would break its signature, and libcamera would then run it in a separate process
# (<name>_ipa_proxy).
BOARD_LIBCAMERA_TARGETS := \
    lib:libcamera.so::libcamera:.so.0.8 \
    lib:libcamera-base.so::libcamera-base:.so.0.8 \
    bin:cam::libcamera-cam:
BOARD_LIBCAMERA_EXTRA_TARGETS := \
    lib:libcamera-hal.so:hw:camera.libcamera: \
    libetc:libcamera/ipa/ipa_softisp.so:libcamera/ipa:ipa_softisp.so: \
    libetc:libcamera/ipa/ipa_softisp.so.sign:libcamera/ipa:ipa_softisp.so.sign: \
    bin:libcamera/softisp_ipa_proxy:libcamera:softisp_ipa_proxy: \
    libetc:libcamera/ipa/ipa_ipu3.so:libcamera/ipa:ipa_ipu3.so: \
    libetc:libcamera/ipa/ipa_ipu3.so.sign:libcamera/ipa:ipa_ipu3.so.sign: \
    bin:libcamera/ipu3_ipa_proxy:libcamera:ipu3_ipa_proxy:
endif

BOARD_VENDOR_SEPOLICY_DIRS += device/pc/pc_x86_64/sepolicy/vendor
BOARD_VENDOR_SEPOLICY_DIRS += device/pc/pc_x86_64/codec2/service/sepolicy
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += packages/apps/PcInstaller/installd/sepolicy/private
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += packages/apps/PcTerminal/containerd/sepolicy/private
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += packages/apps/PcDisks/daemon/sepolicy/private
# Files: the network shares service (pc-sharesd).
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += packages/apps/PcFiles/daemon/sepolicy/private
# Ad blocking and root access: their domains and file contexts.
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += packages/apps/PcAdBlock/daemon/sepolicy/private
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += packages/apps/PcRoot/daemon/sepolicy/private
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += packages/apps/PcNetwork/sepolicy/private
# Platform-side policy of our own system_ext pieces (the boot log runs as bootanim; Settings sets the
# power properties). Public: types vendor policy also names (the Power HAL reads those properties).
SYSTEM_EXT_PUBLIC_SEPOLICY_DIRS += device/pc/pc_x86_64/sepolicy/public
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += device/pc/pc_x86_64/sepolicy/private

# Kernel modules from kernel/build_kernel.sh (KERNEL_OUT, default out/kernel-pc), installed in
# /vendor/lib/modules with modules.dep/alias so ueventd loads every driver on demand.
PC_KERNEL_OUT ?= out/kernel-pc
PC_KERNEL_MODULES_DIR := $(firstword $(wildcard $(PC_KERNEL_OUT)/modules-install/lib/modules/*))
BOARD_VENDOR_KERNEL_MODULES := $(if $(PC_KERNEL_MODULES_DIR),$(shell find $(PC_KERNEL_MODULES_DIR) -name '*.ko'))
# Modules whose probe takes seconds stay out of ueventd (rootdir/pc-slow-modules.sh loads them).
BOARD_VENDOR_KERNEL_MODULES_BLOCKLIST_FILE := device/pc/pc_x86_64/kernel/modules.blocklist
# Options ueventd gives a module when it loads it (snd_usb_audio: the Sonix webcam microphone, #141).
BOARD_VENDOR_KERNEL_MODULES_OPTIONS_FILE := device/pc/pc_x86_64/kernel/modules.options
# modules_install already stripped and then signed them; stripping again would drop the signature that
# Secure Boot requires.
BOARD_DO_NOT_STRIP_VENDOR_MODULES := true

# Some firmware blobs are ELF files.
BUILD_BROKEN_ELF_PREBUILT_PRODUCT_COPY_FILES := true
# Execute bits for copied files (the X11 bundle).
TARGET_FS_CONFIG_GEN += device/pc/pc_x86_64/config.fs

# Wi-Fi: any nl80211 driver through wpa_supplicant (no vendor HAL, no private driver library).
WPA_SUPPLICANT_VERSION := VER_0_8_X
BOARD_WPA_SUPPLICANT_DRIVER := NL80211
# The hotspot (SoftAp) needs hostapd and its AIDL service; this turns on its Soong build.
BOARD_HOSTAPD_DRIVER := NL80211

# Local-only board additions for personal test builds; skipped when absent.
-include vendor/gbos-local/BoardConfigLocal.mk
