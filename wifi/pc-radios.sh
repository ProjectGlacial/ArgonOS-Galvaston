#!/vendor/bin/sh
# Turns Wi-Fi back on when a laptop's Wi-Fi key or switch turns its radio on (init.pc.rc, from boot), and
# flips airplane mode, Wi-Fi or Bluetooth for the radio keys (pc-radio-keys).
# Some keys and switches block the radio in hardware (rfkill "hard", which software cannot undo), and
# Android does not follow rfkill: Wi-Fi turned on while the radio was off fails, stays off, and nothing
# tries again once the key turns the radio back on. A Wi-Fi radio's hard block that lifts while Wi-Fi is
# meant to be on (wifi_on 1, or 2 for on in airplane mode) turns Wi-Fi on again. Checked every 2 seconds.
#   pc-radios.sh [SYSFS]   (default /sys)
#   pc-radios.sh key KEY   a radio key or slider (pc-radio-keys), through the switches Quick Settings uses:
#     rfkill: airplane mode on or off; wlan: Wi-Fi on or off; bluetooth: Bluetooth on or off;
#     switch-off, switch-on: a radio slider turned the radios off or on: airplane mode on or off.

# wifi_on and bluetooth_on are 1, or 2 for on in airplane mode, while they are on.
is_on() {
    case "$(/system/bin/settings get global "$1")" in
        1|2) return 0 ;;
    esac
    return 1
}

if [ "$1" = key ]; then
    [ "$(getprop sys.boot_completed)" = 1 ] || exit 0
    case $2 in
    rfkill)
        if [ "$(/system/bin/cmd connectivity airplane-mode)" = enabled ]; then
            /system/bin/cmd connectivity airplane-mode disable
        else
            /system/bin/cmd connectivity airplane-mode enable
        fi
        ;;
    switch-off) /system/bin/cmd connectivity airplane-mode enable ;;
    switch-on) /system/bin/cmd connectivity airplane-mode disable ;;
    wlan)
        if is_on wifi_on; then
            /system/bin/cmd wifi set-wifi-enabled disabled
        else
            /system/bin/cmd wifi set-wifi-enabled enabled
        fi
        ;;
    bluetooth)
        if is_on bluetooth_on; then
            /system/bin/cmd bluetooth_manager disable
        else
            /system/bin/cmd bluetooth_manager enable
        fi
        ;;
    esac
    exit 0
fi

rfkill=${1:-/sys}/class/rfkill

# 1 while any Wi-Fi radio is hard blocked, else 0.
read_wlan_block() {
    for radio in "$rfkill"/rfkill*; do
        read -r type < "$radio/type" || continue
        read -r hard < "$radio/hard" || continue
        [ "$type" = wlan ] && [ "$hard" = 1 ] && { echo 1; return; }
    done
    echo 0
}

# The try made while the radio was blocked leaves wlan0 added in wpa_supplicant ("ctrl_iface exists and
# seems to be in use"), and every later try fails on it: Wi-Fi starts over with a new supplicant.
resume_wifi() {
    case "$(/system/bin/settings get global wifi_on)" in
        1|2) ;;
        *) return ;;
    esac
    /system/bin/cmd wifi set-wifi-enabled disabled
    sleep 2
    setprop ctl.stop wpa_supplicant
    sleep 1
    pid=$(pidof wpa_supplicant) && kill $pid && sleep 1
    rm -f /data/vendor/wifi/wpa/sockets/*
    /system/bin/cmd wifi set-wifi-enabled enabled
}

previous=$(read_wlan_block 2>/dev/null)
while sleep 2; do
    current=$(read_wlan_block 2>/dev/null)
    [ "$previous$current" = 10 ] && resume_wifi
    previous=$current
done
