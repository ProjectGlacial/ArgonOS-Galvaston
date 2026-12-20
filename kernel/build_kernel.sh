#!/bin/bash
# Build the PC kernel: Fedora's config + Android's android-base.config + pc.config, with AOSP's clang.
#   device/pc/pc_x86_64/kernel/build_kernel.sh [config|all]   (run from the top of the Lineage tree)
# Output: $KERNEL_OUT (out/kernel-pc): arch/x86/boot/bzImage and modules-install/lib/modules/<release>.
# build_wl.sh adds Broadcom's wl to the modules (extra/wl.ko, signed the same way), build_facetimehd.sh the
# MacBooks' FaceTime HD camera driver (extra/facetimehd.ko), build_vd55g0.sh the Surface Pro 9's IR camera sensor
# driver (extra/vd55g0.ko), build_kernelsu.sh KernelSU's module (extra/kernelsu.ko, loaded only with pc.ksu=1).
# Modules are signed with the builder's Secure Boot key: $PC_SECUREBOOT_KEYS/pc-secureboot.pem
# (secureboot/make_keys.sh); the build stops when it is missing. build_iso.py signs bzImage itself.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../../.." && pwd)
SIGNING_KEY=$(python3 "$HERE/../secureboot/secureboot.py" kernel-key --top "$TOP")
SRC=${KERNEL_SRC:-$TOP/kernel/pc}
OUT=${KERNEL_OUT:-$TOP/out/kernel-pc}
CLANG=${KERNEL_CLANG:-$TOP/prebuilts/clang/host/linux-x86/clang-r596125/bin}
REQUIRED=${KERNEL_ANDROID_BASE:-$TOP/kernel/configs/b/android-6.12/android-base.config}
JOBS=${KERNEL_JOBS:-$(nproc)}
# Who built it, as /proc/version and Settings > About show it: the builder's git name as a user name
# (no spaces, lower case), on "lineage-pc".
export KBUILD_BUILD_USER=${KBUILD_BUILD_USER:-$( (git config user.name || id -un) | tr -d ' ' | tr '[:upper:]' '[:lower:]')}
export KBUILD_BUILD_HOST=${KBUILD_BUILD_HOST:-lineage-pc}
# The release is the version plus CONFIG_LOCALVERSION only: kernel/patches/ leave the tree modified,
# and an unset LOCALVERSION makes setlocalversion append "-dirty".
export LOCALVERSION=
MAKE=(make -C "$SRC" O="$OUT" LLVM=1 PATH="$CLANG:$PATH")

