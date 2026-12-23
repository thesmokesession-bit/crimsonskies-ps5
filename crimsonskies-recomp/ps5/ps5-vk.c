/* ps5-vk.c - fills the ps5vk_* pointers ps5-vk.h turns renderer-vk's vk* calls into.
 *
 * Global commands come from vk_icdGetInstanceProcAddr(NULL, ...) at start-up, the rest
 * from the instance once it exists, and then each device-level one is replaced by
 * vkGetDeviceProcAddr's direct pointer once the device exists (JSRF's LOAD_I/LOAD_D
 * order). Unresolved names are logged by name: a NULL pointer called later would
 * otherwise jump to 0 with nothing in the log. */
#include "ps5-vk.h"
#include <stdio.h>
#include <string.h>

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name);

#define PS5VK_DEF(n) PFN_vk##n ps5vk_##n;
PS5VK_FNS(PS5VK_DEF)
#undef PS5VK_DEF

static PFN_vkCreateInstance real_create_instance;
static PFN_vkCreateDevice real_create_device;
static PFN_vkGetDeviceProcAddr get_device_proc;

/* inst == NULL: global commands; dev != NULL: device-level replacements only. */
static void load(VkInstance inst, VkDevice dev)
{
	int missing = 0;
#define PS5VK_LOAD(n) { \
		PFN_vkVoidFunction f = dev ? get_device_proc(dev, "vk" #n) \
		                           : vk_icdGetInstanceProcAddr(inst, "vk" #n); \
		if (f) ps5vk_##n = (PFN_vk##n)f; \
		else if (inst && !ps5vk_##n) { fprintf(stderr, "[VK] ps5: no vk" #n "\n"); missing++; } }
	PS5VK_FNS(PS5VK_LOAD)
#undef PS5VK_LOAD
	if (inst || dev)
		fprintf(stderr, "[VK] ps5: entry points from the %s, %d missing\n", dev ? "device" : "instance", missing);
}

static VKAPI_ATTR VkResult VKAPI_CALL create_device(VkPhysicalDevice phys, const VkDeviceCreateInfo *ci,
                                                   const VkAllocationCallbacks *a, VkDevice *out)
{
	if (!real_create_device) return VK_ERROR_INITIALIZATION_FAILED;
	VkResult r = real_create_device(phys, ci, a, out);
	/* ponytail: one device per process (renderer-vk makes one); a second device
	   would need its own table. */
	if (r == VK_SUCCESS && get_device_proc) {
		load(VK_NULL_HANDLE, *out);
		ps5vk_CreateDevice = create_device;
	}
	return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL create_instance(const VkInstanceCreateInfo *ci,
                                                     const VkAllocationCallbacks *a, VkInstance *out)
{
	if (!real_create_instance) {
		fprintf(stderr, "[VK] ps5: RADV gave no vkCreateInstance\n");
		return VK_ERROR_INITIALIZATION_FAILED;
	}
	VkResult r = real_create_instance(ci, a, out);
	if (r != VK_SUCCESS) return r;
	load(*out, VK_NULL_HANDLE);
	get_device_proc = (PFN_vkGetDeviceProcAddr)vk_icdGetInstanceProcAddr(*out, "vkGetDeviceProcAddr");
	real_create_device = ps5vk_CreateDevice;
	ps5vk_CreateDevice = create_device;
	ps5vk_CreateInstance = create_instance;
	return r;
}

__attribute__((constructor))
static void ps5_vk_boot(void)
{
	load(VK_NULL_HANDLE, VK_NULL_HANDLE);
	real_create_instance = ps5vk_CreateInstance;
	ps5vk_CreateInstance = create_instance;
}
