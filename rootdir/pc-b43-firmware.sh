#!/system/bin/sh
# Firmware for Broadcom Wi-Fi cards that b43 drives (#367: Dell Latitude E6430, BCM43228, PCI 14e4:4359). b43 runs the
# card's own processor with Broadcom's microcode, which Broadcom's license does not let anyone redistribute, so it is not
# in the image: the PC downloads Broadcom's driver itself and cuts the firmware out of it, as Debian's and Ubuntu's
# firmware-b43-installer do, and as pc-bt-firmware.sh does for Bluetooth patches. The files stay in
# /metadata/pc-firmware/b43 (the install folder, kept by updates). The kernel only looks in /vendor/firmware, which is
# read-only: the store is bound over /vendor/firmware/b43, where the image has only the open OpenFWWF files (ucode5,
# for the 802.11g cards of core revisions 5 to 10).
#
# Runs at post-fs (init.pc.rc: binds the store when it is complete and loads b43, nothing else) and with "download"
# once the system is up (service pc-b43-firmware, boot_completed). b43 is kept out of ueventd
# (kernel/modules.blocklist): it asks for its firmware as it probes, and at ueventd's time the store is not bound yet.
# The cards are the cores on the bcma and ssb buses that b43's own aliases match (modules.alias) and that no other
# driver took (brcmsmac also matches some). Only cores of revision 11 or newer need the download: OpenFWWF has no
# firmware for them. Does nothing on a PC without such a card.
#
# The download is the tarball Debian's firmware-b43-installer fetches (b43-fwcutter 1:019-14, "latest" firmware
# 6.30.163.46), from the same URL, checked against Debian's SHA-512. It waits for an unmetered network (Ethernet or a
# phone's USB tethering, since the card itself is the Wi-Fi), retries with a growing delay (30 s up to 10 min) and
# gives up until the next boot. persist.vendor.pc.b43fw.download=0 turns it off. Every step goes to logcat
# (logcat -s pc-b43-firmware).
#
# The cutting is what b43-fwcutter 019 does for this one driver file (wl_apsta.o, md5 29c8a47094fbae342902d84881a465ff),
# with its table (fwcutter_list.h, same order, same offsets and lengths) and xxd, awk and printf. Every .fw file is an
# 8-byte header (type u, p or i; version 1; two zero bytes; big-endian size) and the data. Microcode and PCM: the
# 32-bit little-endian words swapped to big-endian (a last part shorter than 4 bytes stays as it is), the size in
# bytes. Initial values: each 8-byte record {le16 offset, le16 size, le32 value} becomes {be16 offset, be32 value}
# with bit 15 of the offset set when size is 4, or {be16 offset, be16 value} when size is 2; the size in records.
# FILES_SHA256 pins the result: the sha256 of "sha256sum" over all 155 files in table order, as b43-fwcutter 019 wrote
# them, so nothing is installed unless it is byte for byte what the real tool makes.
CACERTS=/system/etc/security/cacerts
store=/metadata/pc-firmware/b43
target=/vendor/firmware/b43
modules=/vendor/lib/modules
TAG=pc-b43-firmware
mode=${1:-apply}

URL=https://github.com/minios-linux/b43-firmware/releases/download/b43-firmware/broadcom-wl-6.30.163.46.tar.bz2
TARBALL_SHA512=0144894fbbb5e8ebab6c423d9bd0f3249be94f2f468a50b8bf721a3b17f1f6e57467c79e87abc8d136bfc92e701ed046885fead892e9a73efa5217d710311ae9
OBJECT=broadcom-wl-6.30.163.46.wl_apsta.o
OBJECT_SHA256=61b087871ee28e748f709ee6d39106d8a0b928aa2de2d7cb4b96427433bd0349
FILES_SHA256=75e79f0d105038f343e35f665cf050443f1ab916bfc0937f119117068560ed50

