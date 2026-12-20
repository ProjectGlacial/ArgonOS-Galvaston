/*
 * The GPU Vulkan runs on, found the same way by vulkan.pc.so (vulkan_pc.c), which loads its Mesa driver, and by
 * pc-vulkan-probe (pc_vulkan_probe.c), which tells pc-drivers.sh at boot whether to keep the Vulkan features: both
 * include this file, so the features and the HAL always agree. It only asks the render nodes (every app may open
 * /dev/dri/renderD*) and sysfs; it never loads a Vulkan driver. Loading one at post-fs hung: anv asks gralloc for
 * the allocator service, which starts later, and the probe waited until its timeout killed it (#378).
 *
 * On Intel (i915) the PCI device id gives the generation: anv from Gen9, hasvk for Gen7/8, nothing before. On
 * NVIDIA (nouveau) the chipset, from a render node ioctl, does: NVK from Turing, nothing before. On virtio-gpu the
 * host has to offer Venus (driver_map.h).
 */
#pragma once
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <xf86drm.h>

#include "driver_map.h"

#define DRM_I915_GETPARAM 0x06
#define I915_PARAM_CHIPSET_ID 4
#define DRM_NOUVEAU_GETPARAM 0x00
#define NOUVEAU_GETPARAM_CHIPSET_ID 11
#define DRM_VIRTGPU_GETPARAM 0x03
#define VIRTGPU_PARAM_3D_FEATURES 1
#define VIRTGPU_PARAM_CAPSET_QUERY_FIX 2
#define VIRTGPU_PARAM_RESOURCE_BLOB 3
#define VIRTGPU_PARAM_HOST_VISIBLE 4
#define VIRTGPU_PARAM_CONTEXT_INIT 6
#define VIRTGPU_PARAM_SUPPORTED_CAPSET_IDS 7
/* Mesa's own number for it (vn_renderer_virtgpu.c), from ChromeOS kernels. */
#define VIRTGPU_PARAM_GUEST_VRAM 9
#define VIRTGPU_CAPSET_VENUS 4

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

/* A virtio-gpu parameter; 0 when the kernel does not know it. The kernel writes an int. */
static int read_virtgpu_param(int fd, uint64_t param)
{
	int value = 0;
	struct { uint64_t param; uint64_t value; } getparam = { param, (uintptr_t)&value };
	if (drmCommandWriteRead(fd, DRM_VIRTGPU_GETPARAM, &getparam, sizeof getparam))
		return 0;
	return value;
}

/*
 * 1 when Venus can start on this virtio-gpu: the host offers the Venus capset and the kernel has what Mesa's
 * Venus requires (vn_renderer_virtgpu.c, virtgpu_init_params). A VM with virgl only (QEMU without venus=on)
 * has no Vulkan.
 */
static uint16_t read_virtio_venus(int fd)
{
	static const uint64_t required[] = {
		VIRTGPU_PARAM_3D_FEATURES,
		VIRTGPU_PARAM_CAPSET_QUERY_FIX,
		VIRTGPU_PARAM_RESOURCE_BLOB,
		VIRTGPU_PARAM_CONTEXT_INIT,
	};
	for (size_t i = 0; i < sizeof required / sizeof *required; i++)
		if (!read_virtgpu_param(fd, required[i]))
			return 0;
	if (!read_virtgpu_param(fd, VIRTGPU_PARAM_HOST_VISIBLE) && !read_virtgpu_param(fd, VIRTGPU_PARAM_GUEST_VRAM))
		return 0;
	return (read_virtgpu_param(fd, VIRTGPU_PARAM_SUPPORTED_CAPSET_IDS) >> VIRTGPU_CAPSET_VENUS) & 1;
}