mkdir -p "$OUT"
# Our fixes on top of upstream (kernel/patches/*.patch), in name order. Several change the same lines
# (0008 and 0020-0022 in ov5693.c and ipu-bridge), so "already applied" can't be told patch by patch:
# every file they touch goes back to upstream first, then the whole set is applied again.
OUR_FILES=$(cat "$HERE"/patches/*.patch | git -C "$SRC" apply --numstat | cut -f3 | sort -u)
for file in $OUR_FILES; do
    if git -C "$SRC" cat-file -e "HEAD:$file" 2>/dev/null; then
        git -C "$SRC" checkout -q HEAD -- "$file"
    else
        rm -f "$SRC/$file"
    fi
done
for patch in "$HERE"/patches/*.patch; do
    git -C "$SRC" apply "$patch"
done

# Microsoft Surface support from linux-surface (external/linux-surface, our fork of
# github.com/linux-surface/linux-surface), its patch sets for this kernel version: the IPTS and ITHC
# touch screens, Marvell Wi-Fi and Bluetooth quirks, the Surface Aggregator's RTC and devices, buttons,
# Type Cover, shutdown and GPE quirks. They act on Surface hardware only. Left out: secureboot (its NX
# revert does nothing with CONFIG_EFI_DXE_MEM_ATTRIBUTES, and Android does not hibernate) and cameras
# (it changes ACPI device enumeration on every PC; SURFACE_PICKS below takes single patches of it).
SURFACE=${KERNEL_SURFACE_PATCHES:-$TOP/external/linux-surface/patches/7.2}
SURFACE_SETS=(surface3 mwifiex ath10k ipts ithc surface-sam surface-sam-over-hid surface-button
    surface-typecover surface-shutdown surface-gpe amd-gpio hid-surface)
SURFACE_FILES=()
for set in "${SURFACE_SETS[@]}"; do
    found=("$SURFACE"/[0-9][0-9][0-9][0-9]-"$set".patch)
    [[ -f ${found[0]} ]] || { echo "build_kernel: no linux-surface patch set $set in $SURFACE" >&2; exit 1; }
    SURFACE_FILES+=("${found[0]}")
done
surface_series() { cat "${SURFACE_FILES[@]}"; }
# Upstream's copy of each file the series touches, with the whole series on top, in folder $1. Later
# sets change lines earlier ones changed, which `git apply --reverse --check` cannot follow: the series
# counts as applied when the source tree's files match these. Our own patches touch none of these files.
surface_expected() {
    local file
    surface_series | git apply --numstat | cut -f3 | sort -u | while read -r file; do
        git -C "$SRC" cat-file -e "HEAD:$file" 2>/dev/null || continue
        mkdir -p "$1/$(dirname "$file")"
        git -C "$SRC" show "HEAD:$file" > "$1/$file"
    done
    surface_series | (cd "$1" && GIT_CEILING_DIRECTORIES=$(dirname "$1") git apply --whitespace=nowarn)
}
surface_applied() {
    local file
    while read -r file; do
        cmp -s "$1/$file" "$SRC/$file" || return 1
    done < <(cd "$1" && find . -type f)
}
# Single patches of linux-surface's cameras set, by the first line of their subject, for the IPU3 cameras of
# the Surface Go (#426). The TPS68470 PMIC passes I2C on to the devices wired behind it (daisy chain). The rear
# camera's focus motor (DW9719) waits for its supply before it is probed: a sensor whose focus motor never
# probes keeps the CIO2 from registering any camera. The OV8865 programs its mode when the stream starts: the
# focus motor keeps it powered, so it never resumed with a new mode. No other set touches their files; they go
# on after the series, as patches-on-surface do.
SURFACE_PICKS_SET=cameras
SURFACE_PICKS=(
    "platform/x86: int3472: Enable I2c daisy chain"
    "media: i2c: dw9719: fix probe error on surface go 2"
    "media: i2c: ov8865: Drop the runtime PM usage count on stream"
    "media: i2c: ov8865: Program the sensor on stream start"
)
# Writes each picked patch of set file $1 to folder $2 (NN.patch, in the set's order); fails unless every
# subject in SURFACE_PICKS is found exactly once.
surface_pick() {
    printf '%s\n' "${SURFACE_PICKS[@]}" | awk -v out="$2" '
        NR == FNR { want[$0] = 1; next }
        function flush() {
            if (keep != "") { n++; file = sprintf("%s/%02d.patch", out, n); printf "%s", buf > file; close(file); got[keep]++ }
            buf = ""; keep = ""; header = 1
        }
        /^From [0-9a-f]+ Mon Sep 17 00:00:00 2001$/ { flush() }
        { buf = buf $0 "\n" }
        header && /^Subject: / { subject = $0; sub(/^Subject: (\[[^]]*\] )?/, "", subject); if (subject in want) keep = subject }
        header && /^$/ { header = 0 }
        END {
            flush()
            for (w in want) if (got[w] != 1) { printf "build_kernel: \"%s\" is %d times in the set\n", w, got[w] > "/dev/stderr"; bad = 1 }
            exit bad
        }' - "$1"
}
found=("$SURFACE"/[0-9][0-9][0-9][0-9]-"$SURFACE_PICKS_SET".patch)
[[ -f ${found[0]} ]] || { echo "build_kernel: no linux-surface patch set $SURFACE_PICKS_SET in $SURFACE" >&2; exit 1; }
PICKED=$OUT/surface-picked
rm -rf "$PICKED"
mkdir -p "$PICKED"
surface_pick "${found[0]}" "$PICKED"
# Our fixes to files the Surface series adds (kernel/patches-on-surface/*.patch): they cannot go with
# kernel/patches (those apply first). They come off before the series is checked, and go back on after it.
# The picked patches come first.
ON_SURFACE=("$PICKED"/*.patch "$HERE"/patches-on-surface/*.patch)
for ((i = ${#ON_SURFACE[@]} - 1; i >= 0; i--)); do
    git -C "$SRC" apply --reverse --check "${ON_SURFACE[i]}" 2>/dev/null &&
        git -C "$SRC" apply --reverse "${ON_SURFACE[i]}"
done
EXPECTED=$OUT/surface-patched
rm -rf "$EXPECTED"
mkdir -p "$EXPECTED"
surface_expected "$EXPECTED"
surface_applied "$EXPECTED" || surface_series | git -C "$SRC" apply --whitespace=nowarn
rm -rf "$EXPECTED"
for patch in "${ON_SURFACE[@]}"; do
    git -C "$SRC" apply "$patch"
done
python3 "$HERE/kconfig.py" signing "$OUT/signing.config" "$SIGNING_KEY"
# Tuning fragments (kernel/config.d/*.config, in name order), after pc.config: one file per change, so
# each one can be measured and reverted on its own.
FRAGMENTS=()
for fragment in "$HERE"/config.d/*.config; do
    [[ -f $fragment ]] && FRAGMENTS+=("$fragment")
done
python3 "$HERE/kconfig.py" merge "$OUT/.config" "$HERE/fedora-7.2.config" "$REQUIRED" "$HERE/pc.config" \
    "${FRAGMENTS[@]}" "$OUT/signing.config"
env PATH="$CLANG:$PATH" "${MAKE[@]}" olddefconfig >/dev/null
python3 "$HERE/kconfig.py" check "$REQUIRED" "$OUT/.config" "$HERE/not-applicable.txt"
# Our own fragments too: a dependency can silently turn a =y into =m.
for fragment in "$HERE/pc.config" "${FRAGMENTS[@]}"; do
    python3 "$HERE/kconfig.py" check "$fragment" "$OUT/.config"
done
python3 "$HERE/kconfig.py" check "$OUT/signing.config" "$OUT/.config"
[[ ${1:-all} == config ]] && exit 0
env PATH="$CLANG:$PATH" "${MAKE[@]}" -j"$JOBS" bzImage modules
rm -rf "$OUT/modules-install"
env PATH="$CLANG:$PATH" "${MAKE[@]}" INSTALL_MOD_PATH="$OUT/modules-install" INSTALL_MOD_STRIP=1 modules_install >/dev/null
# Broadcom's wl, out of tree (BCM4352, BCM4360 and the chips b43 has no firmware for): kernel/build_wl.sh.
# KERNEL_WL=0 leaves it out (no network for its download, or no external/broadcom-wl).
[[ ${KERNEL_WL:-1} == 0 ]] || "$HERE/build_wl.sh"
# The FaceTime HD camera of MacBooks (Broadcom 1570), out of tree: kernel/build_facetimehd.sh clones it at a pinned commit.
# KERNEL_FACETIMEHD=0 leaves it out (no network for the clone).
[[ ${KERNEL_FACETIMEHD:-1} == 0 ]] || "$HERE/build_facetimehd.sh"
# ST's VD55G0, the Surface Pro 9's IR camera (ACPI SMO55F0), out of tree: kernel/build_vd55g0.sh clones it at a pinned
# commit. KERNEL_VD55G0=0 leaves it out (no network for the clone).
[[ ${KERNEL_VD55G0:-1} == 0 ]] || "$HERE/build_vd55g0.sh"
# KernelSU's module (external/kernelsu), loaded by pc-init only with pc.ksu=1: kernel/build_kernelsu.sh.
# KERNEL_KSU=0 leaves it out (no external/kernelsu).
[[ ${KERNEL_KSU:-1} == 0 ]] || "$HERE/build_kernelsu.sh"
echo "kernel: $OUT/arch/x86/boot/bzImage ($("${MAKE[@]}" -s kernelrelease))"
