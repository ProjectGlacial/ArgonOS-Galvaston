/*
 * pc-init: the initrd's /init for LineageOS installed into a folder.
 *
 * GRUB loads the kernel and this initrd from the install folder. pc-init finds the partition that
 * holds the folder, mounts the system (system.img through a loop device, or the extracted system/
 * folder) as the Android root, mounts the user data (data.img, the userdata/ folder, or RAM for the
 * live ISO) on its /data and the install folder's metadata (metadata.img or the metadata/ folder) on its /metadata,
 * switch_roots into it, prepares what Android's first stage would and runs `init selinux_setup`.
 *
 * Kernel command line:
 *   pc.src=DIR      install folder, relative to the partition root (default: lineage)
 *   pc.live=1       keep user data in RAM (the live ISO)
 *   pc.apex_reset=1 once: remove /data/apex/decompressed before Android starts (a boot loop after a power cut)
 *   pc.previous=1   boot the system kept from before the last update (system.old.img / system.old/)
 *   pc.persist=1    with pc.live=1: keep user data in LineageOS/userdata.img on the stick instead of RAM;
 *                   the first boot asks its size and creates it
 *   iso-scan/filename=PATH  the live ISO is this file on some partition (multiboot sticks); without it,
 *                   pc-init also looks for our ISO (volume label LINEAGE_PC) at the root and one
 *                   folder down of every partition, as Ventoy keeps them
 *   pc.id=ID        only accept a folder holding install-ID.id (written by the installer; the live ISO
 *                   uses pc.id=live), so an installed system and the live USB stick never get mixed up
 *   pc.addons=0     with pc.live=1: leave out the add-on zips in lineage-pc-addons/ on the stick
 *   pc.ksu=0        start without KernelSU, whose module (the system's /vendor/lib/modules/kernelsu.ko) is
 *                   otherwise loaded before Android starts unless Settings turned it off (/metadata/pc-ksu.off);
 *                   the boot entry "without KernelSU" has it, the way back when a KernelSU module stops the start;
 *                   pc.ksu=1 loads it even when Settings turned it off
 *
 * With pc.live=1 the folder's kernel must also be the running one (the bzImage's version text against
 * uname), so an older live ISO kept on an internal disk is skipped and the stick that was booted is found.
 *
 * Host test modes:
 *   pc-init --cmdline CMDLINE   print the parsed options
 *   pc-init --plan ROOT CMDLINE print what would be mounted from a partition mounted at ROOT
 *   pc-init --isos ROOT CMDLINE print our ISO files found on a partition mounted at ROOT
 *   pc-init --first-stage       print the first-stage steps run before `init selinux_setup`
 *   pc-init --lowerdir COUNT    print the overlay options for COUNT add-ons
 *   pc-init --live-logs         print the steps that put the live ISO's boot logs on the stick
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <poll.h>
#include <time.h>
#include <linux/loop.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/kd.h>
#include <linux/fb.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <stdint.h>
#include <sys/mman.h>
#include <grp.h>
#include <sys/mount.h>
#include <sys/sysmacros.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define DEFAULT_SRC "lineage"
#define SRC_MOUNT "/mnt/src"
#define ISO_MOUNT "/mnt/iso"
#define ANDROID_ROOT "/android"
/* With add-ons the system is mounted here and the Android root is an overlay of the add-ons
 * (ADDON_MOUNT/<n>) over it. */
#define SYSTEM_MOUNT "/mnt/system"
#define ADDON_MOUNT "/mnt/addon"
#define MAX_ADDONS 8
#define FIND_TRIES 60
/* The live ISO's boot logs: this folder at the root of the partition holding the ISO. */
#define LIVE_LOGS "lineage-pc-logs"
/* The live ISO's persistent user data (pc.persist=1): an ext4 image in this folder of the same partition.
 * The first boot asks its size, copies in a small empty ext4 (the template build_iso.py puts in the
 * initrd: its non-zero blocks only), grows the file and then the file system, online. */
#define PERSIST_DIR "LineageOS"
#define PERSIST_IMAGE SRC_MOUNT "/" PERSIST_DIR "/userdata.img"
#define PERSIST_TEMPLATE "/persist/userdata.pcx"
#define PERSIST_MAGIC "PCX1"
#define GIB (1ULL << 30)
#define MIB (1ULL << 20)
/* FAT32 (a stick made in Rufus' ISO mode) holds no file of 4 GiB or more. */
#define FAT_SUPER_MAGIC 0x4d44
#define FAT_MAX_FILE (4 * GIB - MIB)
#define PERSIST_RESERVE (256 * MIB)
#define PERSIST_DEFAULT_GB 8
#define PERSIST_ASK_SECONDS 60
#define EXT4_BLOCK 4096
#define EXT4_IOC_RESIZE_FS _IOW('f', 16, uint64_t)
/* /metadata on a file system that keeps no owners or SELinux labels: an ext4 image in the install folder, made from
 * this template (build_iso.py, in PERSIST_TEMPLATE's format) on the first boot that needs one. */
#define METADATA_IMAGE "metadata.img"
#define METADATA_TEMPLATE "/persist/metadata.pcx"
#define METADATA_FLAGS (MS_NOSUID | MS_NODEV | MS_NOATIME)

/* ---- options --------------------------------------------------------------------------- */

/* pc.ksu=1, pc.ksu=0, or neither: then Settings' KernelSU switch decides (load_kernelsu). */
enum ksu_choice { KSU_SETTINGS, KSU_ON, KSU_OFF };

struct options {
	char src[256];
	int live;
	int previous;
	int apex_reset;
	int persist;
	int no_stick_addons;
	int ksu;
	char id[64];
	char iso[256];
};

static void set_src(struct options *o, const char *v) { snprintf(o->src, sizeof o->src, "%s", v); }
static void set_live(struct options *o, const char *v) { o->live = !strcmp(v, "1"); }
static void set_previous(struct options *o, const char *v) { o->previous = !strcmp(v, "1"); }
static void set_apex_reset(struct options *o, const char *v) { o->apex_reset = !strcmp(v, "1"); }
static void set_persist(struct options *o, const char *v) { o->persist = !strcmp(v, "1"); }
static void set_stick_addons(struct options *o, const char *v) { o->no_stick_addons = !strcmp(v, "0"); }
static void set_ksu(struct options *o, const char *v) { o->ksu = !strcmp(v, "1") ? KSU_ON : KSU_OFF; }
static void set_id(struct options *o, const char *v) { snprintf(o->id, sizeof o->id, "%s", v); }
static void set_iso(struct options *o, const char *v) { snprintf(o->iso, sizeof o->iso, "%s", v); }

static const struct {
	const char *key;
	void (*apply)(struct options *, const char *);
} OPTIONS[] = {
	{ "pc.src=", set_src },
	{ "pc.live=", set_live },
	{ "pc.previous=", set_previous },
	{ "pc.apex_reset=", set_apex_reset },
	{ "pc.persist=", set_persist },
	{ "pc.addons=", set_stick_addons },
	{ "pc.ksu=", set_ksu },
	{ "pc.id=", set_id },
	{ "iso-scan/filename=", set_iso },
};

static void parse_cmdline(const char *cmdline, struct options *o)
{
	*o = (struct options){ .src = DEFAULT_SRC, .ksu = KSU_SETTINGS };
	char buf[4096];
	snprintf(buf, sizeof buf, "%s", cmdline);
	for (char *save = NULL, *word = strtok_r(buf, " \t\n", &save); word; word = strtok_r(NULL, " \t\n", &save))
		for (size_t i = 0; i < sizeof OPTIONS / sizeof *OPTIONS; i++)
			if (!strncmp(word, OPTIONS[i].key, strlen(OPTIONS[i].key)))
				OPTIONS[i].apply(o, word + strlen(OPTIONS[i].key));
}

/* ---- plan ------------------------------------------------------------------------------ */

/* An add-on zip from the live stick (lineage-pc-addons/): its addon.img's bytes inside the zip, and the
 * ro.system.build.date.utc its addon.json names (empty when none). */
struct slice {
	unsigned long long offset, size;
	char build[24];
};

struct plan {
	char root[PATH_MAX];   /* where the install folder was found: a partition or an ISO in one */
	char system[PATH_MAX]; /* relative to root */
	const char *system_kind;
	char data[PATH_MAX];
	const char *data_kind;
	char metadata[PATH_MAX];
	const char *metadata_kind;
	const char *logs; /* the live boot logs' folder on the stick; empty when /metadata keeps them */
	char addons[MAX_ADDONS][PATH_MAX]; /* relative to root, in name order; absolute for the live stick's add-ons */
	struct slice slices[MAX_ADDONS];   /* where each add-on's image is in its file: all 0 for a whole image */
	int addon_count;
	int patch_count; /* the first patch_count layers are patches, all or none */
};

static int is_file(const char *path) { struct stat st; return !stat(path, &st) && S_ISREG(st.st_mode); }
static int is_dir(const char *path) { struct stat st; return !stat(path, &st) && S_ISDIR(st.st_mode); }

/* The system as one image or as the image's files extracted into a folder. */
static const struct {
	const char *suffix;
	const char *kind;
	int (*exists)(const char *);
} SYSTEM_FORMS[] = {
	{ ".img", "img", is_file },
	{ "", "dir", is_dir },
};

static int find_system(const char *root, const struct options *o, struct plan *p)
{
	const char *base = o->previous ? "system.old" : "system";
	for (size_t i = 0; i < sizeof SYSTEM_FORMS / sizeof *SYSTEM_FORMS; i++) {
		char path[PATH_MAX * 2];
		snprintf(p->system, sizeof p->system, "%s/%s%s", o->src, base, SYSTEM_FORMS[i].suffix);
		snprintf(path, sizeof path, "%s/%s", root, p->system);
		if (SYSTEM_FORMS[i].exists(path)) {
			p->system_kind = SYSTEM_FORMS[i].kind;
			return 0;
		}
	}
	return -1;
}

/* User data: RAM for the live ISO, else data.img if present, else the userdata/ folder (created on
 * first boot). */
static void find_data(const char *root, const struct options *o, struct plan *p)
{
	char path[PATH_MAX * 2];
	snprintf(p->data, sizeof p->data, "%s/data.img", o->src);
	snprintf(path, sizeof path, "%s/%s", root, p->data);
	const char *kind = o->live ? "tmpfs" : is_file(path) ? "img" : "dir";
	p->data_kind = kind;
	if (!strcmp(kind, "tmpfs"))
		p->data[0] = 0;
	if (!strcmp(kind, "dir"))
		snprintf(p->data, sizeof p->data, "%s/userdata", o->src);
}

/* /metadata (apexd sessions, boot reasons, aconfig flags): RAM for the live ISO, else metadata.img if present (an
 * install on FAT, exFAT or NTFS), else the metadata/ folder. An update keeps both, like the user data. */
static void find_metadata(const char *root, const struct options *o, struct plan *p)
{
	char path[PATH_MAX * 2];
	snprintf(p->metadata, sizeof p->metadata, "%s/" METADATA_IMAGE, o->src);
	snprintf(path, sizeof path, "%s/%s", root, p->metadata);
	p->metadata_kind = o->live ? "tmpfs" : is_file(path) ? "img" : "dir";
	if (o->live)
		p->metadata[0] = 0;
	if (!strcmp(p->metadata_kind, "dir"))
		snprintf(p->metadata, sizeof p->metadata, "%s/metadata", o->src);
	/* /metadata/pc-logs keeps the logs of the last boots; in RAM they would die with a PC that
	 * freezes before anyone can save them. */
	p->logs = o->live ? LIVE_LOGS : "";
}

static int by_name(const void *a, const void *b) { return strcmp(a, b); }

/* The .img files of one folder of the install folder, in name order, appended to the overlay's layers. */
static void add_layer_images(const char *root, const struct options *o, const char *folder, struct plan *p)
{
	char dir[PATH_MAX * 2];
	snprintf(dir, sizeof dir, "%s/%s/%s", root, o->src, folder);
	DIR *d = opendir(dir);
	if (!d)
		return;
	char names[MAX_ADDONS][NAME_MAX + 1];
	int count = 0;
	for (struct dirent *e; (e = readdir(d)) && p->addon_count + count < MAX_ADDONS;) {
		size_t len = strlen(e->d_name);
		char path[PATH_MAX * 3];
		snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
		if (len > 4 && !strcmp(e->d_name + len - 4, ".img") && is_file(path))
			snprintf(names[count++], NAME_MAX + 1, "%s", e->d_name);
	}
	closedir(d);
	qsort(names, count, sizeof *names, by_name);
	for (int i = 0; i < count; i++) {
		snprintf(p->addons[p->addon_count + i], PATH_MAX, "%s/%s/%s", o->src, folder, names[i]);
		p->slices[p->addon_count + i] = (struct slice){ 0 };
	}
	p->addon_count += count;
}

/* The layers over the system, the first on top: the patches (patches/, written by pc-installd for one build,
 * not for the previous system), then the add-ons (addons/, the installer's choice of Google services), each
 * folder in name order. An update replaces the system, keeps the add-ons and removes the patches; the live
 * ISO has neither. */
static void find_addons(const char *root, const struct options *o, struct plan *p)
{
	p->addon_count = 0;
	p->patch_count = 0;
	if (o->live)
		return;
	if (!o->previous)
		add_layer_images(root, o, "patches", p);
	p->patch_count = p->addon_count;
	add_layer_images(root, o, "addons", p);
}

/* The overlay's lowerdir: the add-ons over the system, the first one on top; empty without add-ons. */
static void build_lowerdir(int count, char *out, size_t len)
{
	out[0] = 0;
	if (count <= 0)
		return;
	size_t used = (size_t)snprintf(out, len, "lowerdir=");
	for (int i = 0; i < count && used < len; i++)
		used += (size_t)snprintf(out + used, len - used, "%s/%d:", ADDON_MOUNT, i);
	if (used < len)
		snprintf(out + used, len - used, "%s", SYSTEM_MOUNT);
}

static int has_id_file(const char *root, const struct options *o)
{
	char path[PATH_MAX * 2];
	snprintf(path, sizeof path, "%s/%s/install-%s.id", root, o->src, o->id);
	return !o->id[0] || is_file(path);
}

static void say(const char *fmt, ...);

/* The kernel the boot loader started, as the bzImage's own version text (x86 boot protocol: "HdrS"
 * at 0x202, a u16 pointer at 0x20E to the string at pointer + 0x200). It reads
 * "<release> (<builder>) <version>", so it must start with uname's release and hold its version. */
#define BZIMAGE_MAGIC_OFFSET 0x202
#define BZIMAGE_VERSION_POINTER 0x20E
#define BZIMAGE_VERSION_BASE 0x200
#define BZIMAGE_VERSION_MAX 256

static int read_kernel_version(const char *path, char *out, size_t len)
{
	unsigned char head[BZIMAGE_VERSION_POINTER + 2];
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	ssize_t n = pread(fd, head, sizeof head, 0);
	unsigned int at = n == (ssize_t)sizeof head ? head[BZIMAGE_VERSION_POINTER] | head[BZIMAGE_VERSION_POINTER + 1] << 8 : 0;
	ssize_t got = at && !memcmp(head + BZIMAGE_MAGIC_OFFSET, "HdrS", 4)
			      ? pread(fd, out, len - 1, (off_t)at + BZIMAGE_VERSION_BASE)
			      : -1;
	close(fd);
	if (got <= 0)
		return -1;
	out[got] = 0;
	return 0;
}

/* A live folder whose kernel is not the running one belongs to another build (an old ISO kept on
 * the computer's disk): its system would run with the wrong modules. A kernel that cannot be read
 * is not held against the folder. */
