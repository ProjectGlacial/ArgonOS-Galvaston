# Only the power button, the lid, keyboards wake the PC from sleep (init.pc.rc,
# once the boot completed and every driver bound). A touchpad, a touch screen or a sensor hub that sends
# events while the PC goes to sleep wakes it again at once (a Dell Latitude 7490's touchpad did; a PC that
# woke by itself seconds after sleeping, with the light and proximity sensor next to the camera and the
# touch screen under suspicion). A device's wakeup switch sits on the device itself or on a parent of it.

# Firmware that sets the "low power S0" flag (most Intel laptops since Tiger Lake) makes Linux sleep with s2idle,
# which keeps the CPU, the memory and every device powered and only reaches a low state when every driver cooperates:
# a ThinkBook 21DM (i5-1235U) offered S3 ("supports S0 S3 S4 S5") but suspended with s2idle and lost 4% of the
# battery per hour with the lid closed (#121). S3 needs no driver to cooperate, so it is used whenever the firmware
# lists it. `setprop persist.vendor.pc.mem_sleep s2idle` (a PC that wakes by itself from S3, or whose devices do not
# come back from it) or androidboot.pc.mem_sleep=s2idle (GRUB) choose another mode the kernel offers; the property
# wins and applies at once (init.pc.rc runs `pc-wakeup.sh mem_sleep` when it changes). A machine whose kernel
# default is deep gets s2idle written, not just deep left out (#301, ASUS E402NA).
set_mem_sleep() {
    mem_sleep=/sys/power/mem_sleep
    wanted=$(getprop persist.vendor.pc.mem_sleep)
    [ -n "$wanted" ] || wanted=$(getprop ro.boot.pc.mem_sleep)
    [ -n "$wanted" ] || wanted=deep
    case " $(tr -d '[]' < "$mem_sleep" 2>/dev/null) " in
        *" $wanted "*) echo "$wanted" > "$mem_sleep" ;;
    esac
}
[ "$1" = mem_sleep ] && { set_mem_sleep; exit 0; }

# Sleep trace (#326). A PC that hangs while it goes to sleep or wakes up leaves nothing in the logs: userspace is
# frozen by then, and the device suspend watchdog only covers a driver callback that never returns. With
# persist.sys.pc.pm_trace true (Diagnostics > Logs > Sleep trace, or setprop), the kernel's pm_trace writes a hash of
# each device it suspends or resumes, and of the line in drivers/base/power/main.c, into the RTC: the one thing a
# hard reset keeps. The next boot's kernel reads it back ("PM:   Magic number: user:file:device", then "hash matches"
# for the line and for the devices) and report_pm_trace writes it beside the hung boot's logs.
# What it costs while on: devices suspend one after another (no async suspend), so sleep and wake take longer, and the
# RTC holds the hash instead of the time. The clock then does not count the time spent asleep (kernel patch 0053
# keeps it from jumping), so pc_pm_trace_clock asks for the network time after each wake; with automatic time on,
# Android sets the clock and writes it back into the RTC. Without a network, or with automatic time off, the clock
# stays behind, and another system on the PC reads a wrong time from the RTC until it syncs: hence off by default.
LOGS=/metadata/pc-logs
PM_TRACE_MARK=pm-trace.on  # in the boot's log folder while the trace is on

share_file() { chgrp system "$1"; chmod 0640 "$1"; } 2>/dev/null

set_pm_trace() {
    case $(getprop persist.sys.pc.pm_trace) in 1|true) on=1 clock=start ;; *) on=0 clock=stop ;; esac
    echo $on > /sys/power/pm_trace || return 0
    mark=$LOGS/boot-1/$PM_TRACE_MARK
    rm -f "$mark"
    [ $on = 1 ] && echo "pm_trace on since $(date) (uptime $(cut -d' ' -f1 /proc/uptime) s)" > "$mark" &&
        share_file "$mark"
    setprop ctl.$clock pc_pm_trace_clock
}
[ "$1" = pm_trace ] && { set_pm_trace; exit 0; }

