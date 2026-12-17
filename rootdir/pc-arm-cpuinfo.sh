#!/system/bin/sh
# The CPU list ARM apps read as /proc/cpuinfo, with one entry per CPU of this PC (pc-arm-cpuinfo.rc, post-fs-data,
# before zygote; issue #402).
#
# The ARM translators answer /proc/cpuinfo with a fixed file: libndk_translation (arm64) with
# /system/etc/berberis/cpuinfo.arm64.txt (2 CPUs), Houdini (32-bit ARM) with /system/lib/arm/cpuinfo (4 CPUs).
# /sys/devices/system/cpu is not translated, so an app sees the real number of CPUs there. The cpuinfo library
# (XNNPack, TensorFlow Lite, LiteRT) reads both, and when CPUs in sysfs are missing from /proc/cpuinfo it counts no L2
# cache in one pass and then writes one in the next: TikTok's LiteRT crashed with a NULL write in
# cpuinfo_arm_linux_init on an 8-thread laptop.
#
# For each translator file this writes the same file with the CPUs in /sys/devices/system/cpu/present: its header,
# its first CPU entry once per CPU with that CPU's number, and its footer. init binds the results over the
# translators' files (pc-arm-cpuinfo.rc). Run again over its own output, it writes the same thing.
#
# PC_ARM_CPUINFO_ROOT (prefix of the translator files), PC_ARM_CPUINFO_SYS and PC_ARM_CPUINFO_OUT let it run
# on a development machine.

root=${PC_ARM_CPUINFO_ROOT:-}
sys_cpu=${PC_ARM_CPUINFO_SYS:-/sys/devices/system/cpu}
out_dir=${PC_ARM_CPUINFO_OUT:-/dev/pc-arm-cpuinfo}

# translator file:name of the result in $out_dir (pc-arm-cpuinfo.rc binds each name over its file)
targets="/system/etc/berberis/cpuinfo.arm64.txt:cpuinfo.arm64.txt /system/lib/arm/cpuinfo:cpuinfo.arm"

nl='
'

log() {
    [ -w /dev/kmsg ] && echo "pc-arm-cpuinfo: $*" > /dev/kmsg
    return 0
}

is_number() {
    case "$1" in
        '' | *[!0-9]*) return 1 ;;
    esac
    return 0
}

# "0-3,6,8-9" (the kernel's CPU list format) -> one CPU number a line.
expand_cpu_list() {
    old_ifs=$IFS
    IFS=,
    set -- $1
    IFS=$old_ifs
    for part in "$@"; do
        first=${part%-*}
        last=${part#*-}
        is_number "$first" && is_number "$last" || return 1
        cpu=$first
        while [ "$cpu" -le "$last" ]; do
            echo "$cpu"
            cpu=$((cpu + 1))
        done
    done
}

read_present_cpus() {
    list=
    read -r list < "$sys_cpu/present" 2>/dev/null
    [ -n "$list" ] || return 1
    expand_cpu_list "$list"
}

is_processor_line() {
    case "$1" in
        processor*:*) return 0 ;;
    esac
    return 1
}

append_line() {
    eval "current=\$$1"
    if [ -z "$current" ]; then
        eval "$1=\$2"
        return 0
    fi
    eval "$1=\$current\$nl\$2"
}

# Splits a translator file into header (lines before the first CPU), entry (the first CPU's lines after its
# "processor" line), processor_key (that line up to the colon) and footer (lines after the last CPU's entry).
parse_cpuinfo() {
    header= entry= footer= processor_key= state=header
    while IFS= read -r line || [ -n "$line" ]; do
        case "$state" in
            header)
                if is_processor_line "$line"; then
                    processor_key=${line%%:*}
                    state=entry
                    continue
                fi
                append_line header "$line"
                ;;
            entry)
                [ -z "$line" ] && state=between && continue
                append_line entry "$line"
                ;;
            other_entry)
                [ -z "$line" ] && state=between
                ;;
            between)
                is_processor_line "$line" && state=other_entry && continue
                [ -z "$line" ] && continue
                append_line footer "$line"
                state=footer
                ;;
            footer)
                append_line footer "$line"
                ;;
        esac
    done < "$1"
    [ -n "$processor_key" ] && [ -n "$entry" ]
}

write_cpuinfo() {
    [ -n "$header" ] && printf '%s\n' "$header"
    separator=
    for cpu in $cpus; do
        printf '%s' "$separator"
        printf '%s: %s\n%s\n' "$processor_key" "$cpu" "$entry"
        separator=$nl
    done
    [ -n "$footer" ] && printf '\n%s\n' "$footer"
    return 0
}

build_target() {
    source=$root${1%%:*}
    name=${1#*:}
    [ -r "$source" ] || return 0
    if ! parse_cpuinfo "$source"; then
        log "$source has no CPU entry, left as it is"
        return 0
    fi
    write_cpuinfo > "$out_dir/$name" || { log "cannot write $out_dir/$name"; return 0; }
    log "$name: $cpu_count CPUs"
}

cpus=$(read_present_cpus) || { log "cannot read $sys_cpu/present"; exit 0; }
[ -n "$cpus" ] || { log "no CPU in $sys_cpu/present"; exit 0; }
set -- $cpus
cpu_count=$#
mkdir -p "$out_dir" 2>/dev/null
for target in $targets; do
    build_target "$target"
done
exit 0
