/*
 * pc-vulkan-probe: exits 0 when a GPU has a Mesa Vulkan driver, 1 when none has. pc-drivers.sh runs it at
 * boot, keeps the Vulkan features when one has and takes them away when none has. It finds the GPU exactly as
 * vulkan.pc.so does (vulkan_gpu.h) and prints it: node, kernel driver and Vulkan driver, as in
 * "/dev/dri/renderD128 i915 vulkan.intel_hasvk.so".
 *
 * It used to create a Vulkan instance. At post-fs that hung on anv, NVK and Venus: the driver asks gralloc for
 * the allocator service, which is not running yet, the probe waited until its timeout, and every such PC lost
 * its Vulkan features (#378).
 */
#include <stdio.h>

#include "vulkan_gpu.h"

int main(void)
{
	struct vulkan_gpu gpu;
	if (!find_vulkan_gpu(&gpu)) {
		puts("no GPU with a Vulkan driver");
		return 1;
	}
	printf("%s %s %s\n", gpu.node, gpu.kernel, gpu.driver);
	return 0;
}
