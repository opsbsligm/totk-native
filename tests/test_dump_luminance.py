"""What each render target of a frame is worth: the numbers the flicker hunt reads per stage of the picture.

The picture of one frame says it looked wrong. The per-target means say which output moved first, and the pair
(mean, share of near-black) tells a target that genuinely darkened apart from one that lost its contents to black -
a distinction that has already sent this hunt down the wrong path once.
"""
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]

# The functions under test name Vulkan formats; symbolic values are enough, they are only compared to themselves.
SHIM = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define VK_IMAGE_ASPECT_COLOR_BIT 0u
typedef enum {
    VK_FORMAT_UNDEFINED = 0,
    VK_FORMAT_R16G16B16A16_SFLOAT,
    VK_FORMAT_B10G11R11_UFLOAT_PACK32,
    VK_FORMAT_R8G8B8A8_UNORM,
    VK_FORMAT_R8G8B8A8_SRGB,
    VK_FORMAT_B8G8R8A8_UNORM,
    VK_FORMAT_B8G8R8A8_SRGB,
    VK_FORMAT_R16G16_UNORM,
    VK_FORMAT_R32_SFLOAT,
    VK_FORMAT_D32_SFLOAT,
    VK_FORMAT_D32_SFLOAT_S8_UINT,
    VK_FORMAT_R16_SFLOAT
} VkFormat;
typedef struct { VkFormat format; uint32_t astc, depth, aspect, width, height; } vkb_image;
'''


def function(source, opening):
    """One whole function, up to the closing brace in column zero."""
    start = source.index(opening)
    return source[start:source.index('\n}\n', start) + 3]


def live(source, opening):
    """The same function with its comment lines dropped, so a commented-out statement cannot pass a guard."""
    body = function(source, opening)
    kept = [line for line in body.splitlines() if not line.lstrip().startswith('//')]
    return '\n'.join(kept)


def code():
    source = (ROOT / 'src/gfx/vkb_tex.c').read_text()
    # the tone map and the summary, in file order and one function at a time: the read-back next to them (dump_copy)
    # issues real Vulkan calls and is not what these tests are about
    parts = [SHIM, 'typedef struct { double mean, black; } dump_lum;',
             function(source, 'static float half_to_float'),
             function(source, 'static float uf('),
             next(line for line in source.splitlines() if line.startswith('static uint8_t tone(')),
             function(source, 'static uint32_t dump_bpp('),
             function(source, 'static void dump_tone('),
             function(source, 'static dump_lum dump_mean(')]
    return '\n'.join(parts)


class DumpLuminance(unittest.TestCase):
    def run_probe(self, driver):
        with tempfile.TemporaryDirectory(prefix='totk-dumplum-') as directory:
            probe, binary = Path(directory) / 'probe.c', Path(directory) / 'probe'
            probe.write_text(code() + driver)
            # -Wno-unused-function: each driver sees the whole shared block, and the file-order extract carries the
            # helpers this particular driver does not call
            build = subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                                    str(probe), '-o', str(binary)],
                                   check=False, timeout=60, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(binary)], check=False, timeout=10, capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            return run.stdout

    def test_a_dark_target_and_an_empty_one_do_not_report_the_same_thing(self):
        driver = r'''