# name offset length type, as in b43-fwcutter 019's fwcutter_list.h for wl_apsta.o 6.30.163.46 (ucode version 784.2).
TABLE='
lcn1bsinitvals26 0x22CF88 0x118 IV
n0bsinitvals22 0x28D3D8 0x0 IV
lcn0bsinitvals26 0x22BF18 0x118 IV
ac1bsinitvals42 0x274530 0x248 IV
ucode24_lcn 0x23AF24 0x891A UCODE_3
ht0bsinitvals26 0x22F068 0x118 IV
ucode24_mimo 0x231300 0x9C20 UCODE_3
n20initvals36 0x2312D0 0x0 IV
ucode15 0x2E86A0 0x7190 UCODE_3
b0g0bsinitvals9 0x2C8AF8 0x118 IV
lcn405initvals35 0x2312C0 0x0 IV
ac1initvals42 0x273218 0x1310 IV
lp0bsinitvals13 0x2CC668 0x118 IV
b0g0bsinitvals5 0x2C6898 0x118 IV
ucode43 0x288270 0x4 UCODE_3
lp0initvals16 0x28A3F8 0xF90 IV
lp1bsinitvals20 0x28C408 0x0 IV
lcn1initvals25 0x2279C8 0x10D8 IV
b0g0initvals13 0x2CC788 0xBF0 IV
lcn402initvals33 0x231270 0x0 IV
sslpn3bsinitvals21 0x28D2B0 0x118 IV
ht0initvals29 0x22F198 0xF98 IV
n2bsinitvals19 0x28C3B8 0x0 IV
sslpn1bsinitvals20 0x28C3F8 0x0 IV
ucode25_lcn 0x24B570 0x8657 UCODE_3
lcn0initvals24 0x221FA8 0x10E0 IV
lcn404initvals33 0x231290 0x0 IV
sslpn1bsinitvals27 0x22F190 0x0 IV
lcn404bsinitvals33 0x231298 0x0 IV
ucode22_sslpn 0x2C5E44 0x1 UCODE_3
lcn1bsinitvals25 0x228AA8 0x118 IV
lcn406initvals37 0x2312E0 0x0 IV
ac3initvals43 0x274780 0x0 IV
lcn2initvals26 0x22D0A8 0xF48 IV
ucode20_sslpn 0x2B761C 0x1 UCODE_3
lcn403bsinitvals33 0x231288 0x0 IV
a0g0bsinitvals9 0x2CA1D8 0x118 IV
n0initvals17 0x28B4B0 0xDD8 IV
ht0bsinitvals29 0x230138 0x118 IV
ucode21_sslpn 0x2B762C 0x7405 UCODE_3
sslpn1initvals20 0x28C3F0 0x0 IV
sslpn0initvals16 0x289340 0xF90 IV
lcn0initvals26 0x22AFC8 0xF48 IV
ucode27_sslpn 0x25D6E0 0x1 UCODE_3
ucode29_mimo 0x25D6E8 0xA8D0 UCODE_3
ucode21_sslpn_nobt 0x2BEA38 0x7405 UCODE_3
lp0initvals15 0x2CE1C8 0xE68 IV
ucode19_sslpn 0x2B760C 0x1 UCODE_3
lcn1bsinitvals24 0x224298 0x118 IV
lcn401bsinitvals33 0x231268 0x0 IV
lp0bsinitvals14 0x2CE1C0 0x0 IV
ucode16_sslpn_nobt 0x29DF44 0x701C UCODE_3
n16bsinitvals30 0x231120 0x118 IV
a0g1bsinitvals13 0x2CE098 0x118 IV
lcn402bsinitvals33 0x231278 0x0 IV
ucode19_sslpn_nobt 0x2B7614 0x1 UCODE_3
ucode40 0x274790 0x9E80 UCODE_3
lcn1initvals24 0x2231B0 0x10E0 IV
sslpn2initvals19 0x28C3C0 0x0 IV
ac2initvals41 0x273208 0x0 IV
n16initvals30 0x230258 0xEC0 IV
ucode16_lp 0x28D400 0x83E8 UCODE_3
n0initvals22 0x28D3D0 0x0 IV
sslpn3initvals21 0x28C410 0xE98 IV
lp1initvals22 0x28D3F0 0x0 IV
ac2bsinitvals41 0x273210 0x0 IV
a0g1bsinitvals9 0x2CA2F8 0x118 IV
n0bsinitvals11 0x2CB030 0x118 IV
a0g1bsinitvals5 0x2C7EF8 0x118 IV
lcn2bsinitvals26 0x22DFF8 0x118 IV
ucode34_mimo 0x271C58 0x4 UCODE_3
n1initvals20 0x28C3E0 0x0 IV
lcn2initvals25 0x228BC8 0x10D8 IV
ucode37_lcn40 0x271C70 0x1 UCODE_3
n0initvals16 0x288288 0xF90 IV
n0bsinitvals24 0x2266A8 0x118 IV
n1bsinitvals20 0x28C3E8 0x0 IV
b0g0initvals5 0x2C5E88 0xA08 IV
b0g0initvals9 0x2C8018 0xAD8 IV
lcn0bsinitvals24 0x223090 0x118 IV
lcn2bsinitvals25 0x229CA8 0x118 IV
sslpn4bsinitvals22 0x28D3E8 0x0 IV
ucode11 0x2DA198 0x7818 UCODE_2
n2initvals19 0x28C3B0 0x0 IV
pcm4 0x2EF834 0x4 PCM
ucode13 0x2E19B4 0x6CE0 UCODE_2
lcn0initvals25 0x2267C8 0x10D8 IV
sslpn1initvals27 0x22F188 0x0 IV
lp0bsinitvals15 0x2CF038 0x118 IV
lp0initvals14 0x2CE1B8 0x0 IV
lp1bsinitvals22 0x28D3F8 0x0 IV
n18initvals32 0x231240 0x0 IV
lcn405bsinitvals35 0x2312C8 0x0 IV
ucode41 0x27E614 0x4 UCODE_3
lcn400initvals33 0x231250 0x0 IV
sslpn0bsinitvals16 0x28A2D8 0x118 IV
lcn401initvals33 0x231260 0x0 IV
ucode33_lcn40 0x271C50 0x1 UCODE_3
a0g1initvals9 0x2C96F8 0xAD8 IV
ucode32_mimo 0x271C48 0x4 UCODE_3
lcn400bsinitvals33 0x231258 0x0 IV
lcn404bsinitvals35 0x2312B8 0x0 IV
n19initvals34 0x2312A0 0x0 IV
ac3bsinitvals43 0x274788 0x0 IV
n0initvals25 0x229DC8 0x10D8 IV
ucode26_mimo 0x253BCC 0x9B10 UCODE_3
n0bsinitvals16 0x289220 0x118 IV
lcn404initvals35 0x2312B0 0x0 IV
lp2bsinitvals19 0x28C3D8 0x0 IV
n19bsinitvals34 0x2312A8 0x0 IV
ucode20_sslpn_nobt 0x2B7624 0x1 UCODE_3
ac0bsinitvals40 0x272FB8 0x248 IV
lcn2initvals24 0x2243B8 0x10E0 IV
sslpn4initvals22 0x28D3E0 0x0 IV
sslpn2bsinitvals19 0x28C3C8 0x0 IV
n0bsinitvals25 0x22AEA8 0x118 IV
lp2initvals19 0x28C3D0 0x0 IV
n18bsinitvals32 0x231248 0x0 IV
lcn0bsinitvals25 0x2278A8 0x118 IV
n0initvals11 0x2CA418 0xC10 IV
lcn2bsinitvals24 0x2254A0 0x118 IV
n0absinitvals11 0x2CB150 0x118 IV
a0g0initvals5 0x2C69B8 0xA08 IV
a0g1initvals13 0x2CD4A0 0xBF0 IV
pcm5 0x2EF83C 0x520 PCM
ucode35_lcn40 0x271C60 0x1 UCODE_3
ucode14 0x2E8698 0x4 UCODE_2
ucode36_mimo 0x271C68 0x4 UCODE_3
a0g0initvals9 0x2C8C18 0xAD8 IV
ucode17_mimo 0x2AE928 0x8CE0 UCODE_3
lp0initvals13 0x2CB270 0x13F0 IV
ucode25_mimo 0x243844 0x7D28 UCODE_3
lp0bsinitvals16 0x28B390 0x118 IV
lcn406bsinitvals37 0x2312E8 0x0 IV
ac0initvals40 0x271C88 0x1328 IV
ucode30_mimo 0x267FBC 0x9C88 UCODE_3
b0g0bsinitvals13 0x2CD380 0x118 IV
n20bsinitvals36 0x2312D8 0x0 IV
ucode42 0x27E61C 0x9C50 UCODE_3
lcn407initvals38 0x2312F0 0x0 IV
lcn1initvals26 0x22C038 0xF48 IV
ht0initvals26 0x22E118 0xF48 IV
ucode38_lcn40 0x271C78 0x1 UCODE_3
lcn407bsinitvals38 0x2312F8 0x0 IV
lcn403initvals33 0x231280 0x0 IV
ucode16_sslpn 0x2957EC 0x8753 UCODE_3
ucode16_mimo 0x2A4F64 0x99C0 UCODE_3
n0bsinitvals17 0x28C290 0x118 IV
a0g1initvals5 0x2C73C8 0xA08 IV
n0initvals24 0x2255C0 0x10E0 IV
lp1initvals20 0x28C400 0x0 IV
a0g0bsinitvals5 0x2C7DD8 0x118 IV
ucode9 0x2D4394 0x5E00 UCODE_2
ucode5 0x2CF160 0x5230 UCODE_2
ucode22_mimo 0x2C5E4C 0x4 UCODE_3
'
FILES=$(printf '%s\n' "$TABLE" | awk 'NF { print $1 ".fw" }')

