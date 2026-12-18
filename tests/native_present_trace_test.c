// Exercise the real present path with a fake queue. No display, driver or game input.
#include <assert.h>
#include <unistd.h>
#include "vk/present.c"

VkFunctions vk;
VkContext vkc;
static int locked, submits, calls, waits;
static VkResult acquire_result, submit_result, present_result, completion;

static int write_step, fail_wall;
int __real_clock_gettime(clockid_t, struct timespec *);
int __wrap_clock_gettime(clockid_t id, struct timespec *ts) {
    if (id == CLOCK_REALTIME && fail_wall) {
        fail_wall = 0;
        errno = EIO;
        return -1;
    }
    return __real_clock_gettime(id, ts);
}
ssize_t __real_write(int, const void *, size_t);
ssize_t __wrap_write(int fd, const void *data, size_t n) {
    assert(!locked && fd != STDERR_FILENO);
    switch (write_step) {
    case 1: write_step = 2; errno = EINTR; return -1;
    case 2: write_step = 0; return __real_write(fd, data, 2);
    case 3: write_step = 4; return __real_write(fd, data, 2);
    case 4: write_step = 0; errno = EIO; return -1;
    default: return __real_write(fd, data, n);
    }
}
void vk_queue_lock(void) { assert(!locked); locked = 1; }
void vk_queue_unlock(void) { assert(locked); locked = 0; }
int vk_check(VkResult r, const char *name) { (void)name; return r == VK_SUCCESS; }
void nd_control_device_reset(void) {}
void nd_control_draw(VkCommandBuffer c, VkImageView v, VkFormat f, uint32_t w, uint32_t h) {}
void nd_fsr_shutdown(void) {}
int nd_fsr_record(VkCommandBuffer c, VkImage i, VkImageView v, uint32_t w, uint32_t h,
                  const int crop[4], VkImage dst, int x, int y, uint32_t dw, uint32_t dh) { return 1; }

static VkResult surface_caps(VkPhysicalDevice d, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR *caps) {
    *caps = (VkSurfaceCapabilitiesKHR){.currentExtent = {0, 0}};
    return VK_SUCCESS;
}
static VkResult lost_surface(VkPhysicalDevice d, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR *caps) {
    return VK_ERROR_SURFACE_LOST_KHR;
}
static VkResult wait_fences(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t ns) {
    return ++waits == 2 ? completion : VK_SUCCESS;
}
static VkResult acquire(VkDevice d, VkSwapchainKHR chain, uint64_t ns, VkSemaphore sem, VkFence f, uint32_t *idx) {
    *idx = 0;
    return acquire_result;
}
static VkResult reset_fences(VkDevice d, uint32_t n, const VkFence *f) { return VK_SUCCESS; }
static VkResult reset_command(VkCommandBuffer c, VkCommandBufferResetFlags flags) { return VK_SUCCESS; }
static VkResult begin(VkCommandBuffer c, const VkCommandBufferBeginInfo *i) { return VK_SUCCESS; }
static VkResult end(VkCommandBuffer c) { return VK_SUCCESS; }
static void barriers(VkCommandBuffer c, VkPipelineStageFlags a, VkPipelineStageFlags b, VkDependencyFlags f,
                     uint32_t nm, const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *buf,
                     uint32_t ni, const VkImageMemoryBarrier *im) {}
static void clear(VkCommandBuffer c, VkImage i, VkImageLayout l, const VkClearColorValue *color,
                  uint32_t n, const VkImageSubresourceRange *ranges) {}
static VkResult submit(VkQueue q, uint32_t n, const VkSubmitInfo2 *s, VkFence f) {
    assert(locked && n == 1);
    submits++;
    return submit_result;
}
static VkResult queue_present(VkQueue q, const VkPresentInfoKHR *pi) {
    assert(locked && submit_result == VK_SUCCESS && pi->swapchainCount == 1);
    calls++;
    return present_result;
}