static int is_running_kernel(const char *root, const struct options *o)
{
	char path[PATH_MAX * 2], version[BZIMAGE_VERSION_MAX];
	struct utsname un;
	snprintf(path, sizeof path, "%s/%s/kernel", root, o->src);
	if (read_kernel_version(path, version, sizeof version) || uname(&un))
		return 1;
	if (!strncmp(version, un.release, strlen(un.release)) && strstr(version, un.version))
		return 1;
	say("skip %s: kernel %.60s is not the running one", path, version);
	return 0;
}

static int make_plan(const char *root, const struct options *o, struct plan *p)
{
	if (!has_id_file(root, o) || find_system(root, o, p))
		return -1;
	if (o->live && !is_running_kernel(root, o))
		return -1;
	find_data(root, o, p);
	find_metadata(root, o, p);
	find_addons(root, o, p);
	return 0;
}

/* ---- ISO files on a partition (Ventoy and other multiboot sticks) ---------------------- */

#define ISO_LABEL "LINEAGE_PC"
#define ISO_PVD_OFFSET (16 * 2048)
#define MAX_ISOS 16

struct iso_list {
	char path[MAX_ISOS][PATH_MAX]; /* relative to the partition root */
	size_t count;
};

/* Our ISO: an ISO 9660 primary volume descriptor (sector 16) with the volume label LINEAGE_PC. */
static int is_our_iso(const char *path)
{
	unsigned char pvd[72];
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n = fd >= 0 ? pread(fd, pvd, sizeof pvd, ISO_PVD_OFFSET) : -1;
	if (fd >= 0)
		close(fd);
	if (n != (ssize_t)sizeof pvd || pvd[0] != 1 || memcmp(pvd + 1, "CD001", 5))
		return 0;
	char label[33];
	memcpy(label, pvd + 40, 32);
	label[32] = 0;
	for (int i = 31; i >= 0 && label[i] == ' '; i--)
		label[i] = 0;
	return !strcmp(label, ISO_LABEL);
}

static int has_iso_suffix(const char *name)
{
	size_t len = strlen(name);
	return len > 4 && !strcasecmp(name + len - 4, ".iso");
}

static void add_iso(const char *root, const char *rel, struct iso_list *l)
{
	char full[PATH_MAX * 2];
	snprintf(full, sizeof full, "%s/%s", root, rel);
	if (l->count >= MAX_ISOS || !is_our_iso(full))
		return;
	snprintf(l->path[l->count++], PATH_MAX, "%s", rel);
}

static void scan_isos(const char *root, const char *dir_rel, int depth, struct iso_list *l)
{
	char dir_path[PATH_MAX * 2];
	snprintf(dir_path, sizeof dir_path, "%s/%s", root, dir_rel);
	DIR *dir = opendir(dir_path);
	if (!dir)
		return;
	struct dirent *e;
	while ((e = readdir(dir))) {
		if (e->d_name[0] == '.')
			continue;
		char rel[PATH_MAX];
		snprintf(rel, sizeof rel, "%s%s%s", dir_rel, dir_rel[0] ? "/" : "", e->d_name);
		if (has_iso_suffix(e->d_name)) {
			add_iso(root, rel, l);
			continue;
		}
		char full[PATH_MAX * 2];
		snprintf(full, sizeof full, "%s/%s", root, rel);
		if (depth > 0 && is_dir(full))
			scan_isos(root, rel, depth - 1, l);
	}
	closedir(dir);
}

/* iso-scan/filename= names the file; otherwise look at the root and one folder down. */
static void find_isos(const char *root, const struct options *o, struct iso_list *l)
{
	*l = (struct iso_list){ .count = 0 };
	if (o->iso[0]) {
		add_iso(root, o->iso + (o->iso[0] == '/'), l);
		return;
	}
	scan_isos(root, "", 1, l);
}

/* ---- Android's first stage ----------------------------------------------------------- */

/* Android 17's /system/bin/init only runs the second stage (FirstStageMain lives in the ramdisk's
 * init), so pc-init prepares what the first stage would (system/core/init/first_stage_init.cpp, in
 * its order) and runs `init selinux_setup`. */
#define AID_READPROC 3009
#define TMPFS_FLAGS (MS_NOEXEC | MS_NOSUID | MS_NODEV)

struct step {
	int (*run)(const struct step *);
	void (*print)(const struct step *);
	const char *source, *target, *type, *data;
	unsigned long flags;
	mode_t mode;
	unsigned major, minor;
};

static int run_mount(const struct step *s) { return mount(s->source, s->target, s->type, s->flags, s->data); }
static int run_mkdir(const struct step *s) { return mkdir(s->target, 0755) && errno != EEXIST ? -1 : 0; }
static int run_mknod(const struct step *s)
{
	return mknod(s->target, S_IFCHR | s->mode, makedev(s->major, s->minor));
}

static void print_mount(const struct step *s)
{
	printf("mount %s %s %s%s%s\n", s->source, s->target, s->type, s->data ? " " : "", s->data ? s->data : "");
}
static void print_mkdir(const struct step *s) { printf("mkdir %s\n", s->target); }
static void print_mknod(const struct step *s) { printf("mknod %s %o %u:%u\n", s->target, s->mode, s->major, s->minor); }

static int run_remount(const struct step *s) { return mount(NULL, s->target, NULL, MS_REMOUNT, NULL); }
static int run_bind(const struct step *s) { return mount(s->source, s->target, NULL, MS_BIND, NULL); }
static int run_write(const struct step *s)
{
	int fd = open(s->target, O_WRONLY | O_CLOEXEC);
	int ok = fd >= 0 && write(fd, s->data, strlen(s->data)) == (ssize_t)strlen(s->data);
	if (fd >= 0)
		close(fd);
	return ok ? 0 : -1;
}

static void print_remount(const struct step *s) { printf("remount %s rw\n", s->target); }
static void print_bind(const struct step *s) { printf("bind %s %s\n", s->source, s->target); }
static void print_write(const struct step *s) { printf("write %s %s\n", s->target, s->data); }

#define MOUNT(src, tgt, typ, fl, dat) { run_mount, print_mount, src, tgt, typ, dat, fl, 0, 0, 0 }
#define REMOUNT_RW(tgt) { run_remount, print_remount, NULL, tgt, NULL, NULL, 0, 0, 0, 0 }
#define BIND(src, tgt) { run_bind, print_bind, src, tgt, NULL, NULL, 0, 0, 0, 0 }
#define WRITE(tgt, dat) { run_write, print_write, NULL, tgt, NULL, dat, 0, 0, 0, 0 }
#define MKDIR(tgt) { run_mkdir, print_mkdir, NULL, tgt, NULL, NULL, 0, 0, 0, 0 }
#define MKNOD(tgt, md, maj, min) { run_mknod, print_mknod, NULL, tgt, NULL, NULL, 0, md, maj, min }

static const struct step FIRST_STAGE[] = {
	MOUNT("tmpfs", "/dev", "tmpfs", MS_NOSUID, "mode=0755"),
	MKDIR("/dev/pts"),
	MKDIR("/dev/socket"),
	MKDIR("/dev/dm-user"),
	MOUNT("devpts", "/dev/pts", "devpts", 0, NULL),
	MOUNT("proc", "/proc", "proc", 0, "hidepid=2,gid=3009"),
	MOUNT("sysfs", "/sys", "sysfs", 0, NULL),
	MOUNT("selinuxfs", "/sys/fs/selinux", "selinuxfs", 0, NULL),
	MKNOD("/dev/kmsg", 0600, 1, 11),
	MKNOD("/dev/random", 0666, 1, 8),
	MKNOD("/dev/urandom", 0666, 1, 9),
	MKNOD("/dev/ptmx", 0666, 5, 2),
	MKNOD("/dev/null", 0666, 1, 3),
	MOUNT("tmpfs", "/mnt", "tmpfs", TMPFS_FLAGS, "mode=0755,uid=0,gid=1000"),
	MKDIR("/mnt/vendor"),
	MKDIR("/mnt/product"),
	MOUNT("tmpfs", "/debug_ramdisk", "tmpfs", TMPFS_FLAGS, "mode=0755,uid=0,gid=0"),
	MOUNT("tmpfs", "/second_stage_resources", "tmpfs", TMPFS_FLAGS, "mode=0755,uid=0,gid=0"),
};

/* The live ISO's boot logs on the partition holding it (Ventoy's exFAT, a stick made in Rufus' ISO
 * mode). The kernel writes them out within a second, so a hard reset of a frozen PC keeps nearly all
 * of them; on live nothing else is written to a disk. A stick that is the ISO itself (iso9660) has no
 * room for them: the remount fails and they stay in RAM. */
#define LOG_STICK_MOUNT "/mnt/logs"
#define LOGS_FOLDER_STEPS(root)                                                              \
	MKDIR(root "/" LIVE_LOGS),                                                           \
	MKDIR(ANDROID_ROOT "/metadata/pc-logs"),                                             \
	BIND(root "/" LIVE_LOGS, ANDROID_ROOT "/metadata/pc-logs"),                          \
	WRITE("/proc/sys/vm/dirty_writeback_centisecs", "100"),                              \
	WRITE("/proc/sys/vm/dirty_expire_centisecs", "100")

static const struct step LIVE_LOGS_STEPS[] = {
	REMOUNT_RW(SRC_MOUNT),
	LOGS_FOLDER_STEPS(SRC_MOUNT),
};

/* The same folder on a second stick, for a live ISO that cannot hold its own logs (iso9660). */
static const struct step LOG_STICK_STEPS[] = {
	LOGS_FOLDER_STEPS(LOG_STICK_MOUNT),
};

static int print_live_logs(void)
{
	for (size_t i = 0; i < sizeof LIVE_LOGS_STEPS / sizeof *LIVE_LOGS_STEPS; i++)
		LIVE_LOGS_STEPS[i].print(&LIVE_LOGS_STEPS[i]);
	return 0;
}

#define LAYERS_SOURCE "pc-layers"
#define INIT_PATH "/system/bin/init"
#define INIT_STAGE "selinux_setup"

/* The screen's console goes to graphics mode before Android draws: while it is in text mode every
 * write to it (kernel messages, anything on /dev/console) makes the kernel's text console repaint
 * over SurfaceFlinger, and the screen flickers. Done while devtmpfs still provides /dev/tty0. */
#define SCREEN_CONSOLE "/dev/tty0"

static void say(const char *fmt, ...);

static void stop_text_console(void)
{
	int fd = open(SCREEN_CONSOLE, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return;
	if (ioctl(fd, KDSETMODE, KD_GRAPHICS))
		say("%s stays in text mode: %s", SCREEN_CONSOLE, strerror(errno));
	close(fd);
}

static int print_first_stage(void)
{
	printf("graphics %s\n", SCREEN_CONSOLE);
	for (size_t i = 0; i < sizeof FIRST_STAGE / sizeof *FIRST_STAGE; i++)
		FIRST_STAGE[i].print(&FIRST_STAGE[i]);
	printf("setgroups %d\nexec %s %s\n", AID_READPROC, INIT_PATH, INIT_STAGE);
	return 0;
}

/* ---- stage-1 init ---------------------------------------------------------------------- */

static void say(const char *fmt, ...)
{
	char msg[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof msg, fmt, ap);
	va_end(ap);
	int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	dprintf(fd >= 0 ? fd : 2, "<3>pc-init: %s\n", msg);
	if (fd >= 0)
		close(fd);
	fprintf(stderr, "pc-init: %s\n", msg);
}

static void halt_with(const char *msg)
{
	say("%s", msg);
	say("cannot boot; check the install folder (pc.src=) and the disk, then restart");
	for (;;)
		pause();
}

static const char *const FILESYSTEMS[] = { "ext4", "f2fs", "btrfs", "ntfs3", "exfat", "vfat", "iso9660" };

static int mount_any(const char *dev, const char *target, unsigned long flags)
{
	for (size_t i = 0; i < sizeof FILESYSTEMS / sizeof *FILESYSTEMS; i++)
		if (!mount(dev, target, FILESYSTEMS[i], flags, NULL))
			return 0;
	return -1;
}

static int is_candidate(const char *name)
{
	static const char *const SKIPPED[] = { "loop", "ram", "zram", "dm-", "md" };
	for (size_t i = 0; i < sizeof SKIPPED / sizeof *SKIPPED; i++)
		if (!strncmp(name, SKIPPED[i], strlen(SKIPPED[i])))
			return 0;
	return 1;
}

static int find_in_isos(const struct options *o, struct plan *p);

/* ---- an update waiting for the next boot ------------------------------------------------- */

/* pc-installd leaves a downloaded update as system.new.img or system.new/, written in full under
 * another name first. Before the system is mounted the new one takes the system's place and the
 * system becomes system.old, which the "previous system" boot entry starts. Every step is a rename
 * on the same partition: a power cut leaves the old system or the new one, and the next boot ends
 * the job. */
static int remove_entry(const char *path, const struct stat *st, int flag, struct FTW *ftw)
{
	(void)st;
	(void)flag;
	(void)ftw;
	return remove(path);
}

static int remove_tree(const char *path)
{
	struct stat st;
	if (lstat(path, &st))
		return errno == ENOENT ? 0 : -1;
	if (!S_ISDIR(st.st_mode))
		return unlink(path);
	return nftw(path, remove_entry, 16, FTW_DEPTH | FTW_PHYS);
}

static void system_path(const char *root, const struct options *o, const char *base, const char *suffix,
			char *out, size_t len)
{
	snprintf(out, len, "%s/%s/%s%s", root, o->src, base, suffix);
}

/* Renames every form of the system called `from` to `to` (system.img to system.old.img, system/ to
 * system.old/). */
static void rename_system(const char *root, const struct options *o, const char *from, const char *to)
{
	for (size_t i = 0; i < sizeof SYSTEM_FORMS / sizeof *SYSTEM_FORMS; i++) {
		char a[PATH_MAX * 2], b[PATH_MAX * 2];
		system_path(root, o, from, SYSTEM_FORMS[i].suffix, a, sizeof a);
		system_path(root, o, to, SYSTEM_FORMS[i].suffix, b, sizeof b);
		if (!access(a, F_OK) && rename(a, b))
			say("cannot rename %s: %s", a, strerror(errno));
	}
}

static void read_file(const char *path, char *out, size_t len);

/* ---- the update screen ------------------------------------------------------------------- */

/* While an update goes in, the screen shows the installer's capybara and "Updating the system" in the
 * language the person used when they applied it (update-locale, written by pc-installd). The images are
 * rendered by the build into the initrd (update_screen.py): "PCIM", width, height, straight RGBA. */
#define UPDATE_ASSETS "/update"
#define UPDATE_BACKGROUND 0x17, 0x12, 0x1f
#define UPDATE_MIN_SECONDS 2

struct image {
	uint32_t w, h;
	uint8_t *rgba;
};

/* Two ways to the screen. The kernel's own fbdev device (/dev/fb0) when it has one: the frame is drawn in
 * memory and written in one go. Otherwise DRM (our kernel leaves CONFIG_FB_DEVICE out): at this point of the
 * boot the only card is simpledrm, on the firmware's framebuffer; pc-init is its first client, hence its
 * master, and shows a dumb buffer on the first connected output. Closing the card gives the screen back to
 * the kernel console. */
struct screen {
	int fd;
	int is_drm;
	struct drm_mode_crtc crtc; /* DRM: what shows the buffer, set once the frame is drawn */
	uint32_t connector;
	uint8_t *pixels;
	size_t size;
	struct fb_var_screeninfo var;
	uint32_t stride;
};

static int load_image(const char *path, struct image *img)
{
	*img = (struct image){ 0 };
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	uint8_t head[12];
	if (fd < 0 || read(fd, head, sizeof head) != sizeof head || memcmp(head, "PCIM", 4)) {
		if (fd >= 0)
			close(fd);
		return -1;
	}
	memcpy(&img->w, head + 4, 4);
	memcpy(&img->h, head + 8, 4);
	size_t len = (size_t)img->w * img->h * 4;
	img->rgba = img->w && img->h && img->w < 8192 && img->h < 8192 ? malloc(len) : NULL;
	int ok = img->rgba && read(fd, img->rgba, len) == (ssize_t)len;
	close(fd);
	if (!ok) {
		free(img->rgba);
		img->rgba = NULL;
	}
	return ok ? 0 : -1;
}

static uint32_t pack_pixel(const struct fb_var_screeninfo *v, uint32_t r, uint32_t g, uint32_t b)
{
	return (r >> (8 - v->red.length)) << v->red.offset | (g >> (8 - v->green.length)) << v->green.offset |
	       (b >> (8 - v->blue.length)) << v->blue.offset;
}

static void fill_screen(struct screen *sc)
{
	const uint8_t bg[] = { UPDATE_BACKGROUND };
	uint32_t px = pack_pixel(&sc->var, bg[0], bg[1], bg[2]);
	for (uint32_t y = 0; y < sc->var.yres; y++) {
		uint32_t *row = (uint32_t *)(sc->pixels + (size_t)y * sc->stride);
		for (uint32_t x = 0; x < sc->var.xres; x++)
			row[x] = px;
	}
}

/* Blends the image over the background, scaled by a whole factor, its top edge at y, centered. */
static void draw_image(struct screen *sc, const struct image *img, uint32_t y, uint32_t scale)
{
	const uint8_t bg[] = { UPDATE_BACKGROUND };
	uint32_t w = img->w * scale, h = img->h * scale;
	if (!img->rgba || w > sc->var.xres || y + h > sc->var.yres)
		return;
	uint32_t x0 = (sc->var.xres - w) / 2;
	for (uint32_t dy = 0; dy < h; dy++) {
		uint32_t *row = (uint32_t *)(sc->pixels + (size_t)(y + dy) * sc->stride) + x0;
		for (uint32_t dx = 0; dx < w; dx++) {
			const uint8_t *p = img->rgba + ((size_t)(dy / scale) * img->w + dx / scale) * 4;
			uint32_t a = p[3];
			uint32_t c[3];
			for (int k = 0; k < 3; k++)
				c[k] = (p[k] * a + bg[k] * (255 - a)) / 255;
			row[dx] = pack_pixel(&sc->var, c[0], c[1], c[2]);
		}
	}
}

/* Returns why fb0 cannot be drawn on, or NULL. */
static const char *open_fbdev(struct screen *sc)
{
	struct fb_fix_screeninfo fix;
	sc->fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
	if (sc->fd < 0)
		return "no /dev/fb0";
	if (ioctl(sc->fd, FBIOGET_VSCREENINFO, &sc->var) || ioctl(sc->fd, FBIOGET_FSCREENINFO, &fix))
		return "fb0 gives no screen info";
	if (sc->var.bits_per_pixel != 32)
		return "fb0 is not 32 bits per pixel";
	sc->stride = fix.line_length ? fix.line_length : sc->var.xres * 4;
	sc->size = (size_t)sc->stride * sc->var.yres;
	sc->pixels = calloc(1, sc->size);
	return sc->pixels ? NULL : "no memory for the frame";
}

/* The first connected connector with a mode, and a CRTC its encoder can drive. */
static int find_output(int fd, uint32_t *connector, uint32_t *crtc, struct drm_mode_modeinfo *mode)
{
	uint32_t crtcs[8], connectors[16];
	struct drm_mode_card_res res = { 0 };
	if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) || !res.count_crtcs || !res.count_connectors)
		return -1;
	res.count_crtcs = res.count_crtcs > 8 ? 8 : res.count_crtcs;
	res.count_connectors = res.count_connectors > 16 ? 16 : res.count_connectors;
	res.count_fbs = res.count_encoders = 0;
	res.crtc_id_ptr = (uintptr_t)crtcs;
	res.connector_id_ptr = (uintptr_t)connectors;
	if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res))
		return -1;
	for (uint32_t i = 0; i < res.count_connectors; i++) {
		struct drm_mode_modeinfo modes[32];
		struct drm_mode_get_connector conn = { .connector_id = connectors[i] };
		if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) || conn.connection != 1 || !conn.count_modes)
			continue;
		conn.count_modes = conn.count_modes > 32 ? 32 : conn.count_modes;
		conn.count_props = conn.count_encoders = 0;
		conn.modes_ptr = (uintptr_t)modes;
		if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn))
			continue;
		struct drm_mode_get_encoder enc = { .encoder_id = conn.encoder_id };
		int has_encoder = conn.encoder_id && !ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &enc) && enc.crtc_id;
		*connector = connectors[i];
		*crtc = has_encoder ? enc.crtc_id : crtcs[0];
		*mode = modes[0];
		return 0;
	}
	return -1;
}