note() { log -t "$TAG" "$*" 2> /dev/null; echo "$TAG: $*" > /dev/kmsg 2> /dev/null; }

# Revisions (hex, as in the alias) of the bcma and ssb cores b43's aliases match and that no other driver took.
b43_cores() {
    patterns=$(grep ' b43$' "$modules/modules.alias" | cut -d' ' -f2)
    [ -n "$patterns" ] || return 0
    for dev in /sys/bus/bcma/devices/* /sys/bus/ssb/devices/*; do
        alias=$(grep -m1 '^MODALIAS=' "$dev/uevent" 2> /dev/null) || continue
        alias=${alias#MODALIAS=}
        driver=$(readlink "$dev/driver" 2> /dev/null)
        [ -z "$driver" ] || [ "${driver##*/}" = b43 ] || continue
        # A case pattern taken from a variable is still a pattern: bcma:m04BFid0812rev1Ecl* matches the core's alias.
        while read -r pattern; do
            case $alias in
                $pattern)
                    rev=${alias##*rev}
                    echo "${rev%%cl*}"
                    break
                    ;;
            esac
        done <<ENDPATTERNS
$patterns
ENDPATTERNS
    done
}

# A core of revision 11 or newer: b43 asks for firmware that OpenFWWF does not have.
needs_download() {
    for rev in $1; do [ $((0x${rev%%[!0-9A-Fa-f]*})) -ge 11 ] && return 0; done
    return 1
}

