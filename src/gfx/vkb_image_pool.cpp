#define VK_NO_PROTOTYPES
#include "vkb_image_pool.h"

#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#define VMA_IMPLEMENTATION
#include <vma/vk_mem_alloc.h>

// The backend initializes the allocator once for the lifetime of its Vulkan device.
static VmaAllocator image_pool;

VkResult vkb_image_pool_init(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                             PFN_vkGetInstanceProcAddr get_instance, PFN_vkGetDeviceProcAddr get_device,
                             PFN_vkAllocateMemory allocate, PFN_vkFreeMemory release, int has_memory_budget) {
    VmaVulkanFunctions functions = {};
    functions.vkGetInstanceProcAddr = get_instance;
    functions.vkGetDeviceProcAddr = get_device;
    functions.vkAllocateMemory = allocate;
    functions.vkFreeMemory = release;
    VmaAllocatorCreateInfo info = {};
    if (has_memory_budget) info.flags = VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
    info.instance = instance;
    info.physicalDevice = physical;
    info.device = device;
    info.vulkanApiVersion = VK_API_VERSION_1_3;
    info.preferredLargeHeapBlockSize = 64 * 1024 * 1024;
    info.pVulkanFunctions = &functions;
    VkResult result = vmaCreateAllocator(&info, &image_pool);
    if (result != VK_SUCCESS) image_pool = nullptr;
    return result;
}

int vkb_image_pool_ready(void) { return image_pool != nullptr; }

VkResult vkb_image_pool_create(const VkImageCreateInfo *info, VkImage *image, void **allocation) {
    VmaAllocationCreateInfo request = {};
    request.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    VmaAllocation result = nullptr;
    VkResult status = vmaCreateImage(image_pool, info, &request, image, &result, nullptr);
    if (status == VK_SUCCESS) *allocation = result;
    return status;
}

void vkb_image_pool_release(void *allocation) {
    vmaFreeMemory(image_pool, static_cast<VmaAllocation>(allocation));
}