/* Returns why the DRM card cannot be drawn on, or NULL. */
static const char *open_drm(struct screen *sc)
{
	uint32_t connector, crtc;
	struct drm_mode_modeinfo mode;
	sc->fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (sc->fd < 0)
		return "no /dev/dri/card0";
	if (find_output(sc->fd, &connector, &crtc, &mode))
		return "no connected output";
	struct drm_mode_create_dumb dumb = { .width = mode.hdisplay, .height = mode.vdisplay, .bpp = 32 };
	if (ioctl(sc->fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb))
		return "no dumb buffer";
	struct drm_mode_fb_cmd fb = { .width = dumb.width, .height = dumb.height, .pitch = dumb.pitch,
				      .bpp = 32, .depth = 24, .handle = dumb.handle };
	struct drm_mode_map_dumb map = { .handle = dumb.handle };
	if (ioctl(sc->fd, DRM_IOCTL_MODE_ADDFB, &fb) || ioctl(sc->fd, DRM_IOCTL_MODE_MAP_DUMB, &map))
		return "the dumb buffer does not map";
	void *pixels = mmap(NULL, dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED, sc->fd, (off_t)map.offset);
	if (pixels == MAP_FAILED)
		return "the dumb buffer does not map";
	sc->is_drm = 1;
	sc->pixels = pixels;
	sc->size = dumb.size;
	sc->stride = dumb.pitch;
	sc->var.xres = mode.hdisplay;
	sc->var.yres = mode.vdisplay;
	/* DRM's XRGB8888, as fbdev would describe it. */
	sc->var.red = (struct fb_bitfield){ .offset = 16, .length = 8 };
	sc->var.green = (struct fb_bitfield){ .offset = 8, .length = 8 };
	sc->var.blue = (struct fb_bitfield){ .offset = 0, .length = 8 };
	sc->connector = connector;
	sc->crtc = (struct drm_mode_crtc){ .crtc_id = crtc, .fb_id = fb.fb_id, .count_connectors = 1,
					   .mode = mode, .mode_valid = 1 };
	return NULL;
}

/* Returns why the screen cannot be drawn on, or NULL. */
static const char *open_screen(struct screen *sc)
{
	*sc = (struct screen){ .fd = -1 };
	const char *why = open_fbdev(sc);
	if (!why)
		return NULL;
	if (sc->fd >= 0)
		close(sc->fd);
	free(sc->pixels);
	*sc = (struct screen){ .fd = -1 };
	return open_drm(sc);
}

/* fbdev: write the frame out. DRM: put the drawn buffer on the output and mark it all changed, since
 * simpledrm copies to the firmware's framebuffer only what a commit or a dirty call names; it stays until
 * the card is closed. */
static void show_frame(struct screen *sc)
{
	if (!sc->pixels)
		return;
	if (!sc->is_drm) {
		if (pwrite(sc->fd, sc->pixels, sc->size, 0) != (ssize_t)sc->size)
			say("update screen not shown: write to fb0: %s", strerror(errno));
		return;
	}
	sc->crtc.set_connectors_ptr = (uintptr_t)&sc->connector;
	struct drm_mode_fb_dirty_cmd dirty = { .fb_id = sc->crtc.fb_id };
	if (ioctl(sc->fd, DRM_IOCTL_MODE_SETCRTC, &sc->crtc))
		say("update screen not shown: the output does not take the buffer: %s", strerror(errno));
	ioctl(sc->fd, DRM_IOCTL_MODE_DIRTYFB, &dirty);
}

static void close_screen(struct screen *sc)
{
	if (sc->is_drm && sc->pixels)
		munmap(sc->pixels, sc->size);
	if (!sc->is_drm)
		free(sc->pixels);
	if (sc->fd >= 0)
		close(sc->fd);
	*sc = (struct screen){ .fd = -1 };
}

/* The language's two letters from update-locale ("pt-BR" -> "pt"), English when there is none. */
static void read_update_language(const char *root, const struct options *o, char *lang, size_t len)
{
	char path[PATH_MAX * 2], locale[32] = "";
	snprintf(path, sizeof path, "%s/%s/update-locale", root, o->src);
	read_file(path, locale, sizeof locale);
	unlink(path);
	snprintf(lang, len, "%.2s", locale[0] ? locale : "en");
	for (char *c = lang; *c; c++)
		*c = (char)(*c | 0x20);
}

static void load_text(const char *kind, const char *lang, struct image *img)
{
	char path[64];
	snprintf(path, sizeof path, UPDATE_ASSETS "/%s-%s.raw", kind, lang);
	if (load_image(path, img)) {
		snprintf(path, sizeof path, UPDATE_ASSETS "/%s-en.raw", kind);
		load_image(path, img);
	}
}

/* Draws the update screen; it stays until close_screen(sc), once the update is in place. */
/* The language of the update just applied, for the first start's message after it. */
static char update_lang[8] = "en";

static void show_update_screen(const char *root, const struct options *o, struct screen *screen)
{
	char lang[8];
	read_update_language(root, o, lang, sizeof lang);
	snprintf(update_lang, sizeof update_lang, "%s", lang);
	struct screen sc;
	const char *why = open_screen(&sc);
	if (why) {
		say("updating the system (no update screen: %s: %s)", why, strerror(errno));
		close_screen(&sc);
		*screen = sc;
		return;
	}
	stop_text_console();
	struct image art, title, note;
	load_image(UPDATE_ASSETS "/art.raw", &art);
	load_text("title", lang, &title);
	load_text("note", lang, &note);
	/* Bigger on big screens: 1080 lines and less draw at 1x, 2160 at 2x. */
	uint32_t scale = sc.var.yres >= 2000 ? 2 : 1;
	uint32_t gap = 24 * scale;
	uint32_t total = (art.h + title.h + note.h) * scale + 2 * gap;
	uint32_t y = sc.var.yres > total ? (sc.var.yres - total) / 2 : 0;
	fill_screen(&sc);
	draw_image(&sc, &art, y, scale);
	draw_image(&sc, &title, y + art.h * scale + gap, scale);
	draw_image(&sc, &note, y + (art.h + title.h) * scale + 2 * gap, scale);
	free(art.rgba);
	free(title.rgba);
	free(note.rgba);
	show_frame(&sc);
	say("updating the system (%ux%u, %s)", sc.var.xres, sc.var.yres, sc.is_drm ? "drm" : "fb0");
	*screen = sc;
}

static int apply_staged_update(const char *root, const struct options *o)
{
	if (o->live || o->previous)
		return 0;
	for (size_t i = 0; i < sizeof SYSTEM_FORMS / sizeof *SYSTEM_FORMS; i++) {
		char staged[PATH_MAX * 2], target[PATH_MAX * 2];
		system_path(root, o, "system.new", SYSTEM_FORMS[i].suffix, staged, sizeof staged);
		if (!SYSTEM_FORMS[i].exists(staged))
			continue;
		time_t shown = time(NULL);
		struct screen screen;
		show_update_screen(root, o, &screen);
		for (size_t j = 0; j < sizeof SYSTEM_FORMS / sizeof *SYSTEM_FORMS; j++) {
			char old[PATH_MAX * 2];
			system_path(root, o, "system.old", SYSTEM_FORMS[j].suffix, old, sizeof old);
			if (remove_tree(old))
				say("cannot remove %s: %s", old, strerror(errno));
		}
		rename_system(root, o, "system", "system.old");
		system_path(root, o, "system", SYSTEM_FORMS[i].suffix, target, sizeof target);
		if (rename(staged, target)) {
			say("cannot apply the update: %s", strerror(errno));
			rename_system(root, o, "system.old", "system");
			close_screen(&screen);
			return 0;
		}
		say("update applied: %s", target + strlen(root) + 1);
		while (time(NULL) - shown < UPDATE_MIN_SECONDS)
			sleep(1);
		close_screen(&screen);
		return 1;
	}
	return 0;
}

/* Mount every block device in turn until one holds the install folder, directly or in our ISO. */
static int find_install(const struct options *o, struct plan *p)
{
	DIR *dir = opendir("/sys/class/block");
	if (!dir)
		return -1;
	int found = -1;
	struct dirent *e;
	while (found && (e = readdir(dir))) {
		if (e->d_name[0] == '.' || !is_candidate(e->d_name))
			continue;
		char dev[PATH_MAX];
		snprintf(dev, sizeof dev, "/dev/%s", e->d_name);
		if (mount_any(dev, SRC_MOUNT, MS_RDONLY))
			continue;
		found = make_plan(SRC_MOUNT, o, p);
		if (!found) {
			snprintf(p->root, sizeof p->root, "%s", SRC_MOUNT);
			say("install folder %s on %s", o->src, dev);
			continue;
		}
		found = find_in_isos(o, p);
		if (found)
			umount(SRC_MOUNT);
	}
	closedir(dir);
	return found;
}

/* A loop device made by LOOP_CTL_GET_FREE gets its /dev node from devtmpfs a moment later (no loop
 * devices exist up front when CONFIG_BLK_DEV_LOOP_MIN_COUNT is 0). */
#define NODE_TRIES 50
#define LOOP_BLOCK_SIZE 512
#define NODE_WAIT_US 20000
/* The largest loop block size each kind of file system mounts on: the images (ext4, EROFS, f2fs) have
 * 4 KiB blocks, an ISO 2 KiB sectors. */
#define IMAGE_MAX_BLOCK 4096
#define ISO_MAX_BLOCK 2048

static int open_when_present(const char *path, int flags)
{
	for (int i = 0; i < NODE_TRIES; i++) {
		int fd = open(path, flags);
		if (fd >= 0 || errno != ENOENT)
			return fd;
		usleep(NODE_WAIT_US);
	}
	return -1;
}

static unsigned read_number(const char *path)
{
	char text[32];
	read_file(path, text, sizeof text);
	return (unsigned)strtoul(text, NULL, 10);
}

/* The logical block size of the disk that holds a file system: /sys/dev/block/MAJ:MIN is the disk
 * itself, or one of its partitions (whose queue/ is the disk's, one folder up). 0 when there is none
 * (btrfs and the other file systems with an anonymous device number). */
static unsigned disk_block_size(dev_t dev)
{
	char path[96];
	snprintf(path, sizeof path, "/sys/dev/block/%u:%u/queue/logical_block_size", major(dev), minor(dev));
	unsigned size = read_number(path);
	snprintf(path, sizeof path, "/sys/dev/block/%u:%u/../queue/logical_block_size", major(dev), minor(dev));
	return size ? size : read_number(path);
}

/* The alignment direct I/O on the file needs, worked out as the kernel's loop driver does it
 * (loop_query_min_dio_size): what statx(STATX_DIOALIGN) reports where the file system answers it (ext4,
 * f2fs), else the logical block size of the disk under it. 0 when the file system has no direct I/O at
 * all (ISO 9660: the live ISO's system image on a CD or USB stick). */