is_complete() { [ "$(cd "$1" 2> /dev/null && sha256sum $FILES 2> /dev/null | sha256sum | cut -d' ' -f1)" = "$FILES_SHA256" ]; }
is_bound() { grep -qF " $target " /proc/mounts; }

# The network is there and not metered (Wi-Fi or Ethernet the person did not mark as metered).
is_unmetered() {
    net=$(dumpsys connectivity 2> /dev/null | grep -m1 'Active default network' | sed 's/.*: *//')
    [ -n "$net" ] && [ "$net" != none ] || return 1
    dumpsys connectivity 2> /dev/null | grep "NetworkAgentInfo.*network{$net}" | grep -m1 NOT_METERED | grep -q VALIDATED
}

# 32-bit words from little- to big-endian, one word of xxd -p -c 4 per line.
SWAP_WORDS='length($0) == 8 { print substr($0, 7, 2) substr($0, 5, 2) substr($0, 3, 2) substr($0, 1, 2); next } { print }'
# Initial values, one 8-byte record of xxd -p -c 8 per line (b43-fwcutter's build_ivs). A record it would refuse
# (offset above 0x7FFF, size not 2 or 4, a 16-bit value that does not fit) stops awk, and the checksum fails.
CONVERT_IVS='length($0) != 16 { next }
{
    lo = substr($0, 1, 2); hi = substr($0, 3, 2); size = substr($0, 7, 2) substr($0, 5, 2)
    top = index("01234567", substr(hi, 1, 1))
    if (!top) exit 1
    if (size == "0004") print substr("89abcdef", top, 1) substr(hi, 2, 1) lo substr($0, 15, 2) substr($0, 13, 2) substr($0, 11, 2) substr($0, 9, 2)
    else if (size == "0002" && substr($0, 13, 4) == "0000") print hi lo substr($0, 11, 2) substr($0, 9, 2)
    else exit 1
}'

# cut_file OBJECT DIR NAME OFFSET LENGTH TYPE: one file, DIR/NAME.fw, as b43-fwcutter writes it.
cut_file() {
    length=$(($5))
    case $6 in
        UCODE_*) kind=75 width=4 size=$length program=$SWAP_WORDS ;;
        PCM) kind=70 width=4 size=$length program=$SWAP_WORDS ;;
        IV) kind=69 width=8 size=$((length / 8)) program=$CONVERT_IVS ;;
        *) return 1 ;;
    esac
    {
        printf '%s010000%08x\n' "$kind" "$size"
        # xxd -l 0 reads to the end of the file: an empty entry is the header alone.
        [ "$length" -eq 0 ] || xxd -p -c "$width" -s "$(($4))" -l "$length" "$1" | awk "$program"
    } | xxd -r -p > "$2/$3.fw"
}

