"""Check when the Vulkan recorder can skip its dynamic-state comparisons."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT / "src/gfx/vkb_draw.c").read_text()


class DynamicStateReuse(unittest.TestCase):
    def test_render_state_updates_and_restores_invalidate_reuse(self):
        state = SOURCE[SOURCE.index("void vkb_state_reset("):
                       SOURCE.index("// ---------------- texture and sampler pools")]
        for function in ("vkb_state_reset", "vkb_state_load"):
            with self.subTest(function=function):
                body = state.split(f"void {function}(", 1)[1].split("\n}", 1)[0]
                self.assertIn("g_dynamic_dirty = 1;", body)
        for opcode in ("BIND_STATE", "VIEWPORTS", "SCISSOR", "DEPTH_RANGE", "STENCIL",
                       "POLY_OFFSET", "BLEND_COLOR", "DEPTH_CLAMP", "RASTER_DISCARD", "PRIM_RESTART"):
            with self.subTest(opcode=opcode):
                body = re.search(rf"case OP_{opcode}:.*?(?=\n    case OP_|\n    default:)", state, re.S)
                self.assertIsNotNone(body)
                self.assertIn("g_dynamic_dirty = 1;", body.group())
        self.assertIn("(!depth_override || !*depth_override) && dynamic_state_reused(", SOURCE)

    @unittest.skipUnless(sys.platform == "linux", "Linux runtime compiler")
    def test_cache_key_and_recording_bypass(self):
        helper = SOURCE[SOURCE.index("static int dynamic_state_reused("):
                        SOURCE.index("static void set_dynamic_state(")]
        preamble = r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>

typedef struct { uint32_t width, height; } VkExtent2D;
typedef uint32_t VkPrimitiveTopology;
static __thread uint64_t g_rec;
static __thread int g_dynamic_dirty;
static int bypass_cache;
static int no_cache(void) { return bypass_cache; }
'''
        body = r'''
int main(void) {
    VkExtent2D extent = {1280, 720}, taller = {1280, 800}, wider = {1920, 800};
    assert(!dynamic_state_reused(2, extent, 3));
    assert(!dynamic_state_reused(2, extent, 3));
    g_rec = 1;
    assert(!dynamic_state_reused(2, extent, 3));
    if (getenv("TOTK_VK_DYNAMIC_RECHECK") && *getenv("TOTK_VK_DYNAMIC_RECHECK") == '1') {
        assert(!dynamic_state_reused(2, extent, 3));
        assert(g_dynamic_dirty);
        return 0;
    }
    assert(dynamic_state_reused(2, extent, 3));
    assert(!dynamic_state_reused(2, taller, 3));
    assert(dynamic_state_reused(2, taller, 3));
    assert(!dynamic_state_reused(2, wider, 3));
    assert(!dynamic_state_reused(1, wider, 3));
    assert(!dynamic_state_reused(1, wider, 4));
    assert(dynamic_state_reused(1, wider, 4));
    g_dynamic_dirty = 1;
    assert(!dynamic_state_reused(1, wider, 4));
    assert(dynamic_state_reused(1, wider, 4));
    g_rec++;
    assert(!dynamic_state_reused(1, wider, 4));
    bypass_cache = 1;
    assert(!dynamic_state_reused(1, wider, 4));
    bypass_cache = 0;
    assert(!dynamic_state_reused(1, wider, 4));
    assert(dynamic_state_reused(1, wider, 4));
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix="totk-dynamic-state-", dir=Path.cwd()) as directory:
            c_file = Path(directory) / "state.c"
            binary = Path(directory) / "state"
            c_file.write_text(preamble + helper + body)
            subprocess.run(["cc", "-std=gnu17", "-O2", "-Wall", "-Werror", str(c_file), "-o", str(binary)],
                           check=True, timeout=30)
            for value in ("0", "1"):
                env = dict(os.environ, TOTK_VK_DYNAMIC_RECHECK=value)
                subprocess.run([binary], check=True, env=env, timeout=5)


if __name__ == "__main__":
    unittest.main()
