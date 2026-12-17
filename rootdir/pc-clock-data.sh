#!/system/bin/sh
# The Clock's data when the google-apps add-on comes or goes (#409).
#
# Google's Clock (com.google.android.deskclock) declares original-package com.android.deskclock. Over the microG
# edition, where AOSP's DeskClock has already run, PackageManager gives it DeskClock's package name and data
# (renamed package), and the two alarms.db have the same version (12) with different tables: Google's Clock stopped
# at every start (no such column external_uuid). Removing the add-on gives DeskClock Google's database the same way.
# The old Google apps edition never had DeskClock running before Google's Clock.
#
# Runs in post-fs-data: init_user0 has loaded every user's device-encrypted keys and no app runs yet. A database
# the other clock wrote is cleared for that user, as "Clear storage" in Settings would. Google's Clock keeps its
# data in device-encrypted storage (user_de); the credential-encrypted folder is cleared too when it can be read
# (an install without encryption).

PKG=com.android.deskclock
GOOGLE_CLOCK_DIRS=/system/product/priv-app/DesktopPrebuiltDeskClockGoogle_*

log() { echo "pc-clock-data: $*" > /dev/kmsg; }

is_google_clock_installed() {
    for dir in $GOOGLE_CLOCK_DIRS; do
        [ -d "$dir" ] && return 0
    done
    return 1
}

# Which clock wrote the database: "google" (its alarm_templates has external_uuid), "aosp" (alarm_templates
# without it), or nothing when there is no database or its tables are not readable yet. SQLite keeps the
# CREATE TABLE text in the file, or in the write-ahead log before a checkpoint.
find_database_writer() {
    db=$1/databases/alarms.db
    [ -f "$db" ] || return 0
    if cat "$db" "$db-wal" 2>/dev/null | grep -qF external_uuid; then
        echo google
    elif cat "$db" "$db-wal" 2>/dev/null | grep -qF alarm_templates; then
        echo aosp
    fi
}

clear_folder() {
    [ -d "$1" ] || return 0
    find "$1" -mindepth 1 -maxdepth 1 -exec rm -rf {} +
    log "cleared $1"
}

if is_google_clock_installed; then
    other=aosp
else
    other=google
fi

for de in /data/user_de/*/$PKG; do
    [ -d "$de" ] || continue
    [ "$(find_database_writer "$de")" = "$other" ] || continue
    user=${de#/data/user_de/}
    user=${user%%/*}
    log "user $user: alarms.db is the $other clock's"
    clear_folder "$de"
    clear_folder "/data/user/$user/$PKG"
done
exit 0
