#!/system/bin/sh
# The Play Store back in the headless system user (user 0) on installs where 20261204-1506 took it out
# (#123): the Play Store of the person's user starts its installs through a service of user 0's Play
# Store (MultiUserCoordinatorService), and without it every install stayed pending (#138).
#
# On a hard disk this waits until someone has signed in (#229): installing a package in user 0 sends
# its package broadcasts there, and user 0's apps then read from the disk while the login screen and
# the person's apps start. Nothing needs the Play Store in user 0 before a sign-in.

[ "$(getprop ro.fw.mu.headless_system_user)" = true ] || exit 0

# Whether the disk that holds /data (a folder or an image in the install folder) spins: a partition's
# queue is its disk's, one folder up, and a loop device reports the flag of the disk under it.
data_disk_rotational() {
    dev=$(mountpoint -d /data)
    cat "/sys/dev/block/$dev/queue/rotational" "/sys/dev/block/$dev/../queue/rotational" 2>/dev/null | grep -qx 1
}

# The login screen is user 0; signing in switches to the person's user.
someone_signed_in() {
    user=$(am get-current-user 2>/dev/null)
    [ -n "$user" ] && [ "$user" != 0 ]
}

log() { echo "pc-headless-apps: $*" > /dev/kmsg; }

if data_disk_rotational && ! someone_signed_in; then
    log "hard disk: waiting for a sign-in"
    until someone_signed_in; do
        sleep 10
    done
    log "signed in, going on"
fi

pm list packages --user 0 com.android.vending | grep -qx 'package:com.android.vending' && exit 0
pm install-existing --user 0 com.android.vending > /dev/kmsg 2>&1
