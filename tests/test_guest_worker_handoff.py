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
        edges = (
            (0x8005a2068, 0x54fffd6a, 0x8005a2014),
            (0x8005a4d34, 0x54ffed23, 0x8005a4ad8),
            (0x8005a4dd4, 0x54fffb61, 0x8005a4d40),
            (0x8005a5cc8, 0x54fffb41, 0x8005a5c30),
            (0x8005a5d18, 0x54ff8843, 0x8005a4e20),
            (0x8005a7ab4, 0x54fffd61, 0x8005a7a60),
            (0x8005ab9a8, 0x54ffcc41, 0x8005ab330),
        )
        for pc, word, target in edges:
            with self.subTest(pc=hex(pc)):
                source = BackEdge(word)
                condition = source.lift(pc).cond
                self.assertEqual(PATCHES[pc](source, pc),
                                 f'if ({condition}) {{ extern void runtime_guest_worker_handoff(void); '
                                 f'runtime_guest_worker_handoff(); goto L_{target:x}; }}')
                with self.assertRaisesRegex(SystemExit, 'guest_worker_handoff.*expected'):
                    PATCHES[pc](BackEdge(0xd503201f), pc)

    @unittest.skipUnless(sys.platform == 'linux', 'Linux host runtime')
    def test_fixed_and_live_30_fps_worker_handoff(self):
        with tempfile.TemporaryDirectory(dir=Path.cwd()) as scratch:
            output = Path(scratch) / 'worker-handoff'
            subprocess.run([
                'clang', '-std=gnu17', '-O1', '-ffunction-sections', '-fdata-sections', '-pthread',
                str(ROOT / 'tests' / 'guest_worker_handoff_test.c'), '-Wl,--gc-sections', '-o', str(output),
            ], check=True, timeout=30)
            for mode, fps, enabled in (('', 30, False), ('0', 30, False), ('1', 60, True),
                                       ('auto', 30, True), ('auto', 40, False),
                                       ('auto', 60, False), ('auto', -1, False)):
                with self.subTest(mode=mode, fps=fps):
                    subprocess.run([output, mode, str(fps), str(int(enabled))], check=True, timeout=10)


if __name__ == '__main__':
    unittest.main()
