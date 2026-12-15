#!/system/bin/sh
# Keeps the logs of the last three boots in $1 (default /metadata/pc-logs, the install folder's
# metadata/pc-logs on the PC's own partition): boot-1 is this boot, boot-3 the oldest.
# pc-init normally made this boot's folder already, with the kernel's log from the start
# (kernel.txt) and the boot's id; the folders move down here only when it could not.
dir=${1:-/metadata/pc-logs}
mkdir -p "$dir"
read -r this_boot < /proc/sys/kernel/random/boot_id
read -r logged_boot < "$dir/boot-1/boot_id" 2>/dev/null

rotate() {
	[ "$this_boot" = "$logged_boot" ] && return 0
	rm -rf "$dir/boot-3"
	[ -d "$dir/boot-2" ] && mv "$dir/boot-2" "$dir/boot-3"
	[ -d "$dir/boot-1" ] && mv "$dir/boot-1" "$dir/boot-2"
	mkdir -p "$dir/boot-1"
}

# A kernel panic leaves its last kernel messages in UEFI variables (efi_pstore), which show up in
# /sys/fs/pstore on the next boot. They go to the boot that crashed (boot-2/pstore) and are deleted,
# which frees the variables: nothing else on Android clears them, and the firmware's space is small.
save_pstore() {
	ls /sys/fs/pstore/* >/dev/null 2>&1 || return 0
	crashed="$dir/boot-2"
	[ -d "$crashed" ] || crashed="$dir/boot-1"
	mkdir -p "$crashed/pstore"
	cp /sys/fs/pstore/* "$crashed/pstore/" && rm -f /sys/fs/pstore/*
}

# The firmware's ACPI tables that describe the devices, the DSDT and every SSDT (dynamic ones too, loaded at boot),
# for sleep and wake bugs inside the firmware's methods (#326: _PS0 of a MacBook's USB controller ran into its loop
# timeout). They are named the way `acpidump -b` names them, so `iasl -d dsdt.dat` reads them, and the Diagnostics zip
# carries them unchanged. Only these: other tables hold nothing about the devices, and MSDM holds a Windows key.
save_acpi_tables() {
	tables=/sys/firmware/acpi/tables
	acpi=$dir/acpi
	rm -rf "$acpi"
	mkdir -p "$acpi" || return 0
	for table in "$tables"/DSDT "$tables"/SSDT* "$tables"/dynamic/SSDT*; do
		[ -f "$table" ] || continue
		name=${table#"$tables"/}
		cp "$table" "$acpi/$(echo "$name" | tr 'A-Z/' 'a-z_').dat"
	done
}

# The Diagnostics app (system uid) saves these logs in its zip: the folders belong to the system group and
# pass it on to the files logcat makes later (setgid; its umask leaves them readable by the group).
share_with_system() {
	chown -R root:system "$dir"
	chmod 2750 "$dir" "$dir"/boot-*
	chmod 0640 "$dir"/boot-*/*.txt* "$dir"/boot-*/boot_id
	[ -d "$dir/boot-2/pstore" ] && chmod 2750 "$dir/boot-2/pstore" && chmod 0640 "$dir"/boot-2/pstore/*
	chmod 2750 "$dir/acpi" && chmod 0640 "$dir"/acpi/*
} 2>/dev/null

rotate
save_pstore
save_acpi_tables
share_with_system
exit 0
