"""Reading the flicker window: the parser has to separate "this output moved" from "this output was missing".

The hunt's conclusion rests on which target moved first, so a report that quietly drops a target - because the
read-back budget ran out, or because the target only exists in one frame - must not look like evidence that
nothing moved.
"""
import importlib.util
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('dev_lum_series', ROOT / 'tools/dev_lum_series.py')
series = importlib.util.module_from_spec(spec)
spec.loader.exec_module(series)


def line(frame, serial, mean, black=0.0, size='1280x720', fmt='0x25'):
    w, h = size.split('x')
    return (f'[totk-gfx] [vk] [dump-lum] {frame} target {serial} fmt {fmt} {w}x{h} '
            f'mean {mean:.4f} black {black:.3f}')


class ParseTest(unittest.TestCase):
    def test_the_lines_of_a_window_group_by_frame_and_target(self):
        text = '\n'.join([
            '[totk-gfx] [vk] [lum-series] window open at present 3496: 6 frames',
            line(3496, 4118, 0.248), line(3496, 4117, 0.500),
            line(3497, 4118, 0.249), line(3497, 4117, 0.410),
        ])
        parsed = series.parse(text)
        self.assertEqual(parsed['windows'], [dict(frame=3496, frames=6)])
        self.assertEqual(sorted(parsed['targets']), [3496, 3497])
        self.assertEqual(parsed['targets'][3497][4117]['mean'], 0.41)
        self.assertEqual(parsed['sizes'][4118], ('1280x720', '0x25'))

    def test_a_log_without_the_probe_says_what_to_turn_on(self):
        parsed = series.parse('[totk-gfx] [vk] dumped 257 render targets to /dev/shm/x')
        self.assertEqual(parsed['targets'], {})

    def test_a_frame_cut_short_by_the_budget_is_recorded(self):
        text = '[totk-gfx] [vk] dumped 40 render targets (budget reached: later targets left out)'
        self.assertEqual(series.parse(text)['short'], [40])

    def test_a_dump_that_finished_is_not_read_as_a_short_one(self):
        """The other direction: a complete window must not be discounted, or a clean frame looks unmeasured."""
        text = '[totk-gfx] [vk] dumped 257 render targets to /dev/shm/totk-jumpdump/shots/jump3496'
        self.assertEqual(series.parse(text)['short'], [])


class CompareTest(unittest.TestCase):
    def test_only_a_target_that_moved_between_two_frames_is_reported(self):
        text = '\n'.join([line(1, 10, 0.30), line(1, 11, 0.30), line(2, 10, 0.301), line(2, 11, 0.20)])
        rows = series.compare(series.parse(text), 0.02)
        self.assertEqual([(r['serial'], round(r['delta'], 3)) for r in rows], [(11, -0.1)])

    def test_a_target_that_only_exists_once_cannot_claim_to_be_still(self):
        rows = series.compare(series.parse('\n'.join([line(1, 10, 0.30), line(2, 11, 0.90)])), 0.02)
        self.assertEqual(rows, [])          # no second sighting: reported as unknown, and the count says so

    def test_losing_its_contents_reads_differently_from_dimming(self):
        text = '\n'.join([line(1, 10, 0.30, 0.01), line(1, 11, 0.30, 0.01),
                          line(2, 10, 0.24, 0.02), line(2, 11, 0.02, 0.98)])
        rows = {r['serial']: series.classify(r) for r in series.compare(series.parse(text), 0.02)}
        self.assertEqual(rows, {10: 'dimmed', 11: 'lost contents'})


if __name__ == '__main__':
    unittest.main()
