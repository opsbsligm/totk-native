"""Exercise the real Vulkan texture registry lookup without a GPU."""

from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


@unittest.skipUnless(sys.platform == 'linux', 'Linux Vulkan replayer')
class TextureBindingCacheTest(unittest.TestCase):
    def test_view_reuse_and_invalidation_on_registry_writes_and_submissions(self):
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / 'texture_binding_cache.c'
            binary = Path(folder) / 'texture_binding_cache'
            source.write_text(r'''
#include <assert.h>
#include "gfx/vkb_draw.c"

static uint64_t submission;
static int recording = 1;
static unsigned resolves;
static vkb_image images[2];

void vkb_rw_read(vkb_rw *lock, int kind) {
    (void)kind;
    assert(pthread_rwlock_rdlock(&lock->native) == 0);
}
void vkb_rw_read_end(vkb_rw *lock) { assert(pthread_rwlock_unlock(&lock->native) == 0); }
void vkb_rw_write(vkb_rw *lock, int kind) {
    (void)kind;
    assert(pthread_rwlock_wrlock(&lock->native) == 0);
}
void vkb_rw_write_end(vkb_rw *lock) { assert(pthread_rwlock_unlock(&lock->native) == 0); }
void plat_fatal_notice(void) { abort(); }

uint64_t mtl_last_fence(void) { return submission; }
int vkb_mt_recording(void) { return recording; }
vkb_image *vkb_image_of(const tex_t *texture) {
    assert(texture->serial > 0 && texture->serial <= 2);
    resolves++;
    return &images[texture->serial - 1];
}

int main(void) {
    const view_t *view = NULL;
    const view_t first_view = {.set_swizzle = 1, .swz = {NVN_TEXTURE_SWIZZLE_R}};
    const view_t second_view = {.set_swizzle = 1, .swz = {NVN_TEXTURE_SWIZZLE_B}};
    const tex_t first = {.serial = 1};
    const tex_t second = {.serial = 2};
    unsetenv("TOTK_VK_TEXTURE_BINDING_CACHE");
    configure_texture_cache();
    assert(g_texture_cache_enabled);
    assert(setenv("TOTK_VK_TEXTURE_BINDING_CACHE", "0", 1) == 0);
    configure_texture_cache();
    assert(!g_texture_cache_enabled);
    assert(setenv("TOTK_VK_TEXTURE_BINDING_CACHE", "1", 1) == 0);
    configure_texture_cache();
    assert(g_texture_cache_enabled);

    mtl_reg_tex(5, &first, &first_view);
    assert(handle_image(5, &view) == &images[0]);
    assert(view && view->swz[0] == NVN_TEXTURE_SWIZZLE_R);
    const view_t *held = view;
    assert(handle_image(5 | (12u << 20), &view) == &images[0]);
    assert(resolves == 1 && view != held && view->swz[0] == NVN_TEXTURE_SWIZZLE_R);

    mtl_reg_tex(5, &second, &second_view);
    assert(handle_image(5, &view) == &images[1]);
    assert(resolves == 2 && view && view->swz[0] == NVN_TEXTURE_SWIZZLE_B);
    assert(held->swz[0] == NVN_TEXTURE_SWIZZLE_R);

    submission++;
    assert(handle_image(5, &view) == &images[1] && resolves == 3);
    mtl_reg_tex(5, NULL, NULL);
    assert(handle_image(5, &view) == NULL && view == NULL && resolves == 3);
    mtl_reg_tex(5, &first, NULL);
    assert(handle_image(5, &view) == &images[0] && view == NULL && resolves == 4);

    recording = 0;
    assert(handle_image(5, &view) == &images[0] && resolves == 5);
    assert(handle_image(5, &view) == &images[0] && resolves == 6);
    free(g_treg);
}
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
