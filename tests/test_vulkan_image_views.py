"""Exercise cache reuse across Vulkan framebuffer, storage and sampled views."""

from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


@unittest.skipUnless(sys.platform == 'linux', 'Linux Vulkan replayer')
class VulkanImageViewsTest(unittest.TestCase):
    def test_mixed_use_srgb_views_keep_their_format_and_usage(self):
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / 'view_cache.c'
            binary = Path(folder) / 'view_cache'
            source.write_text(r'''
#include <assert.h>
#include "gfx/vkb_tex.c"

VkContext vkc;
_Atomic uint64_t vkb_lock_wait_ns[LK_COUNT], vkb_lock_waits[LK_COUNT];
static VkFormat formats[4];
static VkImageUsageFlags usages[4];
static unsigned created;

uint64_t runtime_now_ns(void) { return 0; }
int vk_check(VkResult result, const char *what) { (void)what; return result == VK_SUCCESS; }
void vkb_audit(int reason, const char *shader) { (void)reason; (void)shader; }
void vkb_destroy_later(VkImageView view, VkImage image, VkDeviceMemory memory) {
    (void)view; (void)image; (void)memory;
    assert(0 && "the test must fit in the cache");
}

static VkResult VKAPI_CALL create_view(VkDevice device, const VkImageViewCreateInfo *info,
                                        const VkAllocationCallbacks *allocator, VkImageView *view) {
    (void)device; (void)allocator;
    assert(created < 3 && info->pNext);
    const VkImageViewUsageCreateInfo *usage = info->pNext;
    formats[++created] = info->format;
    usages[created] = usage->usage;
    *view = (VkImageView)(uintptr_t)created;
    return VK_SUCCESS;
}

VkFunctions vk = {.vkCreateImageView = create_view};

static void check(int first, int second) {
    entry texture = {.im = {
        .format = VK_FORMAT_R8G8B8A8_SRGB, .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .depth = 1, .levels = 1, .layers = 1, .d.target = NVN_TEXTURE_TARGET_2D,
    }};
    created = 0;
    VkImageView a = vkb_view(&texture.im, NULL, first, -1);
    VkImageView b = vkb_view(&texture.im, NULL, second, -1);
    VkImageView sampled = vkb_view(&texture.im, NULL, 0, VK_IMAGE_VIEW_TYPE_2D);
    assert(a && b && sampled && a != b && a != sampled && b != sampled);
    assert(formats[first] == VK_FORMAT_R8G8B8A8_SRGB);
    assert(usages[first] == VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    assert(formats[second] == VK_FORMAT_R8G8B8A8_UNORM);
    assert(usages[second] == VK_IMAGE_USAGE_STORAGE_BIT);
    assert(formats[3] == VK_FORMAT_R8G8B8A8_SRGB && usages[3] == VK_IMAGE_USAGE_SAMPLED_BIT);
    assert(vkb_view(&texture.im, NULL, first, -1) == a);
    assert(vkb_view(&texture.im, NULL, second, -1) == b);
    assert(vkb_view(&texture.im, NULL, 0, VK_IMAGE_VIEW_TYPE_2D) == sampled);
    assert(created == 3);
}

int main(void) { check(1, 2); check(2, 1); }
''')
            vulkan_flags = shlex.split(subprocess.check_output(
                ['pkg-config', '--cflags', 'vulkan'], text=True))
            includes = [f'-I{ROOT / folder}'
                        for folder in ('src', 'src/gfx', 'src/gfx/nvn/include', 'src/runtime')]
            subprocess.run(['clang', '-std=gnu17', '-D_GNU_SOURCE', '-O1',
                            '-ffunction-sections', '-fdata-sections', *includes, *vulkan_flags,
                            str(source), '-Wl,--gc-sections', '-pthread', '-o', str(binary)],
                           check=True, timeout=30)
            subprocess.run([str(binary)], check=True, timeout=5)
