"""Exercise production Linux trace hooks. No real window or Vulkan device is used."""
import os
from pathlib import Path
import shlex
import stat
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

# Compile the probe in its own translation unit, just as in the runtime. Seed only the
# fence-completed staging buffer; region mapping and the signed-event input come from production.
PROBE = r'''
#include <assert.h>
#include "vk/probe_present.c"
void test_trace_roi(void) {
    uint32_t x = 1, w = 1;
    assert(!map_trace_axis(0, 3, 2, &x, &w));  // reject a fractional edge
    const uint8_t pixels[32] = {0,0,0,255, 0,0,0,255, 1,2,3,255, 4,5,6,255};
    probe.mapped = pixels;
    probe.coherent = 1;
    probe.remaining = 5;
    probe.step = 1;
    probe.stats = (NdProbeStats){.cells=probe.cells, .count=1, .cols=1, .rows=1, .threshold=.2, .edge_threshold=.2};
    Sample s = {.source={{10,20},{2,2}}, .shown={{3,7},{4,2}}, .frame=201, .bytes=sizeof pixels};
    probe.pending[0] = s;
    nd_probe_finish(0, 1, 1, 101);
    assert(!probe.pending[0].frame && probe.previous.frame == 201);
    s.frame++;
    probe.pending[0] = s;
    nd_probe_finish(0, 1, 0, 102);
    assert(!probe.previous.frame);
    s.frame++;
    s.source.offset.x = 12;  // source box is outside the crop
    probe.pending[0] = s;
    nd_probe_finish(0, 1, 1, 103);
    nd_probe_finish(0, 1, 1, 104);  // slot consumed: no stale reuse
    probe.remaining = 0;
    assert(!nd_probe_record(VK_NULL_HANDLE, VK_NULL_HANDLE, 0, 204, 1, s.source, s.shown));
}
'''


