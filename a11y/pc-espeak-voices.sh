#!/system/bin/sh
# eSpeak NG's voice data for every person, user 0 (the login screen) included. Started by init (pc-espeak-voices.rc)
# as root, so it needs no activity: the engine's own unpacking is its DownloadVoiceData screen, and Android does not
# start activities in the headless system user (its TtsService asked for the screen there and crashed at every boot).
#
# The engine reads <its device protected storage>/app_voices/espeak-ng-data and wants the version file in it to equal
# its data version (what fetch_a11y.sh put in espeak-ng-data.version). This copies the folder from
# espeak-ng-data.tar for each user whose copy is missing or of another version. Nothing is remembered between runs:
# what is on disk decides, so a copy that failed, was cleared in Settings or came from an older app is redone at the
# next start. It runs at boot (every user that already exists) and when a user folder or the app's folder appears
# (a new person, a first boot). The version file is the last thing to arrive, by a rename of the whole folder, so a
# half copy never counts as done.
#
# PC_ESPEAK_DATA, PC_ESPEAK_ASSETS and PC_ESPEAK_LOCKS only move the paths for a run outside the device.

PKG=com.reecedunn.espeak
ASSETS=${PC_ESPEAK_ASSETS:-/product/etc/pc-espeak}
USER_DE=${PC_ESPEAK_DATA:-/data}/user_de
LOCKS=${PC_ESPEAK_LOCKS:-/dev/pc-espeak-voices}
BASE_FILES="version intonations phondata phonindex phontab en_dict"

say() { log -t pc-espeak-voices "$*" 2>/dev/null || echo "pc-espeak-voices: $*"; }

hasLabels() { [ -e /sys/fs/selinux/enforce ]; }

# installd makes the folder, then gives it its owner and its label with the app's categories: only then is it theirs.
isAppDirReady() {
    [ -d "$1" ] || return 1
    [ "$(stat -c %u "$1")" != 0 ] || return 1
    hasLabels || return 0
    case "$(stat -c %C "$1")" in
        *_data_file:s0:c*) return 0 ;;
    esac
    return 1
}

hasCurrentData() {
    local dir="$1/app_voices/espeak-ng-data" name
    cmp -s "$ASSETS/espeak-ng-data.version" "$dir/version" || return 1
    for name in $BASE_FILES; do
        [ -s "$dir/$name" ] || return 1
    done
}

# Ownership, label and mode of what init made inside the app's folder: the app's, as if it had made it.
giveToApp() { # app folder, path
    local uid gid ctx
    uid=$(stat -c %u "$1") && gid=$(stat -c %g "$1") && ctx=$(stat -c %C "$1") || return 1
    chown -R "$uid:$gid" "$2" || return 1
    hasLabels && { chcon -R "$ctx" "$2" || return 1; }
    find "$2" -type d -exec chmod 700 {} + && find "$2" -type f -exec chmod 600 {} +
}

unpack() { # app folder
    local target="$1/app_voices" staging="$1/app_voices/.espeak-ng-data.new"
    [ -d "$target" ] || { mkdir -m 700 "$target" && giveToApp "$1" "$target"; } || return 1
    rm -rf "$staging"
    mkdir "$staging" && tar -xf "$ASSETS/espeak-ng-data.tar" -C "$staging" && giveToApp "$1" "$staging" \
        && rm -rf "$target/espeak-ng-data" && mv "$staging/espeak-ng-data" "$target/espeak-ng-data"
    local status=$?
    rm -rf "$staging"
    return $status
}

seedUser() { # user id, seconds to wait for the app's folder to be ready
    local appDir="$USER_DE/$1/$PKG" waited=0
    while ! isAppDirReady "$appDir"; do
        [ "$waited" -lt "$2" ] || return 0
        sleep 1
        waited=$((waited + 1))
    done
    hasCurrentData "$appDir" && return 0
    mkdir -p "$LOCKS" && mkdir "$LOCKS/$1" 2>/dev/null || return 0
    unpack "$appDir" && say "eSpeak NG voice data unpacked for user $1" || say "eSpeak NG voice data failed for user $1"
    rmdir "$LOCKS/$1"
}

onEvent() { # watched folder, name that appeared in it
    case "$1" in
        "$USER_DE") seedUser "$2" 120 & ;;
        "$USER_DE"/*) [ "$2" = "$PKG" ] && seedUser "${1##*/}" 120 & ;;
    esac
}

waitFor() { # path, seconds
    local waited=0
    while [ ! -d "$1" ]; do
        [ "$waited" -lt "$2" ] || return 1
        sleep 1
        waited=$((waited + 1))
    done
}

main() {
    [ -s "$ASSETS/espeak-ng-data.tar" ] && [ -s "$ASSETS/espeak-ng-data.version" ] || exit 0
    waitFor "$USER_DE" 120 || exit 0
    rm -rf "$LOCKS"
    # Each user's folder that is already there: its app folder is ready now or soon. One that appears later (a first
    # boot, a new person) is seen by the watches.
    local watches="$USER_DE:n" dir
    for dir in "$USER_DE"/[0-9]*; do
        [ -d "$dir" ] || continue
        watches="$watches $dir:n"
        seedUser "${dir##*/}" 30 &
    done
    inotifyd - $watches | while read -r events dir name; do
        onEvent "$dir" "$name"
    done
}

main