# pc_pm_trace_clock (init.pc.rc): after each wake with the trace on the kernel logs "Possible incorrect RTC due to
# pm_trace". The time is then asked from the network (NetworkTimeUpdateService's force_refresh, every 30 s for
# 10 minutes while there is no network); the time detector sets the clock from it and Android writes it into the RTC.
# One request at a time: a PC that wakes for a few seconds every few minutes would start one per wake.
fix_clock() {
    tries=20
    while [ $tries -gt 0 ]; do
        [ "$(cmd network_time_update_service force_refresh 2>/dev/null)" = true ] && return 0
        tries=$((tries - 1))
        sleep 30
    done
    log -p w -t pc-pm-trace "no network time after the wake: the clock stays behind by the time spent asleep"
}
# /dev/kmsg starts with the messages already logged; the line each watcher run writes marks where the new ones begin.
watch_clock() {
    mark="pc-pm-trace: clock watcher $$ started at $(cut -d' ' -f1 /proc/uptime)"
    echo "$mark" > /dev/kmsg
    started=0 fixer=
    cat /dev/kmsg | while IFS= read -r line; do
        case $line in
            *"$mark"*) started=1 ;;
            *"incorrect RTC due to pm_trace"*)
                [ $started = 1 ] || continue
                [ -n "$fixer" ] && kill -0 "$fixer" 2>/dev/null && continue
                fix_clock & fixer=$!
                ;;
        esac
    done
}
[ "$1" = clock ] && { while :; do watch_clock; sleep 5; done; }

# The boot before this one slept with the trace on: what this boot's kernel read from the RTC goes into that boot's
# folder (pm-trace.txt, in the Diagnostics zip) and into the log. That boot hung in a sleep or wake when its last
# "PM: suspend entry" has no "PM: suspend exit" after it; after a wake that finished, the RTC still holds the hash of
# that wake's last step, which names no fault. kernel.txt counts only when pc-init did not stop it at 4 MB.
# Only the newest step decides: the kernel's own log, which logcat's copy of the kernel lines can trail behind
# (#426: logcat ended on an entry, the kernel on the exit after it). Our own lines quote earlier reports and
# never count.
last_sleep_step() {
    grep -h 'PM *: suspend e[nx]' "$@" </dev/null 2>/dev/null | grep -v pc-pm-trace | tail -n 1
}
report_pm_trace() {
    hung=$LOGS/boot-2
    [ -e "$hung/$PM_TRACE_MARK" ] || return 0
    rm -f "$hung/$PM_TRACE_MARK"
    logcat_step=$(last_sleep_step $(ls -r "$hung"/logcat.txt* 2>/dev/null))
    kernel_step=
    [ "$(wc -c 2>/dev/null < "$hung/kernel.txt")" -lt 4194304 ] 2>/dev/null &&
        kernel_step=$(last_sleep_step "$hung/kernel.txt")
    steps=$(printf '%s\n%s' "$logcat_step" "$kernel_step" | grep .)
    verdict="the last sleep finished: the hash below is from that wake's last step and names no fault"
    case ${kernel_step:-$logcat_step} in *entry*)
        verdict="the PC stopped during a sleep or a wake: the last device the kernel worked on is named below" ;;
    esac
    rtc=$(grep -hE 'Magic number|hash matches' "$LOGS/boot-1/kernel.txt" 2>/dev/null)
    [ -n "$rtc" ] || rtc=$(dmesg | grep -E 'Magic number|hash matches')
    report="$hung/pm-trace.txt"
    {
        echo "Sleep trace (persist.sys.pc.pm_trace): $verdict."
        echo "Last sleep step logged by this boot:"
        echo "${steps:-  (none)}"
        echo "What the next boot's kernel read from the RTC (a line of drivers/base/power/main.c, then the devices):"
        echo "${rtc:-  (nothing)}"
        echo "Drivers of the devices that match the hash (/sys/power/pm_trace_dev_match):"
        cat /sys/power/pm_trace_dev_match 2>/dev/null
    } > "$report"
    share_file "$report"
    while IFS= read -r line; do
        log -p w -t pc-pm-trace "previous boot: $line"
    done < "$report"
}