static int attempt(uint64_t ticket, VkResult a, VkResult s, VkResult p, VkResult fence) {
    acquire_result = a;
    submit_result = s;
    present_result = p;
    completion = fence;
    waits = 0;
    // A fresh fake swapchain per attempt; no device recreation needed for this test.
    atomic_store(&resized, 0);
    out_t out = {.state = OUT_SHOWING, .w = 4, .h = 2, .seq = ticket + 10, .game_frame = ticket};
    int ok = present_one(777, 0, ticket ? &out : NULL);
    assert(!locked);
    if (fence != VK_SUCCESS) assert(out.state == OUT_UNAVAILABLE);
    return ok;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    pthread_once(&trace_once, trace_init);
    if (!strcmp(argv[1], "disabled")) assert(!nd_trace_on());
    else assert(nd_trace_on());
    if (!strcmp(argv[1], "roi")) {
        void test_trace_roi(void);
        test_trace_roi();
        return 0;
    }
    if (!strcmp(argv[1], "writes")) {
        write_step = 1;
        ND_TRACE("retry\t1");
        assert(!write_step && nd_trace_on());
        write_step = 3;
        ND_TRACE("broken");
        assert(!write_step && !nd_trace_on() && trace_fd == -1);
        return 0;
    }
    if (!strcmp(argv[1], "swap")) {
        vk.vkGetPhysicalDeviceSurfaceCapabilitiesKHR = surface_caps;
        assert(!create_swapchain());
        vk.vkGetPhysicalDeviceSurfaceCapabilitiesKHR = lost_surface;
        assert(!create_swapchain() && trace_epoch == 0 && trace_call == 0);
        return 0;
    }
    fail_wall = !strcmp(argv[1], "clock");
    if (!strcmp(argv[1], "budget")) {
        trace_bytes = TRACE_LIMIT - 20;
        ND_TRACE("this-record-would-cross-the-limit");
        assert(!nd_trace_on() && trace_fd == -1);
        ND_TRACE("must-not-reopen");
        return 0;
    }
    trace_epoch = 5;
    swapchain = (VkSwapchainKHR)1;
    extent = (VkExtent2D){4, 2};
    vk.vkWaitForFences = wait_fences;
    vk.vkAcquireNextImageKHR = acquire;
    vk.vkResetFences = reset_fences;
    vk.vkResetCommandBuffer = reset_command;
    vk.vkBeginCommandBuffer = begin;
    vk.vkEndCommandBuffer = end;
    vk.vkCmdPipelineBarrier = barriers;
    vk.vkCmdClearColorImage = clear;
    vk.vkQueueSubmit2 = submit;
    vk.vkQueuePresentKHR = queue_present;

    vkp_out_ready(0, VK_NULL_HANDLE, 0, NULL, 10, 0);
    vkp_out_ready(1, VK_NULL_HANDLE, 0, NULL, 11, 1);
    assert(g_out[0].state == OUT_FREE && g_out[1].state == OUT_PENDING);
    g_out[0].state = g_out[2].state = OUT_SHOWING;
    g_out[1].w = 4; g_out[1].h = 2; g_out[1].img = (VkImage)1;
    VkImage image = VK_NULL_HANDLE;
    assert(vkp_out_acquire(4, 2, &image) == 1 && image == (VkImage)1);

    assert(!attempt(20, VK_ERROR_OUT_OF_DATE_KHR, 0, 0, 0));
    assert(!attempt(21, 0, VK_ERROR_DEVICE_LOST, 0, 0));
    assert(!calls && submits == 1);
    assert(attempt(22, 0, 0, VK_SUCCESS, 0));
    assert(attempt(23, 0, 0, VK_SUBOPTIMAL_KHR, 0));
    assert(attempt(24, 0, 0, VK_ERROR_OUT_OF_DATE_KHR, 0));
    assert(vkp_presented() == 3); // the pre-existing count is not a WSI success count
    assert(!attempt(25, 0, 0, VK_ERROR_DEVICE_LOST, 0));
    assert(!attempt(26, 0, 0, VK_SUCCESS, VK_ERROR_DEVICE_LOST));
    assert(attempt(0, 0, 0, VK_SUCCESS, 0)); // synthetic picture has no ticket
    assert(calls == 6 && submits == 7 && vkp_presented() == 4);
    assert(trace_call == (nd_trace_on() ? 6u : 0u));
    return 0;
}
