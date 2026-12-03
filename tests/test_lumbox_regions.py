"""The flicker judgement itself lives in the log: per-region jumps, the A,B,A repeat, and a joint jump."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]

# the prototype and the definition open the same way; anchor on the definition
DEFINITION = ('static void lumlog_print_box(int index, uint64_t present, const uint32_t box[4], '
              'const uint8_t *data,\n                             size_t row_bytes, int bgra) {')


def between(source, start, stop):
    first = source.index(start)
    return source[first:source.index(stop, first)]


def function(source, opening):
    """One whole function, up to the closing brace in column zero."""
    start = source.index(opening)
    return source[start:source.index('\n}\n', start) + 3]


class LumboxRegions(unittest.TestCase):
    def test_jumps_repeats_and_one_summary(self):
        source = (ROOT / 'src/gfx/vkb_tex.c').read_text()
        prefix = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define VLOG(...) printf(__VA_ARGS__)
static uint64_t draws;
static uint64_t vkb_draw_count(void) { return draws; }

static void fill(uint8_t *px, size_t bytes, unsigned value) {
    for (size_t i = 0; i < bytes; i += 4) {
        px[i] = px[i + 1] = px[i + 2] = (uint8_t)value;
        px[i + 3] = 255;
    }
}
'''
        driver = r'''
int main(void) {
    const uint32_t rock[] = {100, 100, 8, 8}, far[] = {900, 60, 8, 8};
    assert(lumlog_box_fits(rock, 1280, 720) && lumlog_box_fits(far, 1280, 720));
    assert(lumlog_box_bytes(rock, 256 * 1024) == 8 * 8 * 4);
    assert(lumlog_box_bytes(rock, 8 * 8 * 4 - 1) == 0);
    // One slot has to hold every region requested for this present: two 8x8 boxes need 512 bytes, rounded up
    // to the non-coherent atom so invalidating one slot cannot invalidate a copy still in flight. A budget of
    // zero would skip every region and leave the flicker judgement with no rows to read.
    assert(lumlog_box_span(1280, 720, 64) == 512);
    assert(lumlog_box_span(1280, 720, 1) == 512);
    // The set used on the Deck: four 256x192 regions all have to fit one present, or a region stops testifying.
    assert(4u * 256u * 192u * 4u <= LUMBOX_ASYNC_MAX);
    assert(lumlog_box_count(1280, 720) == 2);
    assert(!memcmp(lumlog_boxes[0], rock, sizeof rock) && !memcmp(lumlog_boxes[1], far, sizeof far));

    // sampled frames: first seen, unchanged, both regions darken together, both come back (A,B,A), unchanged
    const unsigned steps[][2] = {{100, 100}, {100, 100}, {50, 50}, {100, 100}, {100, 100}};
    uint8_t px[8 * 8 * 4];
    for (unsigned frame = 0; frame < sizeof steps / sizeof steps[0]; frame++) {
        uint64_t present = 200 + frame;
        assert(lumlog_window(present));
        fill(px, sizeof px, steps[frame][0]);
        lumlog_print_box(0, present, rock, px, 8 * 4, 1);
        fill(px, sizeof px, steps[frame][1]);
        lumlog_print_box(1, present, far, px, 8 * 4, 1);
    }
    // the window has passed, and the summary must be reported exactly once
    for (uint64_t present = 205; present < 260; present++) assert(!lumlog_window(present));
    return 0;
}
'''
        body = prefix + between(source, 'enum { LUMBOX_COUNT', 'static int lumlog_async(void)') \
            + between(source, 'static int lumlog_read_number(', 'void vkb_tex_lumlog(') \
            + function(source, 'static int lumlog_box_count(uint32_t width, uint32_t height) {') \
            + function(source, 'static uint32_t lumlog_box_span(uint32_t width, uint32_t height, uint32_t atom) {') \
            + between(source, DEFINITION, '// The recording thread owns a slot until submit') + driver

        with tempfile.TemporaryDirectory(prefix='totk-lumbox-') as directory:
            root = Path(directory)
            probe, binary = root / 'regions.c', root / 'regions'
            probe.write_text(body)
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', str(probe), '-o', str(binary)],
                           check=True, timeout=30, capture_output=True, text=True)
            log = subprocess.run([str(binary)], env=dict(os.environ, TOTK_LUMLOG='200:5', TOTK_LUMBOX_JUMP='0.1',
                                             TOTK_LUMBOX='100:100:8:8,900:60:8:8'),
                                 check=True, timeout=5, capture_output=True, text=True).stdout

        # the two regions moved together on the dark frame and on the frame that restored it
        self.assertEqual(re.findall(r'region (\d) darkened ([\d.]+) -> ([\d.]+)', log),
                         [('0', '0.3922', '0.1961'), ('1', '0.3922', '0.1961')])
        self.assertEqual(sorted(re.findall(r'region (\d) brightened', log)), ['0', '1'])
        self.assertEqual(len(re.findall(r'JOINT jump', log)), 2)
        self.assertEqual(log.count('REPEAT'), 2)   # the odd frame out, counted once per region
        self.assertEqual(len(re.findall(r'\bJUMP\b', log)), 4)

        summaries = re.findall(r'region (\d) summary: (\d+) jumps \(largest ([\d.]+)\), (\d+) repeats', log)
        self.assertEqual(sorted(summaries), [('0', '2', '0.1961', '1'), ('1', '2', '0.1961', '1')])
        self.assertIn('2 frames had two regions jump together', log)

    def test_a_jump_frames_dump_runs_after_its_own_pixels_are_saved(self):
        """vkb_tex_dump starts a new submission, and a submission reuses its upload memory from its start.

        The frame's readback (px) points into that memory, so dumping render targets at the jump - while px is
        still the picture - saves the dump's own copies instead: the jump frame came back striped and was read as
        a dimmed mountain (2026-12-03). The dump has to run after this present saved its frame and kept prev_px.
        """
        source = (ROOT / 'src/gfx/vkb_tex.c').read_text()
        body = function(source, 'void vkb_tex_lumlog(const tex_t *t, uint64_t present) {')
        self.assertLess(body.index('dump_save(dir, prefix, im, px, bpp)'), body.index('vkb_tex_dump(dump_dir)'),
                        'the jump frame must be dumped after its own copy is out of the upload ring')
        self.assertLess(body.index('memcpy(prev_px, px, bytes)'), body.index('vkb_tex_dump(dump_dir)'))
        # the request is only recorded where the jump is seen, so a frame without a jump cannot dump
        self.assertLess(body.index('snprintf(dump_dir, sizeof dump_dir'), body.index('} else if (save_left > 0)'))
        self.assertIn('char prefix[32], dump_dir[512] = ""', body)

    def test_budget_is_computed_before_the_first_region_is_placed(self):
        """A zero budget would drop every region, which reads as a region that never changed."""
        source = (ROOT / 'src/gfx/vkb_tex.c').read_text()
        record = function(source, 'void vkb_tex_lumbox_record(VkCommandBuffer cb, const vkb_image *im,')
        self.assertLess(record.index('lumlog_box_span('), record.index('lumlog_box_bytes('))
        # the buffer is sized from the same budget, so a slot cannot hold less than one present records
        init = function(source, 'static int lumlog_init_readback(void) {')
        self.assertIn('VKB_SLOTS * lumlog_box_budget', init)
        self.assertNotIn('LUMBOX_ASYNC_BYTES', source)

if __name__ == '__main__':
    unittest.main()