@unittest.skipUnless(sys.platform == 'linux', 'Linux Vulkan/SDL3 and POSIX trace sink')
class PresentTrace(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        work = tempfile.TemporaryDirectory(prefix='present-trace-')
        cls.addClassCleanup(work.cleanup)
        cls.root = Path(work.name).resolve()
        cls.exe = cls.root / 'trace-test'
        probe = cls.root / 'probe-fixture.c'
        probe.write_text(PROBE)
        flags = shlex.split(subprocess.check_output(['pkg-config', '--cflags', '--libs', 'sdl3', 'vulkan'], text=True))
        subprocess.run(['cc', '-std=gnu17', '-O1', '-ffunction-sections', '-fdata-sections',
                        '-Werror=format', '-Werror=implicit-function-declaration', '-I', str(ROOT / 'src'),
                        str(ROOT / 'tests/native_present_trace_test.c'), str(probe),
                        '-Wl,--gc-sections,--wrap=write,--wrap=clock_gettime', *flags, '-pthread', '-lm', '-o', str(cls.exe)],
                       cwd=cls.root, timeout=45, check=True)

    def setUp(self):
        self.case = self.root / self._testMethodName
        self.case.mkdir(mode=0o700)
        self.timing = self.case / 'frame-timing.tsv'
        self.timing.write_bytes(b'original\n')
        self.trace = self.case / 'present-trace.tsv'

    def invoke(self, mode, switch='1', timing=None):
        env = {k: v for k, v in os.environ.items() if not k.startswith(('TOTK_', 'DM_NVN_'))}
        env.update(DM_NVN_TSV=str(self.timing if timing is None else timing), TOTK_LUMBOX='11:20:1:1,0:0:1:1')
        if switch is not None:
            env['TOTK_PRESENT_TRACE'] = switch
        subprocess.run([str(self.exe), mode], cwd=self.root, env=env, timeout=10, check=True)
        self.assertEqual(self.timing.read_bytes(), b'original\n')

    def records(self):
        self.assertEqual(stat.S_IMODE(self.trace.stat().st_mode), 0o600)
        rows = [line.split('\t') for line in self.trace.read_text().splitlines()]
        self.assertEqual(rows[0], ['nd-present', '1', 'CLOCK_MONOTONIC', 'ns'])
        return rows[1:]

    def test_disabled_or_unsafe(self):
        for switch in (None, '0', 'yes', '1x'):
            self.invoke('disabled', switch)
        for path in ('frame-timing.tsv', self.case / 'mismatch.tsv', self.case / '..' / self.case.name / self.timing.name):
            self.invoke('disabled', timing=path)
        alias = self.root / 'case-link'
        alias.symlink_to(self.case, target_is_directory=True)
        self.invoke('disabled', timing=alias / self.timing.name)
        self.case.chmod(0o755)
        self.invoke('disabled')
        self.assertFalse(self.trace.exists())
        self.assertFalse((self.root / self.trace.name).exists())

    def test_exclusive_output(self):
        self.trace.write_bytes(b'keep')
        self.invoke('disabled')
        self.assertEqual(self.trace.read_bytes(), b'keep')
        self.trace.unlink()
        self.trace.symlink_to(self.timing)
        self.invoke('disabled')
        self.assertTrue(self.trace.is_symlink())

    def test_budget_is_terminal(self):
        self.invoke('budget')
        self.assertEqual(self.records(), [['stop', 'incomplete']])

    def test_interruption_then_short_write(self):
        self.invoke('writes')
        self.assertEqual(self.records(), [['retry', '1'], ['br'], ['stop', 'incomplete']])

    def test_failed_clock_does_not_claim_the_anchor(self):
        self.invoke('clock')
        rows = self.records()
        self.assertIn(['anchor-miss', '1', '22'], rows)
        self.assertEqual([r[1:3] for r in rows if r[0] == 'anchor'], [['2', '23']])

    def test_queue_serial_is_not_the_ticket(self):
        self.invoke('active')
        rows = self.records()
        self.assertIn(['drop', '10', 'superseded'], rows)
        self.assertIn(['drop', '11', 'overwritten'], rows)
        self.assertEqual([(r[1], r[4]) for r in rows if r[0] == 'skip'], [('20', 'acquire'), ('21', 'submit')])
        calls = [list(map(int, r[1:])) for r in rows if r[0] == 'wsi']
        self.assertEqual([r[0] for r in calls], [1, 2, 3, 4, 5, 6])
        self.assertEqual([r[3] for r in calls], [22, 23, 24, 25, 26, 0])
        self.assertEqual([r[9] for r in calls], [1, 1, 0, 0, 1, 1])
        self.assertTrue(all(len(r) == 12 and r[1] == 5 and 0 < r[6] <= r[7] for r in calls))
        self.assertTrue(all(a[7] <= b[6] for a, b in zip(calls, calls[1:])))
        self.assertEqual([r[1] for r in rows if r[0] == 'fence-error'], ['5'])
        anchor, = [list(map(int, r[1:])) for r in rows if r[0] == 'anchor']
        self.assertEqual(anchor[:2], [1, 22])
        self.assertTrue(calls[0][7] <= anchor[2] <= anchor[4] and anchor[3] > 0)

    def test_deferred_window_is_not_a_driver_error(self):
        self.invoke('swap')
        self.assertEqual(self.records(), [['swap-miss', '0', 'zero-extent', '0'],
                                          ['swap-miss', '0', 'surface capabilities', '-1000000000']])

    def test_post_region_and_missing_samples(self):
        self.invoke('roi')
        rows = self.records()
        self.assertEqual([list(map(int, r[1:])) for r in rows if r[0] == 'probe'],
                         [[101, 201, 0, 10, 20, 2, 2, 3, 7, 4, 2, 2, 0, 2, 1, 21]])
        self.assertEqual([r[-1] for r in rows if r[0] == 'probe-miss'], ['rejected', 'region', 'no-pending'])
        self.assertIn(['probe-skip', '204', 'budget'], rows)
