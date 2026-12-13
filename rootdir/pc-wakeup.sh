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
exit 0
