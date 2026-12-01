#pragma once
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

VkResult vkb_image_pool_init(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                             PFN_vkGetInstanceProcAddr get_instance, PFN_vkGetDeviceProcAddr get_device,
                             PFN_vkAllocateMemory allocate, PFN_vkFreeMemory release, int has_memory_budget);
int vkb_image_pool_ready(void);
VkResult vkb_image_pool_create(const VkImageCreateInfo *info, VkImage *image, void **allocation);
void vkb_image_pool_release(void *allocation);

#ifdef __cplusplus
}
#endif