static void fill(vkb_image *im, uint8_t *px, uint8_t v) {
    for (uint32_t p = 0; p < im->width * im->height; p++)
        px[p * 4] = px[p * 4 + 1] = px[p * 4 + 2] = v, px[p * 4 + 3] = 255;
}
int main(void) {
    uint8_t px[64 * 64 * 4];
    vkb_image lit = {VK_FORMAT_B8G8R8A8_UNORM, 0, 1, VK_IMAGE_ASPECT_COLOR_BIT, 64, 64};
    memset(px, 0, sizeof px);
    dump_lum empty = dump_mean(&lit, px, 4, 64 * 64);
    fill(&lit, px, 128);
    dump_lum dim = dump_mean(&lit, px, 4, 64 * 64);
    fill(&lit, px, 0);
    dump_lum gone = dump_mean(&lit, px, 4, 64 * 64);
    printf("empty %.3f %.3f\ndim %.3f %.3f\nblack %.3f %.3f\n", empty.mean, empty.black, dim.mean, dim.black,
           gone.mean, gone.black);

    // A plain 8-bit mid-grey is worth its own value (the luma weights sum to 256, so 128 -> 128/255).
    assert(dim.mean > 0.5 && dim.mean < 0.51);
    assert(dim.black == 0);
    // A target cleared to black is near zero AND entirely near-black: that pair separates "the picture dimmed"
    // (a lighting or exposure change) from "the picture lost its contents" (a target read before it was written).
    assert(gone.mean < 0.01 && gone.black > 0.99);
    // Reading a buffer before it holds anything looks like the second case, not the first: an all-zero read must
    // not be read as a frame that merely darkened.
    assert(empty.black > 0.99);
    return 0;
}
'''
        self.run_probe(driver)

    def test_float_targets_are_tone_mapped_before_the_mean(self):
        driver = r'''
int main(void) {
    uint8_t px[16 * 16 * 8];
    vkb_image im = {VK_FORMAT_R16G16B16A16_SFLOAT, 0, 1, VK_IMAGE_ASPECT_COLOR_BIT, 16, 16};
    uint16_t one[4] = {0x3C00, 0x3C00, 0x3C00, 0x3C00};      // half 1.0 in every channel
    for (int p = 0; p < 16 * 16; p++) memcpy(px + p * 8, one, 8);
    dump_lum white = dump_mean(&im, px, 8, 16 * 16);
    uint16_t bright[4] = {0x4100, 0x4100, 0x4100, 0x3C00};   // 8.0: above 1, so the map is what is being tested
    for (int p = 0; p < 16 * 16; p++) memcpy(px + p * 8, bright, 8);
    dump_lum hdr = dump_mean(&im, px, 8, 16 * 16);
    printf("one %.3f\neight %.3f\n", white.mean, hdr.mean);

    // Reinhard maps 1.0 to 0.5 and 8.0 to 8/9: an HDR target that got brighter still moves the mean, so the series
    // can follow it, where clamping to 1.0 would have hidden the difference (both would read as white).
    assert(white.mean > 0.49 && white.mean < 0.52);
    assert(hdr.mean > white.mean + 0.2);
    return 0;
}
'''
        self.run_probe(driver)

    def test_the_large_targets_are_subsampled_without_losing_the_number(self):
        """The big targets are read every other texel, so a mean must not depend on that step."""
        driver = r'''
int main(void) {
    const uint32_t big = 1024 * 1024;            // over 1<<18: the subsampled path
    uint8_t *px = malloc((size_t)big * 4);
    for (size_t p = 0; p < (size_t)big * 4; p += 4)
        px[p] = px[p + 1] = px[p + 2] = 64, px[p + 3] = 255;
    vkb_image im = {VK_FORMAT_B8G8R8A8_UNORM, 0, 1, VK_IMAGE_ASPECT_COLOR_BIT, 1024, 1024};
    dump_lum large = dump_mean(&im, px, 4, big);
    im.width = im.height = 512;                   // under the threshold: every texel read
    dump_lum small = dump_mean(&im, px, 4, 512 * 512);
    printf("large %.4f %.3f\nsmall %.4f %.3f\n", large.mean, large.black, small.mean, small.black);
    assert(large.mean > small.mean - 0.002 && large.mean < small.mean + 0.002);
    assert(large.black == small.black);
    // an image with nothing sampled in it reports zero rather than dividing by nothing
    dump_lum none = dump_mean(&im, px, 4, 0);
    assert(none.mean == 0 && none.black == 0);
    return 0;
}
'''
        self.run_probe(driver)

    def test_every_summaryed_format_has_a_readback_size(self):
        """A mean taken with the wrong bytes per texel reads the neighbouring texel: the two tables must agree."""
        driver = r'''