static unsigned dio_alignment(const char *file)
{
	int probe = open(file, O_RDONLY | O_DIRECT | O_CLOEXEC);
	if (probe < 0)
		return 0;
	struct statx st;
	int known = !statx(probe, "", AT_EMPTY_PATH, STATX_DIOALIGN, &st) && (st.stx_mask & STATX_DIOALIGN);
	close(probe);
	if (known)
		return st.stx_dio_offset_align;
	struct stat sb;
	unsigned size = stat(file, &sb) ? 0 : disk_block_size(sb.st_dev);
	return size ? size : LOOP_BLOCK_SIZE;
}

/* A power of two from 512 bytes to max_block: a block size the loop device and the file system inside
 * both take. */
static int fits_block(unsigned block, unsigned max_block)
{
	return block >= LOOP_BLOCK_SIZE && block <= max_block && !(block & (block - 1));
}

static void report_dio(int n, const char *file, unsigned block)
{
	char path[64], dio[8];
	snprintf(path, sizeof path, "/sys/block/loop%d/loop/dio", n);
	read_file(path, dio, sizeof dio);
	say("loop%d: %s, direct I/O %s, %u-byte blocks", n, file, dio[0] == '1' ? "on" : "off", block);
}

/* Returns the open loop device: the caller mounts it, then closes it. The device is set to clear
 * itself on last close (LO_FLAGS_AUTOCLEAR), so closing before the mount would undo it.
 *
 * With max_block, direct I/O (#229): the loop device reads the disk straight into its own page cache,
 * where the default goes through a second page cache of the image file. On a hard disk that second copy
 * took memory, and the image file's own read-ahead added reads, while apps started (I/O pressure above
 * 90% for minutes after boot). The kernel only keeps direct I/O when the loop device's block size is at
 * least the alignment the backing file needs, so the block size is that alignment. A file system without
 * direct I/O (ISO 9660), or an alignment above max_block, keeps the 512-byte blocks and the page cache
 * as before (a CD has 2048-byte sectors). max_block 0 asks for that plain setup.
 *
 * part, when not NULL, is the piece of the file the device shows (an add-on's image inside its zip). */
static int attach_loop(const char *file, int read_only, unsigned max_block, const struct slice *part, char *dev,
		       size_t len)
{
	int ctl = open("/dev/loop-control", O_RDWR | O_CLOEXEC);
	int n = ctl >= 0 ? ioctl(ctl, LOOP_CTL_GET_FREE) : -1;
	if (ctl >= 0)
		close(ctl);
	if (n < 0)
		return -1;
	snprintf(dev, len, "/dev/loop%d", n);
	unsigned align = max_block ? dio_alignment(file) : 0;
	int dio = fits_block(align, max_block);
	int backing = open(file, (read_only ? O_RDONLY : O_RDWR) | O_CLOEXEC);
	int loop = open_when_present(dev, (read_only ? O_RDONLY : O_RDWR) | O_CLOEXEC);
	struct loop_config cfg = { .fd = (unsigned)backing,
				   .block_size = dio ? align : LOOP_BLOCK_SIZE,
				   .info = { .lo_offset = part ? part->offset : 0,
					     .lo_sizelimit = part ? part->size : 0,
					     .lo_flags = LO_FLAGS_AUTOCLEAR | (read_only ? LO_FLAGS_READ_ONLY : 0) |
							 (dio ? LO_FLAGS_DIRECT_IO : 0) } };
	int ok = backing >= 0 && loop >= 0 && !ioctl(loop, LOOP_CONFIGURE, &cfg);
	if (!ok)
		say("cannot attach %s to %s: %s", file, dev, strerror(errno));
	if (ok)
		report_dio(n, file, cfg.block_size);
	if (backing >= 0)
		close(backing);
	if (!ok && loop >= 0)
		close(loop);
	return ok ? loop : -1;
}

/* FILE through a loop device on target, as the first of the file systems in fs that mounts. Direct I/O
 * first; when that fails (a file system with blocks smaller than the disk's sectors cannot mount on its
 * block size), again with 512-byte blocks and the page cache. errno is the last mount's. */
static int mount_loop(const char *file, const char *target, const char *const *fs, size_t count,
		      unsigned long flags, unsigned max_block, const struct slice *part)
{
	static const unsigned NO_DIO = 0;
	const unsigned tries[] = { max_block, NO_DIO };
	int mounted = 0;
	for (size_t t = 0; t < sizeof tries / sizeof *tries && !mounted; t++) {
		char dev[64];
		int loop = attach_loop(file, (flags & MS_RDONLY) != 0, tries[t], part, dev, sizeof dev);
		for (size_t i = 0; loop >= 0 && i < count && !mounted; i++)
			mounted = !mount(dev, target, fs[i], flags, NULL);
		int err = errno;
		if (loop >= 0)
			close(loop);
		errno = err;
	}
	return mounted ? 0 : -1;
}

/* The partition at SRC_MOUNT stays mounted: the ISO's loop device keeps the file open. */
static int find_in_isos(const struct options *o, struct plan *p)
{
	static const char *const ISO_FS[] = { "iso9660" };
	struct iso_list l;
	find_isos(SRC_MOUNT, o, &l);
	for (size_t i = 0; i < l.count; i++) {
		char file[PATH_MAX * 2];
		snprintf(file, sizeof file, "%s/%s", SRC_MOUNT, l.path[i]);
		if (mount_loop(file, ISO_MOUNT, ISO_FS, 1, MS_RDONLY, ISO_MAX_BLOCK, NULL))
			continue;
		if (!make_plan(ISO_MOUNT, o, p)) {
			snprintf(p->root, sizeof p->root, "%s", ISO_MOUNT);
			say("install folder %s in %s", o->src, l.path[i]);
			return 0;
		}
		umount(ISO_MOUNT);
	}
	return -1;
}

static int mount_image(const char *file, const char *target, unsigned long flags)
{
	static const char *const IMAGE_FS[] = { "ext4", "erofs", "f2fs" };
	if (!mount_loop(file, target, IMAGE_FS, sizeof IMAGE_FS / sizeof *IMAGE_FS, flags, IMAGE_MAX_BLOCK, NULL))
		return 0;
	say("cannot mount %s: %s", file, strerror(errno));
	return -1;
}

/* An add-on's ext4 image inside its zip on the live stick: read-only, through the page cache (its offset in the zip
 * is not aligned for direct I/O, and the stick is read once per boot). */
static int mount_slice(const char *file, const struct slice *part, const char *target)
{
	static const char *const ADDON_FS[] = { "ext4" };
	if (!mount_loop(file, target, ADDON_FS, 1, MS_RDONLY, 0, part))
		return 0;
	say("cannot mount %s: %s", file, strerror(errno));
	return -1;
}

static int mount_folder(const char *dir, const char *target, unsigned long flags)
{
	mkdir(dir, 0771);
	if (mount(dir, target, NULL, MS_BIND, NULL))
		return -1;
	return flags & MS_RDONLY ? mount(NULL, target, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL) : 0;
}

static int mount_ram(const char *unused, const char *target, unsigned long flags)
{
	(void)unused;
	(void)flags;
	return mount("tmpfs", target, "tmpfs", MS_NOSUID | MS_NODEV, "mode=0771");
}

static const struct {
	const char *kind;
	int (*mount)(const char *, const char *, unsigned long);
} MOUNTERS[] = {
	{ "img", mount_image },
	{ "dir", mount_folder },
	{ "tmpfs", mount_ram },
};

static int mount_kind(const char *kind, const char *root, const char *rel, const char *target,
		      unsigned long flags)
{
	char src[PATH_MAX * 2];
	snprintf(src, sizeof src, "%s/%s", root, rel);
	for (size_t i = 0; i < sizeof MOUNTERS / sizeof *MOUNTERS; i++)
		if (!strcmp(kind, MOUNTERS[i].kind))
			return MOUNTERS[i].mount(src, target, flags);
	return -1;
}

static void read_file(const char *path, char *out, size_t len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n = fd >= 0 ? read(fd, out, len - 1) : -1;
	out[n > 0 ? n : 0] = 0;
	if (fd >= 0)
		close(fd);
}

/* ---- patches made for another build ------------------------------------------------------- */

#define SYSTEM_BUILD_KEY "\nro.system.build.date.utc="
#define PATCH_BUILD_KEY "\"build\""

/* A patch replaces files of one build (patches/NAME.json, "build": its ro.system.build.date.utc). Over another
 * build its files mix with the new ones: a services.jar from 20261208-0310 over 20261208-1904 made
 * system_server abort at every start, a boot loop (#232). Such a patch stays on disk and is left out. */
/* The "build" of a patch's or an add-on's json; empty when it names none. */
static void find_json_build(const char *json, char *out, size_t len)
{
	const char *value = strstr(json, PATCH_BUILD_KEY);
	out[0] = 0;
	if (!value)
		return;
	value += strspn(value + strlen(PATCH_BUILD_KEY), " \t\n:") + strlen(PATCH_BUILD_KEY);
	if (*value++ != '"')
		return;
	size_t n = strcspn(value, "\"");
	snprintf(out, len, "%.*s", (int)(n < len ? n : len - 1), value);
}

static void read_patch_build(const char *root, const char *image, char *out, size_t len)
{
	static char json[16384];
	char path[PATH_MAX * 2];
	snprintf(path, sizeof path, "%s/%.*s.json", root, (int)(strlen(image) - 4), image);
	read_file(path, json, sizeof json);
	find_json_build(json, out, len);
}

static void read_mounted_system_build(char *out, size_t len)
{
	static char props[65536];
	read_file(SYSTEM_MOUNT "/system/build.prop", props, sizeof props);
	const char *value = strstr(props, SYSTEM_BUILD_KEY);
	out[0] = 0;
	if (!value)
		return;
	value += strlen(SYSTEM_BUILD_KEY);
	size_t n = strcspn(value, "\n");
	snprintf(out, len, "%.*s", (int)(n < len ? n : len - 1), value);
}

static void remove_layer(struct plan *p, int i)
{
	size_t after = (size_t)(p->addon_count - i - 1);
	memmove(p->addons[i], p->addons[i + 1], sizeof p->addons[0] * after);
	memmove(&p->slices[i], &p->slices[i + 1], sizeof p->slices[0] * after);
	p->addon_count--;
}

static void drop_foreign_patches(struct plan *p)
{
	char system_build[32], patch_build[32];
	read_mounted_system_build(system_build, sizeof system_build);
	for (int i = 0; i < p->patch_count;) {
		read_patch_build(p->root, p->addons[i], patch_build, sizeof patch_build);
		if (system_build[0] && !strcmp(patch_build, system_build)) {
			i++;
			continue;
		}
		say("%s left out: made for build %s, this system is %s", p->addons[i], patch_build, system_build);
		remove_layer(p, i);
		p->patch_count--;
	}
}

/* An add-on zip from the live stick made for another build is left out the same way: the google-apps add-on brings
 * the Google apps and their permission files checked against one build, and over another one a priv-app missing from
 * the allowlist stops the system from starting (the GApps 20261209-1019 boot loop). One that names no build goes in. */
static void drop_foreign_stick_addons(struct plan *p)
{
	char system_build[32];
	read_mounted_system_build(system_build, sizeof system_build);
	for (int i = p->patch_count; i < p->addon_count;) {
		const char *build = p->slices[i].build;
		if (!p->slices[i].size || !build[0] || !strcmp(build, system_build)) {
			i++;
			continue;
		}
		say("%s left out: made for build %s, this system is %s", p->addons[i], build, system_build);
		remove_layer(p, i);
	}
}

/* A layer's file: relative to the plan's root, or an absolute path (the live stick's add-on zips). */
static void build_layer_path(const struct plan *p, int i, char *out, size_t len)
{
	const char *file = p->addons[i];
	snprintf(out, len, "%s%s%s", file[0] == '/' ? "" : p->root, file[0] == '/' ? "" : "/", file);
}

static int mount_layer(const struct plan *p, int i, const char *target)
{
	char file[PATH_MAX * 2];
	if (!p->slices[i].size)
		return mount_kind("img", p->root, p->addons[i], target, MS_RDONLY);
	build_layer_path(p, i, file, sizeof file);
	return mount_slice(file, &p->slices[i], target);
}

/* The Android root: the system itself, or with add-ons an overlay of them over it. An add-on that
 * does not mount is left out (with the ones after it), so a bad one never keeps Android from booting. */
static void unmount_layers(int count)
{
	for (int i = 0; i < count; i++) {
		char target[64];
		snprintf(target, sizeof target, "%s/%d", ADDON_MOUNT, i);
		umount(target);
	}
}

static int mount_root(struct plan *p)
{
	if (!p->addon_count)
		return mount_kind(p->system_kind, p->root, p->system, ANDROID_ROOT, MS_RDONLY);
	mkdir(SYSTEM_MOUNT, 0755);
	mkdir(ADDON_MOUNT, 0755);
	if (mount_kind(p->system_kind, p->root, p->system, SYSTEM_MOUNT, MS_RDONLY))
		return -1;
	drop_foreign_patches(p);
	drop_foreign_stick_addons(p);
	/* The patches go in all together or not at all; an add-on that does not mount is left out alone. */
	int mounted = 0;
	for (int i = 0; i < p->addon_count; i++) {
		char target[64];
		snprintf(target, sizeof target, "%s/%d", ADDON_MOUNT, mounted);
		mkdir(target, 0755);
		if (mount_layer(p, i, target)) {
			say("%s left out: it does not mount", p->addons[i]);
			if (i < p->patch_count) {
				say("no patch applied");
				unmount_layers(mounted);
				mounted = 0;
				i = p->patch_count - 1;
			}
			continue;
		}
		if (i != mounted) {
			memcpy(p->addons[mounted], p->addons[i], sizeof p->addons[i]);
			p->slices[mounted] = p->slices[i];
		}
		mounted++;
	}
	p->addon_count = mounted;
	char options[512];
	build_lowerdir(mounted, options, sizeof options);
	/* The source must not be "overlay": on a debuggable build Android's init takes every mount whose source
	 * is "overlay" for one of adb remount's, unmounts it and mounts it again from inside the new root, where
	 * these lower folders do not exist; it then aborts and the kernel panics (exit code 0x7f00). */
	if (mounted && !mount(LAYERS_SOURCE, ANDROID_ROOT, "overlay", MS_RDONLY, options))
		return 0;
	if (mounted)
		say("add-ons left out: the overlay does not mount: %s", strerror(errno));
	p->addon_count = 0;
	return mount(SYSTEM_MOUNT, ANDROID_ROOT, NULL, MS_BIND, NULL);
}

/* ---- the layers in the fingerprint PackageManager compares --------------------------------- */

/* PackageManager takes a system change for an upgrade only when the digest of the ro.<partition>.build.fingerprint
 * properties (PackagePartitions.FINGERPRINT) differs from the one in packages.xml. Otherwise it trusts packages.xml:
 * a system app the layers swap for another with the same package name keeps the old one's ABI (the add-on's Play
 * Store took FakeStore's none and could not load its libraries, #409), and the people set up before never get the
 * new apps' default permissions. ro.oem.build.fingerprint is one of those properties and no partition here sets it:
 * with layers it names them, so adding, updating or removing one is an upgrade, as an update is. Without layers it
 * stays unset, as before. Android's init reads this file, the boot image's ramdisk properties, first. */
#define LAYERS_PROP_DIR "/second_stage_resources/system/etc/ramdisk"
#define LAYERS_PROP_KEY "ro.oem.build.fingerprint"
/* In the same file, ro.pc.ksu=1 when KernelSU was loaded: Settings then hides the Root access of pc_rootd, as the
 * KernelSU manager grants root on that start. */
#define KSU_PROP_KEY "ro.pc.ksu"

