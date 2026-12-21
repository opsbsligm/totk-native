"""Fault-inject driver enumeration failures into the actual swapchain builder."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile
import unittest
ROOT=Path(__file__).resolve().parents[1]

class PresentFailures(unittest.TestCase):
    def test_no_image_use_after_enumeration_failure(self):
        with tempfile.TemporaryDirectory(dir=Path.cwd()) as folder:
            p=Path(folder);source=p/'present_faults.c';binary=p/'present_faults'
            source.write_text(r'''
#include <assert.h>
#include <unistd.h>
#include <SDL3/SDL.h>
static Uint64 test_now = 1000000000;
#define SDL_GetTicksNS() (test_now)
#include "vk/present.c"

// A raw stderr write bypasses the stream lock and can split a source-image log line.
ssize_t __real_write(int fd, const void *data, size_t size);
ssize_t __wrap_write(int fd, const void *data, size_t size) {
    assert(fd != STDERR_FILENO);
    return __real_write(fd, data, size);
}
VkFunctions vk;VkContext vkc;
static int scenario,created,destroyed,view_calls;
int vk_check(VkResult r,const char *what) {(void)what;return r==VK_SUCCESS;}
void nd_control_device_reset(void) {}
void nd_fsr_shutdown(void) {}
static VkResult caps(VkPhysicalDevice d,VkSurfaceKHR s,VkSurfaceCapabilitiesKHR *c) {
 (void)d;(void)s;memset(c,0,sizeof *c);c->currentExtent=(VkExtent2D){1280,800};c->minImageCount=2;
 c->supportedUsageFlags=VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
 if(scenario==5)c->supportedUsageFlags|=VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
 return VK_SUCCESS;
}
static VkResult formats(VkPhysicalDevice d,VkSurfaceKHR s,uint32_t *n,VkSurfaceFormatKHR *f) {
 (void)d;(void)s;if(scenario==1)return VK_ERROR_SURFACE_LOST_KHR;
 *n=1;if(f) {if(scenario==2)return VK_ERROR_SURFACE_LOST_KHR;*f=(VkSurfaceFormatKHR){VK_FORMAT_B8G8R8A8_UNORM,VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};}return VK_SUCCESS;
}
static VkResult modes(VkPhysicalDevice d,VkSurfaceKHR s,uint32_t *n,VkPresentModeKHR *m) {(void)d;(void)s;*n=1;if(m)*m=VK_PRESENT_MODE_FIFO_KHR;return VK_SUCCESS;}
static VkResult create(VkDevice d,const VkSwapchainCreateInfoKHR *c,const VkAllocationCallbacks *a,VkSwapchainKHR *s) {
 (void)d;(void)a;
 int expected=scenario==5 && getenv("TOTK_PRESENT_PROBE")!=NULL;
 assert(!!(c->imageUsage&VK_IMAGE_USAGE_TRANSFER_SRC_BIT)==expected);
 created++;*s=(VkSwapchainKHR)1;return VK_SUCCESS;
}
static void destroy(VkDevice d,VkSwapchainKHR s,const VkAllocationCallbacks *a) {(void)d;(void)a;assert(s==(VkSwapchainKHR)1);destroyed++;}
static VkResult get_images(VkDevice d,VkSwapchainKHR s,uint32_t *n,VkImage *i) {
 (void)d;(void)s;if(scenario==3)return VK_ERROR_DEVICE_LOST;
 *n=scenario==4?MAX_IMAGES+1:3;
 if(i){if(scenario==5)return VK_ERROR_DEVICE_LOST;assert(0);}
 return VK_SUCCESS;
}
static VkResult view(VkDevice d,const VkImageViewCreateInfo *c,const VkAllocationCallbacks *a,VkImageView *v) {(void)d;(void)c;(void)a;(void)v;view_calls++;return VK_ERROR_UNKNOWN;}
static uint64_t copy_completed;
static int destroyed_output;
static VkResult wait_copy(VkDevice device, const VkSemaphoreWaitInfo *wait, uint64_t timeout) {
    (void)device;
    assert(timeout == 0 && wait->semaphoreCount == 1 && wait->pSemaphores[0] == (VkSemaphore)1);
    return *wait->pValues <= copy_completed ? VK_SUCCESS : VK_TIMEOUT;
}
static void destroy_output(VkDevice device, VkImage image, const VkAllocationCallbacks *allocator) {
    (void)device; (void)allocator;
    assert(image == (VkImage)1 && copy_completed >= 9);
    destroyed_output++;
}
static void free_output(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks *allocator) {
    (void)device; (void)allocator;
    assert(memory == (VkDeviceMemory)1 && destroyed_output == 1);
}
static VkResult fail_replacement(VkDevice device, const VkImageCreateInfo *info,
                                 const VkAllocationCallbacks *allocator, VkImage *image) {
    (void)device; (void)allocator; (void)image;
    assert(info->extent.width == 1280 && destroyed_output == 1);
    return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}
static void test_output_retirement(void) {
    vk.vkWaitSemaphores = wait_copy;
    vk.vkDestroyImage = destroy_output;
    vk.vkFreeMemory = free_output;
    vk.vkCreateImage = fail_replacement;
    g_out[0] = (out_t){.img=(VkImage)1,.mem=(VkDeviceMemory)1,.w=640,.h=480,.timeline=(VkSemaphore)1,.value=9};
    g_out[1] = (out_t){.img=(VkImage)2,.w=1280,.h=720,.state=OUT_PENDING,.seq=2,.timeline=(VkSemaphore)1,.value=8};
    g_out[2].state = OUT_SHOWING;
    VkImage image = VK_NULL_HANDLE;
    copy_completed = 7;
    assert(vkp_out_acquire(640, 480, &image) == -1 && !image);
    assert(vkp_out_acquire(1280, 720, &image) == -1 && !destroyed_output);
    copy_completed = 8;
    // A completed pending slot stays usable even when an earlier free slot still has an in-flight copy.
    assert(vkp_out_acquire(1280, 720, &image) == 1 && image == (VkImage)2);
    assert(g_out[0].value == 9 && g_out[1].state == OUT_WRITING && !destroyed_output);
    copy_completed = 9;
    assert(vkp_out_acquire(1280, 720, &image) == -1 && destroyed_output == 1);
    assert(g_out[0].state == OUT_FREE && !g_out[0].img && !g_out[0].value);
    // An output reclaimed by the writer is not a request for the cycling colour.
    assert(take_output() == -1 && !colour_pending);
    vkp_frame();
    assert(take_output() == -1 && colour_pending);
}
static void test_pending_output(void) {
    memset(g_out, 0, sizeof g_out);
    vkp_out_ready(0, (VkSemaphore)1, 11, NULL, 41, 0);
    vkp_out_ready(1, (VkSemaphore)1, 12, NULL, 42, 0);
    assert(!colour_pending && g_out[0].state == OUT_FREE && g_out[0].value == 11);
    assert(!output_copy_done(&g_out[0]) && take_output() == 1 && take_output() == -1);
}
static uint64_t retired, timeline_waits, fail_at;
static VkResult counter(VkDevice device, VkSemaphore timeline, uint64_t *done) {
    (void)device;
    assert(timeline == (VkSemaphore)1);
    *done = retired;
    return VK_SUCCESS;
}
static VkResult observe(VkDevice device, const VkSemaphoreWaitInfo *wait, uint64_t timeout) {
    (void)device;
    assert(timeout == 100000000ULL && wait->semaphoreCount == 1 && *wait->pSemaphores == (VkSemaphore)1);
    uint64_t target = *wait->pValues;
    assert(target > retired && (target == 8 || target == 9));
    timeline_waits++;
    if (fail_at == target) return VK_TIMEOUT;
    retired = target;
    test_now += target == 8 ? 40000000 : 120000;
    return VK_SUCCESS;
}
static void test_producer_timeline(void) {
    vk.vkGetSemaphoreCounterValue = counter;
    vk.vkWaitSemaphores = observe;
    out_t out = {.timeline=(VkSemaphore)1, .value=9, .state=OUT_SHOWING};
    stage_times times;
    for (uint64_t done = 6; done <= 10; done++) {
        retired = done;
        timeline_waits = 0;
        assert(trace_producer(&out, test_now, &times));
        assert(times.outstanding == (done < 9 ? 9 - done : 0));
        assert(times.prior_ns == (done < 8 ? 40000000 : 0));
        assert(times.copy_ns == (done < 9 ? 120000 : 0));
        assert(timeline_waits == (done < 8 ? 2 : done < 9 ? 1 : 0));
    }
    for (fail_at = 8; fail_at <= 9; fail_at++) {
        retired = 7;
        assert(!trace_producer(&out, test_now, &times));
        assert(out.state == OUT_SHOWING && out.value == 9);
    }
    out.value = 0;
    assert(!trace_producer(&out, test_now, &times));
}
int main(void) {
 vk.vkGetPhysicalDeviceSurfaceCapabilitiesKHR=caps;vk.vkGetPhysicalDeviceSurfaceFormatsKHR=formats;
 vk.vkGetPhysicalDeviceSurfacePresentModesKHR=modes;vk.vkCreateSwapchainKHR=create;vk.vkDestroySwapchainKHR=destroy;
 vk.vkGetSwapchainImagesKHR=get_images;vk.vkCreateImageView=view;
 for(scenario=1;scenario<=5;scenario++) {created=destroyed=view_calls=0;assert(!create_swapchain());assert(!swapchain && !nimages && !view_calls);assert(created==destroyed);}
 test_output_retirement();
 test_pending_output();
 test_producer_timeline();
 return 0;
}
''')
            flags=shlex.split(subprocess.check_output(['pkg-config','--cflags','--libs','sdl3','vulkan'],text=True))
            subprocess.run(['cc','-std=gnu17','-ffunction-sections','-fdata-sections','-I',str(ROOT/'src'),
                str(source),str(ROOT/'src/vk/probe_present.c'),'-Wl,--gc-sections,--wrap=write',*flags,'-pthread','-lm',
                '-o',str(binary)],check=True)
            env={k:v for k,v in os.environ.items() if not k.startswith('TOTK_PRESENT_PROBE')}
            subprocess.run([str(binary)],env=env,check=True)
            configured=subprocess.run([str(binary)],env={**env,'TOTK_PRESENT_PROBE':'4x3'},
                                      check=True,capture_output=True,text=True)
            self.assertIn('[totk-probe] armed 4x3 ',configured.stderr)
