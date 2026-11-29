"""Check the version-pinned edge and deterministic virtual-core handoff."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools' / 'lifter'))
from lifter import Lifter
from patches import PATCHES


class BackEdge:
    def __init__(self, word):
        self.instruction = word

    def word(self, _):
        return self.instruction

    def lift(self, address):
        return Lifter(0x800000000, 'c').lift(self.instruction, address)


class GuestWorkerHandoff(unittest.TestCase):
    def test_back_edge_keeps_the_original_condition(self):
        pc = 0x8005ab9a8
        source = BackEdge(0x54ffcc41)
        condition = source.lift(pc).cond
        self.assertEqual(PATCHES[pc](source, pc),
                         f'if ({condition}) {{ extern void runtime_guest_worker_handoff(void); '
                         'runtime_guest_worker_handoff(); goto L_8005ab330; }')
        with self.assertRaisesRegex(SystemExit, 'guest_worker_handoff.*expected'):
            PATCHES[pc](BackEdge(0xd503201f), pc)

    @unittest.skipUnless(sys.platform == 'linux', 'Linux host runtime')
    def test_default_and_enabled_worker_handoff(self):
        with tempfile.TemporaryDirectory(dir=Path.cwd()) as scratch:
            output = Path(scratch) / 'worker-handoff'
            subprocess.run([
                'clang', '-std=gnu17', '-O1', '-ffunction-sections', '-fdata-sections', '-pthread',
                str(ROOT / 'tests' / 'guest_worker_handoff_test.c'), '-Wl,--gc-sections', '-o', str(output),
            ], check=True, timeout=30)
            for args in ([output, 'off'], [output]):
                subprocess.run(args, check=True, timeout=10)


if __name__ == '__main__':
    unittest.main()
