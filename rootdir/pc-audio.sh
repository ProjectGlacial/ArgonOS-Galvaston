#!/system/bin/sh
# Sound at boot (init.pc.rc, post-fs, in the background). Android's audio HAL plays and sets levels on
# card 0 only, and a PC's sound card is often not card 0: a GPU's HDMI controller probes first (AMD
# laptops), or the PC speaker took it. Once the cards have settled, the first card with an analog codec
# becomes card 0 (a card keeps its number until its device is bound again), then its playback levels go up
# (pc-mixer: the kernel leaves them at silence).

log() { echo "pc-audio: $*" > /dev/kmsg; }

# Logs the lines read from stdin after the words $*, joined in records under 1 KB: /dev/kmsg refuses a longer
# write, and the line with card 0's levels (about 60 controls) never made it to the log (#431).
log_joined() {
    kmsg_prefix="$* " kmsg_line=
    while read -r kmsg_item; do
        [ $((${#kmsg_prefix} + ${#kmsg_line} + ${#kmsg_item})) -gt 900 ] && { log "$kmsg_prefix$kmsg_line"; kmsg_line=; }
        kmsg_line="$kmsg_line$kmsg_item "
    done
    log "$kmsg_prefix$kmsg_line"
}

# A card that plays through speakers or a headphone jack: an HD Audio codec that is not HDMI or
# DisplayPort, an AC'97 codec (older PCs, and VMware's default ES1371, whose mixer the kernel leaves
# muted: #50), or Intel's SOF.
is_analog() {
    [ -d "$1/codec97#0" ] && return 0
    for codec in "$1"/codec#*; do
        [ -f "$codec" ] && grep -m1 '^Codec:' "$codec" | grep -qviE 'hdmi|displayport' && return 0
    done
    case "$(cat "$1/id")" in sof*) return 0 ;; esac
    is_avs_output "$1" || is_asoc_board "$1"
}

# An ASoC board card (a Steam Deck's acp5x: NAU8821 headset codec and two CS35L41 speaker amplifiers) is
# made by a machine driver, a platform device, and has no HD Audio codec file nor a SOF id (#283): a card on
# the platform bus with a playback PCM that is not HDMI or DisplayPort drives the speakers or the headset.
is_asoc_board() {
    case "$(readlink -f "/sys/class/sound/${1##*/}/device/subsystem")" in */bus/platform) ;; *) return 1 ;; esac
    grep -h '^name:' "$1"/pcm*p/info 2>/dev/null | grep -qviE 'hdmi|displayport'
}

# Intel AVS (Chromebooks from Apollo Lake on) makes a card per codec, with no HD Audio codec file, and
# its probe card takes card 0 with no playback at all (#59): a card of an avs_* driver with a playback
# PCM that is not HDMI drives the speakers or the headset.
is_avs_output() {
    case "$(readlink "/sys/class/sound/${1##*/}/device/driver")" in */avs_*) ;; *) return 1 ;; esac
    grep -h '^name:' "$1"/pcm*p/info 2>/dev/null | grep -qviE 'hdmi|displayport'
}

# VMware's and VirtualBox's emulated sound cards take the audio in bursts and stutter with the HAL's
# usual ALSA buffer (#50). The HAL's buffer is the multiplier times 4096 frames, split in period_count
# periods; tinyalsa starts a stream once half the buffer is filled, and about that much stays queued, so
# the margin against a burst is half the buffer. A VM gets four times the buffer (16384 frames, about
# 170 ms queued) in 8 periods. persist.vendor.pc.audio.period_count and .period_size_multiplier override
# both, to try other sizes on a host. The HAL reads these when it opens the card, so setting them before
# anything plays is in time.
widen_vm_buffer() {
    case "$(cat /sys/class/dmi/id/sys_vendor 2>/dev/null)" in
        "VMware, Inc."|"innotek GmbH"|"Oracle Corporation") ;;
        *) return ;;
    esac
    for _ in $(seq 60); do
        [ "$(getprop ro.persistent_properties.ready)" = true ] && break
        sleep 0.5
    done
    count=$(getprop persist.vendor.pc.audio.period_count 8)
    multiplier=$(getprop persist.vendor.pc.audio.period_size_multiplier 4)
    setprop ro.hardware.audio.tinyalsa.period_count "$count"
    setprop ro.hardware.audio.tinyalsa.period_size_multiplier "$multiplier"
    log "virtual machine: ALSA buffer of $count periods, $multiplier times the HAL's size"
}

find_analog() {
    for card in /proc/asound/card[0-9]*; do
        is_analog "$card" && { echo "${card#/proc/asound/card}"; return; }
    done
}

# Codecs answer a few seconds after their controller: wait until nothing changed for 2 s (20 s at most).
wait_for_cards() {
    previous=- quiet=0
    for _ in $(seq 40); do
        now=$(ls /proc/asound/card*/codec#* /proc/asound/card*/id 2>/dev/null)
        [ "$now" = "$previous" ] && quiet=$((quiet + 1)) || quiet=0
        [ $quiet -ge 4 ] && return
        previous=$now
        sleep 0.5
    done
}

# A SoundWire laptop (SOF) gets its card last: the machine driver (snd-soc-sof-sdw) is loaded after the
# SoundWire codecs', seconds after the controller, and no card exists before that (#162: it showed up one
# second after this script had given up). A DSP controller that is bound with no card yet is waited for
# (40 s at most).
has_dsp_without_card() {
    for device in /sys/bus/pci/drivers/sof-audio-pci-*/0000:*; do
        [ -e "$device" ] || continue
        ls -d "$device"/sound/card* "$device"/*/sound/card* >/dev/null 2>&1 || return 0
    done
    return 1
}

wait_for_dsp_card() {
    for _ in $(seq 80); do
        has_dsp_without_card || return
        sleep 0.5
    done
}

wait_for_card0() {
    for _ in $(seq 40); do
        # An AVS card has its PCMs but no codec file.
        [ -f /proc/asound/card0/id ] && [ -n "$(ls -d /proc/asound/card0/codec#* /proc/asound/card0/pcm*p 2>/dev/null)" ] && return
        sleep 0.25
    done
}

# Unbinds the devices of cards 0..N, binds card N's first (it gets 0), then the others.
# A USB card between them (a DAC plugged in at boot, #317) stays bound and keeps its number: Android pairs the
# USB device with its card meanwhile, and a card that went away and came back renumbered played nothing. None
# holds card 0 (snd_usb_audio's index in kernel/modules.options).
# A controller that vga_switcheroo powered off (a MacBook's NVIDIA HDMI audio with apple_gmux.igd=1, #277) is
# unbound for good: it has no codec to answer, and probing it again would read a powered-off device.
move_to_card0() {
    analog_device=$(readlink -f "/sys/class/sound/card$1/device")
    analog_driver=$(readlink -f "/sys/class/sound/card$1/device/driver")
    others=
    for n in $(seq 0 "$1"); do
        device=$(readlink -f "/sys/class/sound/card$n/device")
        driver=$(readlink -f "/sys/class/sound/card$n/device/driver")
        [ -n "$driver" ] || continue
        [ -f "/proc/asound/card$n/usbid" ] && continue
        powered_off=$(cat "$device/power_state" 2>/dev/null)
        echo "${device##*/}" > "$driver/unbind"
        [ "$n" = "$1" ] || [ "$powered_off" = D3cold ] || others="$others $driver/bind:${device##*/}"
    done
    echo "${analog_device##*/}" > "$analog_driver/bind"
    wait_for_card0
    for other in $others; do
        echo "${other#*:}" > "${other%%:*}"
    done
}

# An HD Audio controller asks for its codec's driver by name while it probes. During coldboot nothing
# dynamic runs yet (the runtime APEX mounts meanwhile), so the request fails and the controller gives up
# without a card: probe those again, now that the module loader works.
probe_again() {
    driver=/sys/bus/pci/drivers/snd_hda_intel
    again=
    for device in "$driver"/0000:*; do
        [ -e "$device" ] || continue
        ls -d "$device"/sound/card* >/dev/null 2>&1 && continue
        echo "${device##*/}" > "$driver/unbind"
        echo "${device##*/}" > "$driver/bind"
        again="$again ${device##*/}"
    done
    [ -n "$again" ] && log "probed again:$again" && wait_for_cards
}

# A codec that idles is powered down, and some firmware (Apple's EFI on a MacBookAir7,2's CS4208, #161) writes
# the codec's subsystem id and pin setup only at power-on: powered down between the probe below and the move
# to card 0, the codec came back with its factory values, the kernel applied no Mac fixup and the speaker
# amplifier (GPIO0) stayed off. The codecs stay powered until the cards are in place.
POWER_SAVE=/sys/module/snd_hda_intel/parameters/power_save

keep_codecs_powered() {
    [ -w "$POWER_SAVE" ] || return 0
    saved_power_save=$(cat "$POWER_SAVE")
    echo 0 > "$POWER_SAVE"
}

restore_power_save() {
    [ -n "$saved_power_save" ] && echo "$saved_power_save" > "$POWER_SAVE"
}

# On a card with a DSP (SOF) the built-in microphones are their own capture PCM, named DMIC, and not the
# headset's on device 0 that the audio HAL opens by default; Intel AVS makes them a card of their own,
# named DMIC (#59). An AMD laptop (Ryzen with the ACP: acp, acp6x, acp63) does the same with a platform card
# of its own that has no playback, and a capture PCM named "DMIC capture dmic-hifi-0" (#303, #292), beside the
# HD Audio card of the speakers. Hand the HAL that PCM (vendor.audio.mic.alsa, read each time a stream opens).
find_mic() {
    grep -lE '^id: DMIC( \(\*\))?$' /proc/asound/card0/pcm*c/info 2>/dev/null | head -n 1 | grep . && return
    for card in /proc/asound/card[0-9]*; do
        [ "$(cat "$card/id")" = DMIC ] || continue
        ls -d "$card"/pcm*c 2>/dev/null | head -n 1 | sed 's|$|/info|'
        return
    done
    find_dmic_pcm
}

# The capture PCM of any card that is not USB and is named for a digital microphone (DMIC or PDM, whatever
# the card's own id is). The exact names above come first: a SOF card has several DMIC PCMs, and only
# one of them is the 48 kHz one.
find_dmic_pcm() {
    for card in /proc/asound/card[0-9]*; do
        [ -f "$card/usbid" ] && continue
        grep -liE '^id: .*(dmic|pdm)' "$card"/pcm*c/info 2>/dev/null | head -n 1 | grep . && return
    done
}

# On a SoundWire card (SOF) the headset jack ("Jack Out") and the speakers ("Speaker") are two playback PCMs,
# and the audio HAL opens device 0, the jack's. Hand the HAL the speakers' PCM (vendor.audio.speaker.alsa,
# read each time a stream opens). A DSP (dynamic) PCM's id carries a " (*)" suffix, "Speaker (*)" in
# /proc/asound/pcm (#162: matching "Speaker" alone published nothing). A card whose speakers are on device 0 (HD Audio) keeps the default.
find_speaker() {
    grep -lE '^id: (Speaker|CS35L41 Stereo Playback.*)( \(\*\))?$' /proc/asound/card0/pcm*p/info 2>/dev/null | head -n 1 | grep .
}

publish_speaker() {
    pcm=$(find_speaker) || return 0
    device=${pcm%p/info}
    device=${device##*/pcm}
    [ "$device" = 0 ] && return 0
    setprop vendor.audio.speaker.alsa "CARD_0_DEV_$device"
    log "speakers on CARD_0_DEV_$device"
}

# Whether card 0's codec has a microphone soldered in: a pin whose default configuration is Fixed (or Both)
# and is a Mic ("Pin Default 0x90a60130: [Fixed] Mic at Int N/A"). A desktop's microphone pins are jacks
# ("[Jack] Mic at Ext Rear"), which have capture PCMs even with nothing plugged in. A card 0 without a
# codec file (not HD Audio) is taken to have one, so nothing changes there.
has_builtin_mic() {
    codecs=$(ls /proc/asound/card0/codec#* 2>/dev/null) || return 0
    [ -n "$codecs" ] || return 0
    echo "$codecs" | while read -r codec; do cat "$codec"; done |
        grep -qE 'Pin Default 0x[0-9a-f]+: \[(Fixed|Both)\] Mic'
}

# The name the HAL takes for a PCM, "CARD_<n>_DEV_<m>", from its /proc/asound/card<n>/pcm<m>c/info.
alsa_name() {
    card=${1#/proc/asound/card}
    card=${card%%/*}
    device=${1%c/info}
    device=${device##*/pcm}
    echo "CARD_${card}_DEV_$device"
}

# Whether USB device $1 is also a keyboard or a mouse: an HID interface of the boot keyboard or mouse
# protocol, or an input device with a pointer's relative axes. The buttons of a USB microphone or headset
# (volume, mute) are neither.
is_keyboard_or_mouse() {
    for interface in "$1"/*:*; do
        [ "$(cat "$interface/bInterfaceClass" 2>/dev/null)" = 03 ] || continue
        case "$(cat "$interface/bInterfaceProtocol" 2>/dev/null)" in 01|02) return 0 ;; esac
    done
    for rel in "$1"/*:*/*/input/input*/capabilities/rel; do
        [ -f "$rel" ] && [ "$(cat "$rel")" != 0 ] && return 0
    done
    return 1
}

# The rank of USB card $1 as a microphone, best first. 0: a microphone, a webcam, a headset. 1: a device
# that plays nothing and is also a keyboard or a mouse, as a TV remote's voice search microphone, which
# hears only while its button is held (#335).
mic_rank() {
    ls -d "/proc/asound/card$1"/pcm*p >/dev/null 2>&1 && { echo 0; return; }
    interface=$(readlink -f "/sys/class/sound/card$1/device")
    is_keyboard_or_mouse "${interface%/*}" && echo 1 || echo 0
}

# A PC without an internal microphone (a desktop) records from a USB one (a webcam, a headset): when
# Android's USB audio path does not take it, the HAL still has to open its capture PCM, and not card 0's
# (a jack with nothing plugged in). The USB card with a capture PCM and the best rank; the microphone in
# use stays while no better one is there (a webcam plugged in later does not take over). A card that only
# plays (a USB DAC) has no capture PCM and is never picked, whatever number it gets (#335).
find_usb_mic() {
    has_builtin_mic && return
    current=$(getprop vendor.audio.mic.alsa)
    best= best_rank=2
    for card in /proc/asound/card[0-9]*; do
        [ -f "$card/usbid" ] || continue
        pcm=$(ls -d "$card"/pcm*c 2>/dev/null | head -n 1)
        [ -n "$pcm" ] || continue
        rank=$(mic_rank "${card#/proc/asound/card}")
        [ "$rank" -lt "$best_rank" ] ||
            { [ "$rank" = "$best_rank" ] && [ "$(alsa_name "$pcm/info")" = "$current" ]; } || continue
        best=$pcm/info best_rank=$rank
    done
    [ -n "$best" ] && echo "$best"
}

# USB audio devices that need a quirk to get their capture PCM, as the kernel's quirk_flags parameter takes
# them: VID:PID:flag|flag, entries joined by ";" (hex ids, flag names of sound/usb/quirks.c). Add a webcam
# here and the whole chain below applies to it. 3938:1390 is the Sonix onn. 4K webcam (#141): its
# descriptors fail the size validation and a mixer control fails, and without both quirks the card ends
# with a control and no capture PCM. Both are also in the kernel's own table (patch 0019) and in
# kernel/modules.options; the module parameters skip_validation and ignore_ctl_error are read-only once
# the module is loaded, and quirk_flags is the one that can still be written.
USB_AUDIO_QUIRKS="3938:1390:skip_validation|ignore_ctl_error"
USB_AUDIO_PARAMETERS=/sys/module/snd_usb_audio/parameters

apply_usb_quirks() {
    [ -w "$USB_AUDIO_PARAMETERS/quirk_flags" ] || return 0
    echo "$USB_AUDIO_QUIRKS" > "$USB_AUDIO_PARAMETERS/quirk_flags"
}

# The capture PCM of a card shows up a moment after its driver binds.
wait_for_capture() {
    for _ in $(seq 6); do
        ls -d "$1"/pcm*c >/dev/null 2>&1 && return 0
        sleep 0.5
    done
    return 1
}

# First try: bind the card's interface to its driver again, now with the quirks in place. Every interface of the
# USB device that the driver holds is unbound first: a streaming interface it keeps is skipped by the new probe,
# and the card came back with no PCM (#317).
rebind_usb_audio() {
    driver=$(readlink -f "$1/driver")
    [ -d "$driver" ] || return 1
    for interface in "${1%/*}"/*:*; do
        [ "$(readlink -f "$interface/driver")" = "$driver" ] && echo "${interface##*/}" > "$driver/unbind"
    done
    echo "${1##*/}" > "$driver/bind"
}

# Second try: the USB device is authorized again, which makes the kernel enumerate it from scratch (the
# webcam's video interface goes away for a moment too).
authorize_usb_audio() {
    device=${1%/*}
    [ -w "$device/authorized" ] || return 1
    echo 0 > "$device/authorized"
    sleep 1
    echo 1 > "$device/authorized"
}

# Last try: the module is loaded again with the options of the working manual reload, which the loader
# also reads from /vendor/lib/modules/modules.options. A module in use (a USB headset that plays) stays.
reload_usb_audio() {
    /system/bin/modprobe -r -d /vendor/lib/modules snd_usb_audio 2>/dev/null
    /system/bin/modprobe -d /vendor/lib/modules snd_usb_audio skip_validation=1 ignore_ctl_error=1 \
        "quirk_flags=$USB_AUDIO_QUIRKS"
}

# Whether a USB device advertises audio input, read from its raw descriptors (the sysfs ep_* files only
# show the current alt setting, and alt setting 0 has no endpoints). It does when an AudioStreaming
# interface (class 01, subclass 02) has an isochronous IN data endpoint (a feedback or implicit feedback
# endpoint of a playback stream does not count), or when the device is a webcam (a video interface next
# to an audio one) whose descriptors failed the size validation (#141). A playback-only DAC does not (#317).
usb_advertises_capture() {
    set -A bytes -- $(od -An -v -tx1 "$1/descriptors" 2>/dev/null)
    i=0 streaming=0 audio=0 video=0
    while [ "$i" -lt "${#bytes[@]}" ]; do
        length=$((16#${bytes[i]}))
        [ "$length" -gt 0 ] || break
        case "${bytes[i + 1]}" in
        04)
            streaming=0
            case "${bytes[i + 5]}:${bytes[i + 6]}" in
            01:02) streaming=1 audio=1 ;;
            01:*) audio=1 ;;
            0e:*) video=1 ;;
            esac
            ;;
        05)
            [ "$streaming" = 1 ] && [ $(((16#${bytes[i + 2]}) & 128)) -ne 0 ] &&
                [ $(((16#${bytes[i + 3]}) & 51)) -eq 1 ] && return 0
            ;;
        esac
        i=$((i + length))
    done
    [ "$audio$video" = 11 ]
}

# A USB audio card whose probe ended with a control and no capture PCM (the webcam's descriptors failed
# at the first probe) gets one step more of the list above each time this runs (#141), with the quirks
# written to the driver first. A card that has a capture PCM, and one whose USB descriptors advertise
# no audio input (a playback-only DAC, #317), are left alone. A step that ends the
# card's life (the card number may change) is followed by the next look, 2 s later.
reprobe_usb_audio() {
    apply_usb_quirks
    for card in /proc/asound/card[0-9]*; do
        [ -f "$card/usbid" ] || continue
        ls -d "$card"/pcm*c >/dev/null 2>&1 && continue
        interface=$(readlink -f "/sys/class/sound/card${card#/proc/asound/card}/device")
        usb_advertises_capture "${interface%/*}" || continue
        for step in rebind_usb_audio authorize_usb_audio reload_usb_audio; do
            case "$reprobed" in *" ${card##*/}/$step "*) continue ;; esac
            reprobed="$reprobed ${card##*/}/$step "
            log "no capture PCM on ${card##*/} ($(cat "$card/usbid")): $step (skip_validation=$(cat "$USB_AUDIO_PARAMETERS/skip_validation" 2>/dev/null))"
            "$step" "$interface" && wait_for_capture "$card"
            break
        done
    done
}

# Sets vendor.audio.mic.alsa to the microphone found, or empty (card 0's default) when there is none left.
# True only when the value changed.
publish_mic() {
    pcm=$(find_mic)
    [ -n "$pcm" ] || pcm=$(find_usb_mic)
    mic=
    [ -n "$pcm" ] && mic=$(alsa_name "$pcm")
    [ "$mic" = "$(getprop vendor.audio.mic.alsa)" ] && return 1
    setprop vendor.audio.mic.alsa "$mic"
    log "microphone on ${mic:-the default of card 0}"
}

# One line for each sound device node ueventd makes or removes (a card plugged in or unplugged).
sound_events() {
    until [ -d /dev/snd ]; do sleep 5; done
    inotifyd - /dev/snd:nd
    log "inotifyd ended ($?): USB microphones are no longer followed"
}

# A USB microphone behind a hub or a monitor's KVM switch comes back with another card number when the
# hub is powered again, and the number it had can go to a DAC that only plays (#335). The microphone is
# picked again once the cards have settled (3 s without a change). A recording that stays open (a voice
# assistant's hotword) keeps reading the PCM it started on, so a new microphone also starts the HAL again
# (audioserver follows); one that goes away with none left only clears the property.
follow_sound_cards() {
    sound_events | while read -r _; do
        while read -r -t 3 _; do :; done
        publish_mic || continue
        [ -n "$mic" ] || continue
        [ "$(getprop init.svc.vendor.audio-hal-aidl)" = running ] || continue
        log "new microphone: the audio HAL starts again"
        setprop ctl.restart vendor.audio-hal-aidl
    done
}

# A USB microphone is not there yet at the first look (a webcam probes seconds after this script starts,
# or after the steps of reprobe_usb_audio): look again for two minutes, until a microphone is published.
# A PC with its own microphone or a DMIC then stays as it is; one that records from USB follows its cards.
follow_usb_mic() {
    reprobed=
    for _ in $(seq 60); do
        [ -n "$(getprop vendor.audio.mic.alsa)" ] && break
        has_builtin_mic && break
        reprobe_usb_audio
        publish_mic
        sleep 2
    done
    has_builtin_mic && return 0
    [ -n "$(find_mic)" ] && return 0
    follow_sound_cards
}

# Who the codec is, for the logs of a PC whose speakers stay silent (#139): a laptop whose amplifier needs
# a quirk of the kernel is told apart by its subsystem id.
log_codec() {
    for codec in /proc/asound/card0/codec#*; do
        [ -f "$codec" ] || continue
        log "$(grep -E '^(Codec|Vendor Id|Subsystem Id):' "$codec" | tr '\n' ' ')"
    done
}

widen_vm_buffer
apply_usb_quirks
wait_for_dsp_card
wait_for_cards
keep_codecs_powered
probe_again
card=$(find_analog)
[ -n "$card" ] || { restore_power_save; log "no analog sound card"; publish_mic; follow_usb_mic; exit 0; }
if [ "$card" != 0 ]; then
    log "card $card ($(cat /proc/asound/card$card/id)) becomes card 0"
    move_to_card0 "$card"
    wait_for_cards
    # The HAL keeps a card it failed to open: start it again (audioserver follows).
    [ "$(getprop init.svc.vendor.audio-hal-aidl)" = running ] && setprop ctl.restart vendor.audio-hal-aidl
fi
restore_power_save
publish_mic
follow_usb_mic &
publish_speaker
log_codec
# The converters of a display's sound (HDMI, DisplayPort) send nothing until each PCM's IEC958 switch is on
# (#283: the PCM opens and plays on a Steam Deck's USB-C monitor, in silence). Cards other than 0 get only
# those switches: their other controls are not ours to move.
apply_digital() {
    for card in /proc/asound/card[0-9]*; do
        [ "${card#/proc/asound/card}" = 0 ] && continue
        grep -qiE '^Codec:.*(hdmi|displayport)' "$card"/codec#* 2>/dev/null || continue
        /vendor/bin/pc-mixer "${card#/proc/asound/card}" digital 2>&1 | log_joined "${card##*/} is $(cat "$card/id"):"
    done
}

# A desktop codec that records from one jack at a time, picked by an "Input Source" enum (Rear Mic, Front Mic,
# Line: a Realtek ALC897, #342), stayed on the rear microphone, and one in the front jack recorded silence.
# A front microphone jack without presence detection (an ALC662's, Misc = NO_PRESENCE: no "Front Mic Jack")
# becomes the source while no detected jack is in, on a card with no internal microphone; "Internal Mic" stays.
# A Chromebook's RT5650 (#431) kept its speaker on with headphones in. "pc-mixer 0 jacks" follows the microphone
# jacks and selects the one plugged in, turns the RT5645 or RT5650 speaker off while the headphone jack is in, and
# a Steam Deck's internal microphone off while a headset is in (#434, pc-mixer.c); on a card with none of these
# it returns at once. It starts again with the levels (a codec driver that binds late makes the controls again),
# and the script waits for it at the end: init kills what is left of a oneshot service once its script exits.
follow_jacks() {
    /vendor/bin/pc-mixer 0 jacks 2>&1 | while read -r line; do log "jacks: $line"; done
}

start_jack_follower() {
    [ -n "$jack_follower" ] && kill -0 "$jack_follower" 2>/dev/null && return
    follow_jacks &
    jack_follower=$!
}

apply_levels() {
    /vendor/bin/pc-mixer 0 2>&1 | log_joined "card 0 is $(cat /proc/asound/card0/id):"
    apply_digital
    start_jack_follower
}

# The driver each HD Audio codec is bound to. A codec file shows up as soon as the codec answers, while its
# own driver (snd_hda_codec_realtek and the like, a module) can bind later and replace the generic one: the
# controls are made again and every switch starts muted, which left the speakers off after the boot's
# levels had been set (#161: a Dell Latitude where pc-mixer by hand fixed it).
codec_drivers() {
    for codec in /sys/bus/hdaudio/devices/*; do
        [ -e "$codec" ] && echo "${codec##*/}=$(readlink "$codec/driver")"
    done
}

# Sets the levels again whenever a codec's driver changes, for the first minute.
keep_levels() {
    bound=$(codec_drivers)
    for _ in $(seq 60); do
        sleep 1
        now=$(codec_drivers)
        [ "$now" = "$bound" ] && continue
        bound=$now
        wait_for_cards
        apply_levels
    done
}

# The output amplifiers of card 0's codecs, node=values, for the log.
amp_outs() {
    for codec in /proc/asound/card0/codec#*; do
        [ -f "$codec" ] && awk '/^Node /{node=$2} /Amp-Out vals/{print node "=" $3 "," $4}' "$codec"
    done | tr '\n' ' '
}

# Once the boot is over the levels go up once more: a Dell Latitude 7420 (Realtek ALC289) had every
# amplifier back at the kernel's silence after the boot, and pc-mixer run by hand then fixed it (#161).
levels_after_boot() {
    until [ "$(getprop sys.boot_completed)" = 1 ]; do sleep 2; done
    sleep 5
    log "after boot, amplifiers: $(amp_outs)"
    apply_levels
}

apply_levels
keep_levels
levels_after_boot
wait
exit 0
