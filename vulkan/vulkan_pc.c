/*
 * vulkan.pc.so: the Vulkan HAL the loader finds through ro.hardware=pc. It asks the render nodes which
 * DRM kernel driver runs the GPU (vulkan_gpu.h, the same lookup pc-vulkan-probe makes at boot) and
 * forwards to the matching Mesa driver; with none, open() fails and apps fall back to OpenGL ES.
 */
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>

#include <hardware/hardware.h>
#include <hardware/hwvulkan.h>
#include <log/log.h>

#include "vulkan_gpu.h"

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

__attribute__((constructor)) static void load_driver(void)
{
	struct vulkan_gpu gpu;
	if (!find_vulkan_gpu(&gpu)) {
		ALOGW("no GPU with a Vulkan driver");
		return;
	}
	ALOGI("Vulkan on %s (%s)", gpu.node, gpu.driver);
	char path[64];
	snprintf(path, sizeof path, HW_DIR "%s", gpu.driver);
	void *handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	real_module = handle ? dlsym(handle, HAL_MODULE_INFO_SYM_AS_STR) : NULL;
	if (!real_module)
		ALOGE("cannot load %s: %s", path, dlerror());
}