/* "pc-layers/<count>/<hash of each layer's path, size and time>", empty without layers. */
static void describe_layers(const struct plan *p, char *out, size_t len)
{
	unsigned long long hash = 14695981039346656037ULL; /* FNV-1a */
	out[0] = 0;
	for (int i = 0; i < p->addon_count; i++) {
		char path[PATH_MAX * 2], item[PATH_MAX * 3];
		struct stat st = { 0 };
		build_layer_path(p, i, path, sizeof path);
		stat(path, &st);
		snprintf(item, sizeof item, "%s:%lld:%lld;", p->addons[i], (long long)st.st_size, (long long)st.st_mtime);
		for (const char *c = item; *c; c++)
			hash = (hash ^ (unsigned char)*c) * 1099511628211ULL;
	}
	if (p->addon_count)
		snprintf(out, len, "pc-layers/%d/%016llx", p->addon_count, hash);
}

/* Run inside the Android root, after the first stage mounted /second_stage_resources. */
static void write_ramdisk_props(const char *layers, int ksu)
{
	if (!layers[0] && !ksu)
		return;
	mkdir("/second_stage_resources/system", 0755);
	mkdir("/second_stage_resources/system/etc", 0755);
	mkdir(LAYERS_PROP_DIR, 0755);
	int fd = open(LAYERS_PROP_DIR "/build.prop", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0 || (layers[0] && dprintf(fd, "%s=%s\n", LAYERS_PROP_KEY, layers) < 0) ||
	    (ksu && dprintf(fd, "%s=1\n", KSU_PROP_KEY) < 0))
		say("cannot write %s/build.prop: %s", LAYERS_PROP_DIR, strerror(errno));
	if (fd >= 0)
		close(fd);
}

/* ---- persistent user data for the live ISO (pc.persist=1) ---------------------------------- */

/* The questions go to the screen's console and the answer comes from its keyboard: Android has not
 * started, so this is the only way to ask. */
static void tell(const char *fmt, ...)
{
	char msg[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof msg, fmt, ap);
	va_end(ap);
	int fd = open(SCREEN_CONSOLE, O_WRONLY | O_NOCTTY | O_CLOEXEC);
	if (fd >= 0) {
		dprintf(fd, "%s\n", msg);
		close(fd);
	}
	fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		dprintf(fd, "<5>pc-init: %s\n", msg);
		close(fd);
	}
}

/* The kernel's console level: while the image is made and grown, the loop device's errors on a stick
 * that cannot zero a range (exFAT) would scroll over the question and the wait message. */
#define PRINTK "/proc/sys/kernel/printk"

static void write_text(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	if (write(fd, text, strlen(text)) < 0)
		say("cannot write %s: %s", path, strerror(errno));
	close(fd);
}

static uint64_t persist_room(void)
{
	struct statfs st;
	if (statfs(SRC_MOUNT, &st))
		return 0;
	uint64_t free_bytes = (uint64_t)st.f_bavail * (uint64_t)st.f_bsize;
	uint64_t room = free_bytes > PERSIST_RESERVE ? free_bytes - PERSIST_RESERVE : 0;
	return st.f_type == FAT_SUPER_MAGIC && room > FAT_MAX_FILE ? FAT_MAX_FILE : room;
}

/* A whole number of GB from 1 to max_gb, or 0. */
static uint64_t parse_gb(const char *line, uint64_t max_gb)
{
	char *end;
	unsigned long long gb = strtoull(line, &end, 10);
	while (*end == ' ' || *end == '\n' || *end == '\r')
		end++;
	return end != line && !*end && gb >= 1 && gb <= max_gb ? gb : 0;
}

