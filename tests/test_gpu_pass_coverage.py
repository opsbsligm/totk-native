"""Pass timestamps arrive in recording order; the window's gate waits for a scene frame's own draws."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class GpuPassCoverage(unittest.TestCase):
    def test_unions_each_present_independently_in_gpu_time_order(self):
        backend = (ROOT / 'src/gfx/backend_vk.c').read_text()
        intervals = backend[backend.index('typedef struct { uint64_t frame, start, end; } pp_interval;'):
                            backend.index('static void pp_report(void)')]
        main = r'''
int main(void) {
    pp_interval intervals[] = {
        {9, 190, 200}, {8, 50, 60}, {8, 90, 80}, {8, 10, 30}, {9, 180, 198},
        {8, 30, 40}, {8, 11, 20}, {9, 150, 170}, {8, 10, 31}, {9, 200, 200},
    };
    pp_coverage result = pp_measure_coverage(intervals, sizeof intervals / sizeof intervals[0]);
    assert(result.covered == 80);
    assert(result.between == 20);
    result = pp_measure_coverage(intervals, 0);
    assert(result.covered == 0 && result.between == 0);
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix='totk-pass-coverage-', dir=Path.cwd()) as directory:
            source = Path(directory) / 'coverage.c'
            binary = Path(directory) / 'coverage'
            source.write_text('#include <assert.h>\n#include <stdint.h>\n#include <stdlib.h>\n' + intervals + main)
            subprocess.run(['cc', '-std=c17', '-O1', '-Wall', '-Wextra', '-Werror', str(source), '-o', str(binary)],
                           check=True, timeout=15)
            subprocess.run([str(binary)], check=True, timeout=5)


class GpuPassprofDrawsGate(unittest.TestCase):
    """The window's draws gate waits for one frame's own workload, never the running total.

    A pure delay proved uncatchable once: the save load and its movie run long enough that the delay expires on the
    title screen. TOTK_GPU_PASSPROF_DRAWS makes the window wait until a presented frame records at least that many
    draws. The running total crosses any threshold during the title anyway, so the gate must read the delta between
    consecutive presents - this test feeds both shapes and refuses the total.
    """

    def compile_gate(self):
        backend = (ROOT / 'src/gfx/backend_vk.c').read_text()
        helpers = backend[backend.index('static long pp_after_s(void)'):
                          backend.index('void vkb_passprof_note')]
        helpers = helpers.replace(
            'static int pp_on(void) { return g_pp_started && !g_pp_done && g_pp_frames < PP_FRAMES; }\n',
            '')   # used by pass recording, not by the window gate this test drives
        window = backend[backend.index('static void pp_window(void)'):
                         backend.index('static void pass_end(void)',
                                       backend.index('static void pp_window(void)'))]
        prefix = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum { PP_FRAMES = 4 };
static uint64_t g_pp_t0, g_pp_present0, g_pp_present1;
static int g_pp_started, g_pp_done, g_pp_frames;
static _Atomic uint64_t g_timing_draws;
static uint64_t g_frame, g_now;
static int report_calls;
static uint64_t runtime_now_ns(void) { return g_now; }
static uint64_t vkb_frame(void) { return g_frame; }
static void pp_report(void) { report_calls++; g_pp_done = 1; }   // the real report closes the window
'''
        main = r'''
int main(int argc, char **argv) {
    const int gated = argc > 1 && !strcmp(argv[1], "gated");
    setenv("TOTK_GPU_PASSPROF", "1", 1);                 // window opens 1 s after the first present
    if (gated) setenv("TOTK_GPU_PASSPROF_DRAWS", "6000", 1);
    g_frame = 1; g_now = 0; pp_window();                 // anchors the clock
    // Title screen: 40 ms presents, 300 draws each; the running total passes 6000 within the first 20 presents.
    int counted = 0;
    for (int i = 0; i < 30; i++) {
        g_frame++; g_now += 40000000ull;
        atomic_fetch_add(&g_timing_draws, 300);
        pp_window();
        if (gated) assert(!g_pp_started);                // the 1 s delay alone must not open a gated window
        else if (g_pp_started) counted = 1;
    }
    assert(atomic_load(&g_timing_draws) > 6000);         // the total is past the gate: only a per-frame reading holds
    if (!gated) {                                        // pure delay keeps the old behaviour: it opened on the title
        assert(counted);
        assert(report_calls == 1);                       // the window filled with the title's presents and reported
        assert(g_pp_present0 >= 1 && g_pp_present1 >= g_pp_present0);
        return 0;
    }
    // past the delay a title frame re-arms it; keep waiting on title frames even with the total far above
    while ((g_now / 1000000000ull) < 3) { g_frame++; g_now += 40000000ull; pp_window(); }
    assert(!g_pp_started);
    // the scene frame: one present with the real workload opens the window, recording nothing itself
    g_frame++; g_now += 1100000000ull;                   // past the re-armed delay
    atomic_fetch_add(&g_timing_draws, 7000);
    pp_window();
    assert(g_pp_started);
    assert(g_pp_present1 == 0);
    // the window fills with PP_FRAMES presents after opening and reports once
    for (int i = 0; i < PP_FRAMES; i++) { g_frame++; g_now += 16000000ull; pp_window(); }
    assert(report_calls == 1);
    assert(g_pp_present0 >= 1 && g_pp_present1 >= g_pp_present0);
    return 0;
}
'''
        directory = Path(tempfile.mkdtemp(prefix='totk-passprof-gate-', dir=Path.cwd()))
        self.addCleanup(shutil.rmtree, directory)
        source = directory / 'gate.c'
        binary = directory / 'gate'
        source.write_text('#include <assert.h>\n' + prefix + helpers + window + main)
        # glibc hides setenv behind _POSIX_C_SOURCE under -std=c17; macOS clang does not, so the test
        # must declare the feature macro itself to compile the same source on both toolchains.
        subprocess.run(['cc', '-std=c17', '-O1', '-D_POSIX_C_SOURCE=200809L',
                        '-Wall', '-Wextra', '-Werror', str(source), '-o', str(binary)],
                       check=True, timeout=15)
        return binary

    def test_pure_delay_still_opens_the_window_on_the_title(self):
        subprocess.run([str(self.compile_gate()), 'delay'], check=True, timeout=5)

    def test_the_gate_waits_for_a_scene_frame_and_counts_the_window(self):
        subprocess.run([str(self.compile_gate()), 'gated'], check=True, timeout=5)


if __name__ == '__main__':
    unittest.main()