# One try. 0 when the complete set is in the store.
fetch() {
    work=$(mktemp -d /data/local/tmp/b43fw.XXXXXX) || { note "cannot make a work folder in /data/local/tmp"; return 1; }
    note "downloading $URL"
    curl -sSL --capath "$CACERTS" --connect-timeout 20 --max-time 900 -f -o "$work/firmware.tar.bz2" "$URL" 2> "$work/curl.err"
    code=$?
    [ "$code" -eq 0 ] || { note "curl exit $code: $(cat "$work/curl.err") (date: $(date))"; rm -rf "$work"; return 1; }
    [ "$(sha512sum "$work/firmware.tar.bz2" | cut -d' ' -f1)" = "$TARBALL_SHA512" ] ||
        { note "the tarball's checksum does not match, not used"; rm -rf "$work"; return 1; }
    note "tarball checked, unpacking $OBJECT"
    bzcat "$work/firmware.tar.bz2" | tar -xOf - "$OBJECT" > "$work/wl_apsta.o" 2> "$work/tar.err"
    rm -f "$work/firmware.tar.bz2"
    [ "$(sha256sum "$work/wl_apsta.o" | cut -d' ' -f1)" = "$OBJECT_SHA256" ] ||
        { note "$OBJECT is not the expected file: $(cat "$work/tar.err")"; rm -rf "$work"; return 1; }
    note "driver checked, cutting the firmware"
    rm -rf "$store.new"
    mkdir -p "$store.new" || { note "cannot write ${store%/*}"; rm -rf "$work"; return 1; }
    while read -r name offset length type; do
        [ -n "$name" ] || continue
        cut_file "$work/wl_apsta.o" "$store.new" "$name" "$offset" "$length" "$type" ||
            { note "$name: unknown type $type"; break; }
    done <<ENDTABLE
$TABLE
ENDTABLE
    rm -rf "$work"
    is_complete "$store.new" || { note "the cut firmware does not match b43-fwcutter's, not installed"; rm -rf "$store.new"; return 1; }
    chmod 0755 "$store.new" && chmod 0644 "$store.new"/*.fw && rm -rf "$store" && mv "$store.new" "$store" ||
        { note "cannot store it in $store"; rm -rf "$store.new"; return 1; }
    note "firmware 6.30.163.46 cut and checked ($(echo $FILES | wc -w) files)"
}

# Waits for the network and fetches the firmware. 0 when it is stored.
download() {
    [ "$(getprop persist.vendor.pc.b43fw.download 1)" = 0 ] && { note "download turned off"; return 1; }
    mkdir -p "${store%/*}" || { note "cannot make ${store%/*}"; return 1; }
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

bind_store() {
    is_bound && return 0
    [ -d "$target" ] || { note "$target is missing from this image, nothing to bind over"; return 1; }
    mount -o bind,ro "$store" "$target" || { note "cannot bind $store"; return 1; }
    note "firmware bound over $target"
}

load_b43() { /system/bin/modprobe -d $modules b43 || note "cannot load b43"; }

cores=$(b43_cores)
[ -n "$cores" ] || exit 0
if ! needs_download "$cores"; then
    # Cards OpenFWWF runs (core revisions 5 to 10): the image's files are enough.
    [ "$mode" = download ] || load_b43
    exit 0
fi
if [ "$mode" != download ]; then
    is_complete "$store" && bind_store
    # Without the firmware b43 stays up without a wlan0; with it, the card comes up now.
    load_b43
    exit 0
fi
is_complete "$store" && { note "already installed"; exit 0; }
is_bound && { note "$target is bound to an incomplete store, the next boot downloads again"; exit 1; }
rm -rf "$store"
for tool in curl sha512sum sha256sum bzcat tar xxd awk mktemp cut; do
    command -v "$tool" > /dev/null 2>&1 || { note "$tool is missing from this system"; exit 1; }
done
note "b43 core revision(s) $(echo $cores) need Broadcom's firmware (date: $(date))"
download || exit 1
bind_store || exit 1
# b43 asked for its firmware when it loaded at post-fs and has no wlan0: loaded again, it asks once more.
note "loading b43 again"
/system/bin/modprobe -r -d $modules b43
load_b43