/* The size typed on the keyboard, or default_gb on Enter or after PERSIST_ASK_SECONDS without an answer. */
static uint64_t ask_gb(uint64_t max_gb, uint64_t default_gb)
{
	int fd = open(SCREEN_CONSOLE, O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (fd < 0)
		return default_gb;
	tcflush(fd, TCIFLUSH);
	uint64_t gb = 0;
	while (!gb) {
		dprintf(fd, "Size in GB, from 1 to %llu [%llu]: ", (unsigned long long)max_gb,
			(unsigned long long)default_gb);
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		char line[64] = { 0 };
		ssize_t n = poll(&pfd, 1, PERSIST_ASK_SECONDS * 1000) == 1 ? read(fd, line, sizeof line - 1) : 0;
		int is_default = n <= 0 || line[0] == '\n';
		gb = is_default ? default_gb : parse_gb(line, max_gb);
		if (n <= 0)
			dprintf(fd, "\n");
	}
	close(fd);
	return gb;
}

static int read_exact(int fd, void *buf, size_t len)
{
	for (size_t done = 0; done < len;) {
		ssize_t n = read(fd, (char *)buf + done, len - done);
		if (n <= 0)
			return -1;
		done += (size_t)n;
	}
	return 0;
}

/* A template: PERSIST_MAGIC, the file system's size (u64, returned in size), then (offset u64, length u32, bytes)
 * records up to a zero length. Everything not in a record is zero. */
static int write_template(const char *template, int out, uint64_t *size)
{
	int in = open(template, O_RDONLY | O_CLOEXEC);
	char magic[4];
	int ok = in >= 0 && !read_exact(in, magic, sizeof magic) && !memcmp(magic, PERSIST_MAGIC, 4) &&
		 !read_exact(in, size, sizeof *size);
	static char buf[1 << 20];
	for (;;) {
		uint64_t off;
		uint32_t len;
		if (!ok || read_exact(in, &off, sizeof off) || read_exact(in, &len, sizeof len) || !len ||
		    len > sizeof buf)
			break;
		ok = !read_exact(in, buf, len) && pwrite(out, buf, len, (off_t)off) == (ssize_t)len;
	}
	if (in >= 0)
		close(in);
	return ok ? 0 : -1;
}

/* Written as .tmp and renamed at the end, so a stick pulled out midway leaves no half image. */
static int create_persist_image(void)
{
	uint64_t room = persist_room();
	uint64_t max_gb = (room + GIB / 2) / GIB;
	if (max_gb < 1) {
		tell("There is not enough free space on the USB stick for saved data.");
		return -1;
	}
	uint64_t default_gb = max_gb < PERSIST_DEFAULT_GB ? max_gb : PERSIST_DEFAULT_GB;
	tell("\033[2J\033[HSaved data: your apps, settings and files will stay on this USB stick, in %s/userdata.img.",
	     PERSIST_DIR);
	tell("Free space on the stick: about %llu GB.", (unsigned long long)max_gb);
	uint64_t gb = ask_gb(max_gb, default_gb);
	uint64_t size = gb * GIB > room ? room / EXT4_BLOCK * EXT4_BLOCK : gb * GIB;
	tell("Creating %llu GB on the stick. On some sticks this takes a few minutes, please wait.",
	     (unsigned long long)gb);
	mkdir(SRC_MOUNT "/" PERSIST_DIR, 0755);
	const char *tmp = PERSIST_IMAGE ".tmp";
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	uint64_t template_size;
	int ok = fd >= 0 && !write_template(PERSIST_TEMPLATE, fd, &template_size) && !ftruncate(fd, (off_t)size) &&
		 !fsync(fd);
	int err = errno;
	if (fd >= 0)
		close(fd);
	ok = ok && !rename(tmp, PERSIST_IMAGE);
	sync();
	if (ok)
		return 0;
	unlink(tmp);
	tell("Could not create the saved data on the stick: %s.", strerror(err));
	return -1;
}

/* The image may be larger than its file system: on the first boot, or after one cut short. */
static void grow_persist_data(void)
{
	struct stat st;
	int fd = open(ANDROID_ROOT "/data", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	uint64_t blocks = !stat(PERSIST_IMAGE, &st) ? (uint64_t)st.st_size / EXT4_BLOCK : 0;
	if (fd >= 0 && blocks && ioctl(fd, EXT4_IOC_RESIZE_FS, &blocks))
		say("cannot grow the saved data to %llu blocks: %s", (unsigned long long)blocks, strerror(errno));
	if (fd >= 0)
		close(fd);
}

static int prepare_persist_data(struct plan *p)
{
	if (mount(NULL, SRC_MOUNT, NULL, MS_REMOUNT, NULL)) {
		tell("This USB stick cannot keep saved data (written as a disk image). This boot keeps it in RAM.");
		return -1;
	}
	if (!is_file(PERSIST_IMAGE) && create_persist_image())
		return -1;
	if (mount_image(PERSIST_IMAGE, ANDROID_ROOT "/data", MS_NOSUID | MS_NODEV | MS_NOATIME)) {
		tell("Could not open the saved data in %s/userdata.img. This boot keeps it in RAM.", PERSIST_DIR);
		return -1;
	}
	grow_persist_data();
	snprintf(p->data, sizeof p->data, "%s/userdata.img (stick)", PERSIST_DIR);
	p->data_kind = "img";
	return 0;
}

static int mount_persist_data(struct plan *p)
{
	char level[64];
	read_file(PRINTK, level, sizeof level);
	write_text(PRINTK, "1");
	int failed = prepare_persist_data(p);
	char *end = level + strcspn(level, " \t\n");
	*end = 0;
	write_text(PRINTK, level[0] ? level : "4");
	return failed;
}

static int mount_data(const struct options *o, struct plan *p)
{
	if (o->live && o->persist && !mount_persist_data(p))
		return 0;
	if (o->live && o->persist)
		sleep(5);
	return mount_kind(p->data_kind, p->root, p->data, ANDROID_ROOT "/data", MS_NOSUID | MS_NODEV | MS_NOATIME);
}

/* ---- /metadata where the install folder keeps no owners -------------------------------------- */

/* Android's init gives the folders of /metadata owners and SELinux labels (/metadata/aconfig is root:system 0775).
 * FAT and exFAT keep no owners: the chown failed, aconfigd could not set up its flags, system_server died at every
 * start and the boot stayed on the animation (#410). NTFS (ntfs3) keeps owners but no SELinux labels. On those
 * /metadata is an ext4 image in the install folder, as /data is (data.img): the installer makes it, and pc-init on
 * the first boot of an install that has none. When it cannot be made or mounted, /metadata is RAM for that boot, as
 * on the live ISO: nothing Android needs to keep across boots lives there (no metadata encryption, fstab.pc; the
 * keys of encrypted data are in /data), and what is ours stays in the folder (PERSISTENT_PIECES). */
#define EXFAT_SUPER_MAGIC 0x2011bab0
#define NTFS3_SUPER_MAGIC 0x7366746e
#define FUSE_SUPER_MAGIC 0x65735546

static const unsigned long OWNERLESS_FS[] = { FAT_SUPER_MAGIC, EXFAT_SUPER_MAGIC, NTFS3_SUPER_MAGIC, FUSE_SUPER_MAGIC };

static int is_ownerless_fs(const char *path)
{
	struct statfs st;
	if (statfs(path, &st))
		return 0;
	for (size_t i = 0; i < sizeof OWNERLESS_FS / sizeof *OWNERLESS_FS; i++)
		if ((unsigned long)st.f_type == OWNERLESS_FS[i])
			return 1;
	return 0;
}

/* Written as .tmp and renamed at the end, so a power cut leaves no half image. */
static int create_metadata_image(const char *image)
{
	char tmp[PATH_MAX * 3];
	snprintf(tmp, sizeof tmp, "%s.tmp", image);
	uint64_t size = 0;
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	int ok = fd >= 0 && !write_template(METADATA_TEMPLATE, fd, &size) && !ftruncate(fd, (off_t)size) && !fsync(fd);
	int err = errno;
	if (fd >= 0)
		close(fd);
	ok = ok && !rename(tmp, image);
	if (ok) {
		say("created %s", image);
		return 0;
	}
	unlink(tmp);
	say("cannot create %s: %s", image, strerror(err));
	return -1;
}

static void use_ram_metadata(struct plan *p)
{
	say("/metadata is in RAM on this boot");
	p->metadata_kind = "tmpfs";
	p->metadata[0] = 0;
}

/* The metadata/ folder on a file system without owners gives way to metadata.img, made here. */
static void move_metadata_to_image(const struct options *o, struct plan *p)
{
	char folder[PATH_MAX * 2], image[PATH_MAX * 2];
	snprintf(folder, sizeof folder, "%s/%s", p->root, o->src);
	if (strcmp(p->metadata_kind, "dir") || !is_ownerless_fs(folder))
		return;
	snprintf(image, sizeof image, "%s/%s/" METADATA_IMAGE, p->root, o->src);
	if (create_metadata_image(image)) {
		use_ram_metadata(p);
		return;
	}
	p->metadata_kind = "img";
	snprintf(p->metadata, sizeof p->metadata, "%s/" METADATA_IMAGE, o->src);
}

/* What stays in the folder's metadata/, where Windows and the installer reach it, when /metadata is not that folder:
 * the boot logs and the firmware downloaded on this PC, bound from there. */
static const char *const PERSISTENT_PIECES[] = { "pc-logs", "pc-firmware" };
#define ENCRYPT_MARKER "pc-encrypt"

/* The installer writes the person's choice to encrypt new data into the folder (pc-crypto.sh reads it on the first
 * start); the folder's marker, or its absence, is the one that counts. */
static void copy_encrypt_marker(const char *folder)
{
	char from[PATH_MAX * 3];
	const char *to = ANDROID_ROOT "/metadata/" ENCRYPT_MARKER;
	snprintf(from, sizeof from, "%s/" ENCRYPT_MARKER, folder);
	if (!is_file(from)) {
		unlink(to);
		return;
	}
	int fd = open(to, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
	if (fd < 0) {
		say("cannot copy the encryption choice to /metadata: %s", strerror(errno));
		return;
	}
	close(fd);
}

static void keep_pieces_in_folder(const struct options *o, const struct plan *p)
{
	char folder[PATH_MAX * 2];
	snprintf(folder, sizeof folder, "%s/%s/metadata", p->root, o->src);
	mkdir(folder, 0755);
	for (size_t i = 0; i < sizeof PERSISTENT_PIECES / sizeof *PERSISTENT_PIECES; i++) {
		char from[PATH_MAX * 3], to[PATH_MAX];
		snprintf(from, sizeof from, "%s/%s", folder, PERSISTENT_PIECES[i]);
		snprintf(to, sizeof to, ANDROID_ROOT "/metadata/%s", PERSISTENT_PIECES[i]);
		mkdir(from, 0700);
		mkdir(to, 0700);
		if (mount(from, to, NULL, MS_BIND, NULL))
			say("cannot keep %s in the install folder: %s", PERSISTENT_PIECES[i], strerror(errno));
	}
	copy_encrypt_marker(folder);
}

static void mount_metadata(const struct options *o, struct plan *p)
{
	move_metadata_to_image(o, p);
	int failed = mount_kind(p->metadata_kind, p->root, p->metadata, ANDROID_ROOT "/metadata", METADATA_FLAGS);
	if (failed && !strcmp(p->metadata_kind, "img")) {
		use_ram_metadata(p);
		failed = mount_ram(NULL, ANDROID_ROOT "/metadata", METADATA_FLAGS);
	}
	if (failed)
		say("cannot mount /metadata");
	if (!o->live && strcmp(p->metadata_kind, "dir"))
		keep_pieces_in_folder(o, p);
}

/* ---- APEXes decompressed for another system --------------------------------------------- */

/* The system ships most APEXes compressed, and the first boot decompresses them into
 * /data/apex/decompressed. Every build has the same APEX versions, so once the system changed (an
 * update, or the installer replacing it) apexd took the old system's files for the new one, refused
 * them and asked for a reboot that never came: "Starting Android" on every boot (an HP 255 G10).
 * The build they came from is noted in /data; when the running system is another build they go, and
 * apexd decompresses the new system's. */
#define DECOMPRESSED_APEXES ANDROID_ROOT "/data/apex/decompressed"
#define DECOMPRESSED_BUILD ANDROID_ROOT "/data/.pc-apex-build"
#define BUILD_DATE_KEY "\nro.build.date.utc="

static void read_system_build(char *out, size_t len)
{
	static char props[65536];
	read_file(ANDROID_ROOT "/system/build.prop", props, sizeof props);
	const char *value = strstr(props, BUILD_DATE_KEY);
	out[0] = 0;
	if (!value)
		return;
	value += strlen(BUILD_DATE_KEY);
	size_t n = strcspn(value, "\n");
	snprintf(out, len, "%.*s", (int)(n < len ? n : len - 1), value);
}

static void drop_stale_decompressed_apexes(void)
{
	char running[32], noted[32];
	read_system_build(running, sizeof running);
	if (!running[0])
		return;
	read_file(DECOMPRESSED_BUILD, noted, sizeof noted);
	if (!strcmp(running, noted))
		return;
	if (remove_tree(DECOMPRESSED_APEXES))
		say("cannot remove %s: %s", DECOMPRESSED_APEXES, strerror(errno));
	else if (noted[0])
		say("system build %s replaced %s: decompressed APEXes removed", running, noted);
	int fd = open(DECOMPRESSED_BUILD, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0 || write(fd, running, strlen(running)) < 0)
		say("cannot write %s: %s", DECOMPRESSED_BUILD, strerror(errno));
	if (fd >= 0)
		close(fd);
}

/* A power cut can leave the decompressed APEXes damaged. The system build is the same, so the check above
 * keeps them and Android loops before the UI (init kills the services, UPDATABLE_CRASHING resets the flags,
 * again and again). pc-init counts the boots in /data/.pc-boot-attempts, before it hands over to Android,
 * and the init action on sys.boot_completed=1 (init.pc.rc) removes the file once a boot really finished.
 * When two boots in a row never finished, the decompressed APEXes go and apexd makes them again; a single
 * slow first boot cannot trigger it, as the count only reaches 2 on the third try. Only what apexd derives
 * from the system's compressed APEXes is removed: /data/apex/active (updates from the store) and the
 * sessions stay (this apexd keeps no separate hashtree folder). pc.apex_reset=1 on the kernel command line
 * does the same cleanup at once. The live ISO (data in RAM) neither counts nor cleans. */
#define BOOT_ATTEMPTS ANDROID_ROOT "/data/.pc-boot-attempts"
#define BOOT_ATTEMPTS_LIMIT 2

static int read_boot_attempts(void)
{
	char text[16];
	read_file(BOOT_ATTEMPTS, text, sizeof text);
	return atoi(text);
}

static void write_boot_attempts(int count)
{
	char text[16];
	snprintf(text, sizeof text, "%d\n", count);
	int fd = open(BOOT_ATTEMPTS, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	int ok = fd >= 0 && write(fd, text, strlen(text)) > 0 && !fsync(fd);
	if (!ok)
		say("cannot write %s: %s", BOOT_ATTEMPTS, strerror(errno));
	if (fd >= 0)
		close(fd);
}

static void recover_decompressed_apexes(const struct options *o)
{
	if (o->live)
		return;
	int attempts = read_boot_attempts();
	int reset = o->apex_reset || attempts >= BOOT_ATTEMPTS_LIMIT;
	if (reset && remove_tree(DECOMPRESSED_APEXES))
		say("cannot remove %s: %s", DECOMPRESSED_APEXES, strerror(errno));
	else if (reset)
		say(o->apex_reset ? "pc.apex_reset=1: decompressed APEXes removed"
				  : "two starts did not finish: decompressed APEXes removed");
	write_boot_attempts(reset ? 1 : attempts + 1);
	sync();
}

/* ---- the first start's message ------------------------------------------------------------ */

/* A system's first start (no package list yet: new user data, the live ISO, or the first boot of an update)
 * spends minutes unpacking APEXes and compiling ART before Android's boot animation. A child of pc-init shows
 * that: the system's own pc-prepare (bootlog/pc_prepare.cpp), a static program that draws on the graphics
 * cards. Its file and its folder of pictures are opened before the fork, as the root moves away meanwhile.
 * On a system without it (or when it cannot draw) the child writes text on the console, which the kernel moves
 * to the graphics card's driver when that replaces the firmware's screen; it keeps the console in text mode
 * until SurfaceFlinger runs, then switches it to graphics mode so nothing repaints over Android. */
#define PREPARE_PROGRAM ANDROID_ROOT "/system/system_ext/bin/pc-prepare"
#define PREPARE_ASSETS ANDROID_ROOT "/system/system_ext/etc/pc-bootlog"
#define FIRST_START_MAX_SECONDS (30 * 60)

static const struct {
	const char *lang;
	const char *title;
	const char *note;
} FIRST_START_TEXTS[] = {
	{ "en", "Preparing the system", "The first start takes a few minutes." },
	{ "pt", "Preparando o sistema", "A primeira inicialização leva alguns minutos." },
	{ "es", "Preparando el sistema", "El primer inicio tarda unos minutos." },
};

/* Encrypted data (file-based encryption, rootdir/pc-crypto.sh) keeps its file names hidden until Android loads
 * its keys, so packages.xml cannot be found from here. Its parents that are never encrypted (/data/system_de) are
 * readable: vold makes /data/system_de/0 on the first start. */
static int has_started_before(void)
{
	if (!access(ANDROID_ROOT "/data/system/packages.xml", F_OK))
		return 1;
	return !access(ANDROID_ROOT "/data/unencrypted", F_OK) && !access(ANDROID_ROOT "/data/system_de/0", F_OK);
}

/* pc.prepare=1 on the kernel's command line shows it on any boot, to look at it. */
static int is_first_start(int updated, const char *cmdline)
{
	return updated || strstr(cmdline, " pc.prepare=1") || !has_started_before();
}

static int has_surfaceflinger(void)
{
	DIR *d = opendir("/proc");
	int found = 0;
	for (struct dirent *e; d && !found && (e = readdir(d));) {
		char path[NAME_MAX + 16], comm[32] = "";
		if (e->d_name[0] < '1' || e->d_name[0] > '9')
			continue;
		snprintf(path, sizeof path, "/proc/%s/comm", e->d_name);
		read_file(path, comm, sizeof comm);
		found = !strcmp(comm, "surfaceflinger\n");
	}
	if (d)
		closedir(d);
	return found;
}

static size_t text_columns(const char *text)
{
	size_t n = 0;
	for (const unsigned char *c = (const unsigned char *)text; *c; c++)
		n += (*c & 0xc0) != 0x80;
	return n;
}

static size_t put_centered(char *out, size_t len, unsigned row, unsigned cols, const char *text)
{
	size_t width = text_columns(text);
	int n = snprintf(out, len, "\033[%u;%zuH%s", row, cols > width ? (cols - width) / 2 + 1 : 1, text);
	return n > 0 && (size_t)n < len ? (size_t)n : 0;
}

/* Dots that grow every second, so a long wait does not look frozen. Same width, so they stay centered. */
static const char *const WAIT_DOTS[] = { ".   ", "..  ", "... ", "...." };

/* Clears the console and writes the text in its middle, in one write: a driver taking over the screen
 * can leave old text anywhere, and one write leaves nothing time to flicker. */
static void draw_first_start(int fd, size_t t, int tick)
{
	struct winsize ws;
	if (ioctl(fd, TIOCGWINSZ, &ws) || ws.ws_row < 4 || ws.ws_col < 20)
		return;
	char buf[512];
	size_t used = (size_t)snprintf(buf, sizeof buf, "\033[?25l\033[2J");
	used += put_centered(buf + used, sizeof buf - used, ws.ws_row / 2, ws.ws_col, FIRST_START_TEXTS[t].title);
	used += put_centered(buf + used, sizeof buf - used, ws.ws_row / 2 + 2, ws.ws_col, FIRST_START_TEXTS[t].note);
	used += put_centered(buf + used, sizeof buf - used, ws.ws_row / 2 + 4, ws.ws_col, WAIT_DOTS[tick % 4]);
	if (write(fd, buf, used) < 0)
		say("first start text: %s", strerror(errno));
}

/* The graphics card's driver changes the console's size when it takes over, and that can wipe or move the
 * text: it is written again every second. */
static void keep_first_start(int fd, size_t t)
{
	for (int i = 0; i < FIRST_START_MAX_SECONDS && !has_surfaceflinger(); i++) {
		draw_first_start(fd, t, i);
		sleep(1);
	}
	if (ioctl(fd, KDSETMODE, KD_GRAPHICS))
		say("%s stays in text mode: %s", SCREEN_CONSOLE, strerror(errno));
}

/* Runs pc-prepare until the boot animation; 0 when it did its part. */
static int run_prepare(int program, int assets)
{
	char *const argv[] = { "pc-prepare", update_lang, NULL };
	char *const envp[] = { NULL };
	int status = 0;
	pid_t pid = program < 0 || assets < 0 ? -1 : fork();
	if (pid == 0) {
		if (!fchdir(assets))
			fexecve(program, argv, envp);
		_exit(127);
	}
	while (pid > 0 && waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	return pid > 0 && WIFEXITED(status) && !WEXITSTATUS(status) ? 0 : -1;
}

static void show_first_start_text(int quiet);

static void show_first_start(int quiet)
{
	int program = open(PREPARE_PROGRAM, O_RDONLY | O_CLOEXEC);
	int assets = open(PREPARE_ASSETS, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (program >= 0 && assets >= 0 && fork() == 0) {
		stop_text_console();
		if (run_prepare(program, assets) && !has_surfaceflinger())
			show_first_start_text(quiet);
		_exit(0);
	}
	if (program < 0 || assets < 0)
		show_first_start_text(quiet);
	else
		say("first start: pc-prepare shows that the system is being prepared");
	close(program);
	close(assets);
}

static void show_first_start_text(int quiet)
{
	int fd = open(SCREEN_CONSOLE, O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (fd < 0) {
		stop_text_console();
		return;
	}
	/* The update screen, or pc-prepare, left the console in graphics mode, where it draws no text. */
	if (ioctl(fd, KDSETMODE, KD_TEXT))
		say("%s stays in graphics mode: %s", SCREEN_CONSOLE, strerror(errno));
	size_t t = 0;
	for (size_t i = 0; i < sizeof FIRST_START_TEXTS / sizeof *FIRST_START_TEXTS; i++)
		t = strcmp(FIRST_START_TEXTS[i].lang, update_lang) ? t : i;
	say("first start: the console shows that the system is being prepared");
	/* Kernel messages would scroll the text away; the debug entries (no quiet) keep them. */
	if (quiet)
		write_text(PRINTK, "1");
	draw_first_start(fd, t, 0);
	if (fork() == 0) {
		keep_first_start(fd, t);
		_exit(0);
	}
	close(fd);
}

#define LOG_STICK_TRIES 2
#define LOG_STICK_README "Logs of the last boots of LineageOS for PCs. Send this folder to the developer.\n"

/* The disk a block device belongs to: its own name, or the parent of a partition. */
static int disk_of(const char *name, char *disk, size_t len)
{
	char link[PATH_MAX], real[PATH_MAX], part[PATH_MAX + 16];
	snprintf(link, sizeof link, "/sys/class/block/%s", name);
	if (!realpath(link, real))
		return -1;
	snprintf(part, sizeof part, "%s/partition", real);
	char *slash = strrchr(real, '/');
	if (access(part, F_OK) == 0 && slash) {
		*slash = 0;
		slash = strrchr(real, '/');
	}
	snprintf(disk, len, "%s", slash ? slash + 1 : name);
	return 0;
}

static int is_removable_disk(const char *disk)
{
	char path[PATH_MAX], value[8] = "", real[PATH_MAX];
	snprintf(path, sizeof path, "/sys/class/block/%s/removable", disk);
	read_file(path, value, sizeof value);
	snprintf(path, sizeof path, "/sys/class/block/%s", disk);
	return value[0] == '1' || (realpath(path, real) && strstr(real, "/usb"));
}

/* The disk holding the live ISO: the device mounted on SRC_MOUNT. */
static int find_source_disk(char *disk, size_t len)
{
	char mounts[8192];
	mounts[0] = 0;
	read_file("/proc/mounts", mounts, sizeof mounts);
	char *line = strstr(mounts, " " SRC_MOUNT " ");
	while (line && line > mounts && line[-1] != '\n')
		line--;
	if (!line || strncmp(line, "/dev/", 5))
		return -1;
	char name[64];
	return sscanf(line + 5, "%63s", name) == 1 ? disk_of(name, disk, len) : -1;
}

/* A partition with less room than this fills up in one boot (a DD-written ISO's own ESP is sized to
 * its files), and the logger then dies: it is not a place for the logs. */
#define LOG_STICK_MIN_FREE (64ULL << 20)

static int has_room_for_logs(const char *mount_point)
{
	struct statfs st;
	return !statfs(mount_point, &st) && (uint64_t)st.f_bavail * (uint64_t)st.f_bsize >= LOG_STICK_MIN_FREE;
}

static int mount_log_stick(const char *dev)
{
	static const char *const FAT[] = { "vfat", "exfat" };
	for (size_t i = 0; i < sizeof FAT / sizeof *FAT; i++) {
		if (mount(dev, LOG_STICK_MOUNT, FAT[i], MS_NOATIME, NULL))
			continue;
		if (has_room_for_logs(LOG_STICK_MOUNT))
			return 0;
		say("skip %s for the boot logs: less than 64 MB free", dev);
		umount(LOG_STICK_MOUNT);
	}
	return -1;
}

static int is_log_stick_candidate(const char *name, const char *source_disk)
{
	char disk[64];
	return is_candidate(name) && !disk_of(name, disk, sizeof disk) && strcmp(disk, source_disk) &&
	       is_removable_disk(disk);
}

static void write_log_stick_readme(void)
{
	int fd = open(LOG_STICK_MOUNT "/" LIVE_LOGS "/README.txt", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return;
	if (write(fd, LOG_STICK_README, strlen(LOG_STICK_README)) < 0)
		say("cannot write the logs README: %s", strerror(errno));
	close(fd);
}

/* Mounts the first FAT32 or exFAT partition of a removable disk other than the ISO's. */
static int mount_second_stick(const char *source_disk)
{
	DIR *dir = opendir("/sys/class/block");
	if (!dir)
		return -1;
	int mounted = -1;
	char dev[PATH_MAX];
	for (struct dirent *e; mounted && (e = readdir(dir));) {
		if (e->d_name[0] == '.' || !is_log_stick_candidate(e->d_name, source_disk))
			continue;
		snprintf(dev, sizeof dev, "/dev/%s", e->d_name);
		mounted = mount_log_stick(dev);
		if (!mounted)
			say("boot logs go to %s", dev);
	}
	closedir(dir);
	return mounted;
}

/* ---- the menu for where to save the logs ---------------------------------------------------- */

/* With no second stick found, the screen asks where the logs go. The tester may be blind: every key
 * and the timeout beep, and with no answer in LOG_MENU_SECONDS the logs are not saved and the boot goes
 * on. Keys come from the console (/dev/tty0), which the kernel's keyboard drivers feed. */
#define LOG_MENU_SECONDS 15
#define MAX_LOG_TARGETS 8
#define PIT_HZ 1193180

struct log_target {
	char dev[64];
	const char *fstype;
	char text[192];
};

static void beep(int fd, unsigned hz, unsigned ms)
{
	if (ioctl(fd, KDMKTONE, (unsigned long)((ms << 16) | (PIT_HZ / hz))) && write(fd, "\a", 1) < 0)
		say("no beep: %s", strerror(errno));
}

static void copy_label(char *out, size_t len, const unsigned char *raw, size_t raw_len)
{
	size_t n = 0;
	for (size_t i = 0; i < raw_len && raw[i] && n + 1 < len; i++)
		out[n++] = raw[i] >= 32 && raw[i] < 127 ? (char)raw[i] : '?';
	while (n && out[n - 1] == ' ')
		n--;
	out[n] = 0;
}

/* The file system of a partition from its first sectors, without mounting it: mounting an internal
 * disk only to look would write to it. ext4 with an unfinished journal is left out (mounting it
 * replays the journal). */
static int probe_fs(const char *dev, const char **fstype, const char **fsname, char *label, size_t len)
{
	unsigned char b[2048];
	int fd = open(dev, O_RDONLY | O_CLOEXEC);
	ssize_t n = fd < 0 ? -1 : pread(fd, b, sizeof b, 0);
	if (fd >= 0)
		close(fd);
	label[0] = 0;
	if (n < (ssize_t)sizeof b)
		return -1;
	if (!memcmp(b + 3, "NTFS    ", 8))
		return *fstype = "ntfs3", *fsname = "NTFS", 0;
	if (!memcmp(b + 3, "EXFAT   ", 8))
		return *fstype = "exfat", *fsname = "exFAT", 0;
	if (b[510] == 0x55 && b[511] == 0xAA && !memcmp(b + 82, "FAT32   ", 8)) {
		copy_label(label, len, b + 71, 11);
		return *fstype = "vfat", *fsname = "FAT32", 0;
	}
	if (b[510] == 0x55 && b[511] == 0xAA && !memcmp(b + 54, "FAT16   ", 8)) {
		copy_label(label, len, b + 43, 11);
		return *fstype = "vfat", *fsname = "FAT16", 0;
	}
	int is_ext = b[1080] == 0x53 && b[1081] == 0xEF;
	int needs_recovery = b[1120] & 4;
	if (!is_ext || needs_recovery)
		return -1;
	copy_label(label, len, b + 1144, 16);
	return *fstype = "ext4", *fsname = "ext4", 0;
}

static void format_size(char *out, size_t len, uint64_t bytes)
{
	if (bytes >= 1000000000ULL)
		snprintf(out, len, "%.1f GB", (double)bytes / 1e9);
	else
		snprintf(out, len, "%llu MB", (unsigned long long)(bytes / 1000000ULL));
}

static const char *disk_kind(const char *disk)
{
	char path[PATH_MAX], real[PATH_MAX];
	snprintf(path, sizeof path, "/sys/class/block/%s", disk);
	if (realpath(path, real) && strstr(real, "/usb"))
		return "USB stick";
	return !strncmp(disk, "mmcblk", 6) && is_removable_disk(disk) ? "SD card" : "internal disk";
}

static void describe_log_target(struct log_target *t, const char *name, const char *disk, const char *fsname,
				const char *label)
{
	char path[PATH_MAX], model[64] = "", size[32] = "";
	unsigned long long sectors = 0;
	snprintf(path, sizeof path, "/sys/class/block/%s/device/model", disk);
	read_file(path, model, sizeof model);
	copy_label(model, sizeof model, (const unsigned char *)model, strcspn(model, "\n"));
	snprintf(path, sizeof path, "/sys/class/block/%s/size", name);
	char raw[32] = "";
	read_file(path, raw, sizeof raw);
	sectors = strtoull(raw, NULL, 10);
	format_size(size, sizeof size, sectors * 512ULL);
	snprintf(t->text, sizeof t->text, "%s%s%s, %s, %s%s%s", disk_kind(disk), model[0] ? " " : "", model, size,
		 fsname, label[0] ? ", " : "", label);
}

static int has_partitions(const char *name)
{
	char path[PATH_MAX];
	snprintf(path, sizeof path, "/sys/class/block/%s", name);
	DIR *dir = opendir(path);
	int found = 0;
	for (struct dirent *e; dir && !found && (e = readdir(dir));)
		found = !strncmp(e->d_name, name, strlen(name));
	if (dir)
		closedir(dir);
	return found;
}

static int by_dev(const void *a, const void *b)
{
	return strcmp(((const struct log_target *)a)->dev, ((const struct log_target *)b)->dev);
}

static int add_log_target(struct log_target *list, int count, const char *name, const char *source_disk)
{
	char disk[64], dev[64], label[32];
	const char *fstype, *fsname;
	if (!is_candidate(name) || disk_of(name, disk, sizeof disk) || !strcmp(disk, source_disk))
		return count;
	if (!strcmp(disk, name) && has_partitions(name))
		return count;
	snprintf(dev, sizeof dev, "/dev/%s", name);
	if (probe_fs(dev, &fstype, &fsname, label, sizeof label))
		return count;
	snprintf(list[count].dev, sizeof list[count].dev, "%s", dev);
	list[count].fstype = fstype;
	describe_log_target(&list[count], name, disk, fsname, label);
	return count + 1;
}

/* Every partition the logs can go to (FAT, exFAT, ext4, and NTFS through the kernel's ntfs3). */
static int find_log_targets(struct log_target *list, const char *source_disk)
{
	DIR *dir = opendir("/sys/class/block");
	int count = 0;
	for (struct dirent *e; dir && count < MAX_LOG_TARGETS && (e = readdir(dir));)
		count = e->d_name[0] == '.' ? count : add_log_target(list, count, e->d_name, source_disk);
	if (dir)
		closedir(dir);
	qsort(list, (size_t)count, sizeof *list, by_dev);
	return count;
}

static void draw_log_menu(int fd, const struct log_target *list, int count, int sel, int left)
{
	char buf[4096];
	size_t used = (size_t)snprintf(buf, sizeof buf,
				       "\033[2J\033[H\033[?25lWhere to save the boot logs?\n\n"
				       "Use the arrow keys and Enter, or press a number.\n\n");
	for (int i = 0; i <= count && used < sizeof buf - 256; i++)
		used += (size_t)snprintf(buf + used, sizeof buf - used, "%s %d. %s\n", i == sel ? ">" : " ", i + 1,
					 i ? list[i - 1].text : "Do not save the logs");
	snprintf(buf + used, sizeof buf - used, "\nWithout an answer, the logs are not saved in %d s.\n", left);
	if (write(fd, buf, strlen(buf)) < 0)
		say("log menu: %s", strerror(errno));
}

/* Applies one key to the selection; returns the entry confirmed (0 is "do not save"), or -1. */
static int apply_menu_key(char c, int *esc, int *sel, int entries)
{
	if (*esc == 1) {
		*esc = c == '[' ? 2 : 0;
		return -1;
	}
	if (*esc == 2) {
		*esc = 0;
		*sel = c == 'A' ? (*sel + entries - 1) % entries : c == 'B' ? (*sel + 1) % entries : *sel;
		return -1;
	}
	*esc = c == 27;
	if (c == '\n' || c == '\r')
		return *sel;
	return c >= '1' && c < '1' + entries ? c - '1' : -1;
}

static int run_log_menu(int fd, const struct log_target *list, int count)
{
	int entries = count + 1, sel = 0, esc = 0, left = LOG_MENU_SECONDS;
	tcflush(fd, TCIFLUSH);
	for (;;) {
		draw_log_menu(fd, list, count, sel, left);
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		char keys[16];
		ssize_t n = poll(&pfd, 1, 1000) == 1 ? read(fd, keys, sizeof keys) : 0;
		if (n <= 0 && --left <= 0)
			return beep(fd, 600, 400), 0;
		int chosen = -1;
		for (ssize_t i = 0; i < n && chosen < 0; i++)
			chosen = apply_menu_key(keys[i], &esc, &sel, entries);
		left = n > 0 ? LOG_MENU_SECONDS : left;
		beep(fd, chosen >= 0 ? 1500 : 1000, chosen >= 0 ? 150 : 40);
		if (chosen >= 0)
			return chosen;
	}
}

/* The entry picked on the console: 0 is "do not save", 1 and up are the list. */
static int ask_log_target(const struct log_target *list, int count)
{
	char printk_level[32] = "";
	int fd = open(SCREEN_CONSOLE, O_RDWR | O_NOCTTY | O_CLOEXEC);
	struct termios saved, raw;
	if (fd < 0 || tcgetattr(fd, &saved)) {
		if (fd >= 0)
			close(fd);
		return 0;
	}
	raw = saved;
	raw.c_iflag &= ~(tcflag_t)(ICRNL | IXON);
	raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG);
	tcsetattr(fd, TCSANOW, &raw);
	/* Kernel messages would scroll over the menu. */
	read_file(PRINTK, printk_level, sizeof printk_level);
	write_text(PRINTK, "1");
	int chosen = run_log_menu(fd, list, count);
	write_text(PRINTK, printk_level);
	tcsetattr(fd, TCSANOW, &saved);
	dprintf(fd, "\033[2J\033[H");
	close(fd);
	return chosen;
}

/* Mounts what the menu picked (read-write, no other option); 0 when it is ready for the logs. */
static int mount_chosen_target(const char *source_disk)
{
	struct log_target list[MAX_LOG_TARGETS];
	int count = find_log_targets(list, source_disk);
	int chosen = count ? ask_log_target(list, count) : 0;
	if (!chosen)
		return -1;
	const struct log_target *t = &list[chosen - 1];
	if (mount(t->dev, LOG_STICK_MOUNT, t->fstype, MS_NOATIME, NULL)) {
		say("cannot mount %s for the boot logs: %s", t->dev, strerror(errno));
		return -1;
	}
	if (!has_room_for_logs(LOG_STICK_MOUNT)) {
		say("skip %s for the boot logs: less than 64 MB free", t->dev);
		umount(LOG_STICK_MOUNT);
		return -1;
	}
	say("boot logs go to %s", t->dev);
	return 0;
}

static int run_steps(const struct step *steps, size_t count)
{
	for (size_t i = 0; i < count; i++)
		if (steps[i].run(&steps[i])) {
			say("boot logs: %s: %s", steps[i].target, strerror(errno));
			return -1;
		}
	return 0;
}

/* The ISO is read-only: its logs go to a FAT32 or exFAT stick plugged in next to it. A stick plugged
 * in a moment after power-on still shows up while the scan waits for USB. */
static void keep_logs_on_second_stick(void)
{
	char source_disk[64] = "";
	find_source_disk(source_disk, sizeof source_disk);
	mkdir(LOG_STICK_MOUNT, 0755);
	int tries = 0;
	while (mount_second_stick(source_disk) && ++tries <= LOG_STICK_TRIES)
		sleep(1);
	if (tries > LOG_STICK_TRIES && mount_chosen_target(source_disk)) {
		say("boot logs stay in RAM");
		return;
	}
	if (run_steps(LOG_STICK_STEPS, sizeof LOG_STICK_STEPS / sizeof *LOG_STICK_STEPS))
		return;
	write_log_stick_readme();
	say("boot logs in %s on the second stick", LIVE_LOGS);
}

static void keep_live_logs(const struct plan *p)
{
	if (!p->logs[0])
		return;
	if (run_steps(LIVE_LOGS_STEPS, sizeof LIVE_LOGS_STEPS / sizeof *LIVE_LOGS_STEPS)) {
		keep_logs_on_second_stick();
		return;
	}
	say("boot logs in %s on the stick", LIVE_LOGS);
}

/* ---- add-ons from the stick, for the live ISO ---------------------------------------------------- */

/* Add-on zips as they are downloaded (google-apps-<version>-<stamp>.zip: addon.img and addon.json stored without
 * compression, addons/make_addon.py) in this folder at the root of the partition holding the live ISO (Ventoy's
 * exFAT, a stick made in Rufus' ISO mode), or of a FAT32 or exFAT stick plugged in next to a stick that is the ISO
 * itself (written with dd or Etcher, read-only). Each addon.img is laid over the live system from its bytes inside
 * the zip, read-only: nothing is written to the stick. The user data is in RAM, so every live boot is a first start
 * and Android takes in the add-on's apps; with pc.persist=1 the layers' fingerprint (describe_layers) makes adding or
 * removing a zip an upgrade, as on an install. An add-on made for another build is left out (mount_root). The
 * installer copies the same zip into a new install (PcInstaller, pc-installd stick_google_apps). */
#define STICK_ADDONS "lineage-pc-addons"
#define ADDON_STICK_MOUNT "/mnt/addon-stick"
#define ZIP_DIR_MAX (64 * 1024)
#define ZIP_TAIL_MAX (ZIP_DIR_MAX + 22)
#define ZIP_MAX_ENTRIES 16
#define ADDON_JSON_MAX 4096

struct zip_member {
	unsigned long long offset, size;
};

static unsigned zip_u16(const unsigned char *b) { return (unsigned)(b[0] | b[1] << 8); }

static unsigned long long zip_u32(const unsigned char *b)
{
	return (unsigned long long)b[0] | (unsigned long long)b[1] << 8 | (unsigned long long)b[2] << 16 |
	       (unsigned long long)b[3] << 24;
}

/* The central directory, from the end-of-directory record at the file's tail (no zip64: an add-on is under 4 GB). */
static int find_zip_directory(int fd, unsigned long long file_size, unsigned long long *at, size_t *len,
			      unsigned *count)
{
	static unsigned char tail[ZIP_TAIL_MAX];
	size_t n = file_size < sizeof tail ? (size_t)file_size : sizeof tail;
	if (n < 22 || pread(fd, tail, n, (off_t)(file_size - n)) != (ssize_t)n)
		return -1;
	for (size_t i = n - 22 + 1; i-- > 0;) {
		if (memcmp(tail + i, "PK\5\6", 4))
			continue;
		*count = zip_u16(tail + i + 10);
		*len = (size_t)zip_u32(tail + i + 12);
		*at = zip_u32(tail + i + 16);
		return *len > ZIP_DIR_MAX || *at + *len > file_size ? -1 : 0;
	}
	return -1;
}

/* Where the stored bytes of the member called name are; only an uncompressed, unencrypted member. */
static int find_zip_member(int fd, const char *name, struct zip_member *out)
{
	static unsigned char dir[ZIP_DIR_MAX];
	unsigned char local[30];
	struct stat st;
	unsigned long long at = 0, file_size;
	size_t len = 0, pos = 0, want = strlen(name);
	unsigned count = 0;
	if (fstat(fd, &st))
		return -1;
	file_size = (unsigned long long)st.st_size;
	if (find_zip_directory(fd, file_size, &at, &len, &count) || count > ZIP_MAX_ENTRIES ||
	    pread(fd, dir, len, (off_t)at) != (ssize_t)len)
		return -1;
	for (unsigned i = 0; i < count && pos + 46 <= len && !memcmp(dir + pos, "PK\1\2", 4); i++) {
		const unsigned char *e = dir + pos;
		size_t name_len = zip_u16(e + 28);
		int is_it = pos + 46 + name_len <= len && name_len == want && !memcmp(e + 46, name, want);
		pos += 46 + name_len + zip_u16(e + 30) + zip_u16(e + 32);
		if (!is_it)
			continue;
		unsigned long long header = zip_u32(e + 42);
		if ((zip_u16(e + 8) & 1) || zip_u16(e + 10) != 0 || zip_u32(e + 20) != zip_u32(e + 24) ||
		    pread(fd, local, sizeof local, (off_t)header) != (ssize_t)sizeof local || memcmp(local, "PK\3\4", 4))
			return -1;
		out->offset = header + sizeof local + zip_u16(local + 26) + zip_u16(local + 28);
		out->size = zip_u32(e + 24);
		return out->size && out->offset + out->size <= file_size ? 0 : -1;
	}
	return -1;
}

static void read_addon_build(int fd, const struct zip_member *json, char *out, size_t len)
{
	static char text[ADDON_JSON_MAX + 1];
	ssize_t got = json->size <= ADDON_JSON_MAX ? pread(fd, text, (size_t)json->size, (off_t)json->offset) : -1;
	text[got > 0 ? got : 0] = 0;
	find_json_build(text, out, len);
}

static void add_stick_addon(const char *path, struct plan *p)
{
	struct zip_member image, json;
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	int is_addon = fd >= 0 && !find_zip_member(fd, "addon.img", &image) && !find_zip_member(fd, "addon.json", &json);
	if (is_addon) {
		int i = p->addon_count++;
		snprintf(p->addons[i], PATH_MAX, "%s", path);
		p->slices[i] = (struct slice){ .offset = image.offset, .size = image.size };
		read_addon_build(fd, &json, p->slices[i].build, sizeof p->slices[i].build);
		say("add-on %s from the stick (build %s)", path, p->slices[i].build[0] ? p->slices[i].build : "any");
	}
	if (!is_addon)
		say("%s left out: not an add-on zip", path);
	if (fd >= 0)
		close(fd);
}

/* The zips of root/lineage-pc-addons, in name order; 0 when the folder is not there. */
static int add_stick_folder(const char *root, struct plan *p)
{
	char dir[PATH_MAX / 2], names[MAX_ADDONS][NAME_MAX + 1];
	int count = 0;
	snprintf(dir, sizeof dir, "%s/" STICK_ADDONS, root);
	DIR *d = opendir(dir);
	if (!d)
		return 0;
	for (struct dirent *e; (e = readdir(d)) && count < MAX_ADDONS;) {
		size_t len = strlen(e->d_name);
		if (len > 4 && !strcasecmp(e->d_name + len - 4, ".zip"))
			snprintf(names[count++], NAME_MAX + 1, "%s", e->d_name);
	}
	closedir(d);
	qsort(names, (size_t)count, sizeof *names, by_name);
	for (int i = 0; i < count && p->addon_count < MAX_ADDONS; i++) {
		char path[PATH_MAX];
		snprintf(path, sizeof path, "%s/%s", dir, names[i]);
		add_stick_addon(path, p);
	}
	return 1;
}

/* A stick that is the ISO itself holds no such folder: the first FAT32 or exFAT stick next to it that has one. Looked
 * into read-only; the one kept is made read-write like the boot logs' second stick (mount_log_stick), so both can
 * share it (the kernel refuses a second mount of a partition in another mode). */
static void add_second_stick_addons(struct plan *p)
{
	static const char *const FAT[] = { "vfat", "exfat" };
	char source_disk[64] = "", dev[PATH_MAX];
	int found = 0;
	find_source_disk(source_disk, sizeof source_disk);
	mkdir(ADDON_STICK_MOUNT, 0755);
	DIR *dir = opendir("/sys/class/block");
	for (struct dirent *e; dir && !found && (e = readdir(dir));) {
		if (e->d_name[0] == '.' || !is_log_stick_candidate(e->d_name, source_disk))
			continue;
		snprintf(dev, sizeof dev, "/dev/%s", e->d_name);
		for (size_t i = 0; i < sizeof FAT / sizeof *FAT && !found; i++) {
			if (mount(dev, ADDON_STICK_MOUNT, FAT[i], MS_RDONLY | MS_NOATIME, NULL))
				continue;
			found = add_stick_folder(ADDON_STICK_MOUNT, p);
			if (!found)
				umount(ADDON_STICK_MOUNT);
			if (found && mount(NULL, ADDON_STICK_MOUNT, NULL, MS_REMOUNT | MS_NOATIME, NULL))
				say("the add-on stick stays read-only: %s", strerror(errno));
		}
		if (found)
			say("add-ons from the second stick %s", dev);
	}
	if (dir)
		closedir(dir);
}

/* The live ISO's layers: lineage-pc-addons/ next to it, else on a second stick. */
static void find_stick_addons(struct plan *p)
{
	p->addon_count = 0;
	p->patch_count = 0;
	if (!add_stick_folder(SRC_MOUNT, p))
		add_second_stick_addons(p);
}

/* ---- the kernel's log of this boot, from the start ------------------------------------------- */

/* Android writes its logs to /metadata/pc-logs from post-fs-data on (pc-bootlog.sh); a boot that hangs
 * before that, with a black screen, left nothing. pc-init starts this boot's folder (boot-1, the older
 * ones moved down) and leaves a child copying the kernel's log, Android's early init included, to
 * boot-1/kernel.txt, synced every second so a hard reset keeps it. It stops at KMSG_MAX bytes: by then
 * logcat keeps the kernel's log too. boot-1/boot_id tells pc-bootlog.sh this boot's folder exists. */
#define BOOT_LOGS ANDROID_ROOT "/metadata/pc-logs"
#define KMSG_MAX (4 << 20)
#define LOG_FOLDERS 3

static void rotate_boot_logs(void)
{
	char from[PATH_MAX], to[PATH_MAX];
	snprintf(from, sizeof from, BOOT_LOGS "/boot-%d", LOG_FOLDERS);
	remove_tree(from);
	for (int i = LOG_FOLDERS - 1; i >= 1; i--) {
		snprintf(from, sizeof from, BOOT_LOGS "/boot-%d", i);
		snprintf(to, sizeof to, BOOT_LOGS "/boot-%d", i + 1);
		rename(from, to);
	}
	mkdir(BOOT_LOGS, 0700);
	mkdir(BOOT_LOGS "/boot-1", 0700);
}

/* "6,1234,5678901,-;text" becomes "[    5.678901] text". */
static size_t format_kmsg(const char *record, size_t len, char *out, size_t cap)
{
	unsigned long long usec = 0;
	const char *text = memchr(record, ';', len);
	if (!text || sscanf(record, "%*u,%*u,%llu", &usec) != 1)
		return 0;
	text++;
	int n = snprintf(out, cap, "[%5llu.%06llu] %.*s", usec / 1000000, usec % 1000000,
			 (int)(len - (size_t)(text - record)), text);
	return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

/* Every second at first, where a boot that hangs shows itself; afterwards every SLOW_SYNC_SECONDS: on a hard
 * disk each sync is a journal commit and a cache flush that every app's own write waits behind (#229). */
#define FAST_SYNC_SECONDS 60
#define SLOW_SYNC_SECONDS 10

static void copy_kmsg(int kmsg, int out)
{
	char record[8192], line[8400];
	size_t written = 0;
	time_t started = time(NULL);
	time_t synced = started;
	struct pollfd pfd = { .fd = kmsg, .events = POLLIN };
	while (written < KMSG_MAX) {
		if (poll(&pfd, 1, 1000) > 0) {
			ssize_t n = read(kmsg, record, sizeof record);
			if (n < 0 && errno != EPIPE && errno != EINTR)
				break;
			size_t len = n > 0 ? format_kmsg(record, (size_t)n, line, sizeof line) : 0;
			if (len && write(out, line, len) == (ssize_t)len)
				written += len;
		}
		time_t now = time(NULL);
		time_t every = now - started < FAST_SYNC_SECONDS ? 1 : SLOW_SYNC_SECONDS;
		if (now - synced >= every) {
			fdatasync(out);
			synced = now;
		}
	}
	fdatasync(out);
}

static void start_kernel_log(void)
{
	rotate_boot_logs();
	char boot_id[64] = "";
	read_file("/proc/sys/kernel/random/boot_id", boot_id, sizeof boot_id);
	int id = open(BOOT_LOGS "/boot-1/boot_id", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (id >= 0) {
		if (write(id, boot_id, strlen(boot_id)) < 0)
			say("cannot write the boot id: %s", strerror(errno));
		close(id);
	}
	int kmsg = open("/dev/kmsg", O_RDONLY | O_CLOEXEC);
	int out = open(BOOT_LOGS "/boot-1/kernel.txt", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (kmsg < 0 || out < 0) {
		say("no kernel log on disk: %s", strerror(errno));
	} else if (fork() == 0) {
		copy_kmsg(kmsg, out);
		_exit(0);
	}
	if (kmsg >= 0)
		close(kmsg);
	if (out >= 0)
		close(out);
}

/* KernelSU's module from the system being started (kernel/build_kernelsu.sh), loaded on every start unless pc.ksu=0
 * or Settings' KernelSU switch is off. 20261222-0749 had it off by default, while the module of 20261221-1630 killed
 * init on Intel CPUs with IBT (#494, fixed in the module); a switch turned off there stays off. It goes in while
 * pc-init is PID 1, before Android's init:
 * KernelSU then hooks the start of `init selinux_setup` as its own first stage would. A module that does not load (a
 * system from before KernelSU, a kernel it was not built for) only costs the root. */
#define KSU_MODULE ANDROID_ROOT "/system/vendor/lib/modules/kernelsu.ko"
/* Kept by init for Settings' KernelSU switch (persist.sys.pc.ksu, rootdir/pc-ksu.rc): .off while it is off (and .on,
 * unused now, while it is on). /metadata is mounted by now, while /data may be encrypted. */
#define KSU_OFF_MARK ANDROID_ROOT "/metadata/pc-ksu.off"

/* 1 when KernelSU is loaded. */
static int load_kernelsu(const struct options *o)
{
	if (o->ksu == KSU_OFF) {
		say("pc.ksu=0: starting without KernelSU");
		return 0;
	}
	if (o->ksu == KSU_SETTINGS && !access(KSU_OFF_MARK, F_OK)) {
		say("KernelSU is off in Settings: starting without it");
		return 0;
	}
	int fd = open(KSU_MODULE, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		say("no KernelSU module in this system: %s", strerror(errno));
		return 0;
	}
	int loaded = !syscall(SYS_finit_module, fd, "", 0);
	if (loaded)
		say("KernelSU loaded");
	else
		say("KernelSU does not load, starting without it: %s", strerror(errno));
	close(fd);
	return loaded;
}

/* Hard disks on the BFQ scheduler from the start of the boot (pc-drivers.sh only does it 15 s in, after the
 * system and the APEXes were read on the kernel's default one). Flash disks keep theirs. #229 */
static void use_bfq_on_hard_disks(void)
{
	DIR *d = opendir("/sys/block");
	for (struct dirent *e; d && (e = readdir(d));) {
		char path[PATH_MAX], rotational[8];
		if (strncmp(e->d_name, "sd", 2))
			continue;
		snprintf(path, sizeof path, "/sys/block/%s/queue/rotational", e->d_name);
		read_file(path, rotational, sizeof rotational);
		if (rotational[0] != '1')
			continue;
		snprintf(path, sizeof path, "/sys/block/%s/queue/scheduler", e->d_name);
		write_text(path, "bfq");
	}
	if (d)
		closedir(d);
}

static int stage1(void)
{
	mkdir("/proc", 0755);
	mkdir("/sys", 0755);
	mkdir("/dev", 0755);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mkdir("/mnt", 0755);
	mkdir(SRC_MOUNT, 0755);
	mkdir(ISO_MOUNT, 0755);
	mkdir(ANDROID_ROOT, 0755);

	char cmdline[4096];
	read_file("/proc/cmdline", cmdline, sizeof cmdline);
	struct options o;
	parse_cmdline(cmdline, &o);
	say("looking for the install folder %s", o.src);

	struct plan p;
	int tries = 0;
	while (find_install(&o, &p)) {
		if (++tries >= FIND_TRIES)
			halt_with("install folder not found on any disk");
		sleep(1);
	}
	if (strcmp(p.data_kind, "tmpfs"))
		mount(NULL, SRC_MOUNT, NULL, MS_REMOUNT, NULL);
	/* The update may change the system's form (an image now, a folder before). */
	int updated = apply_staged_update(p.root, &o);
	if (updated && make_plan(p.root, &o, &p))
		halt_with("the updated system is missing");
	if (o.live && !o.no_stick_addons)
		find_stick_addons(&p);

	use_bfq_on_hard_disks();
	if (mount_root(&p))
		halt_with("cannot mount the system");
	static char layers[64];
	describe_layers(&p, layers, sizeof layers);
	if (mount_data(&o, &p))
		halt_with("cannot mount the user data");
	drop_stale_decompressed_apexes();
	recover_decompressed_apexes(&o);
	mount_metadata(&o, &p);
	/* /metadata is root's and open to everyone, as Android makes it: aconfigd runs as system and reads its flags from
	 * /metadata/aconfig. Installers up to 20261210-0952 made an encrypted install's metadata/ folder 0700 (pc-installd
	 * runs with init's umask 077), and system_server then died at every boot without its flags (#275). */
	if (chmod(ANDROID_ROOT "/metadata", 0755))
		say("cannot open /metadata to system: %s", strerror(errno));
	keep_live_logs(&p);
	start_kernel_log();
	int ksu = load_kernelsu(&o);
	say("system %s (%s), data %s (%s), metadata %s (%s), %d add-ons; starting Android", p.system, p.system_kind,
	    p.data, p.data_kind, p.metadata, p.metadata_kind, p.addon_count);

	if (is_first_start(updated, cmdline))
		show_first_start(strstr(cmdline, " quiet") != NULL);
	else
		stop_text_console();
	if (chdir(ANDROID_ROOT) || mount(".", "/", NULL, MS_MOVE, NULL) || chroot(".") || chdir("/"))
		halt_with("cannot switch to the Android root");
	for (size_t i = 0; i < sizeof FIRST_STAGE / sizeof *FIRST_STAGE; i++)
		if (FIRST_STAGE[i].run(&FIRST_STAGE[i]))
			say("first stage: %s: %s", FIRST_STAGE[i].target, strerror(errno));
	write_ramdisk_props(layers, ksu);
	gid_t groups[] = { AID_READPROC };
	setgroups(1, groups);
	clearenv();
	setenv("PATH", "/system/bin:/system/xbin:/odm/bin:/vendor/bin:/vendor/xbin", 1);
	char *const argv[] = { INIT_PATH, INIT_STAGE, NULL };
	execv(INIT_PATH, argv);
	halt_with(strerror(errno));
	return 1;
}

/* ---- host test modes ------------------------------------------------------------------- */

static int print_cmdline(const char *cmdline)
{
	struct options o;
	parse_cmdline(cmdline, &o);
	printf("src=%s\nlive=%d\nprevious=%d\nid=%s\niso=%s\n", o.src, o.live, o.previous, o.id, o.iso);
	return 0;
}

static int print_plan(const char *root, const char *cmdline)
{
	struct options o;
	struct plan p;
	parse_cmdline(cmdline, &o);
	if (make_plan(root, &o, &p))
		return 1;
	printf("system=%s\nsystem_kind=%s\ndata=%s\ndata_kind=%s\nmetadata=%s\nmetadata_kind=%s\nlogs=%s\n", p.system,
	       p.system_kind, p.data, p.data_kind, p.metadata, p.metadata_kind, p.logs);
	printf("addons=");
	for (int i = 0; i < p.addon_count; i++)
		printf("%s%s", i ? "," : "", p.addons[i]);
	printf("\n");
	return 0;
}

static int print_isos(const char *root, const char *cmdline)
{
	struct options o;
	struct iso_list l;
	parse_cmdline(cmdline, &o);
	find_isos(root, &o, &l);
	for (size_t i = 0; i < l.count; i++)
		puts(l.path[i]);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "--cmdline"))
		return print_cmdline(argv[2]);
	if (argc == 4 && !strcmp(argv[1], "--plan"))
		return print_plan(argv[2], argv[3]);
	if (argc == 4 && !strcmp(argv[1], "--isos"))
		return print_isos(argv[2], argv[3]);
	if (argc == 2 && !strcmp(argv[1], "--first-stage"))
		return print_first_stage();
	if (argc == 2 && !strcmp(argv[1], "--live-logs"))
		return print_live_logs();
	if (argc == 3 && !strcmp(argv[1], "--lowerdir")) {
		char options[512];
		build_lowerdir(atoi(argv[2]), options, sizeof options);
		printf("%s\n", options);
		return 0;
	}
	if (getpid() != 1) {
		fprintf(stderr, "usage: pc-init --cmdline CMDLINE | --plan ROOT CMDLINE | --isos ROOT CMDLINE (or as PID 1)\n");
		return 2;
	}
	return stage1();
}
