#!/system/bin/sh
# Bluetooth patches (.hcd) that linux-firmware does not have and that are not ours to ship: Broadcom's WIDCOMM license
# forbids redistribution. The PC that owns the controller downloads the file itself, as the FaceTime HD camera does
# (pc-facetimehd-firmware.sh), and the files stay in /metadata/pc-firmware/btfw (the install folder, kept by updates).
# The kernel only looks in /vendor/firmware, which is read-only, so each file in the table has an empty placeholder
# there (device.mk, PRODUCT_COPY_FILES) and the downloaded file is bound over it. The placeholder makes the kernel
# refuse the patch, so a PC without the download behaves as before (the controller stays on its ROM code).
#
# Runs at post-fs (init.pc.rc: binds a file already downloaded, nothing else) and with "download" once the system is up
# (service pc-bt-firmware, boot_completed). Does nothing on a PC without a controller of the table.
# The download waits for an unmetered network, retries with a growing delay (30 s up to 10 min, about 40 min in all) and
# gives up until the next boot. persist.vendor.pc.btfw.download=0 turns it off. The file is checked against its pinned
# SHA-256 before it is installed and again at every start. Every step goes to logcat (logcat -s pc-bt-firmware).
# After a download the controller is re-enumerated once so btusb asks for the patch again. Once per controller and boot
# (marker in /dev, a tmpfs), so a patch the controller rejects cannot loop.
CACERTS=/system/etc/security/cacerts
store=/metadata/pc-firmware/btfw
target=/vendor/firmware/brcm
TAG=pc-bt-firmware
mode=${1:-apply}

# VID:PID name URL sha256 (one line per patch; the name is what the kernel asks for, under brcm/).
# BCM4356A2-0a5c-6420.hcd: Huawei MateBook HZ-W19 (#322), build 0293 of winterheart/broadcom-bt-firmware at the pinned
# commit, 41531 bytes.
TABLE='
0a5c:6420 BCM4356A2-0a5c-6420.hcd https://raw.githubusercontent.com/winterheart/broadcom-bt-firmware/f326999656515a0749258dfefb7cc6731e9933d5/brcm/BCM4356A2-0a5c-6420.hcd 1de8298472cc7fa7b794b51fb639d309bbcaf0082c6fa1fea3fa62713098f65a
'

note() { log -t "$TAG" "$*" 2> /dev/null; echo "$TAG: $*" > /dev/kmsg 2> /dev/null; }

# usb_device VID:PID: the sysfs folder of the first USB device with that id.
usb_device() {
    for dev in /sys/bus/usb/devices/*; do
        [ "$(cat "$dev/idVendor" 2> /dev/null):$(cat "$dev/idProduct" 2> /dev/null)" = "$1" ] && { echo "$dev"; return 0; }
    done
    return 1
}

is_valid() { [ -f "$1" ] && [ "$(sha256sum "$1" | cut -d' ' -f1)" = "$2" ]; }
is_bound() { grep -qF " $target/$1 " /proc/mounts; }

# The network is there and not metered (Wi-Fi or Ethernet the person did not mark as metered).
is_unmetered() {
    net=$(dumpsys connectivity 2> /dev/null | grep -m1 'Active default network' | sed 's/.*: *//')
    [ -n "$net" ] && [ "$net" != none ] || return 1
    dumpsys connectivity 2> /dev/null | grep "NetworkAgentInfo.*network{$net}" | grep -m1 NOT_METERED | grep -q VALIDATED
}

# One try. 0 when the file is stored.
fetch() {
    tmp=$(mktemp "$store/$1.XXXXXX") || { note "cannot write $store"; return 1; }
    curl -sSL --capath "$CACERTS" --connect-timeout 20 --max-time 120 -f -o "$tmp" "$2" 2> "$tmp.err"
    code=$?
    [ "$code" -eq 0 ] || { note "$1: curl exit $code: $(cat "$tmp.err") (date: $(date))"; rm -f "$tmp" "$tmp.err"; return 1; }
    rm -f "$tmp.err"
    is_valid "$tmp" "$3" || { note "$1: checksum does not match, not installed"; rm -f "$tmp"; return 1; }
    chmod 0644 "$tmp" && mv "$tmp" "$store/$1" || { note "$1: cannot store it"; rm -f "$tmp"; return 1; }
    note "$1: downloaded and checked"
}

# Waits for the network and downloads $2 (name), $3 (URL), $4 (sha256). 0 when it is stored.
download() {
    [ "$(getprop persist.vendor.pc.btfw.download 1)" = 0 ] && { note "$1: download turned off"; return 1; }
    mkdir -p "$store" || { note "cannot make $store"; return 1; }
    delay=30
    for attempt in 1 2 3 4 5 6 7; do
        is_unmetered && fetch "$1" "$2" "$3" && return 0
        note "$1: try $attempt of 7 failed or no unmetered network, again in $delay s"
        sleep "$delay"
        delay=$((delay * 2 > 600 ? 600 : delay * 2))
    done
    note "$1: gave up until the next boot"
    return 1
}

# Binds the stored file over the placeholder, then re-enumerates the controller once per boot.
install() {
    is_bound "$1" || mount -o bind,ro "$store/$1" "$target/$1" || { note "$1: cannot bind it"; return 1; }
    marker=/dev/pc-bt-firmware-$(echo "$2" | tr : -)
    [ -e "$marker" ] && return 0
    dev=$(usb_device "$2") || return 0
    : > "$marker"
    note "$1: patch in place, re-enumerating $2"
    echo 0 > "$dev/authorized" && sleep 1 && echo 1 > "$dev/authorized" || note "$2: cannot re-enumerate it"
}

while read -r ids name url hash; do
    [ -n "$ids" ] || continue
    usb_device "$ids" > /dev/null || continue
    is_valid "$store/$name" "$hash" || rm -f "$store/$name"
    if [ ! -f "$store/$name" ]; then
        [ "$mode" = download ] || continue
        for tool in curl sha256sum mktemp cut; do command -v "$tool" > /dev/null 2>&1 || { note "$tool is missing from this system"; exit 1; }; done
        download "$name" "$url" "$hash" || continue
    fi
    install "$name" "$ids"
done <<ENDTABLE
$TABLE
ENDTABLE
