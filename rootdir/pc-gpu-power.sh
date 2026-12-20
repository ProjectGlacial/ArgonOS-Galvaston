#!/system/bin/sh
# The discrete GPU of a hybrid laptop, off when nothing needs it (#189). Runs in post-fs, before the
# composer opens the cards: vga_switcheroo refuses to switch a GPU off while a program holds its card.
# pc.dgpu=on on the kernel command line leaves it all as the firmware has it.

log() { /system/bin/log -t pc-gpu-power "$*"; }

switch=/sys/kernel/debug/vgaswitcheroo/switch

# The PCI address of the GPU that drives a DRM connector, empty when it is not connected.
connected_on() {
    for status in /sys/class/drm/card*-$1-*/status; do
        [ "$(cat "$status" 2>/dev/null)" = connected ] || continue
        # A connector's device is its card (card1); the card's device is the GPU.
        basename "$(readlink -f "${status%/status}/device/device")"
    done
}

# OpenGL draws with the GPU that drives the built-in panel, the one minigbm allocates on (#192): a hybrid
# laptop with the panel on Intel and an AMD card otherwise drew on AMD into Intel buffers it can't read, and
# SurfaceFlinger aborted on "Failed to create a valid texture" (#209). Mesa compares this with the DRM driver.
render_on_panel_gpu() {
    # A hybrid laptop's GPU drivers may still be probing: wait up to 10 s for its panel.
    gpus=$(cat /sys/bus/pci/devices/*/class 2>/dev/null | grep -c '^0x03')
    tries=1
    [ "$gpus" -ge 2 ] && ls /sys/class/power_supply/BAT* >/dev/null 2>&1 && tries=20
    while [ $tries -gt 0 ] && ! render_on_connected_panel; do
        tries=$((tries - 1))
        [ $tries -gt 0 ] && sleep 0.5
    done
    [ $tries -gt 0 ] || publish_screen_render_node
}

# The render node of the GPU that drives the panel. With two GPUs of one driver (AMD iGPU + AMD dGPU) the driver name
# does not tell them apart: Vulkan (ANGLE in Chrome), EGL and the codec2 service all open this node, so every
# buffer is drawn by the GPU that minigbm allocated it on (#398). Left unset when the node cannot be found.
publish_render_node() {
    for node in "$1"/device/drm/renderD*; do
        [ -e "$node" ] || continue
        setprop vendor.pc.gpu.render_node "/dev/dri/$(basename "$node")"
        log "render node of the panel's GPU: /dev/dri/$(basename "$node")"
        return 0
    done
}

# Without a panel (a desktop) the GPU with a connected monitor draws, the one minigbm allocates on: with the monitor on
# the Intel iGPU and nouveau registered last, everything was drawn on NVIDIA into buffers i915 cannot show, and the
# screen stayed black (#290). Of several such GPUs the last render node, as minigbm takes. One render node: no choice.
publish_screen_render_node() {
    set -- /sys/class/drm/renderD*
    [ $# -ge 2 ] || return 0
    chosen=
    for node in "$@"; do
        gpu=$(readlink -f "$node/device")
        for status in /sys/class/drm/card*-*/status; do
            case "$status" in *-Writeback-*) continue ;; esac
            [ "$(cat "$status" 2>/dev/null)" = connected ] || continue
            [ "$(readlink -f "${status%/status}/device/device")" = "$gpu" ] && chosen=$node
        done
    done
    [ -n "$chosen" ] || return 0
    setprop vendor.pc.gpu.render_node "/dev/dri/$(basename "$chosen")"
    log "render node of the screen's GPU: /dev/dri/$(basename "$chosen")"
}

render_on_connected_panel() {
    for status in /sys/class/drm/card*-eDP-*/status /sys/class/drm/card*-LVDS-*/status \
        /sys/class/drm/card*-DSI-*/status; do
        [ "$(cat "$status" 2>/dev/null)" = connected ] || continue
        card=${status%/status}; card=${card%%-*}
        driver=$(basename "$(readlink -f "$card/device/driver")")
        [ -n "$driver" ] || continue
        setprop drm.gpu.vendor_name "$driver"
        log "OpenGL on the panel's GPU: $driver"
        publish_render_node "$card"
        return 0
    done
    return 1
}

# A MacBook with gmux started with apple_gmux.igd=1: its mux sends the panel to the integrated GPU (apple-gmux,
# kernel patch 0024) and the Radeon can go. Without that parameter (the default, as 20261207-1737 never booted
# on a MacBookPro11,5) the Radeon stays the active GPU and nothing is switched. With the panel not on the
# integrated GPU the Radeon goes back to driving it and stays on.
power_off_gmux_gpu() {
    # Only a gmux moves the panel between GPUs. On other hybrid laptops (no mux) "DIS" switches off the GPU that
    # drives the panel: an Intel + NVIDIA laptop booted to a dark panel. A bound gmux shows as its PNP device here.
    ls /sys/bus/pnp/drivers/apple-gmux/ 2>/dev/null | grep -q ':' || return 0
    [ -r "$switch" ] || mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null
    [ -r "$switch" ] || return 1
    for tries in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
        igd=$(sed -n 's/^[0-9]*:IGD:+:[A-Za-z]*:\(.*\)$/\1/p' "$switch")
        discrete=$(grep -c '^[0-9]*:DIS:' "$switch")
        [ -n "$igd" ] && [ "$discrete" -gt 0 ] && break
        sleep 1
    done
    [ -n "$igd" ] || { log "the integrated GPU is not the active one: the discrete GPU stays on"; return 0; }
    for kind in eDP LVDS; do
        [ "$(connected_on $kind | head -n 1)" = "$igd" ] && panel=1
    done
    if [ -z "$panel" ]; then
        # The panel is dark on the integrated GPU: the discrete one takes it back.
        echo DIS > "$switch"
        log "no panel on the integrated GPU: back to the discrete GPU"
        setprop vendor.pc.dgpu back
        return 0
    fi
    echo OFF > "$switch"
    log "discrete GPU off: $(tr '\n' ' ' < "$switch")"
    setprop vendor.pc.dgpu off
}

# Any other discrete AMD GPU that drives no screen: runtime power management lets amdgpu and radeon
# suspend it (and the bridge above, D3cold) while no program uses it.
allow_idle_gpu_suspend() {
    for gpu in /sys/bus/pci/devices/0000:*; do
        [ "$(cat "$gpu/vendor" 2>/dev/null)" = 0x1002 ] || continue
        case "$(cat "$gpu/class" 2>/dev/null)" in 0x03*) ;; *) continue ;; esac
        [ "$(cat "$gpu/boot_vga" 2>/dev/null)" = 1 ] && continue
        address=${gpu##*/}
        [ -n "$(connected_on eDP | grep -x "$address")" ] && continue
        [ -n "$(for kind in DP HDMI-A DVI-D DVI-I VGA LVDS; do connected_on $kind; done | grep -x "$address")" ] && continue
        echo auto > "$gpu/power/control"
        echo auto > "${gpu%.0}.1/power/control" 2>/dev/null
        bridge=$(readlink -f "$gpu/..")
        [ -w "$bridge/power/control" ] && echo auto > "$bridge/power/control"
        log "$address: runtime power management on"
    done
}

case " $(cat /proc/cmdline) " in
    *" pc.dgpu=on "*) render_on_panel_gpu; exit 0 ;;
esac
power_off_gmux_gpu
# After the gmux switch, which can move the panel to the integrated GPU.
render_on_panel_gpu
[ "$(getprop vendor.pc.dgpu)" = off ] || allow_idle_gpu_suspend
exit 0
