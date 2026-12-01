"""Check the rectangle used to populate the Vulkan presentation image."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


@unittest.skipUnless(sys.platform == "linux", "Production Linux Vulkan headers")
class PresentCopyRect(unittest.TestCase):
    def test_keeps_filter_border_without_changing_visible_rectangle(self):
        source = r"""
#include <assert.h>
#include <limits.h>
#include <stddef.h>
#include "vk/present.h"

static void expect(VkRect2D rect, int x, int y, unsigned width, unsigned height) {
    assert(rect.offset.x == x && rect.offset.y == y);
    assert(rect.extent.width == width && rect.extent.height == height);
}

int main(void) {
    const int handheld[] = {0, 0, 1280, 720};
    const int inset[] = {10, 11, 20, 30};
    const int corner[] = {98, 99, 2, 1};
    const int invalid[][4] = {{-1, 0, 4, 4}, {0, -1, 4, 4}, {0, 0, 0, 5},
                              {0, 0, 5, 0}, {2, 0, INT_MAX, 1}, {0, INT_MAX, 1, INT_MAX}};

    expect(vkp_visible_rect(1920, 1080, handheld), 0, 0, 1280, 720);
    expect(vkp_copy_rect(1920, 1080, handheld), 0, 0, 1284, 724);
    expect(vkp_copy_rect(100, 100, inset), 6, 7, 28, 38);
    expect(vkp_copy_rect(100, 100, corner), 94, 95, 6, 5);
    expect(vkp_copy_rect(1, 1, (const int[]){0, 0, 1, 1}), 0, 0, 1, 1);
    expect(vkp_copy_rect(100, 100, NULL), 0, 0, 100, 100);
    for (unsigned i = 0; i < sizeof invalid / sizeof invalid[0]; i++) {
        expect(vkp_visible_rect(100, 100, invalid[i]), 0, 0, 100, 100);
        expect(vkp_copy_rect(100, 100, invalid[i]), 0, 0, 100, 100);
    }
}
"""
        with tempfile.TemporaryDirectory(prefix="totk-present-copy-") as folder:
            path = Path(folder) / "test.c"
            binary = path.with_suffix("")
            path.write_text(source)
            subprocess.run(["cc", "-std=gnu17", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "src"), str(path), "-o", str(binary)],
                           check=True, capture_output=True, text=True, timeout=30)
            subprocess.run([str(binary)], check=True, timeout=5)
