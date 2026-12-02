"""Exercise the display probe with synthetic frames and irregular grid shapes."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class ProbeStats(unittest.TestCase):
    def test_dimming_recovery_edge_change_and_rectangular_grid(self):
        with tempfile.TemporaryDirectory(dir=Path.cwd()) as temp:
            binary = Path(temp) / "probe-stats"
            subprocess.run(
                ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "src/vk"),
                 str(ROOT / "tests/native_probe_stats_test.c"), "-o", str(binary)],
                check=True, timeout=30,
            )
            subprocess.run([str(binary)], check=True, timeout=10)