# I2C input devices: INPUT_PROP_POINTER (bit 0, touchpads) or INPUT_PROP_DIRECT (bit 1, touch screens).
for props in /sys/bus/i2c/devices/*/*/input/input*/properties \
             /sys/bus/i2c/devices/*/*/*/input/input*/properties; do
    [ -r "$props" ] || continue
    case $(( 0x$(cat "$props") & 3 )) in 0) continue ;; esac
    dev=${props%%/input/*}
    while [ "$dev" != /sys/bus/i2c/devices ] && [ ! -w "$dev/power/wakeup" ]; do
        dev=${dev%/*}
    done
    [ -w "$dev/power/wakeup" ] && echo disabled > "$dev/power/wakeup"
done
# Industrial I/O sensors (light, proximity, accelerometer, hinge): their device or the sensor hub (ISH) behind
# them never wakes the PC.
for iio in /sys/bus/iio/devices/iio:device*; do
    [ -e "$iio" ] || continue
    dev=$(readlink -f "$iio")
    while [ "$dev" != / ] && [ "$dev" != /sys/devices ]; do
        # A PCI bridge carries the devices behind it (the keyboard's controller among them): it keeps its switch.
        case $(cat "$dev/class" 2>/dev/null) in 0x06*) ;; *)
            [ -w "$dev/power/wakeup" ] && echo disabled > "$dev/power/wakeup" ;;
        esac
        dev=${dev%/*}
    done
done
# USB devices that are not keyboards (hubs stay as they are: they carry the keyboards): a wireless dongle,
# a Bluetooth adapter, a webcam or a drive has no business waking a sleeping PC. A keyboard has a boot
# keyboard interface (HID, protocol 1).
for dev in /sys/bus/usb/devices/*; do
    case ${dev##*/} in *:*|usb*) continue ;; esac
    [ -w "$dev/power/wakeup" ] || continue
    [ "$(cat "$dev/bDeviceClass" 2>/dev/null)" = 09 ] && continue
    keyboard=0
    for itf in "$dev":*; do
        [ "$(cat "$itf/bInterfaceClass" 2>/dev/null)" = 03 ] &&
            [ "$(cat "$itf/bInterfaceProtocol" 2>/dev/null)" = 01 ] && keyboard=1
    done
    [ "$keyboard" = 1 ] || echo disabled > "$dev/power/wakeup"
done
# Bluetooth adapters never autosuspend (#167): btusb turns USB autosuspend on at probe, and an Intel 7260 that
# slept with a speaker connected answered the next connect with page timeouts and learned of a dead link only
# when A2DP started (supervision timeout, reason 0x08). The Power HAL leaves them alone on battery too.
for dev in /sys/bus/usb/devices/*; do
    case ${dev##*/} in *:*|usb*) continue ;; esac
    [ "$(cat "$dev/bDeviceClass" 2>/dev/null)" = e0 ] || continue
    echo on > "$dev/power/control"
done
# Wired network cards (PCI class 0x0200) wake the PC when their link changes, and the link changes while
# the PC goes to sleep: every suspend of a Latitude 7490 (e1000e) aborted at once. Android has no use for
# wake-on-LAN; Wi-Fi cards are left as they are.
for dev in /sys/bus/pci/devices/*; do
    case $(cat "$dev/class" 2>/dev/null) in 0x0200*) ;; *) continue ;; esac
    [ -w "$dev/power/wakeup" ] && echo disabled > "$dev/power/wakeup"
done
set_mem_sleep
report_pm_trace
exit 0