/* The id vulkan_driver_for() takes: the chipset on nouveau, Venus or not on virtio-gpu, else the PCI device id. */
static uint16_t read_gpu_id(int fd, const char *kernel_driver)
{
	if (!strcmp(kernel_driver, "nouveau"))
		return read_nouveau_chipset(fd);
	if (!strcmp(kernel_driver, "virtio_gpu"))
		return read_virtio_venus(fd);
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

/* 1 when a connector status matching `pattern` is connected and its card is the PCI device `gpu`. */
static int has_connected_status(const char *pattern, const char *gpu)
{
	glob_t found;
	if (glob(pattern, 0, NULL, &found))
		return 0;
	int connected = 0;
	for (size_t n = 0; n < found.gl_pathc && !connected; n++) {
		/* A writeback connector (amdgpu) is no screen. */
		if (strstr(found.gl_pathv[n], "-Writeback-"))
			continue;
		/* A connector's device link is its card (.../0000:00:02.0/drm/card1); the card's device
		 * link is the PCI device the render node points at. Comparing the card itself never
		 * matched, so Vulkan fell back to the last node, the AMD GPU of an Intel + AMD laptop,
		 * and drew into Intel-tiled buffers as stripes (#233). */
		char card[PATH_MAX], owner[PATH_MAX];
		snprintf(card, sizeof card, "%s", found.gl_pathv[n]);
		strcpy(strrchr(card, '/'), "/device");
		connected = is_connected(found.gl_pathv[n]) && read_pci_path(card, owner) && !strcmp(owner, gpu);
	}
	globfree(&found);
	return connected;
}

/* 1 when the GPU behind render node `minor` has a connected connector matching one of `patterns`. */
static int drives_connector(int minor, const char *const *patterns, size_t count)
{
	char gpu[PATH_MAX], node[64];
	snprintf(node, sizeof node, "/sys/class/drm/renderD%d", minor);
	if (!read_pci_path(node, gpu))
		return 0;
	for (size_t i = 0; i < count; i++)
		if (has_connected_status(patterns[i], gpu))
			return 1;
	return 0;
}

/* 1 when the GPU behind render node `minor` drives a connected panel of the laptop itself. */
static int drives_panel(int minor)
{
	return drives_connector(minor, panel_status_patterns, sizeof panel_status_patterns / sizeof *panel_status_patterns);
}

/* 1 when the GPU behind render node `minor` drives a connected screen of any kind: a desktop's monitor. */
static int drives_screen(int minor)
{
	static const char *const any_status[] = { "/sys/class/drm/card*-*/status" };
	return drives_connector(minor, any_status, 1);
}

/* The minor of the render node pc-gpu-power.sh published at boot (vendor.pc.gpu.render_node), 0 when unset. */
static int read_published_minor(void)
{
	char node[PROP_VALUE_MAX] = "";
	int minor = 0;
	if (__system_property_get("vendor.pc.gpu.render_node", node) <= 0)
		return 0;
	if (sscanf(node, "/dev/dri/renderD%d", &minor) != 1 || minor < 128 || minor > 135)
		return 0;
	return minor;
}

/* The last render node whose GPU `drives`, 0 when none does. */
static int last_minor_that(int (*drives)(int))
{
	for (int minor = 135; minor >= 128; minor--)
		if (drives(minor))
			return minor;
	return 0;
}

/*
 * The render node gralloc allocates on (minigbm's gbm_mesa driver, same rule): the GPU that drives the laptop's
 * panel; else the node pc-gpu-power.sh published at boot, which Mesa's Vulkan lists alone; else the last GPU with a
 * connected screen, as a desktop with its monitor on the Intel iGPU and nouveau registered last showed nothing on
 * NVIDIA's node (#290); else the last render node. pc-vulkan-probe runs before the property is set and finds the
 * same node by the screen.
 */
static int first_minor_to_try(void)
{
	int minor = last_minor_that(drives_panel);
	if (!minor)
		minor = read_published_minor();
	if (!minor)
		minor = last_minor_that(drives_screen);
	return minor ? minor : 135;
}

struct vulkan_gpu {
	char node[32];        /* /dev/dri/renderD128 */
	char kernel[32];      /* i915 */
	const char *driver;   /* vulkan.intel.so, in /vendor/lib64/hw */
};

/*
 * Starts at the GPU that drives the laptop's own panel or, without one, a screen (first_minor_to_try; the last
 * render node when none does) and walks the render nodes down from there. gralloc follows the same rule, so
 * Vulkan draws where the buffers are. On a hybrid laptop with Intel on the panel and an AMD card beside it the
 * last node is the AMD one, whose tiled buffers the Intel display engine shows as bands (#192).
 *
 * Walks the render nodes from the last one down: gralloc (minigbm's gbm_mesa driver) allocates every
 * buffer on the last render node, and the Vulkan GPU has to be the one that owns those buffers. With
 * two GPUs (a MacBook Pro with an Intel iGPU on renderD129 and an AMD card on renderD130) the first
 * node made Chrome draw on the Intel GPU into buffers the AMD GPU allocated, and the window came out
 * as garbage (#168).
 *
 * 1 with *gpu filled in, 0 when no GPU has a Vulkan driver.
 */
static int find_vulkan_gpu(struct vulkan_gpu *gpu)
{
	for (int minor = first_minor_to_try(); minor >= 128; minor--) {
		snprintf(gpu->node, sizeof gpu->node, "/dev/dri/renderD%d", minor);
		int fd = open(gpu->node, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		drmVersionPtr version = drmGetVersion(fd);
		gpu->driver = version ? vulkan_driver_for(version->name, read_gpu_id(fd, version->name)) : NULL;
		snprintf(gpu->kernel, sizeof gpu->kernel, "%s", version ? version->name : "");
		drmFreeVersion(version);
		close(fd);
		if (gpu->driver) {
			return 1;
		}
	}
	return 0;
}
