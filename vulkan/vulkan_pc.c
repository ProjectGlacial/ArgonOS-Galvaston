/*
 * vulkan.pc.so: the Vulkan HAL the loader finds through ro.hardware=pc. It asks the render nodes which
 * DRM kernel driver runs the GPU (every app may open /dev/dri/renderD*) and forwards to the matching
 * Mesa driver; with none, open() fails and apps fall back to OpenGL ES. On Intel (i915) the PCI device
 * id, which apps can read, gives the generation: anv from Gen9, hasvk for Gen7/8, nothing before. On
 * NVIDIA (nouveau) the chipset, from a render node ioctl, does: NVK from Turing, nothing before.
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <hardware/hardware.h>
#include <hardware/hwvulkan.h>
#include <log/log.h>
#include <xf86drm.h>

#include "driver_map.h"

#define DRM_I915_GETPARAM 0x06
#define I915_PARAM_CHIPSET_ID 4
#define DRM_NOUVEAU_GETPARAM 0x00
#define NOUVEAU_GETPARAM_CHIPSET_ID 11

#ifdef __LP64__
#define HW_DIR "/vendor/lib64/hw/"
#else
#define HW_DIR "/vendor/lib/hw/"
#endif

static const hwvulkan_module_t *real_module;

static int open_driver(const hw_module_t *module, const char *id, hw_device_t **device)
{
	(void)module;
	if (!real_module)
		return -ENODEV;
	return real_module->common.methods->open(&real_module->common, id, device);
}

static hw_module_methods_t dispatch_methods = { .open = open_driver };

__attribute__((visibility("default"))) hwvulkan_module_t HAL_MODULE_INFO_SYM = {
	.common = {
		.tag = HARDWARE_MODULE_TAG,
		.module_api_version = HWVULKAN_MODULE_API_VERSION_0_1,
		.hal_api_version = HARDWARE_HAL_API_VERSION,
		.id = HWVULKAN_HARDWARE_MODULE_ID,
		.name = "PC Vulkan dispatcher",
		.author = "LineageOS for PCs",
		.methods = &dispatch_methods,
	},
};

/* PCI device id from sysfs through libdrm, else from the i915 GETPARAM ioctl; 0 when unknown. */
static uint16_t read_pci_device_id(int fd)
{
	drmDevicePtr device;
	if (drmGetDevice2(fd, 0, &device) == 0) {
		uint16_t id = device->bustype == DRM_BUS_PCI ? device->deviceinfo.pci->device_id : 0;
		drmFreeDevice(&device);
		if (id)
			return id;
	}
	int chipset_id = 0;
	struct { int param; int *value; } getparam = { I915_PARAM_CHIPSET_ID, &chipset_id };
	if (drmCommandWriteRead(fd, DRM_I915_GETPARAM, &getparam, sizeof getparam))
		return 0;
	return (uint16_t)chipset_id;
}

/* nouveau's chipset (0x172 on a GA102), which gives the GPU generation; 0 when unknown. */
static uint16_t read_nouveau_chipset(int fd)
{
	struct { uint64_t param; uint64_t value; } getparam = { NOUVEAU_GETPARAM_CHIPSET_ID, 0 };
	if (drmCommandWriteRead(fd, DRM_NOUVEAU_GETPARAM, &getparam, sizeof getparam))
		return 0;
	return (uint16_t)getparam.value;
}

/* The id vulkan_driver_for() takes: the chipset on nouveau, else the PCI device id. */
static uint16_t read_gpu_id(int fd, const char *kernel_driver)
{
	if (!strcmp(kernel_driver, "nouveau"))
		return read_nouveau_chipset(fd);
	return read_pci_device_id(fd);
}

static const char *const panel_status_patterns[] = {
	"/sys/class/drm/card*-eDP-*/status",
	"/sys/class/drm/card*-LVDS-*/status",
	"/sys/class/drm/card*-DSI-*/status",
};

