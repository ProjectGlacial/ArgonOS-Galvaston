/*
 * DRM kernel driver of the render node -> Mesa Vulkan driver (in /vendor/lib64/hw).
 * For i915 the Intel generation picks the driver: anv (Gen9+), hasvk (Gen7 to Gen8) or none (Gen6 and
 * older, no Mesa Vulkan driver exists). The id lists come from Mesa's include/pci_ids (crocus, iris,
 * i830 and i915 headers); an id in neither list is newer than Gen8 and goes to anv.
 * For nouveau the GPU's chipset picks it: NVK from Turing on, none before.
 * For virtio_gpu the host picks it: Venus when the host offers it, none with virgl only.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Ivy Bridge, Haswell, Bay Trail, Broadwell and Cherry Trail: hasvk. */
static const uint16_t INTEL_GEN7_GEN8_IDS[] = {
	0x0152, 0x0155, 0x0156, 0x0157, 0x015a, 0x0162, 0x0166, 0x016a,
	0x0402, 0x0406, 0x040a, 0x040b, 0x040e, 0x0412, 0x0416, 0x041a,
	0x041b, 0x041e, 0x0422, 0x0426, 0x042a, 0x042b, 0x042e, 0x0a02,
	0x0a06, 0x0a0a, 0x0a0b, 0x0a0e, 0x0a12, 0x0a16, 0x0a1a, 0x0a1b,
	0x0a1e, 0x0a22, 0x0a26, 0x0a2a, 0x0a2b, 0x0a2e, 0x0c02, 0x0c06,
	0x0c0a, 0x0c0b, 0x0c0e, 0x0c12, 0x0c16, 0x0c1a, 0x0c1b, 0x0c1e,
	0x0c22, 0x0c26, 0x0c2a, 0x0c2b, 0x0c2e, 0x0d02, 0x0d06, 0x0d0a,
	0x0d0b, 0x0d0e, 0x0d12, 0x0d16, 0x0d1a, 0x0d1b, 0x0d1e, 0x0d22,
	0x0d26, 0x0d2a, 0x0d2b, 0x0d2e, 0x0f31, 0x0f32, 0x0f33, 0x1602,
	0x1606, 0x160a, 0x160b, 0x160d, 0x160e, 0x1612, 0x1616, 0x161a,
	0x161b, 0x161d, 0x161e, 0x1622, 0x1626, 0x162a, 0x162b, 0x162d,
	0x162e, 0x22b0, 0x22b1, 0x22b2, 0x22b3,
};

/* Sandy Bridge and older (Gen2 to Gen6): no Vulkan driver. */
static const uint16_t INTEL_GEN6_AND_OLDER_IDS[] = {
	0x0042, 0x0046, 0x0102, 0x0106, 0x010a, 0x0112, 0x0116, 0x0122,
	0x0126, 0x2562, 0x2572, 0x2582, 0x258a, 0x2592, 0x2772, 0x27a2,
	0x27ae, 0x2972, 0x2982, 0x2992, 0x29a2, 0x29b2, 0x29c2, 0x29d2,
	0x2a02, 0x2a12, 0x2a42, 0x2e02, 0x2e12, 0x2e22, 0x2e32, 0x2e42,
	0x2e92, 0x3577, 0x3582, 0xa001, 0xa011,
};

static inline int pci_id_listed(const uint16_t *ids, size_t count, uint16_t device_id)
{
	for (size_t i = 0; i < count; i++)
		if (ids[i] == device_id)
			return 1;
	return 0;
}

#define PCI_ID_LISTED(ids, device_id) pci_id_listed(ids, sizeof ids / sizeof *ids, device_id)

/* device_id 0 means unknown: treated as a recent GPU. */
static inline const char *intel_vulkan_driver_for(uint16_t device_id)
{
	if (PCI_ID_LISTED(INTEL_GEN6_AND_OLDER_IDS, device_id))
		return NULL;
	if (PCI_ID_LISTED(INTEL_GEN7_GEN8_IDS, device_id))
		return "vulkan.intel_hasvk.so";
	return "vulkan.intel.so";
}

/*
 * NVK runs Turing (chipset 0x160: RTX 20, GTX 16) and newer, the GPUs that run NVIDIA's GSP firmware;
 * Mesa's loader draws the same line for Zink. Older GeForce cards (Tesla to Volta) keep nouveau's
 * OpenGL without Vulkan.
 * Chipset 0 means unknown: no Vulkan.
 */
#define NOUVEAU_CHIPSET_TURING 0x160

static inline const char *nouveau_vulkan_driver_for(uint16_t chipset)
{
	return chipset >= NOUVEAU_CHIPSET_TURING ? "vulkan.nouveau.so" : NULL;
}

/* Venus needs the host's Vulkan: has_venus is 1 when the host offers its capset (vulkan_gpu.h). Without it
 * vulkan.virtio.so loads and finds no GPU, and apps saw Vulkan features with no device behind them. */
static inline const char *virtio_vulkan_driver_for(uint16_t has_venus)
{
	return has_venus ? "vulkan.virtio.so" : NULL;
}

/* Kernel drivers whose Vulkan driver depends on the GPU: the id is the PCI device id on i915, the
 * chipset on nouveau, Venus or not on virtio_gpu (vulkan_gpu.h reads the one each needs). */
static const struct {
	const char *kernel;
	const char *(*vulkan_for)(uint16_t gpu_id);
} VULKAN_DRIVERS_BY_GPU[] = {
	{ "i915", intel_vulkan_driver_for },
	{ "nouveau", nouveau_vulkan_driver_for },
	{ "virtio_gpu", virtio_vulkan_driver_for },
};

static const struct {
	const char *kernel;
	const char *vulkan;
} VULKAN_DRIVERS[] = {
	{ "amdgpu", "vulkan.radeon.so" },
	{ "xe", "vulkan.intel.so" },
};

static inline const char *vulkan_driver_for(const char *kernel_driver, uint16_t gpu_id)
{
	for (size_t i = 0; i < sizeof VULKAN_DRIVERS_BY_GPU / sizeof *VULKAN_DRIVERS_BY_GPU; i++)
		if (!strcmp(kernel_driver, VULKAN_DRIVERS_BY_GPU[i].kernel))
			return VULKAN_DRIVERS_BY_GPU[i].vulkan_for(gpu_id);
	for (size_t i = 0; i < sizeof VULKAN_DRIVERS / sizeof *VULKAN_DRIVERS; i++)
		if (!strcmp(kernel_driver, VULKAN_DRIVERS[i].kernel))
			return VULKAN_DRIVERS[i].vulkan;
	return NULL;
}
