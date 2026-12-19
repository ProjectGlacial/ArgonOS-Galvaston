/*
 * pc-radio-keys: a laptop's airplane mode, Wi-Fi and Bluetooth keys go to Android's own switches (init.pc.rc).
 *
 * Linux's rfkill-input acts on those keys by itself: KEY_RFKILL soft-blocks every radio, KEY_WLAN the Wi-Fi ones,
 * KEY_BLUETOOTH the Bluetooth ones. Android does not follow rfkill: after the wireless key of an HP ZBook Studio G5
 * (KEY_RFKILL, from HP's wireless hotkeys), Wi-Fi and Bluetooth stayed blocked and could not be turned on again
 * until a restart. As a Linux desktop does, this keeps /dev/rfkill open with RFKILL_IOCTL_NOINPUT, which stops
 * rfkill-input for as long as it is open, and hands each press to pc-radios.sh, which flips the switch Quick
 * Settings flips, so Android's state and the radios stay the same:
 *   KEY_RFKILL: airplane mode on or off; KEY_WLAN: Wi-Fi; KEY_BLUETOOTH: Bluetooth;
 *   SW_RFKILL_ALL (a radio slider): airplane mode on when it turns the radios off, off when it turns them on.
 * A press that comes within a second of another is the same press: some laptops send one key from two devices
 * (an HP's keyboard and its wireless hotkeys).
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <android/log.h>
#include <linux/input.h>
#include <linux/rfkill.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "pc-radio-keys", __VA_ARGS__)

#define MAX_DEVICES 32
#define LONG_BITS (sizeof(unsigned long) * 8)
#define TEST_BIT(bit, array) (((array)[(bit) / LONG_BITS] >> ((bit) % LONG_BITS)) & 1)

/* fds[0]: inotify on /dev/input; fds[1]: /dev/rfkill (-1 until it opens); then the input devices. */
static struct pollfd fds[2 + MAX_DEVICES];
static char names[2 + MAX_DEVICES][32];
static int nfds = 2;

/* The device, when it reports one of the keys or the slider. */
static void add_device(const char *name) {
    char path[64];
    for (int i = 2; i < nfds; i++)
        if (!strcmp(names[i], name))
            return;
    if (nfds == 2 + MAX_DEVICES)
        return;
    snprintf(path, sizeof(path), "/dev/input/%s", name);
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return;
    unsigned long keys[KEY_MAX / LONG_BITS + 1] = {0};
    unsigned long switches[SW_MAX / LONG_BITS + 1] = {0};
    ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys);
    ioctl(fd, EVIOCGBIT(EV_SW, sizeof(switches)), switches);
    if (!TEST_BIT(KEY_RFKILL, keys) && !TEST_BIT(KEY_WLAN, keys) && !TEST_BIT(KEY_BLUETOOTH, keys) &&
        !TEST_BIT(SW_RFKILL_ALL, switches)) {
        close(fd);
        return;
    }
    fds[nfds] = (struct pollfd){.fd = fd, .events = POLLIN};
    snprintf(names[nfds], sizeof(names[nfds]), "%s", name);
    nfds++;
    LOG("watching %s", name);
}

static void remove_device(int i) {
    close(fds[i].fd);
    nfds--;
    fds[i] = fds[nfds];
    memcpy(names[i], names[nfds], sizeof(names[i]));
}

static void scan_devices(void) {
    DIR *dir = opendir("/dev/input");
    struct dirent *entry;
    while (dir && (entry = readdir(dir)))
        if (!strncmp(entry->d_name, "event", 5))
            add_device(entry->d_name);
    if (dir)
        closedir(dir);
}

static void read_inotify(void) {
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    ssize_t len = read(fds[0].fd, buf, sizeof(buf));
    for (char *p = buf; len > 0 && p < buf + len;) {
        struct inotify_event *event = (struct inotify_event *)p;
        if (event->len && !strncmp(event->name, "event", 5))
            add_device(event->name);
        p += sizeof(*event) + event->len;
    }
}

/* Takes rfkill-input off the keys. The events queued on the file are only read to free them. */
static void open_rfkill(void) {
    int fd = open("/dev/rfkill", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return;
    // A kernel without rfkill-input refuses the ioctl: there is nothing to stop then.
    if (ioctl(fd, RFKILL_IOCTL_NOINPUT) < 0)
        LOG("no rfkill-input to stop: %s", strerror(errno));
    else
        LOG("rfkill-input off, radio keys go to Android");
    fds[1].fd = fd;
}

static void drain_rfkill(void) {
    struct rfkill_event event;
    while (read(fds[1].fd, &event, sizeof(event)) > 0)
        ;
}

static void run_action(const char *action) {
    LOG("%s", action);
    if (fork() == 0) {
        execl("/vendor/bin/pc-radios.sh", "pc-radios.sh", "key", action, (char *)NULL);
        _exit(127);
    }
}

/* Keys only: a slider reports where it is, not a press. */
static int is_repeat_press(void) {
    static struct timespec last;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int repeat = (last.tv_sec || last.tv_nsec) &&
                 (now.tv_sec - last.tv_sec) * 1000 + (now.tv_nsec - last.tv_nsec) / 1000000 < 1000;
    last = now;
    return repeat;
}

static const char *key_action(unsigned code) {
    switch (code) {
        case KEY_RFKILL:
            return "rfkill";
        case KEY_WLAN:
            return "wlan";
        case KEY_BLUETOOTH:
            return "bluetooth";
        default:
            return NULL;
    }
}

static void read_device(int i) {
    struct input_event events[16];
    ssize_t len = read(fds[i].fd, events, sizeof(events));
    if (len < 0) {
        if (errno != EAGAIN && errno != EINTR)
            remove_device(i);
        return;
    }
    for (size_t n = 0; n < (size_t)len / sizeof(events[0]); n++) {
        const struct input_event *ev = &events[n];
        const char *action = ev->type == EV_KEY && ev->value == 1 ? key_action(ev->code) : NULL;
        if (action && !is_repeat_press())
            run_action(action);
        if (ev->type == EV_SW && ev->code == SW_RFKILL_ALL)
            run_action(ev->value ? "switch-on" : "switch-off");
    }
}

int main(void) {
    signal(SIGCHLD, SIG_IGN);
    fds[0] = (struct pollfd){.fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC), .events = POLLIN};
    if (fds[0].fd >= 0)
        inotify_add_watch(fds[0].fd, "/dev/input", IN_CREATE);
    fds[1] = (struct pollfd){.fd = -1, .events = POLLIN};
    scan_devices();
    for (;;) {
        if (fds[1].fd < 0)
            open_rfkill();
        // Until the rfkill module is there, its node is tried again every 2 seconds.
        if (poll(fds, nfds, fds[1].fd < 0 ? 2000 : -1) < 0 && errno != EINTR)
            return 1;
        for (int i = nfds - 1; i >= 2; i--)
            if (fds[i].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))
                read_device(i);
        if (fds[1].fd >= 0 && (fds[1].revents & POLLIN))
            drain_rfkill();
        if (fds[0].revents & POLLIN)
            read_inotify();
    }
}
