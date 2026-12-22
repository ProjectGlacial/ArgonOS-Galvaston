#!/system/bin/sh
# Firmware of the Intel Integrated Sensor Hub (ISH) that is not ours to ship. A ChromeOS laptop's ISH has no firmware
# of its own to run: the kernel (ishtp-fw-loader) loads it from the file named by the "firmware-name" property of the
# ISH in the ACPI tables, intel/<board>_ish.bin, and that file comes with ChromeOS, not with linux-firmware (the Dell
# Latitude 7410 Chromebook Enterprise, drallion, asks for intel/drallion_ish.bin, #448). Without it the ISH stays
# silent and the accelerometers, gyroscope, magnetometer and lid angle of the ChromeOS EC never show up.
# The PC downloads the file itself, as pc-touch-firmware.sh and pc-bt-firmware.sh do for theirs, and keeps it in
# /metadata/pc-firmware/ish (the install folder, kept by updates). The kernel only looks in /vendor/firmware, which is
# read-only, so each file in the table has an empty placeholder there (device.mk, PRODUCT_COPY_FILES) and the stored
# file is bound over it.
#
# Runs at post-fs (init.pc.rc: binds a file already stored, nothing else) and with "download" once the system is up
# (service pc-ish-firmware, boot_completed). The file to get is the one of this board (its DMI board name, the same
# board the ACPI "firmware-name" is made for) when the PC has an ISH, so any other PC is left alone. The kernel's
# "Direct firmware load for intel/..." line was the test before: by boot_completed the audit messages had pushed it
# out of the kernel log, and the download never started (#448).
# The download waits for an unmetered network, retries with a growing delay (30 s up to 10 min) and gives up until the
# next boot. persist.vendor.pc.ishfw.download=0 turns it off. The zip and the file inside it are checked against pinned
# SHA-256 sums, and the stored file again at every start. Every step goes to logcat (logcat -s pc-ish-firmware).
# When the ISH runs no firmware once the file is in place (only the loader's client is on the ishtp bus), the ISH is
# bound to its driver again, once per boot (marker in /dev, a tmpfs), so a file the hub rejects cannot loop.
CACERTS=/system/etc/security/cacerts
store=/metadata/pc-firmware/ish
target=/vendor/firmware/intel
DRIVER=/sys/bus/pci/drivers/intel_ish_ipc
TAG=pc-ish-firmware
mode=${1:-apply}

# board file URL zip-sha256 file-sha256 (the file is the only one in the zip; board is /sys/class/dmi/id/board_name).
# The reporter's package on issue #448, kept on our download server.
TABLE='
Drallion drallion_ish.bin https://download.capivapp.com.br/firmware/ish/drallion_ish.zip d25046dad26e6ff37aa7614c24c7a7639740326118c75703856dfafbf9cc607b 2a70cb304fd0abe6f217675858be17edffef2ca24b8912ea299b2eab0a66b98d
'

note() { log -t "$TAG" "$*" 2> /dev/null; echo "$TAG: $*" > /dev/kmsg 2> /dev/null; }

is_valid() { [ -f "$1" ] && [ "$(sha256sum "$1" | cut -d' ' -f1)" = "$2" ]; }
is_bound() { grep -qF " $target/$1 " /proc/mounts; }

# The network is there and not metered (Wi-Fi or Ethernet the person did not mark as metered).
is_unmetered() {
    net=$(dumpsys connectivity 2> /dev/null | grep -m1 'Active default network' | sed 's/.*: *//')
    [ -n "$net" ] && [ "$net" != none ] || return 1
    dumpsys connectivity 2> /dev/null | grep "NetworkAgentInfo.*network{$net}" | grep -m1 NOT_METERED | grep -q VALIDATED
}

LOADER_CLIENT='{C804D06A-55BD-4EA7-ADED-1E31228C76DC}'
ISHTP=/sys/bus/ishtp/devices

# Is this the board $1, with an ISH on its driver?
is_needed() {
    [ "$(cat /sys/class/dmi/id/board_name 2> /dev/null)" = "$1" ] || return 1
    for device in "$DRIVER"/0000:*; do [ -e "$device" ] && return 0; done
    return 1
}

# Does the ISH run its firmware? Without it only the loader's client is on the ishtp bus; with it the firmware's own
# clients (the ChromeOS EC's, the sensors') show up next to it.
is_running() {
    for client in "$ISHTP"/*; do
        [ -e "$client" ] || continue
        case "${client##*/}" in *"$LOADER_CLIENT"*) ;; *) return 0 ;; esac
    done
    return 1
}

# One try for $1 (URL $2, zip sum $3, file sum $4). 0 when the file is stored.
fetch() {
    zip=$(mktemp "$store/zip.XXXXXX") || { note "cannot write $store"; return 1; }
    curl -sSL --capath "$CACERTS" --connect-timeout 20 --max-time 120 -f -o "$zip" "$2" 2> "$zip.err"
    code=$?
    [ "$code" -eq 0 ] || { note "curl exit $code: $(cat "$zip.err") (date: $(date))"; rm -f "$zip" "$zip.err"; return 1; }
    rm -f "$zip.err"
    is_valid "$zip" "$3" || { note "the package's checksum does not match, not used"; rm -f "$zip"; return 1; }
    unzip -p "$zip" "$1" > "$zip.bin" 2> /dev/null
    rm -f "$zip"
    is_valid "$zip.bin" "$4" || { note "$1 in the package is not the expected file, not used"; rm -f "$zip.bin"; return 1; }
    chmod 0644 "$zip.bin" && mv "$zip.bin" "$store/$1" || { note "cannot store it"; rm -f "$zip.bin"; return 1; }
    note "$1: downloaded and checked"
}

# Waits for the network and fetches the package. 0 when the file is stored.
download() {
    [ "$(getprop persist.vendor.pc.ishfw.download 1)" = 0 ] && { note "download turned off"; return 1; }
    mkdir -p "$store" || { note "cannot make $store"; return 1; }
    delay=30
    for attempt in 1 2 3 4 5 6 7; do
        is_unmetered && fetch "$@" && return 0
        note "try $attempt of 7 failed or no unmetered network, again in $delay s"
        sleep "$delay"
        delay=$((delay * 2 > 600 ? 600 : delay * 2))
    done
    note "gave up until the next boot"
    return 1
}

# Binds the stored file $1 over the placeholder, then binds the ISH to its driver again, once per boot, if the kernel
# asked for the file before it was there.
install() {
    is_bound "$1" || mount -o bind,ro "$store/$1" "$target/$1" || { note "cannot bind $1"; return 1; }
    marker=/dev/pc-ish-firmware-done
    [ -e "$marker" ] && return 0
    is_running && return 0
    : > "$marker"
    for device in "$DRIVER"/0000:*; do
        [ -e "$device" ] || continue
        id=${device##*/}
        note "$1 in place, binding $id again"
        echo "$id" > "$DRIVER/unbind" 2> /dev/null
        echo "$id" > "$DRIVER/bind" || note "cannot bind $id"
    done
}

while read -r board name url zip_sha file_sha; do
    [ -n "$name" ] || continue
    is_needed "$board" || continue
    is_valid "$store/$name" "$file_sha" || rm -f "$store/$name"
    if [ ! -f "$store/$name" ]; then
        [ "$mode" = download ] || continue
        for tool in curl sha256sum mktemp cut unzip; do
            command -v "$tool" > /dev/null 2>&1 || { note "$tool is missing from this system"; exit 1; }
        done
        download "$name" "$url" "$zip_sha" "$file_sha" || exit 1
    fi
    install "$name"
done <<ENDTABLE
$TABLE
ENDTABLE
