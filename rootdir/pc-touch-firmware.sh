#!/system/bin/sh
# Touchscreen firmware that is not ours to ship. The Mobile Demand Flex10A (Silead GSL3680, ACPI MSSL1680:00, #294) has
# no firmware in linux-firmware, and the one that fits its panel is in the maker's Windows driver package, which the
# reporter published. The PC downloads that package itself, as pc-bt-firmware.sh and the FaceTime HD camera do, takes
# SileadTouch.fw out of it and converts it to the format silead_ts loads. The result stays in /metadata/pc-firmware/silead
# (the install folder, kept by updates). The kernel only looks in /vendor/firmware, which is read-only, so the name has an
# empty placeholder there (device.mk, PRODUCT_COPY_FILES) and the stored file is bound over it.
#
# Runs at post-fs (init.pc.rc: binds a file already stored, nothing else) and with "download" once the system is up
# (service pc-touch-firmware, boot_completed). Does nothing on any PC but the Flex10A (DMI MobileDemand / Flex10A).
# The download waits for an unmetered network, retries with a growing delay (30 s up to 10 min) and gives up until the
# next boot. persist.vendor.pc.touchfw.download=0 turns it off. The zip, the file inside it and the converted file are
# checked against pinned SHA-256 sums. Every step goes to logcat (logcat -s pc-touch-firmware).
# After the file is bound, silead_ts is bound to its device again, once per boot (marker in /dev, a tmpfs).
#
# The conversion (what onitake/gsl-firmware tools/unscramble does): every byte of SileadTouch.fw XOR 0x88 is C source,
# and the {address,value} pairs of GSL_TS_CFG in it are written as packed little-endian 32-bit pairs, the format of
# mainline silead.c (5280 pairs, 42240 bytes). Done with od, awk and xxd, which the image has.
CACERTS=/system/etc/security/cacerts
store=/metadata/pc-firmware/silead
target=/vendor/firmware/silead
TAG=pc-touch-firmware
mode=${1:-apply}

NAME=gsl3680-mobiledemand-flex10a.fw
# The reporter's package on issue #294 and the sums of the file inside it and of the converted file.
URL=https://github.com/user-attachments/files/36326510/Silead_touchpad.drivers.zip
ZIP_SHA=8db5939f663a16d1b7734f82f2ef7c298faed88b86b2ebcf43bfaead9ea8fc9f
RAW_SHA=cb0512080633805056f0aeef398935f2ba8b5ada5f28eb499ff9d8865d1adef3
FW_SHA=61562824a9533343000d7ff5b389bec9494bc64db3328e04382888267b9419af
# unzip takes a glob, which also covers the Chinese folder name of the package.
RAW_GLOB='*/SileadTouch.fw'
DEVICE=i2c-MSSL1680:00
DRIVER=/sys/bus/i2c/drivers/silead_ts

note() { log -t "$TAG" "$*" 2> /dev/null; echo "$TAG: $*" > /dev/kmsg 2> /dev/null; }

is_flex10a() {
    [ "$(cat /sys/class/dmi/id/sys_vendor 2> /dev/null)" = MobileDemand ] &&
        [ "$(cat /sys/class/dmi/id/product_name 2> /dev/null)" = Flex10A ]
}

is_valid() { [ -f "$1" ] && [ "$(sha256sum "$1" | cut -d' ' -f1)" = "$2" ]; }
is_bound() { grep -qF " $target/$NAME " /proc/mounts; }

# The network is there and not metered (Wi-Fi or Ethernet the person did not mark as metered).
is_unmetered() {
    net=$(dumpsys connectivity 2> /dev/null | grep -m1 'Active default network' | sed 's/.*: *//')
    [ -n "$net" ] && [ "$net" != none ] || return 1
    dumpsys connectivity 2> /dev/null | grep "NetworkAgentInfo.*network{$net}" | grep -m1 NOT_METERED | grep -q VALIDATED
}

