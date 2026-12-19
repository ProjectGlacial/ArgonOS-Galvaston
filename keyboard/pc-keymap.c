/*
 * pc-keymap [HWDB]: names for the laptop keys the AT keyboard sends as codes the kernel does not know (pc-drivers.sh,
 * at boot).
 *
 * atkbd knows the keys of a standard keyboard. The extra keys of a laptop (brightness, microphone mute, display switch)
 * are codes each maker picks, and atkbd reports them as "Unknown key pressed": the Fn brightness keys of an HP ZBook
 * Studio G5 did nothing. On Linux, udev names them from systemd's keyboard hwdb (60-keyboard.hwdb, shipped unchanged
 * in /vendor/etc/hwdb, see NOTICE.md), whose entries match the machine's DMI data. This does the same for the AT
 * keyboard: each KEYBOARD_KEY_<code>=<key> of the entries that match it is set with EVIOCSKEYCODE, and a key written
 * "!<key>" also goes on the keyboard's force_release list (keys whose release the keyboard never sends).
 *
 * The lookups are udev's (60-evdev.rules), in its order, and a later one wins for the same code: "evdev:" + the input
 * device's modalias, "evdev:atkbd:" + the DMI modalias, "evdev:name:<name>:" + the DMI modalias, and
 * "evdev:name:<name>:phys:<phys>:ev:<ev>:" + the DMI modalias. Within the file the later line wins, as in the hwdb.
 */
#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <android/log.h>
#include <linux/input.h>

#include "pc-keymap-keys.h"

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "pc-keymap", __VA_ARGS__)

#define MAX_KEYS 512

/* One KEYBOARD_KEY_ entry: keycode -1 when the entry only asks for a forced release ("!"). */
static struct mapping {
    unsigned scancode;
    int keycode;
    int release;
} maps[MAX_KEYS];
static int nmaps;

/* The first line of a sysfs attribute, without its newline; "" when it cannot be read. */
static void read_attr(const char *path, char *buf, size_t size) {
    FILE *f = fopen(path, "re");
    buf[0] = '\0';
    if (!f)
        return;
    if (!fgets(buf, size, f))
        buf[0] = '\0';
    fclose(f);
    buf[strcspn(buf, "\n")] = '\0';
}

static int lookup_key(const char *name) {
    for (size_t i = 0; i < sizeof(key_names) / sizeof(key_names[0]); i++)
        if (!strcmp(key_names[i].name, name))
            return key_names[i].code;
    char *end;
    unsigned long code = strtoul(name, &end, 0);
    return end == name || *end || code > KEY_MAX ? -1 : (int)code;
}

static void set_mapping(unsigned scancode, const char *value) {
    int release = value[0] == '!';
    int keycode = -1;
    if (release)
        value++;
    if (*value && (keycode = lookup_key(value)) < 0) {
        LOG("unknown key name %s for code 0x%x", value, scancode);
        return;
    }
    int i = 0;
    while (i < nmaps && maps[i].scancode != scancode)
        i++;
    if (i == MAX_KEYS)
        return;
    maps[i] = (struct mapping){scancode, keycode, release};
    if (i == nmaps)
        nmaps++;
}

/* The KEYBOARD_KEY_ lines of every record of the hwdb with a match line that matches lookup. */
static void apply_lookup(FILE *hwdb, const char *lookup) {
    char line[512];
    int matched = 0, in_data = 0;
    rewind(hwdb);
    while (fgets(line, sizeof(line), hwdb)) {
        if (line[0] == '#')
            continue;
        line[strcspn(line, "#\n")] = '\0';
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t'))
            line[--len] = '\0';
        if (!len) {
            matched = in_data = 0;
            continue;
        }
        if (line[0] != ' ') {
            if (in_data)
                matched = in_data = 0;
            if (!fnmatch(line, lookup, 0))
                matched = 1;
            continue;
        }
        in_data = 1;
        char *key = line + strspn(line, " ");
        char *value = strchr(key, '=');
        if (!matched || strncmp(key, "KEYBOARD_KEY_", 13) || !value)
            continue;
        *value++ = '\0';
        char *end;
        unsigned long scancode = strtoul(key + 13, &end, 16);
        if (end != key + 13 && !*end)
            set_mapping(scancode, value);
    }
}

