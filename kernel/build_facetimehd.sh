#!/bin/bash
# Build the FaceTime HD camera driver of MacBooks (Broadcom 1570, PCI 14e4:1570) against the PC kernel and install it
# with the in-tree modules.
#   device/pc/pc_x86_64/kernel/build_facetimehd.sh   (run from the top of the Lineage tree, after build_kernel.sh built
#                                                     the kernel: it needs $KERNEL_OUT's .config and Module.symvers)
# The driver is patjak/facetimehd (GPL-2.0, Patrik Jakobsson and contributors), cloned from our fork
# mateusseiboth/facetimehd at the commit pinned below; changes of ours go in that fork, with credit to upstream.
# It builds unchanged against 7.2.15 (checked with the PC kernel's flags). The driver asks for facetimehd/firmware.bin
# and the sensors' facetimehd/NNNN_01XX.dat files: Apple's, extracted at runtime (rootdir/pc-facetimehd-firmware.sh).
# Output: $KERNEL_OUT/modules-install/lib/modules/<release>/extra/facetimehd.ko, signed like the other modules.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../../.." && pwd)
SRC=${KERNEL_SRC:-$TOP/kernel/pc}
OUT=${KERNEL_OUT:-$TOP/out/kernel-pc}
CLANG=${KERNEL_CLANG:-$TOP/prebuilts/clang/host/linux-x86/clang-r596125/bin}
JOBS=${KERNEL_JOBS:-$(nproc)}
URL=${FACETIMEHD_URL:-https://github.com/mateusseiboth/facetimehd.git}
# master of 2026-11-20 (merge of PR 364).
COMMIT=307cc38866ef7c7140b078017835a557235aa451
# As in build_kernel.sh: an unset LOCALVERSION makes the release end in "-dirty".
export LOCALVERSION=
WORK=$OUT/facetimehd
INSTALL=${FACETIMEHD_INSTALL_ROOT:-$OUT/modules-install}
MAKE=(make -C "$SRC" O="$OUT" LLVM=1 PATH="$CLANG:$PATH" KBUILD_NOPEDANTIC=1)

fail() { echo "build_facetimehd: $*" >&2; exit 1; }

fetchSource() {
    mkdir -p "$WORK"
    [[ -d $WORK/git ]] || git clone -q --no-checkout "$URL" "$WORK/git"
    git -C "$WORK/git" cat-file -e "$COMMIT^{commit}" 2>/dev/null || git -C "$WORK/git" fetch -q origin
    git -C "$WORK/git" cat-file -e "$COMMIT^{commit}" 2>/dev/null || fail "$COMMIT is not in $URL"
}

extractAndPatch() {
    local patch
    rm -rf "$WORK/src"
    mkdir -p "$WORK/src"
    git -C "$WORK/git" archive "$COMMIT" | tar x -C "$WORK/src"
    for patch in "$HERE"/facetimehd-patches/*.patch; do
        [[ -f $patch ]] || continue
        patch -d "$WORK/src" -Np1 -s -i "$patch" || fail "$patch does not apply"
    done
}

[[ -f $OUT/Module.symvers ]] || fail "no kernel build in $OUT: run build_kernel.sh first"
fetchSource
extractAndPatch
env PATH="$CLANG:$PATH" "${MAKE[@]}" M="$WORK/src" -j"$JOBS" modules
# modules_install strips and signs (CONFIG_MODULE_SIG_ALL) and runs depmod: the PCI alias joins modules.alias.
env PATH="$CLANG:$PATH" "${MAKE[@]}" M="$WORK/src" INSTALL_MOD_PATH="$INSTALL" INSTALL_MOD_STRIP=1 \
    INSTALL_MOD_DIR=extra modules_install >/dev/null
RELEASE=$("${MAKE[@]}" -s kernelrelease)
echo "facetimehd: $INSTALL/lib/modules/$RELEASE/extra/facetimehd.ko"