static int is_connected(const char *status_path)
{
	char text[16] = "";
	FILE *file = fopen(status_path, "r");
	if (!file)
		return 0;
	if (!fgets(text, sizeof text, file))
		text[0] = '\0';
	fclose(file);
	return strncmp(text, "connected", 9) == 0;
}

/* The PCI device behind a sysfs DRM entry (card or connector directory, render node); 0 when unreadable. */
static int read_pci_path(const char *entry, char *out)
{
	char link[PATH_MAX];
	snprintf(link, sizeof link, "%s/device", entry);
	return realpath(link, out) != NULL;
}

/* 1 when the GPU behind render node `minor` drives a connected panel of the laptop itself. */
static int drives_panel(int minor)
{
	char gpu[PATH_MAX], node[64];
	snprintf(node, sizeof node, "/sys/class/drm/renderD%d", minor);
	if (!read_pci_path(node, gpu))
		return 0;
	for (size_t i = 0; i < sizeof panel_status_patterns / sizeof *panel_status_patterns; i++) {
		glob_t found;
		if (glob(panel_status_patterns[i], 0, NULL, &found))
			continue;
		for (size_t n = 0; n < found.gl_pathc; n++) {
			/* A connector's device link is its card (.../0000:00:02.0/drm/card1); the card's device
			 * link is the PCI device the render node points at. Comparing the card itself never
			 * matched, so Vulkan fell back to the last node, the AMD GPU of an Intel + AMD laptop,
			 * and drew into Intel-tiled buffers as stripes (#233). */
			char card[PATH_MAX], owner[PATH_MAX];
			snprintf(card, sizeof card, "%s", found.gl_pathv[n]);
			strcpy(strrchr(card, '/'), "/device");
			if (is_connected(found.gl_pathv[n]) && read_pci_path(card, owner) && !strcmp(owner, gpu)) {
				globfree(&found);
				return 1;
			}
		}
		globfree(&found);
	}
	return 0;
}

/* The render node gralloc allocates on (minigbm's gbm_mesa driver, same rule): the GPU that drives the
 * laptop's panel, else the last render node. */
static int first_minor_to_try(void)
{
	for (int minor = 135; minor >= 128; minor--)
		if (drives_panel(minor))
			return minor;
	return 135;
}

/*
 * Starts at the GPU that drives the laptop's own panel (-1 when none does: the last render node)
 * and walks the render nodes down from there. gralloc follows the same rule, so Vulkan draws
 * where the buffers are. On a hybrid laptop with Intel on the panel and an AMD card beside it the
 * last node is the AMD one, whose tiled buffers the Intel display engine shows as bands (#192).
 *
 * Walks the render nodes from the last one down: gralloc (minigbm's gbm_mesa driver) allocates every
 * buffer on the last render node, and the Vulkan GPU has to be the one that owns those buffers. With
 * two GPUs (a MacBook Pro with an Intel iGPU on renderD129 and an AMD card on renderD130) the first
 * node made Chrome draw on the Intel GPU into buffers the AMD GPU allocated, and the window came out
 * as garbage (#168).
 */
static const char *find_driver(void)
{
	for (int minor = first_minor_to_try(); minor >= 128; minor--) {
		char node[32];
		snprintf(node, sizeof node, "/dev/dri/renderD%d", minor);
		int fd = open(node, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		drmVersionPtr version = drmGetVersion(fd);
		const char *lib = version ? vulkan_driver_for(version->name, read_gpu_id(fd, version->name)) : NULL;
		drmFreeVersion(version);
		close(fd);
		if (lib) {
			ALOGI("Vulkan on %s (%s)", node, lib);
			return lib;
		}
	}
	return NULL;
}

__attribute__((constructor)) static void load_driver(void)
{
	const char *lib = find_driver();
	if (!lib) {
		ALOGW("no GPU with a Vulkan driver");
		return;
	}
	char path[64];
	snprintf(path, sizeof path, HW_DIR "%s", lib);
	void *handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	real_module = handle ? dlsym(handle, HAL_MODULE_INFO_SYM_AS_STR) : NULL;
	if (!real_module)
		ALOGE("cannot load %s: %s", path, dlerror());
}
