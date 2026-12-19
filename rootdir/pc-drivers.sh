#!/system/bin/sh
# Drivers ready before the framework starts (init.pc.rc, post-fs: ueventd has loaded the drivers of
# every device the kernel found).

modules=/vendor/lib/modules

# Modules the kernel asks for by name (a filesystem, a network protocol or link type, a crypto
# algorithm, netfilter parts): the names pc-modprobe.sh loads from now on. Every other request fails
# at once, without running modprobe.
grep -E '^alias (fs-|net-pf-|rtnl-link-|crypto-|nft-|nf-|ipt_|ip6t_|xt_|tcp-|bt-proto-|snd-)' \
    $modules/modules.alias | cut -d' ' -f2 | grep -v '[*?[]' > /dev/pc-modules.byname

# The Wi-Fi module sets up its nl80211 once, when the framework starts: without cfg80211 loaded by
# then (a driver that loads late, a USB adapter plugged in later), Wi-Fi never turns on.
/system/bin/modprobe -d $modules cfg80211

# A PCI device whose driver ueventd could not load while it enumerated the devices (the module failed to
# load that early, #322: a Broadcom BCM4356 with no wlan0, "LoadWithAliases was unable to load pci:...")
# stays without a driver for the whole boot, and the kernel never offers it again. Load the driver by the
# device's alias now, with the blocklist as ueventd has it. Display controllers stay out (the GPU setup
# below and the composer depend on the order they bind in), and so does any device someone pinned to a
# driver (vfio).
is_unbound_pci() {
    [ -e "$1/driver" ] && return 1
    case "$(cat "$1/class" 2>/dev/null)" in 0x03*) return 1 ;; esac
    case "$(cat "$1/driver_override" 2>/dev/null)" in "" | "(null)") return 0 ;; esac
    return 1
}
for device in /sys/bus/pci/devices/0000:*; do
    is_unbound_pci "$device" || continue
    /system/bin/modprobe -b -q -d $modules "$(cat "$device/modalias")"
done

# Drivers that load a second module by name while they probe: ueventd loads them before init gives
# the kernel its module loader back, so that request failed. Each part binds to the driver waiting
# for it, the others stay unused.
[ -d /sys/module/iwlwifi ] && /system/bin/modprobe -a -d $modules iwlmvm iwldvm iwlmld
[ -d /sys/module/brcmfmac ] && /system/bin/modprobe -a -d $modules brcmfmac-wcc brcmfmac-cyw brcmfmac-bca

# An SDIO Broadcom chip (the Bay Trail tablets' BCM43241, #288) is not a driver waiting: its firmware loads
# in the background, and when brcmfmac-wcc is missing then, the driver gives up and releases the chip
# ("brcmf_fwvid_request_module: mod=wcc: failed -2", no wlan0). Now that the part is loaded, probe again
# every SDIO function that has no driver.
if [ -d /sys/module/brcmfmac ]; then
    for function in /sys/bus/sdio/devices/*; do
        [ -e "$function" ] && [ ! -e "$function/driver" ] && echo "${function##*/}" > /sys/bus/sdio/drivers_probe
    done
fi

# Those devices again, now that their driver and the parts it loads by name are there: a driver that
# gave up in its probe (a part missing then) or arrived after the device is bound by writing the device
# to drivers_probe, as the SDIO ones above. This runs once, from init's blocking exec in post-fs, before
# anything unbinds a PCI device on purpose (the NVIDIA 3D controller below, pc-audio.sh's powered-off HDMI
# audio, #27 #53 #277): a probe pass after those would bind them again.
for device in /sys/bus/pci/devices/0000:*; do
    is_unbound_pci "$device" && echo "${device##*/}" > /sys/bus/pci/drivers_probe
done

# The BCM43602 (MacBook Pro 2013-2015) says its 2015 firmware does the WPA handshake itself, then never
# reports the link as authorized: wpa_supplicant gave up after 10 s with a wrong-password error (#100).
# brcmfmac takes feature_disable only when it loads, so it loads again without the firmware supplicant
# (0x82000, as Linux distributions do for this card). Other Broadcom cards keep it.
if grep -qs '^0x43ba$' /sys/bus/pci/drivers/brcmfmac/*/device; then
    /system/bin/modprobe -r -d $modules brcmfmac-wcc brcmfmac-cyw brcmfmac-bca brcmfmac
    /system/bin/modprobe -d $modules brcmfmac feature_disable=0x82000
    /system/bin/modprobe -a -d $modules brcmfmac-wcc brcmfmac-cyw brcmfmac-bca
fi

# A laptop's second GPU from NVIDIA, a 3D controller only (PCI class 0x0302: no outputs), draws nothing
# here, and with nouveau bound it took card0 on the starts where it probed after the integrated GPU:
# SurfaceFlinger and the composer then crashed over and over (the screen flashing, #27). Without a
# driver it has no card, and the integrated GPU is the only one.
for gpu in /sys/bus/pci/drivers/nouveau/0000:*; do
    [ "$(cat "$gpu/class" 2>/dev/null)" = 0x030200 ] && echo "${gpu##*/}" > /sys/bus/pci/drivers/nouveau/unbind