# $1 (the decoded C source, one byte per number) -> the {address,value} pairs of GSL_TS_CFG as little-endian hex,
# one pair per line. Bytes of 128 or more are the Chinese comments and carry nothing. xor(): b ^ 0x88.
pairs_from_raw() {
    od -An -v -tu1 "$1" | awk '
    function xor(b) { b = (b >= 128) ? b - 128 : b + 128; return (int(b / 8) % 2) ? b - 8 : b + 8 }
    function le(h) { h = substr("00000000" h, length(h) + 1); return substr(h, 7, 2) substr(h, 5, 2) substr(h, 3, 2) substr(h, 1, 2) }
    function line(text) {
        if (text ~ /GSL_TS_CFG/) { on = 1; return }
        if (!on || text !~ /^\{0x[0-9a-fA-F]+,0x[0-9a-fA-F]+\}/) return
        sub(/^\{0x/, "", text); split(text, part, /,0x|\}/)
        print le(tolower(part[1])) le(tolower(part[2]))
    }
    { for (i = 1; i <= NF; i++) {
        c = xor($i)
        if (c == 10) { line(text); text = "" }
        else if (c > 32 && c < 127) text = text sprintf("%c", c)
    } }'
}

# One try. 0 when the converted file is stored.
fetch() {
    zip=$(mktemp "$store/zip.XXXXXX") || { note "cannot write $store"; return 1; }
    curl -sSL --capath "$CACERTS" --connect-timeout 20 --max-time 120 -f -o "$zip" "$URL" 2> "$zip.err"
    code=$?
    [ "$code" -eq 0 ] || { note "curl exit $code: $(cat "$zip.err") (date: $(date))"; rm -f "$zip" "$zip.err"; return 1; }
    rm -f "$zip.err"
    is_valid "$zip" "$ZIP_SHA" || { note "the package's checksum does not match, not used"; rm -f "$zip"; return 1; }
    raw=$zip.raw
    unzip -p "$zip" "$RAW_GLOB" > "$raw" 2> /dev/null
    rm -f "$zip"
    is_valid "$raw" "$RAW_SHA" || { note "SileadTouch.fw is not the expected file, not used"; rm -f "$raw"; return 1; }
    pairs_from_raw "$raw" | xxd -r -p > "$raw.fw"
    rm -f "$raw"
    is_valid "$raw.fw" "$FW_SHA" || { note "the converted firmware does not match, not installed"; rm -f "$raw.fw"; return 1; }
    chmod 0644 "$raw.fw" && mv "$raw.fw" "$store/$NAME" || { note "cannot store it"; rm -f "$raw.fw"; return 1; }
    note "$NAME: downloaded, converted and checked"
}

# Waits for the network and fetches the package. 0 when the file is stored.
download() {
    [ "$(getprop persist.vendor.pc.touchfw.download 1)" = 0 ] && { note "download turned off"; return 1; }
    mkdir -p "$store" || { note "cannot make $store"; return 1; }
    delay=30
    for attempt in 1 2 3 4 5 6 7; do
        is_unmetered && fetch && return 0
        note "try $attempt of 7 failed or no unmetered network, again in $delay s"
        sleep "$delay"
        delay=$((delay * 2 > 600 ? 600 : delay * 2))
    done
    note "gave up until the next boot"
    return 1
}

# Binds the stored file over the placeholder, then binds silead_ts to the touchscreen again, once per boot.
install() {
    is_bound || mount -o bind,ro "$store/$NAME" "$target/$NAME" || { note "cannot bind it"; return 1; }
    marker=/dev/pc-touch-firmware-done
    [ -e "$marker" ] && return 0
    [ -d "/sys/bus/i2c/devices/$DEVICE" ] || return 0
    : > "$marker"
    note "firmware in place, binding silead_ts again"
    echo "$DEVICE" > "$DRIVER/unbind" 2> /dev/null
    echo "$DEVICE" > "$DRIVER/bind" || note "cannot bind silead_ts (is the module loaded?)"
}

is_flex10a || exit 0
is_valid "$store/$NAME" "$FW_SHA" || rm -f "$store/$NAME"
if [ ! -f "$store/$NAME" ]; then
    [ "$mode" = download ] || exit 0
    for tool in curl sha256sum mktemp cut unzip od awk xxd; do
        command -v "$tool" > /dev/null 2>&1 || { note "$tool is missing from this system"; exit 1; }
    done
    download || exit 1
fi
install