int main(void) {
    const VkFormat dumped[] = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_B10G11R11_UFLOAT_PACK32,
                               VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_UNORM,
                               VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R32_SFLOAT,
                               VK_FORMAT_D32_SFLOAT, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_R16_SFLOAT};
    for (unsigned k = 0; k < sizeof dumped / sizeof dumped[0]; k++) {
        vkb_image im = {dumped[k], 0, 1, VK_IMAGE_ASPECT_COLOR_BIT, 8, 8};
        int depth;
        uint32_t bpp = dump_bpp(&im, &depth);
        assert(bpp);                              // a format dump_tone handles has to be readable
        uint8_t px[8] = {0x80, 0x40, 0x20, 0xff};
        uint8_t out[4];
        dump_tone(&im, px, out);                  // and every one of them has a branch
        assert(out[3] == 255);
        printf("%u bpp %u\n", dumped[k], bpp);
    }
    return 0;
}
'''
        self.run_probe(driver)


class DumpWiring(unittest.TestCase):
    """The dump is a probe: what it charges the measured frame, and where it runs, decide whether to believe it."""

    def setUp(self):
        self.source = (ROOT / 'src/gfx/vkb_tex.c').read_text()

    def test_the_series_window_opens_only_on_a_frame_that_moved(self):
        lumlog = function(self.source, 'void vkb_tex_lumlog(const tex_t *t, uint64_t present) {')
        # `jump` is the threshold setting, `jumped` is this frame crossing it: a window opened on the setting alone
        # would report every later frame as a new event.
        self.assertIn('int jumped = jump && prev_low >= 0', lumlog)
        opening = lumlog[lumlog.index('else if (series_len && jumped)'):]
        self.assertIn('series_left = series_len', opening[:200])
        # counted down in exactly one place, so a window cannot be shortened twice in a frame or never close
        self.assertEqual(lumlog.count('series_left--'), 1)
        self.assertIn('[lum-series] window open', lumlog)

    def test_a_series_frame_without_images_still_runs_after_its_pixels_are_saved(self):
        """The aliasing rule that fixed the striped jump frame applies to the luminance-only run as well."""
        lumlog = function(self.source, 'void vkb_tex_lumlog(const tex_t *t, uint64_t present) {')
        self.assertLess(lumlog.index('memcpy(prev_px, px, bytes)'), lumlog.index('vkb_tex_dump(NULL)'),
                        'a dump starts a submission, which reuses the memory this frame was read back into')
        self.assertLess(lumlog.index('vkb_tex_dump(dump_dir)'), lumlog.index('vkb_tex_dump(NULL)'),
                        'the jump frame keeps its images; only the frames after it are numbers only')

    def test_a_short_window_says_so(self):
        """Every target the budget left out has no line; that has to differ from a line saying it did not move."""
        dump = live(self.source, 'void vkb_tex_dump(const char *dir) {')
        self.assertIn('budget -= (long long)e->im.width * e->im.height', dump)
        self.assertIn('skipped', dump)
        self.assertIn('budget reached', dump)
        # the raw-memory option writes into the directory, so it needs one
        self.assertIn('dir ? getenv("TOTK_DUMP_MEM") : NULL', dump)

    def test_the_summary_is_tagged_with_the_frame_it_belongs_to(self):
        lumlog = live(self.source, 'void vkb_tex_lumlog(const tex_t *t, uint64_t present) {')
        dump = live(self.source, 'void vkb_tex_dump(const char *dir) {')
        self.assertIn('g_dump_present = present', lumlog)
        self.assertLess(lumlog.index('g_dump_present = present'), lumlog.index('vkb_tex_dump(dump_dir)'))
        self.assertIn('g_dump_present', dump[dump.index('[dump-lum]'):])


if __name__ == '__main__':
    unittest.main()