done
# Without nouveau (unbound here, or kept off with nouveau.modeset=0) nothing powers that card down, and it
# stayed on at idle: the laptop ran hot with the fan spinning (#53). Runtime power management lets the PCI
# core turn the card off while no driver uses it, and the bridge above it with it.
for gpu in /sys/bus/pci/devices/0000:*; do
    [ "$(cat "$gpu/vendor" 2>/dev/null)" = 0x10de ] || continue
    [ "$(cat "$gpu/class" 2>/dev/null)" = 0x030200 ] || continue
    [ -e "$gpu/driver" ] && continue
    echo auto > "$gpu/power/control"
    bridge=$(readlink -f "$gpu/..")
    [ -w "$bridge/power/control" ] && echo auto > "$bridge/power/control"
done

# The system tells apps the GPU runs Vulkan. On a GPU no Mesa Vulkan driver runs (an Intel HD 3000, older
# than Mesa's Intel drivers) Chromium believed it, failed to start its GPU process on Vulkan and closed
# (#1). Without a Vulkan GPU the features go away, and apps draw with OpenGL ES. The probe finds the GPU the
# way the Vulkan HAL does, from the render nodes, and loads no Vulkan driver: one that did hung here waiting
# for the allocator service, timed out, and every Intel, NVIDIA and Venus PC lost its Vulkan features (#378).
# A timeout (124) says nothing about the GPU, so the features stay then. GraphicsEnvironment
# (frameworks/base) reads the same feature to keep ANGLE, which only runs on Vulkan, off for apps
# that ask for it (#229).
vulkan=$(/system/bin/timeout 10 /vendor/bin/pc-vulkan-probe)
status=$?
echo "pc-drivers: pc-vulkan-probe exit $status: $vulkan" > /dev/kmsg
case $status in
0 | 124) ;;
*)
    for feature in level version; do
        mount -o bind,ro /vendor/etc/pc-no-vulkan.xml /vendor/etc/permissions/android.hardware.vulkan.$feature.xml
    done
    ;;
esac

# Devices only a module creates, which no uevent asks for: /dev/uinput (Bluetooth remote controls and
# media keys) and /dev/vhost-net (networking of the Linux terminal's VMs).
/system/bin/modprobe -a -d $modules uinput vhost_net

# Android does not use rfkill for Wi-Fi: a radio another system left blocked (airplane mode, the
# laptop's Wi-Fi key) kept the Wi-Fi toggle from ever turning on, and a laptop's own switch blocks
# every radio of its kind, Bluetooth too. Unblock them all, and the default for adapters plugged in
# later (RFKILL_OP_CHANGE_ALL with type 0, every kind).
# ueventd makes /dev/rfkill a moment after rfkill registers it (cfg80211 above can be what loads
# rfkill). Written before that, the redirect left a plain file there for the whole boot and the node
# never came: on an HP ZBook the Bluetooth HAL read these bytes back, could not unblock the radio
# that btusb brings back on resume, and Bluetooth stayed off. Wait for the node, never make the file.
if [ -e /sys/class/misc/rfkill ]; then
    tries=0
    while [ ! -c /dev/rfkill ] && [ $tries -lt 30 ]; do
        sleep 0.1
        tries=$((tries + 1))
    done
fi
[ -c /dev/rfkill ] && printf '\000\000\000\000\000\003\000\000' > /dev/rfkill
for radio in /sys/class/rfkill/rfkill*; do
    echo 0 > "$radio/soft"
done
# VMware's VMMouse (psmouse's VirtualPS/2 protocol) reports absolute positions without BTN_TOUCH,
# which Android has no class for: the pointer did nothing. Switched back to plain ImPS/2 the VMMouse
# turns off, and VMware hands over a relative mouse (its USB mouse, or the PS/2 port). Touchpads on
# real hardware use other protocols and are left alone.
for proto in /sys/bus/serio/devices/serio*/protocol; do
    [ "$(cat "$proto" 2>/dev/null)" = VirtualPS/2 ] && echo -n imps > "$proto"
done
# Laptop keys the AT keyboard sends as codes the kernel does not know (an HP's Fn brightness and microphone mute
# keys): the keys systemd's keyboard hwdb names for this machine, as udev does on Linux (keyboard/pc-keymap.c).
/vendor/bin/pc-keymap
# Hard disks on the BFQ scheduler, as Fedora does. With the kernel's default one, an OptiPlex 390 with
# Android on a hard disk waited up to 2 s for each small write while apps set up in the background,
# a binder call waited 22 s and apps stopped responding (#229). BFQ serves the app on screen first.
for queue in /sys/block/sd*/queue; do
    [ "$(cat "$queue/rotational" 2>/dev/null)" = 1 ] && echo bfq > "$queue/scheduler"
done
# Their read-ahead stays the kernel's (#229): a spinning disk that reports no optimal I/O size
# reads ahead twice its largest request (8 MB on a SATA disk, 2.5 MB on the system's loop device, which
# takes the flag of the disk under it). Measured in a VM on a disk limited to 150 IOPS and 120 MB/s, with
# direct I/O on loop0: a cold Settings start after dropping the page cache took 1.0-1.4 s and read 30 MB
# with those values, 1.1-1.3 s and 28 MB with 512 KB, 1.2-2.0 s and 27 MB with 128 KB. A smaller value
# saves little reading and costs time, so nothing is written here.
exit 0
