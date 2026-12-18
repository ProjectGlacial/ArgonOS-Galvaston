#!/bin/bash
# Fetch the CPU microcode the initrd carries for the kernel's early loader (#422).
#   device/pc/pc_x86_64/kernel/fetch_microcode.sh
# Output: $PC_MICROCODE_DIR (default out/microcode), read by iso/build_iso.py:
#   GenuineIntel.bin   every file of intel-ucode/, concatenated (Intel-Linux-Processor-Microcode-Data-Files)
#   AuthenticAMD.bin   microcode_amd*.bin of linux-firmware's amd-ucode/, concatenated
#   LICENSE.intel-ucode  Intel's license, which the redistribution must carry
# Both are what dracut and iucode_tool put in /kernel/x86/microcode/ of the early cpio. Needs curl and tar.
# The checksums pin the inputs (the AMD files one by one) and the two outputs; the Intel release tarball itself is
# not pinned because GitHub regenerates archives. INTEL_TAG, AMD_TAG and the *_SHA256 variables pick other releases.
# Redistribution: Intel's license allows binary redistribution with its notice; linux-firmware's amd-ucode is
# redistributable (WHENCE: LICENSE.amd-ucode).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../../.." && pwd)
OUT=${PC_MICROCODE_DIR:-$TOP/out/microcode}
INTEL_TAG=${INTEL_TAG:-microcode-20261110}
INTEL_SHA256=${INTEL_SHA256:-}
AMD_TAG=${AMD_TAG:-20261124}
AMD_URL=https://gitlab.com/kernel-firmware/linux-firmware/-/raw/$AMD_TAG/amd-ucode
export LC_ALL=C

# Pinned for INTEL_TAG / AMD_TAG above: sha256 of GenuineIntel.bin, of AuthenticAMD.bin and of each AMD input.
DEFAULT_INTEL_SHA256=0fcb9a2a36b1dceaaff83c2c5096e8296b2556ce10b92ce5bba08bb14611cf48
DEFAULT_AMD_SHA256=6a6e7caba2f4399782a43ca9fb00335a2262ecf3c3922385c7fb1315bfb61e18
AMD_FILES=(
    "8a9d9e8b788e31e61cddc03cb1eeab5db99e0f667128943ff0780e6437d2e43e  microcode_amd.bin"
    "9d4a668410e72a4bdb86dc23e4261eca04daa83456ada02504115223f356981a  microcode_amd_fam15h.bin"
    "e02ad653b39c975d6c52674b50f23727bb6706bab7b4e5b391a4ce229e7ff121  microcode_amd_fam16h.bin"
    "966e4b796ec689c618868d08f8a37f347b0e7bfce4ae9df793e08471d363b7d0  microcode_amd_fam17h.bin"
    "c614d6db8056c5c67a9189b225124127d56990a190305bcb3927d50e132de7dd  microcode_amd_fam19h.bin"
    "a6b22566f5aac770bdeae5610d417ee35ffd4af13eeaa624a2995f57e2d5b274  microcode_amd_fam1ah.bin"
)

# Another release than the pinned one means the pinned output hashes do not apply: say so instead of failing late.
if [[ $INTEL_TAG != microcode-20261110 && -z $INTEL_SHA256 ]]; then
    echo "fetch_microcode: INTEL_TAG=$INTEL_TAG needs INTEL_SHA256 (sha256 of the concatenated GenuineIntel.bin)" >&2
    exit 1
fi
INTEL_SHA256=${INTEL_SHA256:-$DEFAULT_INTEL_SHA256}
AMD_SHA256=${AMD_SHA256:-$DEFAULT_AMD_SHA256}

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

curl -sSfL -o "$WORK/intel.tar.gz" \
    "https://github.com/intel/Intel-Linux-Processor-Microcode-Data-Files/archive/refs/tags/$INTEL_TAG.tar.gz"
tar -C "$WORK" -xzf "$WORK/intel.tar.gz"
SRC=$(find "$WORK" -mindepth 1 -maxdepth 1 -type d | head -1)
[[ -d $SRC/intel-ucode ]] || { echo "fetch_microcode: no intel-ucode/ in $INTEL_TAG" >&2; exit 1; }
find "$SRC/intel-ucode" -type f | sort | xargs cat > "$WORK/GenuineIntel.bin"
echo "$INTEL_SHA256  $WORK/GenuineIntel.bin" | sha256sum -c --quiet

mkdir "$WORK/amd"
for entry in "${AMD_FILES[@]}"; do
    name=${entry##*  }
    curl -sSfL -o "$WORK/amd/$name" "$AMD_URL/$name"
    (cd "$WORK/amd" && echo "$entry" | sha256sum -c --quiet)
done
(cd "$WORK/amd" && cat microcode_amd*.bin) > "$WORK/AuthenticAMD.bin"
echo "$AMD_SHA256  $WORK/AuthenticAMD.bin" | sha256sum -c --quiet

mkdir -p "$OUT"
install -m 644 "$WORK/GenuineIntel.bin" "$OUT/GenuineIntel.bin"
install -m 644 "$WORK/AuthenticAMD.bin" "$OUT/AuthenticAMD.bin"
install -m 644 "$SRC/license" "$OUT/LICENSE.intel-ucode"
echo "microcode: $OUT (Intel $INTEL_TAG, AMD linux-firmware $AMD_TAG)"
