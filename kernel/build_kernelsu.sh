#!/bin/bash
# Build KernelSU's kernel module against the PC kernel and install it with the in-tree modules.
#   device/pc/pc_x86_64/kernel/build_kernelsu.sh   (run from the top of the Lineage tree, after build_kernel.sh built
#                                                   the kernel: it needs $KERNEL_OUT's .config and Module.symvers)
# KernelSU is external/kernelsu (local_manifest.xml), our fork of tiann/KernelSU (GPL-2.0, weishu and contributors)
# at tag v3.3.2 with our commits on branch lineage-24.0. It is an option, never on by default: pc-init loads the
# module only when the boot entry has pc.ksu=1 (the installer's "LineageOS (KernelSU)" entry), as PID 1 before
# Android's init starts. modules.blocklist keeps ueventd and modprobe from loading it (it has no aliases anyway).
# CONFIG_KSU_X86_PATCH_SYSCALL_DISPATCHER: the module patches x64_sys_call at load time to route syscalls through
# sys_call_table, which takes back Linux's branch history (BHI) hardening of the syscall path while it is loaded.
# That is why it is a module behind its own boot entry and not built into the kernel.
# The kernel exports what the module calls in the KERNELSU namespace (kernel/patches/0069): modpost stops here with
# "undefined!" when a KernelSU update needs one more symbol; add it to that patch.
# Output: $KERNEL_OUT/modules-install/lib/modules/<release>/extra/kernelsu.ko, signed like the other modules. The
# image has it as /vendor/lib/modules/kernelsu.ko.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../../.." && pwd)
SRC=${KERNEL_SRC:-$TOP/kernel/pc}
OUT=${KERNEL_OUT:-$TOP/out/kernel-pc}
CLANG=${KERNEL_CLANG:-$TOP/prebuilts/clang/host/linux-x86/clang-r596125/bin}
JOBS=${KERNEL_JOBS:-$(nproc)}
FORK=${KSU_FORK:-$TOP/external/kernelsu}
# As in build_kernel.sh: an unset LOCALVERSION makes the release end in "-dirty".
export LOCALVERSION=
# The objects go here; the source stays in the fork, whose git history gives the module its version.
WORK=$OUT/kernelsu
INSTALL=${KSU_INSTALL_ROOT:-$OUT/modules-install}
MAKE=(make -C "$SRC" O="$OUT" LLVM=1 PATH="$CLANG:$PATH")
KSU_OPTIONS=(CONFIG_KSU=m CONFIG_KSU_X86_PATCH_SYSCALL_DISPATCHER=y)

fail() { echo "build_kernelsu: $*" >&2; exit 1; }

[[ -f $FORK/kernel/Kbuild ]] || fail "no $FORK: sync external/kernelsu (local_manifest.xml) or set KSU_FORK"
[[ -f $OUT/Module.symvers ]] || fail "no kernel build in $OUT: run build_kernel.sh first"
# The module's version is 30000 + the number of commits; the manager refuses a kernel below 32513. repo sync clones it
# shallow (this tree's depth=1), so the history is fetched here, from the remote repo cloned it from.
if [[ $(git -C "$FORK" rev-parse --is-shallow-repository) == true ]]; then
    git -C "$FORK" fetch -q --unshallow "$(git -C "$FORK" remote | head -1)" || fail "$FORK is shallow and its history does not come"
fi
COMMITS=$(git -C "$FORK" rev-list --count HEAD)
(( 30000 + COMMITS >= 32513 )) || fail "$FORK has $COMMITS commits: KernelSU's version would be $((30000 + COMMITS)), below 32513"
# The preinit runner (executed by PID 1 in place of the first init) is built against the installed UAPI headers;
# without them Kbuild leaves preinit out and the module boots without it.
[[ -f $OUT/usr/include/linux/unistd.h ]] || fail "no UAPI headers in $OUT/usr/include (CONFIG_HEADERS_INSTALL)"
# The dispatcher patch replaces x64_sys_call; without it the module finds no way into the syscall path.
grep -q ' x64_sys_call$' "$OUT/System.map" || fail "no x64_sys_call in $OUT/System.map"
mkdir -p "$WORK"
env PATH="$CLANG:$PATH" "${MAKE[@]}" M="$FORK/kernel" MO="$WORK" "${KSU_OPTIONS[@]}" -j"$JOBS" modules
# modules_install strips and signs (CONFIG_MODULE_SIG_ALL) and runs depmod.
env PATH="$CLANG:$PATH" "${MAKE[@]}" M="$FORK/kernel" MO="$WORK" "${KSU_OPTIONS[@]}" INSTALL_MOD_PATH="$INSTALL" \
    INSTALL_MOD_STRIP=1 INSTALL_MOD_DIR=extra modules_install >/dev/null
RELEASE=$("${MAKE[@]}" -s kernelrelease)
echo "kernelsu: $INSTALL/lib/modules/$RELEASE/extra/kernelsu.ko"