/* Appends the forced releases to the keyboard's list, as udev does (atkbd's force_release attribute). */
static void add_force_release(const char *event) {
    char path[PATH_MAX], list[4096 + 12 * MAX_KEYS];
    snprintf(path, sizeof(path), "/sys/class/input/%s/device/device/force_release", event);
    read_attr(path, list, 4096);
    size_t len = strlen(list);
    int added = 0;
    for (int i = 0; i < nmaps; i++) {
        if (!maps[i].release)
            continue;
        len += snprintf(list + len, sizeof(list) - len, "%s%u", len ? "," : "", maps[i].scancode);
        added = 1;
    }
    if (!added)
        return;
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0 || write(fd, list, strlen(list)) < 0)
        LOG("%s: cannot write force_release", event);
    if (fd >= 0)
        close(fd);
}

static void map_keyboard(FILE *hwdb, const char *event, const char *dmi) {
    char path[PATH_MAX], modalias[4096], name[256], phys[256], ev[64], lookup[8192];
    snprintf(path, sizeof(path), "/sys/class/input/%s/device/modalias", event);
    read_attr(path, modalias, sizeof(modalias));
    snprintf(path, sizeof(path), "/sys/class/input/%s/device/name", event);
    read_attr(path, name, sizeof(name));
    snprintf(path, sizeof(path), "/sys/class/input/%s/device/phys", event);
    read_attr(path, phys, sizeof(phys));
    snprintf(path, sizeof(path), "/sys/class/input/%s/device/capabilities/ev", event);
    read_attr(path, ev, sizeof(ev));

    nmaps = 0;
    snprintf(lookup, sizeof(lookup), "evdev:%s", modalias);
    apply_lookup(hwdb, lookup);
    snprintf(lookup, sizeof(lookup), "evdev:atkbd:%s", dmi);
    apply_lookup(hwdb, lookup);
    snprintf(lookup, sizeof(lookup), "evdev:name:%s:%s", name, dmi);
    apply_lookup(hwdb, lookup);
    snprintf(lookup, sizeof(lookup), "evdev:name:%s:phys:%s:ev:%s:%s", name, phys, ev, dmi);
    apply_lookup(hwdb, lookup);
    if (!nmaps)
        return;

    snprintf(path, sizeof(path), "/dev/input/%s", event);
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        LOG("%s: cannot open %s", event, path);
        return;
    }
    for (int i = 0; i < nmaps; i++) {
        if (maps[i].keycode < 0)
            continue;
        unsigned codes[2] = {maps[i].scancode, (unsigned)maps[i].keycode};
        if (ioctl(fd, EVIOCSKEYCODE, codes) < 0)
            LOG("%s: cannot map code 0x%x to key %d", event, codes[0], codes[1]);
        else
            LOG("%s (%s): code 0x%x is key %d", event, name, codes[0], codes[1]);
    }
    close(fd);
    add_force_release(event);
}

/* The AT keyboard: an input device whose serio port is driven by atkbd. */
static int is_atkbd(const char *event) {
    char path[PATH_MAX], target[PATH_MAX];
    snprintf(path, sizeof(path), "/sys/class/input/%s/device/device/driver", event);
    ssize_t len = readlink(path, target, sizeof(target) - 1);
    if (len < 0)
        return 0;
    target[len] = '\0';
    const char *driver = strrchr(target, '/');
    return !strcmp(driver ? driver + 1 : target, "atkbd");
}

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/vendor/etc/hwdb/60-keyboard.hwdb";
    FILE *hwdb = fopen(path, "re");
    if (!hwdb) {
        LOG("cannot open %s", path);
        return 1;
    }
    char dmi[1024];
    read_attr("/sys/class/dmi/id/modalias", dmi, sizeof(dmi));
    DIR *dir = opendir("/sys/class/input");
    struct dirent *entry;
    while (dir && (entry = readdir(dir)))
        if (!strncmp(entry->d_name, "event", 5) && is_atkbd(entry->d_name))
            map_keyboard(hwdb, entry->d_name, dmi);
    if (dir)
        closedir(dir);
    fclose(hwdb);
    return 0;
}
